/* beam_clock.h - where the real ST beam is, for the CPU thread (see beam_clock.c)
 *
 *   ipl_task    bc_vbl_sighting()   the GLUE's level-4 line came on
 *   CPU thread  bc_poll()           every governor check outside a handler:
 *                                   takes in the sightings, and once a frame,
 *                                   mid-display, reads the real video counter
 *               bc_de_end()         when the display enable last ended
 *               bc_counter_advance()  bytes the counter fetched between two ticks
 *
 * Independent of the HDMI mirror: works with the native Shifter only.
 */
#ifndef BEAM_CLOCK_H
#define BEAM_CLOCK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* arch-timer ticks (cntvct) and their rate; any host: CLOCK_MONOTONIC ns */
static inline uint64_t bc_ticks(void)
{
#if defined(__aarch64__) && !defined(BC_TEST)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    extern uint64_t bc_ticks_host(void);
    return bc_ticks_host();
#endif
}

static inline double bc_tick_hz(void)
{
#if defined(__aarch64__) && !defined(BC_TEST)
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? (double)f : 54000000.0;
#else
    return 1e9;
#endif
}

/* ---- ipl_task ---------------------------------------------------------- */
void bc_vbl_sighting(void);

/* ---- CPU thread -------------------------------------------------------- */
extern volatile uint32_t bc_sight_w;   /* sightings written (ipl_task)     */
extern uint32_t          bc_sight_r;   /* ... taken in                     */
extern uint64_t          bc_next;      /* next counter read due (ticks)    */
void bc_poll_slow(uint64_t now);

/* the governor's check, outside interrupt handlers: one clock read and two
 * compares unless there is something to do */
static inline void bc_poll(void)
{
    const uint64_t now = bc_ticks();
    if (now >= bc_next || bc_sight_w != bc_sight_r)
        bc_poll_slow(now);
}

/* the tick the display enable last ended at or before t (cycle 376 / 372
 * of this line or the one before) and ticks per ST cycle. 0 = no model:
 * no 50/60 Hz lock, or no counter read accepted in the last 0.5 s */
int bc_de_end(uint64_t t, double *de, double *tc);

/* bytes the video counter advanced from tick t0 to t1 by the nominal
 * geometry (display enable on lines 63..262 / 34..233, cycles 56..376 /
 * 52..372; 2 bytes per 4 cycles). -1 = unknown: no model, a counter
 * reload in between, or more than two lines apart */
int bc_counter_advance(uint64_t t0, uint64_t t1);

/* the low byte of the video counter's offset from the screen base at tick
 * t by the nominal geometry, as a 68000 read at t sees it (the counter of
 * 8 cycles before the access - Hatari, Video_CalculateAddress). -1 = no
 * model, or t before this frame's first line */
int bc_counter_lo(uint64_t t);

/* where the real beam is at tick t: line of the frame (display enable on
 * 63..262 / 34..233, as above) and ST cycle into it. 0 = no model */
int bc_where(uint64_t t, int *line, int *cyc);

/* 50 / 60 when locked, else 0 */
int bc_locked_hz(void);
/* the frame's first display line (63 / 34; 34 at 50 Hz with the top border open) */
int bc_first_line(void);

/* Timer B events (event-count mode: one per display line, 24 cycles after
 * its display enable ends - Hatari's TIMERB_VIDEO_CYCLE_OFFSET) between
 * ticks t0 and t1: how many in (t0, t1], negative when t1 < t0. Lines
 * 63..262 / 34..233. *ok = 0 without a calibrated model. */
int bc_tb_events(uint64_t t0, uint64_t t1, int *ok);

/* KEEP THE HDMI RENDER OFF THE BOTTOM BORDER (et4000.c's display thread).
 * The render thread's once-a-frame work (the mirror's canvas, the copy to
 * the DRM buffer) slowed the CPU thread enough to put a beam-timed border
 * switch a line late whenever it fell on the bottom border's lines - the
 * HDMI at 50.000 Hz against the ST's 50.052 drifted across them once every
 * 19.2 s. bc_guard_begin() waits, at most a few ms, until starting work
 * that long cannot overlap lines L_end-2 .. L_end+1 (L_end = the last
 * display line, 262 / 233); bc_guard_end() measures the work for next
 * time. Nothing without a calibrated beam. PISTORM_HDMI_BEAM_GUARD=0: off. */
void bc_guard_begin(void);
void bc_guard_end(void);
/* the decision alone: ST cycles to wait before work of work_cyc cycles may
 * start at (line, cyc) of a cls Hz frame; 0 = go now */
int bc_guard_delay_cyc(int line, int cyc, int cls, int work_cyc);
/* the board's 68000 clock in Hz, measured: cycles per frame (160256 at
 * 50 Hz, 133604 at 60) over the frame period. 0 until calibrated. A PAL ST
 * runs at 8.021247 MHz (32.084988 MHz / 4), not 8 MHz. */
double bc_cpu_hz(void);

#ifdef __cplusplus
}
#endif

#endif
