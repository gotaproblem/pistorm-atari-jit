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
mmu     disabled
psvidel enabled       # the Falcon's Videl
```

| Address | What answers (`platforms/atari/falcon/ct60_card.c`) |
|---|---|
| `$00E00000`, `$FFE00000` | the 1 MB flash. The image is padded with `$FF`; the last 64 KB (`$FFEF0000`) hold the settings of `CT60CONF.CPX`. Programming commands are obeyed there only, and the sector is kept in `ct60_flash.bin` (`PISTORM_CT60_FLASH=` another name). Delete the file for factory settings |
| `$F0000000-$F0FFFFFF` | the I2C lines: the SDRAM module's SPD EEPROM, made up from `ttram`. No clock generator |
| `$F1000000` | the 68060's temperature sensor: the Pi's temperature |
| `$F2000000-$FBFFFFFF` | SDRAM set-up, IDE select, power off: accepted, no effect |
| above the TT-RAM, below `$F0000000` | bus error, as on the card. The TOS looks for a SuperVidel (`$80010000`) and a CTPCI (`$E0000000`) this way. The first 24 are logged as `[CT60] nothing at` |

## SuperVidel

Not offered to this TOS yet, so it starts as a Falcon with a plain CT60:
the desktop has the Falcon's own VGA modes, and `PSVIDEL.PRG` in AUTO finds
no video RAM. The TOS has the SuperVidel's XBIOS built in and drives the
card's registers at `$80010000` directly; those come next.

## MMU

The TOS copies itself to TT-RAM and maps the copy over `$E00000` with the
68060's MMU. With `mmu disabled` the translation is ignored and it runs from
the flash instead, which works. `mmu jit` and `mmu enabled` are untested.

## Checked

In Hatari (Falcon, 68060, no MMU) with the same `ct60_card.c` linked in: the
module is found and TOS reaches the GEM desktop.
