# The CT60's own TOS on `machine ct60`

Branch `ct60-tos`. CT60 TOS (`ct60tos.bin` 3.00, a raw image of the card's
flash) is recognised by its reset entry, and the emulator then models the
card itself. Any other ROM on `machine ct60` runs exactly as before.

```
cpu     68060
machine ct60
rom     ct60/ct60tos-300.rom
addr32  enabled
ttram   256M          # 64M, 128M or 256M: a module size the card knows
mmu     jit
psvidel enabled       # the Falcon's Videl and the SuperVidel
```

| Address | What answers (`platforms/atari/falcon/ct60_card.c`) |
|---|---|
| `$00E00000`, `$FFE00000` | the 1 MB flash. The image is padded with `$FF`; the last 64 KB (`$FFEF0000`) hold the settings of `CT60CONF.CPX`. Programming commands are obeyed there only, and the sector is kept in `ct60_flash.bin` (`PISTORM_CT60_FLASH=` another name). Delete the file for factory settings |
| `$F0000000-$F0FFFFFF` | the I2C lines: the SDRAM module's SPD EEPROM, made up from `ttram`. No clock generator |
| `$F1000000` | the 68060's temperature sensor: the Pi's temperature |
| `$F2000000-$FBFFFFFF` | SDRAM set-up, IDE select, power off: accepted, no effect |
| the rest above the TT-RAM | bus error, as on the card; the TOS looks for a CTPCI (`$E0000000`) this way. The first 24 are logged as `[CT60] nothing at` |
| `$80010000`, `$A0000000-$A7FFFFFF` | the SuperVidel, with `psvidel enabled` |

## SuperVidel

CT60 TOS 3.00 has the SuperVidel's XBIOS built in and programs the card
itself, so the emulator answers the card's display registers
(`psvidel.c`, "The SuperVidel's display registers"): two outputs' timing,
line length, pixel format and base, the vertical blank bits, and the
SuperBlitter that was there already. The boot screen says `SuperVidel rev.2
(FW9, internal clock, DVI)` and the log one line per mode,
`[PSVIDEL] SuperVidel 1920x1080 16-bit, screen at $A0000000`.

* Its mode changes write 50 Hz to `$FF820A`, which a VGA Falcon ignores. The
  board's GLUE would not, so the bit is masked: 60 VBLs a second.
* `PSVIDEL.PRG` is not needed for video. In AUTO it loads for sound only:
  `Setbuffer` and `Buffptr` go to the host, so a sound buffer in TT-RAM
  (Sonic Falcon) plays. Copies from before 1 January 2027 are refused.
* A screen in TT-RAM (`$01000000` up) is shown in place, which no real card
  can; a program asks the `PSVIDEL` NatFeat first (PSCUBE).
* Bit 3 of a mode (80 columns) counts in SuperVidel modes: `$4015` is
  320x480, `$401D` is 640x480.
* Modes: up to 1920x1200; planar 1-8 bit, 8-bit chunky, 16, 24, 32 bit, from
  the desktop's Options, Set Video. It greys out 32-bit and 8-bit chunky
  unless the card's settings allow them; with no `ct60_flash.bin` yet they
  are allowed. `CT60CONF.CPX`, page SuperVidel, changes that and the boot mode.
* `PISTORM_CT60_SV=0` in the environment: a CT60 without a SuperVidel.
* A program that finds the `CT60` cookie and calls `ct60_vmalloc` (`$C60E`)
  crashes on this TOS without a SuperVidel, on a real card too: TOS 4.04's
  XBIOS takes the number for a negative index (`BOING060.PRG`).
* The TOS's planar VDI spoils partial copies into a bitmap in TT-RAM or video
  RAM: it draws in a fresh ST-RAM buffer without loading the old picture
  first (`blitter2.S`, `det_vdi`). Boing: Options, Type RAM, `ST RAM`.

## MMU

The TOS copies itself to TT-RAM, maps the copy over `$E00000` and leaves the
68060's MMU on for good (`TC=$C210`, 8 KB pages). Use `mmu jit`; the log has
one `[MMUJIT] translation ON` line for the TOS and one each way for a program
with tables of its own (Rayman). With `mmu disabled` the translation is
ignored and the TOS runs from the flash: that works too, and is a little
faster, as `mmu jit` leaves some FPU and MOVE16 forms to the interpreter
while translation is on.

## Checked

In Hatari (Falcon, 68060, no MMU) with the same `ct60_card.c` linked in: the
module is found and TOS reaches the GEM desktop. With `psvidel.c` linked in
as well: the desktop at 640x480x4, 1680x1050x8 chunky, 1920x1080x16 and
1920x1080x32, and Boing at 640x480x8. With `mmu_jit.cpp` in front of
every access: the desktop, and Rayman from a Falcon and a 32-bit SuperVidel
desktop.

## Programs that poke the Videl from a SuperVidel desktop

ACE Tracker saves the Videl's registers, writes a 640x480 16-colour mode of
its own into them, and puts the old values back for the file selector and on
exit. The restored values are the fallback the ROM's SuperVidel driver left
there, so the emulator gives the display back to the SuperVidel when they
return (`svhw_videl_restored()` in `psvidel.c`). Before that the screen was a
256x240 2-colour picture of the wrong memory: black.
