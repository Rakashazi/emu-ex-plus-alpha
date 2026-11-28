// Compares MD.emu's VDPX core (MD.emu/src/vdpx/vdpx.cc) with the md-vdpx
// reference models by replaying the project's scenes (scenes/*.scn).
// Build: g++ -O2 -std=c++20 -I<md-vdpx>/sim -I<MD.emu>/src/vdpx test_vdpx.cpp <MD.emu>/src/vdpx/vdpx.cc
#include "refmodel.h"
#include "apumodel.h"
#include "vdpx.hh"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static const uint32_t mclk = 48000 * 1000; // one APU tick = 1000 cycles
static const int lpf = 262;

static void rgb(uint16_t c, uint8_t *o) { RefVDPX::rgb(c, o); }

static bool savePPM(const std::string &path, const std::vector<uint8_t> &img, int w, int h)
{
	FILE *f = fopen(path.c_str(), "wb");
	if(!f) return false;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	fwrite(img.data(), 1, img.size(), f);
	fclose(f);
	return true;
}

int main(int argc, char **argv)
{
	if(argc < 2) { fprintf(stderr, "usage: %s scene.scn [outdir]\n", argv[0]); return 1; }
	std::string outdir = argc > 2 ? argv[2] : "";
	auto *ref = new RefVDPX;
	auto *apu = new RefAPU;
	apu->smem = &ref->smem;
	ref->smem_aw = 22;
	ref->smem.assign(1u << 22, 0);
	apu->smem_mask = (1u << 22) - 1;
	vdpx::powerOn();
	vdpx::setFrameTiming(lpf, mclk);
	std::ifstream in(argv[1]);
	if(!in) { fprintf(stderr, "can't open %s\n", argv[1]); return 1; }
	std::string ln;
	int errors = 0, frames = 0, reads = 0, writes = 0;
	long samples = 0;
	size_t apuLogPos = 0;
	while(std::getline(in, ln))
	{
		if(ln.empty() || ln[0] == '#') continue;
		std::istringstream ss(ln);
		std::string cmd; ss >> cmd;
		if(cmd == "w")
		{
			unsigned a, d; ss >> std::hex >> a >> d;
			ref->write(a, d);
			vdpx::write16(a, d, 0);
			writes++;
		}
		else if(cmd == "r")
		{
			unsigned a; ss >> std::hex >> a;
			uint16_t exp;
			unsigned got = vdpx::read16(a, 0);
			if(ref->read(a, exp))
			{
				reads++;
				if(got != exp)
				{
					if(errors < 20) fprintf(stderr, "READ a=%u got=%04x exp=%04x\n", a, got, exp);
					errors++;
				}
			}
		}
		else if(cmd == "samples")
		{
			long n; ss >> n;
			// the model applies the writes logged since the last tick at the start of the next one
			std::vector<int16_t> mine(n * 2, 0);
			for(long done = 0; done < n;)
			{
				long chunk = n - done < 800 ? n - done : 800; // ~ one MD frame
				vdpx::endFrame(chunk * 1000);
				vdpx::mixAudio(&mine[done * 2], chunk);
				done += chunk;
			}
			for(long i = 0; i < n; i++)
			{
				if(i == 0)
					for(; apuLogPos < ref->apu_log.size(); apuLogPos++)
						apu->write(ref->apu_log[apuLogPos].first, ref->apu_log[apuLogPos].second);
				int16_t l, r;
				apu->tick(0, 0, &l, &r);
				if(l != mine[i * 2] || r != mine[i * 2 + 1])
				{
					if(errors < 20) fprintf(stderr, "AUDIO sample %ld: got %d,%d exp %d,%d\n", samples + i, mine[i * 2], mine[i * 2 + 1], l, r);
					errors++;
				}
			}
			samples += n;
		}
		else if(cmd == "frame")
		{
			std::string name; ss >> name;
			vdpx::read16(1, 0); // clear sticky flags
			vdpx::lineStart(lpf - 1, true);
			for(int l = 0; l < lpf - 1; l++) vdpx::lineStart(l, true);
			bool mineOvf = vdpx::read16(1, 0) & 8;
			bool expOvf = false;
			auto exp = ref->render(&expOvf);
			if(mineOvf != expOvf)
			{
				fprintf(stderr, "SPRITE LIMIT FLAG %s: got %d exp %d\n", name.c_str(), mineOvf, expOvf);
				errors++;
			}
			std::vector<uint8_t> img(320 * 224 * 3);
			long diff = 0;
			for(int y = 0; y < 224; y++)
				for(int x = 0; x < 320; x++)
				{
					uint8_t *o = &img[(y * 320 + x) * 3];
					rgb(vdpx::line(y)[x], o);
					if(memcmp(o, &exp[((16 + 2 * y) * 640 + 2 * x) * 3], 3)) diff++;
				}
			if(diff)
			{
				fprintf(stderr, "FRAME %s: %ld different pixels\n", name.c_str(), diff);
				errors++;
			}
			if(!outdir.empty()) savePPM(outdir + "/" + name + ".ppm", img, 320, 224);
			frames++;
		}
	}
	printf("%s: %d writes, %d reads, %d frames, %ld audio samples -> %s\n",
		argv[1], writes, reads, frames, samples, errors ? "FAIL" : "OK");
	return errors ? 1 : 0;
}
