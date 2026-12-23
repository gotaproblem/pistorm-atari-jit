/*
 * ps3d_proto.h - the emulator and the ps3d renderer, one shared memory
 * object between them.
 *
 * The emulator (platforms/atari/ps3d/ps3d_client.c) starts ps3d when a
 * program first asks for it, giving it the object's name and a pipe. Per
 * frame: the emulator copies the program's display list in and bumps
 * list_serial, then writes one byte to the pipe; ps3d draws it on the GPU,
 * reads the picture back into frame[] and sets done_serial = list_serial.
 * One frame in flight at most: the emulator only writes a list when
 * done_serial == list_serial. The pipe closing (the emulator gone) ends
 * ps3d.
 *
 * Native byte order (both ends are this Pi); the list itself stays as the
 * 68k wrote it (big-endian, ps3d_list.h). The picture is in the fVDI
 * 32bpp layout, 00 RR GG BB per pixel, rows top first, w * 4 bytes apart.
 */
#ifndef PS3D_PROTO_H
#define PS3D_PROTO_H

#include <stdint.h>

#define PS3D_SHM_MAGIC   0x44335350u     /* "PS3D" */
#define PS3D_PROTO_VER   1
#define PS3D_MAX_W       1920
#define PS3D_MAX_H       1080
#define PS3D_LIST_BYTES  (512u * 1024u)  /* = PS3D_LIST_MAX */
#define PS3D_SHM_BYTES   (4096u + PS3D_LIST_BYTES + PS3D_MAX_W * PS3D_MAX_H * 4u)

enum ps3d_state {
	PS3D_ST_STARTING = 0,
	PS3D_ST_READY    = 1,    /* GL up, the pack loaded */
	PS3D_ST_FAILED   = 2     /* see error[] */
};

struct ps3d_shm {
	uint32_t magic, version;
	uint32_t list_off;               /* the list, PS3D_LIST_BYTES */
	uint32_t frame_off;              /* the picture */
	volatile uint32_t state;         /* enum ps3d_state */
	volatile uint32_t list_serial;   /* emulator: ++ after a list is in */
	volatile uint32_t list_bytes;
	volatile uint32_t done_serial;   /* ps3d: = list_serial, picture in */
	volatile uint32_t frame_w, frame_h;
	volatile uint32_t draw_us;       /* the last frame: GPU draw */
	volatile uint32_t read_us;       /* ...its read back */
	volatile uint32_t frames;
	char error[160];
};

#endif /* PS3D_PROTO_H */
