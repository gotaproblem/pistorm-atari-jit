/* SPDX-License-Identifier: MIT
 *
 * stbox_psg.c - the sandbox's YM2149, ym2149.c's pattern one door down:
 * core 3 pushes timestamped register writes into a lock-free ring (arch-
 * timer ticks - reading CNTVCT is register access, so the admission rule
 * holds), and a second emu2149 instance renders them in an SDL3 stream
 * bound to the same device as ST/STE sound, MP3 and vidplay. SDL mixes
 * everything; the main machine's PSG and the box's PSG coexist.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdatomic.h>

#include <SDL3/SDL.h>

#include "stbox.h"
#include "../audio/dmasnd.h"
#include "../audio/emu2149.h"
#include "../psctrl/psctrl_tunables.h"     /* pst_ym_lag_ms, shared with ym2149.c */

#define YM_CLOCK 2000000u
#define YM_RATE  250000u
#define STEP_NS  (1000000000ull / YM_RATE)

/* ring lives in stbox.c (producer side); we are the consumer */
extern stbox_psg_ev stbox_psg_ring[STBOX_PSG_RING];
extern volatile unsigned stbox_psg_head;
extern volatile unsigned stbox_psg_tail;
extern volatile unsigned stbox_psg_drops;

/* DIAGNOSTICS (env, read at start):
 *   PISTORM_STBOX_PSG_TAP=path   the rendered output, S16LE mono 250 kHz
 *   PISTORM_STBOX_PSG_LOG=path   every applied write (tick, reg, value,
 *     how late it was applied in us) and once a second a summary line:
 *     writes pushed, applied, lost to a full ring, ring fill, callbacks,
 *     frames rendered, render clock minus "now" in ms, the latest write
 *     applied in ms, the clock source */
static FILE *g_tap, *g_log;
static unsigned g_l_cb, g_l_app, g_l_head0, g_l_drop0;
static uint64_t g_l_frames, g_l_next;
static double   g_l_late_max;

static PSG *g_psg;
static SDL_AudioStream *g_stream;
static atomic_int g_on;
static uint64_t g_render_t;            /* ns, lags wall clock          */
static uint64_t g_lag_ns = 100000000ull;   /* = pst_ym_lag_ms, read per callback */
static int32_t  g_dc_acc;
static uint64_t g_tick_num, g_tick_den;   /* ticks -> ns conversion    */

/* Arch-timer ticks to ns WITHOUT overflowing. The plain t * 1e9 / freq
 * wraps 2^64 once t passes 1.8e10 ticks - 341 s after the Pi boots at
 * 54 MHz, i.e. always in practice - so "now" was a sawtooth with a 341 s
 * period. At each wrap the render clock was reset to near zero while the
 * queued register writes still carried pre-wrap times; the renderer
 * waits for the oldest one before it applies anything newer, so it
 * waited ~5.7 minutes, the 1024-entry ring filled, and every later write
 * was dropped: silence, or the last note held - the box's sound died a
 * few minutes into any game, over and over. Whole seconds and the
 * remainder separately keep every intermediate below 2^64. */
static uint64_t ticks_to_ns(uint64_t t)
{
    return (t / g_tick_den) * g_tick_num +
           (t % g_tick_den) * g_tick_num / g_tick_den;
}

uint64_t (*stbox_psg_clock)(void);
uint64_t stbox_psg_clock_hz;

static uint64_t now_ns(void)
{
    uint64_t t;
    if (stbox_psg_clock)
        t = stbox_psg_clock();
    else
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    return ticks_to_ns(t);
}

static void SDLCALL stbox_psg_feed(void *ud, SDL_AudioStream *stream,
                                   int additional, int total)
{
    (void)ud; (void)total;
    if (!g_psg || additional <= 0)
        return;
    int frames = (additional + (int)sizeof(int16_t) - 1) / (int)sizeof(int16_t);

    /* The main machine's YM clock discipline (ym2149.c, measured there on
     * a digidrum capture): never slam the render clock back - the old
     * "render_t > now -> now - lag" reset fought SDL's bursty queue refill
     * in a ~1 Hz limit cycle and warped event application by 5-20 ms, the
     * audible stutter on a sample player (Turrican II in the box). Slew
     * toward now - lag by at most 0.5% of the callback's span; jump only on
     * the first call or a gross (>1 s) desync. Lag = pst_ym_lag_ms (default
     * 100 ms, field-verified clean; 30 ms here sat inside SDL's ~25 ms pull
     * bursts plus the box's own up-to-a-VBL pacing debt). */
    {
        long ms = pst_ym_lag_ms;
        if (ms < 5) ms = 5;
        if (ms > 200) ms = 200;
        g_lag_ns = (uint64_t)ms * 1000000ull;
    }
    uint64_t now = now_ns();
    /* a clock that went back (METAL: the box's cold reset starts its
     * cycle count again from 0) - start the render clock over */
    static uint64_t prev_now;
    if (now < prev_now) g_render_t = 0;
    prev_now = now;
    uint64_t target = (now > g_lag_ns) ? now - g_lag_ns : 0;
    /* A render clock past "now" itself (more than the lag ahead) plays
     * every write the moment it arrives, bunched per callback - clicks
     * instead of a tune. It happens when the clock stood still while we
     * rendered: METAL's box clock is 0 through the start-up calibration
     * and lock, and at 0.5% a callback the slew took minutes to win back
     * the few hundred ms. Jump then, as for a gross desync. */
    if (g_render_t == 0 || g_render_t > now ||
        (g_render_t > target ? g_render_t - target
                             : target - g_render_t) > 1000000000ull) {
        g_render_t = target;
    } else {
        int64_t diff = (int64_t)target - (int64_t)g_render_t;
        int64_t max_slew = (int64_t)((uint64_t)frames * STEP_NS) / 200;
        if (diff >  max_slew) diff =  max_slew;
        if (diff < -max_slew) diff = -max_slew;
        g_render_t += diff;
    }

    unsigned t_idx = stbox_psg_tail;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    unsigned h_idx = stbox_psg_head;

    int16_t buf[1024];
    int n = 0;
    while (frames-- > 0) {
        while (t_idx != h_idx &&
               ticks_to_ns(stbox_psg_ring[t_idx & (STBOX_PSG_RING - 1)].ticks)
                   <= g_render_t) {
            stbox_psg_ev *e = &stbox_psg_ring[t_idx & (STBOX_PSG_RING - 1)];
            PSG_writeReg(g_psg, e->reg, e->val);
            if (g_log) {
                const double late = (double)(int64_t)(g_render_t - ticks_to_ns(e->ticks)) / 1000.0;
                if (late > g_l_late_max) g_l_late_max = late;
                g_l_app++;
                fprintf(g_log, "W %llu %u %02x %.0f\n", (unsigned long long)e->ticks, e->reg, e->val, late);
            }
            t_idx++;
        }
        int32_t s = PSG_calc(g_psg);
        g_dc_acc += ((s << 12) - g_dc_acc) >> 12;
        s -= g_dc_acc >> 12;
        buf[n++] = (int16_t)s;
        if (n == (int)(sizeof(buf) / sizeof(buf[0]))) {
            if (g_tap) fwrite(buf, sizeof(int16_t), (size_t)n, g_tap);
            SDL_PutAudioStreamData(stream, buf, n * (int)sizeof(int16_t));
            n = 0;
        }
        g_render_t += STEP_NS;
    }
    if (n) {
        if (g_tap) fwrite(buf, sizeof(int16_t), (size_t)n, g_tap);
        SDL_PutAudioStreamData(stream, buf, n * (int)sizeof(int16_t));
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    stbox_psg_tail = t_idx;

    if (g_log) {
        g_l_cb++;
        g_l_frames += (uint64_t)((additional + 1) / 2);
        uint64_t wall;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(wall));
        uint64_t frq;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        if (!g_l_next) g_l_next = wall + frq;
        if (wall >= g_l_next) {
            const unsigned h = stbox_psg_head, d = stbox_psg_drops;
            fprintf(g_log, "S pushed %u applied %u dropped %u ring %u callbacks %u frames %llu "
                           "render-now %.1f ms latest %.1f ms clock %s now %llu\n",
                    h - g_l_head0, g_l_app, d - g_l_drop0, h - t_idx, g_l_cb,
                    (unsigned long long)g_l_frames,
                    ((double)(int64_t)(g_render_t - now)) / 1e6, g_l_late_max / 1000.0,
                    stbox_psg_clock ? "box" : "arch", (unsigned long long)(stbox_psg_clock ? stbox_psg_clock() : wall));
            fflush(g_log);
            g_l_head0 = h; g_l_drop0 = d; g_l_app = 0; g_l_cb = 0; g_l_frames = 0; g_l_late_max = -1e18;
            g_l_next += frq;
        }
    }
}

int stbox_psg_start(void)
{
    if (atomic_load(&g_on))
        return 0;
    SDL_AudioDeviceID dev = (SDL_AudioDeviceID)dmasnd_device_id();
    if (!dev) {
        fprintf(stderr, "[STBOX] no SDL audio device - box is silent\n");
        return -1;
    }
    uint64_t frq = stbox_psg_clock_hz;
    if (!stbox_psg_clock || !frq)
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 54000000ull;
    g_tick_num = 1000000000ull;
    g_tick_den = frq;

    g_psg = PSG_new(YM_CLOCK, YM_RATE);
    if (!g_psg) return -1;
    PSG_setVolumeMode(g_psg, 1);
    PSG_reset(g_psg);

    SDL_AudioSpec dst;
    if (!SDL_GetAudioDeviceFormat(dev, &dst, NULL)) {
        dst.format = SDL_AUDIO_S16LE; dst.channels = 2; dst.freq = 48000;
    }
    SDL_AudioSpec src = { SDL_AUDIO_S16, 1, (int)YM_RATE };
    g_stream = SDL_CreateAudioStream(&src, &dst);
    if (!g_stream) {
        PSG_delete(g_psg); g_psg = NULL;
        return -1;
    }
    SDL_SetAudioStreamGetCallback(g_stream, stbox_psg_feed, NULL);
    if (!SDL_BindAudioStream(dev, g_stream)) {
        SDL_DestroyAudioStream(g_stream); g_stream = NULL;
        PSG_delete(g_psg); g_psg = NULL;
        return -1;
    }
    g_render_t = 0;
    {
        const char *e = getenv("PISTORM_STBOX_PSG_TAP");
        if (e && *e) g_tap = fopen(e, "wb");
        e = getenv("PISTORM_STBOX_PSG_LOG");
        if (e && *e && (g_log = fopen(e, "w"))) {
            fprintf(g_log, "PSG start: clock %s %llu Hz, device %s %d ch %d Hz, lag %ld ms\n",
                    stbox_psg_clock ? "box" : "arch", (unsigned long long)frq,
                    SDL_GetAudioFormatName(dst.format), dst.channels, dst.freq, (long)pst_ym_lag_ms);
            g_l_head0 = stbox_psg_head; g_l_drop0 = stbox_psg_drops; g_l_late_max = -1e18;
        }
    }
    atomic_store(&g_on, 1);
    STBOX_DBG("[STBOX] PSG -> SDL mixer ready\n");
    return 0;
}

void stbox_psg_stop(void)
{
    if (!atomic_load(&g_on))
        return;
    atomic_store(&g_on, 0);
    SDL_UnbindAudioStream(g_stream);       /* device lock: callback done */
    SDL_DestroyAudioStream(g_stream);
    g_stream = NULL;
    PSG_delete(g_psg);
    g_psg = NULL;
    stbox_psg_tail = stbox_psg_head;       /* drop anything queued */
}
