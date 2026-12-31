// SPDX-License-Identifier: MIT
//
// PSCTRL idle: the share of TIME the guest spent in STOP (PS_JIT_IDLE_X10).
//
// It used to be STOP's share of the CYCLES. The STOP loop puts cycles on the
// clock some 15 times slower than compiled code does (Pi 4: ~215 MHz against
// ~3500), so what the guest did when awake was weighted by how fast that
// code happened to run: the idle APJ-OS desktop wandered between 22 and 30 %
// busy with the same 17 % of the time spent awake.
//
// The loop takes the same time every turn, so time in STOP is turns / rate.
// The rate is learned, not assumed: besides its 500 ms window the sampler
// looks at a 1 ms one, and about half of those hold nothing but STOP when the
// guest is idle. They run at one of two speeds 3.6 % apart (27 or 28 ARM
// clocks a turn, logged on a Pi 4), so the rate follows the looks that are
// near the top instead of being the fastest ever seen. Nothing is added to
// the CPU thread.
//
// Awake is not the same as computing: interrupts are awake time, and much of
// that is the CPU waiting for the real ST bus.
//
// Kept out of psctrl.h on purpose: newcpu.cpp and the JIT include that one,
// and take most of a full build to compile again.

#ifndef PSCTRL_IDLE_H
#define PSCTRL_IDLE_H

#include <stdint.h>
#include <time.h>

/* PS_GETINT index, continuing psctrl.h's (84 is PS_WEB_RSS_MB): the speed
 * PS_JIT_EFF_KHZ gives, less the cycles that went by in STOP, kHz. A host
 * that answers it also gives PS_JIT_IDLE_X10 as a share of time. */
#define PS_JIT_WORK_KHZ 85

/* The HDMI output, read when asked for. All 0 when the emulator is not
 * driving it. */
#define PS_HDMI_HZ_X100 86      /* refresh, hundredths of a Hz (5994, 6000) */
#define PS_HDMI_HSYNC_HZ 87     /* line rate, Hz */
#define PS_HDMI_SIZE 88         /* width << 16 | height */

struct psctrl_idle {
  double rate;                  /* turns a second of a CPU wholly in STOP */
  uint32_t arm_khz;             /* the ARM clock that was seen at */
  double top;                   /* the fastest look but one: a single freak */
  double freak;                 /* reading (this one) can not set it       */
};

static inline double psctrl_ts_diff(const struct timespec *a, const struct timespec *b)
{
  return (double)(a->tv_sec - b->tv_sec) + (double)(a->tv_nsec - b->tv_nsec) / 1e9;
}

/* One 1 ms look. The clock is read outside the counter at both ends, so being
 * descheduled between the two can only make the rate look slower, never
 * faster. */
static inline void psctrl_idle_probe(struct psctrl_idle *s, const volatile uint32_t *turns,
                                     uint32_t arm_khz)
{
  struct timespec t0, t1, ms = { 0, 1000000L };

  clock_gettime(CLOCK_MONOTONIC, &t0);
  uint32_t n = *turns;
  nanosleep(&ms, NULL);
  n = *turns - n;
  clock_gettime(CLOCK_MONOTONIC, &t1);

  double dt = psctrl_ts_diff(&t1, &t0);
  double r = dt > 0.0 ? (double)n / dt : 0.0;
  if (r > s->top) {
    s->top = r < s->freak ? r : s->freak;
    if (r > s->freak)
      s->freak = r;
  }
  if (s->top <= 0.0 || r < s->top * 0.95)       /* it woke up during this one */
    return;
  s->rate = s->rate < s->top * 0.95 ? r : s->rate + (r - s->rate) / 8.0;
  s->arm_khz = arm_khz;
}

/* Tenths of a percent of dt seconds that `turns` turns account for. A Pi
 * that has since been slowed down (heat, under-voltage) turns the loop
 * slower in proportion. */
static inline uint32_t psctrl_idle_x10(const struct psctrl_idle *s, uint32_t turns,
                                       double dt, uint32_t arm_khz)
{
  double rate = s->rate;

  if (!turns || rate <= 0.0 || dt <= 0.0)
    return 0;
  if (arm_khz && arm_khz < s->arm_khz)
    rate = rate * arm_khz / s->arm_khz;
  double share = (double)turns / (rate * dt);
  return share >= 1.0 ? 1000 : (uint32_t)(share * 1000.0 + 0.5);
}

#endif /* PSCTRL_IDLE_H */
