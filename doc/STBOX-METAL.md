# stboxmetal - an ST in the Pi driving the real ST's chips

`stboxmetal` runs a plain 8 MHz ST inside the Pi - Musashi 68000, the box's
own MFP, GLUE timing, ACIA, FDC/DMA - and drives the board's **real**
Shifter, YM and IKBD. Every video and sound register write the box makes is
played onto the real bus at the cycle it was made, against the real beam.
The real monitor shows the picture, the real YM plays the sound, the real
keyboard, mouse and joysticks are the input.

Why: with the CPU on the Pi and the chips on the far side of the PiStorm
bus, every bus read waits ~1 us and interrupts are seen late, so games need
per-game timing fixes. Here the timing that matters (MFP timers, Timer B,
HBL/VBL, the video counter) is the box's own and deterministic; the real
chips only receive writes. No per-game tweaks.

Source: `platforms/atari/stbox/stbox_metal.c` (with `stbox.c`, the box's
machine, and `tools/beamtest/beamtest.c`, the beam lock and bus timing).

## Running it

Normally from STL (or the setup page): a `psctrl.cfg` build with `engine
metal` (see [PSCTRL-CFG.md](PSCTRL-CFG.md#engine---engine-metal)), such as
*My Machine*. Launching it makes the emulator exec, in the same console and
with the same exit codes:

    ./stboxmetal --config ../configs/psctrl.cfg --build <section>

`make` builds `stboxmetal` with the emulator (`make stboxmetal` alone).
It needs root for `/dev/mem`, as the emulator does.

By hand (stop the service first):

    sudo systemctl stop pistorm
    cd ~/pistorm-atari-jit
    sudo ./stboxmetal --config ../configs/psctrl.cfg --build metal 2>&1 | tee stboxmetal.log

| option | |
|---|---|
| `--config FILE --build SECTION` | take the build's ROM, disks and keys from `psctrl.cfg` |
| `--tos ROM` `--disk IMAGE` | without a config: a TOS ROM and up to 10 floppy images |
| `--cal CYCLES` / `--cal-secs S` | write-landing calibration: fix it, or measure it for S seconds |
| `--vdec CYCLE` | the real GLUE's vertical 50/60 Hz decision cycle |
| `--log quiet\|full` | console output (as `metal_log`) |
| `--hdmi on\|off` | the HDMI mirror (as `native_hdmi`) |
| `--capture-every S` | a frame capture every S seconds, no key needed (for games that react to any key) |
| `--core N` | the bus thread's core (default 3) |
| `--ahead CYCLES` | how far the box may run ahead of the beam (default 1024) |

## Keys (real keyboard, or a USB/Bluetooth one)

| key | |
|---|---|
| Ctrl+Alt+Undo | back to STL (or the setup page) - exit 42; started by hand: a cold reset of the box |
| Ctrl+Alt+F1..F10 | put disk 1..10 in drive A |
| Ctrl+Alt+Help | capture the next frame (see below) |
| Ctrl+Alt+Shift+Undo | quit (so does Ctrl+C). Stopped, it leaves a black screen on the ST and HDMI saying how to start again |
| the ST's reset button | stboxmetal stops, waits for the button to be let go and starts again: the same build boots afresh. Needs the RESET pin of CPLD firmware 1.0b; `PISTORM_RESET_PIN=0` turns it off |

On a PC keyboard End or PgDn is Undo and PgUp is Help.

## Calibration

Two values depend on the Pi and the PiStorm, not the build:

- **calibration** - where a write lands on the real bus relative to when it
  is issued (a 10 s right-border sweep);
- **vertical decision** - the cycle where the real GLUE decides 50/60 Hz
  (a 5 s sweep).

Both are measured the first time a Pi model runs a metal build without
`metal_cal` / `metal_vdec`, and saved in `stboxmetal.cal` beside
`psctrl.cfg`, one line per Pi model. A Pi 4 and a Pi 3A+ booting cloned SD
cards each keep their own. Delete a model's line (or set `metal_cal
measure`) to measure again.

## HOSTFS drives

A `hostfs X /path [ro]` line in the build gives the box a Pi directory as
drive X:, as in an emulator build: copy `atari-tools/hostdos/PSHOSTFS.PRG`
into the AUTO folder of the disk the build boots from. The box answers the
NatFeat PSHOSTFS.PRG asks for (`HOSTDOS`, platforms/atari/stbox/stbox_nf.c)
and `PSCTRL`, read-only: what the machine is and the Pi's figures (clock,
temperature, network...) for PSINFO and PSSYSINF, sampled only while a
program is asking. Every other illegal instruction is an exception, as on
a real 68000.
Data read from the drive goes into the box's RAM and on to the real ST's
through the dirty bitmap, like a hard disk's.

While the Pi does a file operation the box's CPU waits and the real beam
does not: a small call costs microseconds, a big `Fread` or a program load
milliseconds, after which the box catches the beam up again. Loading and
menus are fine; a game streaming from the drive while it plays may jitter
during each read. `PISTORM_HOSTFS_DEBUG=1` logs every call.

## What goes to the real ST

- Writes to `$FF8200-$FF82FF` (video base, sync, palette, resolution) and
  `$FF8800-$FF88FF` (YM), at their cycle.
- RAM the real Shifter may show, copied through a dirty bitmap (the current
  screen first).
- Colour runs closer together than the bus can take (a `movem` to the
  palette) are started early by their deficit, so the run ends on time.
  A Pi bus write takes ~990 ns back to back against the 68000's 500, so
  pictures that change the palette all along every line (Spectrum 512,
  P. Putnik's loader pictures: 48 colours a line) are exact on the HDMI
  mirror but not on the real monitor. Centring the runs instead was tried
  and made the bus fall behind further down the picture.
- A colour write more than 64 us late is dropped rather than shown on the
  wrong line.

- Commands for a real ACSI device (an UltraSatan, ACSI2STM, a real drive)
  on the DMA port: a command whose first byte is for an ID with no `acsi`
  image goes to the real DMA chip, programmed with the box's DMA address,
  direction and sector count; until a command goes to an image or the
  floppy is used, the DMA registers are the real ones and GPIP5 follows
  the real line. A write's data is put in the real RAM first, a read's is
  copied into the box's RAM when the driver reads the status. Each command
  byte is followed by a 20 us pause (`PISTORM_ACSI_CDB_GAP_US`), as the
  emulator found real controllers need. `PISTORM_ACSI_DEBUG=1` logs each
  transfer (`[ACSI] real bus: ...`).
  AHDI 6.06 takes tens of seconds to find the drives at 8 MHz (47 s on
  one machine) on a real ST as well as here: its 10 ms wait after a
  command jumps back to its `add.l _hz_200,d0` instead of its `cmp`, so it
  waits until D0 overflows. AHDI 6.061 (17 Jul 1993) changes only that
  branch (`6C F6` -> `6C FA`); use 6.061 or another driver. The JIT
  emulator runs the loop fast enough to hide it.

- The real floppy drives, when the build has no `fdd` images: every FDC
  register access, the DMA registers and the sector
  count go to the real WD1772 and DMA chip; a command that moves data
  (read/write sector, read address, read/write track) is set up on the
  real DMA chip like a real ACSI command, so a write's data is put in the
  real RAM first and a read's is copied into the box's RAM when TOS reads
  the FDC status; GPIP5 follows the real INTRQ while a command is in
  flight. Drive and side select are the guest's own YM port A writes:
  before each FDC access the queued YM writes are played at once (at most
  ~130 us early), so the select is on the real chip before the command.
  Drive B works too. A Gotek works like a drive. `PISTORM_FDD_DEBUG=1`
  logs each command, status change and DMA read (`[FDD] ...`).

Never: the MMU, MFP or ACIA - the box emulates them (the FDC too, when the
build has `fdd` images) and the DMA chip, except for a real ACSI device's
commands and the real floppy's. The real IKBD is read and its
bytes fed to the box's IKBD model.

## Timing model

The box follows Hatari 2.4.1 where the real ST's behaviour was measured
against it:

- **Timer B** counts the end of the display line, or its start when AER
  bit 3 is set, 24 cycles after the edge.
- **MFP interrupts** reach the 68000 4 cycles after they are raised; an
  instruction ending sooner is followed by one more before the interrupt.
  The exception costs 44 cycles, the MFP's vectored IACK 12 more. Each MFP
  register access costs 4 cycles.
- **ACIA (6850)**: a keyboard byte that arrives before the previous one was
  read is lost and sets OVRN, as on the real chip.

- **MOVEM to the video registers** lands word by word: word k of a
  `movem` register-to-memory at the end of its fetches + 4k cycles
  (Musashi charges a MOVEM's per-register cycles after its writes, so they
  all used to land at the instruction's start). Spectrum-512 and
  Photochrome pictures - P. Putnik's loader pictures - set the palette
  that way. `tools/stbox-harness/rasters/midmovem.s` checks it.
- **STE video counter writes** take effect where they land: before the
  line's display it starts from the new address, during it the rest of
  the line is fetched from there (a word every 4 cycles), after it the
  next line starts there. A Timer B split (`ste_split.s`) writes the
  counter 28-68 cycles into the first panel line, as Hatari times it.
- **A long write** takes its instruction's last two bus cycles: the first
  word lands at end - 8, the second at end - 4 (`MOVE.L (SP)+,(A0)+` to the
  palette; `midlong.s`).

The 68000 takes an interrupt only between instructions, so a long one
(`movem.l` of 10 registers is 92 cycles, a `ror.l Dn` up to 38) delays a
raster interrupt. Games that change colours in the left border can show
the occasional band starting late; Hatari's cycle-exact display
(`--spec512 1`) shows the same.

## The HDMI mirror

With a display on the Pi's HDMI, the Pi mirrors the box's own picture of
every frame: side borders, overscan, raster splits and mid-line colour
changes exact. It runs on core 2, never the bus core.

- The panel follows the ST's frame rate: after 2 s the mode is matched to
  the 50, 60 or 71 Hz class and its pixel clock trimmed (within 0.5 %) to
  the ST's exact rate, so frames are not dropped or repeated.
- `native_hdmi false` or `--hdmi off` leaves the Pi's screen alone; with no
  display connected the mirror is off.
- The 5 s report (`metal_log full`) has an HDMI line: frames drawn, never
  drawn, flips dropped, longest draw.

## Console output and captures

`metal_log quiet` (default): a start-up line, then only what needs
attention - a lost beam lock, dropped writes or keyboard bytes, a halt
report, captures. `metal_log full`: the calibration tables, a status report
every 5 s (writes, late writes, writing %, HDMI), the input log and border
checks.

**Frame capture** (Ctrl+Alt+Help or `--capture-every`), N counting up:

- `[FRAME N]` lines in the log: every displayed line's video counter and
  stale RAM, and every timed write - its cycle, register, value, how late
  it reached the bus (`b` = in a burst) and the PC that made it;
- `stboxmetal-frame-N.ppm` - the box's own picture of the frame, borders
  included: what the real monitor should show;
- `stboxmetal-frame-N.ram` - the box's whole RAM at the capture;
- `stboxmetal-frame-N-real.scr` - the 32000 bytes the real Shifter showed,
  read back from the real RAM.

**Halt report** (a double bus fault): registers, stack, the instructions
before the halt and the box's whole RAM in `stboxmetal-halt-N.ram`.

**Stall report**: no writes and no RAM change for 5 s prints the PC,
registers, a loop histogram, MFP, ACIA and exceptions, and saves
`stboxmetal-stall-N.ram`.

## Not yet

- The real floppy drives and disk images in the same build: a build with
  `fdd` images uses only those.
