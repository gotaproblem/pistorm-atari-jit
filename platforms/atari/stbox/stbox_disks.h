// SPDX-License-Identifier: MIT
/* stbox_disks.c - the ST Box's own IDE and ACSI disks in the emulator */
#ifndef STBOX_DISKS_H
#define STBOX_DISKS_H

/* attach the box's images (once per run) and set stbox.c's disk hooks;
 * stbox_start(), before the box arms */
void stbox_disks_setup(void);

#endif
