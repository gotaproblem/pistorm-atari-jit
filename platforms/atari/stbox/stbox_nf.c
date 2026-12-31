// SPDX-License-Identifier: MIT
/*
 * stbox_nf.c - NatFeats for the sandbox ST: HOSTDOS only.
 *
 * The box is a plain 68000, and on one NF_ID ($7300) and NF_CALL ($7301)
 * are illegal instructions. With hostfs drives given to the box, the host
 * installs stbox_nf_illg as the box's illegal-instruction hook
 * (stbox_illg_fn), and PSHOSTFS.PRG - an AUTO-folder TSR that hooks
 * GEMDOS - finds the HOSTDOS feature and forwards each call naming a
 * HOSTFS drive to the HOSTDOS engine (stbox_hostdos.cpp: hostdos.cpp
 * compiled a second time, so the box has its own instance and never
 * touches the main machine's).
 *
 * Only what HOSTDOS needs answers: NF_ID of the name "HOSTDOS", and NF_CALL
 * with that ID. Anything else - another feature's name, another ID, any
 * other illegal opcode - returns 0 and the 68000 takes its exception, as a
 * real ST would. Guest memory comes and goes through the box's DMA
 * helpers, so every byte hostdos writes (an Fread, a Pexec load) is marked
 * for the copy to the real ST-RAM in a metal run.
 *
 * WHERE THE FILE I/O RUNS. stboxmetal runs the box on a core of its own,
 * so there the call is made in place (synchronous). In the emulator the
 * box runs inside ipl_task on core 3, whose admission rule is memory-only
 * work: a Fread of a game off the SD card would hold the main machine's
 * interrupt delivery for milliseconds. So the emulator sets async mode:
 * the NF_CALL is handed to a worker thread on cores 0/1, and the box's
 * CPU re-executes the same NF_CALL instruction (PC rewound to it, slice
 * ended) until the worker has the answer, which the re-execution then
 * collects. The box's clock, timers and interrupts carry on meanwhile,
 * exactly as a slow hard disk would let them.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <time.h>
#include "../../../third_party/musashi/m68k.h"
#include "stbox.h"
#include "stbox_nf.h"
#include "platforms/atari/network/hostdos.h"

/* stbox_hostdos.cpp: hostdos.cpp under the box's own names */
void     stbox_hostdos_init(const hostdos_drive_t *drives,
                            const hostdos_mem_t *mem,
                            int (*debug_enabled)(void));
uint32_t stbox_hostdos_call(uint32_t subid, const uint32_t *p);

#define NF_ID       0x7300
#define NF_CALL     0x7301
#define NF_HOSTDOS  0x00100000u      /* our ID; sub-op in the low 20 bits */
#define NF_PSCTRL   0x00200000u      /* metal: PSCTRL's identity answers  */

static int g_debug;
static int g_hostfs_any;                 /* drives given: HOSTDOS answers  */
static int g_metal, g_metal_mach, g_metal_blit;   /* stbox_nf_metal()    */
static uint32_t (*g_metal_host)(uint32_t index);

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

/* ------------------------------------------------------------------ */
/* async: one call in flight, run by a worker off core 3               */
/* ------------------------------------------------------------------ */
enum { RQ_IDLE, RQ_POSTED, RQ_DONE };

static int      g_async;
static int      g_wk_up;
static pthread_t g_wk;
static sem_t    g_wk_go;
static volatile int g_rq;            /* RQ_*: written with release order */
static uint32_t g_rq_sub, g_rq_p[4], g_rq_res;
static uint32_t g_rq_pc, g_rq_sp;    /* which NF_CALL the request is      */

static void *worker(void *arg)
{
    (void)arg;
    for (;;) {
        while (sem_wait(&g_wk_go) != 0)
            ;
        if (__atomic_load_n(&g_rq, __ATOMIC_ACQUIRE) != RQ_POSTED)
            continue;
        g_rq_res = stbox_hostdos_call(g_rq_sub, g_rq_p);
        __atomic_store_n(&g_rq, RQ_DONE, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* Called on the NatFeat (CPU) thread, never core 3. The worker is created
 * SCHED_OTHER on cores 0/1 explicitly on the attr: a thread born from the
 * CPU thread with default attributes would inherit its core and policy and
 * never run (stbox_host.c, render thread, says why). */
static int worker_start(void)
{
    pthread_attr_t attr;
    struct sched_param sp;
    cpu_set_t set;
    int rc;

    if (g_wk_up)
        return 0;
    if (sem_init(&g_wk_go, 0, 0) != 0)
        return -1;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    CPU_SET(1, &set);
    memset(&sp, 0, sizeof sp);
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
    pthread_attr_setschedparam(&attr, &sp);
    pthread_attr_setaffinity_np(&attr, sizeof set, &set);
    rc = pthread_create(&g_wk, &attr, worker, NULL);
    pthread_attr_destroy(&attr);
    if (rc) {
        sem_destroy(&g_wk_go);
        return -1;
    }
    pthread_detach(g_wk);
    g_wk_up = 1;
    return 0;
}

void stbox_nf_quiesce(void)
{
    /* the worker writes the box's RAM: a call still running must finish
     * before that RAM is freed or the engine is re-initialised. Bounded:
     * a hostdos call is one file operation. */
    for (int i = 0; i < 5000 &&
         __atomic_load_n(&g_rq, __ATOMIC_ACQUIRE) == RQ_POSTED; i++) {
        struct timespec ts = { 0, 1000000 };          /* 1 ms */
        nanosleep(&ts, NULL);
    }
    if (__atomic_load_n(&g_rq, __ATOMIC_ACQUIRE) == RQ_POSTED)
        fprintf(stderr, "[HOSTDOS] box: a call is still running after 5 s\n");
    else
        __atomic_store_n(&g_rq, RQ_IDLE, __ATOMIC_RELEASE);
}

/* the async NF_CALL, on core 3: 1 = handled (result or try again) */
static int call_async(uint32_t id, uint32_t sp)
{
    const uint32_t pc = m68k_get_reg(NULL, M68K_REG_PPC);
    int st = __atomic_load_n(&g_rq, __ATOMIC_ACQUIRE);

    if (st == RQ_DONE) {
        if (g_rq_pc == pc && g_rq_sp == sp) {
            m68k_set_reg(M68K_REG_D0, g_rq_res);
            __atomic_store_n(&g_rq, RQ_IDLE, __ATOMIC_RELEASE);
            return 1;
        }
        /* an answer nobody is waiting for (the box was reset while it
         * ran): drop it and take this call */
        __atomic_store_n(&g_rq, RQ_IDLE, __ATOMIC_RELEASE);
        st = RQ_IDLE;
    }
    if (st == RQ_IDLE) {
        g_rq_sub = id & 0xFFFFFu;
        for (int i = 0; i < 4; i++)
            g_rq_p[i] = rd32(sp + 8 + 4 * (uint32_t)i);
        g_rq_pc = pc;
        g_rq_sp = sp;
        __atomic_store_n(&g_rq, RQ_POSTED, __ATOMIC_RELEASE);
        sem_post(&g_wk_go);
    }
    /* not answered yet: run this NF_CALL again next slice */
    m68k_set_reg(M68K_REG_PC, pc);
    m68k_end_timeslice();
    return 1;
}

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
        if (g_metal && !strcmp(name, "PSCTRL")) {
            m68k_set_reg(M68K_REG_D0, NF_PSCTRL);
            return 1;
        }
        if (strcmp(name, "HOSTDOS") || !g_hostfs_any) {
            if (g_debug) printf("[HOSTDOS] NF_ID \"%s\": not here - illegal instruction\n", name);
            return 0;                        /* not ours: illegal, as on an ST */
        }
        m68k_set_reg(M68K_REG_D0, NF_HOSTDOS);
        return 1;
    }
    if (opcode == NF_CALL) {
        const uint32_t id = rd32(sp + 4);
        if (g_metal && (id & 0xFFF00000u) == NF_PSCTRL) {
            /* the PSCTRL a metal run can answer (psctrl.h): 5 blitter,
             * 6 JIT power, 7 engine, 8 machine, 9 MMU, and the Pi's own
             * figures. No JIT statistics: there is no JIT. */
            uint32_t r = 0xFFFFFFFFu;
            const uint32_t idx = rd32(sp + 8);
            if ((id & 0xFFFFFu) == 0)
                r = 1;                           /* VERSION */
            else if ((id & 0xFFFFFu) == 1)
                switch (idx) {
                case 5: r = g_metal_blit ? 1 : 0; break;   /* the board's chip */
                case 6: r = 0; break;                      /* no JIT */
                case 7: r = 1; break;                      /* metal */
                case 8: r = (uint32_t)g_metal_mach; break;
                case 9: r = 0; break;                      /* a 68000: no MMU */
                default: if (g_metal_host) r = g_metal_host(idx); break;
                }
            m68k_set_reg(M68K_REG_D0, r);
            return 1;
        }
        if ((id & 0xFFF00000u) != NF_HOSTDOS) {
            if (g_debug) printf("[HOSTDOS] NF_CALL id %08X: not ours - illegal instruction\n", id);
            return 0;
        }
        if (g_async)
            return call_async(id, sp);
        uint32_t p[4];
        for (int i = 0; i < 4; i++)
            p[i] = rd32(sp + 8 + 4 * (uint32_t)i);
        m68k_set_reg(M68K_REG_D0, stbox_hostdos_call(id & 0xFFFFFu, p));
        return 1;
    }
    return 0;
}

void stbox_nf_async(int on)
{
    if (on && worker_start() != 0) {
        fprintf(stderr, "[HOSTDOS] box: no worker thread - calls run in place\n");
        on = 0;
    }
    g_async = on;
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
    stbox_nf_quiesce();                  /* nothing in flight over the reset */
    g_debug = debug;
    stbox_hostdos_init(d, &mem, debug_on);
    g_hostfs_any = any;
    stbox_illg_fn = (any || g_metal) ? stbox_nf_illg : NULL;
    return any;
}

void stbox_nf_metal(int machine, int blitter, uint32_t (*host)(uint32_t index))
{
    g_metal_host = host;
    g_metal = 1;
    g_metal_mach = machine;
    g_metal_blit = blitter;
    stbox_illg_fn = stbox_nf_illg;
}
