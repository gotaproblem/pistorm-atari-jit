# PiSTorm Atari JIT — Installer (`install-full.sh`)

`install-full.sh` sets up a Raspberry Pi to run the PiSTorm Atari JIT emulator.
It installs dependencies, lays out the runtime file tree, safely merges the
required boot-firmware settings, and can optionally build the emulator, make it
auto-start on boot, and share its folders over the network.

The script is **idempotent** — running it twice does no harm — and ships with a
clean **`--uninstall`** that reverses every system change.

---

## Requirements

> **⚠ APJ-OS is not for the Pi 3 (3B, 3B+, 3A+) or the Pi Zero 2 W.** These
> boards run the emulator - TOS/EmuTOS, games and demos - but not the APJ-OS
> distribution (FreeMiNT/XaAES, the `[apj-os]` build). Use a Pi 4.

- **64-bit OS (aarch64).** The JIT backend is AArch64-only — a 32-bit OS can
  neither build nor run it. **The installer aborts if the OS isn't 64-bit.**
- **Raspberry Pi 4 or Raspberry Pi 5.**[^pi5] The Pi 5 is tested and works (CoreMark
  about 2700 at its stock 2.4 GHz); the installer builds it with
  `PIMODEL=PI5` and the shipped `config.txt` block boots it on the 4K-page
  kernel the JIT needs.
- **Raspberry Pi 3B / 3B+** (1 GB RAM), **Pi 3A+ and Pi Zero 2 W** (512 MB) are
  supported too. The 3A+ is tested, in a Mega ST; the 512 MB boards have limits
  (see [SMALL-BOARDS.md](SMALL-BOARDS.md)) and must not build the emulator
  themselves - build it on a Pi 4 and copy `emulator` across (`BUILD=0`).
  **They cannot run APJ-OS** (see the notice above).
- **Raspberry Pi OS Lite (64-bit)** — a fresh install is fine and recommended.
- **No desktop environment.** PiSTorm JIT can't run with a desktop: the
  compositor holds the display/DRM master (so `native_hdmi`/KMSDRM can't get the
  console) and steals the isolated CPU cores. Use **Lite**, or let the installer
  switch you to console boot.
- **PiSTorm board fitted to a real Atari ST/STe, with CPLD firmware 0.83a
  (rev $253) or later.** Older firmware is obsolete: the Pi<->CPLD protocol
  changed and the emulator refuses to start on it. **1.1b** is recommended:
  1.0b's ST RESET line on GPIO4 (the ST's reset button restarts the
  emulator) plus 68000-style bus-cycle start and stricter arbitration, so
  the Pi's MFP reads never collide with ACSI / floppy DMA. Flash a
  bitstream from `rtl/`, then power-cycle the ST:

  ```
  cd ~/pistorm-atari-jit
  sudo rtl/pistormflash -s rtl/EPM240_bitstream_dev_1_1b.svf   # 1.1b (recommended)
  sudo rtl/pistormflash -s rtl/EPM570_bitstream_dev_1_1b.svf   # 1.1b, boards with an EPM570 CPLD
  sudo rtl/pistormflash -s rtl/EPM240_bitstream_dev_1_0b.svf   # 1.0b
  sudo rtl/pistormflash -s rtl/EPM240_bitstream_dev_253.svf    # 0.83a (minimum)
  ```

  `pistormflash` runs on a Pi 3, Pi 4 or Pi 5 (it finds the board's GPIO
  block itself; the JTAG pins are GPIO 24-27 on all of them). Stop the
  emulator first. `sudo rtl/pistormflash -c` only reads the JTAG chain - it
  should list one Altera device - and is a safe first check on a new setup.
  Its source is in `rtl/pistormflash-src` (Lib(X)SVF, ISC licence; `make`
  there rebuilds it).

  The emulator prints `[INIT] PiSTorm firmware EPM240 1.1b` (`EPM570 1.1b` on
  an EPM570; or `1.0b`,
  `0.83a`) at start-up, and with 1.0b or later `[MAIN] ST reset button
  sensing: on (GPIO4)`.
- Run as your **normal user** (the script calls `sudo` itself; do **not** run it
  as root).
- For the HDMI screen-mirror, a monitor on the **Pi's** HDMI, must be connected at boot.

### Pre-flight checks

Before touching anything, the installer verifies:

| Check              | If it fails                                                       |
|--------------------|------------------------------------------------------------------|
| 64-bit (`aarch64`) | **Aborts** — re-install with 64-bit Raspberry Pi OS.              |
| Pi model           | Warns on anything that is not a **Pi 4 / Pi 400 / CM4, Pi 5 / Pi 500 / CM5 or Pi 3B / 3B+**. The JIT is tested on the Pi 4 and the Pi 5; the Pi 400/CM4 and Pi 500/CM5 use the same chips but have not been tried. It is a warning, not an abort. |
| RAM                | Warns if low, suggesting `make HEAVY_OPT=-O0` / swap for building. |
| Desktop present    | Offers to disable it (console boot); **aborts** if you decline (`KILLGUI=1` to auto-disable). |

---

## Quick start

```bash
cd pistorm-atari-jit
chmod +x install-full.sh
./install-full.sh
```

You'll be asked whether to tune the OS for the emulator, boot the tickless
kernel, build the emulator, install the auto-start service, and create a Samba
share. Then:

```bash
sudo reboot
```

### Non-interactive install

Answer the optional prompts up front with environment variables:

```bash
BUILD=1 SERVICE=1 SAMBA=0 ./install-full.sh
```

A question with no variable set and no terminal to ask in (run over `ssh host
'./install-full.sh'` without `-t`, or with its input piped) takes its default;
the installer says so once at the first one. At the end it lists every
optional step with its answer and where the answer came from (asked, set, or
the default). If a step fails and the installer stops early, it prints that
list then too - the last line is how far it got.

| Variable       | Effect                                              | Default |
|----------------|-----------------------------------------------------|---------|
| `TUNE=1`       | Tune the OS for the emulator (`tools/pi4-tune.sh`, see below) | prompt (yes) |
| `NOHZ=1`       | Boot the tickless kernel (see below); `NOHZ=0` keeps the stock kernel | prompt (yes) |
| `NOHZ_PKG=`    | A local tickless-kernel package to install instead of downloading it | looked for in `../nohz-build/`, `tools/nohz-kernel/`, `../` |
| `NOHZ_URL=`, `NOHZ_SHA256=` | Download it from elsewhere / expect another checksum | the GitHub release / the pinned value |
| `BUILD=1`      | Run `make` (auto-detects Pi model)                  | prompt  |
| `SERVICE=1`    | Install the systemd auto-start unit                 | prompt  |
| `SAMBA=1`      | Install + configure the Samba share                 | prompt  |
| `CADGUARD=1`   | Mask the Ctrl+Alt+Del console reboot                | prompt (yes) |
| `WEB=1`        | Install the psweb browser engine (WPE WebKit)       | prompt (no) |
| `MACFIX=1`     | atariclean + nightly timer + Samba Apple settings   | prompt (yes) |
| `KILLGUI=1`    | Disable the desktop and switch to console boot      | prompt (declining **aborts**) |
| `PISTORM_CFG=` | Config the auto-start service launches              | `psctrl.cfg` |
| `APJOS_VERSION=` | Write `atari-share/APJOS.VER` (the taskbar's "APJ-OS v…" cell) | unset = file left alone |

`APJOS_VERSION` is normally passed in by the APJ-OS distribution
(`apj-os/install.sh` and its SD-image build, from `apj-os/VERSIONS`), not
typed by hand.

The script also runs unattended inside a chroot of a stock Raspberry Pi OS
image — that is how the APJ-OS SD image is built. `systemctl enable`/`mask`
work offline there; start/restart are skipped by systemctl itself.

Any of these set to `1`/`y`/`yes` means yes; anything else means no. Unset means
prompt on a TTY, or take the default when there is no TTY.

### Other commands

```bash
./install-full.sh --help        # usage
./install-full.sh --uninstall   # reverse all system changes
```

---

## What it does

### 1. Dependencies

Installs the build **and** runtime libraries (the `-dev` packages pull in the
runtime libs, so a prebuilt binary works too):

```
build-essential  g++  make  pkg-config  cmake  git
libsdl3-dev      audio backend (see note below)
libmpg123-dev    host MP3 decode — the MP3PLAY NatFeat
libavformat-dev  libavcodec-dev  libavutil-dev
libswscale-dev   libswresample-dev
                 host video decode — the VIDPLAY NatFeat. The Makefile
                 refuses to build without these
libpoppler-glib-dev  libcairo2-dev
                 host PDF rendering — the PSPDF NatFeat (PDFGEM). The
                 Makefile refuses to build without these
poppler-data     CJK and other encoding tables for Poppler (runtime)
fonts-urw-base35 the standard 14 PDF fonts, for documents that do not
                 embed theirs (runtime; without it they render in DejaVu)
libdrm-dev       KMS/DRM display and the video overlay plane
libjpeg-dev      MJPEG frames in avrecord.c (screen capture)
zlib1g-dev       PNG screendumps, written in-process
libslirp-dev     user-mode networking (optional at build time)
libasound2-dev   ALSA backend, needed only if SDL3 is built from source
ffmpeg           the command-line tool, used only by capmux.sh to mux a
                 finished capture
cifs-utils       mounting a share from a NAS or PC — see below
```

`libsdl3-dev` comes from apt on trixie. On an older image the package does not
exist, so the installer builds SDL3 from source once (that is what `cmake` and
`libasound2-dev` are for).

`samba` and `samba-common-bin` are installed **only** if you choose the share
option.

> Nothing in the emulator shells out to `ffmpeg`. Video decode is in-process
> through `libav*`; screendumps are PNGs written directly. The `ffmpeg` binary
> is there purely for `capmux.sh`.

For **hardware HEVC** the distro `libav*` is not enough — see `VIDEO.md`.

### 2. Runtime file tree

Created next to the repo (won't overwrite anything that already exists):

```
<parent>/
├── roms/            EmuTOS is installed here; add your own TOS ROM here too
├── configs/         psctrl.cfg - the one config: [psctrl] + a section per build
│                    (PSCTRL-CFG.md documents every key; atari.cfg is the old flat file)
├── dkimages/
│   └── fdd/         720k.st blank floppy; put disk/game images here
├── atari-share/     point a HOSTFS drive here (APJ-OS uses S:). The natural
│   │                place to mount a media share from another machine - see below
│   ├── APJOS.VER    APJ-OS version, read by the taskbar (only with APJOS_VERSION)
│   ├── Downloads/   WEBGEM downloads (only with WEB=1)
│   └── apj-os/
│       ├── natfeats/   the GEM programs - see the list below
│       ├── STBox/      STBOX.PRG and its .st/.msa game images
│       └── bg/         desktop wallpaper
└── screendumps/     screenshots
```

The GEM programs come from `configs/gem-binaries/` and are copied from a
**named list**, so a missing one is reported rather than silently skipped.
A re-run after `git pull` replaces older copies (`cp -u`) but never one you
built yourself more recently.

| Program | What it is |
|---|---|
| `PSCTRL.ACC` / `.PRG` | PiSTorm control panel: settings, JIT, benchmarks, restart/shutdown |
| `PSMON.ACC` / `.PRG`  | Pi monitor: temperature, throttle, CPU and JIT load |
| `MP3GEM.PRG`  | MP3 player (host decode, MP3PLAY NatFeat) |
| `VIDGEM.PRG`  | Video player (host/VPU decode, VIDPLAY NatFeat) |
| `PDFGEM.PRG`  | PDF viewer (host poppler, PSPDF NatFeat) |
| `WEBGEM.PRG`  | Web browser (needs `WEB=1` on the Pi) |
| `DOSGEM.PRG`  | DOS games window (needs `DOS=1` on the Pi) |
| `PSCLEAN.PRG` | Removes Mac/SMB litter from Atari drives |
| `FVDIMODE.PRG` / `.ACC` | fVDI resolution and colour-depth switcher |
| `FVDICON.PRG` | TOS VT52 console on the fVDI screen - goes in the AUTO folder |
| `PSVIDEL.PRG` | Arms the PSVIDEL (Falcon Videl on HDMI) - goes in the AUTO folder |
| `ARANYM.SYS`  | Patched fVDI driver (32-bit video in Basilisk II) - copy it over `C:\GEMSYS\ARANYM.SYS` in APJ-OS yourself, keeping the old one, and restart |
| `STBOX.PRG`   | A sandboxed ST in a GEM window (installed to `apj-os/STBox/`) |

The installer also sets up two first-boot helpers used by the APJ-OS SD
image, both harmless on an existing system: **`apj-wifi`** (edit `wifi.txt`
on the FAT boot partition before first boot; it is applied and renamed
`wifi.txt.applied`) and **`apj-sshkeys`** (generates ssh host keys when
none exist).

### 3. Boot firmware — **merged, not overwritten**

`config.txt` and `cmdline.txt` are backed up **once** to `*-bak.txt`, then:

- The PiStorm block is **appended once** to `config.txt` (guarded — re-runs skip
  it), so your existing settings are preserved.
- The CPU-isolation kernel args (`isolcpus=2,3 …`) are **appended to the single
  `cmdline.txt` line**, only if not already present.

Nothing you had in those files is discarded.

### 3a. OS tuning — `tools/pi4-tune.sh` (Pi 3 / 3A+ / Zero 2 W / Pi 4)

Linux keeps cores 0-1 and the emulator gets cores 2-3 to itself: interrupts
and kernel work are moved off them at every boot (`pi4-tune-runtime.service`),
a few kernel arguments are added (`irqaffinity`, `nosoftlockup`, `audit=0`),
and services nothing here uses are disabled. The ones that held up the boot
were measured with `systemd-analyze` on a Pi 4 and a Pi 3A+:

| Turned off | What it cost at boot | Keep it with |
|---|---|---|
| cloud-init, once first boot has run | 4-5 s | `KEEP_CLOUDINIT=1` |
| nmbd (NetBIOS names; the Mac finds the share through avahi) | 3.5 s | `KEEP_NMBD=1` |
| e2scrub_reap (LVM snapshot clean-up) | 1.6 s | - |
| samba-ad-dc (AD domain controller) | 1.4 s | - |
| the serial console (`console=serial0,…`) | slows the kernel's boot | `KEEP_SERIAL=1` |

The full list, and the other `KEEP_*` switches (`KEEP_AVAHI`, `KEEP_SWAP`,
`KEEP_DOCKER`, `KEEP_WINBIND`, `KEEP_WIFI`), are at the top of the script.
The installer passes `KEEP_WIFI=1`, so an install never turns Wi-Fi off.
Inside a chroot (an SD image still to be flashed) cloud-init is kept, so the
Imager's first-boot setup (user, Wi-Fi, ssh) still happens on the card.

```bash
sudo tools/pi4-tune.sh            # dry run: shows what would change
sudo tools/pi4-tune.sh --apply    # apply, then reboot
sudo tools/pi4-tune.sh --status   # check the result after the reboot
sudo tools/pi4-tune.sh --revert   # put everything back, then reboot
```

### 3b. The tickless kernel — `tools/nohz-kernel/` (Pi 3 / 3A+ / Zero 2 W / Pi 4)

The stock kernel's 250 Hz timer tick lands on the emulation cores too, and it
shows: Defender of the Crown's bottom lines jittered until it was gone. The
tickless kernel is Raspberry Pi OS's own 6.18.50 kernel
(raspberrypi/linux `stable_20260911`), built with the Pi's own config and one
change, `NO_HZ_FULL` + `RCU_NOCB_CPU`; `nohz_full=2,3` in `cmdline.txt` (from
the shipped `configs/cmdline.txt`) then keeps the tick off cores 2-3. It is
tested on a Pi 4 and a Pi 3A+.

The installer downloads it from the GitHub release `nohz-kernel-6.18.50` and
installs it only if its SHA-256 matches the one pinned in `install-full.sh`;
a local package (`NOHZ_PKG`, `../nohz-build/`, `tools/nohz-kernel/`, `../`)
is used first. A download or install failure keeps the stock kernel and the
install carries on. It goes in beside the stock kernel, not over it:

- `/boot/firmware/nohz/` - `kernel8.img`, the device trees, `overlays/`;
- `/lib/modules/6.18.50-v8-nohz/`;
- a `[pi4]` / `[pi3]` / `[pi02]` block at the end of `config.txt`
  (`os_prefix=nohz/`, `kernel=kernel8.img`, `arm_64bit=1`,
  `cmdline=/cmdline.txt`), for each board the package has a device tree for.
  Any other board - and the Pi 5, which keeps its own kernel - boots stock.

After the reboot, `uname -r` says `6.18.50-v8-nohz` and
`cat /sys/devices/system/cpu/nohz_full` says `2-3`. To go back to the stock
kernel: `sudo tools/nohz-kernel/make-nohz-permanent.sh revert`, then reboot.

To build it yourself (in an arm64 Debian VM; about an hour), try it once
without touching `config.txt`, and make it permanent:

```bash
bash tools/nohz-kernel/build-nohz-kernel.sh           # in the VM
tar xzf nohz-kernel-6.18.50.tar.gz                     # on the Pi
sudo nohz-kernel-6.18.50/tryboot-nohz3.sh              # boots it once; power-cycle = stock again
sudo nohz-kernel-6.18.50/make-nohz-permanent.sh install
```

A new build is published by attaching its `.tar.gz` to the release and putting
the SHA-256 the build prints into `NOHZ_SHA256` in `install-full.sh`.

> **Pi 5: `kernel=kernel8.img`** (set under `[pi5]` in the shipped block). The
> Pi 5 boots a 16K-page kernel by default; the JIT protects its memory in 4K
> pages and needs the 4K-page kernel. If the PiStorm block was appended before
> this line existed, add it to the `[pi5]` section of `config.txt` by hand.

> **`gpu_mem=128` is a hard requirement on the Pi 4** (already set in the
> shipped `configs/config.txt`). The VideoCore H.264 decoder (VIDPLAY film
> playback) and encoder (screen recording) allocate their frame buffers from
> `gpu_mem`. With less (e.g. 32 MB) the decoder opens but never produces a
> frame: playback hangs silently, and killing it wedges the VPU decoder
> (`failed to create component ril.video_decode` in dmesg) until the next
> reboot. If films suddenly play green or not at all after "tuning" memory
> settings, check this first.

---

## Optional components

### Build the emulator

If you choose to build, the script detects your Pi model and runs
`make PIMODEL=…` — `PI4` for a Pi 4 / Pi 400 / CM4, `PI5` for a Pi 5 / Pi 500 /
CM5, `PI3` for a Pi 3, `PI02W` for a Zero 2 W, and `PI4` for anything it does
not recognise. A Pi 3B / 3B+ is supported; the Pi 3A+ and Zero 2 W (512 MB) are
**not** - the script still builds them, but the pre-flight check will already
have warned you.

You can always build later by hand:

```bash
make -C pistorm-atari-jit                  # Pi 4 (the default)
make -C pistorm-atari-jit PIMODEL=PI5      # Pi 5 - its GPIO is the RP1 chip, a different build
```

The build stops early with a list of any missing `-dev` packages rather than
burying you in compiler errors.

#### One SD card for a Pi 4 and a Pi 5

The two builds cannot share a binary - the bus code is compiled for one GPIO
block - but they can share a card. Keep the Pi 4 build where it is and put a
second checkout, built for the Pi 5, beside it:

```bash
git clone https://github.com/gotaproblem/pistorm-atari-jit.git ~/pistorm-atari-jit-pi5
make -C ~/pistorm-atari-jit-pi5 PIMODEL=PI5 -j2
```

`pistorm.service` still starts `~/pistorm-atari-jit/run-pistorm.sh`; on a Pi 5
that script hands over to `~/pistorm-atari-jit-pi5/run-pistorm.sh`
(`PISTORM_PI5_TREE=dir` for another place). Both use the same `configs/`,
ROMs and disk images. Keep the two checkouts on the same commit. A build run
on the wrong board stops at start-up and says which one it needs, instead of
driving a bus it cannot reach. The `[pi4]` / `[pi5]` sections of `config.txt`
already pick each board's kernel (the tickless kernel is Pi 4 only).

**Metal (`engine metal`, stboxmetal) is Pi 4 only.** It times its writes to
the real Shifter to one 500 ns bus slot; through the Pi 5's RP1 a bus write
takes 2.7-6.8 us (`beamtest`, 5 Dec 2026), so its calibration cannot succeed.
On a Pi 5, STL says so instead of launching a metal build, and the emulator
and `stboxmetal` refuse one at start-up. Every emulator build runs.

### Auto-start on boot (systemd)

Installs `/etc/systemd/system/pistorm.service`, which launches the emulator on
**tty1 as root** (the GPIO/DMA bus needs root; KMSDRM/`native_hdmi` needs the
console) and takes tty1 from the login prompt, appliance-style. It restarts on
failure. It runs `run-pistorm.sh`, so the emulator's exit codes act as when it
is started by hand: 42 (Restart, Ctrl+Alt+Undo, the ST's reset) relaunches it,
43 (Ctrl+Alt+Shift+Undo) shuts Linux down, 0 stops it. It starts as soon as
sound and Bluetooth are up - **not** after `multi-user.target`, which waits for
NetworkManager and Samba: on a Pi 3A+ that was 28.6 s into userspace, against
8.1 s now. Networking and the share come up while the emulator runs.
It uses `../configs/psctrl.cfg`. With `./stl` built (`make` builds it),
the machine boots into **STL**, the ST Launcher ([STL.md](STL.md)): a
desktop of the builds, and whatever it launches comes back to it. Without
`./stl`, or with `Environment=PISTORM_STL=0` in the unit, the **setup page**
comes up instead and boots the last build after its countdown (see below);
`countdown 0` in `[psctrl]`, or `--no-setup` in `ExecStart`, boots with no
page. `PISTORM_CFG=` at install time names a different file (a flat
single-machine .cfg has no page and no STL).

`~` in a .cfg (disk and floppy images, ROMs) means the home of the user
whose tree this is, never `$HOME`: under `sudo` that is `$SUDO_USER`, and
under the service - root, with no `SUDO_USER` - it is the owner of the
unit's `WorkingDirectory`, your checkout. Keep the checkout owned by your
user, or set `Environment=SUDO_USER=<you>` in the unit. (Before this, the
service resolved `~` to `/root`, so every `~/...` image failed to open.)

```bash
sudo systemctl start pistorm     # test now
journalctl -u pistorm -f         # watch its output
```

### Ctrl+Alt+Del reboots the Pi — disarm it

On the ST, **Ctrl+Alt+Del is the warm-reset combo**, so muscle memory will
produce it. But systemd binds that same combo on the Linux console to
**reboot the Pi**. If the USB keyboard isn't grabbed by the emulator at that
moment (F12 toggled off, `kbd usb nograb`, or the emulator not running), the
whole machine goes down mid-session. The installer offers to mask it; to do
it by hand:

```bash
sudo systemctl mask ctrl-alt-del.target      # console combo becomes a no-op
sudo systemctl unmask ctrl-alt-del.target    # undo
```

While the keyboard **is** grabbed, the combo never reaches Linux and acts as
a normal ST reset on the Atari — masking only removes the console trap.

### Samba share

Adds a guest-writable `[pistorm]` share pointing at the runtime tree so you can
drop games/images onto the Pi from another machine. **This is a home-LAN
convenience** — lock it down (real users / `smbpasswd`) if the Pi is on an
untrusted network.

---

## Mounting a share from another PC or NAS (for HOSTFS)

The Samba step above is the **server** side: it pushes the Pi's files out to
your desktop. This is the opposite direction — the Pi mounts a share **from**
another machine, so a library living on your PC or NAS shows up inside a HOSTFS
drive on the Atari.

That matters most for video. A handful of films is tens of gigabytes; nobody
wants a second copy of that on an SD card, and copying each one across before
watching it defeats the point. `cifs-utils` is installed for you.

### Where to mount it

A HOSTFS drive points at a real directory, so mount the remote share **inside**
`atari-share` as a subdirectory:

```
<parent>/atari-share/
├── apj-os/             the GEM programs, installed for you
└── media/              <- the mount point; the NAS appears here
```

The Atari then sees `MEDIA` as a folder on that drive, and nothing else needs
configuring.

**Mount the directory itself — do not symlink to a mount elsewhere.** HOSTFS
resolves paths on the guest's behalf, and a link pointing outside the drive's
root is exactly the sort of thing it is entitled to refuse.

### Setting it up

**1. Credentials, kept out of `/etc/fstab`.** fstab is world-readable; this
file must not be:

```
sudo install -m600 /dev/null /etc/samba/nas-credentials
sudo nano /etc/samba/nas-credentials
```

```
username=yourname
password=yourpassword
domain=WORKGROUP
```

**2. The mount point:**

```
mkdir -p ~/atari-share/media          # adjust to your <parent> path
```

**3. One line in `/etc/fstab`** — all on a single line:

```
//192.168.1.10/Media  /home/pi/atari-share/media  cifs  credentials=/etc/samba/nas-credentials,uid=1000,gid=1000,iocharset=utf8,file_mode=0664,dir_mode=0775,vers=3.0,nofail,_netdev,x-systemd.automount,x-systemd.idle-timeout=600  0  0
```

**4. Apply it:**

```
sudo systemctl daemon-reload
sudo mount -a
ls ~/atari-share/media
```

### What those options are actually for

| Option | Why it is there |
|---|---|
| `credentials=` | Keeps the password out of the world-readable fstab |
| `uid=` / `gid=` | CIFS has no shared user database, so ownership is decided at mount time. Use your own IDs (`id -u`, `id -g`) so files the Atari writes come back owned by you |
| `nofail` | **Do not skip this.** Without it, a NAS that is switched off stops the Pi booting — a miserable thing to debug on a headless machine |
| `_netdev` | Wait for the network before trying |
| `x-systemd.automount` | Mount on first access rather than at boot. If the NAS is off you get an empty directory instead of a hang |
| `x-systemd.idle-timeout` | Unmount after ten idle minutes, so a NAS that spins down does not leave a stale handle behind |
| `vers=3.0` | Modern SMB. Some elderly NAS boxes only speak `vers=1.0`; it works, but SMB1 is long deprecated and worth avoiding |
| `iocharset=utf8` | Sane handling of accented filenames |

### Checking it before blaming the emulator

```
findmnt ~/atari-share/media           # is it actually mounted?
dd if=~/atari-share/media/somefilm.mkv of=/dev/null bs=1M count=500
```

The second one is worth doing before concluding that video playback is broken.
It reports a throughput figure; compare that against the file's bitrate, which
`ffprobe` will tell you. 4K HEVC runs at roughly 50–80 Mbit/s — comfortable
over the Pi's wired (RJ45) Ethernet, marginal over Wi-Fi. Playback that stutters
at a *steady* rate is usually decode; playback that is fine and then hitches in
bursts is usually the network.

### Filenames

HOSTFS passes names through to the guest, so what survives depends on the
Atari's filesystem layer. Under MiNT, long names are fine. Under plain TOS you
get 8.3, and a film called `Some.Very.Long.Release.Name.2160p.HDR.mkv` will not
make the trip intact — rename it, or keep those files in a subdirectory you
browse from a MiNT-aware program.

### NFS instead

If the far end is Linux, NFS skips the credentials file entirely:

```
sudo apt install nfs-common
```

```
192.168.1.10:/export/media  /home/pi/atari-share/media  nfs  nofail,_netdev,x-systemd.automount  0  0
```

---

## The setup page

STL ([STL.md](STL.md)) has replaced the setup page as what the machine
boots into; the page is what comes up when `./stl` is not built or
`PISTORM_STL=0` is set (`PISTORM_STL=0 sh run-pistorm.sh`). Both read and
write the same file.

`configs/psctrl.cfg` is the one configuration file. It has a `[psctrl]` block
(the page's own keys: `countdown`, `boot`, the `rom_path` / `disk_path` /
`fdd_path` directories, the title-bar clock) and one `[section]` per
**build** - a complete machine. The installer's copy has `[gem]` and
`[apj-os]`. The emulator loads exactly one build; nothing is inherited
between them.

The page is drawn by the Pi on the ST's own video (and mirrored to HDMI, or
HDMI alone when no ST monitor answers) before the 68k boots, so it works with
the ST keyboard, a USB keyboard or a gamepad. It comes up with the builds
listed and a countdown on the one booted last; any key stops the countdown.

**Builds screen**

| Key | Does |
|-----|------|
| `Enter` | boot the build under the cursor |
| `E` | edit it |
| `N` | new build: type a name (it becomes `[name]`), then copy an existing build or start empty; opens in the editor |
| `D` | delete the build under the cursor (asks `Y/N`; the last build cannot go) |
| `S` | save |
| `C` / `M` | title-bar clock: 24- or 12-hour; day first (`29 Apr 2026`) or month first |
| `F12` (`Help` on the ST) | screen dump to `../screendumps/screendumpN.png` - on every screen. Both keys always work; the help line names `F12` when the build under the cursor has `kbd usb` on, `HELP` otherwise |
| `ESC` / pad X | leave the page (boots the last build); says so first if there are unsaved changes |

**Editor** - seven tabs (`Left`/`Right`): Machine, Video, Sound, Input,
Drives, Network, Tuning. Every key the emulator accepts is a row:

```
[x] cpu          68040
[ ] fpu          empty
[-] cpu_compatible empty        (gem only)
```

`[x]` the line is in the build, `[ ]` it is not written at all, `[-]` the
build cannot use it (wrong CPU, or a build the key does not apply to).
`Space` or pad Y ticks; `Enter` edits the value - a list to pick from, a
switch, a number with its range shown, or text. On the Drives tab the IDE and
ACSI slots 0-7 keep their numbers (`hdd 0:dk0.img`), floppy A: and the HostFS
letters sit below. `Enter` on an image slot (and on `rom` / `stbox_tos` on
the Machine tab) lists the files in `disk_path` / `fdd_path` / `rom_path` to
pick from, or lets you type a name. `Save` and `Boot now`
are the last two rows; `ESC` goes back to the builds screen. Booting saves
anything unsaved.

A build named `apj…` is treated as APJ-OS (it gets the `stbox_*` keys);
any other name is a GEM machine (it gets `monitor`, `shifter`,
`cpu_compatible`, ...).

**Skipping it:** `countdown 0` in `[psctrl]`, or `--no-setup` on the
command line (`sh run-pistorm.sh --no-setup`). `PISTORM_SETUP_TRACE=1`
prints every key and what it did, for a page that stops responding.

---

## Add your own ROM and games

The installer ships **EmuTOS** (GPL, freely distributable) as the default ROM.
To use a real Atari TOS instead, drop it in and point your build at it:

```
<parent>/roms/tos206uk.rom        # your own copy — NOT included/redistributable
<parent>/dkimages/…               # your own disk/game images
```

Then in the build (`configs/psctrl.cfg`, or the page's Machine and Drives
tabs) - bare names are looked for under `rom_path`, `disk_path` and
`fdd_path` from the `[psctrl]` block, which the installer's copy points at
the tree above:

```
rom tos206uk.rom
hdd 0:yourdisk.img
fdd A:yourfloppy.st
fdd B:otherside.st
```

The ST has two floppy drives and so does the emulation. A drive is named
by letter (`fdd A:` / `fdd B:`) or by number (`fdd 0:` / `fdd 1:`, the
form the setup page writes); a bare `fdd image` takes the next free
drive, A then B. Drive B has its own row on the Drives tab. A drive with
no image is left alone on the bus, so a real floppy drive on the ST still
answers in B: while an image is served in A:.

Real hardware on the ST's own ports works too: the CPLD firmware (0.83a or
later) does 68000 bus arbitration, so the ST's DMA chip runs real ACSI hard
disks and the real floppy drive or a Gotek. HDDRIVER (loaded from floppy)
partitions a real ACSI drive, installs itself on C: and boots from it.

---

## Display notes (`native_hdmi`)

- The Pi-side HDMI mirror needs `native_hdmi enabled` in your `.cfg`. It renders
  from the console via KMSDRM, so it must run from a **text console, not a
  desktop** (the auto-start service already handles this).
- Mirror smoothness is set by the `fps` config value (clamped **10–60**,
  default **25**). If the mouse looks sluggish on the HDMI copy, raise it:
  ```
  fps 60
  ```
  Higher `fps` costs more upload bandwidth; drop to `fps 50` if you see
  `[DISPLAY] render overrun` in the log. The real Atari monitor is native and
  unaffected.

---

## Uninstalling

```bash
./install-full.sh --uninstall
sudo reboot
```

This:

- stops, disables and removes `pistorm.service`, and restores the tty1 login;
- reverts the OS tuning (`tools/pi4-tune.sh --revert`: services, cloud-init,
  the runtime unit, sysctl);
- removes the tickless kernel's files (`/boot/firmware/nohz/`,
  `/lib/modules/6.18.50-v8-nohz`) once it is no longer the running kernel -
  right after the restore below it still is, so run `--uninstall` again after
  the reboot;
- removes the `psweb`, `atariclean`, `apj-wifi` and `apj-sshkeys` units and
  their programs in `/usr/local`;
- removes just the `[pistorm]` stanza from `smb.conf` and restarts Samba;
- restores `config.txt` and `cmdline.txt` from the `*-bak.txt` backups.

Your `roms/`, `dkimages/`, `configs/` and the built `emulator` are **left in
place**. For a full wipe, remove the runtime tree yourself.

> **Note:** uninstall restores the boot files from the backups the *installer*
> made. If you hand-edited `config.txt`/`cmdline.txt` after installing, those
> edits are reverted — the safe, predictable behaviour for a clean back-out.

---

## Distributing to others

If you package this for other people:

- **Do** include EmuTOS (GPL).
- **Do not** bundle Atari TOS ROMs or any games/disk images — they're
  copyrighted. Ship the empty `roms/`/`dkimages/` folders and let users add
  their own.

[^pi5]: The current Atari PiSTorm JIT project will not pursue Pi5 development. The project remains Pi4 with support for Pi3B. Pi5 is included now as an experiment for anyone wishing to investigate.
