# fVDI - the PiStorm Atari copy

APJ-OS draws through fVDI with the `aranym.sys` driver on the emulator's
fVDI framebuffer (`vga ... FVDI`). This is our own copy of the fVDI
source, so the driver we ship is built from a tree we control.

- Upstream: https://github.com/freemint/fvdi, commit `6a85cbb`
  ("Fix empty default user-defined fill pattern").
- Licence: GNU GPL, as stated in the source files. It is a separate work
  from the rest of this repository (MIT); keep its own notices.
- The built driver is `configs/gem-binaries/ARANYM.SYS`.

## Our changes

1. `fvdi/drivers/aranym/spec.c` - the 32-bit modes declare the top byte of
   a pixel as 8 unused bits (bits 24-31). Upstream reported 8+8+8 with no
   alpha/genlock/unused bits, so the fields vq_scrninfo returns added up
   to 24. Basilisk II's Atari port sums them, takes the screen for 24 bpp
   and stops with "Unsupported video mode"; with the change it renders
   natively in 32-bit (the layout, 0x00RRGGBB big-endian, is the Mac's).

## Building the driver (Mac, m68k-atari-mint cross toolchain)

```
export PATH=/opt/cross-mint/bin:$PATH
cd third_party/fvdi/fvdi/drivers/aranym && make
cp aranym.sys ../../../../../configs/gem-binaries/ARANYM.SYS
```

The engine (`fvdi.prg`) is unchanged; the driver must stay compatible
with the fVDI engine APJ-OS runs.

## Installing in APJ-OS

Copy `ARANYM.SYS` over the driver your `FVDI.SYS` driver line names
(normally `C:\GEMSYS\ARANYM.SYS`), keeping the old one, and reboot.
