# MD-VDPX core test

Replays the md-vdpx project's scenes (`scenes/*.scn`) on this core and on the
project's reference models (`sim/refmodel.h`, `sim/apumodel.h`) and compares
every frame pixel by pixel, every deterministic read, and every 48 kHz APU sample.

```sh
MDVDPX=~/md-vdpx-M4.3-primer20k   # md-vdpx checkout
g++ -O2 -std=c++20 -I$MDVDPX/sim -I.. test_vdpx.cpp ../vdpx.cc -o test_vdpx
for f in $MDVDPX/scenes/*.scn; do ./test_vdpx $f; done
```

Pass an output directory as the second argument to also write each frame as a 320x224 PPM.
