#!/usr/bin/env bash
#
# PiSTorm ATARI JIT — installation helper (hardened / idempotent)
#
#   - installs build + runtime dependencies
#   - lays out the runtime file tree (won't overwrite existing files)
#   - MERGES the required /boot/firmware settings instead of clobbering them
#   - optionally builds the emulator and sets it to auto-start on boot
#   - optionally creates a Samba share for dropping games/images onto the Pi
#
# Safe to run more than once. Non-interactive use:
#   BUILD=1 SERVICE=1 SAMBA=0 WEB=1 MACFIX=1 ./install-full.sh
#
# Also runs unattended inside a chroot of a stock Raspberry Pi OS image
# (apj-os/tools/build-sd-image.sh does exactly that): systemctl enable/mask
# work offline there, and start/restart/daemon-reload are skipped by
# systemctl itself ("Running in chroot, ignoring request").
#
# cryptodad / hardened rewrite — 2026
#
set -euo pipefail

# --------------------------------------------------------------------------
# Locate ourselves. HERE = the repo (pistorm-atari-jit); ROOT = its parent,
# which holds roms/ configs/ dkimages/ ... so the emulator's "../" paths work.
# --------------------------------------------------------------------------
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
BOOT=/boot/firmware
[ -d "$BOOT" ] || BOOT=/boot                 # older Raspberry Pi OS layout

say()  { printf '\033[1;36m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[!]\033[0m %s\n'  "$*" >&2; }
die()  { printf '\033[1;31m[x]\033[0m %s\n'  "$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] && die "Run as your normal user (the script uses sudo where needed), not as root."
command -v sudo >/dev/null || die "sudo is required but not installed."
[ -d "$BOOT" ]          || die "No $BOOT — is this Raspberry Pi OS?"

# ask VAR "Prompt" DEFAULT(y|n)
#   honours env var $VAR (1/y/yes = yes); else prompts on a TTY; else uses default.
# Every answer is recorded (step_note) for the summary at the end - and,
# if the script stops early, for the one printed then (on_exit) - with
# where it came from: asked, a VAR= setting, or the default.
STEPS=()
NO_TTY_SAID=
step_note() { STEPS+=("$1|$2|$3"); }    # VAR yes|no|skip source
ask() {
  local var="$1" prompt="$2" def="${3:-n}" ans
  if [ -n "${!var:-}" ]; then
    case "${!var}" in
      1|y|Y|yes) step_note "$var" yes "set: $var=${!var}"; return 0 ;;
      *)         step_note "$var" no  "set: $var=${!var}"; return 1 ;;
    esac
  fi
  if [ -t 0 ]; then
    read -r -p "$prompt [$([ "$def" = y ] && echo 'Y/n' || echo 'y/N')] " ans || true
    local src=asked
    [ -z "$ans" ] && src="asked, Enter = default"
    case "${ans:-$def}" in
      y|Y|yes) step_note "$var" yes "$src"; return 0 ;;
      *)       step_note "$var" no  "$src"; return 1 ;;
    esac
  fi
  # no terminal (ssh without -t, input piped or redirected): say so once,
  # or every question silently takes its default
  if [ -z "$NO_TTY_SAID" ]; then
    NO_TTY_SAID=1
    warn "No terminal to ask in (the input is not a terminal): every question takes its default."
    warn "Choose with settings instead, e.g.  SERVICE=1 BUILD=1 ./install-full.sh  (see --help)"
  fi
  if [ "$def" = y ]; then step_note "$var" yes "default, no terminal"; return 0; fi
  step_note "$var" no "default, no terminal"
  return 1
}
step_label() {
  case "$1" in
    KILLGUI)  echo "desktop off, console boot" ;;
    TUNE)     echo "OS tuning (tools/pi4-tune.sh)" ;;
    NOHZ)     echo "tickless kernel" ;;
    BUILD)    echo "build the emulator" ;;
    SERVICE)  echo "auto-start on boot (pistorm.service)" ;;
    CADGUARD) echo "Ctrl+Alt+Del reboot off" ;;
    WEB)      echo "web browser engine (psweb)" ;;
    DOS)      echo "DOS games (psdos)" ;;
    SAMBA)    echo "Samba share" ;;
    MACFIX)   echo "atariclean + Samba for Macs" ;;
    *)        echo "$1" ;;
  esac
}
summary() {
  [ ${#STEPS[@]} -gt 0 ] || return 0
  echo "  Steps:"
  local e v a src
  for e in "${STEPS[@]}"; do
    IFS='|' read -r v a src <<<"$e"
    printf '    %-4s %-38s (%s)\n' "$a" "$(step_label "$v")" "$src"
  done
}
# A failing command stops the script (set -e) - often without an obvious
# message, and every step after it is silently not done. Say so, and what
# was reached.
INSTALL_MAIN=
on_exit() {
  local rc=$?
  if [ "$rc" -ne 0 ] && [ -n "$INSTALL_MAIN" ]; then
    {
      echo
      printf '\033[1;31m[x]\033[0m %s\n' "The installer stopped before the end (exit $rc): see the error above."
      echo "  The steps after the last one below were not reached - nothing after it was done."
      summary
    } >&2
  fi
}
trap on_exit EXIT

# Inside a chroot (the APJ-OS SD-image build) systemd is not running and
# `systemctl enable --now` refuses outright, so there units are only
# enabled; they start at the image's first boot. start/restart/stop are
# fine either way - systemctl ignores them in a chroot.
if systemd-detect-virt -q --chroot 2>/dev/null; then NOW=""; else NOW="--now"; fi

copy_once() {                                # src dst  (never overwrites dst)
  [ -e "$1" ] || { warn "missing $1 — skipped"; return 0; }
  [ -e "$2" ] || cp "$1" "$2"
}

# copy_newer src dst
#   For things we SHIP and expect to improve - the GEM programs. copy_once is
#   wrong for these, because a re-run after a git pull would leave the old
#   binary in place and the bug you just fixed still on the Atari. Plain cp is
#   also wrong: it would flatten someone's own build of the same name. `cp -u`
#   splits the difference by only copying when ours is newer.
copy_newer() {
  [ -e "$1" ] || { warn "missing $1 — skipped"; return 0; }
  cp -u "$1" "$2"
}

# --------------------------------------------------------------------------
# Uninstall: undo the *system* integration only. Your games/ROMs/configs and
# the built emulator are left in place (delete $ROOT yourself for a full wipe).
# --------------------------------------------------------------------------
uninstall() {
  say "Uninstalling PiSTorm system integration (user files are left untouched)"

  # systemd service
  if [ -e /etc/systemd/system/pistorm.service ]; then
    say "Removing systemd service + returning tty1 to the login prompt"
    sudo systemctl disable --now pistorm.service 2>/dev/null || true
    sudo rm -f /etc/systemd/system/pistorm.service
    sudo systemctl daemon-reload
    sudo systemctl start getty@tty1.service 2>/dev/null || true
  else
    warn "No pistorm.service — skipped"
  fi

  # Ctrl+Alt+Del guard
  if [ "$(systemctl is-enabled ctrl-alt-del.target 2>/dev/null)" = "masked" ]; then
    say "Re-enabling Ctrl+Alt+Del console reboot"
    sudo systemctl unmask ctrl-alt-del.target
  fi

  # the other units this script installs
  for u in psweb.socket psweb.service psdos.socket psdos.service \
           atariclean.timer atariclean.service \
           apj-wifi.service apj-sshkeys.service; do
    if [ -e "/etc/systemd/system/$u" ]; then
      say "Removing $u"
      sudo systemctl disable --now "$u" 2>/dev/null || true
      sudo rm -f "/etc/systemd/system/$u"
    fi
  done
  sudo rm -f /usr/local/sbin/apj-wifi /usr/local/bin/psweb /usr/local/bin/atariclean \
             /usr/local/bin/psdos
  sudo rm -rf /usr/local/lib/psdos
  sudo systemctl daemon-reload

  # Samba share
  if [ -e /etc/samba/smb.conf ] && grep -q '^\[pistorm\]' /etc/samba/smb.conf; then
    say "Removing Samba [pistorm] share"
    tmp="$(mktemp)"
    sudo awk '/^\[pistorm\]/{skip=1;next} skip&&/^\[/{skip=0} !skip{print}' \
        /etc/samba/smb.conf > "$tmp"
    sudo cp "$tmp" /etc/samba/smb.conf
    rm -f "$tmp"
    sudo systemctl restart smbd 2>/dev/null || true
  else
    warn "No [pistorm] Samba share — skipped"
  fi

  # the OS tuning (tools/pi4-tune.sh): services, cloud-init, runtime unit,
  # sysctl - before the boot files, which are restored from the older
  # pre-install backups just below
  if [ -d /var/backups/pi4-tune/orig ]; then
    say "Reverting the OS tuning (tools/pi4-tune.sh --revert)"
    sudo bash "$HERE/tools/pi4-tune.sh" --revert || warn "pi4-tune.sh --revert failed - see above"
  fi

  # Boot files — restore the pre-install backups (exact inverse of the merge)
  if [ -e "$BOOT/config-bak.txt" ]; then
    say "Restoring config.txt from backup"
    sudo cp "$BOOT/config-bak.txt" "$BOOT/config.txt"
  else
    warn "No config-bak.txt — leaving config.txt as-is"
  fi
  # the tickless kernel's files (config.txt above no longer selects them)
  if [ -d "$BOOT/nohz" ] || [ -d /lib/modules/6.18.50-v8-nohz ]; then
    say "Removing the tickless kernel ($BOOT/nohz, /lib/modules/6.18.50-v8-nohz)"
    if [ "$(uname -r)" = 6.18.50-v8-nohz ]; then
      warn "it is the running kernel - its files are kept until after the reboot; run --uninstall again then"
    else
      sudo rm -rf "$BOOT/nohz" /lib/modules/6.18.50-v8-nohz
    fi
  fi
  if [ -e "$BOOT/cmdline-bak.txt" ]; then
    say "Restoring cmdline.txt from backup"
    sudo cp "$BOOT/cmdline-bak.txt" "$BOOT/cmdline.txt"
  else
    warn "No cmdline-bak.txt — leaving cmdline.txt as-is"
  fi

  say "Uninstall done."
  echo "  Left in place: $ROOT (roms/ dkimages/ configs/ ...) and $HERE/emulator"
  echo "  Full wipe (careful — deletes your games/images):  rm -rf \"$ROOT\""
  warn "Reboot to apply the restored boot files:  sudo reboot"
}

# --------------------------------------------------------------------------
# Argument handling
# --------------------------------------------------------------------------
case "${1:-}" in
  -u|--uninstall) uninstall; exit 0 ;;
  -h|--help)
    cat <<EOF
PiSTorm Atari installer (idempotent).
  ./install-full.sh               install: deps + files + boot merges,
                                      then prompts for build / service / samba
  ./install-full.sh --uninstall   restore boot files, remove service + share
                                      (leaves your games/ROMs/configs alone)

Non-interactive env overrides (1/y/yes = yes, anything else = no):
  BUILD=1     build the emulator (make)
  SERVICE=1   auto-start on boot (pistorm.service)
  CADGUARD=1  mask Ctrl+Alt+Del console reboot (default yes)
  WEB=1       psweb + WPE WebKit browser engine
  DOS=1       psdos + DOSBox Pure (DOS games in DOSGEM, ~30 min build)
  TUNE=1      tools/pi4-tune.sh: Linux on cores 0-1, the emulator alone on
              2-3; unused services, cloud-init (after first boot) and the
              serial console off - default yes (Pi 3 / 3A+ / Zero 2 W / Pi 4);
              its KEEP_AVAHI, KEEP_NMBD, KEEP_SWAP, KEEP_DOCKER, KEEP_WINBIND,
              KEEP_CLOUDINIT, KEEP_SERIAL, KEEP_WIFI are passed on to it
  NOHZ=1      boot the tickless kernel (6.18.50-v8-nohz, tools/nohz-kernel)
              - default yes; NOHZ=0 keeps the stock kernel
  NOHZ_PKG=/path/nohz-kernel-6.18.50.tar.gz   a local package (default:
              looked for in ../nohz-build/, tools/nohz-kernel/ and ../;
              none there: downloaded from the GitHub release and checked
              against the SHA-256 pinned here, NOHZ_SHA256)
  NOHZ_URL=https://.../nohz-kernel-6.18.50.tar.gz   download from here
  MACFIX=1    atariclean + nightly timer + Samba Apple settings (default yes)
  SAMBA=1     guest [pistorm] Samba share
  KILLGUI=1   disable a desktop environment if one is found
  PISTORM_CFG=games.cfg   config the service runs (default psctrl.cfg)
  APJOS_VERSION=1.0       write S:\\APJOS.VER (atari-share/APJOS.VER)
EOF
    exit 0 ;;
  "") ;;
  *) die "Unknown argument '$1' (try --help)" ;;
esac

INSTALL_MAIN=1                               # on_exit reports an early stop from here

# --------------------------------------------------------------------------
# 0. Pre-flight (install path only): JIT requirements + no desktop environment
# --------------------------------------------------------------------------
require_jit() {
  say "Checking JIT requirements"
  # The Amiberry JIT backend is AArch64-only: 32-bit OS can neither build nor run it.
  local arch; arch="$(uname -m)"
  case "$arch" in
    aarch64|arm64) ;;
    *) die "PiSTorm JIT requires a 64-bit (aarch64) OS — detected '$arch'. Reflash with 64-bit Raspberry Pi OS." ;;
  esac
  # Board model
  local model; model="$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
  case "$model" in
    *"Pi 4"*|*"Pi 400"*|*"Compute Module 4"*) ;;
    *"Pi 5"*|*"Pi 500"*|*"Compute Module 5"*) ;;
    *"Pi 3 Model B"*) ;;                       # 3B / 3B+: 1 GB RAM
    *"Pi 3 Model A"*|*"Zero 2"*) warn "512 MB board — runs, but build with 'make HEAVY_OPT=-O0' or on a bigger Pi and copy the binary (one build runs on every board)" ;;
    *) warn "Unrecognised board '$model' — supported: Pi 4, Pi 3B/3B+/3A+, Zero 2 W (Pi 5 experimental)" ;;
  esac
  # RAM — compiling the CPU/JIT units is memory-hungry.
  local memmb; memmb=$(( $(awk '/MemTotal/{print $2}' /proc/meminfo) / 1024 ))
  if [ "$memmb" -lt 1800 ]; then
    warn "Only ${memmb} MB RAM — if the build is OOM-killed, use 'make HEAVY_OPT=-O0' and/or add swap."
  fi
  say "OK: $arch | $model | ${memmb} MB RAM"
}

no_desktop() {
  local dm p found=""
  [ "$(systemctl get-default 2>/dev/null)" = graphical.target ] && found="graphical boot target"
  for dm in lightdm gdm3 gdm sddm xdm; do
    if systemctl is-active --quiet "$dm" 2>/dev/null || systemctl is-enabled --quiet "$dm" 2>/dev/null; then
      found="${found:+$found, }$dm"
    fi
  done
  for p in Xorg Xwayland labwc wayfire weston mutter lxsession; do
    if pgrep -x "$p" >/dev/null 2>&1; then found="${found:+$found, }$p"; break; fi
  done
  [ -z "$found" ] && return 0

  warn "Desktop environment detected: $found"
  warn "PiSTorm JIT can not run with desktop environment enabled."
  if ask KILLGUI "Disable the desktop and switch to console boot?" n; then
    say "Switching to console boot + disabling the display manager"
    sudo systemctl set-default multi-user.target
    for dm in lightdm gdm3 gdm sddm xdm; do
      if systemctl list-unit-files "$dm.service" >/dev/null 2>&1; then
        sudo systemctl disable "$dm" 2>/dev/null || true
      fi
    done
    warn "Desktop disabled — takes full effect after reboot (your current session is left running)."
  else
    die "PiSTorm JIT can not run with desktop environment enabled."
  fi
}

require_jit
no_desktop

# --------------------------------------------------------------------------
# 1. Dependencies (build + runtime). The -dev packages pull in the runtime
#    libs, so this covers both "build from source" and "run a prebuilt binary".
# --------------------------------------------------------------------------
say "Installing dependencies"
sudo apt-get update
# build + runtime libs. What each of the non-obvious ones is actually for:
#   libmpg123-dev   host MP3 decode (the MP3PLAY NatFeat)
#   libav*/libsw*   host VIDEO decode (the VIDPLAY NatFeat). The Makefile
#                   hard-errors without these, so a BUILD=1 run used to die at
#                   the dependency preflight - they were missing here while
#                   being required there.
#   libjpeg-dev     MJPEG frames in avrecord.c (screen capture)
#   zlib1g-dev      PNG screendumps, which are written in-process - NOT by
#                   ffmpeg, despite what this comment used to imply
#   ffmpeg          the command-line tool, used only by capmux.sh to mux a
#                   finished capture. Nothing in the emulator shells out to it
#   libasound2-dev  ALSA backend, needed only for an SDL3 source build
#
# cifs-utils is easy to confuse with the optional Samba step further down, so:
# Samba is the SERVER side, sharing the Pi's files OUT to your desktop.
# cifs-utils is the CLIENT side, letting the Pi mount a share IN from a NAS or
# PC - which is how a media library on another machine appears inside
# atari-share, and therefore inside a HOSTFS drive. Video files are much too
# large to want a second copy of on the SD card. Installed unconditionally
# because it is tiny, and discovering it is missing usually happens when the Pi
# is already sitting headless next to the Atari.
sudo apt-get install -y \
  build-essential g++ make pkg-config cmake git \
  libmpg123-dev libjpeg-dev libdrm-dev libslirp-dev zlib1g-dev \
  libavformat-dev libavcodec-dev libavutil-dev \
  libswscale-dev libswresample-dev \
  libpoppler-glib-dev libcairo2-dev poppler-data fonts-urw-base35 \
  libasound2-dev ffmpeg cifs-utils curl

# ---- SDL3 -----------------------------------------------------------------
# Debian ships libsdl3-dev from trixie (Raspberry Pi OS 13) onwards. On a
# bookworm image the package does not exist in apt, so build it from source
# once (audio is all we use; the build takes a few minutes on a Pi 4).
if apt-cache show libsdl3-dev >/dev/null 2>&1; then
  say "Installing SDL3 from apt"
  sudo apt-get install -y libsdl3-dev
elif pkg-config --exists sdl3; then
  say "SDL3 already present ($(pkg-config --modversion sdl3)) — skipping"
else
  SDL3_TAG=release-3.2.16
  say "libsdl3-dev not in apt (pre-trixie OS) — building SDL3 $SDL3_TAG from source"
  SDL3_TMP="$(mktemp -d)"
  git clone --depth 1 --branch "$SDL3_TAG" https://github.com/libsdl-org/SDL.git "$SDL3_TMP/SDL"
  cmake -S "$SDL3_TMP/SDL" -B "$SDL3_TMP/build" \
        -DCMAKE_BUILD_TYPE=Release -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF
  cmake --build "$SDL3_TMP/build" -j"$(nproc)"
  sudo cmake --install "$SDL3_TMP/build"
  sudo ldconfig
  rm -rf "$SDL3_TMP"
  pkg-config --exists sdl3 \
    || die "SDL3 installed to /usr/local but pkg-config can't see it — check PKG_CONFIG_PATH includes /usr/local/lib/pkgconfig"
  say "SDL3 $(pkg-config --modversion sdl3) installed from source"
fi

# --------------------------------------------------------------------------
# 2. Runtime file tree (idempotent)
# --------------------------------------------------------------------------
say "Creating file structure under $ROOT"
# gem-share: an empty folder for PSHOSTFS (plain TOS / EmuTOS) to serve as
# its own HOSTFS drive, kept apart from atari-share (the APJ-OS / MiNT tree).
mkdir -p "$ROOT"/roms "$ROOT"/configs "$ROOT"/atari-share "$ROOT"/gem-share \
         "$ROOT"/dkimages/fdd "$ROOT"/screendumps

say "Installing default configs / EmuTOS / blank floppy (existing files kept)"
# psctrl.cfg is the one config the emulator and the pre-boot setup page
# both use ([psctrl] plus a [section] per build - gem and apj-os to start
# with; the page's N key makes more). copy_once, so your own file is
# never overwritten. atari.cfg is the old flat single-machine file,
# still shipped for anyone who runs --config with one; the annotated
# master.cfg is retired - doc/PSCTRL-CFG.md documents every key.
copy_once "$HERE/configs/psctrl.cfg.default" "$ROOT/configs/psctrl.cfg"
copy_once "$HERE/configs/atari.cfg"         "$ROOT/configs/atari.cfg"
copy_once "$HERE/configs/emutos-aranym.rom" "$ROOT/roms/emutos-aranym.rom"
copy_once "$HERE/configs/720k.st"           "$ROOT/dkimages/fdd/720k.st"

# PSHOSTFS floppy: AUTO\PSHOSTFS.PRG, which gives plain TOS / EmuTOS the
# cfg's `hostfs` drives (MiNT has hostfs.xfs instead). Mount it as A: and
# boot, or copy the program into C:\AUTO. copy_newer, not copy_once: it is
# shipped and fixed like the GEM programs, so a re-run after a git pull
# brings the new one. That also replaces a copy someone has written to -
# keep your own floppies under another name.
copy_newer "$HERE/atari-tools/hostdos/pshostfs.st" "$ROOT/dkimages/fdd/pshostfs.st"

# capture muxer: shipped in configs/, run from the emulator directory
copy_once "$HERE/configs/capmux.sh"         "$HERE/capmux.sh"
chmod +x "$HERE/capmux.sh" 2>/dev/null || true

# ---- GEM programs ---------------------------------------------------------
# The host-side NatFeats (MP3PLAY, VIDPLAY, STBOX) are useless without
# something on the Atari to drive them, and atari-share is the one directory
# the guest can actually reach: it is what a HOSTFS drive points at. Anywhere
# else and you are back to writing them onto a floppy image to get them across.
#
# They go in atari-share/apj-os/natfeats - where APJ-OS expects them - not
# loose in atari-share.
#
# A NAMED LIST, not a *.PRG/*.TTP glob. A glob installs whatever happens to
# be sitting in the directory and says nothing about what is not there,
# which is how a stale VIDPLAY.TTP kept shipping long after VIDGEM replaced
# it, and how PDFGEM, WEBGEM and PSMON stayed missing from a fresh clone
# without a word. A list names what is absent. It also lets .ACC through,
# which that glob could never match - PSCTRL is an accessory.
#
# The fVDI/video tools ride along in the same folder: FVDIMODE (.PRG/.ACC)
# is run from there; FVDICON.PRG and PSVIDEL.PRG belong in the Atari's
# AUTO folder and are shipped here for copying across. SETMCH.PRG is not
# listed: the cfg's `machine` key sets the _MCH cookie from the host, so
# the emulator never needs it (atari-tools/setmch remains for real
# hardware). configs/gem-binaries is the only place these programs are
# kept in git: gotaproblem/apj-os-tools has the source of most of them and
# no built copies. To release a new one, copy it here. PSBULB and
# PSMANDEL need a 68020+FPU and a 16/32-bit colour screen (APJ-OS).
# PSGAMES (the Atari ST Game Launcher) needs STBOX.PRG and APJ-OS.
# PSINFO (PiSTorm System Info) runs on any TOS, full screen or windowed.
# PSSYSINF is HWAM SysInfo (freeware) patched for the PiStorm
# (atari-tools/pssysinf).
# ARANYM.SYS is our patched fVDI driver (third_party/fvdi). fVDI loads it from
# C:\GEMSYS inside the Atari's own disk image, which nothing here can write to:
# it is put where the Atari can reach it, and the closing notes say so.
GEM_APPS="PSCTRL.ACC PSCTRL.PRG PSMON.ACC PSMON.PRG MP3GEM.PRG VIDGEM.PRG \
          PDFGEM.PRG WEBGEM.PRG DOSGEM.PRG PSCLEAN.PRG PSBULB.PRG PSMANDEL.PRG \
          PSGAMES.PRG PSINFO.PRG PSPAD.PRG PSSYSINF.PRG \
          FVDIMODE.PRG FVDIMODE.ACC FVDICON.PRG PSVIDEL.PRG ARANYM.SYS"
GEM_DEST="$ROOT/atari-share/apj-os/natfeats"
if [ -d "$HERE/configs/gem-binaries" ]; then
  say "Installing GEM programs into $GEM_DEST"
  mkdir -p "$GEM_DEST"
  for prg in $GEM_APPS; do
    if [ -e "$HERE/configs/gem-binaries/$prg" ]; then
      copy_newer "$HERE/configs/gem-binaries/$prg" "$GEM_DEST/$prg"
    else
      warn "configs/gem-binaries/$prg missing — not installed"
    fi
  done
  ls "$GEM_DEST"/*.PRG "$GEM_DEST"/*.ACC "$GEM_DEST"/*.SYS 2>/dev/null \
    | sed 's|.*/|    |' || true
else
  warn "no configs/gem-binaries — GEM programs not installed"
fi

# ---- STBOX (sandboxed ST in a GEM window) ---------------------------------
# STBOX keeps its own directory, alongside natfeats rather than in it, and
# the box's game images sit next to it. It also needs a TOS ROM for the
# sandbox machine (PISTORM_STBOX_TOS, set in the systemd unit below - we
# can't ship real TOS, so the user drops one in). The images have to live
# somewhere HOSTFS can reach, because the in-box file selector browses the
# HOSTFS drives - an image outside atari-share is invisible to it.
STBOX_DEST="$ROOT/atari-share/apj-os/STBox"
say "Installing STBOX into $STBOX_DEST"
mkdir -p "$STBOX_DEST"
copy_newer "$HERE/configs/gem-binaries/STBOX.PRG" "$STBOX_DEST/STBOX.PRG"

# APJ-OS distribution version. The Bespoke Desktop taskbar reads
# S:\APJOS.VER (S: = atari-share) and shows "APJ-OS v<version>". It is the
# distribution's number, not the emulator's, so it only comes in from the
# outside: apj-os/install.sh and the SD-image build pass APJOS_VERSION from
# apj-os/VERSIONS. One line, no newline - that is what the taskbar expects.
if [ -n "${APJOS_VERSION:-}" ]; then
  say "Writing APJ-OS version $APJOS_VERSION to $ROOT/atari-share/APJOS.VER"
  printf '%s' "$APJOS_VERSION" > "$ROOT/atari-share/APJOS.VER"
fi

if [ -f "$HERE/configs/pistormbg.jpg" ]; then
  say "Installing desktop wallpaper into $ROOT/atari-share/apj-os/bg"
  mkdir -p "$ROOT/atari-share/apj-os/bg"
  copy_newer "$HERE/configs/pistormbg.jpg" "$ROOT/atari-share/apj-os/bg/pistormbg.jpg"
fi

# APJ-OS Wi-Fi onboarding: after flashing the SD image, a user on any OS
# can edit wifi.txt on the FAT boot partition; this service applies it
# at boot and then renames the file so credentials leave the FAT.
if [ -f "$HERE/configs/apj-wifi" ]; then
  say "Installing APJ Wi-Fi onboarding (wifi.txt on the boot partition)"
  sudo install -m 755 "$HERE/configs/apj-wifi" /usr/local/sbin/apj-wifi
  sudo install -m 644 "$HERE/configs/apj-wifi.service" /etc/systemd/system/apj-wifi.service
  sudo systemctl enable apj-wifi.service
  if [ -d /boot/firmware ] && [ ! -f /boot/firmware/wifi.txt ] \
       && [ ! -f /boot/firmware/wifi.txt.applied ]; then
    sudo tee /boot/firmware/wifi.txt >/dev/null <<'WEOF'
# APJ-OS Wi-Fi setup
# Edit the three lines below with your network details, save, and boot.
# The file is renamed to wifi.txt.applied once the settings are taken.
SSID=YourNetworkName
PASSWORD=YourWifiPassword
COUNTRY=GB
WEOF
  fi
fi

# APJ-OS ssh host-key generation: RPi OS trixie's regenerate service did
# not run in the field (sshd refused to start with no host keys after a
# sanitized image's first boot). This oneshot runs ssh-keygen -A only
# when the ed25519 host key is absent - inert on an installed system,
# decisive on a freshly flashed card.
if [ -f "$HERE/configs/apj-sshkeys.service" ]; then
  say "Installing APJ ssh host-key first-boot generation"
  sudo install -m 644 "$HERE/configs/apj-sshkeys.service" /etc/systemd/system/apj-sshkeys.service
  sudo systemctl enable apj-sshkeys.service
fi


# --------------------------------------------------------------------------
# 3. Boot configuration — MERGE, don't clobber the user's settings.
# --------------------------------------------------------------------------
say "Backing up boot files (once)"
[ -e "$BOOT/config-bak.txt" ]  || sudo cp "$BOOT/config.txt"  "$BOOT/config-bak.txt"
[ -e "$BOOT/cmdline-bak.txt" ] || sudo cp "$BOOT/cmdline.txt" "$BOOT/cmdline-bak.txt"

if [ -e "$HERE/configs/config.txt" ]; then
  if sudo grep -q 'PiStorm-Atari' "$BOOT/config.txt"; then
    warn "config.txt already contains the PiStorm block — left as-is."
  else
    say "Appending PiStorm block to config.txt"
    # The block loads vc4-kms-v3d once per board section (with cma-128 on
    # the 512 MB boards). Stock Raspberry Pi OS loads it globally too, and a
    # second load fails the boot on BCM2837 (7 green flashes) - so comment
    # the stock line(s) out; the backup above keeps the original.
    sudo sed -i 's/^\(dtoverlay=vc4-kms-v3d.*\)$/#\1   # PiStorm: loaded per board below/' "$BOOT/config.txt"
    printf '\n' | sudo tee -a "$BOOT/config.txt" >/dev/null
    sudo tee -a "$BOOT/config.txt" < "$HERE/configs/config.txt" >/dev/null
  fi
fi

if [ -e "$HERE/configs/cmdline.txt" ]; then
  # cmdline.txt MUST stay a single line. Strip newlines from the fragment and
  # append it inline to the existing line, only if not already present.
  CMDADD="$(tr -d '\r\n' < "$HERE/configs/cmdline.txt")"
  KEY="$(printf '%s' "$CMDADD" | awk '{print $1}')"     # e.g. isolcpus=2,3
  if [ -n "$KEY" ] && sudo grep -qF "$KEY" "$BOOT/cmdline.txt"; then
    warn "cmdline.txt already has '$KEY' — left as-is."
  elif [ -n "$CMDADD" ]; then
    say "Appending kernel args to cmdline.txt (kept on one line)"
    sudo sed -i "s|[[:space:]]*\$|${CMDADD}|" "$BOOT/cmdline.txt"
  fi
fi

# --------------------------------------------------------------------------
# 3a. Optional: tune the OS for the emulator (tools/pi4-tune.sh). Linux keeps
#     cores 0-1, the emulator has 2-3 to itself; services nothing here uses
#     go, and the ones that held up the boot (measured on the Pi 4 and the
#     3A+: cloud-init after first boot ~5 s, nmbd 3.5 s, e2scrub_reap 1.6 s,
#     samba-ad-dc 1.4 s, the serial console in the kernel's boot). Its own
#     --revert undoes it; --uninstall below runs that.
# --------------------------------------------------------------------------
tune_model="$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
case "$tune_model" in
  *"Pi 5"*|*"Pi 500"*|*"Compute Module 5"*)
    say "Pi 5: tools/pi4-tune.sh is for Pi 3 / Zero 2 W / Pi 4 - skipped"
    step_note TUNE skip "Pi 5" ;;
  *)
    if ask TUNE "Tune the OS for the emulator (tools/pi4-tune.sh)?" y; then
      say "Tuning the OS (tools/pi4-tune.sh --apply)"
      # KEEP_WIFI=1: its "auto" turns Wi-Fi off when wlan0 has no address
      # yet - wrong during an install (apj-wifi may set it up at first boot)
      # sudo starts from a clean environment: every KEEP_* the user set is
      # passed on by name, or pi4-tune.sh would use its own defaults
      tune_env=(KEEP_WIFI="${KEEP_WIFI:-1}")
      for v in KEEP_AVAHI KEEP_SWAP KEEP_DOCKER KEEP_WINBIND KEEP_NMBD KEEP_CLOUDINIT KEEP_SERIAL; do
        [ -n "${!v:-}" ] && tune_env+=("$v=${!v}")
      done
      say "  with ${tune_env[*]}"
      sudo env "${tune_env[@]}" bash "$HERE/tools/pi4-tune.sh" --apply ||
        warn "tools/pi4-tune.sh failed (see above) - the OS is left as it was"
    fi ;;
esac

# --------------------------------------------------------------------------
# 3b. Optional: the tickless kernel (tools/nohz-kernel/). The stock kernel's
#     250 Hz tick lands on the emulation cores (2-3) and shows as raster
#     jitter (Defender of the Crown's bottom lines); a kernel built with
#     nohz_full stops it - cmdline.txt above already asks for nohz_full=2,3.
#     The kernel is built in an arm64 VM (build-nohz-kernel.sh, about an
#     hour); this installs the package it makes - a local one if there is
#     one (NOHZ_PKG, ../nohz-build/, tools/nohz-kernel/, ../: so a new build
#     can be tried before it is published), else the one on the GitHub
#     release, refused unless it matches the SHA-256 pinned below - kept in
#     the repo, not next to the download, so a swapped file on the release
#     cannot pass. Pi 3 / 3A+ / Zero 2 W / Pi 4 - the Pi 5 keeps its own
#     kernel.
# --------------------------------------------------------------------------
NOHZ_REL=6.18.50-v8-nohz
nohz_pkg="${NOHZ_PKG:-}"
if [ -z "$nohz_pkg" ]; then
  for c in "$ROOT/nohz-build/nohz-kernel-6.18.50.tar.gz" \
           "$HERE/tools/nohz-kernel/nohz-kernel-6.18.50.tar.gz" \
           "$ROOT/nohz-kernel-6.18.50.tar.gz"; do
    [ -f "$c" ] && { nohz_pkg="$c"; break; }
  done
fi
# The release asset: nohz-kernel-6.18.50.tar.gz on the release tagged
# nohz-kernel-6.18.50. Its SHA-256 (build-nohz-kernel.sh prints it; a new
# build means a new value here): built 19 Nov 2026, tested on the Pi 4 and
# the Pi 3A+.
NOHZ_SHA256="${NOHZ_SHA256:-17b31e08f59dc02998b41896dddce53206f628073ff8ff73e6f2376b04ef5dfe}"
NOHZ_URL="${NOHZ_URL:-https://github.com/gotaproblem/pistorm-atari-jit/releases/download/nohz-kernel-6.18.50/nohz-kernel-6.18.50.tar.gz}"
nohz_fetch() {                                   # -> sets nohz_pkg, or returns 1
  local d="$ROOT/nohz-build" f=nohz-kernel-6.18.50.tar.gz
  mkdir -p "$d"
  say "Downloading the tickless kernel: $NOHZ_URL"
  if ! curl -fL --retry 2 -o "$d/$f.part" "$NOHZ_URL"; then
    rm -f "$d/$f.part"
    warn "download failed - stock kernel kept (NOHZ_PKG= a local package, or build one: tools/nohz-kernel/)"
    return 1
  fi
  local got
  got="$(sha256sum "$d/$f.part" | awk '{print $1}')"
  if [ "$got" != "$NOHZ_SHA256" ]; then
    rm -f "$d/$f.part"
    warn "checksum mismatch (expected $NOHZ_SHA256, download $got) - refused, stock kernel kept"
    return 1
  fi
  mv "$d/$f.part" "$d/$f"
  say "SHA-256 OK: $got"
  nohz_pkg="$d/$f"
}
nohz_model="$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
case "$nohz_model" in
  *"Pi 5"*|*"Pi 500"*|*"Compute Module 5"*)
    say "Pi 5: the tickless kernel is for Pi 3 / Zero 2 W / Pi 4 - skipped"
    step_note NOHZ skip "Pi 5" ;;
  *)
    if [ "$(uname -r)" = "$NOHZ_REL" ] && grep -qx "os_prefix=nohz/" "$BOOT/config.txt"; then
      say "The tickless kernel $NOHZ_REL is already the running kernel - left as it is"
      step_note NOHZ skip "already the running kernel"
    elif ask NOHZ "Boot the tickless kernel $NOHZ_REL (${nohz_pkg:-downloaded from the GitHub release})?" y; then
      if [ -n "$nohz_pkg" ] && [ -f "$nohz_pkg" ] || nohz_fetch; then
        say "Installing the tickless kernel $NOHZ_REL from $nohz_pkg"
        sudo bash "$HERE/tools/nohz-kernel/install-nohz-kernel.sh" "$nohz_pkg" ||
          warn "tickless kernel not installed (see above) - stock kernel kept"
      fi
    fi ;;
esac

# --------------------------------------------------------------------------
# 4. Optional: build the emulator
# --------------------------------------------------------------------------
if ask BUILD "Build the emulator now (make)?" y; then
  MODEL="$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
  case "$MODEL" in
    *"Pi 4"*|*"Pi 400"*|*"Compute Module 4"*) PIMODEL=PI4 ;;
    *"Pi 5"*|*"Pi 500"*|*"Compute Module 5"*) PIMODEL=PI5 ;;
    *"Pi 3"*)                                 PIMODEL=PI3 ;;
    *"Zero 2"*)                               PIMODEL=PI02W ;;
    *) PIMODEL=PI4; warn "Unrecognised model '$MODEL' — defaulting to PI4" ;;
  esac
  say "Building for $PIMODEL ($MODEL)"
  make -C "$HERE" PIMODEL="$PIMODEL"
  [ -x "$HERE/emulator" ] || die "Build finished but ./emulator is missing."
  say "Built $HERE/emulator"
fi

# --------------------------------------------------------------------------
# 5. Optional: auto-start on boot (systemd). KMSDRM/native_hdmi needs the
#    console, and the GPIO/DMA bus needs root — so we run on tty1 as root and
#    take tty1 away from getty (appliance style).
# --------------------------------------------------------------------------
if ask SERVICE "Auto-start the emulator on boot (systemd)?" n; then
  # psctrl.cfg through run-pistorm.sh boots into STL (doc/STL.md) when
  # ./stl is built (make builds it), else the setup page with its
  # countdown; Environment=PISTORM_STL=0 in the unit brings the page back.
  CFG="${PISTORM_CFG:-psctrl.cfg}"
  # run-pistorm.sh (it reads psctrl.cfg) acts on STL's and the emulator's
  # exit codes: 42 relaunch, 43 shut Linux down, 0 stop - as by hand
  if [ "$CFG" = psctrl.cfg ] && [ -f "$HERE/run-pistorm.sh" ]; then
    EXEC="/bin/sh $HERE/run-pistorm.sh"
  else
    EXEC="$HERE/emulator --config ../configs/$CFG"
  fi
  say "Installing pistorm.service (config: ../configs/$CFG)"
  sudo tee /etc/systemd/system/pistorm.service >/dev/null <<UNIT
[Unit]
Description=PiSTorm Atari emulator
# not multi-user.target: that waits for NetworkManager and Samba (~20 s on
# a Pi 3A+), and the emulator needs neither to start
After=sound.target bluetooth.target
Conflicts=getty@tty1.service

[Service]
Type=simple
User=root
WorkingDirectory=$HERE
# STBOX: the TOS ROM the sandboxed ST boots (drop a TOS 1.04/2.06 or a
# 192/256K EmuTOS image at this path - the Aranym EmuTOS in roms/ is for
# the MAIN machine and will not work in the box)
Environment=PISTORM_STBOX_TOS=$ROOT/roms/stbox-tos.rom
ExecStart=$EXEC
Restart=on-failure
RestartSec=2
StandardInput=tty
StandardOutput=journal
StandardError=journal
TTYPath=/dev/tty1
TTYReset=yes
TTYVHangup=yes

[Install]
WantedBy=multi-user.target
UNIT
  sudo systemctl daemon-reload
  sudo systemctl enable pistorm.service
  warn "Enabled: starts on next boot. Test now with:  sudo systemctl start pistorm"
  warn "Change the config file by editing /etc/systemd/system/pistorm.service"
fi

# --------------------------------------------------------------------------
# 5b. Ctrl+Alt+Del guard. On the ST that combo is the WARM RESET, so habit
#     WILL produce it - but systemd binds it on the Linux console to
#     REBOOT THE PI. If the USB keyboard is not grabbed at that moment
#     (F12 toggled off, 'kbd usb nograb', emulator not running) the whole
#     machine goes down. Masking makes the console combo a no-op; the
#     grabbed path still delivers it to the Atari as a normal ST reset.
# --------------------------------------------------------------------------
if ask CADGUARD "Disable Ctrl+Alt+Del console reboot (it is the ST reset combo)?" y; then
  sudo systemctl mask ctrl-alt-del.target
  say "ctrl-alt-del.target masked (undo: sudo systemctl unmask ctrl-alt-del.target)"
fi

# --------------------------------------------------------------------------
# 5c. Optional: the web browser engine. psweb (psweb/) drives WPE WebKit on
#     the Pi and hands frames to the PSWEB NatFeat; WEBGEM.PRG on the Atari
#     is the browser. Socket-activated: nothing runs until the guest opens
#     the browser, and psweb exits again after ten idle minutes, so the
#     memory (250-480 MB per page) is only spent while browsing.
#     Non-interactive: WEB=1 ./install-full.sh
# --------------------------------------------------------------------------
if ask WEB "Install the web browser engine (psweb + WPE WebKit, ~200 MB of packages)?" n; then
  say "Installing WPE WebKit and the psweb build dependencies"
  sudo apt-get install -y \
    libwpewebkit-2.0-dev libwpe-1.0-dev libwpebackend-fdo-1.0-dev \
    libgbm-dev libegl-dev libgles-dev \
    libwayland-dev libglib2.0-dev bubblewrap xdg-dbus-proxy \
    fonts-liberation fonts-dejavu-core

  say "Building psweb"
  make -C "$HERE/psweb" || die "psweb did not build - see psweb/Makefile"
  sudo install -m 755 "$HERE/psweb/psweb" /usr/local/bin/psweb

  # an unprivileged user of its own: a page that escapes WebKit's sandbox
  # lands in an account that owns nothing but its cache
  if ! id psweb >/dev/null 2>&1; then
    sudo useradd --system --home-dir /var/lib/psweb --shell /usr/sbin/nologin \
                 --groups render,video psweb
  fi
  sudo mkdir -p /var/lib/psweb /etc/psweb
  sudo chown psweb:psweb /var/lib/psweb

  # content blocker: EasyList + EasyPrivacy in WebKit's rule format
  # (psweb/mkblocker.py regenerates it; adblock-lite.json is the hosts-only
  # list for a 1 GB Pi - point PSWEB_FILTER at it in psweb.service). Kept if
  # the user edited it. The compile into WebKit's DFA takes a minute on a
  # Pi 4, so it is done here, once, on core 1, rather than at the first
  # browser start.
  if [ ! -e /etc/psweb/adblock.json ]; then
    sudo install -m 644 "$HERE/psweb/adblock.json" /etc/psweb/adblock.json
  fi
  sudo install -m 644 "$HERE/psweb/adblock-lite.json" /etc/psweb/adblock-lite.json
  say "Compiling the content blocker (about a minute)"
  sudo -u psweb env HOME=/var/lib/psweb XDG_CACHE_HOME=/var/lib/psweb/cache \
       PSWEB_FILTER=/etc/psweb/adblock.json \
       taskset -c 1 /usr/local/bin/psweb --compile-filter \
    || warn "blocker compile failed - psweb will retry at its first start"

  # downloads land where the Atari can see them: S:\DOWNLOADS on the HOSTFS
  # drive that points at atari-share
  mkdir -p "$ROOT/atari-share/Downloads"
  sudo chgrp psweb "$ROOT/atari-share/Downloads" 2>/dev/null || true
  chmod 2775 "$ROOT/atari-share/Downloads" 2>/dev/null || true

  # memory: the web process polices itself (PSWEB_MEM_MB, default 40% of
  # RAM, killed at 1.5x) because on a Pi booted with cgroup_disable=memory
  # the kernel limits below are silently ignored; they are still written
  # for a Pi without that boot argument.
  MEM_KB=$(awk '/MemTotal/ { print $2 }' /proc/meminfo)
  MEM_HIGH=$(( MEM_KB * 45 / 100 / 1024 ))M
  MEM_MAX=$(( MEM_KB * 55 / 100 / 1024 ))M
  if grep -q cgroup_disable=memory /boot/firmware/cmdline.txt 2>/dev/null; then
    warn "cgroup_disable=memory is in cmdline.txt: MemoryHigh/MemoryMax will not apply; psweb's own limit does"
  fi

  say "Installing psweb.socket / psweb.service"
  sudo tee /etc/systemd/system/psweb.socket >/dev/null <<UNIT
[Unit]
Description=PiSTorm web engine socket

[Socket]
ListenStream=/run/psweb/psweb.sock
SocketUser=psweb
SocketGroup=psweb
SocketMode=0666
RuntimeDirectory=psweb
RuntimeDirectoryMode=0755

[Install]
WantedBy=sockets.target
UNIT
  sudo tee /etc/systemd/system/psweb.service >/dev/null <<UNIT
[Unit]
Description=PiSTorm web engine (WPE WebKit)
Requires=psweb.socket
After=psweb.socket

[Service]
Type=simple
User=psweb
Group=psweb
SupplementaryGroups=render video
ExecStart=/usr/local/bin/psweb
# its own runtime dir: /run/psweb belongs to the socket unit and comes up
# root-owned, and WebKit/WPE need a writable XDG_RUNTIME_DIR
RuntimeDirectory=psweb-rt
Environment=HOME=/var/lib/psweb
Environment=XDG_RUNTIME_DIR=/run/psweb-rt
Environment=XDG_CACHE_HOME=/var/lib/psweb/cache
Environment=PSWEB_FILTER=/etc/psweb/adblock.json
Environment=PSWEB_CPUS=2
Environment=PSWEB_IDLE_S=600
Environment=PSWEB_DOWNLOADS=$ROOT/atari-share/Downloads
Environment=WEBKIT_SKIA_CPU_PAINTING_THREADS=1
# compositing runs on the V3D by default (needs the render group above);
# PSWEB_GPU=0 for the software path, PSWEB_FPS / PSWEB_IDLE_FPS for the
# frame caps, PSWEB_DEBUG=1 / PSWEB_TRACE=1 to see where time goes -
# set them in a drop-in (systemctl edit psweb.service), not here
CPUAffinity=1
Nice=10
CPUWeight=20
MemoryHigh=$MEM_HIGH
MemoryMax=$MEM_MAX
OOMScoreAdjust=800
Restart=on-failure
RestartSec=1
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
UNIT
  sudo systemctl daemon-reload
  sudo systemctl stop psweb.service 2>/dev/null || true
  sudo systemctl enable $NOW psweb.socket
  sudo systemctl restart psweb.socket
  say "psweb.socket is listening; the emulator connects to /run/psweb/psweb.sock when WEBGEM starts"
  warn "Watch it:  journalctl -fu psweb   -   memory limit $(( MEM_KB * 40 / 100 / 1024 )) MB, killed at 1.5x"
fi

# --------------------------------------------------------------------------
# 5c2. Optional: DOS games. psdos (psdos/) runs the DOSBox Pure libretro
#      core - with its ARM64 recompiler - on the Pi and hands frames, sound
#      and input to the PSDOS NatFeat; DOSGEM.PRG on the Atari is the
#      window. Socket-activated like psweb: nothing runs until DOSGEM opens,
#      and psdos exits after ten idle minutes. See psdos-design.md.
#      The core is built from source (DOSBox Pure 1.0-preview6): ~30 min on
#      the two Linux cores.
#      Non-interactive: DOS=1 ./install-full.sh
# --------------------------------------------------------------------------
if ask DOS "Install DOS games (psdos + DOSBox Pure, builds for ~30 minutes)?" n; then
  say "Building psdos"
  # libslirp (the DOS PC's NE2000 for Windows 9x) is in the package list at
  # the top; without it psdos still builds, with the network card unplugged
  make -C "$HERE/psdos" psdos || die "psdos did not build - see psdos/Makefile"
  if [ ! -e "$HERE/psdos/dosbox_pure_libretro.so" ]; then
    say "Building the DOSBox Pure core (about 30 minutes on two cores)"
    make -C "$HERE/psdos" core JOBS=2 \
      || die "DOSBox Pure did not build - see psdos/Makefile (make core)"
  fi
  sudo install -d /usr/local/lib/psdos
  sudo install -m 755 "$HERE/psdos/psdos" /usr/local/lib/psdos/psdos
  sudo install -m 644 "$HERE/psdos/dosbox_pure_libretro.so" /usr/local/lib/psdos/
  sudo ln -sf /usr/local/lib/psdos/psdos /usr/local/bin/psdos

  # psdos runs as the owner of atari-share: DOS games write their saves
  # and settings into their own folders on the HOSTFS drive
  DOS_USER=$(stat -c %U "$ROOT/atari-share" 2>/dev/null || echo "${SUDO_USER:-$USER}")
  DOS_HOME=$(getent passwd "$DOS_USER" | cut -d: -f6)
  [ -n "$DOS_HOME" ] || DOS_HOME="/home/$DOS_USER"
  sudo install -d -o "$DOS_USER" "$DOS_HOME/.psdos"
  sudo mkdir -p /etc/psdos
  if [ ! -e /etc/psdos/psdos.conf ]; then
    sudo tee /etc/psdos/psdos.conf >/dev/null <<'CONF'
# psdos.conf - DOSBox Pure core options for psdos (psdos-design.md 3.1).
# One "dosbox_pure_<option> = <value>" per line; these override psdos's
# defaults (cpu_core dynamic, cycles auto, machine svga, svga_s3,
# memory_size 16, sblaster sb16, audiorate 48000, aspect_correction true).
#
# dosbox_pure_cycles = max
# dosbox_pure_mouse_speed_factor = 1.5
# dosbox_pure_memory_size = 32
CONF
  fi
  mkdir -p "$ROOT/atari-share/dosgames"

  say "Installing psdos.socket / psdos.service"
  sudo tee /etc/systemd/system/psdos.socket >/dev/null <<UNIT
[Unit]
Description=PiSTorm DOS service socket

[Socket]
ListenStream=/run/psdos/psdos.sock
SocketUser=$DOS_USER
SocketMode=0666
RuntimeDirectory=psdos
RuntimeDirectoryMode=0755

[Install]
WantedBy=sockets.target
UNIT
  sudo tee /etc/systemd/system/psdos.service >/dev/null <<UNIT
[Unit]
Description=PiSTorm DOS service (DOSBox Pure)
Requires=psdos.socket
After=psdos.socket

[Service]
Type=simple
User=$DOS_USER
ExecStart=/usr/local/bin/psdos
Environment=PSDOS_HOME=$DOS_HOME/.psdos
Environment=PSDOS_CONF=/etc/psdos/psdos.conf
Environment=PSDOS_CPUS=2
Environment=PSDOS_IDLE_S=600
CPUAffinity=1
Nice=5
OOMScoreAdjust=700
Restart=on-failure
RestartSec=1
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
UNIT
  sudo systemctl daemon-reload
  sudo systemctl stop psdos.service 2>/dev/null || true
  sudo systemctl enable $NOW psdos.socket
  sudo systemctl restart psdos.socket
  say "psdos.socket is listening; DOSGEM.PRG connects through the emulator when it opens"
  say "Self-test:  /usr/local/bin/psdos --selftest   (5 s of the DOS prompt, prints the fps)"
fi

# --------------------------------------------------------------------------
# 5d. Optional: Samba share (drop games/images onto the Pi from another machine)
#     Before the Mac fixes below, so a fresh install gets the Apple settings
#     in the smb.conf it has just created.
# --------------------------------------------------------------------------
if ask SAMBA "Create a Samba share for the PiSTorm files?" n; then
  say "Installing + configuring Samba share 'pistorm' -> $ROOT"
  sudo apt-get install -y samba samba-common-bin
  if grep -q '^\[pistorm\]' /etc/samba/smb.conf 2>/dev/null; then
    warn "smb.conf already has a [pistorm] share — left as-is."
  else
    sudo tee -a /etc/samba/smb.conf >/dev/null <<SMB

[pistorm]
   comment = PiSTorm Atari files
   path = $ROOT
   browseable = yes
   read only = no
   guest ok = yes
   create mask = 0664
   directory mask = 0775
   force user = $USER
SMB
    sudo systemctl restart smbd
    warn "Guest-writable share created for home-LAN convenience."
    warn "If this Pi is on an untrusted network, lock it down (valid users / smbpasswd)."
  fi
fi

# --------------------------------------------------------------------------
# 5e. Mac litter. A Mac copying onto the share leaves ._* AppleDouble
#     sidecars, .DS_Store, and .smbdeleteXXXX leftovers, which then turn up
#     on the Atari's HOSTFS drive and in git trees. Three things, all
#     idempotent: tools/atariclean (cleans directories, .st/.msa floppies
#     and AHDI hard-disk images) goes to /usr/local/bin; a nightly timer
#     runs it over $ROOT; and if Samba is installed, its [global] section
#     gets the Apple settings that keep Finder metadata in xattrs instead
#     of ._ files and refuse .DS_Store outright. Non-interactive: MACFIX=1.
#     On the Mac itself, once:
#       defaults write com.apple.desktopservices DSDontWriteNetworkStores -bool true
# --------------------------------------------------------------------------
if ask MACFIX "Install atariclean + nightly cleanup, and tune Samba for Mac clients?" y; then
  sudo install -m 755 "$HERE/tools/atariclean/atariclean.py" /usr/local/bin/atariclean
  say "atariclean installed:  atariclean [-d] <dir | image.st | image.msa | disk.img>"

  sudo tee /etc/systemd/system/atariclean.service >/dev/null <<UNIT
[Unit]
Description=Remove macOS/SMB litter from the PiSTorm files

[Service]
Type=oneshot
Nice=15
ExecStart=/usr/local/bin/atariclean -d $ROOT
UNIT
  sudo tee /etc/systemd/system/atariclean.timer >/dev/null <<UNIT
[Unit]
Description=Nightly macOS/SMB litter removal

[Timer]
OnCalendar=*-*-* 04:15:00
Persistent=true

[Install]
WantedBy=timers.target
UNIT
  sudo systemctl daemon-reload
  sudo systemctl enable $NOW atariclean.timer
  say "atariclean.timer: $ROOT is cleaned nightly at 04:15 (journalctl -u atariclean)"

  if [ -e /etc/samba/smb.conf ] && command -v testparm >/dev/null 2>&1; then
    if grep -q '^# pistorm-macfix' /etc/samba/smb.conf; then
      say "smb.conf already carries the Mac settings"
    else
      sudo cp /etc/samba/smb.conf /etc/samba/smb.conf.pre-macfix
      # into [global], right after its header
      sudo awk '
        { print }
        /^[[:space:]]*\[global\][[:space:]]*$/ && !done {
          print "# pistorm-macfix: Finder metadata as xattrs, not ._ files; no .DS_Store"
          print "   vfs objects = catia fruit streams_xattr"
          print "   fruit:metadata = stream"
          print "   fruit:resource = xattr"
          print "   fruit:model = MacSamba"
          print "   fruit:veto_appledouble = yes"
          print "   fruit:nfs_aces = no"
          print "   fruit:wipe_intentionally_left_blank_rfork = yes"
          print "   fruit:delete_empty_adfiles = yes"
          print "   fruit:posix_rename = yes"
          print "   veto files = /.DS_Store/"
          print "   delete veto files = yes"
          done = 1
        }' /etc/samba/smb.conf.pre-macfix | sudo tee /etc/samba/smb.conf >/dev/null
      if testparm -s /etc/samba/smb.conf >/dev/null 2>&1; then
        sudo systemctl restart smbd
        say "Samba: vfs_fruit on, .DS_Store refused (backup: /etc/samba/smb.conf.pre-macfix)"
        warn "Reconnect the share on the Mac for the new behaviour to take effect"
      else
        sudo cp /etc/samba/smb.conf.pre-macfix /etc/samba/smb.conf
        warn "testparm rejected the edited smb.conf - restored the original, nothing changed"
      fi
    fi
  else
    say "Samba not installed here - only the cleaner and its timer were set up"
  fi
fi

# --------------------------------------------------------------------------
say "Done."
echo
summary
echo
echo "  Runtime tree : $ROOT"
if [ -x "$HERE/emulator" ]; then
  echo "  Emulator     : $HERE/emulator  (built)"
else
  echo "  Emulator     : not built yet  ->  make -C \"$HERE\""
fi
if [ -x "$HERE/stl" ]; then
  echo "  STL          : $HERE/stl  (built - the machine boots into it;"
  echo "                 doc/STL.md)"
else
  echo "  STL          : not built yet  ->  make -C \"$HERE\" stl"
fi
if [ -x "$HERE/stboxmetal" ]; then
  echo "  stboxmetal   : $HERE/stboxmetal  (built - a psctrl.cfg build with"
  echo "                 'engine metal' runs it; doc/STBOX-METAL.md)"
else
  echo "  stboxmetal   : not built yet  ->  make -C \"$HERE\" stboxmetal"
fi
echo "  Bring your own : TOS ROM -> $ROOT/roms/   (or use the bundled EmuTOS)"
echo "                   games/images -> $ROOT/dkimages/"
echo "  GEM programs : $ROOT/atari-share/apj-os/natfeats/"
[ -e "$ROOT/atari-share/APJOS.VER" ] && \
echo "  APJ-OS       : v$(cat "$ROOT/atari-share/APJOS.VER")  (S:\\APJOS.VER)"
echo "                 (point a HOSTFS drive at $ROOT/atari-share)"
echo
if [ -e "$ROOT/atari-share/apj-os/natfeats/ARANYM.SYS" ]; then
  echo "  fVDI driver (APJ-OS) - to be copied by hand, on the Atari:"
  echo "      S:\\apj-os\\natfeats\\ARANYM.SYS  ->  C:\\GEMSYS\\ARANYM.SYS"
  echo "      Keep the old one under another name, then restart. Fixes 32-bit"
  echo "      video in Basilisk II. Skip it if your APJ-OS already has it."
  echo
fi
echo "  HOSTFS drives on plain TOS / EmuTOS (PSHOSTFS):"
echo "      floppy image -> $ROOT/dkimages/fdd/pshostfs.st  (AUTO\\PSHOSTFS.PRG)"
echo "      1. the [gem] build in a new psctrl.cfg has  hostfs Q $ROOT/gem-share"
echo "         (an existing psctrl.cfg is kept - add that line to it yourself)"
echo "      2. mount the floppy as A: - in the cfg:"
echo "             fdd $ROOT/dkimages/fdd/pshostfs.st"
echo "         and boot TOS."
echo "      3. it prints e.g. 'PSHOSTFS: Q: on the Pi'. To keep it, copy"
echo "         PSHOSTFS.PRG into C:\\AUTO and take the floppy out."
echo "      On the TOS desktop: Install Disk Drive Q, then Save Desktop."
echo "      Not needed under MiNT (hostfs.xfs does it there)."
echo
echo "  STBOX (ST games in a GEM window):"
echo "      TOS for the box -> $ROOT/roms/stbox-tos.rom"
echo "        (TOS 1.04/2.06 or 192/256K EmuTOS; the bundled Aranym EmuTOS"
echo "         is for the main machine and will NOT boot the box)"
echo "      game images (.st/.msa) -> $ROOT/atari-share/apj-os/STBox/"
echo "      then run STBOX.PRG from apj-os/STBox on the HOSTFS drive."
echo "      Running without the service? export PISTORM_STBOX_TOS yourself."
echo
if [ -e /etc/systemd/system/psweb.socket ]; then
  echo "  Web browser  : psweb.socket enabled; run WEBGEM.PRG from the HOSTFS drive"
  echo
fi
if [ -e /etc/systemd/system/psdos.socket ]; then
  echo "  DOS games    : psdos.socket enabled; put games in $ROOT/atari-share/dosgames"
  echo "                 (a folder or a .ZIP each) and open them with DOSGEM.PRG"
  echo
fi
echo "  Media on another PC or NAS? cifs-utils is installed. Mount the share"
echo "  as a subdirectory of atari-share and it appears on the HOSTFS drive:"
echo "      mkdir -p $ROOT/atari-share/media"
echo "  then one line in /etc/fstab - doc/INSTALL-README.md has the full recipe,"
echo "  including why 'nofail' is not optional on a headless Pi."
echo
warn "Reboot to apply the boot-file changes:  sudo reboot"
