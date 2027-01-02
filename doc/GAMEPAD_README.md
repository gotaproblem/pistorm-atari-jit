# USB/Bluetooth game controllers → Atari joysticks

`usb gamepad` in the cfg. Xbox pads (and any other evdev gamepad) plugged
into or Bluetooth-paired with the Pi 4 become the ST's joysticks, on the
main machine (TOS/GEM, APJ-OS) and inside STBOX, on an ST or an STE host.
Joystick only: the pad never drives the GEM pointer.

## Mapping

| Pad                  | ST joystick (IKBD)         | STE joypad ($FF9200/2) |
|----------------------|----------------------------|------------------------|
| pad 0 (first found)  | joystick 1, game port, $FF | joypad A               |
| pad 1                | joystick 0, mouse port, $FE| joypad B               |
| D-pad / left stick   | up/down/left/right         | directions             |
| A (or BTN_TRIGGER)   | fire                       | A                      |
| B                    | –                          | B                      |
| X                    | –                          | C                      |
| Y                    | –                          | OPTION                 |
| Start                | Space bar                  | PAUSE                  |

The left stick engages at 50 % of its travel and releases at 35 %
(hysteresis), so a stick resting near the threshold cannot chatter packets
down the 7812.5 bps IKBD link. Axis ranges come from `EVIOCGABS`: wired
`xpad` reports ±32767, the Bluetooth HID path 0..65535, and both work.

## Pad mappings (per profile: STL, Input tab)

What each pad button does is set per profile: a profile's settings
(F2), **Input** tab, **pad mapping**, picks one of the named mappings.
The list of mappings and their buttons are edited on STL's **Pad
mappings** page (start menu, *Pad mappings...*); the page shows which
profiles use each.

- **Normal** (no `pad_map` line) is the table above. It is not edited; a
  profile's `pad_key` lines (below) apply only under Normal.
- **jaguar**, **spacecadet**, **basilisk** and **dread** are written in the first
  time the page opens, and are then ordinary mappings to change, rename or
  delete. `pad_maps_seeded` in `[psctrl]` lists the ones already written,
  so a built-in added in a later version still arrives on an existing
  install (once).
- On the page: **Return** edits, **N** makes a new mapping (a copy of the
  selected one), **R** renames (profiles using it follow), **Delete**
  (twice) deletes (profiles using it go back to Normal).

The editor lists the buttons - A B X Y, LB RB LT RT, View, Menu, L3 R3,
the four d-pad directions and the two sticks - each with what it does.
Return picks a target from the list; **F** makes a button the joystick's
fire as well; Delete puts it back to Normal. Saved as you go. A button's
targets:

- Nothing; Joystick fire; Joystick up / down / left / right
- Jaguar A / B / C / Option / Pause, and Keypad 0-9 `*` `#` - the Jaguar
  pad on the STE / Falcon enhanced joypad port, keypad included (columns
  1-3 of `$FF9202`: `* 7 4 1`, `0 8 5 2`, `# 9 6 3`)
- Mouse left button / Mouse right button (the IKBD mouse's, with the real
  mouse's)
- Any ST key (held while the button is)

A stick's targets:

- Nothing
- Keys W A S D, or Cursor keys: up / left / down / right held while the
  stick is pushed past half way (on at 50 %, off below 35 %)
- Mouse: moves the IKBD mouse - nothing inside 20 %, then faster the
  further it is pushed (900 ST counts a second at full, before the
  profile's mouse scale); it adds to the real mouse

A mapped button does its targets and stops doing its normal job; so does
a mapped left stick, which is otherwise the joystick (the right stick
does nothing at Normal). Menu presses Space only while it is left at
Normal.

The built-in **jaguar** mapping:

| Xbox | Jaguar |
|---|---|
| X / A / B | C / B / A (left to right, as on the Jaguar pad); A is also the joystick's fire |
| View / Menu | Option / Pause |
| LB / RB | keypad `*` / `#` |
| LT / RT / Y / L3 / R3 | keypad 1 / 2 / 3 / 4 / 5 |
| D-pad, left stick | directions |

**spacecadet** is the 3D Pinball layout below.

**basilisk** is for Basilisk II (Mac): its Atari port ignores the joystick
and Mac games play from the keyboard, so the pad presses keys. Basilisk
turns the ST's Alternate into the Mac's Command key (the Mac's Option has
no ST key). The left stick stays the joystick, which Basilisk ignores -
steer with the D-pad.

| Xbox | ST key (Mac) |
|---|---|
| D-pad | cursor keys |
| A / B | Space / Return |
| X / Y | Control / Alternate (Command) |
| LB / RB | left / right Shift |
| Menu / View | Esc / Tab |

**dread** is for Dread (KK/Altair, Atari ST). Its controls were read
from the game itself (its IKBD handler and the keys its code tests):
W / S forward and back, A / D strafe, Q / E turn, mouse X turns, 1-9
weapons, Space opens doors and uses, Esc the menu (the menu also takes
W S A D, the cursor keys, Return and Space), and a mouse button fires.

| Xbox | Dread |
|---|---|
| Left stick | W A S D: walk and strafe (and the menu) |
| Right stick | the mouse: turn |
| RT / LT | left / right mouse button |
| LB / RB | Q / E: turn |
| A / B | Space (use, open) / Return |
| D-pad up / right / down / left, X, Y | keys 1 / 2 / 3 / 4, 5, 6: weapons |
| Menu | Esc |

In `psctrl.cfg`:

    [falcon]
    pad_map jaguar                  this profile's mapping (Input tab)

    [psctrl]                        written by the Pad mappings page
    pad_maps jaguar spacecadet      the mappings, in page order
    map_jaguar_a jag_b fire         a button not left at Normal

Targets in the file: `none fire joy_up joy_down joy_left joy_right jag_a
jag_b jag_c jag_option jag_pause kp_0`..`kp_9 kp_star kp_hash key_<key>`
(the keys below) `mouse_left mouse_right`; for the sticks (`map_<name>_ls`,
`map_<name>_rs`) `none stick_wasd stick_arrows stick_mouse`. The emulator reports the mapping at start
(`[JOY] pad mapping: jaguar (12 buttons mapped)`).

## From the desktop: PSPAD.PRG

`PSPAD.PRG` does the same from TOS, GEM or APJ-OS, without a restart - to
set the pad up before running a game:

- Click a mapping: the pad uses it at once, until the machine restarts.
  **Keep** makes it the profile's (its `pad_map` line).
- The lower half shows what each button does, and lights up the ones held,
  so the pad can be tried. While a pad button is held PSPAD ignores the
  keys and mouse buttons its mapping presses.
- Click a button to choose what it does (**+ Fire** adds the joystick's
  fire). Saved in the mapping at once, as on STL's page: every profile
  using that mapping gets it. Normal is fixed; **New** makes a copy of the
  mapping in use under a name of its own. Renaming and deleting are STL's.
- Keys: arrows, Tab (mappings / buttons), Return, `N`, `K`, `+`, `T`,
  Esc. In the list of choices a letter or digit jumps to that key.

The profile needs `usb gamepad` (STL: Input tab). It talks to the emulator
through the `PSPAD` NatFeat (`platforms/atari/padlive.c`); STL's page and
PSPAD read and write the mappings through the same code (`padmap_cfg.c`).
A mapping changed on STL's page is read when PSPAD starts.

## Buttons as keys (`pad_key`), under Normal

A profile can still carry `pad_key` lines; they are used only while its
pad mapping is Normal. A mapping does the same job and can be shared.

A game that plays from the keyboard gets the pad through `pad_key` lines in
its profile, one per button:

    pad_key <button> <key>

The button then holds that key down for as long as it is held, and stops
doing its joystick/joypad job (no fire, no STE/Jaguar pad button). Buttons
without a line keep the table above. Both pads use the same lines; two
buttons on one key hold it while either is down.

- Buttons: `a b x y lb rb lt rt start back l3 r3`. `lt`/`rt` are the
  digital trigger or the analogue one past half (on at 50 %, off below
  35 %). A `start` line replaces Start's Space bar.
- Keys: `a`-`z`, `0`-`9`, `f1`-`f10`, `space return esc tab backspace up
  down left right lshift rshift control alternate capslock help undo
  insert home delete minus equals slash dot comma semicolon quote
  backslash backquote lbracket rbracket`, the characters `/ . , - = ;`,
  or an ST scancode (`$2C`, `0x2C`).
- Each line is reported at start (`[JOY] pad_key: lb presses z (scancode
  $2C)`), and a wrong one says what was wrong.

3D Pinball - Space Cadet (Falcon) in `[falcon]`:

    pad_key lb z
    pad_key lt z
    pad_key rb slash
    pad_key rt slash
    pad_key a down
    pad_key x x
    pad_key b dot
    pad_key y up
    pad_key start p
    pad_key back f2

LB/LT left flipper, RB/RT right flipper, A the plunger (hold, release),
X/B/Y nudge left/right/up, Start pause, Back new game.

## How it rides on `kbd usb`

`platforms/atari/joy_usb.c` owns the pad state and mapping; the evdev
reading, hotplug, the IKBD command state machine and the ACIA injection ring
are `kbd_usb.c`'s, exactly as for USB keyboards and mice. Either cfg line
alone brings the injection layer up (`kbd usb` opens keyboards and mice,
`usb gamepad` opens gamepads); the real-IKBD detection and the
`merge`/`standalone` modifiers apply to both.

Joystick packets follow the IKBD's rules, checked against Hatari's
`ikbd.c`:

- After a reset both mouse and joystick reporting are on.
- `$14` (joystick event reporting) turns the mouse **off** – except inside
  the ~63 ms reset window after a `$08` or `$12`, when both stay on
  (Barbarian, Hammerfist); `$12` + `$1A` inside the window also leaves both
  on. `$14` forgets the previous joystick state, so held directions are
  re-sent.
- While the mouse is on, joystick 1's fire button is the **right mouse
  button** (it goes in the `$F8` header) and joystick 0 – the mouse port –
  is not reported at all.
- `$16` (interrogate): with the real IKBD present its `$FD j0 j1` reply is
  parsed and the pads OR'd in; with it quarantined the reply is synthesised.
- `$17` joystick monitoring and `$19` keycode joystick are not implemented
  (Hatari doesn't either).

Only changes go on the wire, so an idle pad costs nothing.

## STE enhanced joypad ports

On an STE/Mega STE host the `$FF9200`/`$FF9202` chips are real; the emulator
reads them and clears the bits the pads hold (active low), so a real pad on
the real socket still works. Column select is the low byte written to
`$FF9202` (Jaguar-pad layout: bit 0/4 stick + A + PAUSE, 1/5 B, 2/6 C, 3/7
OPTION; keypad rows read as nothing). The Mega STE DIP switches in the high
byte of `$FF9200` pass through untouched. On a plain ST the read bus-errors
before anything is merged, so the guest sees exactly what the hardware does
and no machine-type switch is needed.

## STBOX

While the sandbox window is focused the pads go to the box's IKBD model
(`stbox_joypad_event`), which now follows the same rules as above and
answers `$16` with the pad state; the STE tier's `$FF9200`/`$FF9202` are
served from the same state. Fixed on the way: the box had joystick events
OFF at power-on and after reset (a real IKBD has them on), never silenced
the mouse on `$14`, and answered `$16` with zeros.

## stboxmetal

A metal build (`engine metal`, [STBOX-METAL.md](STBOX-METAL.md)) reads the
pads on core 1 through the same mapping: the first pad is joystick 1, the
second joystick 0, Start is the Space bar. They go to the box's IKBD model
alongside the real ST's own joysticks. `usb off` in the build turns them
off. A frame capture's log prints each pad's state (buttons, hat, stick).

## DOS (psdos / DOSGEM)

While the DOSGEM window is on top the pads are DOS's - no click to
capture needed, a pad cannot steer the desktop. `joy_usb_tick` hands the
whole pad (`dos_pad` hook: every button incl. L3/R3, both sticks,
analogue triggers; `JOYB_*` bits) to `psdos_pad()`, which sends it to
psdos as one `PSDOS_CMD_PAD`; psdos answers the core's
`RETRO_DEVICE_JOYPAD` and `RETRO_DEVICE_ANALOG` reads from it. Buttons go
by position as a RetroPad: Xbox A/B/X/Y = RetroPad B/A/Y/X. The Atari is
sent a release when DOS takes the pad and the pad afresh when it gives it
back; psdos lets go of everything when the window loses the top. The real
ST joystick ports ($FE/$FF packets) follow the same rule. Pad 0 / ST port
1 is DOS port 1, pad 1 / ST port 0 DOS port 2.

DOSBox Pure decides what the pad does: a game in its database gets its
own mapping, anything else the Generic Keyboard preset (d-pad/left stick
= arrows, A = Ctrl, B = Alt, X = Shift, Y = Space, Start = Enter,
Back = Esc). Its start menu (L/R tabs) has the Gamepad Mapper for other
presets (joystick, Gravis, mouse on a stick) and per-button edits, saved
with the game.

## Pi side

Wired: the stock Pi kernel has `xpad` – just plug in (360, One, Series X|S).

Bluetooth, the short way – `sudo tools/pair-gamepad.sh` scans, pairs
(retrying while you hold the pair button), trusts, connects and checks the
kernel made an input device. A pad that is paired but gives no input
device (a stale key: btmon says "PIN or Key Missing") is re-paired fresh
by itself. `--fresh` forgets a stale bond first; a MAC or
a name substring picks the pad. Pairing is a one-off: a trusted pad
reconnects by itself when you press its power button, and the emulator
picks it up by hotplug.

Bluetooth by hand (One S model 1708, Series X|S model 1914; update the
pad's firmware first with the Xbox Accessories app):

    bluetoothctl
      power on
      agent on
      default-agent
      scan on            # hold the pair button until the X flashes fast
      pair    XX:XX:XX:XX:XX:XX
      trust   XX:XX:XX:XX:XX:XX
      connect XX:XX:XX:XX:XX:XX

If it connects and then drops (X keeps flashing) and `journalctl -u
bluetooth` shows `hog-lib.c ... unlikely error`, the pad is refusing GATT
reads on the new bond. Put in `/etc/bluetooth/main.conf` under
`[General]`:

    ControllerMode = dual
    JustWorksRepairing = always
    Privacy = device

restart bluetooth, `remove` the pad and pair again; if it still loops,
update the pad firmware (5.09 is known to do this; 5.1x fixed it). The
`[ConnectionParameters]` info-file hack seen online is for a different
(timeout) loop – a malformed block makes BlueZ drop the device entirely.

Not recommended: xpadneo (DKMS against the 64-bit kernel from the armhf
userland) and the Xbox Wireless Adapter dongle (needs out-of-tree `xone`).

Check the pad before blaming the emulator: `sudo apt install evtest`,
`sudo evtest`, pick the pad, press everything. The emulator logs
`[JOY] pad 0: Xbox Wireless Controller -> ST joystick 1 (game port), STE pad A`
when it takes one; pads are grabbed with the keyboards (F12 releases).
PSCTRL's host-input word gets bit 4 = a gamepad is attached.
