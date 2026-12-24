# PS3D - a program's frames drawn on the Pi's GPU

Crowd Runner (PSCROWD) keeps its game on the 68k; the Pi's V3D draws it.
Design: crowdrunner-apjos `doc/REWRITE-3D.md`. Phase 0 benchmark:
`tools/ps3dbench` (Pi 5: a worst-case frame 19.5 ms, under 30 fps).

- `ps3d/ps3d` - the renderer, a process of its own on core 1: GBM + EGL +
  GLES 3 on `/dev/dri/renderD128`, no display. Started by the emulator
  when a program opens PS3D; ends when the emulator closes its pipe.
  `make` builds it (target `ps3d-bin`) when the GL headers are there:
  `sudo apt-get install -y libgbm-dev libegl-dev libgles-dev zlib1g-dev`.
  `PS3D_BIN` overrides where the emulator looks (default `ps3d/ps3d`
  beside the emulator); `PS3D_CPU` its core (default 1).
- `ps3d/ps3d_list.h` - the display list the program writes each frame
  (shared word for word with the game).
- `ps3d/ps3d_proto.h` - the shared memory between the two.
- `platforms/atari/ps3d/ps3d_client.c` - the emulator's side.
- NatFeat `PS3D`: VERSION, OPEN (the pack's GEMDOS path, on a HOSTFS
  drive), STATUS, FRAME (put the last picture in the window through its
  visible rectangles, hand over the new list), CLOSE, STATS.

`ps3d --test LIST PAK OUT.ppm [N]` draws a saved list (timed with N > 1).
