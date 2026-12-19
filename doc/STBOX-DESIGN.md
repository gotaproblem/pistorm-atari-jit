# STBOX — a sandboxed ST (Musashi) in a GEM window

Native ST games need a real 8 MHz 68000 with ST timing; the JIT'd 68040 +
FreeMiNT is the wrong machine for them. STBOX is a second, fully private
Atari ST inside the emulator process — its own ST-RAM, TOS ROM and
Shifter/MFP/PSG/ACIA/FDC models, executed by Musashi, displayed on a DRM
overlay plane positioned over a GEM window, controlled through NatFeats.

## Where everything lives

| Piece | File(s) |
|---|---|
| Musashi 4.10 core | `third_party/musashi/` (see VENDOR-NOTES; bus interface renamed to `stbox_bus_*` in `m68kconf.h` so it can never link against the REAL bus accessors in emulator.c) |
| Machine model + slice engine | `platforms/atari/stbox/stbox.c` |
| STE blitter (resumable) | `platforms/atari/stbox/stbox_blit.c` — st_blitter.c's engine, stepped 16 bus accesses per slice |
| STE DMA sound output | `platforms/atari/stbox/stbox_dmasnd.c` — ring from core 3 → SDL stream, stbox_psg.c's pattern |
| Host side: ROM load, DRM plane, render thread | `platforms/atari/stbox/stbox_host.c` |
| Core-3 hook | `emulator.c`, ipl_task housekeeping slot: `stbox_slice()` |
| Control plane | `NF_FEATURE_STBOX` in `platforms/atari/network/atari_natfeat.cpp` |
| Input routing | `platforms/atari/kbd_usb.c`: USB `send_key()` / `mouse_flush()` and the real-IKBD byte stream (`stbox_divert_real_byte()`, reached from the USB ACIA shims and from the native `kbd_native_rx_filter()` path alike) divert to the box while its window is focused; **ESC toggles routing** (the mouse is captured, so ESC is how you get the desktop pointer back). With `PISTORM_STBOX_DBG=1` the health line (every 5 s) shows `focus= route=` and per-type input counters. |
| GEM front-end | STBOX.PRG, prebuilt at `configs/gem-binaries/STBOX.PRG` (source kept out of the repo with the rest of cdev/; builds with m68k-atari-mint-gcc + gemlib) |

## Console output

By default the box prints only what a user needs: `started` (TOS, RAM, ST/STE),
the disk inserted, `stopped`, errors, the first three guest exceptions as one
line each, and on a double bus fault the halt line plus the TOS crash vault.
`PISTORM_STBOX_DBG=1` brings back everything else: the 5-second health,
scheduler and IRQ lines, trace exceptions, plane/zpos/commit details, input
routing and focus changes, every guest exception with registers and code, the
full halt report (PC trace, disassembly) and the PC-window telemetry.

## Execution model

`stbox_slice()` runs inside the ipl_task loop on isolated core 3, under
that loop's admission rule (no syscalls, no locks, bounded sub-microsecond
work). Each call executes at most one 64-guest-cycle burst (~10–20
instructions, ~200–400 ns host) and only when the 8.021248 MHz pace owes
one. Pacing debt is a SIGNED 32.32 fixed-point accumulator against
CNTVCT_EL0 — see the comment at `g_cyc_debt_fp` for why signed matters.
Everything the slice path touches is process memory; file I/O, DRM and SDL
stay in `stbox_host.c` on cores 0/1.

Frame layout: 512 cycles/line × 313 lines (PAL) = 50.05 Hz VBL. MFP clock
tracked at 2 457 600 Hz via fixed point. IKBD bytes paced at 7812.5 baud.

## Hardware-model findings (paid for in debugging, do not rediscover)

1. **Timer B counts DE, not HBL.** The event input pulses only on the ~200
   visible lines (63–262 here). TOS's boot VBL-sync polls for the pulses
   to STOP (a ~616-iteration gap = vertical blank); firing every line
   hangs every TOS at `$FC0DF0` (1.04).
2. **Decode is block-granular.** Gaps inside a decoded register block
   (MMU, GLUE/Shifter, DMA/FDC, PSG, MFP, ACIA) are silent no-ops reading
   0. Bus errors are only for whole absent blocks (blitter, STE DMA
   sound, undecoded space). TOS 2.06's STE probe writes $5A to $FF820D
   with the vector table deliberately trashed — bus-erroring there crashes
   the boot; reading 0 back is precisely how it concludes "plain ST".
3. **MOVE16 must trap on a 68000.** Upstream Musashi installs the
   68040-only MOVE16 handler ($F620-F627) for every CPU type with no
   runtime guard, so it EXECUTES on a 68000, swallowing its extension
   word. TOS 1.04's AES is built on line-F trampolines; a single
   desktop click derails the stream into a junk dispatch (two bombs).
   Fixed locally in m68kops.c (guard + exception_1111); the vendored
   core is also compiled 68000-generation-only now. The sandbox IKBD
   additionally honours mouse mode ($08/$09/$0A/$12) - a disabled
   mouse sends no packets, like the real 6301.
4. **Signed pacing debt.** Musashi overshoots the slice budget by up to
   one instruction; unsigned debt wraps, the clamp gifts a frame, and the
   box runs 2.56× fast.
5. **A zero DMA sector count transfers nothing.** EmuTOS 1.3's floppy
   setup issues READ TRACK with the count at 0 and the DMA address at
   $1004. The model used to default to 13 sectors, wrote 6.5 KB over
   EmuTOS's BSS (IKBD/MIDI handler pointers at $25A4), and the next
   keyboard interrupt jumped into the fill pattern - box stuck on the
   "EmuTOS Version 1.3" crash screen whenever a disk was in drive A.
6. **Beam-timed accesses happen on the real clock** (the main machine's
   Turrican II lesson). Musashi charges an instruction's cycles after it
   runs, and the box used to place every video access at the start of its
   64-cycle slice: video counter reads, palette and sync/resolution writes
   were up to a slice off. `beam_now()` puts them at the end of the
   instruction doing the access (`m68k_cycles_to_instr_end()`, a local
   Musashi addition).
7. **Interrupt latency is part of the picture.** Musashi samples the IPL
   only when a timeslice starts, so an HBL, Timer B or timer interrupt was
   taken up to a slice late. Slices now end at the next line end, Timer B
   pulse and MFP timer underflow, and an MFP write that raises the level
   ends the slice after that instruction.
8. **Timer B fires 24 cycles after DE ends** (cycle 400 of a 50 Hz line,
   Hatari's TIMERB_VIDEO_CYCLE_OFFSET), only on lines with display enable. It used to be
   counted at the START of each line - one line early, so every Timer B
   raster split, status-bar switch and palette band sat a line too high.
9. **The GLUE decides each line.** Hatari's STF table (the one
   `shifter_mirror.c` uses): line length latched at cycle 54, DE start at
   52/56 (or 4 with the left border off), end at 372/376 (or later with
   the right border off), vertical DE decided at cycle 502 (top border off
   = 60 Hz there on line 33, bottom = not 50 Hz there on line 262). The box
   used to guess "a sync write near line 262 opens the bottom border" and
   draw the top-border-off picture from the wrong address, with the top 29
   lines missing.
10. **ST bus slots: every instruction is a multiple of 4 cycles.** The
   GLUE/MMU hand the 68000 the bus on a 4-cycle grid (exg 6 -> 8, dbra 10
   -> 12). Musashi charges bare 68000 counts, so code timed on a real ST ran
   ahead of the beam; with finding 9 exact, its border and palette writes
   would land early. The instruction hook pads each instruction to the grid
   (`PISTORM_STBOX_WAIT4=0` = bare counts, for A/B). Not modelled: the
   E-clock jitter of HBL/VBL autovector acknowledges.
11. **Hatari's measured positions, all of them** (video.h / video.c),
   found on the Turrican II (Replicants) trainer, a 230-byte fullscreen
   that came out as sheared noise: the video counter a read sees is the one
   of 8 cycles BEFORE the read (Video_CalculateAddress "subtract 8") -
   without it the classic lock (move.b (a0),d3 / beq / sub.b d3,d2 /
   lsl.b d2,d3) waited 8 cycles too little and every border switch landed
   8 early (158-byte lines); the VBL comes at cycle 64 of the frame's
   first line, and that is where the GLUE takes the frame's rate and
   height - deciding at cycle 0, where fullscreen code holds high res for
   the left border, made frames 501 lines, and the VBL-timed top-border
   switch landed 64 cycles early; the video counter restarts from the base
   3 lines before the frame ends, at cycle 56.
12. **GLUE/Shifter registers are bytes.** A word access at an even address
   is the high byte there and the low byte at a+1: 'move.w #$0007,$FF8200'
   sets the base high byte, 'move.w #$0200,$FF8260' sets low res. The box
   took byte addresses only, so word writes to $FF8200/02 were dropped
   (Turrican II's title showed a stale buffer, a word group out) and word
   writes to $FF820A/$FF8260 took the wrong byte. Only the palette is
   word wide.

13. **The YM decodes address bit 1 only, on the high data byte** (Hatari
   psg.c). Across $FF8800-$FF88FF bit 1 picks select/data, so movep through
   $FF8804/06 and `move.l #$0800xx00,$FF8800` are register writes; a word
   reaches the even address with its high byte; the odd shadows work for
   byte/movep only; data writes with select >= 16 do nothing; only $FF8800
   reads data. The box decoded $FF8800/02 bytes and took a word's low byte:
   Turrican II's sample player (220k movep + 220k move.l writes a minute)
   went mostly nowhere - hiss and a faint tune, no effects. PSG write
   timestamps are now guest time (host time minus the pacing debt, plus
   the cycle within the slice), not the host time of the burst, so a
   5-10 kHz sample keeps its spacing when ipl_task runs the box in bursts.
   `harness --wav FILE` plays the writes through emu2149 offline;
   `HARNESS_BURST=N` paces like a busy Pi; `-DSTBOX_OLD_PSG` = old A/B.

## STE tier

Selected per box: cfg `stbox_machine st|ste` (default `st`), overridden per
launch by `STBOX.PRG ... st` / `ste` (START flags bit1 = explicit, bit0 =
STE). In ST mode nothing below is decoded, so an ST box is the plain
machine and TOS 2.06's `$FF820D` probe still reads 0.

| Piece | Where it runs | Cost rule |
|---|---|---|
| Shifter: 12-bit palette, `$FF820D` base-low, `$FF820F` linewidth, `$FF8264/65` hscroll (line fetches one extra word group when scrolled). Writing `$FF8201/03` clears the low byte, as on the chip. | registers on core 3, pixels in the render thread's `convert()` | a few stores per write; conversion is per frame on a normal core |
| BLiTTER `$FF8A00-3F`: same HOP/OP/skew/endmask/FXSR/NFSR/smudge engine as the main machine's `st_blitter.c` (differentially tested against it: 20 000 random blits, identical memory and end-state registers), but resumable | `stbox_slice()` runs **16 bus accesses per slice** while BUSY; HOG halts the CPU for the slice, shared mode interleaves a CPU slice | 4 guest cycles per access = the real chip's throughput, so a 32 KB screen blit takes the real ~24 ms; host work per pass stays one bounded unit |
| DMA sound `$FF8900-25`: play/repeat, frame start/end/counter, mono/stereo, 6258-50066 Hz, microwire master/L/R volume. Frame end pulses Timer A (event mode) and GPIP7. | core 3 fetches the bytes owed per slice (a handful) into an S16 stereo ring at 50066 Hz; `stbox_dmasnd.c` drains it into SDL | memory-only on core 3; SDL resamples/mixes off-core |
| Joypad/paddle ports `$FF9200-3F` | decoded, idle (no input) | none |

Not modelled: LMC1992 bass/treble/mixer (PSG always mixed). Video-counter
writes (`$FF8205/07/09`) take effect at the next line, as in Hatari and the
HDMI mirror (STE split screens). Host routing of a game controller into `$FF9200` is the next step.

## Video out

Beam exact (`stbox.c`, BEAM-EXACT VIDEO; `stbox_render.c`). Every
sync/resolution/palette/STE register write goes into a ring stamped with
the frame cycle it landed at. At each line end core 3 applies that line's
writes, decides the line (findings 8-9), copies the bytes it fetched out of
the box's RAM with its first-pixel cycle, resolution and fine scroll, the
palette at the line start and every palette write during it, and moves the
video counter on. The render thread draws the newest complete frame: the
display window (cycles 56..376), 320 wide or 640 when any row is medium,
one row per line with vertical DE (200; up to 276 with the borders open;
400 mono), a palette write at cycle c from pixel c-28 on. So raster bands
land on the right line, Spectrum-512-style mid-line colours at their
pixel, low/medium status bars and STE split screens (per-line fine scroll,
line width, counter writes) draw as on the Shifter. Overscan pixels outside
the window are clipped. 60 Hz and 71 Hz frames have their own line length
and height (508 x 263, 224 x 501).

Sandbox Shifter → planar-to-XRGB8888 conversion (all three ST modes) into
double-buffered dumb buffers → spare overlay plane on the guest CRTC
(never the guest's plane, never a plane with an FB attached — so vidplay
and STBOX coexist), non-blocking atomic commits per vidplane.c's rules.
The GEM front-end reports rect/clip/focus in guest desktop pixels; the
render thread maps them through `drmpres_dst_x/y/w/h`,`drmpres_src_w/h`
every frame. cfg `stbox_plane <id>` (or env `PISTORM_STBOX_PLANE`, which
wins) forces a plane.

## NatFeat protocol ("STBOX")

START(path,ram_kb,flags) STOP RESET STATUS RECT(x,y,w,h) CLIP(x,y,w,h)
FOCUS(0/1) STATS(ptr to 4 longs: cps, frames, overruns, running)
KEY(scan,down) MOUSE(dx,dy,buttons) JOY(n,state) — see `enum nf_stbox_ops`.
TOS path accepts a HOSTFS drive form (`X:\...`) or a literal host path;
empty falls back to env `PISTORM_STBOX_TOS`, then cfg `stbox_tos`.

## Testing without the Pi

Raster test ROMs (`tools/stbox-harness/rasters/`, GNU as for m68k, no TOS
needed): Timer B bands, a counter-polled split, top+bottom border removal,
a medium-res status area, mid-line palette writes, an STE split screen.
`tools/stbox-harness/build.sh cur && tools/stbox-harness/rasters/run.sh`
checks each frame against what a real ST shows (all six failed before the
beam-exact model except the counter split; all pass now). `harness --dump
PREFIX` writes the last frame, drawn exactly as the Pi draws it, as
PREFIX.ppm plus a row summary.

`stbox.c` + Musashi compile and run on any host. The harness boots a real
TOS image headless by driving `stbox_slice()` with a synthetic arch timer
and checks VBL rate, cycles/sec, video base, palette and screen content.
Verified: TOS 1.04 UK, TOS 2.06 UK (its cold-boot RAM test takes ~15
guest-seconds), EmuTOS 256K 1.3 — all at 50.0 VBL/s, 8 021 2xx cycles/s.
TOS 2.06 sizes flat RAM without bank aliasing correctly (4 MB, phystop
$400000).

## Status

Working: boot to desktop; games boot from .ST/.MSA images (WD1772 with
Type I/II/III commands, DMA, side select, index pulse, READ TRACK
synthesized from sector data with real CRCs); GEM file selector in
STBOX.PRG (run with no arguments) browsing HOSTFS for images - the
sandbox's answer to the Gotek's OLED menu; PSG audio into the SDL mixer;
USB keyboard+mouse and the real IKBD keyboard/mouse/joystick via focus
routing (ESC toggles capture; real-IKBD packets are framed so a packet
goes whole to whoever owned its header); MMU bank
aliasing so 512K/1M/2M/4M all size correctly; double-bus-fault = halt
with a full crash report (vault decode, 64K PC trace, disassembly of the
scene, write watchpoints with FDC attribution).

Real-Gotek bridge (stbox_realfdc.c) is EXPERIMENTAL, off by default
(STBOX.PRG "gotek" argument): errand pump in the JIT spcflags window,
flock test-and-set against the main guest's ACSI, PSG select latch
save/restore. Field status: not yet booting; park until wanted.

Not yet: GEMDOS HD, overscan pixels outside the display window
(drawn into the line, clipped by the window), disk write-back (writes stay in memory), STE joypad host
routing (`$FF9200` reads idle), joystick host
routing from USB (NatFeat path exists), sandbox IKBD commands reaching the
REAL IKBD (the box's TOS/game configures only the sandbox IKBD model, so a
real joystick reports through whatever event mode the MAIN guest left the
real IKBD in - a game that sends $14 to enable joystick events will not
switch the real controller on).

## Changing disks in the ST Box

While the ST Box has the keyboard (its window on top, input routed to it),
these keys change the disk in the box's drive A, from the ST keyboard or a
USB one. They are the emulator's - the box never sees them:

| keys | |
|---|---|
| Ctrl+Alt+F1 .. F10 | disk 1 .. 10 of the set |
| Ctrl+Alt+Insert | the next disk of the set (wraps to disk 1) |

A set is found from the name of the disk in A: TOSEC `(Disk N of M)`, or
the last number in the name (`game1.st`, `game2.st`) - the rules the
emulator's own Ctrl+Alt+Insert uses. The console says what went in
(`[STBOX] drive A: ...`). Outside the box Ctrl+Alt+Insert and
Ctrl+Alt+Clr/Home act on the emulator's drive A as before.
