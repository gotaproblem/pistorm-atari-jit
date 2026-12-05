# TT030 on the PiStorm - design note (branch `tt-emu`)

Goal: `machine tt` boots real TOS 3.06 on an ST board under the PiStorm,
the TT-only chips modelled on the Pi, the TT's own screen modes on HDMI.
The pattern is the one `machine falcon` already follows: Falcon TOS 4 boots
on the ST board, its Falcon-only chips answered on the Pi
(`platforms/atari/falcon/falcon_tos.c`), its screen drawn on HDMI
(PSVIDEL, `doc/PSVIDEL.md`).

## What TOS 3.06 touches - measured, not guessed

TOS 3.06 (the user's `tos306.rom`, 512 KB, `$E00000`) run in Hatari 2.6.1
(`--machine tt --memsize 4096 --ttram 16`, no disks) from reset to the
desktop, with Hatari's I/O trace on (`--trace io_read,io_write`): every
register read or written. Two runs, one left in ST mid and one in TT mid
(`--tos-res ttmed`, 640x480, which Hatari gets by writing a desktop INF); both reached the desktop and touched the same
registers, only the counts differ. Counts are from the ST-mid run (Hatari
folds identical repeated lines, so large counts are lower bounds).

| Block | Registers | Reads | Writes | Here today |
|---|---|---:|---:|---|
| memory controller | `$FF8001` | 0 | 2 | real ST chip |
| Shifter: base, sync | `$FF8201`, `$FF8203`, `$FF820A` | 0 | 5 | real ST chip |
| ST palette | `$FF8240-$FF825E` | 0 | 16 | real ST chip - on a TT these are also TT palette 0-15 of the current bank |
| **TT Shifter mode** | `$FF8262-$FF8263` | 12735 | 20 | **new** (no register on an ST) |
| **TT palette** | `$FF8400-$FF85FE` (256 x 12 bit) | 256 | 256 | **new** |
| ACSI DMA / FDC | `$FF8604-$FF860E` | 2023 | 1682 | real ST chips (floppy, ACSI) and the emulated ACSI targets |
| NCR 5380 SCSI | `$FF8781-$FF8789` | 5837 | 66 | modelled for Falcon TOS - "empty bus", `falcon_tos.c` |
| YM2149 | `$FF8800-$FF8802` | 2722 | 5447 | real ST chip |
| DMA sound, microwire | `$FF8900-$FF8901`, `$FF8922-$FF8924` | 23931 | 8 | emulated (the STE tier, `dma_sound`) |
| RTC / NVRAM MC146818 | `$FF8961`, `$FF8963` | 63 | 63 | modelled for Falcon TOS, `falcon_tos.c` (Falcon NVRAM defaults) |
| SCC 85C30 | `$FF8C81-$FF8C85` | 1 | 86 | stubbed for Falcon TOS, `falcon_tos.c` |
| SCC DMA | `$FF8C14` | 0 | 1 | **new** (accept, no bus error) |
| **SCU** | `$FF8E01` sys mask, `$FF8E09` GPR1, `$FF8E0D` VME mask | 5 | 4 | **new** |
| STE joypad port | `$FF9200` | 1 | 0 | emulated (the STE tier) |
| MFP (ST) | `$FFFA01-$FFFA2D` | 90861 | 25669 | real ST chip |
| **TT MFP** | `$FFFA81-$FFFAAD` | 21751 | 15050 | **new** |
| ACIA keyboard, MIDI | `$FFFC00-$FFFC04` | 46 | 13 | real ST chips |

Not touched at all on the way to the desktop: the blitter (a TT has none),
the TT SCSI DMA at `$FF8700` (no SCSI drive was attached - it will be once
there is one), the VME bus, the DSP.

What the new blocks are used for there:

- **TT Shifter `$FF8262`.** Mode byte written: `$04` TT mid (and `$00` ST
  low early on); `$FF8263` is the palette bank, written 0-15 while TOS
  fills the 256 entries. Read 12 000 times from TOS's monitor-check loop at
  `$E00CD8` (`and #7` / `cmp #6`: TT high?). Must answer fast.
- **TT palette `$FF8400-$FF85FE`.** All 256 words written once, then read
  back (`$E07116`, the palette save/restore).
- **SCU.** `$FF8E09` (GPR1) read at `$E00086`, `$E000F4`, `$E0022E` - bit 0
  "memory configuration valid" decides whether TOS runs its memory sizing;
  written `$01` once it is done. `$FF8E01` written `$14` (system interrupt
  mask: levels 2 and 4). `$FF8E0D` written `$40` then `$60` (VME mask: the
  levels 5 SCC and 6 MFP).
- **TT MFP.** VR `$58` (vectors `$50-$5F`, software EOI). Timer C used as a
  polled delay (IERB bit 5 on, IMRB off, IPRB bit 5 read until set, `$DF`
  written to clear it: 1773 times), Timer D `$02` as the USART's baud
  clock, USART set up (UCR `$88`, RSR `$01`, TSR `$05`), IERA/IMRA `$1E` -
  the TT serial port's four USART interrupts. No TT MFP interrupt is
  actually taken on the way to the desktop.
- **RTC.** NVRAM read (time, then bytes 14-63 for the checksum) and
  written. It does **not** hold the boot video mode: TOS 3.06 takes that
  from the desktop INF (`NEWDESK.INF`) on the boot drive, which is how
  Hatari's `--tos-res ttmed` works. With no INF the TT comes up in an ST
  mode; Options > Set Video > TT Medium then Save Desktop makes it boot in
  TT mid. The NVRAM defaults (`tt_nvram.bin`) only carry language,
  keyboard and date format.
- **Sync mode `$FF820A`.** TOS 3.06 writes `$01` at `$E000D2`
  (startup.S, "set video sync"). On the ST board's GLUE bit 0 is
  *external* sync: the GLUE stops making its own sync, no VBL or HBL
  arrive, and TOS hangs in its first Vsync (seen on hardware: stuck at
  `$E00D86` waiting on `_frclock`, only Timer C interrupts taken).
  `tt_hw_bus_value` drops bit 0 on its way to the board; bit 1 (50 Hz)
  passes.
- **80 s boot wait.** Before the hard disk boot TOS 3.06 waits until
  `_hz_200` reaches 16000 (80 s since power-on, `dmaboot` in startup.S)
  for the disks to spin up; any key skips it. Not a hang.
- **SCU GPR1.** Read at `$E00086`, Hatari returns 1: it sets GPR1 = 1 on
  every reset ("TOS v2 / v3 crash on MegaSTE / TT unless gen reg 1 has
  this value"). `tt_hw.c` does the same.
- **5380.** Probed once per SCSI ID (8 of them, `$E01C2E-$E01C62`), bus
  status polled until timeout: an empty bus, as `falcon_tos.c` gives.

## How it fits the emulator

A TT build = the STE tier (DMA sound, joypads - TOS 3.06 reads both) +
`cpu 68030` (the 68882 is the JIT's FPU) + TT-RAM + the new TT blocks.
TOS 3.06 builds its own `_MCH` = TT; nothing is forced. Everything the ST
board has stays real: MFP 1, ACIAs, YM, the floppy and ACSI DMA, the
memory controller, the Shifter's base and palette registers (snooped into
the TT palette).

| New piece | Where | Notes |
|---|---|---|
| `machine tt` | `config_file.c` | machine_kind 4; STE-class hardware; requires `cpu 68030`+; `ttram` recommended; no `_MCH` forcing |
| SCU, SCC DMA window | new `platforms/atari/tt/tt_hw.c` | small register file; GPR1 = 1 after every reset (as Hatari), GPR2 kept on a warm reset |
| TT MFP | `tt_hw.c` | a 68901: registers, the four timers on the 2.4576 MHz clock with its prescalers (TOS's delay loop counts on Timer C), USART registers (no line yet). Interrupt delivery in phase 2 |
| RTC, SCC, 5380 | `falcon_tos.c`, opened up to `machine tt` | TT NVRAM defaults in `tt_nvram.bin` (the boot video mode is in the desktop INF, not here) |
| TT Shifter + palette | `tt_hw.c` + the PSVIDEL render path | mode `$FF8262`, bank `$FF8263`, palette `$FF8400`; frames drawn on HDMI through `psvidel_frame_t` (planar 1/2/4/8 bpp from ST-RAM, already there) with a TT palette format added |
| STL | `stl_env.c`, `stl_gfx.c` | a TT icon and `machine tt` in the details line |

## Phases

1. **TOS 3.06 to the desktop in TT mid on HDMI.** `machine tt`, SCU, TT
   MFP registers + timers (polled), the SCC DMA window, RTC/SCC/5380 opened
   to the TT with TT NVRAM defaults, TT Shifter mode + palette, TT mid
   (640x480x16) drawn on HDMI. The ST monitor shows nothing useful in a TT
   mode. Host tests: the TT MFP timers against the 68901 data sheet, the
   SCU registers, a TT mid frame drawn from a known pattern.
   Checked: `platforms/atari/tt/tests/run.sh` (all pass), and Hatari's TOS
   3.06 TT I/O trace replayed through `tt_hw.c` + `falcon_tos.c`: every
   TT register read matches except the DIP switches (`$FF00` here, no
   HD floppy, vs `$BF00`), Timer C pending reads (the replay's own clock),
   the RTC time and the NVRAM contents (different defaults).
   **Reached on hardware 2 Dec 2026** (Pi 4, `tt-emu` d4ad730): memory
   test, desktop, Set Video > TT Medium on HDMI. TOS 3.06 has no hard
   disk driver of its own: an ACSI disk is seen only if its root sector
   boots a driver that runs on a TT (`dmaboot` reads sector 0 of IDs 0-7
   with READ(6) and runs it when the checksum is `$1234`). An image
   prepared for IDE (PP-prepared, word-swapped) is read and passed over.
   The ICD Pro driver (6.5.5) reaches the TT's 5380 on the EVEN bytes
   `$FF8780-$FF878E`, where TOS uses the odd ones: each byte pair is one
   register (a word access is the register on both bytes). With only the
   odd bytes decoded ICD waited forever for arbitration (ICR AIP).
2. **Interrupts.** TT MFP vectored interrupts at level 6, ahead of the ST
   MFP (the two are daisy-chained on a TT, the TT MFP first), through
   `mfp_hub`'s virtual-channel path; the SCU masks applied to the real
   VBL/HBL levels; SCC at level 5.
3. **SCSI disks.** Image files as SCSI targets on the 5380, with the TT
   SCSI DMA at `$FF8700`: HDDRIVER/TOS boot from SCSI.
4. **The other modes.** TT low (320x480x256), TT high (1280x960 mono),
   ST modes on a TT, hyper mono and sample/hold bits; ST modes put on the
   real Shifter too, so the ST monitor works for them.

## Phase 1 hardware test (when the code is in)

```
[tt]
machine tt
cpu 68030
fpu
ttram 16M
rom tos306.rom
native_hdmi enabled
```

Launched from STL, or directly:
`sudo PISTORM_CPU_DIAG=1 PISTORM_IO_TRACE=/home/pistorm/tt-io.log stdbuf -oL -eL ./emulator --config ../configs/psctrl.cfg --no-setup --build tt 2>&1 | tee ~/tt-phase1.log`
(`PISTORM_IO_TRACE` writes every `$FF8000-$FFFFFF` access in Hatari's trace format, to diff against `io-ttmed.log`)
- pass: the TOS 3.06 desktop on HDMI. With no `NEWDESK.INF` it comes up
  in an ST mode (on the ST monitor too); Options > Set Video > TT Medium
  then switches HDMI to 640x480, 16 colours (the ST monitor goes blank -
  a TT mode has no ST picture).

## Reference material

- Hatari 2.6.1 (GPL) - used as a measuring instrument (its TT run and I/O
  trace) and for behaviour, not copied.
- th-otto/tos3x - the reconstructed TOS 3.06 source, for what each access
  above is for (`bios/startup.S`: `scu_gp1`, `shift_tt`, `TTMFP_REGS`).
- Atari TT030 Hardware Reference Manual (June 1990), the MC68901 and
  MC146818 data sheets.
