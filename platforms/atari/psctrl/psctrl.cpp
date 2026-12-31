// SPDX-License-Identifier: MIT
//
// PSCTRL host-side sampler. See psctrl.h for the design summary.
//
// The sampler thread wakes every 500 ms, differences the free-running
// counters against its previous snapshot, reads the Raspberry Pi sysfs
// sensors, and publishes everything into g_snap. Readers (the CPU thread,
// via the PSCTRL NatFeat) see at worst a value from the previous window;
// individual aligned 32-bit fields cannot tear on AArch64.

#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"

#include "platforms/atari/psctrl/psctrl.h"
#include "platforms/atari/psctrl/psctrl_host.h"
#include "platforms/atari/psctrl/psctrl_idle.h"
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "platforms/atari/psctrl/psctrl_settings.h"
#include "config_file/config_file.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <dirent.h>
#include "platforms/atari/kbd_usb.h"
#include "platforms/atari/web/psweb_client.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

/* --- counters bumped by the CPU/JIT core ------------------------------- */

volatile uint32_t psctrl_ctr_compiles = 0;
volatile uint32_t psctrl_ctr_flushes = 0;
volatile uint32_t psctrl_ctr_interp_calls = 0;
volatile uint32_t psctrl_ctr_stop_iters = 0;
volatile uint32_t psctrl_ctr_interp_cycles = 0;
volatile uint32_t psctrl_ctr_smc_inv = 0;

/* The JIT's cycle clock (cpu/events.cpp) and the current 68k cycle length
 * in clock units. Global data symbols, no C++ mangling to worry about. */
extern signed long long currcycle;
extern int cpucycleunit;

/* --- published snapshot ------------------------------------------------ */

struct psctrl_snapshot {
  volatile uint32_t epoch;
  volatile uint32_t cache_used;
  volatile uint32_t cache_total;
  volatile uint32_t compiles;
  volatile uint32_t flushes;
  volatile uint32_t interp_calls;
  volatile uint32_t stop_iters;
  volatile uint32_t jit_eff_khz;
  volatile uint32_t jit_hit_x10;
  volatile uint32_t jit_idle_x10;
  volatile uint32_t jit_work_khz;
  volatile uint32_t flushes_total;
  volatile uint32_t smc_inv;
  volatile uint32_t web_state;    /* PS_WEB_* */
  volatile uint32_t web_fps_x10;
  volatile uint32_t web_kbps;
  volatile uint32_t web_rss_mb;
};

static struct psctrl_snapshot g_snap;
static struct psctrl_host g_host;       /* the Raspberry Pi's own figures */

/* previous counter values, sampler-thread private */
static uint32_t s_prev_compiles;
static uint32_t s_prev_flushes;
static uint32_t s_prev_interp_calls;
static uint32_t s_prev_stop_iters;

/* --- helpers ----------------------------------------------------------- */

/* Resident memory of the browser engine: psweb plus WebKit's helper
 * processes, whose names are unique to WPE. A /proc walk every 2 s. */
static uint32_t sample_web_rss_mb(void)
{
  DIR *d = opendir("/proc");
  unsigned long long kb = 0;

  if (!d)
    return 0;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9')
      continue;
    char path[64], line[256];
    snprintf(path, sizeof path, "/proc/%s/status", e->d_name);
    FILE *f = fopen(path, "r");
    if (!f)
      continue;
    int ours = 0;
    unsigned long rss = 0;
    while (fgets(line, sizeof line, f)) {
      if (strncmp(line, "Name:", 5) == 0) {
        char *n = line + 5;
        while (*n == ' ' || *n == '\t')
          n++;
        ours = strncmp(n, "psweb", 5) == 0 || strncmp(n, "WPE", 3) == 0;
        if (!ours)
          break;
      } else if (strncmp(line, "VmRSS:", 6) == 0) {
        rss = strtoul(line + 6, NULL, 10);
        break;
      }
    }
    fclose(f);
    if (ours)
      kb += rss;
  }
  closedir(d);
  return (uint32_t)(kb / 1024);
}

static void psctrl_sample_once(void)
{
  /* JIT cache state (plain loads of core-side values) */
  g_snap.cache_used = psctrl_jit_cache_used();
  g_snap.cache_total = psctrl_jit_cache_total();

  /* window deltas of the free-running counters */
  uint32_t c;

  c = psctrl_ctr_compiles;
  g_snap.compiles = c - s_prev_compiles;
  s_prev_compiles = c;

  c = psctrl_ctr_flushes;
  g_snap.flushes = c - s_prev_flushes;
  s_prev_flushes = c;

  c = psctrl_ctr_interp_calls;
  g_snap.interp_calls = c - s_prev_interp_calls;
  s_prev_interp_calls = c;

  c = psctrl_ctr_stop_iters;
  g_snap.stop_iters = c - s_prev_stop_iters;
  s_prev_stop_iters = c;

  {
    static uint32_t s_prev_smc_inv;

    c = psctrl_ctr_smc_inv;
    g_snap.smc_inv = c - s_prev_smc_inv;
    s_prev_smc_inv = c;
  }

  /* since-boot cumulative for the JIT panel's cache-pressure line */
  g_snap.flushes_total = psctrl_ctr_flushes;

  /* the board, its sensors and its throttle history (psctrl_host.c) */
  psctrl_host_sample(&g_host);

  /* Phase 4: JIT engine figures, entirely from state the emulator already
   * maintains (design: the project's phase4-impact-report - nothing new on
   * the hot path, the sampler just differences existing globals).
   *   speed   : Delta(currcycle) at the 8 MHz reference (one 68k cycle =
   *             CYCLE_UNIT/2 clock units = 125 ns) over measured wall time
   *   hit rate: 1 - interpreted cycles / all cycles (cycle-weighted, so a
   *             million cheap interpreted instructions don't hide)
   *   idle    : the share of TIME spent in STOP - see psctrl_idle.h
   *   work    : speed without the cycles do_cycles_stop put on the clock
   * PISTORM_NOSTATS=1 skips the arithmetic entirely (A/B benchmarking). */
  {
    static int nostats = -1;
    static signed long long prev_cc;
    static uint32_t prev_ic, prev_si;
    static struct timespec prev_ts;
    static struct psctrl_idle idle;

    if (nostats == 0 && prev_ts.tv_sec != 0)      /* not in the first call: */
      psctrl_idle_probe(&idle, &psctrl_ctr_stop_iters,   /* that is on the */
                        g_host.arm_freq_khz);             /* CPU thread    */

    signed long long cc = currcycle;
    uint32_t ic = psctrl_ctr_interp_cycles;
    uint32_t si = psctrl_ctr_stop_iters;
    struct timespec ts;

    if (nostats < 0) {
      const char *e = getenv("PISTORM_NOSTATS");
      nostats = (e && *e == '1') ? 1 : 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &ts);

    if (!nostats && prev_ts.tv_sec != 0) {
      double dt = (double)(ts.tv_sec - prev_ts.tv_sec) +
                  (double)(ts.tv_nsec - prev_ts.tv_nsec) / 1e9;
      signed long long dcc = cc - prev_cc;

      if (dt > 0.05 && dcc > 0) {
        double cyc68k = (double)dcc / (double)(CYCLE_UNIT / 2);
        double share;
        long v;

        g_snap.jit_eff_khz = (uint32_t)(cyc68k / dt / 1000.0 + 0.5);

        share = (double)(uint32_t)(ic - prev_ic) / (double)dcc;
        if (share > 1.0)
          share = 1.0;
        v = (long)((1.0 - share) * 1000.0 + 0.5);
        g_snap.jit_hit_x10 = (uint32_t)(v < 0 ? 0 : v);

        share = (double)(uint32_t)(si - prev_si) * 4.0 *
                (double)cpucycleunit / (double)dcc;
        if (share > 1.0)
          share = 1.0;
        g_snap.jit_work_khz =
            (uint32_t)(cyc68k * (1.0 - share) / dt / 1000.0 + 0.5);
        g_snap.jit_idle_x10 = psctrl_idle_x10(&idle, si - prev_si, dt,
                                              g_host.arm_freq_khz);
      }
    }

    prev_cc = cc;
    prev_ic = ic;
    prev_si = si;
    prev_ts = ts;
  }

  /* the taskbar icons and PSMON's browser row: every fourth window (2 s) */
  {
    static int slow;
    static uint32_t prev_frames, prev_bytes;
    static struct timespec prev_web_ts;
    uint32_t st, frames, bytes;
    struct timespec ts;

    psweb_stats(&st, &frames, &bytes);
    g_snap.web_state = st;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (prev_web_ts.tv_sec != 0) {
      double dt = (double)(ts.tv_sec - prev_web_ts.tv_sec) +
                  (double)(ts.tv_nsec - prev_web_ts.tv_nsec) / 1e9;
      if (dt > 0.05) {
        g_snap.web_fps_x10 = (uint32_t)((double)(frames - prev_frames) / dt * 10.0 + 0.5);
        g_snap.web_kbps = (uint32_t)((double)(bytes - prev_bytes) / dt / 1024.0 + 0.5);
      }
    }
    prev_frames = frames;
    prev_bytes = bytes;
    prev_web_ts = ts;

    if ((slow++ & 3) == 0) {
      psctrl_host_sample_net(&g_host);
      g_snap.web_rss_mb = st ? sample_web_rss_mb() : 0;
    }
  }

  /* bump last so a reader that keys on the epoch sees finished values */
  g_snap.epoch = g_snap.epoch + 1;
}

static void *psctrl_sampler_thread(void *arg)
{
  (void)arg;

  /* Belt and braces (see spawn below): this thread is created from the
   * CPU thread, which runs SCHED_FIFO pinned to an isolated core. If it
   * inherited that, it would stand behind a 100%-busy JIT loop and never
   * run again - the bug signature is host statistics frozen at their
   * boot-time values. Demote to SCHED_OTHER on the non-isolated cores,
   * same rules as the VIDPLAY media threads. */
  {
    struct sched_param sp;
    cpu_set_t set;
    long n = sysconf(_SC_NPROCESSORS_ONLN);

    memset(&sp, 0, sizeof(sp));
    sched_setscheduler(0, SCHED_OTHER, &sp);

    CPU_ZERO(&set);
    for (long i = 0; i < n && i < CPU_SETSIZE; i++)
      if (i != 2 && i != 3)            /* 2 = JIT CPU, 3 = IPL poller (both
                                        * isolated); helpers stay on 0-1 */
        CPU_SET((int)i, &set);
    sched_setaffinity(0, sizeof(set), &set);
  }

  struct timespec ts = { 0, 500000000L };  /* 500 ms */

  for (;;) {
    nanosleep(&ts, NULL);
    psctrl_sample_once();
  }

  return NULL;
}

static void psctrl_sampler_start_once(void)
{
  /* one synchronous sample so the very first guest read is not all zeros */
  psctrl_sample_once();

  /* Create the thread explicitly SCHED_OTHER: without EXPLICIT_SCHED the
   * creator's SCHED_FIFO policy and core pinning are inherited and the
   * sampler starves behind the JIT loop (values frozen at boot). */
  pthread_t t;
  pthread_attr_t attr;
  struct sched_param sp;
  int rc;

  memset(&sp, 0, sizeof(sp));

  pthread_attr_init(&attr);
  pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
  pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
  pthread_attr_setschedparam(&attr, &sp);

  rc = pthread_create(&t, &attr, psctrl_sampler_thread, NULL);
  pthread_attr_destroy(&attr);

  if (rc != 0)                          /* some setups refuse explicit sched */
    rc = pthread_create(&t, NULL, psctrl_sampler_thread, NULL);

  if (rc == 0) {
    pthread_setname_np(t, "psctrl-sampler");
    pthread_detach(t);
    PS_INFO("[PSCTRL] sampler started (500 ms tick)\n");
  } else {
    printf("[PSCTRL] WARNING: sampler thread failed to start; "
           "values will be stale\n");
  }
}

void psctrl_sampler_start(void)
{
  static pthread_once_t once = PTHREAD_ONCE_INIT;

  pthread_once(&once, psctrl_sampler_start_once);
}

/* --- the indexed read -------------------------------------------------- */

extern "C" bool tt_ram_available;     /* emulator.c */
extern "C" int pistorm_get_blitter_mode(void);   /* pistorm_natmem.cpp */
extern int mmujit_enabled;                       /* mmu_jit.cpp */
extern "C" uint32_t tt_ram_size;
/* et4000_drm.c. Declared here: the presenter's callers have no use for the first */
extern "C" int drmpres_mode_sync(uint32_t *hz_x100, uint32_t *hsync_hz);
extern "C" uint32_t drmpres_mode_w(void);
extern "C" uint32_t drmpres_mode_h(void);

uint32_t psctrl_getint(uint32_t index)
{
  /* Settings live above PS_SET_BASE in the same namespace, so a guest
   * reads a control's current value with the call it already has. */
  if (psctrl_settings_owns(index))
    return psctrl_settings_getint(index);

  switch (index) {
    /* configuration */
    case PS_CFG_JIT_ENABLED:
      return psctrl_jit_enabled() ? 1 : 0;
    case PS_CFG_CACHE_SIZE_KB:
      return (uint32_t)currprefs.cachesize;
    case PS_CFG_CPU_MODEL:
      return (uint32_t)currprefs.cpu_model;
    case PS_CFG_FPU_MODEL:
      return (uint32_t)currprefs.fpu_model;
    case PS_CFG_TTRAM_SIZE:
      /* what is actually mapped at $01000000, not the cfg line: "ttram on"
       * leaves ttram_size 0 (128 MB default), the emulator clamps it and
       * vetoes it on a 68000/010. FASTRAM.PRG hands this to Maddalt under
       * Falcon TOS - a size past the mapping would crash the guest. */
      return tt_ram_available ? tt_ram_size : 0;
    case PS_CFG_BLITTER:
      return (uint32_t)pistorm_get_blitter_mode();
    case PS_CFG_JIT_POWER: {
      /* as STL's jit_power: the budget on the log2 ladder, 0 = off */
      if (!currprefs.cachesize)
        return 0;
      int n = 1, m = 256;
      while (m < pst_pissoff_mult && n < 8) { m <<= 1; n++; }
      return (uint32_t)n;
    }
    case PS_CFG_ENGINE:
      return 0;
    case PS_CFG_MMU:
      return mmujit_enabled ? 2 : currprefs.mmu_model ? 1 : 0;
    case PS_CFG_MACHINE: {
      const int k = emulator_config_machine_kind();
      if (k == 3 && emulator_config_ct60())
        return 5;
      return (uint32_t)k;                 /* -1: no `machine` line */
    }

    /* sampled guest/JIT statistics */
    case PS_STAT_EPOCH:
      return g_snap.epoch;
    case PS_STAT_CACHE_USED:
      return g_snap.cache_used;
    case PS_STAT_CACHE_TOTAL:
      return g_snap.cache_total;
    case PS_STAT_COMPILES:
      return g_snap.compiles;
    case PS_STAT_FLUSHES:
      return g_snap.flushes;
    case PS_STAT_INTERP_CALLS:
      return g_snap.interp_calls;
    case PS_STAT_STOP_ITERS:
      return g_snap.stop_iters;

    /* host statistics */
    case PS_HOST_SOC_TEMP_MC:
    case PS_HOST_ARM_FREQ_KHZ:
    case PS_HOST_LOADAVG_X100:
    case PS_HOST_UPTIME_S:
    case PS_HOST_THROTTLED:
    case PS_PI_MODEL:
    case PS_PI_RAM_MB:
    case PS_HOST_NET:
    case PS_HOST_IPV4:
      return psctrl_host_getint(&g_host, index);
    case PS_JIT_EFF_KHZ:
      return g_snap.jit_eff_khz;
    case PS_JIT_HITRATE_X10:
      return g_snap.jit_hit_x10;
    case PS_JIT_IDLE_X10:
      return g_snap.jit_idle_x10;
    case PS_JIT_WORK_KHZ:
      return g_snap.jit_work_khz;
    case PS_HDMI_HZ_X100:
    case PS_HDMI_HSYNC_HZ:
    case PS_HDMI_SIZE: {
      uint32_t hz, line;

      if (!drmpres_mode_sync(&hz, &line))
        return 0;
      return index == PS_HDMI_HZ_X100 ? hz : index == PS_HDMI_HSYNC_HZ ? line :
             drmpres_mode_w() << 16 | drmpres_mode_h();
    }
    case PS_STAT_FLUSHES_TOTAL:
      return g_snap.flushes_total;
    case PS_STAT_SMC_INV:
      return g_snap.smc_inv;
    case PS_HOST_INPUT:
      return kbd_usb_input_word();
    case PS_WEB_STATE:
      return g_snap.web_state;
    case PS_WEB_FPS_X10:
      return g_snap.web_fps_x10;
    case PS_WEB_KBPS:
      return g_snap.web_kbps;
    case PS_WEB_RSS_MB:
      return g_snap.web_rss_mb;

    /* Pi wall clock, computed on demand (the Pi is NTP-synced; the
     * Atari has no battery RTC, so the guest can set its GEMDOS clock
     * from these) */
    case PS_HOST_TIME_DOS:
    case PS_HOST_DATE_DOS: {
      time_t now = time(NULL);
      struct tm lt;

      if (localtime_r(&now, &lt) == NULL)
        return (uint32_t)-1;

      if (index == PS_HOST_TIME_DOS)
        return (uint32_t)((lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec / 2));

      return (uint32_t)(((lt.tm_year - 80) << 9) | ((lt.tm_mon + 1) << 5) | lt.tm_mday);
    }
  }

  return (uint32_t)-1;
}
