/* SPDX-License-Identifier: MIT
 *
 * stbox.c - the sandboxed ST machine: memory map, hardware page, MFP, ACIA/
 * IKBD, FDC stub, interrupt plumbing, and the core-3 micro-slice engine.
 *
 * EVERY function in this file that runs after stbox_start() is core-3 code
 * under the ipl_task admission rule: memory-only, no syscalls, no locks,
 * bounded work. The exceptions are the *_load helpers, which stbox_host.c
 * calls from a normal core before the slice engine is armed.
 *
 * Timing model (plain ST, PAL):
 *   CPU        8021248 Hz  (32.084992 MHz master / 4)
 *   scanline    512 cycles, 313 lines -> VBL 50.05 Hz
 *   MFP clock  2457600 Hz  (tracked with a fixed-point accumulator)
 *   IKBD serial 7812.5 baud -> ~1.28 ms per byte (rx pacing)
 */

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "stbox.h"
#include "../../../third_party/musashi/m68k.h"

/* ------------------------------------------------------------------ */
/* constants                                                          */
/* ------------------------------------------------------------------ */
#define ST_CPU_HZ      8021248u
#define CYC_PER_LINE   512
#define LINES_PER_VBL  313
/* Frame geometry. The GLUE's line length and frame height follow the sync
 * and resolution registers (50 Hz: 512 x 313, 60 Hz: 508 x 263, 71 Hz:
 * 224 x 501) and the display window is decided per line from the writes
 * made during it - see BEAM-EXACT VIDEO below. These two are only the PAL
 * defaults the pacing clamp is sized on. */
#define CYC_PER_VBL    (CYC_PER_LINE * LINES_PER_VBL)
#define MFP_HZ         2457600u
#define IKBD_BYTE_CYC  10267        /* 8021248 / 781.25 bytes-per-sec   */

/* Slice budget. 64 guest cycles is ~10-20 instructions, roughly 200-400 ns
 * of host work on a Pi 4 core - inside the housekeeping admission rule. A
 * single long instruction (DIVS, MOVEM) may overshoot; Musashi stops at the
 * first boundary past the budget and the debt carries. */
/* Live, from the ST Box tab. Was a compile-time 64. The dialog shows the
 * approximate host cost beside it; the loop counts GUEST cycles, and
 * converting a nanosecond cap per pass would put a divide in the
 * admission path, so cycles is what the control sets. */
#define SLICE_CYC      ((int)pst_stbox_slice_cyc)
/* Host time the box may spend per ipl_task pass. ONE 64-cycle slice per
 * pass caps the box at 64 cycles / pass-time: ~15 us/pass on a Pi 4 =
 * ~4.3 M cyc/s, ~54% of an 8 MHz ST - fine while the box idles (the main
 * machine's passes are short then), too slow once a game runs. So while
 * the 8 MHz pace still owes cycles, keep running slices until this much
 * host time has elapsed since entry. The cost is paid by the main
 * machine: worst case ~one slice (~0.4 us) plus this cap is added to its
 * IPL sample latency. 1500 ns reaches full speed with margin; the IPL
 * confirm window itself is 2000 ns. 0 = one slice per pass (old
 * behaviour). Override live with PISTORM_STBOX_SLICE_NS.
 *
 * BCM2837 (Pi 3B/3A+/Zero 2 W): a slice takes ~1.3 us of A53 against ~0.4
 * of A72, so 1500 ns fitted 1-2 slices per pass and every burst ended on
 * the cap - measured 18 Oct 2026 on a 3A+: slices/s 86k, cps 5.5-7.5M,
 * stop:cap == calls/s, games visibly slow. 3000 ns reaches full speed
 * there and the main machine (APJ-OS, native mouse) still behaves. */
#define SLICE_HOST_CAP_NS       1500
#define SLICE_HOST_CAP_NS_A53   3000
/* If the box falls behind (host stall, heavy IPL traffic), never try to
 * catch up more than one frame - drop the debt instead of marathoning. */
#define MAX_DEBT_CYC   CYC_PER_VBL

/* ------------------------------------------------------------------ */
/* machine state                                                      */
/* ------------------------------------------------------------------ */
stbox_shared_t stbox_shared;
stbox_cap_t stbox_cap[STBOX_CAP_BUFS];          /* see stbox.h            */

static uint8_t *g_ram;             /* ST-RAM                            */
static uint32_t g_ram_mask;        /* size-1 (power of two sizes only)  */
static uint32_t g_ram_size;
static uint8_t  g_rom[512 * 1024]; /* TOS image                         */
static uint32_t g_rom_base;        /* 0xE00000 or 0xFC0000, from header */
static uint32_t g_rom_size;

volatile int stbox_core_armed_flag; /* slice engine may run (exported for the inline gate) */

/* METAL (stbox_metal.c): the box drives the real ST's Shifter, YM and
 * IKBD instead of the host's screen and sound. All NULL in the emulator,
 * so every hook below is one predictable branch there. */
void (*stbox_metal_hw)(uint64_t abs, uint32_t a, uint32_t v, int size,
                       unsigned line, int lcyc);
void (*stbox_metal_line)(uint64_t abs_line, unsigned line, int fstart,
                         unsigned bytes, uint32_t vcnt);
void (*stbox_metal_ikbd)(const uint8_t *cmd, int len);
uint64_t *stbox_metal_dirty;        /* bit per long of RAM written       */
int (*stbox_illg_fn)(int opcode);   /* NatFeats (stbox_nf.c); NULL = none */
uint8_t  *stbox_metal_blk;          /* byte per 16 KB block: any bit set */
volatile uint8_t stbox_metal_any;   /* any bit set since the copier last
                                       found none                        */
static inline void metal_dirty(uint32_t off, unsigned n)
{
    if (!stbox_metal_dirty) return;
    for (uint32_t o = off & ~3u; o < off + n && o < g_ram_size; o += 4) {
        stbox_metal_dirty[o >> 8] |= 1ull << ((o >> 2) & 63);
        stbox_metal_blk[o >> 14] = 1;
    }
    stbox_metal_any = 1;
}
#define g_armed stbox_core_armed_flag
static volatile int g_reset_req;   /* cold reset on next slice          */

/* pacing */
static uint64_t g_last_ticks;
static uint64_t g_cntfrq;
static int64_t  g_cyc_debt_fp;     /* owed guest cycles, 32.32, SIGNED:
                                    * an instruction can overshoot the slice
                                    * budget, so the debt legitimately goes
                                    * negative - unsigned here wraps and the
                                    * clamp then gifts the box a whole frame
                                    * (measured: 2.56x real speed).          */
static uint64_t g_fp_step;         /* (ST_CPU_HZ << 32) / cntfrq        */
static uint64_t g_slice_cap_ticks; /* SLICE_HOST_CAP_NS in arch ticks; 0=off */
static int      g_slice_cap_ns = -1;
/* 1 on BCM2837, from the device tree the same way ps_peri_base() does it;
 * self-contained so the headless harness (tools/stbox-harness, no gpio/)
 * still links. Unknown/unreadable = 0 = Pi 4 default. */
static int host_is_bcm2837(void)
{
    FILE *f = fopen("/proc/device-tree/compatible", "r");
    char buf[128] = {0};
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    for (size_t i = 0; i + 7 < n; i++)       /* NUL-separated string list */
        if (!memcmp(buf + i, "bcm2837", 7)) return 1;
    return 0;
}
static int slice_cap_ns(void)
{
    if (g_slice_cap_ns < 0) {
        const int dflt = host_is_bcm2837() ? SLICE_HOST_CAP_NS_A53 : SLICE_HOST_CAP_NS;
        const char *e = getenv("PISTORM_STBOX_SLICE_NS");
        g_slice_cap_ns = e ? atoi(e) : dflt;
        if (g_slice_cap_ns < 0 || g_slice_cap_ns > 10000)
            g_slice_cap_ns = dflt;
    }
    return g_slice_cap_ns;
}

/* frame position */
static uint32_t g_frame_cyc;       /* cycle within current frame        */
static uint32_t g_next_line_cyc;   /* next scanline boundary            */
static uint32_t g_line;            /* current scanline                  */

/* stats */
static uint32_t g_stat_cyc;        /* guest cycles this second           */
static uint32_t g_stat_overrun;    /* slices that ran past 2x budget     */
static uint32_t g_stat_cps;        /* published cycles/sec               */
static uint32_t g_stat_calls, g_stat_slices, g_stat_capstop, g_stat_debtstop;
static uint32_t g_pub_calls, g_pub_slices, g_pub_capstop, g_pub_debtstop;
static uint64_t g_stat_slice_ticks;  /* host ticks spent inside the burst   */
static uint32_t g_pub_slice_ns;      /* mean host ns per slice, last second */
static uint64_t g_stat_next;       /* arch-tick of next 1 s rollover     */

/* ------------------------------------------------------------------ */
/* GLUE/Shifter registers                                             */
/* ------------------------------------------------------------------ */
static uint8_t  g_memcfg;

/* ST MMU banks. TOS sizes memory by configuring $FF8001 and probing for
 * ALIASING - within a bank smaller than configured, addresses wrap. A
 * flat no-alias model only boots when the actual size matches the probe
 * pattern (4 MB did; 1 MB double-faulted instantly). Model it: two
 * banks, configured size from memcfg (00=128K 01=512K 10=2MB), actual
 * size from ram_kb, offsets wrap within the actual bank. Absent bank =
 * open bus (reads 0xFF, writes sunk) - the whole configured range is
 * DTACKed by the MMU, never a bus error. Once the configured layout
 * matches the installed one, the flat fast path takes over. */
/* write watchpoint (diagnostics; 0 = off). Records writer PC per hit;
 * FDC DMA writes are tagged 0xFDC000 + command byte. */
uint32_t stbox_watch_lo, stbox_watch_hi;
stbox_watch_ev stbox_watch_ring[STBOX_WATCH_RING];
volatile unsigned stbox_watch_idx;
static inline void watch_w(uint32_t a, uint32_t v, uint32_t pc)
{
    if (a >= stbox_watch_lo && a < stbox_watch_hi) {
        stbox_watch_ev *e =
            &stbox_watch_ring[stbox_watch_idx++ & (STBOX_WATCH_RING - 1)];
        e->addr = a; e->val = v; e->pc = pc;
    }
}

static uint32_t g_bank_cfg[2], g_bank_act[2];
static int g_ram_flat;

static const uint32_t bank_sz[4] = { 128u<<10, 512u<<10, 2048u<<10, 2048u<<10 };

static void ram_recfg(void)
{
    g_bank_cfg[0] = bank_sz[(g_memcfg >> 2) & 3];
    g_bank_cfg[1] = bank_sz[g_memcfg & 3];
    g_ram_flat = (g_bank_cfg[0] == g_bank_act[0] &&
                  (g_bank_cfg[1] == g_bank_act[1] || g_bank_act[1] == 0));
}

/* Where a logical offset in a bank lands in the installed chips when the
 * MMU is configured for another size. The STF's MMU multiplexes the
 * address into row and column differently for 128K / 512K / 2MB, so a
 * mismatch scrambles bits rather than wrapping - TOS's memory sizing
 * relies on exactly that pattern (a 1 MB STF, 512K+512K, sized itself as
 * 4 MB with plain wrapping and put its screen at $3F8000). The STE's MMU
 * just masks. Hatari's STMemory_MMU_Translate_Addr_STF / _STE. */
static int g_ste;                  /* STE tier, below */
static int g_cpu_shift;            /* 0 = 8 MHz CPU, 1 = 16 MHz (below)  */
static inline uint32_t bank_xlat(uint32_t a, uint32_t phys, uint32_t logical)
{
    if (phys == logical) return a & (phys - 1);
    if (g_ste) return a & (phys - 1);
    uint32_t r;
    if (phys == (2048u << 10))
        r = logical == (512u << 10) ? ((a & 0xffc00) << 1) | (a & 0x7ff)
                                    : ((a & 0x7fe00) << 2) | (a & 0x7ff);      /* 128K */
    else if (phys == (512u << 10))
        r = logical == (2048u << 10) ? ((a & 0xff800) >> 1) | (a & 0x3ff)
                                     : ((a & 0x3fe00) << 1) | (a & 0x3ff);     /* 128K */
    else /* 128K chips */
        r = logical == (2048u << 10) ? ((a & 0x7f800) >> 2) | (a & 0x1ff)
                                     : ((a & 0x3fc00) >> 1) | (a & 0x1ff);     /* 512K */
    return r & (phys - 1);
}

/* returns storage offset; ok: 1 = backed RAM, 0 = open bus in the
 * configured range, -1 = beyond configured RAM entirely */
static inline uint32_t ram_map(uint32_t a, int *ok)
{
    if (g_ram_flat) {
        if (a < g_ram_size) { *ok = 1; return a; }
        *ok = (a < g_bank_cfg[0] + g_bank_cfg[1]) ? 0 : -1;
        return 0;
    }
    if (a < g_bank_cfg[0]) {
        if (!g_bank_act[0]) { *ok = 0; return 0; }
        *ok = 1; return bank_xlat(a, g_bank_act[0], g_bank_cfg[0]);
    }
    a -= g_bank_cfg[0];
    if (a < g_bank_cfg[1]) {
        if (!g_bank_act[1]) { *ok = 0; return 0; }
        *ok = 1; return g_bank_act[0] + bank_xlat(a, g_bank_act[1], g_bank_cfg[1]);
    }
    *ok = -1; return 0;
}
static uint32_t g_vid_base;        /* latched video base                */
static uint8_t  g_sync;            /* $FF820A                           */
static uint8_t  g_res;             /* $FF8260                           */
static uint16_t g_pal[16];

/* ------------------------------------------------------------------ */
/* STE tier (g_ste): decoded only in STE mode, so an ST box is exactly */
/* the plain machine above - TOS 2.06's "am I an STE" probe of $FF820D */
/* still reads 0 there.                                               */
/* ------------------------------------------------------------------ */
static int      g_ste;
static int      g_ste_noblit = -1; /* PISTORM_STBOX_NOBLIT: blitter absent */
static int      g_ste_nodma  = -1; /* PISTORM_STBOX_NODMA: DMA sound absent */
static int ste_noblit(void){ if (g_ste_noblit<0){const char*e=getenv("PISTORM_STBOX_NOBLIT"); g_ste_noblit=(e&&*e=='1');} return g_ste_noblit; }
static int ste_nodma (void){ if (g_ste_nodma <0){const char*e=getenv("PISTORM_STBOX_NODMA"); g_ste_nodma =(e&&*e=='1');} return g_ste_nodma; }
/* the BLiTTER is its own flag: an STE has one, so has a Mega ST (an ST
 * with a blitter), and a build can switch it off (stbox_core_set_blitter) */
static int      g_blit;
static inline int blit_on(void) { return g_blit && !ste_noblit(); }
static uint8_t  g_linewidth;       /* $FF820F: words added per line     */
static uint8_t  g_hscroll;         /* $FF8265: 0-15 pixels              */

static unsigned g_cap_w;                        /* buffer being filled    */
static uint32_t g_disp_base;                    /* base latched at VBL    */
/* the beam-exact video model below is defined after the MFP (it pulses
 * Timer B); these are the bits of it the register code above needs */
enum { VK_SYNC = 1, VK_REZ, VK_PAL, VK_HS, VK_LW, VK_CNT };
static inline uint32_t beam_now(void);
static void vev_push(uint8_t kind, uint8_t i, uint16_t v);
static uint32_t video_counter_now(void);

/* STE DMA sound. Core 3 fetches samples in step with guest cycles and
 * pushes S16 stereo frames at the 50066 Hz master rate into the ring
 * (lower rates repeat each input sample 2/4/8x); stbox_dmasnd.c feeds an
 * SDL stream from it on a normal core. */
static struct {
    uint8_t  ctrl;                 /* $FF8901: bit0 play, bit1 repeat  */
    uint8_t  mode;                 /* $FF8921: bit7 mono, bits0-1 rate */
    uint32_t start, end;           /* frame registers as written       */
    uint32_t cur, cur_end;         /* latched frame in flight          */
    uint16_t mw_data, mw_mask;     /* $FF8922 / $FF8924 as written      */
    uint64_t mw_start;             /* g_total_cyc of the data write;
                                      0 = no transfer in flight         */
    uint64_t fp;                   /* output-sample accumulator, 32.32 */
    unsigned sub;                  /* repeats left of the current input */
    int16_t  l, r;                 /* current input sample             */
} dma;
#define DMA_MASTER_HZ 50066u
#define DMA_FP_STEP   ((((uint64_t)DMA_MASTER_HZ << 32) / ST_CPU_HZ))

volatile int16_t  stbox_dma_ring[STBOX_DMA_RING * 2];
volatile unsigned stbox_dma_head, stbox_dma_tail;
volatile unsigned stbox_dma_playing;
volatile int stbox_dma_lmc_master = 40, stbox_dma_lmc_left = 20,
             stbox_dma_lmc_right = 20;

void stbox_core_set_machine(int ste) { g_ste = ste ? 1 : 0; g_blit = g_ste; }

/* The box's CPU clock: 8 MHz (a real ST) or 16 MHz (as the emulator's
 * `cpu_speed 16mhz`: the 68000 runs twice the cycles, everything else -
 * the beam, MFP, YM, DMA, FDC, ACIA - keeps the ST's 8 MHz bus time).
 * Musashi counts CPU clocks; the box's clock is bus cycles; g_cpu_shift
 * converts, g_cpu_rem carries the odd CPU clock between slices. Set before
 * the box arms (stbox_start); stboxmetal leaves it at 8 MHz. */
static int      g_cpu_rem;                 /* CPU clocks not yet a bus
                                              cycle (16 MHz: 0 or 1)     */
void stbox_core_set_cpu_16mhz(int on) { g_cpu_shift = on ? 1 : 0; g_cpu_rem = 0; }
void stbox_core_set_blitter(int on)  { g_blit = on ? 1 : 0; }
void stbox_core_set_dmasnd(int on)   { if (!on) g_ste_nodma = 1; }

/* ------------------------------------------------------------------ */
/* PSG                                                                */
/* ------------------------------------------------------------------ */
static uint8_t g_psg_sel;
static uint8_t g_psg_reg[16];

/* register-write ring for stbox_psg.c (SPSC: core 3 -> audio thread).
 *
 * Timestamps are GUEST time in arch-timer ticks: the instant the write
 * happened in the box's 8 MHz timeline, mapped onto the host clock through
 * the pacing debt (guest time at a slice = host time at the burst minus
 * the cycles still owed). They used to be the host time the slice was
 * entered: a burst runs many guest slices in a microsecond or two, so a
 * digitised sample played through the volume registers at 5-10 kHz
 * (Turrican II, Hippel and Huelsbeck drivers) had its writes bunched per
 * ipl_task pass and gapped between passes - hiss and a faint tune. */
stbox_psg_ev stbox_psg_ring[STBOX_PSG_RING];
volatile unsigned stbox_psg_head;
volatile unsigned stbox_psg_tail;
volatile unsigned stbox_psg_drops;        /* writes lost to a full ring   */
static uint64_t g_psg_t0;                /* guest time at slice start   */
static uint64_t g_psg_last;              /* last stamp (monotonic)      */
static uint64_t g_tpc_fp;                /* arch ticks per cycle, 32.32 */
static int      g_psg_in_exec;           /* = g_in_exec (defined later) */
extern int m68k_cycles_to_instr_end(void);

/* Debug: core 3 publishes the guest PC after each executed slice, plus a
 * tiny recent-PC set, so the host health line can show where TOS/game is
 * spinning without touching Musashi from another thread. Plain volatile
 * stores; a torn read just prints a slightly stale PC, which is fine. */
volatile uint32_t stbox_dbg_pc;
volatile uint32_t stbox_dbg_pc_lo = 0xFFFFFFFFu, stbox_dbg_pc_hi;   /* window */
volatile uint32_t stbox_dbg_last_hwr, stbox_dbg_last_hwr_pc;        /* last HW read addr + PC */
static int g_dbg = -1;             /* PISTORM_STBOX_DBG: publish PC telemetry */
static int dbg_on(void){ if (g_dbg<0){const char*e=getenv("PISTORM_STBOX_DBG"); g_dbg=(e&&*e=='1');} return g_dbg; }
int stbox_log_verbose(void) { return dbg_on(); }

#ifdef STBOX_OLD_PSG
#define STBOX_OLD_PSG_ON 1
uint64_t stbox_old_psg_now;
#else
#define STBOX_OLD_PSG_ON 0
#endif
static void psg_snoop(uint8_t reg, uint8_t val)
{
    unsigned h = stbox_psg_head;
    if (h - stbox_psg_tail >= STBOX_PSG_RING) { stbox_psg_drops++; return; }  /* full: drop */
    uint64_t t = g_psg_t0;
#ifdef STBOX_OLD_PSG            /* A/B: the host time of the burst      */
    extern uint64_t stbox_old_psg_now; t = stbox_old_psg_now;
#endif
    if (!STBOX_OLD_PSG_ON && g_psg_in_exec) {
        const int c = m68k_cycles_to_instr_end() >> g_cpu_shift;
        if (c > 0) t += ((uint64_t)c * g_tpc_fp) >> 32;
    }
    if (t < g_psg_last) t = g_psg_last;
    g_psg_last = t;
    stbox_psg_ring[h & (STBOX_PSG_RING - 1)].ticks = t;
    stbox_psg_ring[h & (STBOX_PSG_RING - 1)].reg = reg;
    stbox_psg_ring[h & (STBOX_PSG_RING - 1)].val = val;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    stbox_psg_head = h + 1;
}

/* ------------------------------------------------------------------ */
/* MFP 68901                                                          */
/* ------------------------------------------------------------------ */
static struct {
    uint8_t gpip, aer, ddr;
    uint8_t iera, ierb, ipra, iprb, isra, isrb, imra, imrb;
    uint8_t vr;
    uint8_t tacr, tbcr, tcdcr;
    uint8_t tadr, tbdr, tcdr, tddr;   /* data (reload) registers        */
    uint8_t tamain, tbmain, tcmain, tdmain; /* down-counters            */
    uint8_t scr, ucr, rsr, tsr, udr;
    /* prescaler accumulators, in MFP clocks */
    uint32_t ta_acc, tb_acc, tc_acc, td_acc;
} mfp;

/* 8021248 cycles -> 2457600 MFP ticks: accumulate in 32.32 fixed point */
static uint64_t g_mfp_fp;
#define MFP_FP_STEP ((((uint64_t)MFP_HZ << 32) / ST_CPU_HZ))

static const uint16_t mfp_presc[8] = { 0, 4, 10, 16, 50, 64, 100, 200 };

/* MFP channel numbers (15..0, priority order) */
#define MFP_CH_TIMER_A  13
#define MFP_CH_RXFULL   12
#define MFP_CH_TIMER_B   8
#define MFP_CH_GPIP5     7   /* FDC/HDC        */
#define MFP_CH_ACIA      6   /* GPIP4          */
#define MFP_CH_TIMER_C   5
#define MFP_CH_TIMER_D   4
#define MFP_CH_GPIP7    15   /* mono detect    */

/* ------------------------------------------------------------------ */
/* ACIA + IKBD                                                        */
/* ------------------------------------------------------------------ */
static struct {
    /* 6850 guest side */
    uint8_t rx;               /* data register                          */
    uint8_t sr;               /* bit0 RDRF, bit1 TDRE, bit7 IRQ         */
    uint8_t cr;
    /* IKBD -> guest fifo, drained at serial pace */
    uint8_t fifo[256];
    uint8_t fh, ft;
    uint64_t next_rx_cyc;     /* g_total_cyc when the next byte may land.
                                 It was 32 bits against the 64-bit total:
                                 after 2^32 cycles (535 s) every compare
                                 passed, the pacing was gone, and bytes
                                 came back-to-back - fast enough to re-enter
                                 a game's keyboard handler in the middle of
                                 a packet (Shadow of the Beast II, ~750 s) */
    /* guest -> IKBD command assembly */
    uint8_t cmd[8];
    uint8_t cmdlen, cmdneed;
    /* mouse state */
    uint8_t mouse_buttons;
    uint8_t mouse_mode;       /* 0 rel (power-on), 1 abs, 2 keycode, 3 off.
                                 A disabled/keycode mouse sends NO F8
                                 packets on a real IKBD; injecting them
                                 anyway rams TOS's dispatch through
                                 whatever stale vector the game left
                                 behind (field case: click -> jump to
                                 $D200D8 -> two bombs).                 */
    uint8_t joy_event;        /* $14 joystick event reporting on        */
    /* Real-IKBD fidelity (Hatari ikbd.c): joystick events are ON at
     * power-up and after $80 $01; $14 turns the mouse OFF unless it
     * lands inside the ~63 ms reset window after a $08/$12 (Barbarian,
     * Hammerfist keep both); while the mouse is on, joystick 1's fire is
     * the RIGHT mouse button and joystick 0 (the mouse port) is silent. */
    uint64_t reset_cyc;       /* g_total_cyc at the last $80 $01        */
    uint8_t mouse_touched;    /* $08 or $12 inside the window           */
    uint8_t both;             /* mouse + joystick reporting together    */
    uint8_t mouse_off_cmd, joy_off_cmd;
    /* host pads, as last delivered by input_drain: [0] = joystick 0
     * (mouse port), [1] = joystick 1 (game port). joy = STJOY bits,
     * pad = STE joypad extras (STPAD bits: A B C OPTION PAUSE). */
    uint8_t joy[2], pad[2];
    uint8_t joy_sent[2];      /* last state put on the wire per port    */
    uint8_t joy_rbutton;      /* joystick 1 fire riding as RMB          */
    uint16_t pad_select;      /* STE $FF9202 column select shadow       */
    /* absolute mouse ($09): the IKBD keeps the position itself and sends
     * it only when asked ($0D) or on a button the game asked about ($07) */
    int32_t  abs_x, abs_y, abs_maxx, abs_maxy;
    int32_t  abs_rx, abs_ry;  /* clicks not yet a whole scale unit      */
    uint8_t  abs_sx, abs_sy;  /* $0C scale: clicks per unit (0 = 1)     */
    uint8_t  abs_ybottom;     /* $0F: Y counts up from the bottom       */
    uint8_t  btn_action;      /* $07 parameter                          */
    uint8_t  abs_btn;         /* 0000dcba since the last report:
                                 a right down, b right up, c left down,
                                 d left up                              */
} acia;
#define IKBD_RESET_WINDOW_CYC 502000u   /* 8 MHz cycles (Hatari)     */
#define STJOY_FIRE 0x80
#define STPAD_A 0x01
#define STPAD_B 0x02
#define STPAD_C 0x04
#define STPAD_OPTION 0x08
#define STPAD_PAUSE 0x10
static uint64_t g_total_cyc;       /* free-running guest cycle counter  */

/* host input rings (SPSC: producer = input thread, consumer = core 3) */
#define INRING 256
static volatile uint32_t g_in_ring[INRING];
static volatile uint32_t g_in_head, g_in_tail;
/* encoding: type<<24 | a<<16 | b<<8 | c
 * type 0 = key (a=scancode|0x80 if break), 1 = mouse (a=dx s8, b=dy s8,
 * c=buttons), 2 = joystick (a=joy, b=state, c=STE pad extras),
 * 3 = raw IKBD byte (a) */
/* Diagnostic counters, reported in the host's periodic health line:
 * pushes per type (key/mouse/joy/raw), ring-full drops, and bytes the
 * ACIA actually presented to the guest. Each counter has one writer
 * (types come from one thread each; acia_rx is core 3), so plain
 * increments are fine. */
static volatile uint32_t g_in_cnt[4], g_in_drop, g_acia_rx_cnt;

/* ------------------------------------------------------------------ */
/* WD1772 FDC + ST DMA, drive A only.                                 */
/*                                                                    */
/* Commands complete after a guest-cycle delay (checked in the slice  */
/* loop, memory-only) so loaders that watch the busy bit or race the  */
/* index pulse see a floppy, not a syscall. The image lives in a      */
/* host-owned buffer handed over through a lock-free pending pointer; */
/* writes modify the buffer in memory (no write-back yet).            */
/* ------------------------------------------------------------------ */
static struct {
    uint8_t  cmd, track, sector, data, status;
    uint16_t dma_mode;
    uint16_t sector_count;
    uint32_t dma_addr;
    uint64_t event_cyc;       /* completion time, g_total_cyc units    */
    uint8_t  pending;         /* a command is in flight                */
    int8_t   step_dir;        /* +1 in, -1 out                         */
} fdc;

static struct {
    uint8_t *data;            /* raw .ST layout, host-owned            */
    uint32_t size;
    uint16_t spt, sides, tracks;
    int      present;
} diska;

/* host -> core media handoff (slice adopts, host spins on adopted) */
static uint8_t * volatile g_disk_new;
static volatile uint32_t  g_disk_new_size;
static volatile int       g_disk_adopted;

/* the DMA chip as acsi.c needs it (atari_fdd.c's fdd_dma_* in the
 * emulator): live address counter, direction, sector count, RAM */
uint32_t stbox_dma_addr(void)              { return fdc.dma_addr & 0xFFFFFF; }
void     stbox_dma_advance(uint32_t n)     { fdc.dma_addr = (fdc.dma_addr + n) & 0xFFFFFF; }
int      stbox_dma_write_dir(void)         { return (fdc.dma_mode & 0x100) != 0; }
void     stbox_dma_count_zero(int z)       { if (z) fdc.sector_count = 0; }
void     stbox_dma_to_ram(uint32_t a, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = (a + i) & 0xFFFFFF;
        if (x >= 8 && x < g_ram_size) g_ram[x] = b[i];
    }
    metal_dirty(a & 0xFFFFFF, n);
}
void     stbox_dma_from_ram(uint32_t a, uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = (a + i) & 0xFFFFFF;
        b[i] = x < g_ram_size ? g_ram[x] : 0xFF;
    }
}

/* real-FDC bridge state (see stbox.h and stbox_realfdc.c) */
stbox_rfdc_t stbox_rfdc;
void (*stbox_cpu_kick)(void);
static uint64_t g_rfdc_next_kick;         /* pump poll cadence, cycles */
#define RFDC_KICK_CYC 8000                /* ~1 ms                     */

#define REV_CYC   1604250u    /* one revolution at 300 rpm             */
#define SEEK_CYC  12000u      /* per track step (~1.5 ms)              */
#define SECT_CYC  22000u      /* rotational+transfer per sector        */

static void mfp_raise(int ch);

/* METAL disks (stbox_metal.c): hard disks for a box that runs on its own
 * - IDE at $F00000 (platforms/atari/IDE.c) and emulated ACSI targets on
 * the DMA port (platforms/atari/fdd/acsi.c, through the stbox_dma_*
 * helpers below). NULL in the emulator, where $F00000 bus-errors in the
 * box and ACSI command bytes go nowhere, as before. */
uint32_t (*stbox_ide_read)(uint32_t a, int size);
void     (*stbox_ide_write)(uint32_t a, uint32_t v, int size);
const stbox_acsi_ops_t *stbox_acsi;
const stbox_racsi_ops_t *stbox_racsi;
int      (*stbox_disk_irq)(void);
static int g_disk_irq_prev;
static int g_racsi;                /* a command is on the real DMA port  */
int      stbox_real_fdd;           /* METAL: no fdd images, see stbox.h */
void     (*stbox_psg_flush)(void);
void     (*stbox_fdd_trace)(uint8_t cmd, uint8_t psg7, uint8_t psg14);
void     (*stbox_fdd_irq_trace)(const char *what, int src, uint8_t ierb, uint8_t imrb,
                                uint8_t iprb, uint8_t isrb, uint32_t pc);
static int g_rfdc_busy;            /* a real FDC command not yet done    */
static int g_rfdc_irq;             /* its INTRQ, the box's own latch     */
static int g_racsi_fdd;            /* the real DMA's command is the floppy's */
static uint64_t g_rfdc_next_poll;  /* box cycle of the next busy check   */
#define RFDC_POLL_CYC 1000         /* ~125 us                            */
static int g_dma_addr_new;         /* the guest set the DMA address since
                                      the real transfer began            */
static int g_dma_floppy = 1;       /* the DMA chip's last user: the floppy
                                      (not an emulated ACSI image)       */
/* the real DMA chip's registers are the guest's: a real ACSI command, or
 * the real floppy when it was the last to use the DMA */
static inline int dma_is_real(void) { return g_racsi || (stbox_real_fdd && g_dma_floppy); }

/* the real ACSI command is over: what its DMA read is in the box's RAM */
/* the real transfer's end: what it read is copied into the box's RAM,
 * and the box's DMA address follows the real one - unless the guest has
 * set a new address since. Then the real counter is not the guest's: for
 * a write the chip has already read ahead from the new address and moved
 * on (16 Dec, 6th log: the HxC selector's command sector went to the
 * Gotek from 32 bytes into its buffer, past the HxCFEDA header - the
 * write was then begun at the moved-on address) */
static void racsi_sync(void)
{
    const uint32_t r = stbox_racsi->sync() & 0xFFFFFE;
    if (!g_dma_addr_new) fdc.dma_addr = r;
}
static void racsi_end(void)
{
    if (!g_racsi) return;
    racsi_sync();
    g_racsi = 0;
    g_racsi_fdd = 0;
}

/* the real floppy: its command is over when the real INTRQ comes -
 * the real GPIP5, read at the MFP. Not the WD1772's busy bit: reading the
 * FDC status through the DMA chip while it moves a sector damaged the
 * sector (16 Dec, 4th log: one 16-byte burst a sector lost its first
 * word and ended in junk - with ~160 status reads a sector). The box's
 * own GPIP5 is a latch: set on the real INTRQ, cleared when TOS reads
 * the status or loads a command (each also sets GPIP5 high, below - TOS
 * writes 0 to $FFFA01 at start, which left it low: every command looked
 * done at once, 2nd log). Checked every ~125 us of box time while a
 * command is in flight. */
static void rfdc_poll(void)
{
    if (!g_rfdc_busy || g_total_cyc < g_rfdc_next_poll) return;
    g_rfdc_next_poll = g_total_cyc + RFDC_POLL_CYC;
    /* a real ACSI command has the GPIP5 line - TOS has finished with
     * the floppy by then */
    if (g_racsi && !g_racsi_fdd) { g_rfdc_busy = 0; return; }
    if (!stbox_racsi->irq()) return;                  /* still busy    */
    g_rfdc_busy = 0;
    g_rfdc_irq = 1;
    if (stbox_fdd_irq_trace)
        stbox_fdd_irq_trace("FDC done: real GPIP5 low", 4, mfp.ierb, mfp.imrb, mfp.iprb,
                            mfp.isrb, m68k_get_reg(NULL, M68K_REG_PPC));
}

/* GPIP5 is the FDC's and the hard disks' shared interrupt (active low):
 * follow the hard disks' level, an edge into the MFP when it rises */
static void disk_irq_poll(void)
{
    if (!stbox_disk_irq && !g_racsi && !g_rfdc_busy && !g_rfdc_irq) return;
    rfdc_poll();
    const int l1 = stbox_disk_irq && stbox_disk_irq();
    const int l2 = g_racsi && !g_racsi_fdd && stbox_racsi->irq();
    const int l = l1 || l2 || g_rfdc_irq;
    if (l && !g_disk_irq_prev) {
        mfp.gpip &= (uint8_t)~0x20;
        mfp_raise(MFP_CH_GPIP5);
        if (stbox_fdd_irq_trace)                   /* real floppy: who, MFP state */
            stbox_fdd_irq_trace("GPIP5 edge", (l1 ? 1 : 0) | (l2 ? 2 : 0) | (g_rfdc_irq ? 4 : 0),
                                mfp.ierb, mfp.imrb, mfp.iprb, mfp.isrb,
                                m68k_get_reg(NULL, M68K_REG_PPC));
    }
    else if (!l && g_disk_irq_prev) mfp.gpip |= 0x20;
    g_disk_irq_prev = l;
}

static void fdc_intrq(void)
{
    mfp.gpip &= (uint8_t)~0x20;               /* GPIP5 low = INTRQ     */
    mfp_raise(MFP_CH_GPIP5);
}

static void fdc_geometry(void)
{
    const uint8_t *b = diska.data;
    uint16_t spt   = (uint16_t)(b[24] | (b[25] << 8));   /* BPB, LE    */
    uint16_t sides = (uint16_t)(b[26] | (b[27] << 8));
    /* Crack bootsectors have CODE where the BPB lives; bytes that merely
     * look plausible produce shifted sector maps and a loader that jumps
     * into garbage (field case: 820 KB 10-sector image, pc ended at an
     * odd mid-RAM address). Only trust a BPB the file size agrees with. */
    /* HD (1.44M, 18 sectors) and extended HD (20/21) too: the box's FDC
     * reads any sector the map has. 19 Dec 2026: a 1.44M image made in
     * STL showed garbled names and folders on the TOS 2.06 desktop - the
     * BPB's 18 was refused, the size fitted 9 x 2 sides x 160 tracks, and
     * TOS's sectors 10-18 were not there or came from the wrong place. */
    if (spt < 8 || spt > 21 || sides < 1 || sides > 2 ||
        diska.size % (512u * spt * sides) != 0) {
        /* bootsector lies (raw game dump): infer from size - the 80-ish
         * track layouts first, so 1.44M is 18 x 2 x 80, not 9 x 2 x 160 */
        static const uint16_t try_spt[] = { 9, 10, 11, 18, 20, 21 };
        spt = 0;
        int best = 99;                  /* tracks away from 80, two sides first */
        for (int si = 2; si >= 1 && !spt; si--)
            for (unsigned i = 0; i < sizeof try_spt / sizeof try_spt[0]; i++)
                if (diska.size % (512u * try_spt[i] * si) == 0) {
                    const int t = (int)(diska.size / (512u * try_spt[i] * si));
                    const int d = t > 80 ? t - 80 : 80 - t;
                    if (t <= 86 && d < best) { best = d; spt = try_spt[i]; sides = (uint16_t)si; }
                }
        if (!spt)
            for (int si = 2; si >= 1 && !spt; si--)
                for (unsigned i = 0; i < 3 && !spt; i++)
                if (diska.size % (512u * try_spt[i] * si) == 0) {
                    spt = try_spt[i]; sides = (uint16_t)si;
                }
        if (!spt) { spt = 9; sides = 2; }
    }
    diska.spt = spt;
    diska.sides = sides;
    diska.tracks = (uint16_t)(diska.size / (512u * spt * sides));
}

static void fdc_adopt_media(void)
{
    if (!g_disk_new) return;
    diska.data = g_disk_new;
    diska.size = g_disk_new_size;
    g_disk_new = NULL;
    fdc_geometry();
    diska.present = 1;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_disk_adopted = 1;
}

/* CRC-16/CCITT over the address and data fields of synthesized track
 * reads, seeded the way the WD does: the three A1 sync marks included. */
static uint16_t mfm_crc(const uint8_t *p, int n)
{
    uint16_t c = 0xFFFF;
    for (int i = 0; i < n; i++) {
        c ^= (uint16_t)p[i] << 8;
        for (int b = 0; b < 8; b++)
            c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021)
                             : (uint16_t)(c << 1);
    }
    return c;
}

static void fdc_ram_put(uint32_t *dst, uint8_t v)
{
    uint32_t a = (*dst)++ & 0xFFFFFF;
    if (a >= 8 && a < g_ram_size) { g_ram[a] = v; metal_dirty(a, 1); }
}

/* side select: PSG port A bit 0, inverted (PA0 high = side 0) */
static int fdc_side(void) { return (~g_psg_reg[14]) & 1; }

#ifdef STBOX_FDC_TRACE
/* harness-only: every command with the register state it saw */
typedef struct { uint64_t cyc; uint8_t cmd, track, sector, data, side, was_pending, mode_hi; uint32_t dma, cnt; uint8_t result; } stbox_fdc_ev_t;
#define STBOX_FDC_TRACE_N 65536
stbox_fdc_ev_t stbox_fdc_trace[STBOX_FDC_TRACE_N];
volatile unsigned stbox_fdc_trace_idx;
static stbox_fdc_ev_t *g_fdc_last_ev;
#endif

#ifdef STBOX_FDC_TRACE
#define FDC_RESULT(s) do { if (g_fdc_last_ev) g_fdc_last_ev->result = (uint8_t)(s); } while (0)
#else
#define FDC_RESULT(s) ((void)0)
#endif
static void fdc_complete(void)
{
    uint8_t cmd = fdc.cmd;
    fdc.pending = 0;

    if (cmd < 0x80) {                          /* type I               */
        fdc.status = 0xA0 |                    /* motor + spin-up      */
                     (fdc.track == 0 ? 0x04 : 0x00);
        if (!diska.present) fdc.status |= 0x10; /* verify fails: RNF   */
        FDC_RESULT(fdc.status);
        fdc_intrq();
        return;
    }

    if (cmd < 0xC0) {                          /* type II: rd/wr sector */
        int multi = cmd & 0x10;
        int side = fdc_side();
        if (!diska.present || fdc.track >= diska.tracks ||
            fdc.sector < 1 || fdc.sector > diska.spt ||
            side >= diska.sides) {
            fdc.status = 0x90;                 /* motor + RNF          */
            FDC_RESULT(fdc.status);
            fdc_intrq();
            return;
        }
        do {
            uint32_t off = (((uint32_t)fdc.track * diska.sides + side) *
                            diska.spt + (fdc.sector - 1)) * 512u;
            uint32_t dst = fdc.dma_addr;
            if (off + 512 > diska.size) break;
            if ((cmd & 0x20) == 0) {           /* read                 */
                if (stbox_watch_hi && dst < stbox_watch_hi &&
                    dst + 512 > stbox_watch_lo) {
                    /* report the first watched byte the sector covers (the
                     * old test only fired when the sector STARTED inside
                     * the window, so a hit mid-sector went unseen) */
                    uint32_t hit = dst > stbox_watch_lo ? dst : stbox_watch_lo;
                    watch_w(hit, off, 0xFDC000 | cmd);
                }
                for (int i = 0; i < 512; i++) {
                    uint32_t a = (dst + i) & 0xFFFFFF;
                    if (a >= 8 && a < g_ram_size)
                        g_ram[a] = diska.data[off + i];
                }
                metal_dirty(dst & 0xFFFFFF, 512);
            } else {                           /* write (image only)   */
                for (int i = 0; i < 512; i++) {
                    uint32_t a = (dst + i) & 0xFFFFFF;
                    diska.data[off + i] =
                        (a < g_ram_size) ? g_ram[a] : 0;
                }
            }
            fdc.dma_addr += 512;
            if (fdc.sector_count) fdc.sector_count--;
            fdc.sector++;
        } while (multi && fdc.sector <= diska.spt && fdc.sector_count);
        fdc.status = 0x80;                     /* motor, clean         */
        FDC_RESULT(fdc.status);
        fdc_intrq();
        return;
    }

    if ((cmd & 0xF0) == 0xC0) {                /* type III: read address */
        if (!diska.present) { fdc.status = 0x90; fdc_intrq(); return; }
        int side = fdc_side();
        /* next ID field: rotate through sectors by time */
        uint8_t sec = (uint8_t)(1 + (g_total_cyc / SECT_CYC) % diska.spt);
        uint8_t hdr[6] = { (uint8_t)fdc.track, (uint8_t)side, sec, 2,
                           0xDE, 0xAD };
        for (int i = 0; i < 6; i++) {
            uint32_t a = (fdc.dma_addr + i) & 0xFFFFFF;
            if (a >= 8 && a < g_ram_size) g_ram[a] = hdr[i];
        }
        metal_dirty(fdc.dma_addr & 0xFFFFFF, 6);
        fdc.dma_addr += 6;
        fdc.sector = fdc.track;                /* WD1772 quirk         */
        fdc.status = 0x80;
        fdc_intrq();
        return;
    }

    if ((cmd & 0xF0) == 0xE0) {                /* READ TRACK */
        /* An .ST image has no raw MFM, so synthesize the standard layout
         * the way Hatari does: gaps, A1 sync runs, ID and data address
         * marks, true CRCs, sector data from the image. Loaders that
         * slurp raw tracks (820 KB one-disk cracks live on this) parse
         * it and find their sectors. */
        if (!diska.present) { fdc.status = 0x90; fdc_intrq(); return; }
        int side = fdc_side();
        /* The DMA chip only moves data while its sector count is non-zero,
         * so a READ TRACK issued with a count of 0 reads the track and
         * transfers nothing. EmuTOS 1.3's floppy setup does exactly that
         * with the DMA address at $1004; transferring a default 13 sectors
         * here instead wrote 6.5 KB over its BSS, including the IKBD/MIDI
         * handler pointers at $25A4, and the next keyboard interrupt jumped
         * into the fill pattern (box stuck on the "EmuTOS Version 1.3"
         * crash screen). */
        uint32_t want = (uint32_t)fdc.sector_count * 512u;
        uint32_t dst = fdc.dma_addr, end = fdc.dma_addr + want;
        uint8_t hdr[8], dam[4] = { 0xA1, 0xA1, 0xA1, 0xFB };
        for (int i = 0; i < 60 && dst < end; i++) fdc_ram_put(&dst, 0x4E);
        for (uint8_t sec = 1; sec <= diska.spt && dst < end; sec++) {
            uint32_t off = (((uint32_t)fdc.track * diska.sides + side) *
                            diska.spt + (sec - 1)) * 512u;
            if (off + 512 > diska.size) break;
            hdr[0] = hdr[1] = hdr[2] = 0xA1; hdr[3] = 0xFE;
            hdr[4] = fdc.track; hdr[5] = (uint8_t)side;
            hdr[6] = sec; hdr[7] = 2;
            uint16_t hc = mfm_crc(hdr, 8);
            for (int i = 0; i < 12; i++) fdc_ram_put(&dst, 0x00);
            for (int i = 0; i < 8; i++)  fdc_ram_put(&dst, hdr[i]);
            fdc_ram_put(&dst, (uint8_t)(hc >> 8));
            fdc_ram_put(&dst, (uint8_t)hc);
            for (int i = 0; i < 22; i++) fdc_ram_put(&dst, 0x4E);
            for (int i = 0; i < 12; i++) fdc_ram_put(&dst, 0x00);
            uint16_t dc = 0xFFFF;
            for (int i = 0; i < 4; i++) {
                fdc_ram_put(&dst, dam[i]);
                dc ^= (uint16_t)dam[i] << 8;
                for (int b = 0; b < 8; b++)
                    dc = (dc & 0x8000) ? (uint16_t)((dc << 1) ^ 0x1021)
                                       : (uint16_t)(dc << 1);
            }
            for (int i = 0; i < 512; i++) {
                uint8_t v = diska.data[off + i];
                fdc_ram_put(&dst, v);
                dc ^= (uint16_t)v << 8;
                for (int b = 0; b < 8; b++)
                    dc = (dc & 0x8000) ? (uint16_t)((dc << 1) ^ 0x1021)
                                       : (uint16_t)(dc << 1);
            }
            fdc_ram_put(&dst, (uint8_t)(dc >> 8));
            fdc_ram_put(&dst, (uint8_t)dc);
            for (int i = 0; i < 24; i++) fdc_ram_put(&dst, 0x4E);
        }
        while (dst < end) fdc_ram_put(&dst, 0x4E);
        fdc.dma_addr = end;
        fdc.sector_count = 0;
        fdc.status = 0x80;
        fdc_intrq();
        return;
    }

    /* write track (format): accept and discard, clean status - a loader
     * mid-flow must not see RNF for it */
    fdc.status = 0x80;
    fdc_intrq();
}


static void fdc_command(uint8_t v)
{
#ifdef STBOX_FDC_TRACE
    {
        stbox_fdc_ev_t *e = &stbox_fdc_trace[stbox_fdc_trace_idx++ & (STBOX_FDC_TRACE_N - 1)];
        e->cyc = g_total_cyc; e->cmd = v; e->track = fdc.track; e->sector = fdc.sector;
        e->data = fdc.data; e->side = (uint8_t)fdc_side(); e->was_pending = fdc.pending;
        e->dma = fdc.dma_addr; e->cnt = fdc.sector_count; e->result = 0xFF; g_fdc_last_ev = e;
    }
#endif
    if ((v & 0xF0) == 0xD0) {                  /* force interrupt      */
        fdc.pending = 0;
        fdc.status &= (uint8_t)~0x01;
        fdc.status |= 0x80;
        if (v & 0x0F) fdc_intrq();
        return;
    }
    if (fdc.pending) return;                   /* busy: ignored        */

    /* Loading a command deasserts INTRQ, like the chip (the status read
     * does too, below). Loaders that poll GPIP5 for completion and never
     * read the status between commands otherwise see the PREVIOUS
     * command's interrupt still pending, treat the new one as done
     * immediately, and issue the next - which is then ignored as busy.
     * Field case: Xenon 2's loader lost sector 1 of every track after
     * a seek, so the decrypted game was full of holes (4 bombs at $400). */
#ifndef STBOX_OLD_FDC_INTRQ                    /* harness A/B switch */
    mfp.gpip |= 0x20;
#endif

    fdc.cmd = v;
    fdc.status = 0x81;                         /* motor + busy         */

    /* Real-drive mode: forward the command to the physical WD1772 and
     * let the errand pump run it. Sandbox-side registers keep their
     * roles; completion arrives via stbox_rfdc.done in the slice. */
    if (stbox_rfdc.enabled && stbox_cpu_kick) {
        stbox_rfdc.cmd = v;
        stbox_rfdc.arg_track = fdc.data;
        stbox_rfdc.sector = fdc.sector;
        stbox_rfdc.side = (uint8_t)fdc_side();
        uint16_t cnt = fdc.sector_count ? fdc.sector_count : 1;
        if (!(v & 0x10) && v >= 0x80 && v < 0xC0)
            cnt = 1;                           /* single-sector cmd    */
        if (cnt > STBOX_RFDC_MAXSEC) cnt = STBOX_RFDC_MAXSEC;
        stbox_rfdc.count = cnt;
        if (v >= 0xA0 && v < 0xC0) {           /* write: preload data  */
            uint32_t bytes = (uint32_t)cnt * 512u;
            for (uint32_t i = 0; i < bytes; i++) {
                uint32_t a = (fdc.dma_addr + i) & 0xFFFFFF;
                stbox_rfdc.staging[i] = (a < g_ram_size) ? g_ram[a] : 0;
            }
        }
        fdc.pending = 2;                       /* 2 = real op in flight */
        stbox_rfdc.done = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        stbox_rfdc.req = 1;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        stbox_errand_active = 1;
        stbox_rfdc.kick = 1;
        g_rfdc_next_kick = g_total_cyc + RFDC_KICK_CYC;
        stbox_cpu_kick();
        return;
    }

    uint32_t delay = SECT_CYC;

    if (v < 0x80) {                            /* type I               */
        uint8_t old = fdc.track;
        switch (v & 0xF0) {
            case 0x00: fdc.track = 0; break;                 /* restore */
            case 0x10: fdc.track = fdc.data; break;          /* seek    */
            case 0x40: case 0x50: fdc.step_dir = 1; goto step;
            case 0x60: case 0x70: fdc.step_dir = -1; goto step;
            case 0x20: case 0x30:                            /* step    */
            step:
                if (v & 0x10 || (v & 0xE0) != 0x20) {        /* update  */
                    int t = fdc.track + fdc.step_dir;
                    fdc.track = (uint8_t)(t < 0 ? 0 : t);
                }
                break;
        }
        int delta = fdc.track - old;
        if (delta < 0) delta = -delta;
        if (!delta) delta = 1;
        delay = (uint32_t)delta * SEEK_CYC;
        if (v & 0x04) delay += SECT_CYC;       /* verify adds a rev bit */
    }

    fdc.pending = 1;
    fdc.event_cyc = g_total_cyc + delay;
}

/* ================================================================== */
/* interrupt plumbing                                                 */
/* ================================================================== */
static uint8_t g_hbl_pending, g_vbl_pending;
#define MFP_WAIT      4                 /* extra cycles per MFP access    */
#define MFP_IACK_XTRA 12                /* MFP vectored IACK, over the 44
                                           (Hatari CPU_IACK_CYCLES_MFP)   */
#define MFP_IRQ_DELAY 4u                /* an MFP IRQ reaches the 68000 4
                                           cycles after it is raised
                                           (Hatari MFP_IRQ_DELAY_TO_CPU)  */
extern void m68k_use_cycles(int n);

static int g_in_exec_irq;             /* = g_in_exec, set by the slice   */
static int g_irq_level;
static void update_irq(void)
{
    int level = 0;
    uint16_t pend = ((mfp.ipra & mfp.imra) << 8) | (mfp.iprb & mfp.imrb);
    if (pend)            level = 6;
    else if (g_vbl_pending) level = 4;
    else if (g_hbl_pending) level = 2;
    m68k_set_irq(level);
    /* Musashi samples the IPL only when a timeslice starts (or SR
     * changes); a 68000 samples it every instruction. A level raised by
     * the instruction now running (an MFP enable/mask write) ends the
     * slice after it, so it is taken next, not up to a slice later. */
    if (g_in_exec_irq && level > g_irq_level)
        m68k_end_timeslice();
    g_irq_level = level;
}

static void mfp_raise(int ch)
{
    uint8_t bit;
    if (ch >= 8) { bit = 1u << (ch - 8); if (mfp.iera & bit) mfp.ipra |= bit; }
    else         { bit = 1u << ch;       if (mfp.ierb & bit) mfp.iprb |= bit; }
    update_irq();
}

static int stbox_int_ack(int level)
{
    if (level == 6) {
        /* highest pending, enabled MFP channel */
        uint16_t pend = ((uint16_t)(mfp.ipra & mfp.imra) << 8) |
                        (mfp.iprb & mfp.imrb);
        for (int ch = 15; ch >= 0; ch--) {
            if (pend & (1u << ch)) {
                if (ch >= 8) {
                    uint8_t bit = 1u << (ch - 8);
                    mfp.ipra &= ~bit;
                    if (mfp.vr & 0x08) mfp.isra |= bit;   /* software EOI */
                } else {
                    uint8_t bit = 1u << ch;
                    mfp.iprb &= ~bit;
                    if (mfp.vr & 0x08) mfp.isrb |= bit;
                    if (ch == MFP_CH_GPIP5 && stbox_fdd_irq_trace)
                        stbox_fdd_irq_trace("GPIP5 interrupt taken", 0, mfp.ierb, mfp.imrb,
                                            mfp.iprb, mfp.isrb, m68k_get_reg(NULL, M68K_REG_PC));
                }
                update_irq();
                /* the MFP's vectored IACK: 12 cycles over the 68000's 44
                 * (Hatari CPU_IACK_CYCLES_MFP). With MFP_IRQ_DELAY, Timer
                 * B's event to the handler's first instruction is 60 when
                 * an instruction ends 4 cycles after it (Hatari, Beast
                 * II's sky); later when the one in progress runs longer */
                if (g_in_exec_irq)                 /* bus time: x2 at 16 MHz */
                    m68k_use_cycles(MFP_IACK_XTRA << g_cpu_shift);
                return (mfp.vr & 0xF0) + ch;
            }
        }
        update_irq();
        return M68K_INT_ACK_SPURIOUS;
    }
    if (level == 4) { g_vbl_pending = 0; update_irq(); return M68K_INT_ACK_AUTOVECTOR; }
    if (level == 2) { g_hbl_pending = 0; update_irq(); return M68K_INT_ACK_AUTOVECTOR; }
    return M68K_INT_ACK_SPURIOUS;
}

/* ================================================================== */
/* IKBD                                                               */
/* ================================================================== */
static uint32_t g_ikbd_drop;         /* bytes lost to a full fifo       */
static void ikbd_tx(uint8_t b)      /* IKBD -> guest */
{
    uint8_t nt = (uint8_t)(acia.ft + 1);
    if (nt != acia.fh) { acia.fifo[acia.ft] = b; acia.ft = nt; }
    else g_ikbd_drop++;
}

/* absolute mouse position report: F7, buttons since the last one, X, Y */
static void abs_report(void)
{
    ikbd_tx(0xF7);
    ikbd_tx(acia.abs_btn & 0x0F);
    ikbd_tx((uint8_t)(acia.abs_x >> 8)); ikbd_tx((uint8_t)acia.abs_x);
    ikbd_tx((uint8_t)(acia.abs_y >> 8)); ikbd_tx((uint8_t)acia.abs_y);
    acia.abs_btn = 0;
}

/* a host mouse movement in absolute mode: the IKBD moves its own
 * position (scale = clicks per unit, clamped 0..max) and sends nothing */
static void abs_move(int dx, int dy)
{
    const int sx = acia.abs_sx ? acia.abs_sx : 1, sy = acia.abs_sy ? acia.abs_sy : 1;
    acia.abs_rx += dx;
    acia.abs_ry += acia.abs_ybottom ? -dy : dy;
    acia.abs_x += acia.abs_rx / sx; acia.abs_rx %= sx;
    acia.abs_y += acia.abs_ry / sy; acia.abs_ry %= sy;
    if (acia.abs_x < 0) acia.abs_x = 0;
    if (acia.abs_x > acia.abs_maxx) acia.abs_x = acia.abs_maxx;
    if (acia.abs_y < 0) acia.abs_y = 0;
    if (acia.abs_y > acia.abs_maxy) acia.abs_y = acia.abs_maxy;
}

/* buttons in absolute mode (bit 0 right, bit 1 left, as in F8): remember
 * the change for the next report, and act on $07 - as keys ($74 left,
 * $75 right), or a report on press / release */
static void abs_buttons(uint8_t now, uint8_t was)
{
    static const struct { uint8_t bit, down, up, key; } b[2] = {
        { 1, 0x01, 0x02, 0x75 },        /* right */
        { 2, 0x04, 0x08, 0x74 },        /* left  */
    };
    for (int i = 0; i < 2; i++) {
        const int n = (now & b[i].bit) != 0, o = (was & b[i].bit) != 0;
        if (n == o) continue;
        if (acia.btn_action & 0x04) {   /* buttons as keys: no report */
            ikbd_tx(n ? b[i].key : (uint8_t)(b[i].key | 0x80));
            continue;
        }
        acia.abs_btn |= n ? b[i].down : b[i].up;
        if ((n && (acia.btn_action & 0x01)) || (!n && (acia.btn_action & 0x02)))
            abs_report();
    }
}

/* bytes-of-parameters for guest->IKBD commands we must consume */
static uint8_t ikbd_cmd_len(uint8_t c)
{
    switch (c) {
        case 0x07: return 1;  case 0x09: return 4;  case 0x0A: return 2;
        case 0x0B: return 2;  case 0x0C: return 2;  case 0x0E: return 5;
        case 0x17: return 1;  case 0x19: return 6;  case 0x1B: return 6;
        case 0x20: return 3;  case 0x21: return 2;  case 0x22: return 3;
        case 0x80: return 1;
        default:   return 0;
    }
}

static void joy_resend(void);

/* PISTORM_STBOX_IKBD_DEBUG=1: the box's IKBD on stderr - every command
 * the guest sends, every joystick state the host hands in, and what goes
 * on the wire for it ($FE/$FF packets, fire as the right mouse button).
 * Changes only, so an idle pad prints nothing. */
static int g_ikbd_dbg = -1;
static int ikbd_dbg(void)
{
    if (g_ikbd_dbg < 0) {
        const char *e = getenv("PISTORM_STBOX_IKBD_DEBUG");
        g_ikbd_dbg = e && *e && *e != '0';
    }
    return g_ikbd_dbg;
}

static void ikbd_command(void)      /* complete command in acia.cmd */
{
    if (ikbd_dbg()) {
        fprintf(stderr, "[STBOX-IKBD] cmd");
        for (unsigned i = 0; i < acia.cmdlen; i++)
            fprintf(stderr, " $%02X", acia.cmd[i]);
        fprintf(stderr, "  (mouse mode %u, joy events %u)\n", acia.mouse_mode, acia.joy_event);
    }
    if (stbox_metal_ikbd)          /* the real IKBD follows the mode */
        stbox_metal_ikbd(acia.cmd, acia.cmdlen);
#ifdef STBOX_IKBD_DEBUG
    fprintf(stderr, "[ikbd] cmd %02x len %u mode=%u\n",
            acia.cmd[0], acia.cmdneed, acia.mouse_mode);
#endif
    const int in_win = (g_total_cyc - acia.reset_cyc) < IKBD_RESET_WINDOW_CYC;
    switch (acia.cmd[0]) {
        case 0x08:                       /* relative mouse on */
            acia.mouse_mode = 0;
            if (in_win) acia.mouse_touched = 1;
            joy_resend();
            break;
        case 0x09:                       /* absolute, max X and Y (inclusive) */
            acia.mouse_mode = 1;
            acia.abs_maxx = (acia.cmd[1] << 8) | acia.cmd[2];
            acia.abs_maxy = (acia.cmd[3] << 8) | acia.cmd[4];
            if (acia.abs_x > acia.abs_maxx) acia.abs_x = acia.abs_maxx;
            if (acia.abs_y > acia.abs_maxy) acia.abs_y = acia.abs_maxy;
            break;
        case 0x0A: acia.mouse_mode = 2; break;   /* keycode        */
        case 0x12:                       /* mouse off */
            acia.mouse_mode = 3;
            acia.mouse_off_cmd = 1;
            if (in_win) {
                acia.mouse_touched = 1;
                if (acia.joy_off_cmd) {  /* $1A then $12: both back on */
                    acia.mouse_mode = 0; acia.joy_event = 1; acia.both = 1;
                }
            }
            joy_resend();
            break;
        case 0x14:                       /* joystick event reporting */
            acia.joy_event = 1;
            if (in_win && acia.mouse_touched) {
                acia.mouse_mode = 0; acia.both = 1;
            } else
                acia.mouse_mode = 3;     /* a real IKBD silences the mouse */
            /* the IKBD forgets previous joystick state and reports now */
            acia.joy_sent[0] = acia.joy_sent[1] = 0;
            joy_resend();
            break;
        case 0x15: acia.joy_event = 0; break;
        case 0x1A:
            acia.joy_event = 0;
            acia.joy_off_cmd = 1;
            if (in_win && acia.mouse_off_cmd) {  /* $12 then $1A */
                acia.mouse_mode = 0; acia.joy_event = 1; acia.both = 1;
            }
            break;
        case 0x80:                       /* RESET ($80 $01) */
            if (acia.cmd[1] == 0x01) {
                acia.fh = acia.ft = 0;
                acia.mouse_buttons = 0;
                acia.mouse_mode = 0;
                acia.joy_event = 1;      /* real IKBD: both on after reset */
                acia.reset_cyc = g_total_cyc;
                acia.mouse_touched = acia.both = 0;
                acia.mouse_off_cmd = acia.joy_off_cmd = 0;
                acia.joy_sent[0] = acia.joy_sent[1] = 0;
                acia.abs_x = acia.abs_y = acia.abs_rx = acia.abs_ry = 0;
                acia.abs_sx = acia.abs_sy = 0; acia.abs_ybottom = 0;
                acia.btn_action = 0; acia.abs_btn = 0;
                ikbd_tx(0xF1);           /* version/self-test OK. TODO:
                                            verify $F0 vs $F1 against a
                                            real IKBD before games rely
                                            on it. */
            }
            break;
        case 0x0D:                       /* interrogate mouse position */
            abs_report();
            break;
        case 0x07:                       /* mouse button action */
            acia.btn_action = acia.cmd[1];
            break;
        case 0x0C:                       /* mouse scale */
            acia.abs_sx = acia.cmd[1]; acia.abs_sy = acia.cmd[2];
            acia.abs_rx = acia.abs_ry = 0;
            break;
        case 0x0E:                       /* load mouse position */
            acia.abs_x = (acia.cmd[2] << 8) | acia.cmd[3];
            acia.abs_y = (acia.cmd[4] << 8) | acia.cmd[5];
            acia.abs_rx = acia.abs_ry = 0;
            break;
        case 0x0F: acia.abs_ybottom = 1; break;   /* Y origin at the bottom */
        case 0x10: acia.abs_ybottom = 0; break;   /* Y origin at the top    */
        case 0x16:                       /* joystick interrogate */
            ikbd_tx(0xFD); ikbd_tx(acia.joy[0]); ikbd_tx(acia.joy[1]);
            if (ikbd_dbg())
                fprintf(stderr, "[STBOX-IKBD]   answered $FD $%02X $%02X\n", acia.joy[0], acia.joy[1]);
            break;
        case 0x1C:                       /* read clock: BCD zeros */
            ikbd_tx(0xFC);
            for (int i = 0; i < 6; i++) ikbd_tx(0);
            break;
        default: break;                  /* modes/config: accept silently */
    }
}

static void ikbd_rx(uint8_t b)      /* guest -> IKBD, one byte */
{
    if (acia.cmdlen == 0) {
        acia.cmd[0] = b; acia.cmdlen = 1;
        acia.cmdneed = 1 + ikbd_cmd_len(b);
    } else if (acia.cmdlen < sizeof(acia.cmd)) {
        acia.cmd[acia.cmdlen++] = b;
    }
    if (acia.cmdlen >= acia.cmdneed) { ikbd_command(); acia.cmdlen = 0; }
}

/* Put a port's joystick state on the wire if the IKBD mode allows and
 * it changed. Joystick 1's fire becomes the right mouse button while
 * the mouse is on (a real IKBD wires them together): it is stripped
 * from the $FF packet and an F8 packet with the button carries it. */
static uint32_t g_joy_pkts[2];       /* $FE/$FF packets put out          */
static void joy_emit(int port)
{
    uint8_t st = acia.joy[port];
    const int mouse_on = acia.mouse_mode != 3;
    if (port == 1) {
        const uint8_t rb = mouse_on && (st & STJOY_FIRE) ? 1 : 0;
        if (rb != acia.joy_rbutton) {
            acia.joy_rbutton = rb;
            if (acia.mouse_mode == 0) {
                ikbd_tx(0xF8 | (acia.mouse_buttons & 3) | rb);
                ikbd_tx(0); ikbd_tx(0);
            }
            if (ikbd_dbg())
                fprintf(stderr, "[STBOX-IKBD]   fire as right button %s%s\n", rb ? "down" : "up",
                        acia.mouse_mode == 0 ? " ($F8 packet)" : " (mouse not relative: not sent)");
        }
        if (mouse_on) st &= (uint8_t)~STJOY_FIRE;
    }
    if (!acia.joy_event) {
        if (ikbd_dbg())
            fprintf(stderr, "[STBOX-IKBD]   joystick %d $%02X not sent: joystick events off\n", port, st);
        return;
    }
    if (port == 0 && mouse_on && !acia.both) return;  /* mouse owns port 0 */
    if (st == acia.joy_sent[port]) return;      /* only changes go out */
    acia.joy_sent[port] = st;
    g_joy_pkts[port & 1]++;
    ikbd_tx(0xFE + port); ikbd_tx(st);
    if (ikbd_dbg())
        fprintf(stderr, "[STBOX-IKBD]   sent $%02X $%02X (mouse mode %u)\n", 0xFE + port, st,
                acia.mouse_mode);
}

static void joy_resend(void)
{
    joy_emit(1);
    joy_emit(0);
}

/* A host mouse movement, whichever way it came: relative packets when
 * the guest's IKBD is in relative mode, the IKBD's own position in
 * absolute mode, nothing in keycode mode or with the mouse off. */
static void mouse_in(int8_t dx, int8_t dy, uint8_t buttons)
{
    const uint8_t was = acia.mouse_buttons;
    acia.mouse_buttons = buttons & 3;
    if (acia.mouse_mode == 0) {
        ikbd_tx(0xF8 | (buttons & 3) | acia.joy_rbutton);
        ikbd_tx((uint8_t)dx); ikbd_tx((uint8_t)dy);
    } else if (acia.mouse_mode == 1) {
        abs_move(dx, dy);
        abs_buttons(buttons & 3, was);
    }
}

/* Raw bytes from the real IKBD (the emulator's box, kbd_usb.c's divert):
 * the real IKBD stays in relative mode, so its mouse packets are taken
 * apart and go through mouse_in() - an absolute-mode guest (ProTracker
 * ST) gets its own position, not relative packets it cannot read. Every
 * other packet passes through as it came. Packet lengths as a real IKBD
 * sends them; only the header byte is ever tested. */
static uint8_t g_rawpkt[8];
static int     g_rawn, g_rawneed;

static int raw_len(uint8_t v)
{
    if (v >= 0xF8 && v <= 0xFB) return 3;      /* relative mouse        */
    if (v == 0xF6) return 8;                   /* status report         */
    if (v == 0xF7) return 6;                   /* absolute mouse        */
    if (v == 0xFC) return 7;                   /* time of day           */
    if (v == 0xFD) return 3;                   /* joystick report       */
    if (v == 0xFE || v == 0xFF) return 2;      /* joystick event        */
    return 1;                                  /* a key                 */
}

static void raw_in(uint8_t v)
{
    if (!g_rawneed) {
        g_rawneed = raw_len(v);
        g_rawn = 0;
    }
    g_rawpkt[g_rawn++] = v;
    if (g_rawn < g_rawneed)
        return;
    if (ikbd_dbg() && (g_rawpkt[0] == 0xFE || g_rawpkt[0] == 0xFF || g_rawpkt[0] == 0xFD)) {
        fprintf(stderr, "[STBOX-IKBD] real IKBD ->");
        for (int i = 0; i < g_rawn; i++)
            fprintf(stderr, " $%02X", g_rawpkt[i]);
        fprintf(stderr, " (passed to the box as is)\n");
    }
    if (g_rawpkt[0] >= 0xF8 && g_rawpkt[0] <= 0xFB)
        mouse_in((int8_t)g_rawpkt[1], (int8_t)g_rawpkt[2], g_rawpkt[0] & 3);
    else
        for (int i = 0; i < g_rawn; i++)
            ikbd_tx(g_rawpkt[i]);
    g_rawneed = 0;
}

/* drain host input ring into the IKBD fifo (core 3 only) */
static void input_drain(void)
{
    while (g_in_head != g_in_tail) {
        uint32_t v = g_in_ring[g_in_tail & (INRING - 1)];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        g_in_tail++;
        uint8_t type = v >> 24, a = v >> 16, b = v >> 8, c = v;
        if (type == 0) {                          /* key */
            ikbd_tx(a);
        } else if (type == 1) {                   /* mouse relative */
            mouse_in((int8_t)a, (int8_t)b, c);
        } else if (type == 2) {                   /* joystick state */
            if (ikbd_dbg() && (acia.joy[a & 1] != b || acia.pad[a & 1] != c))
                fprintf(stderr, "[STBOX-IKBD] pad -> joystick %d $%02X (%s%s%s%s%s) buttons $%02X\n",
                        a & 1, b, b & 1 ? "up " : "", b & 2 ? "down " : "", b & 4 ? "left " : "",
                        b & 8 ? "right " : "", b & 0x80 ? "fire" : "", c);
            acia.joy[a & 1] = b;
            acia.pad[a & 1] = c;
            joy_emit(a & 1);
        } else if (type == 3) {                   /* raw real-IKBD byte  */
            raw_in(a);
        }
    }
}

/* serial-pace one fifo byte into the ACIA when due */
static uint32_t g_acia_lost;          /* bytes lost to an unread RDR     */
static void acia_pump(void)
{
    if (acia.fh == acia.ft) return;
    if (g_total_cyc < acia.next_rx_cyc) return;
    /* The IKBD keeps sending whether the guest reads or not. A byte that
     * arrives while the last is still unread is lost and OVRN set, as on
     * a 6850 - it used to wait in the fifo instead. Defender stops reading
     * the keyboard ACIA for a while, then reads it again in a loop into a
     * 16-byte buffer: the mouse packets held back for it all came at once,
     * the buffer filled, and the game stopped itself ($DEADCA00, bra *). */
    if (acia.sr & 0x01) {
        if (ikbd_dbg())
            fprintf(stderr, "[STBOX-IKBD] byte $%02X lost: the guest had not read the last one (%u lost)\n",
                    acia.fifo[acia.fh & (sizeof acia.fifo - 1)], g_acia_lost + 1);
        acia.fh++;
        g_acia_lost++;
        acia.sr |= 0x20;                          /* OVRN */
        acia.next_rx_cyc = g_total_cyc + IKBD_BYTE_CYC;
        return;
    }
    acia.rx = acia.fifo[acia.fh++];
    g_acia_rx_cnt++;
    acia.sr |= 0x81;                              /* RDRF + IRQ */
    acia.next_rx_cyc = g_total_cyc + IKBD_BYTE_CYC;
    mfp.gpip &= (uint8_t)~0x10;                   /* GPIP4 low = ACIA irq */
    mfp_raise(MFP_CH_ACIA);
}

/* ================================================================== */
/* MFP timers                                                         */
/* ================================================================== */
static void mfp_timer_tick(uint32_t *acc, uint8_t cr, uint8_t *cnt,
                           uint8_t reload, int ch, uint32_t mfp_ticks)
{
    uint16_t pre = mfp_presc[cr & 7];
    if (!pre) return;                             /* stopped or event mode */
    *acc += mfp_ticks;
    while (*acc >= pre) {
        *acc -= pre;
        if (--(*cnt) == 0) {
            *cnt = reload ? reload : 0;           /* 0 == 256 on real MFP */
            if (!*cnt) *cnt = reload;
            mfp_raise(ch);
        }
    }
}

static void mfp_advance(uint32_t guest_cycles)
{
    g_mfp_fp += (uint64_t)guest_cycles * MFP_FP_STEP;
    uint32_t ticks = (uint32_t)(g_mfp_fp >> 32);
    if (!ticks) return;
    g_mfp_fp &= 0xFFFFFFFFu;

    mfp_timer_tick(&mfp.ta_acc, mfp.tacr, &mfp.tamain, mfp.tadr,
                   MFP_CH_TIMER_A, ticks);
    if (!(mfp.tbcr & 0x08))                       /* delay mode only here */
        mfp_timer_tick(&mfp.tb_acc, mfp.tbcr, &mfp.tbmain, mfp.tbdr,
                       MFP_CH_TIMER_B, ticks);
    mfp_timer_tick(&mfp.tc_acc, (mfp.tcdcr >> 4) & 7, &mfp.tcmain, mfp.tcdr,
                   MFP_CH_TIMER_C, ticks);
    mfp_timer_tick(&mfp.td_acc, mfp.tcdcr & 7, &mfp.tdmain, mfp.tddr,
                   MFP_CH_TIMER_D, ticks);
}

/* Display-enable window: Timer B's event input is DE, which pulses only on
 * VISIBLE lines - roughly 200 of the 313 (PAL, 50 Hz, no borders opened).
 * TOS's boot-time VBL synchronization counts on the pulses STOPPING during
 * vertical blank (it polls for a ~616-iteration gap), so modelling DE on
 * every line hangs it. Games' raster effects count on the window position,
 * so keep it at the standard PAL frame layout. */

/* Timer A in event mode counts STE DMA-sound frame ends (its event input
 * is the sound DMA's frame-end signal on an STE; nothing drives it on an
 * ST, which is why plain-ST code never runs it in that mode) */
static void mfp_timera_event(void)
{
    if ((mfp.tacr & 0x0F) == 0x08) {
        if (--mfp.tamain == 0) {
            mfp.tamain = mfp.tadr;
            mfp_raise(MFP_CH_TIMER_A);
        }
    }
}

/* Timer B in event mode counts display-enable trailing edges. The video
 * model calls this once per line that had DE, 24 cycles after DE ended
 * (cycle 400 of a normal 50 Hz line, Hatari TIMERB_VIDEO_CYCLE_OFFSET): never on a
 * border line, so TOS's VBL sync sees the pulses stop in the blank. */
static void mfp_timerb_event(void)
{
    if ((mfp.tbcr & 0x0F) == 0x08) {
        if (--mfp.tbmain == 0) {
            mfp.tbmain = mfp.tbdr;
            mfp_raise(MFP_CH_TIMER_B);
        }
    }
}

/* ================================================================== */
/* BEAM-EXACT VIDEO (GLUE + Shifter)                                  */
/*                                                                    */
/* Lessons from making games run on the main machine's governed 68000  */
/* (Turrican II, Risky Woods, the HDMI mirror; Oct-Nov 2026), applied  */
/* to the box:                                                        */
/*  - Beam-timed accesses happen on the real clock. A video counter    */
/*    read or a sync/resolution/palette write is placed at the cycle   */
/*    its instruction's bus access lands (beam_now), not at the start  */
/*    of the 64-cycle slice it ran in.                                 */
/*  - Interrupt latency is part of the picture. Slices are cut at the  */
/*    next video or MFP event (line end = HBL, display end = Timer B,  */
/*    a timer underflow), so an interrupt is taken within one          */
/*    instruction of its cause, as on a 68000, not up to a slice late. */
/*  - Timer B counts DE trailing edges: 24 cycles after the line's     */
/*    display ends (400 on a normal 50 Hz line), only on lines with    */
/*    display enable. It was counted at the START of each line, one    */
/*    line early: every Timer B raster split sat a line too high.      */
/*  - The GLUE decides each line from the registers at given cycles    */
/*    (Hatari's STF table, wakestate 1, the one shifter_mirror.c uses):*/
/*    length latched at 54, DE start at 52/56 or 4 with the left       */
/*    border off, end at 372/376 or later with the right border off,   */
/*    vertical DE decided at cycle 502 (top border off = 60 Hz there   */
/*    on line 33, bottom = not 50 Hz there on line 262). Guessing      */
/*    "a sync write near line 262" opened the bottom border but drew   */
/*    the top-border-off picture from the wrong address.               */
/*                                                                    */
/* Register writes go into a ring stamped with their frame cycle. At   */
/* each line end the line's writes are applied in order, the line is   */
/* decided, its fetched bytes are copied out with its palette events,  */
/* and the video counter moves on by what the line fetched.            */
/* ================================================================== */
#define VEV_N 2048                      /* > one line of Spectrum writes  */
typedef struct { uint32_t c; uint16_t v; uint8_t k, i; } vev_t;
static vev_t    g_vev[VEV_N];
static uint32_t g_vev_r, g_vev_w;
static uint32_t g_vev_drop;

static int      g_in_exec;              /* inside m68k_execute            */
extern int m68k_cycles_to_instr_end(void);   /* m68kcpu.c, STBOX addition */
static void video_relatch_len(void);

/* line state */
static uint32_t g_line_start;           /* frame cycle the line began at  */
static uint16_t g_line_len;             /* 512 / 508 / 224                */
static uint16_t g_frame_lines;          /* 313 / 263 / 501                */
static uint8_t  g_ls_sync, g_ls_rez;    /* registers at the line start    */
static uint8_t  g_ls_hs, g_ls_lw;       /* STE fine scroll / line width   */
static uint16_t g_ls_pal[16];           /* palette at the line start      */
static uint8_t  g_vde;                  /* vertical DE for this line      */
static uint8_t  g_next_left_off;        /* full-overscan line: no left    */
static uint8_t  g_tb_done;              /* Timer B pulse given this line  */
static uint32_t g_vcnt;                 /* video counter at the line's
                                           first fetch                    */
static uint8_t  g_cap_rows_any_med;
/* Hatari's measured positions (video.h): the VBL signal at cycle 64 of
 * the frame's first line (VBL_VIDEO_CYCLE_OFFSET_STF), when the GLUE also
 * takes the frame's rate and height from the registers; Timer B 24 cycles
 * after the last displayed pixel (TIMERB_VIDEO_CYCLE_OFFSET); the video
 * counter reloaded from the base 3 lines before the frame ends, at cycle
 * 56 (RESTART_VIDEO_COUNTER_LINE/CYCLE). */
#define VBL_CYC   64
#define TB_OFS    24u
static uint8_t  g_vbl_done;
static uint32_t g_tb_cache;             /* tb_point() result, valid until
                                           a sync/rez write or line change */
static uint8_t  g_tb_cache_ok;

/* Where this instruction's bus access lands, in frame cycles. Musashi
 * charges cycles after the instruction, so from a bus callback the run
 * count is the instruction's start; its last bus cycle is ~4 before its
 * end. Outside m68k_execute (blitter, bookkeeping) it is the slice edge. */
/* Word writes the running instruction has made so far (stbox_bus_w8/w16
 * count, stbox_pc_hook clears). */
static unsigned g_ins_wr;
/* set while stbox_bus_w32 writes a long's first word */
static int g_w32_first;

/* Cycles from the running instruction's start to where the write being
 * made lands. Most instructions write at their end: the last bus cycle,
 * end - 4. MOVEM register-to-memory writes one word per bus cycle after
 * its fetches, and Musashi charges the per-register cycles only after the
 * loop, so m68k_cycles_to_instr_end() is the fetch part alone there:
 * word k lands at fetch + 4k. Without it every colour of a MOVEM to the
 * palette landed at once, at the instruction's start - Spectrum-512 and
 * Photochrome pictures (P. Putnik's loader) drawn in smeared bands.
 * A long write's two words likewise take the instruction's last two bus
 * cycles: the first word lands at end - 8 (MOVE.L (SP)+,(A0)+ to the
 * palette: even colours were 4 pixels late, a column of wrong pixels). */
static inline int ins_write_cyc(void)
{
    int c = m68k_cycles_to_instr_end() - 4;
    const unsigned ir = m68k_get_reg(NULL, M68K_REG_IR);
    if (((ir & 0xFF80) == 0x4880 || (ir & 0xFF80) == 0x48C0) && (ir & 0x38))
        c += 4 * (int)(g_ins_wr + 1);           /* MOVEM regs -> <ea> */
    else if (g_w32_first)
        c -= 4;            /* a long's first word: the bus cycle before */
    return c >> g_cpu_shift;          /* CPU clocks -> bus cycles       */
}

static inline uint32_t beam_now(void)
{
    if (!g_in_exec)
        return g_frame_cyc;
    int c = ins_write_cyc();
    return g_frame_cyc + (uint32_t)(c > 0 ? c : 0);
}

static void vev_push(uint8_t kind, uint8_t i, uint16_t v)
{
    if (g_vev_w - g_vev_r >= VEV_N) { g_vev_drop++; return; }
    vev_t *e = &g_vev[g_vev_w & (VEV_N - 1)];
    e->c = beam_now(); e->k = kind; e->i = i; e->v = v;
    g_vev_w++;
    if (kind == VK_SYNC || kind == VK_REZ || kind == VK_HS)
        g_tb_cache_ok = 0;
    /* the line length is latched at cycle 54: a rate write before it, on
     * the line in progress, changes where this line ends */
    if ((kind == VK_SYNC || kind == VK_REZ) && e->c >= g_line_start &&
        e->c - g_line_start < 54) {
        video_relatch_len();
    }
}

static inline int vfreq(uint8_t sync, uint8_t rez)
{
    if (rez & 2) return 71;
    return (sync & 2) ? 50 : 60;
}
static inline uint16_t vlen(int f)   { return f == 71 ? 224 : f == 60 ? 508 : 512; }

/* sync/rez changes within a line: cycle (snapped to the 4-cycle bus
 * grid), rate and resolution from then on */
typedef struct { uint16_t c; uint8_t f, rez; } vch_t;
#define VCH_MAX 64

static inline int f_at(const vch_t *ch, int n, int f0, int c)
{
    int f = f0;
    for (int i = 0; i < n && ch[i].c <= c; i++) f = ch[i].f;
    return f;
}
static inline int rez_at(const vch_t *ch, int n, int r0, int c)
{
    int r = r0;
    for (int i = 0; i < n && ch[i].c <= c; i++) r = ch[i].rez;
    return r;
}

typedef struct {
    int16_t  fstart, pstart;
    uint16_t bytes;                     /* 0 = no DE on this line         */
    uint8_t  rez, extra, left_full;     /* left_full: next line left off  */
} vline_t;

/* Hatari's STF horizontal table (video.c, wakestate 1), as the HDMI
 * mirror has it (shifter_mirror.c glue_frame). left_off_in = the previous
 * line removed its right border to the end (no left border here). */
static void hdecide(const vch_t *ch, int n, int f0, int r0, int len,
                    int left_off_in, int hs, vline_t *o)
{
    memset(o, 0, sizeof *o);
    if (f0 == 71 && n == 0) {           /* a 71 Hz (mono) line            */
        o->fstart = o->pstart = 4; o->bytes = 80; o->rez = 2;
        return;
    }
    int left_off = f_at(ch, n, f0, 4) == 71 || left_off_in;
    int no_de = 0, start, bytes = 0;
    if (left_off && f_at(ch, n, f0, 56) == 71 && f_at(ch, n, f0, 164) == 71) {
        no_de = 1; start = 4;
    } else {
        if (!left_off) {
            if (f_at(ch, n, f0, 28) == 71)      no_de = 1;
            else if (f_at(ch, n, f0, 56) == 71) no_de = 1;
        }
        if (left_off)                           start = 4;
        else if (f_at(ch, n, f0, 52) == 60)     start = 52;
        else if (f_at(ch, n, f0, 56) == 50)     start = 56;
        else                                    { start = 56; no_de = 1; }
    }
    if (!no_de) {
        bytes = 160;
        if (left_off)          bytes += 26;
        else if (start == 52)  bytes += 2;
        if (f_at(ch, n, f0, 164) == 71)
            bytes -= 106;
        else if (f_at(ch, n, f0, 372) == 60)
            bytes -= 2;
        else if (f_at(ch, n, f0, 376) == 50)
            ;                                   /* a normal end           */
        else {
            bytes += 44;                        /* right border off       */
            if (f_at(ch, n, f0, 376) == 71 || f_at(ch, n, f0, len - 50) == 71) {
                bytes += 22;
                o->left_full = 1;
            }
        }
    }
    o->fstart = (int16_t)start;
    o->pstart = (int16_t)(left_off ? 0 : start);
    /* after a left-border hi/lo switch the Shifter is back in low/medium
     * by cycle 16 (Hatari LINE_LEFT_STAB_LOW) */
    o->rez = (uint8_t)rez_at(ch, n, r0, left_off ? 16 : start);
    if (o->rez > 1)
        no_de = 1;                              /* hi-res fetch in colour */
    if (!no_de) {
        o->bytes = (uint16_t)bytes;
        if (hs) o->extra = o->rez == 0 ? 8 : 4;
    }
}

/* Collect the sync/rez changes of the current line made up to frame cycle
 * `upto` (exclusive) from the ring, without consuming them. */
static int line_changes(uint32_t upto, vch_t *ch, uint8_t *sync, uint8_t *rez)
{
    int n = 0;
    for (uint32_t j = g_vev_r; j != g_vev_w; j++) {
        const vev_t *e = &g_vev[j & (VEV_N - 1)];
        if (e->c >= upto) break;
        if (e->k == VK_SYNC) *sync = (uint8_t)e->v;
        else if (e->k == VK_REZ) *rez = (uint8_t)e->v;
        else continue;
        if (n < VCH_MAX) {
            uint32_t c = e->c - g_line_start;
            ch[n].c = (uint16_t)(((c + 2) / 4) * 4);
            ch[n].f = (uint8_t)vfreq(*sync, *rez);
            ch[n].rez = *rez & 3;
            n++;
        }
    }
    return n;
}

/* The current line as decided by the writes made so far (later cycles
 * assume the registers stay as they are now). */
static void line_peek(vline_t *o)
{
    vch_t ch[VCH_MAX];
    uint8_t sy = g_ls_sync, rz = g_ls_rez;
    int n = line_changes(0xFFFFFFFFu, ch, &sy, &rz);
    hdecide(ch, n, vfreq(g_ls_sync, g_ls_rez), g_ls_rez & 3, g_line_len,
            g_next_left_off, g_ste ? (g_ls_hs & 15) : 0, o);
}

static void video_relatch_len(void)
{
    vch_t ch[VCH_MAX];
    uint8_t sy = g_ls_sync, rz = g_ls_rez;
    int n = line_changes(g_line_start + 54, ch, &sy, &rz);
    g_line_len = vlen(f_at(ch, n, vfreq(g_ls_sync, g_ls_rez), 54));
    g_next_line_cyc = g_line_start + g_line_len;
}

static uint32_t video_counter_now(void)
{
    if (!g_vde)
        return g_vcnt;
    vline_t l;
    line_peek(&l);
    if (!l.bytes)
        return g_vcnt;
    /* Hatari (video.c, Video_CalculateAddress): "We need to subtract '8'
     * for correct video address calculation" - the counter a read sees is
     * the one of 8 cycles before the read access. Without it the classic
     * beam lock (move.b (a0),d3 / beq / sub.b d3,d2 / lsl.b d2,d3) waits 8
     * cycles too little and every border switch after it lands 8 early:
     * the Turrican II (Replicants) trainer's 230-byte fullscreen became
     * 158-byte lines, the screen sheared into noise. */
    int32_t c = (int32_t)(beam_now() - g_line_start) - 8;
    if (c <= l.fstart)
        return g_vcnt;
    uint32_t off = (uint32_t)(c - l.fstart) / 2u;
    if (off > (uint32_t)(l.bytes + l.extra))
        off = l.bytes + l.extra;
    return g_vcnt + (off & ~1u);
}

/* frame cycle of this line's Timer B pulse, or ~0 if none is due */
static uint32_t tb_point(void)
{
    if (g_tb_done || !g_vde)
        return 0xFFFFFFFFu;
    if (g_tb_cache_ok)
        return g_tb_cache;
    g_tb_cache_ok = 1;
    g_tb_cache = 0xFFFFFFFFu;
    vline_t l;
    line_peek(&l);
    if (!l.bytes)
        return 0xFFFFFFFFu;
    /* Timer B counts DE edges on the MFP's input I3: AER bit 3 clear =
     * the falling edge, the end of the line's display (TOS); set = the
     * rising edge, its start (Hatari Video_TimerB_GetPos). No Second
     * Prize sets it; counted at the end, its sky raster ran ~320 cycles
     * late and its colour changes stepped into the next line's picture. */
    uint32_t p = (mfp.aer & 0x08)
               ? (uint32_t)l.fstart + TB_OFS
               : (uint32_t)(l.fstart + 2 * (l.bytes + l.extra)) + TB_OFS;
    if (p > g_line_len) p = g_line_len;
    return g_tb_cache = g_line_start + p;
}

/* when Timer B's interrupt can be taken: its event, plus the 4 cycles the
 * MFP's IRQ takes to reach the 68000 - an instruction that ends sooner is
 * followed by one more before the interrupt, as in Hatari */
static uint32_t tb_due(void)
{
    const uint32_t p = tb_point();
    if (p == 0xFFFFFFFFu) return p;
    const uint32_t end = g_line_start + g_line_len;
    return p + MFP_IRQ_DELAY < end ? p + MFP_IRQ_DELAY : end;
}

static void tb_check(void)
{
    if (g_frame_cyc >= tb_due()) {
        g_tb_done = 1;
        mfp_timerb_event();
    }
}

#ifdef STBOX_LINE_LOG
/* harness-only: what the GLUE decided for every line of the last frames */
stbox_linelog_t stbox_linelog[2][512];
volatile unsigned stbox_linelog_frame;          /* frame the [f&1] set is */
#endif

/* the line just finished: apply its writes, decide it, capture it */
static void line_end(void)
{
    const uint32_t end = g_line_start + g_line_len;
    const int f0 = vfreq(g_ls_sync, g_ls_rez), r0 = g_ls_rez & 3;
    const int len = g_line_len;
    vch_t ch[VCH_MAX];
    int n = 0;
    uint32_t pev[STBOX_CAP_PALEV];
    int npev = 0;
    uint16_t pal0[16];
    memcpy(pal0, g_ls_pal, sizeof pal0);
    const uint8_t hs0 = g_ls_hs, lw0 = g_ls_lw;
    /* STE video counter writes on this line, applied after it is
     * decided: one before or during the display changes where the rest
     * of the line is fetched from (the Shifter reads on from the counter
     * as written); one after it, the next line's start */
    uint32_t cw_c[8]; uint8_t cw_sh[8], cw_v[8]; int ncw = 0;

    while (g_vev_r != g_vev_w) {
        const vev_t *e = &g_vev[g_vev_r & (VEV_N - 1)];
        if (e->c >= end) break;
        const uint32_t c = e->c - g_line_start;
        switch (e->k) {
        case VK_SYNC: case VK_REZ:
            if (e->k == VK_SYNC) g_ls_sync = (uint8_t)e->v; else g_ls_rez = (uint8_t)e->v;
            if (n < VCH_MAX) {
                ch[n].c = (uint16_t)(((c + 2) / 4) * 4);
                ch[n].f = (uint8_t)vfreq(g_ls_sync, g_ls_rez);
                ch[n].rez = g_ls_rez & 3;
                n++;
            }
            break;
        case VK_PAL:
            g_ls_pal[e->i & 15] = e->v;
            if (npev < STBOX_CAP_PALEV)
                pev[npev++] = STBOX_PEV(c > 1023 ? 1023 : c, e->i, e->v);
            else                    /* overflow: lands at the line start */
                pal0[e->i & 15] = e->v;
            break;
        case VK_HS:  g_ls_hs = (uint8_t)e->v; break;
        case VK_LW:  g_ls_lw = (uint8_t)e->v; break;
        case VK_CNT:
            if (ncw < 8) {
                cw_c[ncw] = c; cw_sh[ncw] = (uint8_t)(16 - 8 * e->i);
                cw_v[ncw] = (uint8_t)e->v; ncw++;
            }
            break;
        }
        g_vev_r++;
    }

    vline_t l;
    const int left_in = g_next_left_off;
    hdecide(ch, n, f0, r0, len, g_next_left_off, g_ste ? (hs0 & 15) : 0, &l);
    g_next_left_off = l.left_full && l.bytes;
#ifdef STBOX_LINE_LOG
    if (g_line < 512) {
        stbox_linelog_t *lg = &stbox_linelog[stbox_shared.frame & 1][g_line];
        lg->vde = g_vde; lg->len = (uint16_t)len; lg->f0 = (uint8_t)f0; lg->r0 = (uint8_t)r0;
        lg->left_in = (uint8_t)left_in; lg->fstart = l.fstart; lg->pstart = l.pstart;
        lg->bytes = l.bytes; lg->rez = l.rez; lg->extra = l.extra; lg->vcnt = g_vcnt;
        lg->npev = (uint8_t)npev; lg->nch = (uint8_t)(n > 8 ? 8 : n);
        for (int i = 0; i < lg->nch; i++) { lg->ch_c[i] = ch[i].c; lg->ch_f[i] = ch[i].f; lg->ch_r[i] = ch[i].rez; }
        stbox_linelog_frame = stbox_shared.frame;
    }
#else
    (void)left_in;
#endif

    /* where each part of the line is fetched from: seg_b[k] is the first
     * byte of part k, seg_a[k] the counter value byte 0 would have had
     * (byte p of part k comes from seg_a[k] + p). The display fetches a
     * word every 4 cycles from l.fstart. */
    const uint32_t line_nb = (g_vde && l.bytes) ? (uint32_t)l.bytes + l.extra : 0u;
    uint32_t seg_b[9], seg_a[9]; int nseg = 1;
    seg_b[0] = 0; seg_a[0] = g_vcnt;
    int cw_late = 0;                    /* first write past the display */
    if (line_nb) {
        const uint32_t de_end = (uint32_t)l.fstart + 2u * line_nb;
        for (; cw_late < ncw && cw_c[cw_late] < de_end; cw_late++) {
            const uint32_t c = cw_c[cw_late];
            const uint32_t b = c <= (uint32_t)l.fstart ? 0u
                             : ((c - (uint32_t)l.fstart) / 4u) * 2u;
            uint32_t now = seg_a[nseg - 1] + b;          /* the counter */
            now = (now & ~(0xFFu << cw_sh[cw_late])) | ((uint32_t)cw_v[cw_late] << cw_sh[cw_late]);
            if (seg_b[nseg - 1] == b) seg_a[nseg - 1] = now - b;
            else if (nseg < 9) { seg_b[nseg] = b; seg_a[nseg] = now - b; nseg++; }
        }
    }

    if (stbox_metal_line && g_vde && l.bytes) {
        /* g_total_cyc is where g_frame_cyc is; the line began g_line_start */
        const uint64_t abs_line = g_total_cyc - (uint64_t)(g_frame_cyc - g_line_start);
        stbox_metal_line(abs_line, g_line, l.fstart, l.bytes, g_vcnt);
    }

    if (g_vde) {
        stbox_cap_t *cp = &stbox_cap[g_cap_w];
        if (cp->rows < STBOX_CAP_ROWS && stbox_shared.ram && stbox_shared.ram_size) {
            const unsigned row = cp->rows++;
            stbox_cap_line_t *cl = &cp->ln[row];
            if (row == 0) {
                cp->first_line = (uint16_t)g_line;
                cp->res = (uint8_t)l.rez;
                cp->hscroll = l.extra ? (uint8_t)(hs0 & 15) : 0;
            }
            cl->pstart = l.pstart;
            cl->bytes = l.bytes;
            cl->extra = l.extra;
            cl->rez = l.rez;
            cl->hs = l.extra ? (uint8_t)(hs0 & 15) : 0;
            cl->npev = (uint8_t)npev;
            if (l.rez == 1 && l.bytes) g_cap_rows_any_med = 1;
            memcpy(cp->pal[row], pal0, sizeof pal0);
            memcpy(cp->pev[row], pev, (size_t)npev * sizeof pev[0]);
            uint32_t nb = (uint32_t)l.bytes + l.extra;
            if (nb > STBOX_CAP_PITCH) nb = STBOX_CAP_PITCH;
            if (nb) {
                const uint32_t mask = stbox_shared.ram_size - 1u;   /* pow2 */
                uint8_t *d = cp->pix + (size_t)row * STBOX_CAP_PITCH;
                for (int k = 0; k < nseg; k++) {
                    const uint32_t b0 = seg_b[k] < nb ? seg_b[k] : nb;
                    const uint32_t b1 = k + 1 < nseg ? (seg_b[k + 1] < nb ? seg_b[k + 1] : nb) : nb;
                    const uint32_t addr = (seg_a[k] + b0) & mask;
                    if (addr + (b1 - b0) <= stbox_shared.ram_size)
                        memcpy(d + b0, stbox_shared.ram + addr, b1 - b0);
                    else
                        for (uint32_t i = 0; i < b1 - b0; i++)
                            d[b0 + i] = stbox_shared.ram[(addr + i) & mask];
                }
            }
        }
        if (l.bytes) {
            if (!g_tb_done) { g_tb_done = 1; mfp_timerb_event(); }  /* late */
            g_vcnt = seg_a[nseg - 1] + (uint32_t)l.bytes + l.extra + (g_ste ? 2u * lw0 : 0u);
        }
    }
    /* writes past the display (or on a line with none) set the counter
     * the next line starts from */
    for (int k = cw_late; k < ncw; k++)
        g_vcnt = (g_vcnt & ~(0xFFu << cw_sh[k])) | ((uint32_t)cw_v[k] << cw_sh[k]);

    /* vertical DE for the next line, decided at cycle 502 */
    const int vpos = len >= 503 ? 502 : len - 10;
    const int fv = f_at(ch, n, f0, vpos);
    const unsigned L = g_line;
    if (g_frame_lines == 501) {                         /* mono frame     */
        if (!g_vde) { if (L == 50) g_vde = 1; }
        else if (L == 450) g_vde = 0;
    } else {
        const unsigned nobot = g_frame_lines == 313 ? 310 : 263;
        if (!g_vde) {
            if (L == 33 && (fv == 60 || fv == 71)) g_vde = 1;
            else if (L == 62 && fv == 50)          g_vde = 1;
        } else if ((L == 233 && fv == 60) || (L == 262 && fv == 50) ||
                   L + 1 == nobot)
            g_vde = 0;
    }
}

/* a new line starts at g_line_start: latch its registers and length */
static void line_begin(void)
{
    g_tb_done = 0;
    g_tb_cache_ok = 0;
    if (g_line == (unsigned)g_frame_lines - 3u)       /* counter restart  */
        g_vcnt = g_vid_base;
    video_relatch_len();
}

/* frame start (line 0): publish the finished capture, reload the counter */
static void frame_begin(int publish)
{
    if (publish) {
        stbox_cap_t *cp = &stbox_cap[g_cap_w];
        cp->mono = g_frame_lines == 501;
        cp->any_med = g_cap_rows_any_med;
        stbox_shared.vis_lines = cp->rows;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        stbox_shared.cap_idx = g_cap_w;
        g_cap_w = (g_cap_w + 1u) % STBOX_CAP_BUFS;
    }
    stbox_cap[g_cap_w].rows = 0;
    g_cap_rows_any_med = 0;
    g_vbl_done = 0;                    /* VBL + frame height at cycle 64 */
    g_disp_base = g_vid_base;
    g_vde = 0;
    g_next_left_off = 0;
}

static void video_reset(void)
{
    g_vev_r = g_vev_w = 0;
    g_line = 0; g_line_start = 0; g_frame_cyc = 0;
    g_ls_sync = g_sync; g_ls_rez = g_res; g_ls_hs = 0; g_ls_lw = 0;
    memcpy(g_ls_pal, g_pal, sizeof g_ls_pal);
    for (unsigned i = 0; i < STBOX_CAP_BUFS; i++) stbox_cap[i].rows = 0;
    g_frame_lines = (g_res & 2) ? 501 : (g_sync & 2) ? 313 : 263;
    g_vcnt = g_vid_base;
    frame_begin(0);
    line_begin();
}

/* After a slice: lines that ended, Timer B, HBL/VBL. */
static void vbl_check(void)
{
    if (!g_vbl_done && g_line == 0 && g_frame_cyc >= VBL_CYC) {
        g_vbl_done = 1;
        g_frame_lines = (g_res & 2) ? 501 : (g_sync & 2) ? 313 : 263;
        g_vbl_pending = 1;
        update_irq();
    }
}

static void video_advance(void)
{
    vbl_check();
    tb_check();
    while (g_frame_cyc >= g_next_line_cyc) {
        line_end();
        const uint32_t next = g_line_start + g_line_len;
        g_line++;
        if (g_line >= g_frame_lines) {
            /* rebase the frame clock and any writes already made in the
             * new frame (an instruction can overshoot the boundary) */
            g_frame_cyc -= next;
            for (uint32_t j = g_vev_r; j != g_vev_w; j++)
                g_vev[j & (VEV_N - 1)].c -= next;
            g_line = 0;
            g_line_start = 0;
            frame_begin(1);
            stbox_shared.frame++;
        } else {
            g_line_start = next;
            g_hbl_pending = 1;
        }
        update_irq();
        line_begin();
        vbl_check();
        tb_check();
    }
}

/* Guest cycles until the next MFP timer underflow that can interrupt, so
 * the slice ends there (MFP clock 2.4576 MHz in 32.32 against the CPU). */
static uint32_t mfp_cycles_to_next(void)
{
    uint32_t best = 0xFFFFFFFFu;
    struct { uint8_t cr, cnt; uint32_t acc; int ch; } t[4] = {
        { mfp.tacr & 7, mfp.tamain, mfp.ta_acc, MFP_CH_TIMER_A },
        { (mfp.tbcr & 0x08) ? 0 : (mfp.tbcr & 7), mfp.tbmain, mfp.tb_acc, MFP_CH_TIMER_B },
        { (mfp.tcdcr >> 4) & 7, mfp.tcmain, mfp.tc_acc, MFP_CH_TIMER_C },
        { mfp.tcdcr & 7, mfp.tdmain, mfp.td_acc, MFP_CH_TIMER_D },
    };
    if (mfp.tacr & 0x08) t[0].cr = 0;               /* event / pulse modes */
    for (int i = 0; i < 4; i++) {
        const uint16_t pre = mfp_presc[t[i].cr];
        if (!pre) continue;
        const int c = t[i].ch;
        const uint8_t ie = c >= 8 ? (mfp.iera & (1u << (c - 8))) : (mfp.ierb & (1u << c));
        if (!ie) continue;
        const uint32_t cnt = t[i].cnt ? t[i].cnt : 256u;
        const uint64_t ticks = (uint64_t)(cnt - 1) * pre + (pre - (t[i].acc % pre));
        const uint64_t fp = (ticks << 32) - (g_mfp_fp & 0xFFFFFFFFu);
        const uint64_t cyc = (fp + MFP_FP_STEP - 1) / MFP_FP_STEP;
        if (cyc < best) best = cyc > 0xFFFFFFF0u ? 0xFFFFFFF0u : (uint32_t)cyc;
    }
    return best;
}

/* ================================================================== */
/* Musashi bus interface (renamed via m68kconf.h)                     */
/*                                                                    */
/* DOUBLE BUS FAULT = HALT, like the silicon. A guest faulting with a */
/* garbage supervisor stack makes the exception-frame pushes fault    */
/* too; recursing through m68k_pulse_bus_error() overflows the HOST   */
/* stack (field backtrace: 50+ frames of hw_read -> pulse -> hw_read  */
/* on the ipl thread). The real 68000 halts on a fault-within-fault;  */
/* so do we: freeze the box, frozen frame on screen, until reset.     */
/* ================================================================== */
/* last-N program counters, filled by the Musashi instruction hook
 * (see m68kconf.h) - dumped with the halt report so a crash names the
 * road it took, not just the wall it hit */
uint32_t stbox_pc_ring[STBOX_PC_RING];
volatile unsigned stbox_pc_ring_idx;
/* ST BUS SLOTS. The GLUE/MMU give the 68000 the bus on a 4-cycle grid, so
 * on an ST every instruction takes a multiple of 4 cycles (exg 6 -> 8,
 * dbra 10 -> 12, lsl #n 6+2n rounded up). Musashi charges the bare 68000
 * counts; code timed on a real ST then runs ahead of the beam and lands
 * its sync/palette writes early - which the beam-exact video model would
 * faithfully show. The hook runs before each instruction: pad the one
 * that just finished up to the grid. g_hook_last = cycles into this
 * timeslice at the last boundary (reset by the slice, which pads the
 * slice's last instruction itself). PISTORM_STBOX_WAIT4=0 turns it off. */
static int      g_wait4 = -1;         /* -1 unread, 0 off, 1 on */
static int      g_hook_last;
extern int  m68k_cycles_run(void);
extern void m68k_use_cycles(int n);
static int wait4_on(void)
{
    if (g_wait4 < 0) { const char *e = getenv("PISTORM_STBOX_WAIT4"); g_wait4 = !(e && *e == '0'); }
    return g_wait4;
}
static int g_berr_nest;              /* inside bus-error processing    */

/* guest-reboot catch (stbox.h): the ROM's reset PC, set by core setup;
 * g_cold_fresh marks the one legitimate arrival, right after a cold reset */
static uint32_t g_reset_pc;
static int      g_cold_fresh;
static volatile int g_reboot_rep;    /* 2 = taken, not yet reported     */
stbox_reboot_info_t stbox_reboot_info;
static void reboot_snapshot(void);

void stbox_pc_hook(unsigned int pc)
{
    if (pc == g_reset_pc) {
        if (g_cold_fresh)
            g_cold_fresh = 0;
        else if (!g_reboot_rep)
            reboot_snapshot();
    }
    stbox_pc_ring[stbox_pc_ring_idx++ & (STBOX_PC_RING - 1)] = pc;
    g_ins_wr = 0;
    /* An instruction is starting, so the last bus error's exception
     * processing (the frame pushes) is over: a fault from here on is a
     * new one, not a fault within a fault. Musashi leaves
     * m68k_pulse_bus_error() by longjmp, so stbox_buserr() never gets to
     * clear this itself; left set until the next slice, a SECOND probe
     * fault in the same slice - EmuTOS's hardware detection reads $FF8C80
     * (SCC) and then $FF8E09 (SCU) under its own bus-error handler, which
     * returns without RTE - was taken for a double bus fault and halted
     * the box. */
    g_berr_nest = 0;
    if (g_wait4 > 0) {
        int run = m68k_cycles_run();
        int pad = (g_hook_last - run) & 3;
        if (pad) { m68k_use_cycles(pad); run += pad; }
        g_hook_last = run;
    }
}

/* the access watch (m68kconf.h M68K_ACCESS_WATCH): addresses with bits
 * 24-31 set, the TOS fast-RAM variables, and every bus error ('B') -
 * kept in a ring for the host to print (stboxmetal's reporter) */
stbox_accw_t stbox_accw_ring[STBOX_ACCW_RING];
volatile unsigned stbox_accw_n;
int stbox_accw_on;                   /* off unless the host turns it on */
static uint32_t accw_rd32(uint32_t a)            /* guest RAM, no side effects */
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int ok; const uint32_t m = ram_map((a + (uint32_t)i) & 0xFFFFFF, &ok);
        v = (v << 8) | (ok == 1 ? g_ram[m] : 0);
    }
    return v;
}
/* a polling loop that changes value each time (a timer read) is one PC:
 * past this many entries a PC is only counted - every other code site
 * still gets its lines */
#define ACCW_PER_PC 24
static uint32_t accw_pc_key[4096];
static uint16_t accw_pc_cnt[4096];
static int accw_pc_full(uint32_t pc)
{
    unsigned h = (pc * 2654435761u) >> 20;
    for (int i = 0; i < 4096; i++, h = (h + 1) & 4095) {
        if (accw_pc_key[h] == pc + 1) return ++accw_pc_cnt[h] > ACCW_PER_PC;
        if (!accw_pc_key[h]) { accw_pc_key[h] = pc + 1; accw_pc_cnt[h] = 1; return 0; }
    }
    return 0;
}
volatile unsigned stbox_accw_total;          /* every entry, kept or not */
/* at the first Maddalt: the 1024 instructions before it, the registers,
 * and a copy of the RAM that code sits in (the program may be gone by the
 * time the host disassembles it) */
stbox_snap_t stbox_snap;
static void accw_snapshot(void)
{
    stbox_snap_t *z = &stbox_snap;
    const unsigned idx = stbox_pc_ring_idx;
    uint32_t lo = 0xFFFFFFFF, hi = 0;
    for (int i = 0; i < STBOX_SNAP_PCS; i++) {
        const uint32_t p = stbox_pc_ring[(idx - STBOX_SNAP_PCS + i) & (STBOX_PC_RING - 1)] & 0xFFFFFF;
        z->pcs[i] = p;
        if (p < g_ram_size) { if (p < lo) lo = p; if (p > hi) hi = p; }
    }
    for (int i = 0; i < 8; i++) {
        z->d[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + i));
        z->a[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + i));
    }
    z->sr = m68k_get_reg(NULL, M68K_REG_SR);
    z->usp = m68k_get_reg(NULL, M68K_REG_USP);
    z->frame = stbox_shared.frame;
    z->len = 0;
    if (hi >= lo) {
        uint32_t end = hi + 32 < g_ram_size ? hi + 32 : g_ram_size;
        if (end - lo > sizeof z->ram) lo = end - (uint32_t)sizeof z->ram;
        z->base = lo; z->len = end - lo;
        memcpy(z->ram, g_ram + lo, z->len);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    z->taken = 1;
}
void stbox_accw_log(int kind, unsigned int addr, int size, unsigned int val)
{
    if (!stbox_accw_on) return;
    const uint32_t pc = m68k_get_reg(NULL, M68K_REG_PPC);
    /* the trap #1 vector read: a GEMDOS call. Only Maddalt ($14) is kept,
     * as kind 'T' (address = its start, value = its size): who adds alt
     * RAM, from where. The 68000 has stacked SR and PC on the SSP; the
     * arguments are on the caller's stack (SSP+6 if it was in supervisor
     * mode, else the USP). */
    if (addr == 0x84 && kind == 'r') {
        const uint32_t ssp = m68k_get_reg(NULL, M68K_REG_ISP) & 0xFFFFFF;
        const uint32_t sr = accw_rd32(ssp) >> 16;
        const uint32_t args = (sr & 0x2000) ? ssp + 6 : (m68k_get_reg(NULL, M68K_REG_USP) & 0xFFFFFF);
        if ((accw_rd32(args) >> 16) != 0x14) return;
        kind = 'T'; addr = accw_rd32(args + 2); val = accw_rd32(args + 6); size = 4;
        if (!stbox_snap.taken) accw_snapshot();
    }
    stbox_accw_total++;
    const unsigned n = stbox_accw_n;               /* entries kept */
    /* the same access again (a polling loop): counted on the entry */
    if (n) {
        stbox_accw_t *p = &stbox_accw_ring[n - 1];
        if (p->pc == pc && p->addr == addr && p->val == val &&
            p->size == (uint8_t)size && p->kind == (char)kind) { p->rep++; return; }
    }
    if (kind != 'B' && kind != 'T' && accw_pc_full(pc)) return;   /* counted only */
    /* the FIRST entries are kept, not the latest: a memory probe's start
     * shows how it works, and a long one would push it out */
    if (n >= STBOX_ACCW_RING) return;
    stbox_accw_t *e = &stbox_accw_ring[n];
    e->pc = pc;
    e->addr = addr; e->val = val; e->size = (uint8_t)size; e->kind = (char)kind;
    e->frame = stbox_shared.frame; e->rep = 1;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    stbox_accw_n = n + 1;
}

static volatile int g_halted;        /* 0 run, 1 halted, 2 unreported  */
stbox_halt_info_t stbox_halt_info;   /* forensics for the halt report  */

static void stbox_buserr(uint32_t addr)
{
    if (g_halted) return;
    if (g_berr_nest) {               /* fault during fault: halt      */
        stbox_halt_info.fault2 = addr;
        stbox_halt_info.pc  = m68k_get_reg(NULL, M68K_REG_PC);
        stbox_halt_info.ppc = m68k_get_reg(NULL, M68K_REG_PPC);
        stbox_halt_info.sr  = m68k_get_reg(NULL, M68K_REG_SR);
        stbox_halt_info.sp  = m68k_get_reg(NULL, M68K_REG_SP);
        g_halted = 2;                /* render thread reports it once */
        return;
    }
    stbox_accw_log('B', addr, 0, 0);
    stbox_halt_info.fault1 = addr;   /* the fault that started it all */
    g_berr_nest = 1;
    m68k_pulse_bus_error();
    g_berr_nest = 0;                 /* only reached if no longjmp    */
}
/* every site below has the (masked) address in a local named 'a' */
#define m68k_pulse_bus_error() stbox_buserr(a)

/* ================================================================== */
/* hardware page dispatch                                             */
/* ================================================================== */
/* Decode granularity: on a real ST the GLUE DTACKs whole register BLOCKS;
 * unimplemented addresses inside a decoded block are silent no-ops that
 * read back 0 - TOS 2.06's STE detection depends on it (it pokes $FF820D
 * with the vector table deliberately trashed, then reads it back). Bus
 * errors are only for entirely absent blocks: blitter on a pre-blitter
 * ST, STE DMA sound, and everything undecoded. */
static int hw_decoded(uint32_t a)
{
    if (a >= 0xFF8000 && a <= 0xFF800F) return 1;   /* MMU config      */
    if (a >= 0xFF8200 && a <= 0xFF827F) return 1;   /* GLUE/Shifter    */
    if (a >= 0xFF8600 && a <= 0xFF860F) return 1;   /* DMA/FDC         */
    if (a >= 0xFF8800 && a <= 0xFF88FF) return 1;   /* PSG (mirrors)   */
    if (a >= 0xFFFA00 && a <= 0xFFFA3F) return 1;   /* MFP             */
    if (a >= 0xFFFC00 && a <= 0xFFFC07) return 1;   /* ACIAs           */
    if (a >= 0xFF8A00 && a <= 0xFF8A3F) return blit_on();         /* BLiTTER */
    if (g_ste) {
        if (a >= 0xFF8900 && a <= 0xFF893F) return !ste_nodma();  /* DMA snd */
        if (a >= 0xFF9200 && a <= 0xFF923F) return 1;             /* joypads */
    }
    return 0;
}

static uint32_t hw_read(uint32_t a, int size);
static void     hw_write(uint32_t a, uint32_t v, int size);
static uint16_t mw_data_read(void);           /* STE microwire, below */
static uint16_t mw_mask_read(void);

static inline void mfp_wait(void) { if (g_in_exec) m68k_use_cycles(MFP_WAIT << g_cpu_shift); }
static uint8_t mfp_read(uint32_t a)
{
    switch (a & 0x3F) {
        case 0x01: {
                   if (g_racsi || g_rfdc_busy || g_rfdc_irq) disk_irq_poll();  /* a real device's IRQ */
                   uint8_t v = (uint8_t)((mfp.gpip & ~mfp.ddr) | 0x80); /* GPIP7=1: color */
                   /* STE: GPIP7 is the monitor detect XOR "DMA sound
                    * active". TOS and EmuTOS undo it with $FF8901's play
                    * bit when they poll for a monitor change in the VBL;
                    * a constant 1 there while a MOD plays reads as a
                    * mono monitor, and EmuTOS switches to high res and
                    * jumps through swv_vec - a reboot (Paula on Play). */
                   if (g_ste && (dma.ctrl & 1))
                       v ^= 0x80;
                   return v;
                   }
        case 0x03: return mfp.aer;   case 0x05: return mfp.ddr;
        case 0x07: return mfp.iera;  case 0x09: return mfp.ierb;
        case 0x0B: return mfp.ipra;  case 0x0D: return mfp.iprb;
        case 0x0F: return mfp.isra;  case 0x11: return mfp.isrb;
        case 0x13: return mfp.imra;  case 0x15: return mfp.imrb;
        case 0x17: return mfp.vr;
        case 0x19: return mfp.tacr;  case 0x1B: return mfp.tbcr;
        case 0x1D: return mfp.tcdcr;
        case 0x1F: return mfp.tamain; case 0x21: return mfp.tbmain;
        case 0x23: return mfp.tcmain; case 0x25: return mfp.tdmain;
        case 0x27: return mfp.scr;   case 0x29: return mfp.ucr;
        case 0x2B: return mfp.rsr;   case 0x2D: return mfp.tsr | 0x80;
        case 0x2F: return mfp.udr;
        default:   return 0;
    }
}

static void mfp_write(uint32_t a, uint8_t v)
{
    switch (a & 0x3F) {
        case 0x01: mfp.gpip = v; break;
        case 0x03: mfp.aer  = v; g_tb_cache_ok = 0; break;   /* Timer B's edge */
        case 0x05: mfp.ddr  = v; break;
        case 0x07: mfp.iera = v; mfp.ipra &= v; break;
        case 0x09: {
            /* ch6 (ACIA) switched ON while the ACIA already holds an
             * unread byte and no ch6 interrupt is pending. Field case:
             * the previous program disabled ch6 with the byte's interrupt
             * pending (a 68901 drops it), the byte stayed unread, and the
             * ACIA line - held low until RDR is read - never made another
             * edge, so the next program's keyboard was dead for good
             * (IERB=40 IPRB=00, RDRF set, 146 bytes queued behind it).
             * Re-raise it here. Edge-exact 68901 behaviour would not, but
             * nothing else in this model can ever recover that state,
             * and a real IKBD, far slower than this one, rarely puts a
             * byte into that window in the first place. */
            uint8_t on = (uint8_t)(v & ~mfp.ierb);
            if ((mfp.iprb & ~v) & (1u << MFP_CH_ACIA)) {
                static int shown;
                if (dbg_on() && shown++ < 8)
                    fprintf(stderr, "[STBOX] guest disabled MFP ch6 with its "
                            "interrupt pending (IERB %02X->%02X) at pc=%06X\n",
                            mfp.ierb, v,
                            (unsigned)m68k_get_reg(NULL, M68K_REG_PPC));
            }
            if (((mfp.ierb ^ v) & 0x80) && stbox_fdd_irq_trace)
                stbox_fdd_irq_trace("IERB write", v, mfp.ierb, mfp.imrb, mfp.iprb, mfp.isrb,
                                    m68k_get_reg(NULL, M68K_REG_PPC));
            mfp.ierb = v; mfp.iprb &= v;
            if ((on & (1u << MFP_CH_ACIA)) && (acia.sr & 0x01)) {
                static int shown2;
                if (dbg_on() && shown2++ < 8)
                    fprintf(stderr, "[STBOX] ch6 enabled with an ACIA byte "
                            "waiting - interrupt re-raised (pc=%06X)\n",
                            (unsigned)m68k_get_reg(NULL, M68K_REG_PPC));
                mfp_raise(MFP_CH_ACIA);
            }
            break;
        }
        case 0x0B: mfp.ipra &= v; break;          /* write 0 to clear */
        case 0x0D: mfp.iprb &= v; break;
        case 0x0F: mfp.isra &= v; break;
        case 0x11: mfp.isrb &= v; break;
        case 0x13: mfp.imra = v; break;
        case 0x15:
            if (((mfp.imrb ^ v) & 0x80) && stbox_fdd_irq_trace)
                stbox_fdd_irq_trace("IMRB write", v, mfp.ierb, mfp.imrb, mfp.iprb, mfp.isrb,
                                    m68k_get_reg(NULL, M68K_REG_PPC));
            mfp.imrb = v; break;
        case 0x17: mfp.vr   = v; break;
        /* The data register reaches the main counter only while the timer
         * is STOPPED (control 0) - or at a timeout. Event count mode (8)
         * is running: a write then only sets the next reload, and the
         * count in progress goes on (68901 data sheet; Hatari mfp.c,
         * "Timer is off, store to main counter" for TBCR == 0). The old
         * `!(ctrl & 7)` took event mode for stopped, so a Timer B chain
         * that writes the next count in each handler (Shadow of the Beast
         * II: VBL sets 4, the line-66 handler sets 24) restarted the
         * count at every write and every split came 4 lines late. A
         * control write never loads the counter: a stopped timer keeps
         * its count. */
        case 0x19: mfp.tacr = v & 0x0F; break;
        case 0x1B: mfp.tbcr = v & 0x0F; break;
        case 0x1D: mfp.tcdcr = v & 0x77; break;
        case 0x1F: mfp.tadr = v; if (!(mfp.tacr & 0x0F)) mfp.tamain = v; break;
        case 0x21: mfp.tbdr = v; if (!(mfp.tbcr & 0x0F)) mfp.tbmain = v; break;
        case 0x23: mfp.tcdr = v; if (!((mfp.tcdcr >> 4) & 7)) mfp.tcmain = v; break;
        case 0x25: mfp.tddr = v; if (!(mfp.tcdcr & 7)) mfp.tdmain = v; break;
        case 0x27: mfp.scr = v; break;
        case 0x29: mfp.ucr = v; break;
        case 0x2B: mfp.rsr = v; break;
        case 0x2D: mfp.tsr = v; break;
        case 0x2F: mfp.udr = v; break;
        default: break;
    }
    update_irq();
}

/* The GLUE/Shifter registers are bytes on the odd or even half of the
 * bus. A word access at an even address is two byte accesses: the high
 * byte to a, the low byte to a+1. 'move.w #$0007,$FF8200' sets the base
 * high byte ($FF8201 = $07); 'move.w #$0200,$FF8260' sets low res from the
 * HIGH byte. Only the palette ($FF8240-5F) is word wide. Field case: the
 * Turrican II title sets its screen base with word writes to $FF8200/02;
 * they were dropped, the title showed a stale buffer, every line a word
 * group out ("ANFRED TRENZ ... M"). */
static inline int glue_byte_reg(uint32_t a)
{
    return (a >= 0xFF8200 && a < 0xFF8240) || (a >= 0xFF8260 && a < 0xFF8280);
}

static uint32_t hw_read(uint32_t a, int size)
{
    if (dbg_on()) {
        stbox_dbg_last_hwr = a;
        stbox_dbg_last_hwr_pc = (uint32_t)m68k_get_reg(NULL, M68K_REG_PPC);
    }
    if (size == 2 && !(a & 1) && glue_byte_reg(a))         /* see hw_write */
        return (hw_read(a, 1) << 8) | (hw_read(a + 1, 1) & 0xFF);
    /* memory controller */
    if (a == 0xFF8001) return g_memcfg;

    /* Shifter/GLUE video */
    if (a == 0xFF8201) return (g_vid_base >> 16) & 0xFF;
    if (a == 0xFF8203) return (g_vid_base >> 8) & 0xFF;
    if (a >= 0xFF8205 && a <= 0xFF8209) {          /* video counter */
        /* where the Shifter is fetching at this instruction's bus cycle:
         * frozen at the base in the top border, advancing one word per 4
         * cycles through each line's display window (whatever border
         * tricks set it to), frozen in the bottom border (VIDEO below) */
        uint32_t vc = video_counter_now() & 0xFFFFFF;
        if (a == 0xFF8205) return (vc >> 16) & 0xFF;
        if (a == 0xFF8207) return (vc >> 8) & 0xFF;
        if (a == 0xFF8209) {
#ifdef STBOX_VREAD_LOG
            {   uint32_t fc = beam_now(), ls = g_line_start; unsigned ln = g_line;
                const uint32_t len = g_line_len ? g_line_len : 512u;
                while (fc >= ls + len) { ls += len; ln++; }
                printf("VR %u %02X line %u cyc %u pc %06X\n", stbox_shared.frame, vc & 0xFF, ln,
                       fc - ls, m68k_get_reg(NULL, M68K_REG_PPC)); }
#endif
            return vc & 0xFF;
        }
        return 0;                                  /* $FF8206/08: gaps */
    }
    if (a == 0xFF820A) return g_sync;
    if (a >= 0xFF8240 && a < 0xFF8260) {
        uint16_t w = g_pal[(a - 0xFF8240) >> 1];
        if (size == 2) return w;
        return (a & 1) ? (w & 0xFF) : (w >> 8);
    }
    if (a == 0xFF8260) return g_res;

    /* BLiTTER: an STE's, or a Mega ST's */
    if (blit_on() && a >= 0xFF8A00 && a <= 0xFF8A3F)
        return stbox_blit_reg_read(a, size);

    if (g_ste) {
        /* STE shifter */
        if (a == 0xFF820D) return g_vid_base & 0xFE;
        if (a == 0xFF820F) return g_linewidth;
        if (a == 0xFF8264 || a == 0xFF8265) return g_hscroll;

        /* DMA sound (byte registers on odd addresses; word reads give the
         * register in the low byte, 0 in the high, like the chip) */
        if (!ste_nodma() && a >= 0xFF8900 && a <= 0xFF893F) {
            if (size == 2 && (a & 1) == 0 && a != 0xFF8922 && a != 0xFF8924)
                return hw_read(a + 1, 1) & 0xFF;
            switch (a) {
                case 0xFF8901: return dma.ctrl & 0x03;
                case 0xFF8903: return (dma.start >> 16) & 0x3F;
                case 0xFF8905: return (dma.start >> 8) & 0xFF;
                case 0xFF8907: return dma.start & 0xFE;
                case 0xFF8909: return (dma.cur >> 16) & 0x3F;
                case 0xFF890B: return (dma.cur >> 8) & 0xFF;
                case 0xFF890D: return dma.cur & 0xFE;
                case 0xFF890F: return (dma.end >> 16) & 0x3F;
                case 0xFF8911: return (dma.end >> 8) & 0xFF;
                case 0xFF8913: return dma.end & 0xFE;
                case 0xFF8921: return dma.mode & 0x83;
                case 0xFF8922: { uint16_t d = mw_data_read(); return size == 2 ? d : (d >> 8); }
                case 0xFF8923: return mw_data_read() & 0xFF;
                case 0xFF8924: { uint16_t m = mw_mask_read(); return size == 2 ? m : (m >> 8); }
                case 0xFF8925: return mw_mask_read() & 0xFF;
                default: return 0;
            }
        }

        /* enhanced joystick ports, host pads merged in (active low).
         * $FF9200: low byte = fire buttons of the selected column (bit 1
         * pad A, bit 0 pad A PAUSE; bits 3/2 pad B), high byte = DIP
         * switches (none: $FF). $FF9202: high byte = directions of the
         * selected column (low nibble pad A, high nibble pad B), low
         * byte $FF. Column select = low byte last written to $FF9202,
         * bits 0-3 pad A, 4-7 pad B, bit 0/4 = stick + A + PAUSE,
         * 1/5 = B, 2/6 = C, 3/7 = OPTION (Jaguar pad, as Hatari joy.c). */
        if (a >= 0xFF9200 && a <= 0xFF9203) {
            uint32_t w = 0xFFFFFFFFu;             /* 9200.w : 9202.w */
            for (int p = 0; p < 2; p++) {         /* p: 0 = pad A (joy 1) */
                const int sel = (acia.pad_select >> (p * 4)) & 0x0F;
                const uint8_t jb = acia.pad[p ? 0 : 1], js = acia.joy[p ? 0 : 1];
                uint8_t btn = 0x03, dirs = 0x0F;
                if (sel != 0x0F) {
                    if (!(sel & 1)) {
                        dirs = (uint8_t)(~js & 0x0F);
                        if (jb & STPAD_A)     btn &= (uint8_t)~0x02;
                        if (jb & STPAD_PAUSE) btn &= (uint8_t)~0x01;
                    } else if (!(sel & 2)) { if (jb & STPAD_B)      btn &= (uint8_t)~0x02; }
                    else if (!(sel & 4))   { if (jb & STPAD_C)      btn &= (uint8_t)~0x02; }
                    else if (!(sel & 8))   { if (jb & STPAD_OPTION) btn &= (uint8_t)~0x02; }
                }
                w &= ~(uint32_t)(((0x03 ^ btn) << (16 + p * 2)) |
                                 ((0x0F ^ dirs) << (8 + p * 4)));
            }
            const int off = a & 3;
            if (size == 4) return w;
            if (size == 2) return (w >> (16 - off * 8)) & 0xFFFF;
            return (w >> (24 - off * 8)) & 0xFF;
        }
        if (a >= 0xFF9204 && a <= 0xFF923F) return 0;
    }

    /* DMA/FDC */
    if (a == 0xFF8604 && stbox_real_fdd && !(fdc.dma_mode & 0x18)) {
        /* the real WD1772 (the sector count is write-only on the real
         * chip: its reads stay the box's, below) */
        const uint32_t v = stbox_racsi->r(a, 2);
        if (((fdc.dma_mode >> 1) & 3) == 0) {
            /* its status: a DMA read's data is in RAM, and the read
             * releases INTRQ, the box's latch with it */
            if (g_racsi) racsi_sync();
            if (!(v & 0x01)) g_rfdc_busy = 0;
            g_rfdc_irq = 0;
            /* the read releases INTRQ: GPIP5 back high (as the emulated
             * FDC does), unless a hard disk holds it */
            g_disk_irq_prev = 0;
            mfp.gpip |= 0x20;
            disk_irq_poll();
        }
        return v;
    }
    if (a == 0xFF8604 && g_racsi && (fdc.dma_mode & 0x18)) {
        const uint32_t v = stbox_racsi->r(a, 2);   /* a real device's    */
        if (!(fdc.dma_mode & 0x10))                /* status: its data   */
            racsi_sync();                          /* is in RAM          */
        disk_irq_poll();
        return v;
    }
    if (a == 0xFF8604) {                           /* disk controller / count */
        if (fdc.dma_mode & 0x10)
            return (stbox_acsi && stbox_acsi->owns()) ? stbox_acsi->residual() : fdc.sector_count;
        if (fdc.dma_mode & 0x08) {                 /* HDC (ACSI) selected */
            if (stbox_acsi && stbox_acsi->owns()) {
                uint8_t st = stbox_acsi->status();
                disk_irq_poll();
                return st;
            }
            return 0xFF;                           /* nobody on the bus   */
        }
        racsi_end();                               /* the floppy's again  */
        switch ((fdc.dma_mode >> 1) & 3) {
            case 0: {
                /* status read releases INTRQ, like the real WD1772 */
                mfp.gpip |= 0x20;
                uint8_t st = fdc.status;
                if (fdc.pending) st |= 0x01;       /* busy while in flight */
                /* index pulse, 300 rpm, for loaders that count on it */
                if (fdc.cmd < 0x80 && diska.present &&
                    (g_total_cyc % REV_CYC) < 6000)
                    st |= 0x02;
                return st;
            }
            case 1: return fdc.track;
            case 2: return fdc.sector;
            default: return fdc.data;
        }
    }
    if (dma_is_real() && (a == 0xFF8606 || a == 0xFF8609 || a == 0xFF860B || a == 0xFF860D))
        return stbox_racsi->r(a, a == 0xFF8606 ? 2 : 1);
    if (a == 0xFF8606)                             /* DMA status */
        return 0x01 | (fdc.sector_count ? 0x02 : 0x00);
    if (a == 0xFF8609) return (fdc.dma_addr >> 16) & 0xFF;
    if (a == 0xFF860B) return (fdc.dma_addr >> 8) & 0xFF;
    if (a == 0xFF860D) return fdc.dma_addr & 0xFF;

    /* PSG (Hatari psg.c): only address bits 0-1 count across
     * $FF8800-$FF88FF; data reads only at bit 1 = 0, bit 0 = 0;
     * everything else reads $FF */
    if (a >= 0xFF8800 && a <= 0xFF88FF) {
        const uint8_t d = g_psg_sel < 16 ? g_psg_reg[g_psg_sel] : 0xFF;
        if (size == 2) return (a & 2) ? 0xFFFF : (uint32_t)((d << 8) | 0xFF);
        return (a & 3) ? 0xFF : d;
    }
    if (a == 0xFF8802) return 0xFF;

    /* MFP: each access is 4 cycles longer than the 68000's own (Hatari's
     * traced clr.b $fa1b.w = 24, move.b #,$fa1b.w = 20 on an STF) */
    if (size == 2 && a >= 0xFFFA00 && a <= 0xFFFA3F) {   /* low byte: see hw_write */
        mfp_wait(); return 0xFF00u | mfp_read(a | 1);
    }
    if (a >= 0xFFFA01 && a <= 0xFFFA3F) { mfp_wait(); return mfp_read(a); }

    /* ACIAs */
    if (a == 0xFFFC00) return acia.sr;
    if (a == 0xFFFC02) {
        acia.sr &= (uint8_t)~0xA1;                 /* clear RDRF, OVRN, IRQ */
        mfp.gpip |= 0x10;                          /* GPIP4 back high  */
        return acia.rx;
    }
    if (a == 0xFFFC04) return 0x02;                /* MIDI: TDRE, no rx */
    if (a == 0xFFFC06) return 0;

    /* gaps inside decoded blocks read 0; absent blocks bus error */
    if (hw_decoded(a)) return 0;
    m68k_pulse_bus_error();
    return 0;
}

static void hw_write(uint32_t a, uint32_t v, int size)
{
    if (size == 2 && !(a & 1) && glue_byte_reg(a)) {
        hw_write(a, (v >> 8) & 0xFF, 1);
        hw_write(a + 1, v & 0xFF, 1);
        return;
    }
    if (a == 0xFF8001) { g_memcfg = (uint8_t)v; ram_recfg(); return; }

    /* On an STE, writing the high or mid video-base byte clears the low
     * byte (the shifter's 3-byte latch), so ST-style two-byte setters
     * still land on a 256-byte boundary. */
    if (a == 0xFF8201) { g_vid_base = (g_vid_base & (g_ste ? 0x00FFFF : 0x00FF00)) |
                                      ((v & 0xFF) << 16);
                         stbox_shared.video_base = g_vid_base; return; }
    if (a == 0xFF8203) { g_vid_base = (g_vid_base & (g_ste ? 0xFF00FF : 0xFF0000)) |
                                      ((v & 0xFF) << 8);
                         stbox_shared.video_base = g_vid_base; return; }
    if (a == 0xFF820A) {
        /* stamped with the beam position it landed at: border removal,
         * line length and the display window all follow from it */
        g_sync = (uint8_t)v;
        vev_push(VK_SYNC, 0, g_sync);
        return;
    }
    if (a >= 0xFF8240 && a < 0xFF8260) {
        int idx = (a - 0xFF8240) >> 1;
        uint16_t w = g_pal[idx];
        if (size == 2)      w = (uint16_t)v;
        else if (a & 1)     w = (uint16_t)((w & 0xFF00) | (v & 0xFF));
        else                w = (uint16_t)((w & 0x00FF) | ((v & 0xFF) << 8));
        g_pal[idx] = w & (g_ste ? 0x0FFF : 0x0777);   /* STE: 4 bits/gun */
        stbox_shared.palette[idx] = g_pal[idx];
        vev_push(VK_PAL, (uint8_t)idx, g_pal[idx]);   /* lands at its pixel */
        return;
    }
    if (a == 0xFF8260) {
        g_res = v & 3; stbox_shared.shift_res = g_res;
        vev_push(VK_REZ, 0, g_res);
        return;
    }

    /* BLiTTER: an STE's, or a Mega ST's */
    if (blit_on() && a >= 0xFF8A00 && a <= 0xFF8A3F) { stbox_blit_reg_write(a, v, size); return; }

    if (g_ste) {
        /* STE shifter */
        if (a == 0xFF820D) { g_vid_base = (g_vid_base & 0xFFFF00) | (v & 0xFE);
                             stbox_shared.video_base = g_vid_base; return; }
        if (a == 0xFF820F) { g_linewidth = (uint8_t)v;
                             stbox_shared.linewidth = g_linewidth;
                             vev_push(VK_LW, 0, g_linewidth); return; }
        if (a == 0xFF8264 || a == 0xFF8265) {
                             g_hscroll = (uint8_t)(v & 0x0F);
                             stbox_shared.hscroll = g_hscroll;
                             vev_push(VK_HS, 0, g_hscroll); return; }
        if (a == 0xFF8205 || a == 0xFF8207 || a == 0xFF8209) {
            /* STE: the counter is writable; the Shifter fetches the next
             * line from it (Hatari / the HDMI mirror do the same) */
            vev_push(VK_CNT, (uint8_t)((a - 0xFF8205) >> 1), (uint16_t)(v & 0xFF));
            return;
        }
        if (a >= 0xFF8205 && a <= 0xFF8209) return;

        /* DMA sound */
        if (!ste_nodma() && a >= 0xFF8900 && a <= 0xFF893F) {
            if (size == 2 && (a & 1) == 0 && a != 0xFF8922 && a != 0xFF8924) {
                hw_write(a + 1, v & 0xFF, 1);         /* register is the low byte */
                return;
            }
            switch (a) {
                case 0xFF8901: {
                    uint8_t was = dma.ctrl;
                    dma.ctrl = (uint8_t)(v & 0x03);
                    if ((dma.ctrl & 1) && !(was & 1)) {   /* play: latch frame */
                        dma.cur = dma.start; dma.cur_end = dma.end;
                        dma.fp = 0; dma.sub = 0; dma.l = dma.r = 0;
                    }
                    stbox_dma_playing = dma.ctrl & 1;
                    return;
                }
                case 0xFF8903: dma.start = (dma.start & 0x00FFFF) | ((v & 0x3F) << 16); return;
                case 0xFF8905: dma.start = (dma.start & 0x3F00FF) | ((v & 0xFF) << 8);  return;
                case 0xFF8907: dma.start = (dma.start & 0x3FFF00) | (v & 0xFE);         return;
                case 0xFF890F: dma.end   = (dma.end   & 0x00FFFF) | ((v & 0x3F) << 16); return;
                case 0xFF8911: dma.end   = (dma.end   & 0x3F00FF) | ((v & 0xFF) << 8);  return;
                case 0xFF8913: dma.end   = (dma.end   & 0x3FFF00) | (v & 0xFE);         return;
                case 0xFF8921: dma.mode = (uint8_t)(v & 0x83); return;
                case 0xFF8922: case 0xFF8923: {
                    /* LMC1992 microwire: 11-bit frame, device address 10 =
                     * the mixer; functions 011 master, 101 left, 100 right,
                     * 000 mixing. Volumes reach the host as the raw indexes
                     * (0-40 / 0-20), converted to dB gains there. */
                    if (size == 2)      dma.mw_data = (uint16_t)v;
                    else if (a & 1)     dma.mw_data = (uint16_t)((dma.mw_data & 0xFF00) | (v & 0xFF));
                    else                dma.mw_data = (uint16_t)((dma.mw_data & 0x00FF) | ((v & 0xFF) << 8));
                    if (size == 2 || (a & 1))
                        dma.mw_start = g_total_cyc ? g_total_cyc : 1;   /* start shifting */
                    uint16_t d = dma.mw_data;
                    if (((d >> 9) & 3) == 2) {
                        switch ((d >> 6) & 7) {
                            case 3: stbox_dma_lmc_master = d & 0x3F; break;
                            case 4: stbox_dma_lmc_right  = d & 0x1F; break;
                            case 5: stbox_dma_lmc_left   = d & 0x1F; break;
                            default: break;      /* mixing/bass/treble: not modelled */
                        }
                    }
                    return;
                }
                case 0xFF8924: case 0xFF8925:
                    if (size == 2)      dma.mw_mask = (uint16_t)v;
                    else if (a & 1)     dma.mw_mask = (uint16_t)((dma.mw_mask & 0xFF00) | (v & 0xFF));
                    else                dma.mw_mask = (uint16_t)((dma.mw_mask & 0x00FF) | ((v & 0xFF) << 8));
                    return;
                default: return;
            }
        }

        /* joypad column select ($FF9202, low byte of the word) */
        if (a >= 0xFF9200 && a <= 0xFF9203) {
            const int off = a & 3;
            if (size == 4)      acia.pad_select = (uint16_t)v;
            else if (size == 2) { if (off == 2) acia.pad_select = (uint16_t)v; }
            else if (off == 2)  acia.pad_select = (uint16_t)((acia.pad_select & 0xFF) | (v << 8));
            else if (off == 3)  acia.pad_select = (uint16_t)((acia.pad_select & 0xFF00) | (v & 0xFF));
            return;
        }
        /* paddles / lightpen: sink */
        if (a >= 0xFF9204 && a <= 0xFF923F) return;
    }

    /* DMA/FDC */
    if (a == 0xFF8604) {
        if (fdc.dma_mode & 0x10) {
            fdc.sector_count = (uint16_t)v;
            if (g_racsi || stbox_real_fdd) {
                /* a write: the data must be in the real RAM before the
                 * count starts the real DMA chip reading ahead (16 Dec:
                 * the HxC selector's command sector reached the Gotek
                 * without its command - put there only at the command) */
                if ((fdc.dma_mode & 0x100) && (v & 0xFF))
                    stbox_racsi->prep(fdc.dma_mode, fdc.dma_addr, (uint16_t)(v & 0xFF));
                stbox_racsi->w(a, v, size);
            }
            return;
        }
        if (fdc.dma_mode & 0x08) {                 /* ACSI command byte   */
            /* TOS writes mode $88 for a CDB's first byte, $8A after */
            const bool first = (fdc.dma_mode & 0x06) == 0;
            bool ours = false;
            if (stbox_acsi) {
                ours = stbox_acsi->cmd((uint8_t)v, first);
                disk_irq_poll();
            }
            if (first && ours) { racsi_end(); g_dma_floppy = 0; }   /* an image's */
            else if (first && stbox_racsi) {       /* no image at this ID: */
                racsi_end();                       /* the real bus's       */
                g_racsi = 1;
                stbox_racsi->begin(fdc.dma_mode, fdc.dma_addr, fdc.sector_count);
                g_dma_addr_new = 0;
            }
            if (g_racsi && !ours) { stbox_racsi->w(a, v, size); disk_irq_poll(); }
            return;
        }
        if (stbox_real_fdd) {                      /* the real WD1772     */
            if (stbox_acsi) stbox_acsi->release();
            g_dma_floppy = 1;
            /* the drive/side select the guest just made is in the metal
             * write queue: on the real YM before the FDC sees anything */
            if (stbox_psg_flush) stbox_psg_flush();
            if (((fdc.dma_mode >> 1) & 3) == 0) {  /* a command          */
                const uint8_t c = (uint8_t)v;
                racsi_end();                       /* the last one's data */
                if (c >= 0x80 && (c & 0xF0) != 0xD0) {
                    /* read/write sector, read address, read/write track:
                     * the DMA moves data - sync RAM around it */
                    g_racsi = 1;
                    g_racsi_fdd = 1;
                    stbox_racsi->begin(fdc.dma_mode, fdc.dma_addr, fdc.sector_count);
                    g_dma_addr_new = 0;
                }
                /* a command load releases INTRQ; force interrupt ($Dx)
                 * ends the command at once, $D8 interrupting there */
                g_rfdc_irq = (c & 0xF8) == 0xD8;
                g_rfdc_busy = (c & 0xF0) != 0xD0;
                g_rfdc_next_poll = g_total_cyc + RFDC_POLL_CYC;
                /* a command load releases INTRQ: GPIP5 high, as the
                 * emulated FDC does (fdc_command). TOS's MFP set-up
                 * writes 0 to GPIP ($FFFA01), which left it low - every
                 * command looked done at once (16 Dec, 2nd log: status
                 * read in the same ms as each restore and seek) */
                g_disk_irq_prev = 0;
                mfp.gpip |= 0x20;
                if (stbox_fdd_trace)
                    stbox_fdd_trace(c, g_psg_reg[7], g_psg_reg[14]);
            }
            stbox_racsi->w(a, v, size);
            disk_irq_poll();
            return;
        }
        racsi_end();                               /* the floppy's again  */
        if (stbox_acsi) stbox_acsi->release();
        switch ((fdc.dma_mode >> 1) & 3) {
            case 0: fdc_command((uint8_t)v); break;
            case 1: fdc.track  = (uint8_t)v; break;
            case 2: fdc.sector = (uint8_t)v; break;
            default: fdc.data  = (uint8_t)v; break;
        }
        return;
    }
    if (a == 0xFF8606) {
        if (stbox_acsi && ((fdc.dma_mode ^ v) & 0x100))
            stbox_acsi->fifo_reset();              /* direction toggle    */
        fdc.dma_mode = (uint16_t)v;
        if (g_racsi || stbox_real_fdd) stbox_racsi->w(a, v, size);
        return;
    }
    if (a == 0xFF8609 || a == 0xFF860B || a == 0xFF860D) {
        const int sh = a == 0xFF8609 ? 16 : a == 0xFF860B ? 8 : 0;
        fdc.dma_addr = (fdc.dma_addr & ~(0xFFu << sh)) | ((v & 0xFF) << sh);
        g_dma_addr_new = 1;
        if (g_racsi || stbox_real_fdd) stbox_racsi->w(a, v & 0xFF, 1);
        return;
    }

    /* PSG (Hatari psg.c). The YM sits on the high data byte and decodes
     * only address bit 1 (select / data) across $FF8800-$FF88FF, so
     * movep to $FF8800..07 and move.l #$0800xx00,$FF8800 are register
     * writes. A word access reaches the even address with its HIGH byte;
     * the odd shadows ($FF8801/03) work for byte access and movep only.
     * The select register is 8 bits: data writes with it >= 16 do nothing.
     * Field case: Turrican II's sample player (word writes to $FF8800 and
     * movep through $FF8804/06) - the box took the low byte as the
     * register and ignored the mirrors: hiss, no effects. */
#ifdef STBOX_OLD_PSG            /* A/B: the old decode                  */
    if (a == 0xFF8800) { g_psg_sel = (uint8_t)v; return; }
    if (a == 0xFF8802) { g_psg_reg[g_psg_sel & 15] = (uint8_t)v; psg_snoop(g_psg_sel & 15, (uint8_t)v); return; }
    if (a >= 0xFF8800 && a <= 0xFF88FF) return;
#endif
    if (a >= 0xFF8800 && a <= 0xFF88FF) {
        uint8_t b = (uint8_t)v;
        if (size == 2) {
            if (a & 1) return;
            b = (uint8_t)(v >> 8);
        }
        if (!(a & 2)) { g_psg_sel = b; return; }
        if (g_psg_sel < 16) {
            g_psg_reg[g_psg_sel] = b;
            psg_snoop(g_psg_sel, b);
        }
        return;
    }

    /* MFP (wait: see the read side). It sits on the LOW data byte: a
     * word access at the even address reaches the odd register with the
     * word's low byte, so move.l #$FF21FF50,$FFFFFA06 sets IERA=$21 and
     * IERB=$50 (ProTracker ST 2.1 enables Timers A/B/D that way; the box
     * dropped both halves - no replay, 6 Dec 2026). */
    if (size == 2 && a >= 0xFFFA00 && a <= 0xFFFA3F) { a |= 1; v &= 0xFF; }
    if (a >= 0xFFFA01 && a <= 0xFFFA3F) { mfp_wait(); mfp_write(a, (uint8_t)v); return; }

    /* ACIAs */
    if (a == 0xFFFC00) { acia.cr = (uint8_t)v; return; }
    if (a == 0xFFFC02) { ikbd_rx((uint8_t)v); return; }
    if (a == 0xFFFC04 || a == 0xFFFC06) return;    /* MIDI: sink */

    if (hw_decoded(a)) return;                     /* block gap: sink */
    m68k_pulse_bus_error();
}

/* ================================================================== */
/* Musashi bus interface (renamed via m68kconf.h)                     */
/* ================================================================== */
/* METAL: a guest write to the Shifter/GLUE video registers or the YM,
 * as the CPU made it (address, size, value), at the cycle its bus access
 * lands - the same place beam_now() puts it for the box's own GLUE. */
static inline void metal_hw(uint32_t a, uint32_t v, int size)
{
    if (!stbox_metal_hw) return;
    const uint32_t blk = a & 0xFFFF00;
    if (blk != 0xFF8200 && blk != 0xFF8800) return;
    uint64_t abs = g_total_cyc;
    if (g_in_exec) { int c = ins_write_cyc(); if (c > 0) abs += (uint64_t)c; }
    /* and where that is on the box's beam: line, cycle into it */
    uint32_t fc = beam_now(), ls = g_line_start;
    const uint32_t len = g_line_len ? g_line_len : 512u;
    unsigned line = g_line;
    while (fc >= ls + len) { ls += len; line++; }
    stbox_metal_hw(abs, a, v, size, line, (int)(fc - ls));
}

/* The RESET instruction: the 68000 drives the ST's RESET line, and the
 * GLUE comes out of it in 60 Hz (sync bit 1 clear). TOS executes RESET at
 * the top of every boot and writes 50 Hz only when its header says PAL
 * (os_conf bit 0 at $1D: TOS 2.06 "btst #0,$e0001d" then "move.b #2,
 * $ff820a"), so a US ROM relies on this to run at 60 Hz. The emulator
 * engine pulses the board's real RESET line (cpu_pulse_reset); the box
 * kept its 50 Hz and so did the real GLUE under metal, which only gets
 * the box's writes - a tester's Tos206us.img ran at 50 Hz on metal and
 * 60 Hz on the JIT engine (20 Dec 2026). So the line's effect on the
 * sync register is made a write at this cycle: the box's own GLUE and,
 * under metal, the real one. */
static void box_reset_line(void)
{
    metal_hw(0xFF820A, 0, 1);
    g_sync = 0;
    vev_push(VK_SYNC, 0, g_sync);
}

static inline int rom_hit(uint32_t a)
{
    return a >= g_rom_base && a < g_rom_base + g_rom_size;
}

unsigned int stbox_bus_r8(unsigned int address)
{
    uint32_t a = address & 0xFFFFFF;
    if (a < 8) return g_rom[a];                    /* reset-vector shadow */
    if (a < 0x400000) {
        int ok; uint32_t m = ram_map(a, &ok);
        if (ok == 1) return g_ram[m];
        if (ok == 0) return 0xFF;                  /* open bus            */
        /* beyond configured RAM: fall through (bus error below)          */
    }
    if (rom_hit(a)) return g_rom[a - g_rom_base];
    if (a >= 0xFA0000 && a < 0xFC0000) return 0xFF; /* empty cartridge   */
    if (a >= 0xFF8000) return hw_read(a, 1) & 0xFF;
    if (a >= 0xF00000 && a < 0xF00100 && stbox_ide_read) {
        uint32_t v = stbox_ide_read(a, 1); disk_irq_poll(); return v & 0xFF;
    }
    m68k_pulse_bus_error();
    return 0;
}

unsigned int stbox_bus_r16(unsigned int address)
{
    uint32_t a = address & 0xFFFFFF;
    if (a < 8) return (g_rom[a] << 8) | g_rom[a + 1];
    if (a + 1 < 0x400000) {
        int ok; uint32_t m = ram_map(a, &ok);
        if (ok == 1) return ((uint32_t)g_ram[m] << 8) | g_ram[m + 1];
        if (ok == 0) return 0xFFFF;
    }
    if (rom_hit(a)) { uint32_t o = a - g_rom_base;
                      return (g_rom[o] << 8) | g_rom[o + 1]; }
    if (a >= 0xFA0000 && a < 0xFC0000) return 0xFFFF;
    if (a >= 0xFF8000) return hw_read(a, 2) & 0xFFFF;
    if (a >= 0xF00000 && a < 0xF00100 && stbox_ide_read) {
        uint32_t v = stbox_ide_read(a, 2); disk_irq_poll(); return v & 0xFFFF;
    }
    m68k_pulse_bus_error();
    return 0;
}

/* Exception forensics: Musashi fetches the vector as a long read from
 * the vector table, so a read of $08 (bus error), $0C (address error),
 * $10 (illegal) or $20 (privilege) IS the exception being taken. Record
 * the faulting instruction (PPC), PC, SR, SP and the word at PPC here -
 * memory-only - and let the render thread print it (2/3-bomb reports
 * would otherwise vanish into TOS's handler). */
stbox_exc_info_t stbox_exc_ring[STBOX_EXC_RING];
volatile unsigned stbox_exc_count;
stbox_exc_info_t stbox_exc_head[STBOX_HEAD_EXC];
volatile unsigned stbox_exc_head_n, stbox_exc_head_seq, stbox_exc_head_at;
uint32_t stbox_exc_head_pcs[STBOX_HEAD_PCS];
/* trace (vector 9) is taken per instruction by trace-based protections,
 * so it gets a counter, not a ring entry; the first one is recorded so
 * the host can say where trace was switched on and where its handler is */
volatile unsigned stbox_trace_count;
volatile uint32_t stbox_trace_first_ppc, stbox_trace_first_pc, stbox_trace_vec;
volatile uint32_t stbox_trace_first_sp, stbox_trace_first_a0, stbox_trace_first_sr;
volatile uint32_t stbox_trace_first_stack[6];

unsigned int stbox_bus_r32(unsigned int address)
{
    uint32_t a = address & 0xFFFFFF;
    if (a == 0x24) {                                   /* trace */
        if (stbox_trace_count++ == 0) {
            stbox_trace_first_ppc = m68k_get_reg(NULL, M68K_REG_PPC);
            stbox_trace_first_pc  = m68k_get_reg(NULL, M68K_REG_PC);
            stbox_trace_first_sp  = m68k_get_reg(NULL, M68K_REG_SP);
            stbox_trace_first_a0  = m68k_get_reg(NULL, M68K_REG_A0);
            stbox_trace_first_sr  = m68k_get_reg(NULL, M68K_REG_SR);
            for (int i = 0; i < 6; i++) {
                uint32_t sa = (stbox_trace_first_sp + (uint32_t)i * 4) & 0xFFFFFF;
                int ok2; uint32_t m2 = ram_map(sa, &ok2);
                stbox_trace_first_stack[i] = (ok2 == 1 && sa + 3 < 0x400000)
                    ? ((uint32_t)g_ram[m2] << 24) | ((uint32_t)g_ram[m2+1] << 16) |
                      ((uint32_t)g_ram[m2+2] << 8) | g_ram[m2+3] : 0xDEADBEEFu;
            }
            int ok; uint32_t m = ram_map(0x24, &ok);
            stbox_trace_vec = ok == 1 ? ((uint32_t)g_ram[m] << 24) | ((uint32_t)g_ram[m+1] << 16) |
                                        ((uint32_t)g_ram[m+2] << 8) | g_ram[m+3] : 0;
        }
    }
    if (a == 0x08 || a == 0x0C || a == 0x10 || a == 0x20) {
        /* the head of a burst: the first exceptions after a quiet second,
         * with the road the CPU took to the first one - a crash's storm
         * overwrites the ring, never this */
        static uint64_t last_exc_cyc;
        if (g_total_cyc - last_exc_cyc > 8000000u || !stbox_exc_head_seq) {
            stbox_exc_head_seq++;
            stbox_exc_head_n = 0;
            stbox_exc_head_at = stbox_exc_count;
            const unsigned idx = stbox_pc_ring_idx;
            for (int i = 0; i < STBOX_HEAD_PCS; i++)
                stbox_exc_head_pcs[i] = stbox_pc_ring[(idx - STBOX_HEAD_PCS + i) & (STBOX_PC_RING - 1)];
        }
        last_exc_cyc = g_total_cyc;
        stbox_exc_info_t *e = &stbox_exc_ring[stbox_exc_count & (STBOX_EXC_RING - 1)];
        e->addr = a == 0x08 ? stbox_halt_info.fault1 : 0;
        e->vector = a >> 2;
        e->ppc = m68k_get_reg(NULL, M68K_REG_PPC);
        e->pc  = m68k_get_reg(NULL, M68K_REG_PC);
        e->sr  = m68k_get_reg(NULL, M68K_REG_SR);
        e->sp  = m68k_get_reg(NULL, M68K_REG_SP);
        e->a0  = m68k_get_reg(NULL, M68K_REG_A0);
        e->a1  = m68k_get_reg(NULL, M68K_REG_A1);
        e->a6  = m68k_get_reg(NULL, M68K_REG_A6);
        e->d0  = m68k_get_reg(NULL, M68K_REG_D0);
        e->cycles = g_total_cyc;
        for (int i = 0; i < 8; i++) {            /* stack at the fault */
            uint32_t sa = (e->sp + (uint32_t)i * 4) & 0xFFFFFF;
            int ok; uint32_t m = ram_map(sa, &ok);
            e->stack[i] = (ok == 1 && sa + 3 < 0x400000)
                ? ((uint32_t)g_ram[m] << 24) | ((uint32_t)g_ram[m + 1] << 16) |
                  ((uint32_t)g_ram[m + 2] << 8) | g_ram[m + 3]
                : 0xDEADBEEFu;
        }
        if (stbox_exc_head_n < STBOX_HEAD_EXC) stbox_exc_head[stbox_exc_head_n++] = *e;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        stbox_exc_count++;
    }
    return (stbox_bus_r16(address) << 16) | stbox_bus_r16(address + 2);
}

static void bus_w8(unsigned int address, unsigned int value);
void stbox_bus_w8(unsigned int address, unsigned int value)
{
    bus_w8(address, value);
    g_ins_wr++;                                    /* one bus cycle used */
}
static void bus_w8(unsigned int address, unsigned int value)
{
    uint32_t a = address & 0xFFFFFF;
    if (a < 0x400000) {
        int ok; uint32_t m = ram_map(a, &ok);
        if (ok == 1) {
            if (stbox_watch_hi) watch_w(a, value, m68k_get_reg(NULL, M68K_REG_PPC));
            if (a >= 8) { g_ram[m] = (uint8_t)value; metal_dirty(m, 1); }
            return;
        }
        if (ok == 0) return;                       /* open bus: sink      */
    }
    if (a >= 0xFF8000) { metal_hw(a, value, 1); hw_write(a, value, 1); return; }
    if (a >= 0xF00000 && a < 0xF00100 && stbox_ide_write) {
        stbox_ide_write(a, value, 1); disk_irq_poll(); return;
    }
    if (rom_hit(a) || (a >= 0xFA0000 && a < 0xFC0000)) return; /* ROM: sink */
    m68k_pulse_bus_error();
}

static void bus_w16(unsigned int address, unsigned int value);
void stbox_bus_w16(unsigned int address, unsigned int value)
{
    bus_w16(address, value);
    g_ins_wr++;
}
static void bus_w16(unsigned int address, unsigned int value)
{
    uint32_t a = address & 0xFFFFFF;
    if (a + 1 < 0x400000) {
        int ok; uint32_t m = ram_map(a, &ok);
        if (ok == 1) {
            if (stbox_watch_hi) watch_w(a, value, m68k_get_reg(NULL, M68K_REG_PPC));
            if (a >= 8) { g_ram[m] = (uint8_t)(value >> 8);
                          g_ram[m + 1] = (uint8_t)value; metal_dirty(m, 2); }
            return;
        }
        if (ok == 0) return;
    }
    if (a >= 0xFF8000) { metal_hw(a, value, 2); hw_write(a, value, 2); return; }
    if (a >= 0xF00000 && a < 0xF00100 && stbox_ide_write) {
        stbox_ide_write(a, value, 2); disk_irq_poll(); return;
    }
    if (rom_hit(a) || (a >= 0xFA0000 && a < 0xFC0000)) return;
    m68k_pulse_bus_error();
}

void stbox_bus_w32(unsigned int address, unsigned int value)
{
    g_w32_first = 1;                   /* lands one bus cycle (4) earlier */
    stbox_bus_w16(address, value >> 16);
    g_w32_first = 0;
    stbox_bus_w16(address + 2, value & 0xFFFF);
}

/* disassembler: side-effect-free */
int stbox_dasm_snap;                 /* host: disassemble from stbox_snap */
unsigned int stbox_dasm_r8(unsigned int address)
{
    uint32_t a = address & 0xFFFFFF;
    if (stbox_dasm_snap && a - stbox_snap.base < stbox_snap.len) return stbox_snap.ram[a - stbox_snap.base];
    if (a < g_ram_size) return g_ram[a];
    if (rom_hit(a)) return g_rom[a - g_rom_base];
    return 0;
}
unsigned int stbox_dasm_r16(unsigned int a)
{ return (stbox_dasm_r8(a) << 8) | stbox_dasm_r8(a + 1); }
unsigned int stbox_dasm_r32(unsigned int a)
{ return (stbox_dasm_r16(a) << 16) | stbox_dasm_r16(a + 2); }

/* ================================================================== */
/* input producers (any thread)                                       */
/* ================================================================== */
static void in_push(uint32_t v)
{
    uint32_t h = g_in_head;
    if ((uint32_t)(h - g_in_tail) >= INRING) { g_in_drop++; return; } /* full */
    g_in_ring[h & (INRING - 1)] = v;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_in_head = h + 1;
    g_in_cnt[(v >> 24) & 3]++;
}

/* Diagnostic snapshot of the box's interrupt path, for the 5 s health
 * line (stbox_host.c). Read from the health thread while core 3 runs the
 * box - a torn value costs one misleading line, nothing else. out:
 * [0] SR, [1] PC, [2] IERB<<24|IMRB<<16|IPRB<<8|ISRB,
 * [3] VR<<24|ACIA SR<<16|ACIA CR<<8|GPIP, [4] IKBD fifo bytes waiting. */
void stbox_core_irq_state(uint32_t out[5])
{
    out[0] = m68k_get_reg(NULL, M68K_REG_SR);
    out[1] = m68k_get_reg(NULL, M68K_REG_PC);
    out[2] = ((uint32_t)mfp.ierb << 24) | ((uint32_t)mfp.imrb << 16) |
             ((uint32_t)mfp.iprb << 8) | mfp.isrb;
    out[3] = ((uint32_t)mfp.vr << 24) | ((uint32_t)acia.sr << 16) |
             ((uint32_t)acia.cr << 8) | mfp.gpip;
    out[4] = (uint8_t)(acia.ft - acia.fh);
}

/* The IKBD model's joystick side, for a diagnostic line (any thread;
 * torn values are possible). out: [0] joy0 [1] joy1 state, [2] joy0 [3]
 * joy1 last sent, [4] joystick event mode, [5] mouse mode (0 rel, 1 abs,
 * 2 keys, 3 off), [6] both, [7] bytes waiting in the fifo, [8] bytes
 * dropped (fifo full), [9] input ring drops, [10]/[11] packets put out
 * for joy0/joy1, [12] ACIA control (bit 7 = rx irq on), [13] right-
 * button-from-fire state. */
void stbox_input_snapshot(uint32_t out[14])
{
    out[0] = acia.joy[0]; out[1] = acia.joy[1];
    out[2] = acia.joy_sent[0]; out[3] = acia.joy_sent[1];
    out[4] = acia.joy_event; out[5] = acia.mouse_mode; out[6] = acia.both;
    out[7] = (uint8_t)(acia.ft - acia.fh); out[8] = g_ikbd_drop; out[9] = g_in_drop;
    out[10] = g_joy_pkts[0]; out[11] = g_joy_pkts[1];
    out[12] = acia.cr; out[13] = acia.joy_rbutton;
}

void stbox_input_stats(uint32_t out[6])
{
    out[0] = g_in_cnt[0]; out[1] = g_in_cnt[1];
    out[2] = g_in_cnt[2]; out[3] = g_in_cnt[3];
    out[4] = g_in_drop;   out[5] = g_acia_rx_cnt;
}

void stbox_key_event(uint8_t sc, int down)
{ in_push((0u << 24) | ((uint32_t)(sc | (down ? 0 : 0x80)) << 16)); }

void stbox_mouse_rel(int dx, int dy, int buttons)
{
    if (dx > 127)  dx = 127;
    if (dx < -127) dx = -127;
    if (dy > 127)  dy = 127;
    if (dy < -127) dy = -127;
    in_push((1u << 24) | ((uint32_t)(uint8_t)dx << 16) |
            ((uint32_t)(uint8_t)dy << 8) | (uint32_t)(buttons & 3));
}

void stbox_joy_event(int joy, uint8_t state)
{ in_push((2u << 24) | ((uint32_t)(joy & 1) << 16) | ((uint32_t)state << 8)); }

void stbox_joypad_event(int joy, uint8_t state, uint8_t pad_buttons)
{ in_push((2u << 24) | ((uint32_t)(joy & 1) << 16) | ((uint32_t)state << 8) |
          pad_buttons); }

void stbox_ikbd_byte(uint8_t b)
{ in_push((3u << 24) | ((uint32_t)b << 16)); }

/* ================================================================== */
/* machine lifecycle (host side calls via stbox_host.c)               */
/* ================================================================== */
int stbox_core_setup(uint8_t *ram, uint32_t ram_size,
                     const uint8_t *rom, uint32_t rom_size)
{
    if (rom_size < 8 || rom_size > sizeof(g_rom)) return -1;
    g_ram = ram; g_ram_size = ram_size; g_ram_mask = ram_size - 1;
    if (ram_size >= 4096u<<10)      { g_bank_act[0] = 2048u<<10; g_bank_act[1] = 2048u<<10; }
    else if (ram_size >= 2048u<<10) { g_bank_act[0] = 2048u<<10; g_bank_act[1] = 0; }
    else if (ram_size >= 1024u<<10) { g_bank_act[0] = 512u<<10;  g_bank_act[1] = 512u<<10; }
    else                            { g_bank_act[0] = 512u<<10;  g_bank_act[1] = 0; }
    memcpy(g_rom, rom, rom_size);
    g_rom_size = rom_size;
    g_reset_pc = ((uint32_t)rom[4] << 24) | ((uint32_t)rom[5] << 16) |
                 ((uint32_t)rom[6] << 8) | rom[7];
    /* TOS header: base address at offset 8 */
    g_rom_base = ((uint32_t)rom[8] << 24) | ((uint32_t)rom[9] << 16) |
                 ((uint32_t)rom[10] << 8) | rom[11];
    if (g_rom_base != 0xE00000 && g_rom_base != 0xFC0000 &&
        g_rom_base != 0xE00000 + 0) {
        /* unexpected but not fatal - trust the header */
    }
    stbox_shared.ram = ram;
    stbox_shared.ram_size = ram_size;

    memset(&diska, 0, sizeof diska);   /* host frees/reinserts media */
    g_disk_new = NULL;

    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
    m68k_set_int_ack_callback(stbox_int_ack);
    m68k_set_illg_instr_callback(stbox_illg_fn);   /* NULL = plain 68000 */
    m68k_set_reset_instr_callback(box_reset_line);
    g_reset_req = 1;
    return 0;
}

void stbox_core_arm(uint64_t now, uint64_t cntfrq)
{
    g_cntfrq  = cntfrq;
    g_fp_step = ((uint64_t)ST_CPU_HZ << 32) / cntfrq;
    g_tpc_fp  = (cntfrq << 32) / ST_CPU_HZ;
    g_psg_t0 = g_psg_last = now;
    g_slice_cap_ticks = ((uint64_t)slice_cap_ns() * cntfrq) / 1000000000ull;
    (void)wait4_on();          /* env read here, never on core 3 */
    /* settle the log flag here, on a host thread, so core 3 never reads env */
    STBOX_DBG("[STBOX] slice cap %d ns = %llu ticks (cntfrq %llu)\n",
            slice_cap_ns(), (unsigned long long)g_slice_cap_ticks,
            (unsigned long long)cntfrq);
    g_last_ticks = now;
    g_cyc_debt_fp = 0;
    g_stat_next = now + cntfrq;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_armed = 1;
}

void stbox_core_disarm(void) { g_armed = 0; }

/* Hand a disk image to the core (host thread). The buffer becomes core-
 * owned until the NEXT insert or stop; caller frees the PREVIOUS buffer
 * this call returns. Returns the old buffer, NULL on first insert. */
uint8_t *stbox_core_disk_insert(uint8_t *buf, uint32_t size)
{
    uint8_t *old = diska.data == buf ? NULL : diska.data;
    g_disk_adopted = 0;
    g_disk_new_size = size;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_disk_new = buf;
    if (g_armed) {
        for (int i = 0; i < 2000 && !g_disk_adopted; i++)
            for (volatile int j = 0; j < 20000; j++) ;
    } else {
        fdc_adopt_media();      /* engine parked: adopt synchronously */
    }
    return g_disk_adopted ? old : NULL;
}
void stbox_request_reset(void){ g_reset_req = 1; }

void stbox_rfdc_set_buffer(uint32_t guest_addr, uint32_t len)
{
    stbox_rfdc.dmabuf = guest_addr;
    stbox_rfdc.buflen = len;
}

void stbox_rfdc_enable(int on)
{
    stbox_rfdc.enabled = (on && stbox_rfdc.dmabuf) ? 1 : 0;
}
int  stbox_core_armed(void)  { return g_armed; }
/* returns 1 exactly once per halt event (render thread reports it) */
int stbox_core_halted(void) { return g_halted != 0; }

int stbox_core_take_reboot_report(void)
{
    if (g_reboot_rep == 2) { g_reboot_rep = 1; return 1; }
    return 0;
}

/* RAM through the MMU map, or the ROM; anything else reads 0 */
static uint8_t peek8(uint32_t a)
{
    int ok;
    a &= 0xFFFFFF;
    if (a >= g_rom_base && a < g_rom_base + g_rom_size)
        return g_rom[a - g_rom_base];
    const uint32_t m = ram_map(a, &ok);
    return ok == 1 ? g_ram[m] : 0;
}

/* on core 3, once per reboot: a few KB of copying, nothing else */
static void reboot_snapshot(void)
{
    stbox_reboot_info_t *r = &stbox_reboot_info;
    const unsigned idx = stbox_pc_ring_idx;
    r->cycles = g_total_cyc;
    for (int i = 0; i < STBOX_RB_PCS; i++)
        r->pcs[i] = stbox_pc_ring[(idx - STBOX_RB_PCS + i) & (STBOX_PC_RING - 1)];
    r->ncode = 0;
    for (int i = STBOX_RB_PCS - 1; i >= 0 && r->ncode < STBOX_RB_CODE; i--) {
        const uint32_t p = r->pcs[i];
        int seen = 0;
        for (int k = 0; k < r->ncode; k++)
            if (r->code_pc[k] == p) { seen = 1; break; }
        if (seen) continue;
        r->code_pc[r->ncode] = p;
        for (int b = 0; b < 10; b++)
            r->code[r->ncode][b] = peek8(p + (uint32_t)b);
        r->ncode++;
    }
    for (int i = 0; i < 8; i++) {
        r->d[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + i));
        r->a[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + i));
    }
    r->sr  = m68k_get_reg(NULL, M68K_REG_SR);
    r->usp = m68k_get_reg(NULL, M68K_REG_USP);
    r->ssp = m68k_get_reg(NULL, M68K_REG_ISP);
    r->dma_ctrl = dma.ctrl; r->dma_mode = dma.mode;
    r->dma_start = dma.start; r->dma_end = dma.end;
    r->dma_cur = dma.cur; r->dma_cur_end = dma.cur_end;
    r->iera = mfp.iera; r->ierb = mfp.ierb; r->ipra = mfp.ipra; r->iprb = mfp.iprb;
    r->isra = mfp.isra; r->isrb = mfp.isrb; r->imra = mfp.imra; r->imrb = mfp.imrb;
    r->vr = mfp.vr; r->tacr = mfp.tacr; r->tadr = mfp.tadr; r->tamain = mfp.tamain;
    r->gpip = mfp.gpip; r->aer = mfp.aer;
    g_reboot_rep = 2;
}

int stbox_core_take_halt_report(void)
{
    if (g_halted == 2) { g_halted = 1; return 1; }
    return 0;
}
uint32_t stbox_core_cps(void){ return g_stat_cps; }
uint64_t stbox_core_total_cyc(void) { return g_total_cyc; }
/* METAL: cold reset now, with the engine disarmed (the box's cycle count
 * restarts at 0 before stboxmetal maps it onto the real beam again) */
static void machine_cold_reset(void);
void stbox_core_cold_reset_now(void) { g_reset_req = 0; machine_cold_reset(); }
void stbox_core_sched_stats(uint32_t out[5])
{
    out[0] = g_pub_calls; out[1] = g_pub_slices;
    out[2] = g_pub_capstop; out[3] = g_pub_debtstop; out[4] = g_pub_slice_ns;
}
uint32_t stbox_core_overruns(void){ return g_stat_overrun; }

static void machine_cold_reset(void)
{
    memset(&mfp, 0, sizeof(mfp));
    mfp.gpip = 0xBF;                  /* GPIP4/5 high (no irq), GPIP7 color…
                                         bit6 low; see mfp_read for GPIP7  */
    memset(&acia, 0, sizeof(acia));
    g_rawneed = g_rawn = 0;           /* raw IKBD framing starts afresh */
    acia.sr = 0x02;                   /* TDRE */
    acia.joy_event = 1;               /* real IKBD: on at power-up */
    memset(&fdc, 0, sizeof(fdc));
    g_racsi = 0;
    fdc.status = diska.present ? 0x80 : 0x00;   /* media survives reset */
    g_psg_sel = 0; memset(g_psg_reg, 0, sizeof(g_psg_reg));
    g_memcfg = 0x0A;      /* power-on default: MMU maximal; TOS resizes */
    ram_recfg();
    g_vid_base = 0; g_res = 0; g_sync = 2;        /* 50 Hz */
    memset(g_pal, 0, sizeof(g_pal));
    g_linewidth = 0; g_hscroll = 0;
    memset(&dma, 0, sizeof(dma));
    stbox_dma_playing = 0;
    stbox_dma_tail = stbox_dma_head;               /* drop queued audio */
    stbox_dma_lmc_master = 40; stbox_dma_lmc_left = stbox_dma_lmc_right = 20;
    stbox_blit_reset();
    stbox_shared.ste = (uint8_t)g_ste;
    stbox_shared.linewidth = 0;
    stbox_shared.hscroll = 0;
    stbox_shared.vis_lines = 200;
    g_halted = 0;
    g_disk_irq_prev = 0;
    g_berr_nest = 0;
    g_cold_fresh = 1;                  /* the next reset-PC arrival is ours */
    g_reboot_rep = 0;
    g_hbl_pending = g_vbl_pending = 0;
    g_total_cyc = 0; g_mfp_fp = 0;
    stbox_shared.frame = 0;
    stbox_shared.cap_idx = STBOX_CAP_NONE;
    g_cap_w = 0;
    video_reset();                     /* after g_sync/g_res/g_pal above */
    stbox_shared.video_base = 0;
    stbox_shared.shift_res = 0;
    m68k_pulse_reset();
}

/* ================================================================== */
/* STE tier: blitter memory hooks, DMA sound sample engine            */
/* ================================================================== */
/* The blitter sees what the CPU sees: ST-RAM, TOS ROM, the cartridge
 * hole (0xFFFF) - and nothing else (hardware registers as blit source or
 * destination are undefined on the real chip too). */
uint16_t stbox_blit_mem_r16(uint32_t a)
{
    a &= 0xFFFFFE;
    if (a + 1 < 0x400000) {
        int ok; uint32_t m = ram_map(a, &ok);
        if (ok == 1) return (uint16_t)(((uint32_t)g_ram[m] << 8) | g_ram[m + 1]);
        return 0xFFFF;
    }
    if (rom_hit(a)) { uint32_t o = a - g_rom_base;
                      return (uint16_t)((g_rom[o] << 8) | g_rom[o + 1]); }
    return 0xFFFF;
}

void stbox_blit_mem_w16(uint32_t a, uint16_t v)
{
    a &= 0xFFFFFE;
    if (a + 1 < 0x400000) {
        int ok; uint32_t m = ram_map(a, &ok);
        if (ok == 1 && a >= 8) {
            if (stbox_watch_hi) watch_w(a, v, m68k_get_reg(NULL, M68K_REG_PPC));
            g_ram[m] = (uint8_t)(v >> 8);
            g_ram[m + 1] = (uint8_t)v;
            metal_dirty(m, 2);
        }
    }
}

/* Microwire: writing $FF8922 starts shifting the 16-bit frame out to the
 * LMC1992 one bit per microwire clock (~8 guest cycles). While it runs,
 * reading the data register returns the bits still to go (shifted left)
 * and the mask register is rotated by the same amount; when the last bit
 * has gone the data register reads 0 and the mask is back as written.
 * TOS 2.06's volume init spins on 'tst.w $FF8922 / bne' (ROM $E00240)
 * waiting for that 0 - a data register that just echoes what was
 * written hangs the boot on a white screen (field case). */
#define MW_CYC_PER_BIT 8
static unsigned mw_bits_done(void)
{
    if (!dma.mw_start) return 16;
    uint64_t d = g_total_cyc - dma.mw_start;
    unsigned n = (unsigned)(d / MW_CYC_PER_BIT);
    if (n >= 16) { dma.mw_start = 0; return 16; }
    return n;
}
static uint16_t mw_data_read(void)
{
    unsigned n = mw_bits_done();
    return n >= 16 ? 0 : (uint16_t)(dma.mw_data << n);
}
static uint16_t mw_mask_read(void)
{
    unsigned n = mw_bits_done();
    if (n >= 16) return dma.mw_mask;
    return (uint16_t)((dma.mw_mask << n) | (dma.mw_mask >> (16 - n)));
}

/* Push the output samples owed for `cycles` guest cycles. One input byte
 * (pair) per 8 >> rate output samples; the ring carries S16 stereo at the
 * master rate. Frame end: Timer A event + GPIP7, then repeat or stop. */
static void dma_advance(uint32_t cycles)
{
    if (!(dma.ctrl & 1)) return;
    dma.fp += (uint64_t)cycles * DMA_FP_STEP;
    unsigned n = (unsigned)(dma.fp >> 32);
    if (!n) return;
    dma.fp &= 0xFFFFFFFFu;

    const unsigned factor = 8u >> (dma.mode & 3);
    const int stereo = !(dma.mode & 0x80);
    while (n--) {
        if (dma.sub == 0) {
            if (dma.cur >= dma.cur_end) {
                /* frame end */
                mfp_timera_event();
                mfp_raise(MFP_CH_GPIP7);
                if (dma.ctrl & 2) {                    /* repeat: next frame */
                    dma.cur = dma.start; dma.cur_end = dma.end;
                } else {
                    dma.ctrl &= (uint8_t)~1;           /* one-shot: stop  */
                    stbox_dma_playing = 0;
                    return;
                }
                if (dma.cur >= dma.cur_end) {          /* empty frame     */
                    dma.ctrl &= (uint8_t)~1;
                    stbox_dma_playing = 0;
                    return;
                }
            }
            int ok; uint32_t m = ram_map(dma.cur & 0x3FFFFF, &ok);
            if (ok == 1) {
                dma.l = (int16_t)((int8_t)g_ram[m] << 8);
                if (stereo) {
                    int ok2; uint32_t m2 = ram_map((dma.cur + 1) & 0x3FFFFF, &ok2);
                    dma.r = (ok2 == 1) ? (int16_t)((int8_t)g_ram[m2] << 8) : dma.l;
                } else
                    dma.r = dma.l;
            } else
                dma.l = dma.r = 0;
            dma.cur += stereo ? 2 : 1;
            dma.sub = factor;
        }
        dma.sub--;

        unsigned h = stbox_dma_head;
        if (h - stbox_dma_tail < STBOX_DMA_RING) {
            stbox_dma_ring[(h & (STBOX_DMA_RING - 1)) * 2]     = dma.l;
            stbox_dma_ring[(h & (STBOX_DMA_RING - 1)) * 2 + 1] = dma.r;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            stbox_dma_head = h + 1;
        }                                              /* full: drop     */
    }
}

/* ================================================================== */
/* the core-3 micro-slice                                             */
/* ================================================================== */
void stbox_slice(uint64_t now)
{
    if (!g_armed) return;
#ifdef STBOX_OLD_PSG
    stbox_old_psg_now = now;
#endif

    if (g_reset_req) { g_reset_req = 0; machine_cold_reset(); }
    fdc_adopt_media();               /* media swap works even halted  */
    if (g_halted) return;            /* dead machine: frozen frame -
                                        SB_RESET revives it           */
    g_berr_nest = 0;                 /* a longjmp escape from Musashi
                                        skips the guard's own clear   */

    /* accrue debt at 8 MHz pace */
    uint64_t dt = now - g_last_ticks;
    g_last_ticks = now;
    g_cyc_debt_fp += (int64_t)(dt * g_fp_step);
    if ((g_cyc_debt_fp >> 32) > MAX_DEBT_CYC)
        g_cyc_debt_fp = (int64_t)MAX_DEBT_CYC << 32;

    g_stat_calls++;
    if ((g_cyc_debt_fp >> 32) < SLICE_CYC) return;

    /* Burst: run slices until the pace is caught up or the host-time cap
     * (SLICE_HOST_CAP_NS) is reached. One slice per pass starves the box
     * to ~54% under load; the cap bounds how long the main machine's
     * ipl_task pass is lengthened. g_slice_cap_ticks==0 => one slice. */
    for (;;) {
        fdc_adopt_media();
        input_drain();
        acia_pump();
        if (fdc.pending == 1 && g_total_cyc >= fdc.event_cyc)
            fdc_complete();
        disk_irq_poll();                           /* METAL hard disks    */
        if (fdc.pending == 2) {                    /* real op in flight    */
            if (stbox_rfdc.done) {
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                fdc.pending = 0;
                fdc.status = stbox_rfdc.status | 0x80;   /* motor on      */
                uint8_t cmd = stbox_rfdc.cmd;
                if (cmd < 0x80) {                  /* type I: track sync   */
                    if ((cmd & 0xF0) == 0x00) fdc.track = 0;
                    else if ((cmd & 0xF0) == 0x10) fdc.track = fdc.data;
                } else if (!(cmd >= 0xA0 && cmd < 0xC0) && !(fdc.status & 0x10)) {
                    uint32_t bytes = (uint32_t)stbox_rfdc.xferred * 512u;
                    if ((cmd & 0xF0) == 0xC0) bytes = 6;
                    for (uint32_t i = 0; i < bytes; i++) {
                        uint32_t a = (fdc.dma_addr + i) & 0xFFFFFF;
                        if (a >= 8 && a < g_ram_size)
                            g_ram[a] = stbox_rfdc.staging[i];
                    }
                    metal_dirty(fdc.dma_addr & 0xFFFFFF, bytes);
                    fdc.dma_addr += bytes;
                    if (fdc.sector_count >= stbox_rfdc.xferred)
                        fdc.sector_count -= stbox_rfdc.xferred;
                    else
                        fdc.sector_count = 0;
                }
                fdc_intrq();
            } else if (g_total_cyc >= g_rfdc_next_kick && stbox_cpu_kick) {
                g_rfdc_next_kick = g_total_cyc + RFDC_KICK_CYC;
                stbox_rfdc.kick = 1;
                stbox_cpu_kick();
            }
        }

        /* STE blitter: 16 bus accesses per slice = 64 guest cycles at the
         * chip's 4 cycles/access. HOG mode holds the CPU off the bus for the
         * duration; shared mode interleaves it with a CPU slice. Either way
         * the host work per pass stays one bounded unit. */
        int ran = 0;
        if (blit_on() && stbox_blit_busy()) {
            int acc = stbox_blit_step(SLICE_CYC / 4);
            ran = acc * 4;
            if (stbox_blit_hog() || acc == 0) {
                if (ran <= 0) ran = SLICE_CYC;
                goto blitted;                     /* CPU halted this slice */
            }
        }
        {
            /* end the slice at the next video or timer event, so the
             * interrupt it raises is taken at the next instruction */
            uint32_t budget = SLICE_CYC;
            uint32_t ev = g_next_line_cyc;
            const uint32_t tb = tb_due();
            if (tb < ev) ev = tb;
            if (!g_vbl_done && VBL_CYC < ev) ev = VBL_CYC;
            ev = ev > g_frame_cyc ? ev - g_frame_cyc : 1;
            if (ev < budget) budget = ev;
            const uint32_t mt = mfp_cycles_to_next();
            if (mt < budget) budget = mt ? mt : 1;
            {   /* guest time at this slice: host time at the burst minus
                 * the cycles still owed (PSG timestamps) */
                int64_t owed = g_cyc_debt_fp >> 32;
                uint64_t back = owed > 0 ? (((uint64_t)owed * g_tpc_fp) >> 32) : 0;
                g_psg_t0 = now > back ? now - back : 0;
                if (owed < 0) g_psg_t0 = now + ((((uint64_t)-owed) * g_tpc_fp) >> 32);
            }
            g_in_exec = g_in_exec_irq = g_psg_in_exec = 1;
            g_hook_last = 0;
            /* budget is bus cycles; at 16 MHz the CPU gets two clocks
             * for each (g_cpu_shift) */
            int cpu = m68k_execute((int)(budget << g_cpu_shift));
            g_in_exec = g_in_exec_irq = g_psg_in_exec = 0;
            if (cpu <= 0) cpu = (int)(budget << g_cpu_shift);
            else if (g_wait4 > 0)
                cpu += (g_hook_last - cpu) & 3;   /* the last one's pad */
            if ((cpu >> g_cpu_shift) > SLICE_CYC * 2) g_stat_overrun++;
            cpu += g_cpu_rem;
            g_cpu_rem = cpu & ((1 << g_cpu_shift) - 1);
            ran += cpu >> g_cpu_shift;
        }
    blitted:
        g_cyc_debt_fp -= (int64_t)ran << 32;
        g_total_cyc += (uint32_t)ran;
        g_stat_cyc += (uint32_t)ran << g_cpu_shift;  /* CPU clocks/s:
                                               the box's MHz as it runs */

        if (dbg_on()) {
            uint32_t pc = (uint32_t)m68k_get_reg(NULL, M68K_REG_PC);
            stbox_dbg_pc = pc;
            if (pc < stbox_dbg_pc_lo) stbox_dbg_pc_lo = pc;
            if (pc > stbox_dbg_pc_hi) stbox_dbg_pc_hi = pc;
        }

        mfp_advance((uint32_t)ran);
        if (g_ste && !ste_nodma()) dma_advance((uint32_t)ran);

        /* scanline / frame bookkeeping: line ends (capture, HBL), the
         * Timer B pulse, the frame end (publish, VBL) */
        g_frame_cyc += (uint32_t)ran;
        video_advance();

        g_stat_slices++;
        if (g_halted) break;
        if ((g_cyc_debt_fp >> 32) < SLICE_CYC) { g_stat_debtstop++; break; }
        if (!g_slice_cap_ticks) break;              /* cap 0: one slice/pass */
#if defined(__aarch64__)
        uint64_t tnow;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(tnow));
        g_stat_slice_ticks += tnow - now;           /* cumulative, see below */
        if (tnow - now >= g_slice_cap_ticks) { g_stat_capstop++; break; }
#elif defined(STBOX_HARNESS_UNCAPPED)
        ;                                           /* harness: debt stops it */
#else
        break;                                      /* no arch timer: 1/pass */
#endif
    }

    /* once-a-second stats rollover (arch timer, no syscalls) */
    if (now >= g_stat_next) {
        g_stat_cps = g_stat_cyc;
        g_stat_cyc = 0;
        g_pub_calls = g_stat_calls; g_pub_slices = g_stat_slices;
        g_pub_capstop = g_stat_capstop; g_pub_debtstop = g_stat_debtstop;
        /* g_stat_slice_ticks sums (t - entry) at each loop check, so it is
         * an upper bound on burst time; divide by checks for a mean */
        uint32_t chk = g_stat_capstop + (g_stat_slices - g_stat_calls > 0 ? g_stat_slices - g_stat_calls : 0);
        g_pub_slice_ns = chk ? (uint32_t)((g_stat_slice_ticks * 1000000000ull / g_cntfrq) / chk) : 0;
        g_stat_calls = g_stat_slices = g_stat_capstop = g_stat_debtstop = 0;
        g_stat_slice_ticks = 0;
        g_stat_next = now + g_cntfrq;
    }
}
