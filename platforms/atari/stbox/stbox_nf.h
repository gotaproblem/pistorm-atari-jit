// SPDX-License-Identifier: MIT
/* stbox_nf.c - the HOSTDOS NatFeat for the sandbox ST (emulator STBOX and stboxmetal) */
#ifndef STBOX_NF_H
#define STBOX_NF_H

#include <stdint.h>

typedef struct {
    char letter;            /* 'A'..'Z' */
    int  readonly;
    char path[256];
} stbox_nf_drive_t;

/* the drives from the build's `hostfs X path [ro]` lines; installs the
 * box's illegal-instruction hook when there is at least one (call before
 * the box starts - stbox_core_init sets it on the CPU). 1 = installed. */
int stbox_nf_hostfs_init(const stbox_nf_drive_t *drv, int n, int debug);
/* stboxmetal: answer PSCTRL's identity questions (machine 0 st, 1 ste,
 * 2 megast; the board's blitter) - for PSSYSINF and PSINFO - whether or
 * not any hostfs drive is given. Every other GETINT index goes to host
 * (the Pi's figures; 0xFFFFFFFF for one it has not got), on the box's
 * thread: it must not block. */
void stbox_nf_metal(int machine, int blitter, uint32_t (*host)(uint32_t index));

/* the hook itself: 1 = handled, 0 = the 68000 takes the exception */
int stbox_nf_illg(int opcode);

/* 1 = run HOSTDOS calls on a worker thread off the box's core (the
 * emulator: the box lives in ipl_task on core 3, which must not do file
 * I/O); 0 = in place (stboxmetal, the harness). Call before init. */
void stbox_nf_async(int on);

/* wait for a call still running on the worker (before the box's RAM is
 * freed); a no-op in place */
void stbox_nf_quiesce(void);

#endif
