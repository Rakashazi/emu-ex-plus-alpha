/*  MD-VDPX: extended VDP on the Mega CD expansion port window ($A12000-$A120FF).

	Emulation of the MD-VDPX FPGA board (docs/M0_especificacao.md of the
	md-vdpx project). The renderer and APU follow the project's reference
	models (sim/refmodel.h and sim/apumodel.h) bit for bit.

	This header deliberately depends only on <cstdint> so it can be included
	from the Genesis Plus GX sources and from standalone tests. */

#pragma once

#include <cstdint>
#include <cstddef>

namespace vdpx
{

constexpr int width = 320;
constexpr int height = 224;

// user options
extern bool optEnabled;   // map the VDPX in the $A12000 window (cartridge games only)
extern bool optReads;     // reads answer like the M4.1 design; off = write-only board (M4.2), reads see open bus

// power on (clears all memories, including sample memory) or reset (FRES: logic only)
void powerOn();
void reset();

// true once the 68000 has written to the VDPX since the last reset
bool displayActive();

// MD frame geometry: total lines per frame and master clock (53693175 NTSC, 53203424 PAL)
void setFrameTiming(int linesPerFrame, uint32_t masterClock);

// 68000 bus, offset = word index 0-7 (VA1-VA3), cycle = master cycles since the start of the MD frame
void write16(unsigned offset, unsigned data, int32_t cycle);
unsigned read16(unsigned offset, int32_t cycle);

// called at the start of every MD line (genplus v_counter numbering: frame starts on line linesPerFrame-1)
// renders the VDPX line whose render window starts there; draw = false only updates the sprite limit flag
void lineStart(int mdLine, bool draw);

// RGB555 pixels of VDPX line y (0-223), as composed at render time
const uint16_t *line(int y);

// end of MD frame: run the APU up to frameCycles and make the frame cycle base 0 again
void endFrame(int32_t frameCycles);

// mix this frame's APU output into an interleaved stereo buffer holding the MD audio
// (MD audio is scaled by EXTVOL, as the board mixes the console audio from its ADC)
void mixAudio(int16_t *buff, int frames);

// savestate block, appended after the Genesis Plus state; sample memory is not included
constexpr size_t maxStateSize = 0x12000;
size_t stateSize();
size_t saveState(uint8_t *dest);
// returns bytes used or 0 if the data doesn't start with a VDPX block
size_t loadState(const uint8_t *src, size_t size);

}
