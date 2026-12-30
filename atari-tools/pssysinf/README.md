# PSSYSINF - SysInfo for the PiStorm

`PSSYSINF.PRG` is HWAM's SysInfo (1993, freeware) with patches for the
PiStorm Atari JIT. It runs from anywhere, APJ-OS included.

What it changes:
- **FREQUENCY:** the real measured clock in MHz, with no clamps.
- **TOTAL TT-RAM:** counted on any machine, so TOTAL ST & TT RAM includes it.
- **BLITTER:** EMULATED, REAL or NOT PRESENT.
- **TYPE:** the machine (ST, STE, MEGA ST, FALCON, TT, CT60), then JIT POWER n, INTERPRETER or METAL.
- **PROCESSOR:** 68060 is known, and the MMU (OFF, ON or JIT) is added at the end.
- **CO-PROCESSOR:** 68040 + SFP004, 68060 INTERNAL FPU, 68060 + SFP004.
- **RESOLUTION / COLOURS / VIDEO:** width*height, colour count and the chip (SuperVidel, fVDI, Videl, TT, STE or ST shifter). These replace the long stack frame row.
- **Copyright line:** " PISTORM" added.
- Any resolution is accepted.

The PiStorm readings come from the PSCTRL NatFeat (`doc/NATFEATS.md`,
indices 5-9). On a real Atari, or without the NatFeat, those rows show
SysInfo's own values.

Build (`binutils-m68k-linux-gnu`, `python3`):

    make

`sysinfo-unpacked.prg` is the original with its two packers (HWAM's, then
PFX 1.13) removed. A copy of the built PRG is in `configs/gem-binaries`,
and `install-full.sh` installs it.
