# STL — the ST Launcher

STL is what the machine boots into. It replaces the pre-boot setup page:
the desktop comes up on the ST's own monitor, every `psctrl.cfg` build is an
icon on it, and launching one starts that build (the JIT emulator, or
stboxmetal for an `engine metal` build) on the whole screen. When the build
ends you are back at the STL desktop.

STL runs on the Pi with the 68k halted, like the setup page did. It runs no
GEM or TOS programs itself: those only ever run inside a launched build.

## Building and starting

`make` builds `stl` with the emulator and stboxmetal (`make stl` alone).
`run-pistorm.sh` starts it whenever `./stl` exists, so with the
`pistorm.service` autostart the machine boots straight into it:

    sudo systemctl restart pistorm          # or power the Atari on

By hand (stop the service first):

    sudo systemctl stop pistorm
    cd ~/pistorm-atari-jit
    sudo sh run-pistorm.sh                  # STL, then whatever it launches
    sudo ./stl --config ../configs/psctrl.cfg   # STL alone, one pass

`PISTORM_STL=0 sh run-pistorm.sh` brings the old setup page back.

## The screen

Medium resolution (640×200, 4 colours) on a colour monitor, high (640×400)
on a mono one, from the monitor sense line. Both use the same layout:

- **Desktop:** one icon per build, up to 16. The icon says what the build
  is: an emulated machine by its `machine` - a grey ST wedge (`st`, or no
  `machine` line), a white STE wedge with a dark stripe and coloured keys
  (`ste`), a Mega ST box on its keyboard (`megast`), a dark Falcon wedge
  (`falcon`) - and every metal build, a rendition of the real machine
  itself, a 68000 chip. *My Machine* (`[my-machine]`) is the real machine
  on the metal engine, written by STL at its first start
  ([PSCTRL-CFG.md](PSCTRL-CFG.md#my-machine---the-real-machine-written-for-you)).
- **Dragging icons:** press on an icon and move it - a frame shows the cell
  it will land in on an 8 x 4 grid; drop it there (onto another icon: the
  two swap). Every icon's place is then kept as `stl_icon col,row` in its
  own section, so a rename keeps it, a duplicate starts beside it, a delete
  takes it away. Icons that were never moved fill the first four columns
  in order, as before. The arrows move to the nearest icon that way.
- **Details line:** one line along the bottom, above the taskbar: the
  selected environment's name, then (as far as they fit whole, in this order)
  *Machine* (Atari ST / STE / Mega ST / Falcon, and the TOS in its ROM file:
  `TOS 2.06`, `EmuTOS`, or the file name if it cannot be read),
  *Memory* (ST-RAM from `stram_size` / `falcon_stram`, 4MB when unset, plus
  TT-RAM; a metal build uses the board's), *CPU* (a metal build says
  *68000 8 MHz, real chips*), *Blitter* (real chip / emulated / none, or the
  machine's default), *IDE* and *ACSI* (off, or on with the first image and
  how many more), *Screen*. Usually the first three fit; the rest are in
  the environment's settings (F2).
- **My Machine** (F8, or *My Machine…* in the start menu; Enter, Esc or a
  click closes it): the real hardware, asked over the bus when STL
  starts (68k halted, nothing emulated): the machine (ST / STE / Mega ST /
  Mega STE) and its TOS, ST-RAM per bank, the blitter (real chip or none),
  the monitor and frame rate, IDE (the IDE status register answers or not),
  ACSI (a TEST UNIT READY to IDs 0-7 through the DMA chip; the IDs that
  answer are listed). The machine, banks, blitter and TOS come from the same
  probe that writes the *My Machine* build (`[my-machine]`).
- **Taskbar:** the *STL* start button, the PiStorm's CPLD firmware
  (`FW 1.1b`), Pi temperature,
  date and clock. Click the temperature to switch Celsius / Fahrenheit, the
  date to switch day/month/year and month/day/year, the clock to switch
  24 / 12 hour; saved as `[psctrl] temp c|f`, `date dmy|mdy` and
  `clock 24|12` (the last two are the keys the setup page used).
- **Pi state**, left of the temperature, from the firmware's
  `get_throttled` word (what `vcgencmd get_throttled` prints), read once a
  second through the VideoCore mailbox: `PI OK` when there has been no
  under-voltage and no temperature limit since boot; otherwise `UV`
  (under-voltage) and/or `TEMP` (soft temperature limit) - in a filled box
  while it is happening, in plain text once it has passed. On HDMI `PI OK`
  is green and `UV` / `TEMP` red; the ST monitor keeps its four pens. A
  click shows the raw value and every condition, frequency capping and
  throttling included. Every change is printed to the console / journal.
  STL only reads it: the since-boot bits are never cleared.
  `PISTORM_STL_THROTTLED=0x50005` fakes a value, to see how it looks.
- **Start menu:** *Files…*, *New environment…*, *Pi status…*, *My Machine…*, *HDMI display* (on / off / only),
  *STL settings…*, *Restart STL*, *Exit to console*, *Shut down…*. The environments themselves are on the desktop.
- **Right-click on an icon:** *Launch*, *Settings…*, *Rename…*, *Duplicate…*,
  *Delete…*. A name typed in *New environment…*, *Duplicate…* or
  *Rename…* is shown exactly as typed - capitals, spaces and all (`STe`,
  `Mega ST 4MB`) - and kept as `stl_title` in the build's section; the
  section itself is that name in lower case, spaces as `-`, only letters,
  digits, `-` and `_`, at most 15 characters (`[ste]`, `[mega-st-4mb]`),
  as the dialog shows while you type. A rename that only changes case or
  spacing keeps the section and changes the shown name. *Rename…* renames the section in place (its place on the
  desktop and its comments stay) and moves `[psctrl]`'s `stl_last`,
  `stl_autolaunch`, `stl_play_env` and `boot` to the new name; renaming
  *My Machine* means a fresh *My Machine* is probed and written at the next
  start. *Delete…* clears those four keys when they named it.

**HDMI.** STL shows the same desktop on HDMI, scaled, when any of these
holds:
- `hdmi_only` in `[psctrl]`, or the environment launched last has
  `hdmi_only` - whoever watches only HDMI finds STL there when the build
  ends;
- the start menu's *HDMI display* is on (`[psctrl] hdmi on`; switches live);
- no ST memory answers at all.
Safe mode drops the plain mirror but never an HDMI-only setup. Only the
rows that changed are redrawn on the panel, so the pointer stays light.

## Keys and mouse

The ST's own keyboard and mouse, USB/Bluetooth keyboards and mice, and
gamepads all work. Devices are picked up whenever they appear - a Bluetooth
keyboard or mouse that connects after STL has started, or wakes from its
sleep as a new device, a USB one plugged in later - and let go when they
vanish. Each shows in the journal (`journalctl -u pistorm`) as
`[STL] input: + event5 "name" (bluetooth) mouse` / `- event5`.

| | |
|---|---|
| arrows | move to the nearest build that way |
| click | select a build (on the desktop or in the start menu) - never launches |
| double-click, Enter, pad A or Start | launch the selected build |
| a letter | jump to the next build starting with it |
| Tab, Esc, F1, the start button, right-click off an icon | start menu |
| F2, or right-click → *Settings…* | the selected environment's settings |
| F3, or *Files…* | the file manager |
| F4, or *New environment…* | a new environment |
| F5, or *Pi status…* | the Pi's status window |
| F8, or *My Machine…* | the real machine: what it is, TOS, ST-RAM, blitter, IDE, ACSI, monitor |
| F6, or *HDMI display* | HDMI on / off (the menu shows on, off, or *only* with `hdmi_only`) |
| F9, or *Bluetooth…* | Bluetooth controllers: scan, pair, connect, disconnect, forget (see *Bluetooth* below) |
| *Pad mappings…* | what the pad's buttons do, for every build: Normal, Jaguar (the Jaguar pad and keypad), Space Cadet, or your own (see [GAMEPAD_README.md](GAMEPAD_README.md)) |
| F7, or *STL settings…* | STL's own settings: what starts at power-on and after how long, the build floppies play on, the USB/Bluetooth mouse speed |
| F10, or *Shut down…* | shut the Pi down, after a confirm |
| wheel of a USB mouse on the Pi | scrolls what is under the pointer: a Files pane or place list, the settings list or a drop-down, the events log (three rows a notch). The ST's own mouse port has no wheel line, so a wheel on an adapter there cannot reach STL; in a launched build a USB wheel gives Up/Down arrow keys, as an Eiffel does |
| Help (F12 or PgUp on a PC keyboard) | screen dump → `../screendumps/screendumpN.png` beside the emulator, numbered on from its own (`$PISTORM_SCREENDUMP_DIR` if set); 640×400, the colours on screen |
| Help during the start-up splash | safe mode |

Inside a launched build, everything is as it was: Ctrl+Alt+Undo (Ctrl+Alt+End
on a PC keyboard) ends it, and with STL that means **back to STL**, not to
the setup page. So does the ST's reset button, APJ-OS's *Restart*, and a
build that fails to start. Ctrl+Alt+Shift+Undo still shuts the Pi down.
Plain Help is the build's own key there; Ctrl+Alt+Help (Ctrl+Alt+PgUp on a
PC keyboard) takes the screen dump instead - the HDMI picture, to the same
`screendumps/` folder, also inside a captured DOSGEM window. From a PC
keyboard the key never reaches the build; from the ST's keyboard it does,
and TOS may treat Alt+Help as a hardcopy request.

## Pi status and events

*Pi status…* (start menu, or a click on `PI OK` / `UV` / `TEMP` in the
taskbar) opens a window of live figures, refreshed once a second:

| | |
|---|---|
| CPU | load per core: 0-1 Linux, 2 the JIT, 3 the bus |
| Clocks | ARM now (and its maximum), core (VPU), V3D - measured, through the VideoCore mailbox |
| Volts | core, SDRAM controller, I/O and PHY (what `vcgencmd measure_volts` reads) |
| Temp | the SoC, against the 80 C soft and 85 C hard limits |
| Power | under-voltage, ARM frequency capped, throttled, soft temperature limit: *NOW*, *since boot, not now* or *never since boot* |
| Memory | Pi RAM used of total, GPU memory |
| SD card | free space, SD errors seen this session |
| Pi / Kernel | model, kernel, uptime |
| Network | IP address and interface, Wi-Fi link quality |

The Pi 4 cannot measure its 5 V input: under-voltage is the firmware's flag.

**Events** (E, Tab or the *Events…* button) lists what has happened, newest
first, kept across reboots in `stl-events.log` beside psctrl.cfg (trimmed to
the last 200 lines past 1000):
- each throttle condition starting and clearing while STL runs; one that
  happened while a build ran (its since-boot bit is new) is logged when
  STL comes back;
- kernel log lines that matter, read from `/dev/kmsg` - SD card errors and
  timeouts, filesystem errors and read-only remounts, the out-of-memory
  killer (naming the program), the kernel's own under-voltage message.
  STL remembers the last record it read (in /run), so what happened
  during a build is caught when it comes back;
- how each environment ended (run-pistorm.sh records the exit code: normal,
  failed to start, crashed with a signal), launches, the ST's reset button,
  ST power lost.

A warning or error also shows as a toast above the taskbar for 10 seconds.
Esc or the right button closes the window.

## Bluetooth

*Bluetooth…* (F9) lists the Bluetooth game controllers, keyboards and mice
BlueZ knows - connected first, then paired, then ones a scan found -
with their state and address. Speakers, phones and computers are left out.

| key | |
|---|---|
| S, *Scan* | 12 s of discovery: put the controller in pairing mode first (Xbox: hold the small pair button until the logo flashes fast) |
| Enter | a new one: pair, trust and connect it; a paired one: connect; a connected one: disconnect |
| Delete, twice | forget it (BlueZ `remove`) |
| Esc, F9, right-click | close |

Pairing is `tools/pair-gamepad.sh <mac>` - the same script as from the
shell (one bluetoothctl session with a NoInputNoOutput agent, three tries,
the stale-key check); its progress shows under the list. Everything else
goes through `tools/stl-bt.sh`. Both run in a thread, so the screen never
waits on them. A paired, trusted controller reconnects by itself when it
is switched on and builds pick it up by hotplug; nothing is written to
psctrl.cfg. `STL_BT_TOOLS` names another folder for the two scripts.

## Files

*Files…* (start menu, or F3) is a two-pane file manager for the Pi's side
of things. Each pane shows one **place**, picked from its drop-down list
(click the bar, or F1):

- every `hostfs` share of every environment, by drive letter (`Q: gem-share`);
- *Disk images*, *Floppy images*, *ROMs*: `disk_path`, `fdd_path`, `rom_path`;
- USB sticks and drives the Pi has mounted under `/media` (`USB: …`);
- folders listed in `[psctrl] places` (comma separated);
- *Pi home*: the pistorm user's home;
- SMB network shares (`Net: <name>`). *+ Add network share…*, the last line
  of the list, asks for the share (`server/share`, e.g. `mac-mini/atari`),
  a user and password (no user: a guest) and a name (taken from the share
  until you type one). STL mounts it at `/mnt/stl/<name>` (`mount -t cifs`,
  cifs-utils) in the background, at every start and when it is added, and
  leaves it mounted when a build starts, so a build can use it as
  `hostfs N /mnt/stl/<name>`. It is kept as `[psctrl] smb <name>
  //server/share [user=…]`; the password only in `/etc/stl/smb-<name>.cred`
  (root, 0600), never in psctrl.cfg. Delete or F8 on it in the list takes
  it out and unmounts it.

A pane lists up to 65536 entries of a folder (it says so if there are more); a name too long for the column shows its start, a `~` and its end. A pane never goes above its place. Folders come first, in natural order
(FILE2 before FILE10); names starting with `.` are not listed. The pane
with the blue bar is the active one; Copy and Move go from it to the other.

| | |
|---|---|
| arrows Up/Down, Home, a letter | move |
| Enter, double-click | open a folder (`..` goes up) |
| Backspace | up a folder |
| Tab, Left/Right, a click in a pane | the other pane |
| Space | mark / unmark, then down (operations take the marked items, else the one under the cursor) |
| F5 *Copy*, F6 *Move* | to the other pane, after a confirm. Nothing is ever overwritten |
| F2 *Rename*, F7 *Folder* | type the name, Enter |
| F8 / Delete *Delete* | moves into `.trash` at the top of the place (a time stamp is added if the name is there already) |
| Esc, right-click, *Close* | back to the desktop |

**Zip files open like folders.** Enter or double-click on a `.zip` (found
by its `PK` start, whatever the name) unpacks it under `/tmp/stl-zip` and
shows it; the path line reads `/GAMES.ZIP > /`, and `..` (or Backspace) at
its top goes back out, dropping the unpacked copy. Inside, everything reads
as normal - view, open a disk image, copy or drag out, and double-click a
`.st` / `.msa` to play it - but it is read-only: nothing is copied, moved,
renamed, made or deleted in it. Stored and deflated entries are unpacked
(up to 512 MB in all); encrypted, ZIP64 and other entries are left out and
counted. A floppy played from a zip runs from the unpacked copy, so what a
game writes to it is not kept - copy the disk out first for that. Copies
left by an earlier STL are cleared when Files first opens.

**Playing a floppy:** double-click a `.st` or `.msa` on the Pi (not one
inside a disk image) and, after a Play/Cancel confirm, it boots in drive A
of the build named by `[psctrl] stl_play_env`, else the first build with
`engine metal` (the real ST's own chips), else one picked from a list.
psctrl.cfg is not changed: STL writes `stl-play.cfg` beside it - a copy
with an `[stl_play]` section, the build's keys with this disk as `fdd A:`
and its other disks after it (on metal, Ctrl+Alt+F2.. puts those in) - and
run-pistorm.sh launches from that (the second line of /run/stl-launch).
Ctrl+Alt+Undo comes back to STL. Enter on a floppy still opens it as a
folder.

**Looking at a file:** Enter or double-click on a file that is not a disk
image, or F3 on any file (an image too: F3 shows it in hex), opens a viewer:

- **text** (no NULs, mostly printable): wrapped at the window's width, tabs
  every 8; Tab switches to hex at the same place.
- **hex**: 16 bytes a row with the characters, read as it scrolls, so any size.
- **pictures**: Degas `.PI1/.PI2/.PI3`, Degas Elite `.PC1/.PC2/.PC3`,
  NEOchrome `.NEO`, on the whole screen. Medium resolution on a colour
  monitor and high resolution on a mono one are shown exactly, with the
  picture's own palette (STL's comes back after). Low resolution is
  doubled across and brought down to 4 colours (picked from the 16 by how much
  each is used); high resolution on colour folds each pair of rows into black,
  grey and white; colour on a mono monitor is dithered.

Up/Down scroll, Left/Right a page, Home the start, G the end, the wheel
scrolls; Esc, Enter, Backspace or a click goes back. A file inside a disk
image is read out to `/tmp` first.

**New img** (F9) makes an empty, formatted disk image in the active pane's
folder - a floppy (360K single sided, 720K double sided, 1.44M high
density: FAT12 with TOS's own layout) or a hard disk (32M, 128M, 256M, 512M,
1G: an AHDI root sector with 1, 2 or 4 BGM partitions, FAT16, kept within
TOS's limits of 65535 sectors and 32766 clusters a partition). Hard-disk
images are sparse: they take room on the Pi only as they fill. EmuTOS reads
them as they are; TOS needs a hard-disk driver (AHDI, HDDRIVER) installed on
C: to boot from one.

**Use in** (F4), with the cursor on an image on the Pi, puts it in a drive of
an environment: pick the environment, then the drive - floppy images (up to
2.88 MB, or .st/.msa/.stx) go in drive A or B, hard disks in IDE 0/1 or ACSI
0-3 (no ACSI on a Falcon). Each drive shows what is in it now; picking a full
one replaces it. It writes the pinned form (`fdd A:name`, `hdd 0:name`,
`acsi 2:name`) - the bare name when the image is in `disk_path` /
`fdd_path`, else its whole path - and turns IDE or ACSI on in that
environment if it was off. One image is never put in two drives of the same
environment.

**Drag and drop:** press on an item and move the mouse. The marked items
go if the one pressed is marked, else just that one. Drop on the other pane
to put them in its folder, or on a folder in either pane to put them in that
folder (the target gets a blue frame; the message line says where). The drop
asks *Copy*, *Move* or *Cancel* (keys: Enter or C, M, Esc). Dropping
anywhere else does nothing. Works into, out of and between disk images too.

STL runs as root: what it creates is handed to the owner of the folder it
lands in, so a share stays writable over Samba.

**Disk images open like folders.** Enter (or double-click) on an image -
a floppy `.ST`, an IDE/ACSI hard-disk image - and the pane goes into it.
A hard disk shows its partitions first (`C: GEM 16M FAT16`, `D: BGM 64M
FAT16`, ...); `..` goes back out. Copy, Move, Rename, New folder and Delete
all work inside an image and between an image and the Pi or another image.

- Partition tables: AHDI (GEM, BGM, F32, XGM extended chains), ICD (the 8
  extra entries), DOS MBR (FAT12/16/32, extended). No table: one FAT volume
  at sector 0 (floppies, superfloppies).
- FAT12, FAT16, FAT32; logical sectors 512 to 16384 bytes (BGM). AHDI GEM
  and BGM partitions are taken as FAT16, as TOS does.
- Word-swapped images (ARAnyM, twisted-cable dumps) are recognised per
  partition and written back in the order they are stored in
  (doc/DISK-BYTEORDER.md); the path line and the partition name say *swapped*.
- Names going into an image are 8.3 in capitals, as TOS wants them. A name
  that does not fit gets a short name (`ANOTHE~1.TEX`) plus a long name, which
  EmuTOS and MiNT show and TOS ignores. Long names are read.
- Delete in an image is for good: there is no trash in it. The confirm says so.
- The FAT is written (both copies) at the end of every operation; file data
  goes in before the entry that points at it.
- An image you cannot write (file permissions) opens read-only and says so.
- `.msa` floppies (Magic Shadow Archiver) open the same way: unpacked into
  memory, and packed back into the file after each change (written to
  `name.msa.new`, then put in place of the old file, owner kept). An MSA of
  part of a disk (not starting at track 0) is not opened.
- Free space: each pane's path line shows the free space where it is (the
  Pi's filesystem, or the partition in an image); an image's partition list
  shows each partition's free space.

While STL is up no emulation is running, so an image is never written by
both at once.

## Settings

*Settings…* (F2, or right-click an icon) opens the environment's settings
window, drawn by STL:

- **Category** is a drop-down list: Machine, Video, Sound, Input, Drives,
  Network, Tuning (Tab opens it, Left/Right steps through it).
- Every setting's **value is a drop-down list**: a list key shows its
  choices, a switch *On* / *Off*, a ROM or disk the files in `rom_path` /
  `disk_path` / `fdd_path` (plus *type a name…*), and anything set can be
  removed from the environment from the same list. A typed value (a number,
  a path) is an edit field in place: Enter accepts, Esc cancels.
- Rows that cannot apply to this environment are greyed with the reason
  (`needs 68020+`, `Falcon only`, `needs ide`); the cursor skips them.
- **Save** writes psctrl.cfg; **Close** (Esc, or the right button) goes back
  to the desktop - with unsaved changes the first Esc only warns.
- Keys: Up/Down a setting, Enter its list, Space on/off (or remove), F10
  save.

The rules behind it are the setup page's own (its editor used as a model:
`spm_*` in `setup_page.c`), so the file ends up exactly as the page would
have written it - the JIT / cpu / machine dependencies, pinned disk slots,
the defaults filled in on save.

**engine metal** fixes two settings: choosing it (or opening an older metal
environment) sets `cpu 68000` and `jit_power 0` - stboxmetal is an 8 MHz
68000, interpreted - and drops what needed more (fpu, mmu, ttram,
jit_cache). The cpu and jit_power rows then show *engine metal* and cannot
be changed until the engine is changed back.

**Not an STE (or Falcon):** DMA sound and the LMC1992 are STE hardware, so
on any other machine choosing the machine - or opening such an environment
- writes `dma_sound disabled` and `lmc 0` (lmc is on when its line is
absent, so it is written out). Both rows stay greyed *STE/Falcon only*.
Choosing STE or Falcon turns both back on (`dma_sound enabled`, `lmc 1`),
so moving an environment from ST to STE does not leave it without them.

*New environment…* asks for a name and opens the new, empty environment's
settings; *Duplicate…* copies one under a new name; *Delete…* asks first.
The name is shown as typed; its section follows the page's rule (lower case
letters, digits, `-` and `_`) - see *Rename…* above.

## psctrl.cfg

STL reads the builds from `psctrl.cfg` and keeps its own keys in the
`[psctrl]` block, so the same file still works with the setup page
(`PISTORM_STL=0`). The page's `countdown` and `boot` are not used by STL.

| key | |
|---|---|
| `stl_last` | the build launched last; STL starts with it selected. Written by STL |
| `stl_autolaunch` + `stl_countdown` | launch this build (or `last`: the build used last) after N seconds, unless a key is pressed or the mouse moved or clicked. No keys: no auto-launch. Set from *STL settings…* (F7) |
| `hdmi` | `on`: show the STL desktop on HDMI as well. Default off; the start menu's *HDMI display* sets it |
| `hdmi_only` | STL on HDMI, whatever `hdmi` says (also when the last environment has it) |
| `clock`, `date` | as for the page; clicking the taskbar's clock / date switches them |
| `temp` | `c` (default) or `f`: the taskbar temperature; a click on it switches |
| `places` | extra folders for *Files…*, comma separated |
| `stl_play_env` | the build a double-clicked floppy plays on (default: the first `engine metal` build) |
| `stl_mouse_speed` | USB/Bluetooth mouse speed in percent, 25-400 (default 100). The pointer also speeds up with fast movement (up to 3x); the ST's own mouse is 1:1 |
| `smb` | a network share for *Files…*: `smb <name> //server/share [user=<user>] [opts=<mount options>]`, one line each. Written by *+ Add network share…* |
| `stl_title` | (in a build's section) the name as typed, shown on the desktop. Written by STL |
| `stl_icon` | (in a build's section) `col,row`: where its icon was dragged to. Written by STL |

The emulator gained one switch for STL: `--build <section>` boots that
build with no setup page (`run-pistorm.sh` passes it).

## Exit codes (run-pistorm.sh)

| STL exits | run-pistorm.sh |
|---|---|
| 44 | runs `./emulator --no-setup --build <the build in /run/stl-launch>`, then STL again (43 from the build: shut down) |
| 42 | STL again (Restart, the ST's reset button, power lost - STL waits for the power on the way up) |
| 43 | shuts Linux down |
| 0 | leaves you at the console; the ST shows a black screen saying so and how to start again |
| anything else | STL again; after 2 in a row with `--safe`; after 5 stops |

**Safe mode** (`--safe`, Help at start-up, or two failures): no auto-launch,
no HDMI mirror. Everything else works.

## Testing without the board

    make stl-host
    ./stl-host --config configs/psctrl.cfg.default --shot out.ppm [--mono] [--keys KEYS]

draws the desktop into `out.ppm` (or `out.png`: a name ending .png gets a PNG) (as the ST monitor shows it, 640×400) after
the keys: `r l u d` arrows, `e` Enter, `m` start menu, `x` Esc, `s` the shut
down dialog, `f` Files, `t` Tab, space, `b` Backspace, `P` place list,
`C` Copy, `N` New folder, `R` Rename, `D` Delete, `'text'` typed,
`@x,y;` pointer to logical x,y, `(` / `)` left button down / up, `[` / `]` wheel. Needs
nothing installed beyond gcc.

## Source

| file | |
|---|---|
| `platforms/stl/stl.c` | start-up, the desktop, the event loop, launching |
| `platforms/stl/stl_gfx.c` | the 640×200 logical canvas, icons, packing onto the Shifter (medium planes / mono with rows doubled), the pointer, screenshots |
| `platforms/stl/stl_input.c` | ST keyboard + IKBD relative mouse over the ACIA; USB keyboards, mice, pads |
| `platforms/stl/stl_env.c` | builds from psctrl.cfg, details, the launch file |
| `platforms/stl/stl_settings.c` | the settings window: category and value drop-down lists over the page's editor model |
| `platforms/stl/stl_view.c` | the viewer: text, hex, Degas/NEO pictures on the whole screen |
| `platforms/stl/stl_prefs.c` | the *STL settings* window: start-up build and countdown, floppy build, mouse speed |
| `platforms/stl/stl_zip.c` | unpacking a `.zip` (stored / deflate) for Files |
| `platforms/stl/stl_fat.c` | FAT12/16/32 inside disk images: AHDI/ICD/XGM/MBR partitions, word-swapped images, long names |
| `platforms/stl/stl_files.c` | the file manager: places, two panes, copy / move / rename / new folder / delete to `.trash` |
| `platforms/stl/stl_sys.c` | Pi temperature, clock |
| `platforms/stl/stl_status.c` | the *Pi status* window and the events log |
| `platforms/stl/stl_bt.c` | the Bluetooth window (F9); `tools/stl-bt.sh`, `tools/pair-gamepad.sh` do the BlueZ work |
| `platforms/stl/stl_map.c` | the Pad mappings page; `platforms/atari/padmap.c` is shared with the emulator |
| `platforms/stl/stl_hw.c` | what the real machine is, for *My Machine* (F8) |
| `platforms/stl/stl_net.c` | SMB network shares for *Files…* |
| `platforms/stl/stl_host_stub.c` | the no-board stubs for `stl-host` |

From the setup page it reuses `shifter_setup.c` (RAM probe, Shifter bring-up,
changed-bytes-only flush), `setup_cfg.c`, the key maps in `setup_input.c`,
`setup_hdmi.c` (with a palette setter added) and `native_probe.c`.
