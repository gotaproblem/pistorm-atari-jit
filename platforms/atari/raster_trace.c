/*
 * raster_trace.c - where on the REAL screen a palette write lands
 *
 * For raster effects on the Shifter output (sky bands, Timer B colour
 * splits): every write to $FF8240-$FF825E is logged with the time and the
 * real Shifter's video address counter ($FF8205/07/09) read straight after
 * it - so the log says which screen line the colour actually changed on.
 * Every interrupt the CPU takes is logged too (level 4 = VBL, 6 = MFP:
 * Timer B lives there), and at each VBL the screen base ($FF8201/03) and
 * the real MFP's Timer B control and current count ($FFFA1B/$FFFA21 -
 * reading the data register returns the running counter). Guest writes
 * to Timer B's registers and to the MFP interrupt registers are logged
 * with the video counter too, so a raster chain that starts on the wrong
 * line shows where its count came from.
 * Bands that jump show up as the same write landing on different lines
 * from frame to frame; tools/raster-trace/analyse.py prints that.
 *
 *   PISTORM_RASTER_TRACE=/home/pistorm/raster.txt   on, writes the file
 *                                                   when the emulator stops
 * Guest reads of Timer B's data register ($FFFA21) are logged too (R): a
 * handler that waits for the next line by polling it shows which count
 * its first read found, so a poll that started after the line it was
 * waiting for had already ended (and so waited one line more) is seen.
 *
 *   PISTORM_RASTER_VCOUNT=1                         also read the real video
 *       counter at each palette/MFP write and Timer B at each VBL. Those are
 *       bus reads inside the guest's handlers: a game whose handlers nest
 *       (Shadow of the Beast II) crashed with them on. Off by default: the
 *       timing - IPL seen, interrupt taken, colour written - needs none.
 *
 * Off costs one load of a zero flag at each palette write and interrupt.
 * On, each palette write costs three bus reads (~2-3 us) - small against a
 * 64 us line, and the same for every write, so the spread it measures is
 * the emulator's, not the trace's. The buffer is a ring holding the most
 * recent 2M events (about 30 s of a busy raster screen with sample music):
 * stop the emulator while the screen of interest is showing and the trace
 * ends on it, however long the game took to get there.
 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#include "platforms/atari/raster_trace.h"
#include "platforms/atari/video/beam_clock.h"

uint8_t ps_read_8(uint32_t address);          /* gpio/ps_protocol.c */

/* Timer B window counters, kept by the CPU thread's bus lock path
 * (gpio/ps_protocol.c) while ps_rt_win is set; arch-timer ticks */
extern volatile int ps_rt_win;
extern uint64_t ps_rt_bus_n, ps_rt_bus_ticks, ps_rt_bus_max, ps_rt_yield_ticks,
                ps_rt_gap_max, ps_rt_last_end;
uint64_t ps_rt_now(void);
uint64_t pistorm_guest_clocks(void);          /* cpu/events.cpp */
uint32_t pistorm_cur_pc(void);                /* cpu/newcpu.cpp */

/* events, 16 bytes each: 64 MB. 2M (32 MB) held 45 s of Jim Power's level
 * (44k events a second); the regression play traces a minute of it. Only
 * allocated with PISTORM_RASTER_TRACE set. */
#define RT_MAX (1u << 22)

typedef struct {
    uint64_t t;                               /* arch timer ticks      */
    uint8_t  kind;                            /* 'P' palette, 'I' irq, 'M' MFP write */
    uint8_t  a;                               /* P: index  I: level  M: reg ($FFFAxx) */
    uint16_t v;                               /* P/M: value  I(4): TBCR<<8 | TBDR count */
    uint32_t c;                               /* P/M: video counter, I(4): screen base */
} rt_ev_t;

volatile int rt_on;
static int rt_vc;                           /* 1 = read the real counters (bus) */
static rt_ev_t *rt_buf;
static rt_ev_t *rt_last_irq;               /* gets its vector after the IACK */
static uint64_t rt_irq6_t;                  /* when the last level-6 was taken */
static uint64_t rt_win_ticks;               /* 100 us in arch-timer ticks      */
static volatile uint64_t rt_n;            /* events ever logged */
static uint64_t rt_w_t0, rt_w_clk0, rt_w_gov;  /* the open Timer B window */
static const char *rt_path;
static int rt_from_mark;                    /* PISTORM_RASTER_FROM_MARK */

static inline uint64_t rt_ticks(void)
{
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

static inline uint64_t rt_hz(void)
{
#if defined(__aarch64__)
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 54000000ull;
#else
    return 1;
#endif
}

__attribute__((constructor)) static void rt_init(void)
{
    rt_path = getenv("PISTORM_RASTER_TRACE");
    if (!rt_path || !*rt_path)
        return;
    rt_buf = (rt_ev_t *)calloc(RT_MAX, sizeof *rt_buf);
    if (!rt_buf) {
        fprintf(stderr, "[RASTER] no memory for the trace - off\n");
        return;
    }
    /* Every page touched now. calloc hands back untouched zero pages, and
     * the first event into each new 4 KB page took a page fault in the
     * thread that logged it - several us, every 256 events. Defender
     * (5 Dec 2026): its 50 Hz border write measured 7-25 us instead of
     * 0.7 in 2.7% of frames, in the trace's own bookkeeping around it. */
    {
        volatile uint8_t *p = (volatile uint8_t *)rt_buf;
        const size_t n = (size_t)RT_MAX * sizeof *rt_buf;
        for (size_t o = 0; o < n; o += 4096)
            p[o] = 0;
    }
    {
        const char *v = getenv("PISTORM_RASTER_VCOUNT");
        /* 1: read the real counter after each write (3 bus reads - which
         *    MOVE the guest's timing: Jim Power's bands were steady with
         *    them and jittered without, 22 Nov 2026);
         * 2: the beam model's counter at the write's time, no bus access */
        rt_vc = !v ? 0 : *v == '1' ? 1 : *v == '2' ? 2 : 0;
    }
    {
        /* PISTORM_RASTER_FROM_MARK=1: record nothing until rt_start() -
         * the regression input script calls it at its "mark play", so
         * the trace (and the cost of its video counter reads) covers the
         * gameplay only, not the menus and the loading before it */
        const char *m = getenv("PISTORM_RASTER_FROM_MARK");
        rt_from_mark = m && *m == '1';
    }
    rt_on = !rt_from_mark;
    fprintf(stderr, "[RASTER] tracing palette writes and interrupts -> %s "
                    "(written when the emulator stops)%s%s\n", rt_path,
            rt_vc == 1 ? "; reading the video counter at each write (bus reads)"
            : rt_vc == 2 ? "; the beam model's video counter at each write (no bus reads)"
                         : "; no bus reads",
            rt_from_mark ? "; from the input script's mark on" : "");
}

void rt_start(void)
{
    if (!rt_buf || rt_on)
        return;
    rt_on = 1;
    fprintf(stderr, "[RASTER] recording from here\n");
}

/* Several threads log: the CPU thread (palette, interrupts, MFP writes,
 * governor waits) and ipl_task (IPL levels it sees). Slots are claimed
 * atomically from a ring; the dump runs after the emulator has stopped. */
static inline rt_ev_t *rt_slot(void)
{
    uint64_t n = __atomic_fetch_add(&rt_n, 1u, __ATOMIC_RELAXED);

    return &rt_buf[n & (RT_MAX - 1u)];
}

/* two adjacent slots: an event and its K (guest clock, pc) record */
static inline rt_ev_t *rt_slot2(void)
{
    uint64_t n = __atomic_fetch_add(&rt_n, 2u, __ATOMIC_RELAXED);

    if (((n + 1u) & (RT_MAX - 1u)) < (n & (RT_MAX - 1u)))
        return NULL;                          /* would wrap: drop this one */
    return &rt_buf[n & (RT_MAX - 1u)];
}

static inline void rt_k(rt_ev_t *k, uint64_t t)
{
    uint64_t clk = pistorm_guest_clocks();
    uint32_t pc = pistorm_cur_pc();
    k->t = t;
    k->kind = 'K';
    k->a = (uint8_t)(pc >> 16);
    k->v = (uint16_t)pc;
    k->c = (uint32_t)clk;
}

/* four adjacent slots (the W record), so no other thread's event lands
 * inside it */
static inline rt_ev_t *rt_slot4(void)
{
    uint64_t n = __atomic_fetch_add(&rt_n, 4u, __ATOMIC_RELAXED);

    if (((n + 3u) & (RT_MAX - 1u)) < (n & (RT_MAX - 1u)))
        return NULL;                          /* would wrap: drop this one */
    return &rt_buf[n & (RT_MAX - 1u)];
}

static uint32_t rt_ns(uint64_t ticks)
{
    uint64_t ns = ticks * 1000000000ull / rt_hz();
    return ns > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ns;
}

static uint16_t rt_ns16(uint64_t ticks)
{
    uint32_t ns = rt_ns(ticks);
    return ns > 0xFFFFu ? 0xFFFFu : (uint16_t)ns;
}

/* Timer B taken: from here to its colour write, time the CPU thread */
static void rt_win_open(uint64_t t)
{
    ps_rt_bus_n = ps_rt_bus_ticks = ps_rt_bus_max = 0;
    ps_rt_yield_ticks = ps_rt_gap_max = 0;
    ps_rt_last_end = t;
    rt_w_t0 = t;
    rt_w_gov = 0;
    rt_w_clk0 = pistorm_guest_clocks();
    __atomic_store_n(&ps_rt_win, 1, __ATOMIC_RELAXED);
}

/* the colour write: one W record of four slots -
 *   W  total_ns  guest_clocks  bus_n  bus_ns  bus_max_ns  yield_ns  gap_max_ns  gov_ns */
static void rt_win_close(void)
{
    uint64_t now = ps_rt_now();
    uint64_t clk = pistorm_guest_clocks() - rt_w_clk0;
    rt_ev_t *e;

    __atomic_store_n(&ps_rt_win, 0, __ATOMIC_RELAXED);
    if (now - ps_rt_last_end > ps_rt_gap_max)
        ps_rt_gap_max = now - ps_rt_last_end;
    if (!(e = rt_slot4()))
        return;
    e[0].t = now; e[0].kind = 'W'; e[0].a = 0;
    e[0].v = (uint16_t)(clk > 0xFFFFu ? 0xFFFFu : clk);
    e[0].c = rt_ns(now - rt_w_t0);
    e[1].t = now; e[1].kind = 'w'; e[1].a = 1;
    e[1].v = (uint16_t)(ps_rt_bus_n > 0xFFFFu ? 0xFFFFu : ps_rt_bus_n);
    e[1].c = rt_ns(ps_rt_bus_ticks);
    e[2].t = now; e[2].kind = 'w'; e[2].a = 2;
    e[2].v = rt_ns16(ps_rt_bus_max);
    e[2].c = rt_ns(ps_rt_yield_ticks);
    e[3].t = now; e[3].kind = 'w'; e[3].a = 3;
    e[3].v = rt_ns16(ps_rt_gap_max);
    e[3].c = rt_w_gov > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)rt_w_gov;
}

static uint32_t rt_vcount_at(uint64_t t)
{
    if (rt_vc == 2) {
        uint32_t c;
        return bc_model_counter(t, &c) ? c : 0xFFFFFFFFu;
    }
    return ((uint32_t)ps_read_8(0x00FF8205u) << 16) |
           ((uint32_t)ps_read_8(0x00FF8207u) << 8) |
            (uint32_t)ps_read_8(0x00FF8209u);
}

void rt_palette_slow(unsigned idx, uint16_t val)
{
    rt_ev_t *e;

    if (ps_rt_win)
        rt_win_close();
    e = rt_slot();

    if (!e)
        return;
    e->t = rt_ticks();
    e->kind = 'P';
    e->a = (uint8_t)idx;
    e->v = val;
    e->c = rt_vc ? rt_vcount_at(e->t) : 0xFFFFFFFFu;
}

void rt_irq_slow(int level)
{
    rt_ev_t *e = level == 6 ? rt_slot2() : rt_slot();

    if (!e)
        return;
    e->t = rt_ticks();
    if (level == 6)
        rt_k(e + 1, e->t);
    e->kind = 'I';
    e->a = (uint8_t)level;
    e->v = 0;
    e->c = 0;
    rt_last_irq = level == 4 ? NULL : e;
    if (level == 4 && rt_vc == 2) {
        /* no bus reads: the base the guest wrote, Timer B's control as the
         * hub holds it; count and AER unknown (0) */
        extern uint8_t mfp_hub_tbcr(void);
        e->c = bc_guest_base() & 0xFFFF00u;
        e->v = (uint16_t)((uint16_t)mfp_hub_tbcr() << 8);
    } else if (level == 4 && rt_vc) {
        /* the screen base, and in its low byte (always 0 on an ST)
         * AER: its bit 3 says whether Timer B's event count fires at the
         * end of each line's display (0, TOS) or at its start (1) */
        e->c = ((uint32_t)ps_read_8(0x00FF8201u) << 16) |
               ((uint32_t)ps_read_8(0x00FF8203u) << 8) |
                (uint32_t)ps_read_8(0x00FFFA03u);
        e->v = (uint16_t)(((uint16_t)ps_read_8(0x00FFFA1Bu) << 8) |
                          ps_read_8(0x00FFFA21u));
    }
}

/* the vector the IACK returned, for the interrupt just logged (MFP:
 * $40 + channel - Timer B is $48, Timer A $4D, Timer C $45) */
void rt_irq_vector_slow(unsigned vec)
{
    if (rt_last_irq) {
        rt_last_irq->c = vec & 0xFFFFu;
        if ((vec & 0xFFu) == 0x48u) {      /* Timer B: watch the governor */
            rt_irq6_t = rt_last_irq->t;
            rt_win_open(ps_rt_now());       /* and time it to the colour write */
        }
        rt_last_irq = NULL;
    }
}

/* ipl_task: it now sees IPL level 6 on the bus (before any confirm).
 * Only entries into 6 - the analyser pairs each with the level-6
 * interrupt the CPU then takes; the other levels would only fill the ring. */
void rt_ipl_slow(int level)
{
    rt_ev_t *e;

    if (level != 6)
        return;
    e = rt_slot();
    e->t = rt_ticks();
    e->kind = 'L';
    e->a = (uint8_t)level;
    e->v = 0;
    e->c = 0;
}

/* the governor: a pause of ns, and whether it was skipped because an
 * interrupt handler was running (skipped = 1, ns = what it would have been).
 * Only pauses within 100 us of a Timer B interrupt are logged: the governor
 * checks every ~31 us, and logging them all (first try, 31 Oct 2026) filled
 * the buffer in 30 s, before the game reached its raster screen; within
 * 100 us of every level-6 interrupt is still all of them with an 11 kHz
 * sample timer running. */
void rt_gov_slow(int64_t ns, int skipped)
{
    uint64_t now = rt_ticks();
    rt_ev_t *e;

    if (!rt_win_ticks)
        rt_win_ticks = rt_hz() / 10000u;
    if (ps_rt_win && !skipped && ns > 0)
        rt_w_gov += (uint64_t)ns;
    if (now - rt_irq6_t > rt_win_ticks)
        return;
    if (!(e = rt_slot()))
        return;
    e->t = now;
    e->kind = 'G';
    e->a = (uint8_t)skipped;
    e->v = 0;
    e->c = ns < 0 ? 0u : ns > 0xFFFFFFFFLL ? 0xFFFFFFFFu : (uint32_t)ns;
    if (skipped == 2)                         /* beam-timed handler: signed delay */
        e->c = (uint32_t)(int32_t)(ns < -2000000000LL ? -2000000000LL :
                                   ns > 2000000000LL ? 2000000000LL : ns);
}

void rt_gap_slow(int kind, int64_t ns, uint32_t pc)
{
    rt_ev_t *e;
    if (!(e = rt_slot()))
        return;
    e->t = rt_ticks();
    e->kind = 'H';
    e->a = (uint8_t)((kind & 1) | ((pc >> 16) & 0x7Fu) << 1);
    e->v = (uint16_t)pc;
    e->c = ns < 0 ? 0u : ns > 0xFFFFFFFFLL ? 0xFFFFFFFFu : (uint32_t)ns;
}

/* MFP registers worth seeing for a Timer B raster chain */
static int rt_mfp_reg(uint32_t a)
{
    switch (a) {
    case 0x00FFFA03u:                     /* AER: bit 3 = the edge Timer B counts */
    case 0x00FFFA07u: case 0x00FFFA0Bu: case 0x00FFFA0Fu: case 0x00FFFA13u:
                                          /* IERA IPRA ISRA IMRA (bit 0 = Timer B) */
    case 0x00FFFA17u:                     /* VR (end-of-interrupt mode)        */
    case 0x00FFFA1Bu: case 0x00FFFA21u:   /* TBCR TBDR                          */
        return 1;
    }
    return 0;
}

void rt_vcount_slow(uint32_t raw, uint32_t given, uint32_t dur_ns)
{
    rt_ev_t *e = rt_slot2();
    if (!e)
        return;
    e->t = rt_ticks();
    rt_k(e + 1, e->t);
    e->kind = 'V';
    e->a = (uint8_t)raw;
    e->v = (uint16_t)(given & 0xFFu);
    e->c = dur_ns;
}

void rt_beam_where_slow(int what, uint64_t tg, uint64_t ts)
{
    int l0, c0, l1, c1;
    if (!bc_where(tg, &l0, &c0) || !bc_where(ts, &l1, &c1))
        return;
    rt_ev_t *q = rt_slot();
    q->t = rt_ticks();
    q->kind = 'Y';
    q->a = (uint8_t)what;
    q->v = (uint16_t)l0;
    q->c = (uint32_t)(c0 & 0x3FF) | ((uint32_t)(c1 & 0x3FF) << 10) |
           ((uint32_t)(l1 & 0x3FF) << 20);
}

void rt_sync_slow(uint32_t reg, uint32_t v, uint64_t t_a, uint64_t t_b)
{
    /* a SYNC switch back from 60 Hz: the window the 60 Hz write opened
     * (below) gets its W record first - where the time between the two
     * went: bus accesses, waits for the bus, stretches with none */
    if (reg == 0x0A && (v & 2u) && ps_rt_win)
        rt_win_close();
    rt_ev_t *e = rt_slot2();
    uint64_t pre, bus;
    if (!e)
        return;
    e->t = rt_ticks();
    pre = t_b - t_a;                      /* snoops etc. before the bus write */
    bus = e->t - t_b;                     /* the bus write itself */
    if (pre > 0xFFFFu) pre = 0xFFFFu;
    if (bus > 0xFFFFu) bus = 0xFFFFu;
    e->kind = 'S';
    e->a = (uint8_t)reg;
    e->v = (uint16_t)v;
    e->c = (uint32_t)pre | ((uint32_t)bus << 16);
    rt_k(e + 1, e->t);
    /* a switch to 60 Hz ($FF820A bit 1 clear): time the CPU thread until
     * the switch back (a W record, as for a Timer B window) */
    if (reg == 0x0A && !(v & 2u) && !ps_rt_win)
        rt_win_open(e->t);
    /* 'Q': where the real beam was (the beam model, no bus read) when the
     * bus write started and when it was over - for border switches */
    {
        int l0, c0, l1, c1;
        if (bc_where(t_b, &l0, &c0) && bc_where(e->t, &l1, &c1)) {
            rt_ev_t *q = rt_slot();
            if (q) {
                q->t = e->t;
                q->kind = 'Q';
                q->a = 0;
                q->v = (uint16_t)l0;
                q->c = (uint32_t)(c0 & 0x3FF) | ((uint32_t)(c1 & 0x3FF) << 10) |
                       ((uint32_t)(l1 & 0x3FF) << 20);
            }
        }
    }
}

void rt_mfp_read_slow(uint32_t addr, uint32_t val)
{
    rt_ev_t *e = rt_slot();
    (void)addr;
    if (!e)
        return;
    e->t = rt_ticks();
    e->kind = 'R';
    e->a = 0x21;
    e->v = (uint16_t)(val & 0xFFu);
    e->c = 0;
}

void rt_mfp_slow(uint32_t addr, uint32_t val, int word)
{
    uint32_t a = addr & 0x00FFFFFFu;
    rt_ev_t *e;

    if (word)
        a |= 1u;                          /* the MFP sits on the odd byte */
    if (!rt_mfp_reg(a) || !(e = rt_slot()))
        return;
    e->t = rt_ticks();
    e->kind = 'M';
    e->a = (uint8_t)(a & 0xFFu);
    e->v = (uint16_t)(val & 0xFFu);
    e->c = rt_vc ? rt_vcount_at(e->t) : 0xFFFFFFFFu;
}

void rt_dump(void)
{
    FILE *f;
    uint64_t hz, t0;

    static int dumped;
    if (!rt_buf || !rt_n || dumped)
        return;
    dumped = 1;
    rt_on = 0;
    /* never over an earlier trace: run-pistorm.sh relaunches the emulator
     * with the same environment (Ctrl+Alt+Undo, the reset button), so a
     * session with several boots leaves FILE, FILE.1, FILE.2 ... in order */
    static char path[512];
    snprintf(path, sizeof path, "%s", rt_path);
    for (int n = 1; n < 100 && access(path, F_OK) == 0; n++)
        snprintf(path, sizeof path, "%s.%d", rt_path, n);
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[RASTER] cannot write %s\n", path);
        return;
    }
    hz = rt_hz();
    uint64_t total = rt_n, first = total > RT_MAX ? total - RT_MAX : 0;
    t0 = total ? rt_buf[first & (RT_MAX - 1u)].t : 0;
    {
        /* clock pair for lining the trace up with ftrace (trace_clock
         * mono_raw): an event's mono_raw ns = mono_raw_ns - (cntvct - t) / hz */
        struct timespec ts;
        uint64_t c = rt_ticks();
        clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
        fprintf(f, "# clocks t0 %llu hz %llu cntvct %llu mono_raw_ns %lld\n",
                (unsigned long long)t0, (unsigned long long)hz, (unsigned long long)c,
                (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec);
    }
    fprintf(f, "# raster trace: t_us kind ...\n"
               "#   P idx value video_counter   (palette write, real counter after it)\n"
               "#   I level vector              (interrupt taken, vector from the IACK)\n"
               "#   I 4 screen_base TBCR TBDR AER   (VBL: base, Timer B control and count, AER)\n"
               "#   M FAxx value video_counter  (guest write to an MFP register)\n"
            "#   R FA21 value                (guest read of Timer B's count)\n"
            "#   V raw given ns              (guest read of $FF8209: bus value, value given, bus read time)\n"
               "#   L level                     (ipl_task saw the IPL lines change)\n"
            "#   S 0A|60 value pre_ns bus_ns (guest write to $FF820A / $FF8260, after the bus write)\n"
            "#   K guest_clocks pc           (follows I 6, V and S: the guest's 8 MHz clock count\n"
            "#                               (low 32 bits) and pc at that event)\n"
               "#   Y guest line cyc, bus line cyc (follows a back-dated V: the beam model\n"
               "#                               at the guest's time and at the bus read)\n"
               "#   Q line cyc -> line cyc     (follows S: the real beam, by the beam model,\n"
               "#                               when the bus write started and ended)\n"
               "#   H gap|syncwait ns pc        (CPU thread: time between two governor\n"
               "#                               checks over 20 us / a beam-sync wait\n"
               "#                               over 2 us)\n"
               "#   G wait|skip ns              (governor pause; skip = not taken,\n"
               "#                               an interrupt handler was running)\n"
               "#   G beam ns                   (a Timer B handler put on the beam's clock:\n"
               "#                               the guest starts this far behind)\n"
               "#   W total_ns guest_clocks bus_n bus_ns bus_max_ns yield_ns gap_max_ns gov_ns\n"
               "#                               (Timer B taken -> this colour write, CPU thread:\n"
               "#                               bus accesses, waits for the bus, longest\n"
               "#                               stretch without one, governor pauses)\n");
    for (uint64_t i = first; i < total; i++) {
        const rt_ev_t *e = &rt_buf[i & (RT_MAX - 1u)];
        double us = (double)(e->t - t0) * 1e6 / (double)hz;

        if (e->kind == 'W' && i + 3 < total) {
            const rt_ev_t *b = &rt_buf[(i + 1) & (RT_MAX - 1u)];
            const rt_ev_t *m = &rt_buf[(i + 2) & (RT_MAX - 1u)];
            const rt_ev_t *g = &rt_buf[(i + 3) & (RT_MAX - 1u)];
            fprintf(f, "%.1f W %u %u %u %u %u %u %u %u\n", us, e->c, e->v,
                    b->v, b->c, m->v, m->c, g->v, g->c);
            i += 3;
            continue;
        }
        if (e->kind == 'w')
            continue;
        if (e->kind == 'P' && e->c == 0xFFFFFFFFu)
            fprintf(f, "%.1f P %u %03X -\n", us, e->a, e->v & 0xFFFu);
        else if (e->kind == 'P')
            fprintf(f, "%.1f P %u %03X %06X\n", us, e->a, e->v & 0xFFFu, e->c);
        else if (e->kind == 'M' && e->c == 0xFFFFFFFFu)
            fprintf(f, "%.1f M FA%02X %02X -\n", us, e->a, e->v & 0xFFu);
        else if (e->kind == 'V')
            fprintf(f, "%.1f V %02X %02X %u\n", us, e->a, e->v & 0xFFu, e->c);
        else if (e->kind == 'R')
            fprintf(f, "%.1f R FA%02X %02X\n", us, e->a, e->v & 0xFFu);
        else if (e->kind == 'S')
            fprintf(f, "%.1f S %02X %02X %.0f %.0f\n", us, e->a, e->v & 0xFFu,
                    (double)(e->c & 0xFFFFu) * 1e9 / (double)rt_hz(),
                    (double)(e->c >> 16) * 1e9 / (double)rt_hz());
        else if (e->kind == 'Y')
            fprintf(f, e->a ? "%.1f Y irq line %u cyc %u, now line %u cyc %u\n"
                            : "%.1f Y guest line %u cyc %u, bus line %u cyc %u\n", us, e->v,
                    e->c & 0x3FFu, (e->c >> 20) & 0x3FFu, (e->c >> 10) & 0x3FFu);
        else if (e->kind == 'Q')
            fprintf(f, "%.1f Q line %u cyc %u -> line %u cyc %u\n", us, e->v,
                    e->c & 0x3FFu, (e->c >> 20) & 0x3FFu, (e->c >> 10) & 0x3FFu);
        else if (e->kind == 'K')
            fprintf(f, "%.1f K %u %06X\n", us, e->c, ((uint32_t)e->a << 16) | e->v);
        else if (e->kind == 'L')
            fprintf(f, "%.1f L %u\n", us, e->a);
        else if (e->kind == 'G' && e->a == 2)
            fprintf(f, "%.1f G beam %d\n", us, (int32_t)e->c);
        else if (e->kind == 'G')
            fprintf(f, "%.1f G %s %u\n", us, e->a ? "skip" : "wait", e->c);
        else if (e->kind == 'H')
            fprintf(f, "%.1f H %s %u %06X\n", us, (e->a & 1) ? "syncwait" : "gap", e->c,
                    ((uint32_t)(e->a >> 1) << 16) | e->v);
        else if (e->kind == 'M')
            fprintf(f, "%.1f M FA%02X %02X %06X\n", us, e->a, e->v & 0xFFu, e->c);
        else if (e->a == 4 && !rt_vc)
            fprintf(f, "%.1f I 4\n", us);
        else if (e->a == 4)
            fprintf(f, "%.1f I 4 %06X %02X %02X %02X\n", us, e->c & 0xFFFF00u,
                    e->v >> 8, e->v & 0xFFu, e->c & 0xFFu);
        else
            fprintf(f, "%.1f I %u %02X\n", us, e->a, e->c & 0xFFu);
    }
    fclose(f);
    fprintf(stderr, "[RASTER] last %llu of %llu events written to %s\n",
            (unsigned long long)(total - first), (unsigned long long)total, path);
}
