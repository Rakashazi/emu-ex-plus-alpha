/*  MD-VDPX emulation, see vdpx.hh.

	Video: register interface, VRAM/CRAM/VSRAM/SAT, planes A/B with
	plane/line/column scroll, 128 sprites with the 32 sprite / 64 tile column
	per-line limits, priorities. Rendered one line at a time at the start of the
	line's render window, like the board's double buffered line renderer.

	Audio: 8 PCM + 8 wavetable/noise channels at 48 kHz, register writes
	applied at the start of the next tick, sample memory of 8 MB.

	Timing: the board runs its own 640x480@60 HDMI frame, unrelated to the MD
	frame. The emulation locks it to the MD frame: internal line y is shown
	while the MD draws its line y (HDMI lines 16+2y and 17+2y) and the HDMI
	blanking lines are spread over the MD vertical blanking. VCOUNT, HCOUNT and
	the STATUS blanking bits follow that mapping. */

#include "vdpx.hh"
#include <cstring>
#include <vector>

namespace vdpx
{

bool optEnabled = false;
bool optReads = true;

namespace
{

enum { MODE = 0, BG, ABASE, BBASE, PSIZE, AX, AY, BX, BY, TBASE, SMODE, HSBASE, TGT, ADDR, INC, AHI };

constexpr int maxSprLine = 32;
constexpr int maxColsLine = 64;
constexpr unsigned smemWords = 1u << 22;  // SMEM_AW = 22: 8 MB
constexpr int fifoCap = 256;
constexpr int mdLineCycles = 3420;
constexpr int maxTicksPerFrame = 2048;

struct ApuState
{
	uint16_t reg[256];
	uint32_t pos[8];       // 17.12
	uint8_t playing[8];
	uint32_t phase[8];     // 20 bits
	uint16_t lfsr[8];
};

struct State
{
	uint16_t vram[32768];
	uint16_t cram[256];
	uint16_t vsram[64];
	uint16_t sat[512];
	uint16_t regs[16];
	uint16_t regSel;
	uint8_t sprOvf;
	uint8_t active;
	ApuState apu;
	uint16_t fifoN;
	uint16_t fifoA[fifoCap];
	uint16_t fifoD[fifoCap];
	uint64_t acc;          // master cycles * 48000 not yet turned into ticks
	int32_t lastCycle;     // frame cycle the APU has been run up to
};

State s;
std::vector<uint16_t> smem; // allocated on first use
uint16_t lineBuf[height][width];
int linesPerFrame = 262;
uint32_t mclk = 53693175;

int32_t apuCur[maxTicksPerFrame * 2], apuDone[maxTicksPerFrame * 2];
int apuCurN, apuDoneN;

// ------------------------------------------------------------------ APU

void apuReset()
{
	auto &a = s.apu;
	std::memset(&a, 0, sizeof(a));
	for(auto &l : a.lfsr) l = 0x4000;
	a.reg[193] = 0x8080;
	s.fifoN = 0;
}

void apuWrite(unsigned addr, uint16_t d)
{
	auto &a = s.apu;
	addr &= 255;
	if(addr != 194) a.reg[addr] = d;
	if(addr < 128 && (addr & 7) == 0)
	{
		unsigned c = addr >> 3;
		if(c < 8) { a.playing[c] = d & 1; if(d & 1) a.pos[c] = 0; }
		else { a.phase[c - 8] = 0; a.lfsr[c - 8] = 0x4000; }
	}
}

int smemByte(uint32_t baddr)
{
	if(smem.empty()) return 0;
	uint16_t w = smem[(baddr >> 1) & (smemWords - 1)];
	return (int8_t)((baddr & 1) ? (w & 0xff) : (w >> 8));
}

// one 48 kHz tick, output without the external input and without clipping
void apuTick(int32_t &outL, int32_t &outR)
{
	for(int i = 0; i < s.fifoN; i++)
		apuWrite(s.fifoA[i], s.fifoD[i]);
	s.fifoN = 0;
	auto &a = s.apu;
	int64_t al = 0, ar = 0;
	for(int c = 0; c < 8; c++)
	{
		const uint16_t *r = &a.reg[c * 8];
		uint32_t len = r[3], lp = r[4];
		bool loop = r[0] & 2;
		if(a.playing[c] && (a.pos[c] >> 12) >= len)
		{
			if(loop && len > lp)
			{
				a.pos[c] -= (len - lp) << 12;
				if((a.pos[c] >> 12) >= len) a.pos[c] = lp << 12;
			}
			else
			{
				a.playing[c] = 0;
			}
		}
		int smp = 0;
		if(a.playing[c])
		{
			uint32_t start = ((uint32_t)(r[2] & 0x7f) << 16) | r[1];
			smp = smemByte((start + (a.pos[c] >> 12)) & 0x7fffff);
			a.pos[c] += r[5];
		}
		al += smp * (r[6] >> 8);
		ar += smp * (r[6] & 0xff);
	}
	for(int k = 0; k < 8; k++)
	{
		const uint16_t *r = &a.reg[(8 + k) * 8];
		int smp = 0;
		if(r[0] & 1)
		{
			if(r[0] & 2)
			{
				smp = (a.lfsr[k] & 1) ? 96 : -96;
			}
			else
			{
				unsigned idx = a.phase[k] >> 15;
				uint16_t w = a.reg[128 + k * 8 + (idx >> 2)];
				unsigned nib = (w >> (12 - 4 * (idx & 3))) & 15;
				smp = ((int)nib - 8) * 16;
			}
			uint32_t sum = a.phase[k] + r[1];
			a.phase[k] = sum & 0xFFFFF;
			if((r[0] & 2) && (sum >> 20))
			{
				unsigned fb = (a.lfsr[k] ^ (a.lfsr[k] >> 1)) & 1;
				a.lfsr[k] = (uint16_t)((a.lfsr[k] >> 1) | (fb << 14));
			}
		}
		al += smp * (r[2] >> 8);
		ar += smp * (r[2] & 0xff);
	}
	uint16_t m = a.reg[192];
	outL = (int32_t)((al * (m >> 8)) >> 10);
	outR = (int32_t)((ar * (m & 0xff)) >> 10);
}

void apuCatchUp(int32_t cycle)
{
	if(cycle <= s.lastCycle)
		return;
	s.acc += (uint64_t)(cycle - s.lastCycle) * 48000u;
	s.lastCycle = cycle;
	while(s.acc >= mclk)
	{
		s.acc -= mclk;
		int32_t l, r;
		apuTick(l, r);
		if(apuCurN < maxTicksPerFrame)
		{
			apuCur[apuCurN * 2] = l;
			apuCur[apuCurN * 2 + 1] = r;
			apuCurN++;
		}
	}
}

// ------------------------------------------------------------------ timing

struct Beam { unsigned vc, hc; };

Beam beam(int32_t cycle)
{
	int frameCycles = linesPerFrame * mdLineCycles;
	int c = (cycle - mdLineCycles) % frameCycles; // genplus frames start on the last line
	if(c < 0) c += frameCycles;
	int l = c / mdLineCycles, f = c % mdLineCycles;
	if(l < height)
	{
		int h2 = 2 * f;
		return {(unsigned)(16 + 2 * l + h2 / mdLineCycles), (unsigned)((h2 % mdLineCycles) * 800 / mdLineCycles)};
	}
	int64_t span = (int64_t)(linesPerFrame - height) * mdLineCycles;
	int64_t t = ((int64_t)(l - height) * mdLineCycles + f) * 77;
	return {(unsigned)((464 + t / span) % 525), (unsigned)((t % span) * 800 / span)};
}

// ------------------------------------------------------------------ bus

void advanceAddr()
{
	uint32_t n = (uint32_t)s.regs[ADDR] + s.regs[INC];
	s.regs[ADDR] = (uint16_t)n;
	if(n >> 16) s.regs[AHI]++;
}

uint32_t smemAddr() { return (((uint32_t)s.regs[AHI] << 16) | s.regs[ADDR]) & (smemWords - 1); }

// ------------------------------------------------------------------ video

constexpr uint16_t pxOp = 0x200, pxPri = 0x100;

void planeLine(int p, int y, uint16_t *out)
{
	auto &regs = s.regs;
	unsigned ps = regs[PSIZE];
	unsigned ws = p ? (ps >> 4) & 3 : ps & 3;
	unsigned hs = p ? (ps >> 6) & 3 : (ps >> 2) & 3;
	if(ws == 3) ws = 2;
	if(hs == 3) hs = 2;
	unsigned W = 32u << ws, H = 32u << hs;
	unsigned wmask = W * 8 - 1, hmask = H * 8 - 1;
	unsigned sm = regs[SMODE];
	bool hline = p ? (sm & 2) : (sm & 1);
	bool vcol = p ? (sm & 8) : (sm & 4);
	unsigned sx = hline ? s.vram[(regs[HSBASE] + 2 * y + p) & 0x7fff] : (p ? regs[BX] : regs[AX]);
	unsigned syReg = p ? regs[BY] : regs[AY];
	unsigned fine = sx & 7;
	unsigned base = p ? regs[BBASE] : regs[ABASE];
	unsigned tbase = regs[TBASE];
	unsigned lastCol = ~0u, lastRow = ~0u;
	uint16_t e0 = 0, e1 = 0;
	for(unsigned x = 0; x < width; x++)
	{
		unsigned ti = (x + fine) >> 3;
		unsigned sy = vcol ? s.vsram[(2 * (ti >> 1) + p) & 63] : syReg;
		unsigned px = (x + sx) & wmask;
		unsigned py = (y + (sy & 0x3ff)) & hmask;
		unsigned col = px >> 3, row = py >> 3;
		if(col != lastCol || row != lastRow)
		{
			unsigned ea = (base + 2 * (row * W + col)) & 0xffff;
			e0 = s.vram[ea & 0x7fff];
			e1 = s.vram[(ea + 1) & 0x7fff];
			lastCol = col; lastRow = row;
		}
		unsigned r = py & 7, c = px & 7;
		if(e0 & 0x8000) r = 7 - r;
		if(e0 & 0x4000) c = 7 - c;
		unsigned pa = (tbase + (e0 & 0x3fff) * 16 + 2 * r + (c >= 4 ? 1 : 0)) & 0x7fff;
		unsigned nib = (s.vram[pa] >> (12 - 4 * (c & 3))) & 15;
		out[x] = nib ? (uint16_t)(pxOp | (((e1 >> 4) & 1) << 8) | ((e1 & 15) << 4) | nib) : 0;
	}
}

// sprites on line y after the per-line limits, front (lowest index) first
int spriteList(int y, int *list, bool &ovf)
{
	int n = 0, cols = 0;
	ovf = false;
	for(int i = 0; i < 128; i++)
	{
		uint16_t w0 = s.sat[i * 4], w3 = s.sat[i * 4 + 3];
		int H = ((w0 >> 10) & 7) + 1, W = ((w0 >> 13) & 7) + 1;
		unsigned dy = (unsigned)(y - (w0 & 0x3ff)) & 0x3ff;
		if(!((w3 & 1) && dy < (unsigned)(H * 8)))
			continue;
		if(n >= maxSprLine || cols + W > maxColsLine) { ovf = true; break; }
		list[n++] = i;
		cols += W;
	}
	return n;
}

void spriteLine(int y, const int *list, int n, uint16_t *out)
{
	std::memset(out, 0, width * sizeof(uint16_t));
	unsigned tbase = s.regs[TBASE];
	for(int k = n - 1; k >= 0; k--) // back to front, the front sprite is drawn last
	{
		int i = list[k];
		uint16_t w0 = s.sat[i * 4], w1 = s.sat[i * 4 + 1], w2 = s.sat[i * 4 + 2];
		int H = ((w0 >> 10) & 7) + 1, W = ((w0 >> 13) & 7) + 1;
		int dy = (int)((unsigned)(y - (w0 & 0x3ff)) & 0x3ff);
		int X = w1 & 0x3ff; if(X & 0x200) X -= 0x400;
		bool hf = (w2 >> 14) & 1, vf = (w2 >> 15) & 1;
		int dyf = vf ? H * 8 - 1 - dy : dy;
		uint16_t attr = (uint16_t)(pxOp | (((w1 >> 15) & 1) << 8) | (((w1 >> 11) & 15) << 4));
		int relStart = X < 0 ? -X : 0;
		int relEnd = W * 8;
		if(X + relEnd > width) relEnd = width - X;
		for(int rel = relStart; rel < relEnd; rel++)
		{
			int c = rel >> 3, kx = rel & 7;
			int cc = hf ? W - 1 - c : c;
			unsigned t = (w2 & 0x3fff) + cc * H + (dyf >> 3);
			int nb = hf ? 7 - kx : kx;
			unsigned pa = (tbase + t * 16 + (dyf & 7) * 2 + (nb >= 4 ? 1 : 0)) & 0x7fff;
			unsigned nib = (s.vram[pa] >> (12 - 4 * (nb & 3))) & 15;
			if(nib)
				out[X + rel] = attr | nib;
		}
	}
}

void renderLine(int y, bool draw)
{
	int list[maxSprLine];
	bool ovf;
	int n = spriteList(y, list, ovf);
	if(ovf) s.sprOvf = 1;
	if(!draw)
		return;
	uint16_t *dst = lineBuf[y];
	uint16_t bg = s.cram[s.regs[BG] & 0xff] & 0x7fff;
	if(!(s.regs[MODE] & 1))
	{
		for(int x = 0; x < width; x++) dst[x] = bg;
		return;
	}
	uint16_t a[width], b[width], sp[width];
	planeLine(0, y, a);
	planeLine(1, y, b);
	spriteLine(y, list, n, sp);
	for(int x = 0; x < width; x++)
	{
		uint16_t px;
		if((sp[x] & (pxOp | pxPri)) == (pxOp | pxPri)) px = sp[x];
		else if((a[x] & (pxOp | pxPri)) == (pxOp | pxPri)) px = a[x];
		else if((b[x] & (pxOp | pxPri)) == (pxOp | pxPri)) px = b[x];
		else if(sp[x] & pxOp) px = sp[x];
		else if(a[x] & pxOp) px = a[x];
		else if(b[x] & pxOp) px = b[x];
		else { dst[x] = bg; continue; }
		dst[x] = s.cram[px & 0xff] & 0x7fff;
	}
}

} // namespace

void reset()
{
	std::memset(s.regs, 0, sizeof(s.regs));
	s.regs[INC] = 1;
	s.regSel = 0;
	s.sprOvf = 0;
	s.active = 0;
	apuReset();
}

void powerOn()
{
	std::memset(&s, 0, sizeof(s));
	reset();
	smem.clear();
	smem.shrink_to_fit();
	std::memset(lineBuf, 0, sizeof(lineBuf));
	apuCurN = apuDoneN = 0;
}

bool displayActive() { return s.active; }

void setFrameTiming(int lpf, uint32_t masterClock)
{
	linesPerFrame = lpf > height ? lpf : height + 1;
	mclk = masterClock;
}

void write16(unsigned offset, unsigned data, int32_t cycle)
{
	uint16_t d = data;
	s.active = 1;
	switch(offset & 7)
	{
		case 0:
		{
			unsigned ad = s.regs[ADDR];
			switch(s.regs[TGT] & 7)
			{
				case 0: s.vram[ad & 0x7fff] = d; break;
				case 1: s.cram[ad & 0xff] = d; break;
				case 2: s.vsram[ad & 63] = d; break;
				case 3: s.sat[ad & 511] = d; break;
				case 4:
					apuCatchUp(cycle);
					if(s.fifoN == fifoCap)
					{
						// the board would hold the bus until the next tick
						for(int i = 0; i < s.fifoN; i++) apuWrite(s.fifoA[i], s.fifoD[i]);
						s.fifoN = 0;
					}
					s.fifoA[s.fifoN] = ad & 0xff;
					s.fifoD[s.fifoN] = d;
					s.fifoN++;
					break;
				case 5:
					if(smem.empty()) smem.assign(smemWords, 0);
					smem[smemAddr()] = d;
					break;
				default: break;
			}
			advanceAddr();
			break;
		}
		case 2: s.regSel = d & 15; break;
		case 3: s.regs[s.regSel] = d; break;
		default: break;
	}
}

unsigned read16(unsigned offset, int32_t cycle)
{
	switch(offset & 7)
	{
		case 0:
		{
			unsigned ad = s.regs[ADDR];
			uint16_t out = 0;
			switch(s.regs[TGT] & 7)
			{
				case 0: out = s.vram[ad & 0x7fff]; break;
				case 1: out = s.cram[ad & 0xff]; break;
				case 2: out = s.vsram[ad & 63]; break;
				case 3: out = s.sat[ad & 511]; break;
				case 4:
				{
					apuCatchUp(cycle);
					unsigned a = ad & 0xff;
					if(a == 194)
					{
						for(int c = 0; c < 8; c++) out |= (uint16_t)(s.apu.playing[c] << c);
					}
					else
					{
						out = s.apu.reg[a];
					}
					break;
				}
				case 5: out = smem.empty() ? 0 : smem[smemAddr()]; break;
				default: break;
			}
			advanceAddr();
			return out;
		}
		case 1:
		{
			auto b = beam(cycle);
			unsigned st = ((b.vc < 16 || b.vc >= 464) ? 1 : 0) | (b.hc >= 640 ? 2 : 0) | (s.sprOvf ? 8 : 0);
			s.sprOvf = 0;
			return st;
		}
		case 2: return s.regSel;
		case 3: return s.regs[s.regSel];
		case 4: return beam(cycle).vc;
		case 5: return beam(cycle).hc;
		case 6: return 0x5658;
		default: return 0;
	}
}

void lineStart(int mdLine, bool draw)
{
	// line y is rendered while line y-1 is on screen
	int y = (mdLine == linesPerFrame - 1) ? 0 : mdLine + 1;
	if(y < height)
		renderLine(y, draw);
}

const uint16_t *line(int y) { return lineBuf[y]; }

void endFrame(int32_t frameCycles)
{
	if(!s.active)
	{
		s.lastCycle = 0;
		s.acc = 0;
		apuCurN = apuDoneN = 0;
		return;
	}
	apuCatchUp(frameCycles);
	s.lastCycle -= frameCycles;
	std::memcpy(apuDone, apuCur, apuCurN * 2 * sizeof(int32_t));
	apuDoneN = apuCurN;
	apuCurN = 0;
}

void mixAudio(int16_t *buff, int frames)
{
	if(!s.active || frames <= 0)
		return;
	uint16_t e = s.apu.reg[193];
	int el = e >> 8, er = e & 0xff;
	int n = apuDoneN;
	auto clip = [](int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); };
	for(int i = 0; i < frames; i++)
	{
		int32_t l = (buff[i * 2] * el) >> 7;
		int32_t r = (buff[i * 2 + 1] * er) >> 7;
		if(n)
		{
			// linear interpolation of the 48 kHz APU output onto the output rate
			int64_t pos = (int64_t)i * n * 256 / frames;
			int j = pos >> 8, fr = pos & 255;
			int j2 = j + 1 < n ? j + 1 : j;
			l += (apuDone[j * 2] * (256 - fr) + apuDone[j2 * 2] * fr) >> 8;
			r += (apuDone[j * 2 + 1] * (256 - fr) + apuDone[j2 * 2 + 1] * fr) >> 8;
		}
		buff[i * 2] = clip(l);
		buff[i * 2 + 1] = clip(r);
	}
}

// ------------------------------------------------------------------ savestate

namespace
{
constexpr char stateTag[4] = {'V', 'D', 'P', 'X'};
constexpr uint32_t stateVersion = 1;
}

static_assert(sizeof(stateTag) + 8 + sizeof(State) <= maxStateSize);

size_t stateSize() { return sizeof(stateTag) + 8 + sizeof(State); }

size_t saveState(uint8_t *dest)
{
	uint32_t size = sizeof(State);
	std::memcpy(dest, stateTag, 4);
	std::memcpy(dest + 4, &stateVersion, 4);
	std::memcpy(dest + 8, &size, 4);
	std::memcpy(dest + 12, &s, sizeof(State));
	return stateSize();
}

size_t loadState(const uint8_t *src, size_t size)
{
	if(size < stateSize() || std::memcmp(src, stateTag, 4))
		return 0;
	uint32_t ver, sz;
	std::memcpy(&ver, src + 4, 4);
	std::memcpy(&sz, src + 8, 4);
	if(ver != stateVersion || sz != sizeof(State))
		return 0;
	std::memcpy(&s, src + 12, sizeof(State));
	apuCurN = apuDoneN = 0;
	return stateSize();
}

}
