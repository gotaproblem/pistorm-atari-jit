// SPDX-License-Identifier: MIT
//
// PS3D - the emulator's side of the ps3d renderer (doc/PS3D.md).
//
// A program (Crowd Runner) sends a display list each frame; ps3d, a
// process of its own on core 1, draws it on the GPU and leaves the
// picture in shared memory; the NatFeat handler copies it into the
// program's window. Nothing here blocks the 68k thread: starting ps3d is
// a posix_spawn, the rest is reading and writing shared words.
#ifndef PS3D_CLIENT_H
#define PS3D_CLIENT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS3D_API_VERSION 1

/* NatFeat sub-operations */
enum ps3d_subop {
  PS3D_NF_VERSION = 0,  /* -> PS3D_API_VERSION                               */
  PS3D_NF_OPEN    = 1,  /* p0 the pack's GEMDOS path -> 1 starting, 0 cannot */
  PS3D_NF_STATUS  = 2,  /* -> 0 starting, 1 ready, 2 failed, 3 not started   */
  PS3D_NF_FRAME   = 3,  /* p0 list, p1 bytes, p2 x, p3 y (the window's work
                         * area on the screen), p4 clip rects (x y w h, 32-bit
                         * each), p5 how many, p6 1 = a redraw: the last
                         * picture again if no new one -> bit0 list taken,
                         * bit1 a picture was put on the screen             */
  PS3D_NF_CLOSE   = 4,
  PS3D_NF_STATS   = 5   /* p0 4 longs: draw us, read us, frames, state       */
};

/* 1 started (or already running), 0 cannot */
int  ps3d_open(const char *pak_host_path);
/* 0 starting, 1 ready, 2 failed, 3 not started */
int  ps3d_state(void);
/* 1 taken, 0 busy with the last one, -1 not running */
int  ps3d_submit(const void *list, uint32_t bytes);
/* a finished picture not yet taken (00 RR GG BB, w * 4 a row), or NULL */
const uint8_t *ps3d_take(int *w, int *h);
/* the picture taken last, again (a window redraw), or NULL if ps3d is busy */
const uint8_t *ps3d_last(int *w, int *h);
void ps3d_close(void);
void ps3d_stats(uint32_t *draw_us, uint32_t *read_us, uint32_t *frames);

#ifdef __cplusplus
}
#endif
#endif
