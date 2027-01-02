# psctrl.cfg - the configuration file, key by key

The PiSTorm has one configuration file, `configs/psctrl.cfg`, next to the
emulator's directory (`../configs/psctrl.cfg` from where the binary
runs). `install-full.sh` puts it there from `configs/psctrl.cfg.default`
and never overwrites yours. STL's settings window ([STL.md](STL.md)) reads
and writes it, as do the pre-boot setup page (`PISTORM_STL=0`) and
`PSCTRL.ACC` inside APJ-OS; every key below is also a field there, so you
need not edit the file by hand - but it is plain text, and this is what is
in it.

`PSCTRL-DESIGN.md` describes the page itself. `master.cfg`, `atari.cfg`,
`apj-os.cfg` and `autoboot.cfg` were the old one-machine files; the keys
are the same, and such a file still loads with `--config file.cfg` (no
page). The annotated `master.cfg` is retired: this document replaces it.

## Shape of the file

```
[psctrl]              the page's own block - never a machine
countdown 5
boot apj-os
rom_path ../roms
...

[gem]                 a build: one complete machine
cpu 68030
rom emutos-aranym.rom
...

[apj-os]              another build
cpu 68040
...
```

* A `[section]` starts a build; everything up to the next `[` belongs to
  it. The emulator loads **one** build - the one the page picked, or the
  `boot` key, or the first section when there is neither. Nothing is
  inherited between builds: each one says everything it needs.
* A line is `key value`. Keys are case-insensitive. `#` starts a comment;
  a blank line is ignored. Order does not matter, except that repeated
  keys (`hdd`, `acsi`, `fdd`, `hostfs`) are taken in file order.
* A key that is absent is off, or at its default, as given below. The
  page writes only the keys it has ticked.
* Booleans: `key` on its own is on. So are `1`, `on`, `yes`, `true`,
  `enabled`, `enable`. Off is `0`, `off`, `no`, `false`, `disabled`,
  `disable`.
* Sizes: a plain number is KB; `M` and `G` scale it (`ttram 128M`,
  `jit_cache 16384`, `stram_size 2560` = 2.5 MB).
* File names: a bare name is looked for under the `[psctrl]` path for its
  kind (`rom_path`, `disk_path`, `fdd_path`). A name starting with `/`,
  `~` or `.` is used as it is, relative to the emulator's directory; `~`
  is the home of the user who ran `run-pistorm.sh`, not root's.
* A build whose name starts with `apj` gets the APJ-OS-only keys on the
  page (`stbox_*`); the others get the GEM-only ones (`monitor`,
  `shifter`, `cpu_compatible`). The emulator accepts any key in any build.
* Up to 16 builds are listed.

### `[my-machine]` - "My Machine": the real machine, written for you

The first time STL (or the emulator) starts with a psctrl.cfg that has
builds but no `[my-machine]` section, it asks the board what it is (68k
halted, nothing loaded yet) and adds a metal build for it, shown on the
STL desktop as *My Machine*:

```
[my-machine]
engine metal           stboxmetal: the real machine's own chips
cpu 68000              as the settings page sets a metal build
jit_power 0
rom native-tos.rom     the machine's own TOS, copied from the real ROM
```

There are no `machine`, `stram_size` or `blitter` lines: a metal build
takes the machine (ST / Mega ST / STE), its RAM and its chips from the
board every time it starts. The ROM copy is byte-exact and lands under
`rom_path` as `native-tos.rom` (TOS 1.x 192K from `$FC0000`, TOS 2.x
256K / 3.x 512K from `$E00000`). Everything probed is printed on the
console as `[NATIVE] ...`. The same start sets `[psctrl] boot my-machine`.
An existing `[my-machine]` is never touched, so edits to it stick; delete
(or rename) the section and it is written again at the next start - not
when the file already has 16 builds. A `[native]` section (what earlier
versions wrote) counts as *My Machine*: nothing is added beside it, and it
shows as *My Machine* too. `PISTORM_NATIVE_PROBE=0` skips the whole thing.

## `[psctrl]` - the page

| key | values | |
|---|---|---|
| `countdown` | seconds, default 5 | how long the page waits before booting `boot`. `0` boots at once with no page (so does `--no-setup`) |
| `boot` | a section name | the build booted last, and the one the countdown boots. Written by the page |
| `rom_path` | directory | where bare `rom` and `stbox_tos` names are looked for |
| `disk_path` | directory | where bare `hdd` and `acsi` images are looked for |
| `fdd_path` | directory | where bare `fdd` images are looked for |
| `clock` | `24` or `12` | the page's title-bar clock; `C` on the builds screen switches it |
| `date` | `dmy` or `mdy` | its date format; `M` switches it |
| `pad_maps` | names | the page's mappings, in its order |
| `map_<name>_<button>` | one or two targets | what a button does in that mapping (`map_jaguar_a jag_b fire`); a button with no line is left at Normal. Builds pick a mapping with `pad_map` (Input) |

The three paths are relative to the emulator's directory (`../roms`,
`../dkimages`, `../dkimages/fdd` as installed) and are what the page's
image picker lists.

## Machine

| key | values | |
|---|---|---|
| `cpu` | `68000` `68010` `68020` `68030` `68040` `68060` | the CPU the guest sees. 68000/010 are 24-bit and cannot have TT-RAM or the JIT; 68030 is the Falcon/TT baseline; 68040 is the fastest with the JIT. No key: a 68000 |
| `fpu` | boolean | an FPU, where the CPU can have one (68020 and up) |
| `jit` | - | redundant: `jit_power` does it (0 = the interpreter, 1-8 = the JIT). Ignored with a console line saying so |
| `jit_cache` | size, default 8192 (KB) | the translation cache. 16384 for big applications (APJ-OS ships with it). Means nothing with the JIT off: the setup page removes it when `jit_power` is unticked or set to 0 |
| `mmu` | boolean or `jit` | full MMU emulation, model from the `cpu` line (68030/040/060). Needed by guests that program real translation tables: Basilisk II, MagiCMac, MiNT memory protection. Interpreter only - forces the JIT off, expect half interpreter speed. A 68000/010/020 has no MMU and the key is ignored with a warning. Env: `PISTORM_MMU=1/0` overrides, `PISTORM_MMU_DEBUG=1` traces. `mmu jit`: 68030/040/060 translation with the JIT left on, for guests that build their page tables once and leave them (Rayman on `machine ct60`, Bad Mood on `machine falcon`). No access-fault exceptions yet: a fault is logged, the read gives 0 and the write is dropped. In STL it is the third choice of `mmu` (disabled / enabled / jit). Env: `PISTORM_MMU_JIT=1/0`, `PISTORM_MMU_JIT_FAST=0` (handlers only), `PISTORM_MMU_JIT_DEBUG=1` (slow-path breakdown). See `doc/MMU-JIT.md` |
| `cpu_compatible` | boolean | the prefetch-accurate 68000 core, whose bus-error frames carry the exact faulting PC and access address. For software that virtualises hardware through bus-error traps (Spectre GCR's Mac world-switch). Only honoured with `cpu 68000` and the JIT off. The setup page sets `jit_power 0` (dropping `jit_cache`) and `cpu_speed 8mhz` when it is ticked, and drops it again if the JIT is turned back on. Env: `PISTORM_CPU_COMPAT=1` |
| `machine` | `st` `ste` `megast` (also `mst`) `falcon` `ct60` `tt` | what the guest is told it is (the `_MCH` cookie, patched in the jar by the host) and which hardware the emulator models around it: STE implies the STE shifter personality (below), Mega ST implies a blitter fitted. `falcon` is the exception: the Falcon030's `_MCH` on the STE personality, for software that refuses to run without a Falcon (with `psvidel` and `falcon_dsp` supplying the Falcon's video and DSP). The OS and every program then believe they are on a Falcon, which is an experiment per build rather than a default. `falcon` pins `cpu` to `68030`: Falcon TOS 4.0x programs the 68030's MMU (PMOVE) from reset and halts on a 68040/060, so any other `cpu` is overridden at load (`[CFG] machine falcon: cpu ... forcing 68030`) and the setup page keeps it at 68030. `ct60`: a Falcon with a CT60/CT63 card - everything `falcon` is, with `cpu` pinned to `68060` instead, and the Falcon's chips answered from reset whatever the ROM. Stock Falcon TOS 4.0x halts on a 68060 (it is told so at start: `[INIT] machine ct60: TOS 4.04 is the stock Falcon TOS ...`); run EmuTOS (`etos512uk-13.rom`), or the CT60's own TOS (`ct60tos`, 3.00): see `doc/CT60-TOS.md`. `tt` (TT TOS 3.0x only, branch `tt-emu`): a TT030 - `_MCH` set by TOS itself, the TT Shifter (TT palette, ST/TT modes, TT modes drawn on HDMI only), the TT MFP's registers and timers, the SCU, RTC/NVRAM (`tt_nvram.bin`), an empty SCSI bus, STE DMA sound; `cpu` pinned to `68030` as for `falcon` and the FPU always on (TOS 3.06 runs FRESTORE at reset), `psvidel` and `falcon_dsp` ignored. See `doc/TT-DESIGN.md`. No key: the emulator's ST default |
| `ttram` | boolean or size, default 128M when on | TT-RAM (Alt-RAM, FastRAM) at `$01000000`, up to 128 MB, in the Pi's memory - the fast RAM. Needs a 32-bit CPU (68020 and up). MiNT and the JIT both want it; PSVIDEL's video RAM needs it or `addr32` |
| `addr32` | boolean | a 32-bit address bus without TT-RAM. Rarely needed on its own |
| `stram_size` | `512K` `1M` `2M` `2560` `4M` | the ST-RAM the guest sees. When set, the emulator probes the board's real DRAM and configures the largest real ST setup fitting both - `4M` on a 1 MB board gives 1 MB (a 4 MB model on a small board puts the screen outside physical DRAM and scrambles the native display), `1M` on a 4 MB board deliberately presents a 1 MB machine. No key: the flat 4 MB model with no probing. MiNT gets its TT-RAM either way |
| `falcon_stram` | `14M` | `machine falcon` only: a 14 MB Falcon. `$400000`-`$DFFFFF` becomes ST-RAM backed by Pi memory (Mxalloc mode 0 finds it). Falcon TOS 4.0x sizes it from `$FF8006` and puts its screen at the top, so the display must be PSVIDEL/fVDI on HDMI - the real Shifter, and real FDC/ACSI DMA on the board, only reach the first 4 MB. Ignored with `vga` (the ET4000 windows are at `$A00000`-`$DFFFFF`) or `stram_size`. EmuTOS (ST builds) still sizes 4 MB. For programs built for 14 MB Falcons (BadMood 2.01 `base030.14m`) |
| `stram_cache` | boolean | keep a copy of ST-RAM in the Pi and satisfy the CPU's reads from it, writing through to the board only what the real hardware must see (low memory, the screen). Much faster. Off unless given; the setup page writes `stram_cache disabled` into every build that has no line |
| `stram_direct` | boolean | let the JIT read and write the ST-RAM copy inline. Faster again. Experimental: stupid fast for some software, breaks some. Off unless given; the setup page writes `stram_direct disabled` into every build that has no line |
| `cpu_speed` | `8mhz` `16mhz` | run the interpreter at a real 68000 clock - for games and demos timed to the CPU. There is no 32mhz: a Pi 4's interpreter tops out near 20 MHz (measured with the governor asking for 32), so no key is already about as fast as it gets. JIT off only (`jit_power 0`): with the JIT on it is ignored with a warning. No key: as fast as the Pi goes. If the interpreter cannot keep up the emulator says so once (`[GOV] reaching N kHz of the M kHz target`). The setup page adds `cpu_speed 8mhz` when `cpu_compatible` is ticked. At `8mhz` the governor paces at the board's own 68000 clock (a PAL ST is 8.021247 MHz), measured from the real Shifter, not 8.000 MHz - see [GAME-TIMING.md](GAME-TIMING.md). `PISTORM_GOV_KHZ=n` sets a rate by hand, taken as given |
| `hbl` | `1` `0`, default 1 | `0`: the emulator never delivers the HBL (level-2) interrupt. For a guest with no use for it - APJ-OS (an ARAnyM EmuTOS: ARAnyM has no HBL). MiNT idles in STOP at mask 0 and every line's HBL woke it: the taskbar read 30-100% CPU on an idle desktop. Leave it on for TOS, games and demos (raster code, `stop #$2100` waits). Live in APJ-OS Settings (Adv). Env: `PISTORM_HBL=0` |
| `cpu_clock_multiplier`, `m68k_speed` | - | redundant: the UAE knobs `cpu_speed` replaced. Ignored with a console line saying so, never a row |

## Engine - `engine metal`

| key | values | |
|---|---|---|
| `engine` | `emulator` `metal` | who runs the build. `emulator` (no key): this emulator. `metal`: **stboxmetal** - a plain 8 MHz ST emulated in the Pi (Musashi 68000, the box's own MFP, GLUE timing, ACIA, FDC/DMA) that drives the board's **real** Shifter, YM and IKBD, each video/sound write played onto the real bus at the cycle the box made it, against the real beam. For games and demos: no per-game timing tweaks. Launching such a build from STL (or the setup page) starts `stboxmetal` in the emulator's place (same console, same exit codes) |
| `metal_cal` | cycles, e.g. `-8.5`, or `measure` | stboxmetal only: the write-landing calibration. No key: measured the first time a Pi runs a metal build (a 10 s right-border sweep) and saved for that Pi model in `stboxmetal.cal` beside psctrl.cfg, then reused - so a Pi 4 and a Pi 3A+ booting cloned SD cards each keep their own. A number fixes it on every Pi; `measure` measures at every start |
| `metal_vdec` | cycle, e.g. `503.5`, or `measure` | stboxmetal only: the real GLUE's vertical 50/60 Hz decision cycle. No key: measured once per Pi model (the 5 s F sweep) and saved in `stboxmetal.cal` with the calibration. A number fixes it; `measure` measures at every start. Delete a Pi's line in `stboxmetal.cal` to have it measured again |
| `metal_log` | `quiet` `full` | stboxmetal only: what it prints. `quiet` (no key): one start-up line, then only what needs attention - a lost beam lock, dropped writes or keyboard bytes, a halt report, Ctrl+Alt+Help captures. `full`: every calibration table, a status report every 5 s, the input log and border checks - for finding faults |

What a metal build reads: `rom` (TOS 1.0x or 2.06; 2.06 boots IDE), `fastboot`, `ide` + `hdd [N:]image`, `hdd_order`, `acsi enabled` + `acsi [N:]image`, `acsi_order` (a real ACSI device on the ST's DMA port answers at any ID with no image: its commands pass to the real DMA chip), `fdd` (every `fdd` line is a disk: the `A:` one, else the first, is in drive A at boot; Ctrl+Alt+F1..F10 put disk 1..10 in drive A; no `fdd` images = the real ST's floppy drives, A and B - a Gotek too; `PISTORM_FDD_DEBUG=1` logs their commands), `usb` (`usb off` = no USB/Bluetooth pads; pads are on otherwise). USB and Bluetooth keyboards and mice always work, alongside the ST's own, whatever `kbd` says: a PC keyboard's End or PgDn is Undo and PgUp is Help, so Ctrl+Alt+End goes back to STL. The machine is the board's, never the config's: stboxmetal asks the board at start (68k halted) and the box is what it finds - an STE (the DMA sound chip answers at $FF8901) gets the STE's blitter, DMA sound with the LMC1992 volume, STE Shifter and enhanced joypad ports, its STE Shifter registers played onto the real STE's Shifter; a Mega ST (a blitter at $FF8A00) an ST with the blitter; an ST a plain ST - nothing the real machine lacks is emulated. `machine` is not read (a line that disagrees gets a console line; the settings page shows it as following the machine and takes the line out). `blitter disabled` / `dma_sound disabled` take a chip the board has out of the box; on a board without one they are greyed. DMA sound plays on HDMI (the real STE's DMA chip is not driven). `ym2149`: the YM plays on the real chip always, and on HDMI too unless `ym2149 disabled`. `rom_path`, `disk_path` and `fdd_path` apply as they do for the emulator. `native_hdmi`: the Pi's HDMI mirrors the box's own picture of every frame (side borders, overscan, raster splits and mid-line colour changes exact, at the ST's frame rate) beside the real ST's monitor, the panel's refresh matched and trimmed to the ST's own 50, 60 or 71 Hz; `native_hdmi false` leaves the Pi's screen alone, and with no display connected the mirror is off. Everything else - `cpu`, `jit_*`, `stram_*`, `hdmi_only`, `hostfs`, ... - is ignored: the box is an ST with the board's own RAM.

Keys: Ctrl+Alt+Undo = back to STL or the setup page (exit 42, as the emulator), Ctrl+Alt+F1..F10 = disk 1..10 in drive A, Ctrl+Alt+Help = capture the next frame (its writes into the log, the box's picture into `stboxmetal-frame-N.ppm`), Ctrl+Alt+Shift+Undo = stop. The ST's reset button restarts stboxmetal on the same build (CPLD firmware 1.0b's RESET pin).

The whole of it - running by hand and its options, calibration, the timing model, the HDMI mirror, captures and reports: [STBOX-METAL.md](STBOX-METAL.md).

```
[metal-games]
engine metal
rom tos206uk.rom
fastboot
ide enabled
hdd 0:regress-games.img
acsi disabled
fdd A:Xenon2.st
fdd Turrican II.st
```

## Video

| key | values | |
|---|---|---|
| `vga` | `ET4000AX NOVA` `ET4000AX XVDI` `ET4000AX NVDI` `ET4000AX FVDI` | an ET4000AX graphics card on HDMI, and which Atari driver it is built for. `FVDI` is APJ-OS's. No key: no card, the ST screen is the display |
| `native_hdmi` | `true` (`exact`) `snapshot` `false` | mirror the ST screen to HDMI. `true`: beam-exact - the whole frame with borders and overscan, raster splits at the pixel, drawing into the visible screen as the Shifter fetched it, HDMI at the ST's 50/60 Hz (doc/HDMI-MIRROR.md). `snapshot`: the old copy taken once per VBL. Off: games and demos use the shifter, HDMI shows the logo |
| `hdmi_only` | boolean, default off | the HDMI mirror is the only display: screen writes and the shadow frame buffer copy on a screen flip stay off the bus, so a game that flips screens no longer stalls the 68k (late VBL / Timer B, palettes landing mid-frame). The ST's own RGB/mono output is then not kept up to date. Needs `native_hdmi` |
| `monitor` | `mono` (`sm124`, `high`) `colour` (`color`, `rgb`, `sc1224`) `auto` | what TOS is told is plugged in (MFP GPIP7). `mono` lets software that needs 640x400 run on a colour setup - Spectre GCR - with the real monitor then showing garbage; watch `native_hdmi` instead. Default `auto`: the real wire |
| `shifter` | `st` `ste` | whether the HDMI mirror honours the STE video registers (`$FF820D`, `$FF820F`, `$FF8265`). Set by `machine ste` unless given here. A plain ST ignores them like the real chip. The setup page keeps it in step with the machine: `st` for `machine st`/`megast`, `ste` for `machine ste` (where `shifter st` can still be chosen, for an STE without the video personality); it refuses `shifter ste` on an ST or Mega ST |
| `psvidel` | boolean | the Falcon's Videl and the SuperVidel on HDMI - Falcon and SV video modes, 112 MB of video RAM at `$A1000000`, the SuperBlitter, the Falcon video XBIOS. Armed by `PSVIDEL.PRG` in AUTO. Needs `ttram` or `addr32` for the video RAM. See `PSVIDEL.md` |
| `stbox_tos` | ROM image | TOS for STBOX, the sandboxed 68000 ST in a GEM window (APJ-OS): TOS 1.04/2.06 or a 192/256K EmuTOS. The Aranym EmuTOS of the main machine will not boot the box. The whole rest of the line is the path (spaces allowed). Env: `PISTORM_STBOX_TOS` |
| `stbox_machine` | `st` `ste` | the box's default machine; STBOX.PRG's own `st`/`ste` argument overrides per launch. An STE box wants an STE-aware TOS |
| `stbox_cpu_speed` | `8mhz` `16mhz` | the box's 68000 clock - the emulator's `cpu_speed` for the box. `16mhz`: the CPU runs twice the cycles while the beam, MFP, YM, DMA sound, FDC and ACIA keep the ST's 8 MHz bus time (MFP wait states and IACK cost the same bus time, so twice the CPU clocks). On the Pi the box's slices still share ipl_task's burst cap, so under heavy load it can fall short of a full 16 MHz. stboxmetal is always 8 MHz |
| `stbox_floppy` | disk image | the disk in the box's drive A: when it starts and STBOX.PRG names none (a bare name is under `fdd_path`). `atari-tools/hostdos/pshostfs.st` is the one to use with `stbox_hostfs`: a 720 KB boot floppy with `AUTO\PSHOSTFS.PRG` |
| `stbox_hostfs` | `off` `ro` `rw` | the machine's own `hostfs` drives inside the box, same letters as on the desktop. Needs `PSHOSTFS.PRG` in the AUTO folder of the disk the box boots (see `stbox_floppy`); it finds the HOSTDOS NatFeat the box then answers. `ro` makes every drive read-only in the box, `rw` follows each `hostfs` line's own `ro`. `off` (no key): no NatFeats in the box at all - a plain 68000. The box's file calls run on the Pi's normal cores, never in ipl_task: the box waits on them like a slow hard disk while its timers carry on. Env `PISTORM_HOSTFS_DEBUG=1` or `debug hostfs` traces them |
| `games_path` | host folder | PSGAMES's games folder: the folder it scans (and the folders under it, `depth=` in PSGAMES.INF) for `.st` / `.msa` images and their box art. Set it in APJ-OS Settings (ST Box tab, "Games folder") or let PSGAMES ask the first time it runs - either way it is written here. Must be on a `hostfs` drive for APJ-OS to see it. No line = not set yet |
| `stbox_ide0` `stbox_ide1` `stbox_acsi0` `stbox_acsi1` | disk image | the box's own hard disks: IDE master/slave at $F00000 and ACSI IDs 0/1 on its DMA port - with a driver on them (HDDriver, AHDI, PP) TOS 2.06 boots a full GEM desktop in the box. A bare name is under `disk_path`; PSCTRL lists the `*.img` there. The box runs a second, renamed copy of the emulator's IDE/ACSI code, so the machine's own disks are untouched, and an image the machine itself has attached is refused (two writers on one FAT). Each image up to 256 MB is pinned in the page cache when the box starts, so sector I/O in the box never waits on the SD card inside ipl_task; a bigger one is only read ahead. Read again at every box start and box reset (PSCTRL: *Reset the box now*): a changed disk is detached and the new one attached, no emulator restart. In PSCTRL each is picked with the GEM file selector, which opens in `disk_path` when that is on a hostfs drive |
| `fvdi_scale` | `fit` `integer` `stretch` `fit_sharp` | how an fVDI screen fills HDMI. `fit` (default): as large as the display allows keeping the aspect ratio, centred, smoothed when the ratio is not a whole number so text rows stay even. `integer`: whole multiples only, so most fVDI modes sit 1:1 in a black border (the old behaviour). `stretch`: fill the whole display. `fit_sharp`: as `fit` but never smoothed. Live from PSCTRL. Env: `PISTORM_FVDI_SCALE`; `PISTORM_VGA_SCALE` still overrides everything |
| `stbox_plane` | number | force a DRM overlay plane for the box's video; 0 or absent is auto. Env: `PISTORM_STBOX_PLANE` |

## Sound

All HDMI sound shares one audio device; any one of these brings it up.

| key | values | |
|---|---|---|
| `ym2149` | boolean | the PSG on HDMI: shadows the register writes the real chip still gets, so chip music, key clicks and effects play on HDMI too. Any machine |
| `dma_sound` | boolean | the STE DMA sound on HDMI. `machine ste` and `falcon` only: on there with no line, `dma_sound disabled` turns it off. Ignored on any other machine. Tuned for MOD and MP3 playback; system sounds may lag. The bytes are taken from ST-RAM as the real DMA plays them, so a player that refills the buffer behind the play position is heard as written; `PISTORM_DMASND_LIVE=0` goes back to a snapshot of the frame |
| `falcon_dsp` | boolean | the Falcon's DSP56001, host port, SSI, sound matrix, 16-bit sound DMA and CODEC, sound on HDMI. Armed by the same `PSVIDEL.PRG`. See `platforms/atari/falcon/README.md`. Env: `PISTORM_DSP_TURBO`, `PISTORM_FALCON_VBLSYNC`, `PISTORM_FALCON_STATS` |

## Input

| key | values | |
|---|---|---|
| `kbd` | `usb` [`nograb`] [`merge` or `standalone`] [`mousediv N`] | a USB or Bluetooth keyboard and mouse on the Pi, injected into the IKBD stream; the real ST keyboard and mouse keep working. Default mode merges the real IKBD when it is healthy and quarantines it when absent or noisy; `merge` always trusts it, `standalone` ignores it. Devices are grabbed from the Pi console unless `nograb` (F12 toggles the grab at run time). `mousediv N` (1-16) slows a fast USB mouse. E.g. `kbd usb nograb mousediv 2`. `kbd disabled` turns it off. See `KBD_USB_README.md` |
| `usb` | `gamepad` [`off`] | USB or Bluetooth game controllers as the ST's joysticks and STE joypads: pad 0 is joystick 1 and pad A, pad 1 is joystick 0 and pad B. Joystick only, never the GEM pointer. Works in STBOX too. See `GAMEPAD_README.md` |
| `pad_map` | a mapping name, or `normal` | what the pad's buttons do in this build: one of STL's Pad mappings (`[psctrl]` `map_<name>_*`). Set on STL's Input tab. No key: Normal (and `pad_key` lines apply). See `GAMEPAD_README.md` |

## Blitter

| key | values | |
|---|---|---|
| `blitter` | on, `real`, or off | on: the emulated ST BLiTTER, a software blit over the RAM copy, the real chip untouched - works with or without one fitted. `real`: pass the registers through to the real chip (needs bus arbitration in the CPLD). Off: hide `$FF8A00`, TOS uses software rendering and a program that touches the blitter bus-errors. No key: follows `machine` - off for `st`, on for `ste`, `megast` and `falcon`, the machines that shipped with one |

## ROM

| key | values | |
|---|---|---|
| `fastboot` | boolean | skip TOS 2.06's cold-boot ROM check, memory test and 80 s hard-disk wait (the path a warm reset takes). Found by pattern, so a ROM without them (TOS 1.0x, EmuTOS) is left alone and says so |
| `rom` | image file | the TOS. 256K and larger images load at `$E00000` (TOS 2/3/4, EmuTOS 256K and up), 192K images at `$FC0000` (TOS 1.x, EmuTOS 192K). `emutos-aranym.rom` is installed under `rom_path` |

## Drives

| key | values | |
|---|---|---|
| `ide` | boolean | the emulated IDE interface for the `hdd` images, at `$F00000`. Disabled (or no line): `$F00000` goes to the real bus, so a real IDE interface fitted to the ST works there instead |
| `ide_byteorder` | (retired) | ignored: the IDE byte order is decided per image when it is attached - see doc/DISK-BYTEORDER.md. Per-image overrides: `hdd_order` / `acsi_order <slot> auto|native|swapped|bootswap` |
| `hdd` | `image` or `N:image` | an IDE hard disk image, up to 8. `N:` (0-7) pins the slot; a bare name takes the next free one. The first should be the bootable image. The page writes the pinned form so removing a drive never shifts the others |
| `acsi` | `enabled` / `disabled`, then `image` or `N:image` lines | emulated ACSI targets on the native DMA port, for AHDI/ICD/PP drivers and Spectre's Mac partitions; they work beside real ACSI devices, whose IDs pass through. `N:` (0-7) pins the ID, `N image` too. `.img` is a raw Atari ACSI disk; `.hfs` is a bare Macintosh HFS volume the emulator wraps in an AHDI root, so Spectre mounts it and Basilisk II opens the same file. See `ACSI-DESIGN.md` |
| `fdd` | `image`, `A:image`, `B:image` (also `0:`/`1:`) | floppy drives on the native bus (a WD1772 model). `.st` and raw images are read-write with the geometry from the BPB or size (360K, 720K, 1.44M); `.msa` is detected by content and mounted read-only. `.stx` is not supported. F11 on the USB keyboard ejects and re-inserts a disk |
| `hostfs` | `drive path [ro]` | a directory on the Pi as a GEMDOS drive through the ARAnyM HOSTFS NatFeat (`hostfs.xfs` under MiNT). The drive is a letter `A`-`Z` or `0`-`5`; `ro`/`readonly` at the end makes it read-only. `hostfs S /home/pistorm/atari-share` is the installed share; the GEM tools live there. Under plain TOS / EmuTOS put `atari-tools/hostdos/PSHOSTFS.PRG` in `AUTO` to get the drive (read/write) |

## Network

FreeMiNT networking through the ARAnyM ETHERNET NatFeat (`nfeth.xif`).
The Pi side (TAP and NAT) is set up after boot by `netstart.sh`.

| key | values | |
|---|---|---|
| `network` | boolean | the interface |
| `network_backend` | `tap` | the backend |
| `network_tap` | interface name, `tap0` | the Pi's TAP device |
| `network_base` | address, `0x00F10000` | where the interface's registers appear to the guest |
| `network_irq` | 1-7, `4` | its interrupt level |
| `network_host_ip` | `192.168.50.1` | the Pi's address on the link - leave as installed |
| `network_atari_ip` | `192.168.50.2` | the Atari's - leave as installed |
| `network_netmask` | `255.255.255.0` | |
| `network_mac` | `xx:xx:xx:xx:xx:xx` | the guest's MAC, if the built-in one must change |
| `network_debug` | boolean | log the packets |

## Example builds

The installed `[gem]` and `[apj-os]` are in `configs/psctrl.cfg.default`.
A Falcon-game build for an ST with a PiSTorm, playing Beats of Rage from
an IDE image with a USB pad:

```
[falcon]
cpu 68040
fpu
ttram 128M
psvidel true
falcon_dsp true
ym2149
kbd usb
usb gamepad
rom emutos-aranym.rom
ide
hdd 0:games.img
acsi disabled
network disabled
```

with `PSVIDEL.PRG` in the image's AUTO folder. Beats of Rage does not
check the machine; a game that does (Sonic Falcon, dino) also needs
`machine falcon`, which brings the blitter with it - and makes the build a
68030 (the `cpu 68040` above is overridden; Falcon TOS will not boot on a
68040/060).

## Environment variables

Read by the emulator at start-up, for switches that do not belong in a
build. The launcher passes the environment through; `sudo` may not, so
set them in `run-pistorm.sh` or with `sudo env VAR=... sh run-pistorm.sh`.

| | |
|---|---|
| `PISTORM_JIT=0` (or `touch /tmp/pistorm_jit_off`) | JIT off without editing the cfg |
| `PISTORM_CPU_DIAG=1` | exception and bus-error traces, PC history at a reset; at a crash also the last 8192 interrupts / RTEs / STOPs / TRAPs with their times and the governor's lead (`[IRQTL]`), and the code the PC ring ran through |
| `PISTORM_IO_TRACE=<file>` (`PISTORM_IO_TRACE_MAX`, default 400000 distinct lines) | every guest access to `$FF8000-$FFFFFF` written to the file in Hatari's `--trace io_read,io_write` format, with the PC, identical lines folded into `N repeats of:` as Hatari does, so a boot can be diffed against Hatari's |
| `PISTORM_EXIT_RAMDUMP=<file>` | with `PISTORM_CPU_DIAG=1`: on exit (Ctrl-C) ST-RAM `$000000-$3FFFFF` written to the file, and the CACR/VBR on the `[EXIT]` lines - to disassemble a hang that leaves only a PC |
| `PISTORM_GOV_KHZ=n` | the governor's rate by hand (1000..64000), instead of following the board's clock |
| `PISTORM_GOV_REPORT=1` | the `[GOV]` line every 5 s (rate reached, beam-timed handlers, leads written off), not only when the rate is short |
| `PISTORM_GOV_LEAD_MAX_US=n` | write off a lead over the real clock larger than n us (default 1000; 0 = never) |
| `PISTORM_GOV_BEAM=0`, `PISTORM_GOV_BEAM_CYC=n` | turn off beam-timed Timer B handlers / the cycles from the line's end to the handler's start (default 28) |
| `PISTORM_IPL_PASS_NS=n` | IPL sampling period while the CPU thread runs (250..100000, default 15000) |
| `PISTORM_IPL_IDLE_NS=n` | IPL sampling period while the CPU thread waits for an interrupt (0 = off, or 250..100000; default 1000) |
| `PISTORM_WRBEHIND=1` | experimental, off: RAM writes made in an interrupt handler reach the bus when it ends |
| `PISTORM_RASTER_TRACE=file` | log every palette write with the real Shifter's video counter, every interrupt, and the Timer B writes; written when the emulator stops. `tools/raster-trace/analyse.py file` reads it |
| `PISTORM_PC_PROFILE=file` | the guest pc every 1 ms, with the CPU thread's bus traffic |
| `PISTORM_IPL_STATS=1` | IPL and VBL counts once a second |
| `PISTORM_DMASND_LIVE=0`, `PISTORM_DMASND_DEBUG=1/2` | see `dma_sound`; debug prints the capture's `SUM` lines (`live=`, `drop=`) |
| `PISTORM_IKBD_DEBUG=1` | keyboard ACIA / IKBD traffic |
| `PISTORM_MMU=1/0`, `PISTORM_MMU_DEBUG=1` | see `mmu` |
| `PISTORM_CPU_COMPAT=1` | see `cpu_compatible` |
| `PISTORM_VID_FOLLOW=1` | HDMI follows the guest's refresh rate (50 Hz for a 50 Hz screen) |
| `PISTORM_DSP_TURBO=1..8`, `PISTORM_FALCON_VBLSYNC=0` | see `falcon_dsp` |
| `PISTORM_FALCON_STATS=1` | the `[FALCON] 68k:` timing line every 10 s while the DSP runs |
| `PISTORM_FVDI_BLIT_TRACE=1` | fVDI: log the first 400 raster copies (path taken, MFDB headers, screen notes) and what each frame converts |
| `PISTORM_FVDI_FULLRENDER=1` | fVDI: convert the whole frame every time instead of the dirty rect (A/B for a stale-screen report) |
| `PISTORM_FVDI8_PLANAR=1` | fVDI 8-bit: take a memory MFDB in device format as interleaved planes (stock aranym.sys) instead of chunky (the patched driver) |
| `PISTORM_DRM_DIRTYBAND=0` | HDMI: copy the whole frame to the DRM buffer every present instead of the dirty band (A/B) |
| `PISTORM_ET4000_DIRTY=0` | HDMI: render and present every frame even when nothing changed |
| `PISTORM_DMASND_GPIP7=0/1` | STE DMA sound: withhold / force the GPIP7 frame pulses (default: only to a handler in RAM) |
| `PISTORM_STBOX_TOS`, `PISTORM_STBOX_PLANE` | see `stbox_*` |
| `PISTORM_POWER=0` | Turn off the run-time Atari power sensing (the CPLD, powered by the ST, stops answering its firmware revision -> exit 42, relaunch waits for power, then cold boot). Start-up still waits for power |
| `PISTORM_RESET_PIN=0` | Turn off ST reset-button sensing (CPLD firmware 1.0b: the ST's RESET line on GPIO4 -> orderly stop, wait for release, exit 42, relaunch). Without 1.0b firmware it is off anyway |
| `PISTORM_HDC_TRACE=1/2` | Real-ACSI trace: one line per command (`=2`: write commands only) with status, GPIP5 timing, bytes moved and the driver's Timer C wait count; sectors 0, 1 and 2097151 dumped in full on read and write. For HDDRIVER/HDDRUTIL problems |
| `PISTORM_ACSI_CDB_GAP_US=n` | Real ACSI: pause n us after each command byte (default 5; 0 = old timing) |
| `PISTORM_HOTKEYS=0` | Turn off the emulator hotkeys: Ctrl+Alt+Undo restarts the emulator, Ctrl+Alt+Shift+Undo shuts Linux down via run-pistorm.sh, Ctrl+Alt+Help takes an HDMI screen dump to `screendumps/screendumpN.png` (ST or USB keyboard; Undo = End/PgDn, Help = PgUp on USB) |
| `PISTORM_IKBD_CLOCK=0` | Turn off the IKBD clock answer. By default, when TOS, EmuTOS or MiNT asks the IKBD for the time (`$1C`) it gets the Pi's local time, so a plain ST's GEM clock is right with no AUTO program (the old PISTORM.PRG / `rtc` is no longer needed - take it out of AUTO). A time set on the Atari side is kept as an offset until the emulator restarts. Machines with a battery clock (Mega ST/STE, TT, Falcon) read that instead |
| `PISTORM_STBOX_DBG=1` | ST Box developer output: health lines every 5 s, plane and input details, full crash reports. Off, the box logs only start/stop, disks, errors and short crash lines |
| `PISTORM_DUMP_ADDR=addr[,addr]` | dump guest memory at these addresses when the guest dies |

`PERF-TUNING.md` has the performance-related ones.

## Migrating an old file

An `atari.cfg`, `master.cfg` or `apj-os.cfg` is a build without a
section header. Paste its lines under a `[name]` header in `psctrl.cfg`,
drop the comments if you like, and shorten paths that point under the
`[psctrl]` directories (`rom ../roms/emutos-aranym.rom` becomes
`rom emutos-aranym.rom`). The page's `N` key does the same from a copy of
an existing build.
