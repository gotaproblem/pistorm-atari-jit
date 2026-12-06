// SPDX-License-Identifier: MIT
/* stbox_nf.c - the HOSTDOS NatFeat for the sandbox ST (stboxmetal) */
#ifndef STBOX_NF_H
#define STBOX_NF_H

typedef struct {
    char letter;            /* 'A'..'Z' */
    int  readonly;
    char path[256];
} stbox_nf_drive_t;

/* the drives from the build's `hostfs X path [ro]` lines; installs the
 * box's illegal-instruction hook when there is at least one (call before
 * the box starts - stbox_core_init sets it on the CPU). 1 = installed. */
int stbox_nf_hostfs_init(const stbox_nf_drive_t *drv, int n, int debug);

/* the hook itself: 1 = handled, 0 = the 68000 takes the exception */
int stbox_nf_illg(int opcode);

#endif
