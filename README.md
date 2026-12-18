
# PiSTorm ATARI JIT
To be honest, I never thought this would happen, but after many frustrated years, I have finally got performance out of the pistorm project - Too little, too late? Time will tell.

What started out as a little project, turned in to a major pain-in-the-arse, and then became a labour-of-love! There were many occasions when I'd had enough and walked away from it for a couple of months, but in the end all of that has got me to this milestone.

I hope this drums up intereset and some bright people can continue developing it.
Join the Atari PiSTorm Discord channel ```https://discord.gg/KEtg2QfxQE```

There is a lot of potential with performance. 
- [ ] Direct access needs developing; with that will come huge performance increases. 

Then add-ons can be developed, such as 
- [x] WiFi networking [implemented]
- [x] Ethernet - the Pi's RJ45 port works alongside the PiStorm bus [implemented]
- [x] Real ACSI bus devices and real floppy drives / Gotek - CPLD bus arbitration, firmware 0.83a+ [implemented]
- [x] The ST's own reset button restarts the emulator - CPLD firmware 1.0b [implemented]
- [x] DMA Sound [implemented]
- [x] FDD Emulation [implemented]
- [x] Host MP3 playback via NatFeats (mixed with ST sound, SDL3) [implemented]
- [x] A/V screen recording (hardware H.264 + sound, see capmux.sh) [implemented]
  - press `r` in the emulator's terminal to start, `r` again to stop (stops by
    itself after 4 hours or with under 512 MB free); then `./capmux.sh --latest`
    makes the .mkv
  - `PISTORM_REC_FPS` (25), `PISTORM_REC_VB` (bits/s, 4000000);
    `PISTORM_REC_MODE=mjpg` or `png` record without the hardware encoder
- [x] Host VIDEO playback via NatFeats - MP4/MKV/AVI, hardware H.264, own DRM overlay plane (see [doc/VIDEO.md](doc/VIDEO.md)) [implemented]
- [x] Falcon Videl + SuperVidel on HDMI - Falcon/SV modes, video RAM, SuperBlitter, XBIOS TSR (see [doc/PSVIDEL.md](doc/PSVIDEL.md)) [implemented]
- [x] Falcon DSP56001 + sound matrix/DMA on HDMI - clean-room 56001 core, host port, SSI, CODEC (see platforms/atari/falcon/README.md) [implemented]
- [ ] Additional SVGA Cards
## Documentation
Everything beyond this README is in [`doc/`](doc/):

| Document | What it covers |
|---|---|
| [INSTALL-README.md](doc/INSTALL-README.md) | the installer (`install-full.sh`), file layout, the setup page |
| [STL.md](doc/STL.md) | STL, the ST Launcher the machine boots into: the desktop of builds, settings, file manager, *My Machine* |
| [PSCTRL-CFG.md](doc/PSCTRL-CFG.md) | `psctrl.cfg`, key by key |
| [PERF-TUNING.md](doc/PERF-TUNING.md) | performance tuning |
| [GAME-TIMING.md](doc/GAME-TIMING.md) | Games and demos timed to the 68000: the `[games]` build, the governor, beam-timed raster handlers, diagnostics |
| [SMALL-BOARDS.md](doc/SMALL-BOARDS.md) | Pi 3A+ / Zero 2 W (512 MB, BCM2837): findings, budget, recovery |
| [VIDEO.md](doc/VIDEO.md) | host video playback (VIDPLAY NatFeat) |
| [PSVIDEL.md](doc/PSVIDEL.md) | Falcon Videl and SuperVidel on HDMI |
| [FALCON-DSP.md](doc/FALCON-DSP.md) | Falcon DSP56001 and sound matrix |
| [ACSI-DESIGN.md](doc/ACSI-DESIGN.md) | emulated ACSI hard-disk targets |
| [NATFEATS.md](doc/NATFEATS.md) | Native Features |
| [GAMEPAD_README.md](doc/GAMEPAD_README.md) | USB/Bluetooth game controllers as joysticks |
| [KBD_USB_README.md](doc/KBD_USB_README.md) | USB/Bluetooth keyboard and mouse |
| [PSCTRL-DESIGN.md](doc/PSCTRL-DESIGN.md) | PSCTRL design notes |
| [PSMON-DESIGN.md](doc/PSMON-DESIGN.md) | PSMON design notes |
| [STBOX-DESIGN.md](doc/STBOX-DESIGN.md) | STBOX design notes |
| [STBOX-METAL.md](doc/STBOX-METAL.md) | stboxmetal: an ST in the Pi driving the real ST's Shifter, YM and IKBD |

## Requirements
This is not for newbies, a good amount of linux development knowledge is needed.
At some point I will include binaries for those technically challanged ;)

### Hardware
Development has been done on a Raspberry Pi4 with 2GB and various ATARI platforms - STfm, STe, MST 

**Raspberry Pi 5 has been tested and works.**[^pi5] CoreMark is about 2700 at the stock 2.4 GHz (a Pi 4 gives about 1090 at 1.5 GHz, about 1530 at 2.1 GHz). Build it with `make PIMODEL=PI5` (install-full.sh does this for you), and boot the 4K-page kernel - `kernel=kernel8.img` in config.txt, which the shipped `configs/config.txt` block sets under `[pi5]` - the Pi 5's default kernel uses 16K pages and the JIT protects its memory in 4K pages.

**Raspberry Pi 3B and 3B+ are supported** - both have 1 GB RAM. Build it with `make PIMODEL=PI3` (install-full.sh does this for you).

**Raspberry Pi 3A+ and Zero 2 W (512 MB) work**, with limits - see [SMALL-BOARDS.md](doc/SMALL-BOARDS.md). **APJ-OS is not for the Pi 3 or the Zero 2 W.** Tested on a 3A+ in a Mega ST.

**The tickless kernel.** On a Pi 4, 3B, 3A+ and Zero 2 W, `install-full.sh` also tunes the OS (`tools/pi4-tune.sh`) and boots a tickless (`nohz_full`) build of Raspberry Pi OS's own kernel, downloaded from this repo's release `nohz-kernel-6.18.50`, beside the stock one. It keeps the kernel's timer tick off the emulator's cores; `NOHZ=0` skips it. See [INSTALL-README.md](doc/INSTALL-README.md).
You will need either a PiSTorm board (Amiga A500) for DIL 68pin CPUs (STfm, MST) or a custom designed STe board available online or from Discord pistorm atari channel Users.
### CPLD firmware - 0.83a or later required, 1.1b recommended
> **This tree needs PiSTorm CPLD firmware 0.83a (rev $253) or later. Older firmware is obsolete and will not work.**

The Pi<->CPLD protocol changed (single strobe) and the firmware now does real 68000 bus arbitration, which is what lets the ST's own DMA chip work: real ACSI hard disks and real floppy drives / Gotek. The emulator checks the firmware revision at start-up and refuses to run on anything older.

The bitstreams ship in `rtl/`. The Verilog source is included for the 1.1b builds (`pistormSXB_devEPM240_1.1b.v`, `pistormSXB_devEPM570_1.1b.v`):

| Bitstream | Firmware | What it adds |
|---|---|---|
| `EPM240_bitstream_dev_1_1b.svf` | **1.1b** (fwrev `$421`) - recommended | everything in 1.0b, plus 68000-style bus-cycle start (decided on a falling edge, AS on the rising edge) and stricter arbitration (no cycle start once BR is seen, BG held until our AS is up): no MFP bus errors during ACSI / floppy DMA |
| `EPM570_bitstream_dev_1_1b.svf` | **1.1b** for boards with an EPM570 CPLD (fwrev `$521`) | the same logic and pinout as the EPM240 1.1b; use this one if your board carries an EPM570 |
| `EPM240_bitstream_dev_1_0b.svf` | 1.0b (first beta, rev 256, fwrev `$420`) | everything in 0.83a, plus the ST's RESET line to the Pi on GPIO4: pressing the ST's reset button restarts the emulator (see below) |
| `EPM240_bitstream_dev_253.svf` | 0.83a (rev $253) - minimum | single-strobe protocol, bus arbitration |

Flash one of them:
>cd ~/pistorm-atari-jit
sudo rtl/pistormflash -s rtl/EPM240_bitstream_dev_1_1b.svf     # EPM240 boards
sudo rtl/pistormflash -s rtl/EPM570_bitstream_dev_1_1b.svf     # EPM570 boards

then power-cycle the ST. On start-up the emulator reports `[INIT] PiSTorm firmware EPM240 1.1b` (`EPM570 1.1b` on an EPM570, `EPM240 1.0b`, or `0.83a` for the 253 bitstream).

#### ST reset button (firmware 1.0b and later, EPM240 or EPM570)
With 1.0b the CPLD drives GPIO4 low while the ST holds its RESET line low (reset button or the ST's own power-on reset - never for a reset the emulator itself issues). The ST's chips have just been reset under the running emulator, so the emulator stops cleanly, waits for the button to be released (up to 10 s), exits with code 42 and is relaunched - the same restart as Ctrl+Alt+Undo - and the ST boots afresh.

At start-up the emulator says whether it is watching the pin:
- `[MAIN] ST reset button sensing: on (GPIO4)`
- `[MAIN] ST reset button sensing: off (CPLD firmware has no RESET pin - needs 1.0b)` - 0.83a firmware; GPIO4 is not read
- `[MAIN] ST reset button sensing: off (PISTORM_RESET_PIN=0)` - turned off by the environment variable

### Software
Development used Raspberry Pi OS Lite - Trixie build 64bit AARCH64. This is mandatory for JIT.
#### Building
For those interested in looking at the source, building and developing, fill your boots...
The JIT engine is a clone of the amiberry project, chosen because it was developed for ARM 64bit and included hardware FPU. I did look at aranym; got the JIT interpreter running, but could not get the compiler running. However, I am using NatFeats from Aranym.

##### Preperation
Before starting the process in earnest, make sure your O/S is current.
>sudo apt update
sudo apt upgrade

As is always the case, you must install a bunch of packages and libraries to build the binaries.
>sudo apt install build-essential g++ make pkg-config cmake git libsdl3-dev libmpg123-dev libjpeg-dev libdrm-dev libslirp-dev zlib1g-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev libpoppler-glib-dev libcairo2-dev poppler-data fonts-urw-base35 libasound2-dev ffmpeg cifs-utils

*(**install-full.sh** installs exactly this list for you. **libzstd-dev** and **libcurl4-openssl-dev** used to be listed here and are not used by anything - dropped. **cifs-utils** is for mounting a media share from a NAS or PC; see [doc/INSTALL-README.md](doc/INSTALL-README.md).)*

##### Clone
Everything is ready to clone this repository
>cd ~
>git clone https://github.com/gotaproblem/pistorm-atari-jit.git

This creates the **pistorm-atari-jit/** directory.

##### Build
To build, simply make. Be warned first build from clean will take over 20 minutes!
>make clean
make PIMODEL=PI4

PIMODEL isn't actually needed for PI4, but it's included for clarity if and when PI3 builds start

##### Optional - hardware HEVC for video playback
Everything plays out of the box: H.264 in hardware, the rest in software. Hardware **H.265/HEVC** additionally needs the rpivid decoder enabled in the kernel, and an FFmpeg carrying the V4L2 Request API hwaccels, which Debian does not ship.
>echo 'dtoverlay=rpivid-v4l2' | sudo tee -a /boot/firmware/config.txt

Reboot, then
>make ffmpeg
make

**make ffmpeg** fetches a prebuilt tarball into **ffmpeg/** if one has been published for your Debian release and architecture, and otherwise builds it from source - 40 to 90 minutes on a Pi 4. Nothing is installed system-wide and nothing is added to the linker cache: trixie ships the same FFmpeg *version*, so the library filenames are identical and only an rpath keeps the two apart. To see which one you have:
>make ffmpeg-status
ldd ./emulator | grep libav

See **[doc/VIDEO.md](doc/VIDEO.md)** for the full story, including how to publish a build for other people.

## Configuring
Run the installer to build the file tree and copy files into place (see **[doc/INSTALL-README.md](doc/INSTALL-README.md)**)
>./install-full.sh

> **⚠ APJ-OS is not for the Pi 3 (3B, 3B+, 3A+) or the Pi Zero 2 W.** These
> boards run the emulator - TOS/EmuTOS, games and demos - but not the APJ-OS
> distribution (FreeMiNT/XaAES, the `[apj-os]` build). Use a Pi 4.

For the complete **APJ-OS** distribution (this emulator plus FreeMiNT/XaAES, the Bespoke Desktop, the PS GEM apps and a ready Atari boot disk) see [gotaproblem/apj-os](https://github.com/gotaproblem/apj-os): a flashable SD-card image, or `install.sh` on stock Raspberry Pi OS Lite, which runs this installer for you.

Reboot at this point

## Running
>cd pistorm-atari-jit

### Step 1
A good starting point for your confidence is to make sure the PiSTorm hardware is talking between the Pi and Atari
>sudo ./ataritest --reset
sudo ./ataritest --memory tests=rw

If the tests fail then there is no point in continuing until the hardware issues are resolved.

### Step 2
The configuration is one file, **../configs/psctrl.cfg** (the installer puts it there from `configs/psctrl.cfg.default`). It holds a `[psctrl]` block and one `[section]` per **build** - a build is a complete machine. Two come ready: `[gem]` (a plain TOS/EmuTOS desktop on the ST video) and `[apj-os]` (FreeMiNT + XaAES + fVDI on HDMI). The file is annotated.

You do not have to edit it by hand: **STL**'s settings window does that (Step 3), and shows every key the emulator accepts with its choices. **[doc/PSCTRL-CFG.md](doc/PSCTRL-CFG.md)** documents every key. The first start also adds **My Machine** (`[my-machine]`): your real ST, run on its own chips by stboxmetal ([doc/STBOX-METAL.md](doc/STBOX-METAL.md)).

### Step 3
So the tests pass, run the emulator through its launcher (it asks for sudo itself and relaunches on a Restart from the taskbar)
>sh run-pistorm.sh

**STL** comes up first, on the ST monitor (and HDMI if you turn it on): a desktop with one icon per build. Double-click or `Enter` launches one full screen; Ctrl+Alt+Undo in the build comes back to STL. Right-click an icon (or `F2`) for its settings, rename, duplicate or delete; `F3` is a file manager for the Pi's folders and disk images; `F8` shows what the real machine is. **[doc/STL.md](doc/STL.md)** has it all. `make` builds STL with the emulator; without `./stl` (or with `PISTORM_STL=0 sh run-pistorm.sh`) the older **setup page** comes up instead ([doc/INSTALL-README.md](doc/INSTALL-README.md#the-setup-page)).

Stopping the emulator (Ctrl+C, `sudo systemctl stop pistorm`) leaves a black screen on the ST and HDMI saying how to start it again. A flat single-machine .cfg (the old **atari.cfg** style) still works with `./emulator --config`, and has no page.

And that is pretty much it... Over to you to enjoy

## TODO
### configuration switches

### Regression test package (run automatically on every new branch)
One command that answers "did I break anything?" before hardware time
is spent. Pieces that already exist and want gathering: the acsi_test
57-check harness, ataritest's memory/acsi suites, the host-side .hfs
wrapper unit test, gcc/g++ -fsyntax-only sweeps of the heavy TUs. Add:
a boot-smoke matrix over the cfg axes that keep biting (cpu 68000/030/
040 x jit on/off x mmu on/off x machine st/ste - boot EmuTOS to
desktop, assert hz200 advancing and no EXCRING fault-class entries),
and an interrupt-storm soak (scripted mouse-motion flood + a Timer A
replay workload) since storms found the last three bugs. Wire as a
make target (make check) plus a git hook or branch script so it runs
without being remembered.

### Unified virtual interrupt controller (design debt)
Virtual interrupt sources have grown organically and each carries its
own copy of the same machinery: kbd_usb keeps IERB/IMRB/ISRB/VR
shadows and its own gating (added after the Petra/Paula stack-overflow
corruption - the virtual channel ignored in-service semantics);
dmasnd_mfp_snoop keeps a second, independent MFP shadow and its own
virtual IACK vector; mfp_note_eoi_write is a third EOI observer in
pistorm_natmem; intlev_ack in jit_glue hand-orders virtual sources
ahead of the real-bus IACK; and the FDD VBL tick rides inside the IPL
task. Consequences: per-source bugs in logic that should exist once
(the in-service fix landed in kbd_usb only - dmasnd's virtual channel
has the same class of hazard), MFP register shadows that can disagree,
and no single place that understands channel priority across real and
virtual sources.
Wanted: one virtual-MFP module owning a single register shadow
(IERA/B, IMRA/B, ISRA/B, VR fed from both write dispatchers), one
arbiter merging the real IPL pins with all virtual channels in MFP
priority order, one IACK resolver, and one host-side timed-event queue
for periodic ticks (FDD VBL, dmasnd frames, future timers) instead of
per-subsystem timing. Migrate kbd_usb and dmasnd onto it first; the
per-source shadows and special cases then delete.

### JIT + MMU via the Pi's own ARM MMU (idea)
The emulated MMU (`mmu enabled`) is interpreter-only: UAE's JIT emits
direct loads/stores with guest address == physical address baked in, so
per-access translation can't be interposed (a QEMU-style software TLB
would be a redesign of the JIT's memory layer). But those direct
accesses already pass through the Pi's ARM MMU on their way to natmem.
For coarse, mostly-static guest mappings - Basilisk II's remapped page
0 is the canonical case - the guest's translation could be mirrored
into host mappings with mmap/mremap aliasing: remap the host page
backing the guest page, JIT'd code lands in the right place at zero
per-access cost, invalid pages arrive as SIGSEGV (which the JIT already
catches) to be turned into guest bus errors. Constraints: guest and
host page size must match (both 4K on Pi4), only worth it for guests
that set up translation once and leave it alone (not MiNT per-process
memory protection churn), and the SIGSEGV -> precise 68040 bus-error
frame plumbing is the hard part. Would give Basilisk-class guests full
JIT speed WITH real translation.

## Known Issues
~~68000, 68010 are not supported~~
~~GEM based games can not be played, they will likely run, but you will not see a meaningful native Atari screen output~~
~~Bus Arbitration is not working so Blitter, FDD, external ACSI bus devices will not work at the moment.~~
Bus arbitration works with CPLD firmware 0.83a or later: external ACSI bus devices and the ST's floppy drive (real drive or Gotek) work. HDDRIVER partitions, installs and boots from a real ACSI drive. With firmware 1.0b and older, an MFP register read by the Pi that collides with the DMA chip taking the bus came back as a bus error (the GLUE timing out a cycle begun after BR, or the GLUE taking the bus mid-cycle); the emulator repeats such a read. Firmware 1.1b starts bus cycles like a 68000 and does not provoke either, so with 1.1b these retries do not happen. Under TOS 2.06 the drive LED stays on for a few seconds while the boot driver loads: that is TOS 2.06's own DMA read routine, which waits two 200 Hz ticks (10-15 ms) after every command byte, exactly as on a real ST.
The high performance in a Mint environemnt may result in keyboard beeping - press the INSERT key to stop it

[^pi5]: The current Atari PiSTorm JIT project will not pursue Pi5 development. The project remains Pi4 with support for Pi3B. Pi5 is included now as an experiment for anyone wishing to investigate.
