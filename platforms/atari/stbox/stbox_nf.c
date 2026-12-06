// SPDX-License-Identifier: MIT
/*
 * stbox_nf.c - NatFeats for the sandbox ST: HOSTDOS only.
 *
 * The box is a plain 68000, and on one NF_ID ($7300) and NF_CALL ($7301)
 * are illegal instructions. With `hostfs` drives in the build, stboxmetal
 * installs stbox_nf_illg as the box's illegal-instruction hook
 * (stbox_illg_fn), and PSHOSTFS.PRG - an AUTO-folder TSR that hooks
 * GEMDOS - finds the HOSTDOS feature and forwards each call naming a
 * HOSTFS drive to hostdos.cpp, the same engine the emulator uses.
 *
 * Only what HOSTDOS needs answers: NF_ID of the name "HOSTDOS", and NF_CALL
 * with that ID. Anything else - another feature's name, another ID, any
 * other illegal opcode - returns 0 and the 68000 takes its exception, as a
 * real ST would. Guest memory comes and goes through the box's DMA
 * helpers, so every byte hostdos writes (an Fread, a Pexec load) is marked
 * for the copy to the real ST-RAM in a metal run.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "m68k.h"
#include "stbox.h"
#include "stbox_nf.h"
#include "platforms/atari/network/hostdos.h"

#define NF_ID       0x7300
#define NF_CALL     0x7301
#define NF_HOSTDOS  0x00100000u      /* our ID; sub-op in the low 20 bits */

static int g_debug;

static uint32_t rd32(uint32_t a)
{
    uint8_t b[4];
    stbox_dma_from_ram(a & 0xFFFFFF, b, 4);
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

static void mem_read(uint32_t addr, void *dst, uint32_t n)
{
    stbox_dma_from_ram(addr & 0xFFFFFF, (uint8_t *)dst, n);
}

static void mem_write(uint32_t addr, const void *src, uint32_t n)
{
    stbox_dma_to_ram(addr & 0xFFFFFF, (const uint8_t *)src, n);
}

static int debug_on(void) { return g_debug; }

int stbox_nf_illg(int opcode)
{
    const uint32_t sp = m68k_get_reg(NULL, M68K_REG_A7);
    if (opcode == NF_ID) {
        char name[16];
        uint32_t a = rd32(sp + 4);
        unsigned i;
        for (i = 0; i < sizeof name - 1; i++) {
            uint8_t c;
            stbox_dma_from_ram((a + i) & 0xFFFFFF, &c, 1);
            name[i] = (char)c;
            if (!c) break;
        }
        name[i] = 0;
        if (strcmp(name, "HOSTDOS")) {
            if (g_debug) printf("[HOSTDOS] NF_ID \"%s\": not here - illegal instruction\n", name);
            return 0;                        /* not ours: illegal, as on an ST */
        }
        m68k_set_reg(M68K_REG_D0, NF_HOSTDOS);
        return 1;
    }
    if (opcode == NF_CALL) {
        const uint32_t id = rd32(sp + 4);
        if ((id & 0xFFF00000u) != NF_HOSTDOS) {
            if (g_debug) printf("[HOSTDOS] NF_CALL id %08X: not ours - illegal instruction\n", id);
            return 0;
        }
        uint32_t p[4];
        for (int i = 0; i < 4; i++)
            p[i] = rd32(sp + 8 + 4 * (uint32_t)i);
        m68k_set_reg(M68K_REG_D0, hostdos_call(id & 0xFFFFFu, p));
        return 1;
    }
    return 0;
}

int stbox_nf_hostfs_init(const stbox_nf_drive_t *drv, int n, int debug)
{
    static const hostdos_mem_t mem = { mem_read, mem_write };
    hostdos_drive_t d[HOSTDOS_DRIVES];
    int any = 0;
    memset(d, 0, sizeof d);
    for (int i = 0; i < n; i++) {
        const int k = drv[i].letter - 'A';
        if (k < 0 || k >= HOSTDOS_DRIVES || !drv[i].path[0]) continue;
        d[k].enabled = true;
        d[k].readonly = drv[i].readonly != 0;
        snprintf(d[k].path, sizeof d[k].path, "%s", drv[i].path);
        any = 1;
    }
    g_debug = debug;
    hostdos_init(d, &mem, debug_on);
    stbox_illg_fn = any ? stbox_nf_illg : NULL;
    return any;
}
