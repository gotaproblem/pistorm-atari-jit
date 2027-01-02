// SPDX-License-Identifier: MIT

#include <signal.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/mman.h>

#include <unistd.h>
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include <chrono> // For non-blocking timing

#include <termios.h>
#include <fcntl.h>
#include <sys/time.h>
#include <time.h>       /* nanosleep() for the IPL stats thread */

#include "platforms/atari/falcon/ct60_card.h"
#include "platforms/atari/et4000/et4000.h"
// #include "platforms/atari/et4000/native_vga.h"
#include "config_file/config_file.h"
#include "platforms/atari/setup/setup_cfg.h"
#include "platforms/atari/setup/setup_page.h"
#include "platforms/atari/setup/native_probe.h"
#include "platforms/atari/setup/shifter_setup.h"
#include "platforms/atari/setup/setup_input.h"
#include "platforms/atari/setup/setup_hdmi.h"
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "gpio/ps_protocol.h"
#include "platforms/atari/audio/dmasnd.h"
#include "platforms/atari/machine_cookie.h"
#include "platforms/atari/mfp_hub.h"
#include "platforms/atari/stbox/stbox.h"
#include "platforms/atari/audio/ym2149.h"
#include "platforms/atari/st_blitter.h"
#include "platforms/atari/psvidel/psvidel.h"
#include "platforms/atari/falcon/falcon.h"
#include "platforms/atari/falcon/falcon_tos.h"
#include "platforms/atari/tt/tt_hw.h"
#include "sysdeps.h"
#include "threaddep/thread.h"

/* JIT bridge entry points (jit_glue.cpp) */
#ifdef __cplusplus
extern "C"
{
#endif

  extern void jit_mem_init(void);
  extern void jit_cpu_set_perf_options(int jit_cache, int jit_cache_set);
  extern void jit_cpu_init(int cpu_level, int enable_fpu, int enable_ttram, int enable_addr32, int enable_jit);
  extern void jit_cpu_set_compatible(int on);
  extern void jit_cpu_set_speed(int khz);
  extern void jit_cpu_set_mmu(int model);
  extern void pistorm_reset_state_dump(void);   /* cpu/newcpu.cpp */
  extern void pistorm_exit_state_dump(void);    /* cpu/newcpu.cpp, PISTORM_CPU_DIAG */
  extern uint8_t pistorm_mfp_gpip_shim(uint8_t); /* pistorm_natmem.cpp */
  extern void pistorm_rez_sync_trace(uint32_t a, uint8_t v); /* pistorm_natmem.cpp */
  extern void jit_cpu_reset(void);
  extern void jit_cpu_execute(void);
  extern void pistorm_set_blitter_enabled(int enabled);
  extern void pistorm_set_blitter_mode(int mode);

#ifdef __cplusplus
}
#endif

extern int quit_program;
#ifdef WITH_THREADED_CPU
extern uae_sem_t cpu_wakeup_sema;
#endif
#include "platforms/atari/et4000/et4000.h"
#include "platforms/atari/IDE.h"
#include "platforms/atari/raster_trace.h"   /* PISTORM_RASTER_TRACE */
#include "platforms/atari/idedriver.h"
#include "platforms/atari/fdd/atari_fdd.h"
#include "platforms/atari/fdd/acsi.h"
#include "platforms/atari/fdd/platform_atari_fdd.h"
#include "platforms/atari/network/platform_atari_network.h"
#include "platforms/atari/kbd_usb.h"
#include "platforms/atari/ikbd_clock.h"
#include "platforms/atari/joy_usb.h"
#include "platforms/atari/padmap.h"
#include "platforms/atari/padlive.h"
#include "gpio/bus_lock.h"
#include "pistorm_hugepage.h"

#define IDEBASEADDR 0x00F00000
#define IDETOPADDR 0x00F00100

/* cpu_level is passed to jit_cpu_init() — values match ARAnyM: 0=68000 .. 4=68040 */
//static int cpu_level_jit = 3; /* default 68030 */

extern volatile uint32_t *ioread;

uint8_t emulator_exiting = 0;
volatile int cpu_emulation_running = 0;
static volatile uint8_t g_reset;
static volatile int pulse_reset_inprogress;
static volatile int reset_emulation;
static volatile int g_iack_in_progress;

bool screenGrab;

bool DMA_Sound_enabled;

/* ROM setup */
uint8_t rom_vector[8]; // first 8 bytes mirrored from TOS ROM to addresses 0x0 to 0x7
static uint8_t *rom_ptr, *tos_ptr_big, *tos_ptr_small, *cart_rom_ptr;
static uint8_t *rom_vector_ptr;
uint32_t ROM_START, ROM_END, ROM_MASK;

/* Exposed to memory-uae.h for direct ROM address mapping */
uint8_t *pistorm_rom_ptr = NULL;
uint32_t pistorm_rom_start = 0;
uint32_t pistorm_rom_end = 0;
uint32_t pistorm_rom_mask = 0;

/* TT-RAM setup */
uint8_t *tt_ram;
bool tt_ram_available;
#define TT_RAM_SIZE ((128u * 1024 * 1024) + 0x01000000u) // 128MB + 16MB

/* FDD setup */
extern "C" int64_t pistorm_gov_write_lag_ns(void);   /* cpu/events.cpp */
extern "C" void shm_set_write_lag(int64_t (*fn)(void));   /* shifter_mirror.c */
extern "C" void *fdd_vbl_thread(void *arg);
extern "C" void fdd_vbl(void);

/* JIT statistics dump (C++ linkage, jit/arm/compemu_support_arm.cpp) */
extern void compiler_dump_stats(void);

/* IPL latch counters per level, read by the dmasnd =2 summary line
 * (i2/i4/i6): how many interrupt requests ipl_task presented to the CPU
 * per level. Single writer (ipl_task); the 1 Hz reader tolerates tears. */
extern "C" {
volatile unsigned pistorm_ipl_lat2 = 0;
volatile unsigned pistorm_ipl_lat4 = 0;
volatile unsigned pistorm_ipl_lat6 = 0;
/* IPL ASSERTION EPISODE counters: how many times the confirmed level
 * ENTERED 2/4/6, as distinct from how many interrupts we then presented
 * (the lat counters above). One is what the Atari's line did, the other
 * is what the guest saw - the difference is the whole redelivery
 * question. Counted on the level transition, not per poll sample, so
 * these are event rates and not sample rates. */
volatile unsigned pistorm_ipl_ep2 = 0;
volatile unsigned pistorm_ipl_ep4 = 0;
volatile unsigned pistorm_ipl_ep6 = 0;
/* debug ipl: the shape of level 4 - interval since the previous level-4
 * entry, and how long the level held. Buckets of the interval: <5ms,
 * 5-15, 15-25, >25; of the duration: <50us, <500us, <3ms, >=3ms.
 * Written by ipl_task on the entry/exit branch only. */
volatile unsigned pistorm_ipl4_gap[4], pistorm_ipl4_len[4];
/* HBL no-op skips: level-2 assertions dropped at the sampler because the
 * guest's HBL vector is a bare RTE (see pistorm_hbl_handler_is_rte). */
volatile unsigned pistorm_ipl_hbl_skipped = 0;
/* VBLs the CPU has taken (cpu/newcpu.cpp Exception(), vector 28), and
 * pre-empted VBLs re-latched inside the refractory - see VBL PRE-EMPTED. */
extern "C" { volatile uint32_t pistorm_vbl_taken = 0; }
volatile unsigned pistorm_ipl_vbl_rearm = 0;
volatile unsigned pistorm_ipl_hbl_rearm = 0;   /* av_held 2 expired, see ipl_task */

/* LOOP HEALTH. The ep and del counters say what we did with the line;
 * these say whether we were LOOKING at all. ipl_task should come round
 * every ~15 us
 * (~66,000 passes a second). If passes/s collapses towards the interrupt
 * rate itself then the line is not being sampled, it is being sampled
 * ONCE per delivery, and every count above is a count of loop passes
 * rather than of anything the Atari did. busy = ps_bus_trylock found a
 * transaction in progress; txn = the sample was thrown away because the
 * CPLD flagged a cycle still running. */
volatile unsigned pistorm_ipl_passes = 0;
volatile unsigned pistorm_ipl_busy   = 0;
volatile unsigned pistorm_ipl_txn    = 0;
/* Longest run of consecutive failed trylocks (arch-timer ticks) since the
 * stats reader last looked - how long the line went UNSAMPLED because
 * the CPU thread held the bus. Single writer (ipl_task); the 1 Hz reader
 * zeroes it and tolerates the tear. */
volatile uint64_t pistorm_ipl_busy_run_max = 0;

/* DELIVERY AGE. What the Atari cares about is not how fast we SAW the
 * line but how long the guest then took to take the exception: the
 * keyboard ACIA has one character time (10 bits at 7812.5 baud =
 * 1.28 ms) between a byte landing in its receive register and the next
 * one overrunning it. A lost byte in a mouse packet turns the rest of
 * the packet into key make codes with no break codes, TOS's key repeat
 * then runs forever, and every repeat plays the keyclick - the constant
 * beeping.
 *
 * Measured entirely here on core 3, at zero cost to the CPU thread: the
 * latch is stamped when ipl_task raises g_irq, and the age is taken on
 * the first pass that finds it consumed or masked (the guest is not
 * taking it either way). Resolution is one loop pass
 * (~15 us), plenty against a 1.28 ms budget.
 *   dlv_max    worst age since the reader last looked (ticks)
 *   dlv_late   deliveries that took longer than 1 ms  (running total)
 *   rekicks    CPU exits re-requested because an earlier request had
 *              not been acted on (running total) - see ipl_kick below */
volatile uint64_t pistorm_ipl_dlv_max = 0;
volatile unsigned pistorm_ipl_dlv_late = 0;
volatile unsigned pistorm_ipl_rekicks = 0;
/* keyboard ACIA bytes rescued while the guest had level 6 masked */
volatile unsigned pistorm_ipl_rescue_masked = 0;
/* ...and while the CPU thread sat in one host call for over 250 us */
volatile unsigned pistorm_ipl_rescue_incall = 0;
/* longest single host call seen since the stats reader last looked, and
 * which one it was (ticks; single writer ipl_task, reader zeroes it) */
volatile uint64_t pistorm_ipl_call_max = 0;
volatile uint32_t pistorm_ipl_call_max_op = 0;

/* WHAT THE CPU THREAD IS DOING while an interrupt waits. The delivery
 * figures above say THAT the guest took too long; this says where the
 * CPU thread was instead. It publishes a code for the host-side work
 * that cannot take an interrupt until it returns, and ipl_task samples
 * it on every pass that finds a delivery already more than 1 ms late:
 *   0                        none of the marked paths (compiled or
 *                            interpreted guest code, a bus access, ...)
 *   HOSTOP_NF | idx<<8 | sub a NatFeat call: feature index, sub-op
 *   HOSTOP_JIT_COMPILE       compile_block()
 *   0x20000000               flush_icache_hard/lazy (compemu_support_arm)
 * One store on entry and one on exit, CPU thread only; nothing in
 * compiled code. Each sample stands for one ipl_task pass (~15 us) of
 * lateness, so the counts are a time profile of the stall. */
#define HOSTOP_NF          0x80000000u
#define HOSTOP_JIT_COMPILE 0x40000000u
volatile uint32_t pistorm_cpu_hostop = 0;
/* STALL PROBE (PISTORM_IPL_TIMELINE + PISTORM_STALL_US): what the CPU
 * thread is in, set by the few places that can hold it off the guest's
 * instructions. 0 guest code, 1 governor wait, 2 write-behind drain,
 * 3 write-behind flush, 4 IACK, 5 yielding the bus to another thread. */
extern "C" { volatile uint8_t pistorm_cpu_phase = 0; }
extern "C" void pistorm_cpu_peek(uint32_t *pc, uint32_t *icnt, uint8_t *mask,
                                 uint8_t *in_handler);
extern "C" uint32_t ps_cpu_seq_peek(void);
extern "C" unsigned stram_wb_n;
#define IPL_LATE_SLOTS 8
volatile uint32_t pistorm_ipl_late_op[IPL_LATE_SLOTS];
volatile unsigned pistorm_ipl_late_n[IPL_LATE_SLOTS];

/* TRANSITION TRACE. The counters are rates; this is the sequence - every
 * confirmed change of the line and every decision taken about it, with a
 * timestamp.
 *
 * It is a CIRCULAR buffer that dumps itself the first time a second goes
 * bad (del4 over 60 on a screen that makes 50), because the fault is
 * intermittent per boot and arrives minutes into a game. A one-shot
 * buffer that filled at startup captured the desktop booting, which is
 * the one window we do not care about. Recording costs one timestamp per
 * transition, ~150 a second when things are normal. */
#define IPL_TRC_MAX 400u
struct ipl_trc_e { uint64_t t; uint8_t from, to, act; };
volatile struct ipl_trc_e pistorm_ipl_trc[IPL_TRC_MAX];
volatile unsigned pistorm_ipl_trc_n = 0;      /* total, never wraps */
volatile unsigned pistorm_ipl_trc_shown = 0;
/* act: 0 line changed  1 DELIVERED  2 skipped HBL-is-RTE
 *      3 skipped refractory  4 blocked by av_held/level  5 sample discarded */
/* PISTORM_IPL_TIMELINE=1 - EVERY interrupt decision and delivery, on
 * one clock, to a file (PISTORM_IPL_TIMELINE_LOG, default
 * /tmp/ipl-timeline.log). Turrican II, 30 Oct 2026: with Timer C at
 * ~11.6 kHz the VBLs reached the CPU 10-29 ms apart, and the counters
 * (and the 400-entry transition trace, ~15 ms at that rate) cannot say
 * which step held each one. Two single-producer rings, stamped with the
 * arch timer (CNTVCT, same clock on every core):
 *   ipl_task  - confirmed line changes and every latch/skip decision
 *               involving level 4 or 6, plus WHY a raised line was not
 *               latched (logged when the reason changes, not per pass)
 *   CPU       - every autovector/MFP exception taken (24-31, vector, the
 *               SR mask it was taken at), and guest writes to the sync
 *               ($FF820A) and resolution ($FF8260) registers, with the
 *               real video counter after a return to 50 Hz
 * A writer thread drains both every 100 ms and merges them by time, so
 * nothing on core 3 ever touches a file. Off: one load of a flag.
 * PISTORM_IPL_TIMELINE=2 adds level 2 (HBL) - line changes, latches,
 * not-latched reasons, and 'C' records for a candidate level that
 * changed again before the confirm time accepted it - while the CPU's
 * mask is 2 or below and for 10 ms after it last was (so a VBL/MFP
 * handler in the middle of an HBL run is covered; a 15.6 kHz line at
 * IPL 3 would otherwise flood the log). It also adds 'M' records, every
 * change of the CPU's interrupt mask by RTE / move to SR. The X records
 * carry the IACK result for every level. For the regression suite's
 * irq_hbl check: tools/ipl-timeline/hbl.py reads it. */
#define TL_N (1u << 20)                         /* per ring, power of 2 */
struct tl_e { uint64_t t; uint32_t d; uint8_t k, a, b, c; };
static struct tl_e *tl_ring[2];                 /* 0 ipl_task, 1 CPU  */
static volatile uint32_t tl_head[2];
static int tl_on = -1;                          /* -1 = not decided   */
static int tl_min = 4;                          /* lowest level logged */
/* log this level? Level 2 only in mode 2, and only while HBL can be taken */
#define TL_LVL(l) ((l) >= 4 || ((l) == 2 && tl_min == 2 && tl_l2_ok()))
static inline int tl_l2_ok(void);
/* mode 2 only: the CPU thread logs its mask changes (cpu/newcpu.cpp) */
extern "C" int pistorm_tl_hbl(void) { return tl_on == 1 && tl_min == 2; }
static inline uint64_t tl_now(void)
{
  uint64_t t;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
  return t;
}
static inline void tl_push(int r, uint8_t k, uint8_t a, uint8_t b,
                           uint8_t c, uint32_t d)
{
  const uint32_t i = tl_head[r];
  struct tl_e *e = &tl_ring[r][i & (TL_N - 1)];
  e->t = tl_now(); e->k = k; e->a = a; e->b = b; e->c = c; e->d = d;
  __atomic_store_n(&tl_head[r], i + 1, __ATOMIC_RELEASE);
}
extern "C" int pistorm_tl_enabled(void) { return tl_on == 1; }
/* CPU-thread side (cpu/newcpu.cpp, pistorm_natmem.cpp) */
extern "C" void pistorm_tl_cpu(uint8_t k, uint8_t a, uint8_t b, uint8_t c,
                               uint32_t d)
{
  if (tl_on == 1)
    tl_push(1, k, a, b, c, d);
}
static const char *const tl_act[8] = {
  "line", "LATCH", "skip-hbl-rte", "skip-refract", "-", "-", "-", "LATCH-hub6"
};
static const char *const tl_why[4] = { "-", "av_held", "<=g_irq", "<=mask" };
/* PISTORM_PC_PROFILE=file: every 1 ms (real time) the guest pc, SR
 * mask, CPU-thread phase (STALL PROBE codes) and the bus transactions
 * the CPU thread made since the last sample. Where a slow boot spends
 * its time, and whether that time is bus traffic or guest code. */
static void *pc_profile_task(void *arg)
{
  FILE *f = fopen((const char *)arg, "w");
  if (!f) {
    fprintf(stderr, "[PCPROF] cannot open %s\n", (const char *)arg);
    return NULL;
  }
  fprintf(f, "# ms pc mask phase bus_txn_since_last (phase: 0 guest 1 gov-wait "
             "2 wb-drain 3 wb-flush 4 iack 5 bus-yield)\n");
  struct timespec t0, ts = { 0, 1000000 };
  clock_gettime(CLOCK_MONOTONIC, &t0);
  uint32_t last_seq = ps_cpu_seq_peek();
  unsigned n = 0;
  for (;;) {
    nanosleep(&ts, NULL);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t pc = 0, ic = 0;
    uint8_t mask = 0, hnd = 0;
    pistorm_cpu_peek(&pc, &ic, &mask, &hnd);
    const uint32_t seq = ps_cpu_seq_peek();
    const double ms = (now.tv_sec - t0.tv_sec) * 1e3 + (now.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(f, "%.1f %06X %u %u %u\n", ms, pc, mask, pistorm_cpu_phase,
            (unsigned)((seq - last_seq) / 2u));
    last_seq = seq;
    if (++n % 1000 == 0)
      fflush(f);
  }
  return NULL;
}

static void *tl_writer(void *)
{
  const char *fn = getenv("PISTORM_IPL_TIMELINE_LOG");
  FILE *f = fopen(fn && *fn ? fn : "/tmp/ipl-timeline.log", "w");
  if (!f)
  {
    fprintf(stderr, "[TL] cannot open the timeline log\n");
    return NULL;
  }
  setvbuf(f, NULL, _IOFBF, 1 << 20);
  fprintf(f, "# us  I from->to action g_irq mask      (ipl_task decision)\n"
             "# us  B level not-latched-because g_irq mask\n"
             "# us  C level cand->new age-us  (candidate changed before confirm)\n"
             "# us  X exception-nr iack-result sr-mask pc  (CPU took it;\n"
             "#       iack FE = bus IACK failed, FF = none)\n"
             "# us  M old->new interrupt mask, pc  (RTE / move to SR)\n"
             "# us  W reg=val [video counter - base = line:byte]\n"
             "# us  S/N/T stall probe: an interrupt latched > PISTORM_STALL_US ago and\n"
             "#       not taken - CPU phase, g_irq, mask, pc / instructions done,\n"
             "#       write-behind queue, in-handler, age / bus transaction count\n"
             "# us  Q level-6 IACK result the CPU did not deliver; A slow IACK\n");
  uint32_t pos[2] = { 0, 0 };
  uint64_t t0 = 0;
  const uint64_t hz = psctrl_cntfrq ? psctrl_cntfrq : 54000000ULL;
  for (;;)
  {
    struct timespec ts = { 0, 100000000 };
    nanosleep(&ts, NULL);
    uint32_t end[2];
    for (int r = 0; r < 2; r++)
    {
      end[r] = __atomic_load_n(&tl_head[r], __ATOMIC_ACQUIRE);
      if (end[r] - pos[r] > TL_N)
      {
        fprintf(f, "# ring %d overran: %u entries lost\n", r,
                end[r] - pos[r] - TL_N);
        pos[r] = end[r] - TL_N;
      }
    }
    while (pos[0] != end[0] || pos[1] != end[1])
    {
      int r;
      if (pos[0] == end[0]) r = 1;
      else if (pos[1] == end[1]) r = 0;
      else r = tl_ring[0][pos[0] & (TL_N - 1)].t <= tl_ring[1][pos[1] & (TL_N - 1)].t ? 0 : 1;
      const struct tl_e e = tl_ring[r][pos[r] & (TL_N - 1)];
      pos[r]++;
      if (!t0) t0 = e.t;
      const double us = (double)(e.t - t0) * 1e6 / (double)hz;
      switch (e.k)
      {
        case 'I':
          fprintf(f, "%.1f I %u->%u %s %u %u\n", us, e.a, e.b,
                  tl_act[e.c & 7], (unsigned)(e.d >> 8) & 0xFF, (unsigned)e.d & 0xFF);
          break;
        case 'B':
          fprintf(f, "%.1f B %u %s %u %u\n", us, e.a, tl_why[e.b & 3],
                  (unsigned)(e.d >> 8) & 0xFF, (unsigned)e.d & 0xFF);
          break;
        case 'C':
          fprintf(f, "%.1f C %u %u->%u %.2f\n", us, e.a, e.b, e.c,
                  (double)e.d * 1e6 / (double)hz);
          break;
        case 'M':
          fprintf(f, "%.1f M %u->%u %06X\n", us, e.a, e.b, e.d);
          break;
        case 'X':
          fprintf(f, "%.1f X %u %02X %u %06X\n", us, e.a, e.b, e.c, e.d);
          break;
        case 'W':
          if (e.d == 0xFFFFFFFFu)
            fprintf(f, "%.1f W %02X=%02X\n", us, e.a, e.b);
          else
            fprintf(f, "%.1f W %02X=%02X off=%u %u:%u\n", us, e.a, e.b,
                    e.d, e.d / 160u, e.d % 160u);
          break;
        case 'S':                         /* stall probe, ipl_task */
          fprintf(f, "%.1f S phase=%u g_irq=%u mask=%u pc=%06X\n", us, e.a, e.b, e.c, e.d);
          break;
        case 'N':
          fprintf(f, "%.1f N instr=%u wbq=%u hnd=%u age=%uus\n", us, e.d, e.a, e.b, e.c * 4u);
          break;
        case 'T':
          fprintf(f, "%.1f T bus_seq=%u %s\n", us, e.d, (e.d & 1) ? "IN-TXN" : "idle");
          break;
        case 'Q':                         /* CPU: level-6 interrupt not taken */
          fprintf(f, "%.1f Q level=%u iack=%02X%s taken=%u clear=%u pc=%06X\n", us, e.a, e.b,
                  e.c & 4 ? "(FE)" : "", e.c & 1, (e.c >> 1) & 1, e.d);
          break;
        case 'A':                         /* CPU: a slow bus IACK */
          fprintf(f, "%.1f A level=%u vec=%02X iack_us=%.1f\n", us, e.a, e.b,
                  (double)e.d * 1e6 / (double)hz);
          break;
        case 'K':                         /* mirror calibration read */
          fprintf(f, "%.1f K %06X %s\n", us, e.d,
                  e.a == 0 ? "ok" : e.a == 1 ? "torn" : "berr");
          break;
        default:
          break;
      }
    }
    fflush(f);
  }
  return NULL;
}
/* decided once, before ipl_task or the CPU thread run (main) */
static void tl_init(void)
{
  const char *e = getenv("PISTORM_IPL_TIMELINE");
  if (!e || (*e != '1' && *e != '2'))
  {
    tl_on = 0;
    return;
  }
  if (*e == '2')
    tl_min = 2;
  tl_ring[0] = (struct tl_e *)calloc(TL_N, sizeof(struct tl_e));
  tl_ring[1] = (struct tl_e *)calloc(TL_N, sizeof(struct tl_e));
  if (!tl_ring[0] || !tl_ring[1])
  {
    fprintf(stderr, "[TL] no memory for the timeline rings\n");
    tl_on = 0;
    return;
  }
  pthread_t tid;
  if (pthread_create(&tid, NULL, &tl_writer, NULL) != 0)
  {
    tl_on = 0;
    return;
  }
  pthread_setname_np(tid, "pistorm: iplTL");
  pthread_detach(tid);
  tl_on = 1;
  fprintf(stderr, "[TL] IPL timeline on%s\n",
          tl_min == 2 ? " (with level 2)" : "");
}

static const char *const ipl_trc_act[6] = {
    "line", "DELIVER", "skip-hbl-rte", "skip-refract", "blocked", "discard"
};
/* Verdict helper, defined in cpu/newcpu.cpp (needs regs.vbr). */
int pistorm_hbl_handler_is_rte(void);
}
bool FDD_enabled;

/* ATARI RAM cache setup */
//#define ADDR_MFP_GPIP 0x00FFFA01 // MFP General Purpose I/O
//#define ST_RAM_SIZE (4)          // 4MB Cache
//uint32_t STRAM_MAX_ADDR;
//bool RAM_CACHE_enabled;
uint8_t *st_ram_cache;

/* IDE setup */

/* ET4K setup */
bool ET4K_emutos_vga;
extern volatile int et4000_thread_ready;

#ifdef __cplusplus
extern "C"
{
#endif
  extern uint8_t *et4000_engine_vram_ptr(void);
#ifdef __cplusplus
}
#endif

ET4KADDRESSES_s et4kaddresses[GRAPHICS_DRIVERS] =
{
  {0x00000000, 0x00000000, 0x00000000, 0x00000000}, // NONE
  {0x00D00000, 0x00E00000, 0x00C00000, 0x00D00000}, // NOVA
  {0x00B00000, 0x00C00000, 0x00A00000, 0x00B00000}, // XVDI
  {0x00D00000, 0x00E00000, 0x00C00000, 0x00D00000}, // NVDI
  {0x00D00000, 0x00E00000, 0x00C00000, 0x00D00000}  // FVDI
};

ET4KADDRESSES_s *et4k_addr_ptr;

rtg_s rtg;
static inline bool et4k_enabled(void)
{
  return emulator_config_et4k_enabled();
}

static inline bool display_enabled(void)
{
  return emulator_config_display_enabled();
}

static inline int et4k_driver(void)
{
  return emulator_config_graphics_driver();
}

static inline int in_et4k_vram(uint32_t a)
{
  uint32_t base = et4kaddresses[et4k_driver()].vram_base;
  uint32_t top = et4kaddresses[et4k_driver()].vram_top;
  return a >= base && a < top;
}

#ifdef __cplusplus
extern "C"
{
#endif

  extern void *render_frame(void *);
  extern void st_palette_seed_from_chip(void);   /* pistorm_natmem.cpp */
  extern void pistorm_cpu_irqwatch_dump(uint32_t raw6, uint32_t latched6, uint32_t raw4, uint32_t latched4);
  extern void jit_request_cpu_exit(void);

  /* Bus accesses for threads OTHER than the CPU thread (gpio/ps_protocol.c).
   * They take the function code as an argument instead of the CPU thread's
   * `fc` global, and they never touch g_buserr - which belongs to the CPU
   * thread: it clears it, runs a transaction, and raises a guest bus error
   * if it is set. Declared here rather than in ps_protocol.h so adding them
   * does not rebuild every file that includes that header. */
  extern uint8_t ps_read_8_quiet(uint32_t addr, uint8_t fc_value, uint8_t *berr_out);
  extern void ps_write_8_quiet(uint32_t addr, uint8_t data, uint8_t fc_value, uint8_t *berr_out);
  /* keyboard ACIA receive rescue (gpio/ps_protocol.c) */
  extern int ps_acia_kbd_rescue(void);
  extern int ps_bus_lock_within(uint64_t ticks);
  /* HDMI mirror of the ST screen: copy the frame at the real VBL
   * (platforms/atari/et4000/et4000.c, ST NATIVE SNAPSHOT) */
  extern void et4000_native_vbl_snapshot(void);
  extern volatile unsigned ps_acia_kbd_rescued;
  extern volatile unsigned ps_acia_kbd_dropped;
  extern unsigned ps_handoff_mb_n;      /* cycle hand-offs (membarrier) */
  extern unsigned ps_handoff_overlap_n; /* ...that found TXN up: should stay 0 */

#ifdef __cplusplus
}
#endif

/* Emulator setup */
unsigned int cpu_type;

extern uint8_t fc;
volatile uint8_t g_irq = 0;
volatile uint8_t g_ipl = 0;
uint32_t tt_ram_size = 0;

volatile uint8_t g_irq_mask;
/* PISTORM_IPL_TIMELINE=2: log level 2 while HBL can be taken, and for
 * 10 ms after (ipl_task only) */
static uint64_t tl_l2_last;
static inline int tl_l2_ok(void)
{
  const uint64_t n = tl_now();
  if (g_irq_mask <= 2)
  {
    tl_l2_last = n;
    return 1;
  }
  return n - tl_l2_last < (psctrl_cntfrq ? psctrl_cntfrq : 54000000ULL) / 100;
}
extern volatile uint8_t g_buserr;
#ifdef __cplusplus
extern "C"
#endif
void pistorm_stram_memcfg_snoop(unsigned int a, unsigned int v, int size);
/* $FF8001: the real MMU keeps the board's own configuration whatever the
 * guest writes, and the guest reads back its own value. See
 * pistorm_stram_phys_init() in pistorm_natmem.cpp.
 *
 * Braces, not the bare `extern "C"` the line above uses: that form binds
 * to ONE declaration, so the three below took C++ linkage and the link
 * failed on pistorm_stram_phys_init(). */
#ifdef __cplusplus
extern "C" {
#endif
void pistorm_stram_phys_init(void);
unsigned int pistorm_stram_memcfg_bus_value(unsigned int a, unsigned int v,
                                            int size);
int pistorm_stram_memcfg_read_shim(unsigned int a, int size,
                                   unsigned int *out);
#ifdef __cplusplus
}
#endif

static inline void cpu_data_fc(void)
{
  fc = 5; /* supervisor data */
}

static inline bool blitter_disabled_addr(uint32_t address)
{
  if ((address & 0xFF000000u) == 0xFF000000u)
    address &= 0x00FFFFFFu;
  address &= 0x00FFFFFFu;
  return !emulator_config_blitter_enabled() && address >= 0x00FF8A00u && address < 0x00FF8C00u;
}

static uint32_t mfp_eoi8_writes;
static uint32_t mfp_eoi16_writes;
static uint32_t mfp_eoi_last_addr;
static uint32_t mfp_eoi_last_value;
static uint8_t mfp_eoi_last_fc;
static uint8_t mfp_write_shadow[0x30];
static uint64_t mfp_write_valid;
static uint32_t mfp_write_total;
struct mfp_write_log_s {
  uint32_t addr;
  uint32_t value;
  uint8_t word;
  uint8_t fc;
};
static mfp_write_log_s mfp_write_log[8];
static uint8_t mfp_write_log_pos;
extern "C" volatile uint32_t pistorm_mfp_iack_counts[16];
extern "C" volatile uint8_t pistorm_mfp_last_iack_vector;

#define MFP_WRITE_TRACKING 0
#define MFP_DIAG_BUS_SNAPSHOT 0
#define MFP_DIAG_MISSING_SUMMARY 0
#define ATARI_IRQ_RAW_DIAG 0
#define ATARI_IRQ_MISSING_DIAG 0
#define PISTORM_SERIAL_IRQ 0

static inline bool mfp_eoi_addr(uint32_t addr)
{
  uint32_t folded = addr & 0x00FFFFFFu;
  return folded == 0x00FFFA0Fu || folded == 0x00FFFA11u;
}

static inline bool mfp_reg_addr(uint32_t addr)
{
  uint32_t folded = addr & 0x00FFFFFFu;
  return folded >= 0x00FFFA00u && folded < 0x00FFFA30u;
}

static inline void mfp_shadow_byte(uint32_t addr, uint8_t value)
{
  uint32_t folded = addr & 0x00FFFFFFu;
  if (folded >= 0x00FFFA00u && folded < 0x00FFFA30u)
  {
    uint32_t index = folded - 0x00FFFA00u;
    mfp_write_shadow[index] = value;
    mfp_write_valid |= (1ULL << index);
  }
}

extern "C" void mfp_note_write(uint32_t addr, uint32_t value, bool word)
{
#if !MFP_WRITE_TRACKING
  (void)addr;
  (void)value;
  (void)word;
  return;
#endif

  if (!mfp_reg_addr(addr))
    return;

  uint32_t folded = addr & 0x00FFFFFFu;
  mfp_write_log[mfp_write_log_pos].addr = folded;
  mfp_write_log[mfp_write_log_pos].value = word ? (value & 0xFFFFu) : (value & 0xFFu);
  mfp_write_log[mfp_write_log_pos].word = word ? 1 : 0;
  mfp_write_log[mfp_write_log_pos].fc = fc;
  mfp_write_log_pos = (uint8_t)((mfp_write_log_pos + 1) & 7);
  mfp_write_total++;

  if (word)
  {
    mfp_shadow_byte(folded, (uint8_t)(value >> 8));
    mfp_shadow_byte(folded + 1, (uint8_t)value);
  }
  else
  {
    mfp_shadow_byte(folded, (uint8_t)value);
  }

  if (mfp_eoi_addr(addr))
  {
    if (word)
      mfp_eoi16_writes++;
    else
      mfp_eoi8_writes++;

    mfp_eoi_last_addr = folded;
    mfp_eoi_last_value = word ? (value & 0xFFFFu) : (value & 0xFFu);
    mfp_eoi_last_fc = fc;
  }

}

extern "C" void pistorm_mfp_ier_note(uint32_t addr, uint32_t value, int size);
extern "C" void mfp_note_eoi_write(uint32_t addr, uint32_t value, bool word)
{
  rt_mfp(addr, value, word);             /* PISTORM_RASTER_TRACE */
  pistorm_mfp_ier_note(addr, value, word ? 2 : 1);   /* newcpu.cpp IACK GUARD */
  mfp_note_write(addr, value, word);
}

#if MYWTC

/* --- Configuration & Addresses --- */
#define ADDR_DMA_DATA 0x00FF8604   // DMA Sector Count / Data
#define ADDR_DMA_STATUS 0x00FF8606 // DMA Status (Read) / Mode (Write)
#define ADDR_DMA_PTR_HI 0x00FF8608
#define ADDR_DMA_PTR_MID 0x00FF860A
#define ADDR_DMA_PTR_LO 0x00FF860C
#define ADDR_MFP_GPIP 0x00FFFA01 // MFP General Purpose I/O
#define ADDR_MFP_IPRA 0x00FFFA07 // Interrupt Pending Register A
#define ADDR_MFP_IERA 0x00FFFA09 // Interrupt Enable Register A

/* --- Global State --- */
uint8_t *st_ram_cache = NULL;

#endif

extern uae_u8 *natmem_offset;


void wait_ns(uint64_t nanoseconds)
{
  /* Busy-wait on the ARM generic timer (CNTVCT_EL0) instead of clock_gettime.
   * This runs in the ipl_task poll loop (and bus timing) millions of times/sec;
   * clock_gettime is a ~40ns vdso call and was showing as ~40% of the whole
   * profile. CNTVCT_EL0 is a single mrs (~1ns), no vdso, no memory access. */
  static uint64_t freq = 0;                 /* CNTFRQ_EL0, read once */
  if (!freq)
  {
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!freq)
      freq = 54000000ULL;                   /* Pi 4 arch-timer fallback */
  }

  uint64_t start, now;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(start));
  const uint64_t target = start + (nanoseconds * freq) / 1000000000ULL;

  do
  {
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    asm volatile("yield" ::: "memory");
  } while (now < target);
}

/*
 * Atari ST Interrupt handling task
 * Offload the detection to this task to optimise the cpu_task ()
 */
// Helper to get current time in microseconds
uint64_t get_time_us()
{
  auto now = std::chrono::steady_clock::now();
  return std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
}

static uint32_t mfp_diag_buserr_mask;

static uint8_t mfp_diag_read8(uint32_t addr, unsigned bit)
{
  uint8_t old_fc = fc;
  uint8_t value;

  fc = 5; /* supervisor data */
  g_buserr = 0;
  value = ps_read_8(addr);
  if (g_buserr)
    mfp_diag_buserr_mask |= (1u << bit);
  g_buserr = 0;
  fc = old_fc;
  return value;
}

static void mfp_diag_dump(const char *why)
{
#if !MFP_DIAG_BUS_SNAPSHOT && !MFP_DIAG_MISSING_SUMMARY
  (void)why;
  return;
#endif
#if MFP_DIAG_BUS_SNAPSHOT
  mfp_diag_buserr_mask = 0;
  uint8_t gpip  = mfp_diag_read8(0x00FFFA01, 0);
  uint8_t aer   = mfp_diag_read8(0x00FFFA03, 1);
  uint8_t ddr   = mfp_diag_read8(0x00FFFA05, 2);
  uint8_t iera  = mfp_diag_read8(0x00FFFA07, 3);
  uint8_t ierb  = mfp_diag_read8(0x00FFFA09, 4);
  uint8_t ipra  = mfp_diag_read8(0x00FFFA0B, 5);
  uint8_t iprb  = mfp_diag_read8(0x00FFFA0D, 6);
  uint8_t isra  = mfp_diag_read8(0x00FFFA0F, 7);
  uint8_t isrb  = mfp_diag_read8(0x00FFFA11, 8);
  uint8_t imra  = mfp_diag_read8(0x00FFFA13, 9);
  uint8_t imrb  = mfp_diag_read8(0x00FFFA15, 10);
  uint8_t vr    = mfp_diag_read8(0x00FFFA17, 11);
  uint8_t tcdcr = mfp_diag_read8(0x00FFFA1D, 12);
  uint8_t tcdr  = mfp_diag_read8(0x00FFFA23, 13);
  uint8_t tddr  = mfp_diag_read8(0x00FFFA25, 14);

  fprintf(stderr,
          "[MFPDUMP] %s berr=%04X GPIP=%02X AER=%02X DDR=%02X IER=%02X/%02X IPR=%02X/%02X ISR=%02X/%02X IMR=%02X/%02X VR=%02X TCDCR=%02X TDRC/D=%02X/%02X EOI8=%u last=%06X:%04X fc=%u IACKlast=%02X IACK45=%u IACK46=%u\n",
          why, mfp_diag_buserr_mask, gpip, aer, ddr, iera, ierb, ipra, iprb, isra, isrb, imra, imrb,
          vr, tcdcr, tcdr, tddr,
          mfp_eoi8_writes, mfp_eoi_last_addr,
          mfp_eoi_last_value, mfp_eoi_last_fc, pistorm_mfp_last_iack_vector,
          pistorm_mfp_iack_counts[5], pistorm_mfp_iack_counts[6]);
#else
#define MFP_SHADOW(off) ((mfp_write_valid & (1ULL << (off))) ? mfp_write_shadow[(off)] : 0xFF)
  fprintf(stderr,
          "[MFPMISS] %s writes=%u IER=%02X/%02X IPR=%02X/%02X ISR=%02X/%02X IMR=%02X/%02X EOI8=%u last=%06X:%04X fc=%u IACKlast=%02X IACK45=%u IACK46=%u\n",
          why, mfp_write_total,
          MFP_SHADOW(0x07), MFP_SHADOW(0x09),
          MFP_SHADOW(0x0B), MFP_SHADOW(0x0D),
          MFP_SHADOW(0x0F), MFP_SHADOW(0x11),
          MFP_SHADOW(0x13), MFP_SHADOW(0x15),
          mfp_eoi8_writes,
          mfp_eoi_last_addr, mfp_eoi_last_value, mfp_eoi_last_fc,
          pistorm_mfp_last_iack_vector,
          pistorm_mfp_iack_counts[5], pistorm_mfp_iack_counts[6]);
#undef MFP_SHADOW
#endif
}

//#define ATARI_IRQ_RATE_PROFILE
/* PISTORM_IPL_STATS=1 helper: report interrupt EPISODE and DELIVERY rates
 * once per second, from a thread that is free to syscall.
 *
 * ep*  = how often the Atari's IPL line ENTERED that level
 * del* = how many interrupts we then PRESENTED to the guest
 *
 * On a 50 Hz RGB screen ep4 should read ~50 (60 Hz: ~60, mono: ~71.4).
 * Reading the two together says which half is wrong:
 *   ep4 ~= del4 ~= 50  - interrupts are fine, look elsewhere
 *   ep4 ~= 50, del4 higher - redelivery inside one blanking interval
 *   ep4 itself too high - the line is seen at level 4 more often than
 *                         the video hardware can possibly produce it */
/* Human name for a pistorm_cpu_hostop code (see WHAT THE CPU THREAD IS
 * DOING). Stats thread only. */
static void hostop_name(uint32_t op, char *nm, size_t len)
{
  static const char *const nf_names[] = {
    "NAME", "VERSION", "STDERR", "ETHERNET", "HOSTFS", "FVDI", "MP3",
    "VIDEO", "PSCTRL", "PSIMG", "STBOX", "PSPDF", "PSWEB", "FVDICON",
    "PSVIDEL", "PSDOS", "HOSTDOS", "PS3D", "PSPAD"
  };
  static const char *const fvdi_names[] = {
    "GET_VERSION", "GET_PIXEL", "PUT_PIXEL", "MOUSE", "EXPAND_AREA",
    "FILL_AREA", "BLIT_AREA", "LINE", "FILL_POLYGON", "GET_HWCOLOR",
    "SET_COLOR", "GET_FBADDR", "SET_RESOLUTION", "GET_WIDTH",
    "GET_HEIGHT", "OPENWK", "CLOSEWK", "GETBPP", "EVENT", "TEXT_AREA",
    "GETCOMPONENT", "SCALE2_TO_SCREEN"
  };
  if (op & HOSTOP_NF)
  {
    unsigned idx = (op >> 8) & 0xFFu, sub = op & 0xFFu;
    const char *fn = idx < sizeof nf_names / sizeof nf_names[0]
                     ? nf_names[idx] : "?";
    if (idx == 5 && sub < sizeof fvdi_names / sizeof fvdi_names[0])
      snprintf(nm, len, "NF %s.%s", fn, fvdi_names[sub]);
    else
      snprintf(nm, len, "NF %s.%u", fn, sub);
  }
  else if (op & HOSTOP_JIT_COMPILE)
    snprintf(nm, len, "JIT compile");
  else if (op & 0x20000000u)
    snprintf(nm, len, "JIT flush");
  else
    snprintf(nm, len, "other");
}

static void *ipl_stats_task(void *)
{
  unsigned p2 = 0, p4 = 0, p6 = 0, q2 = 0, q4 = 0, q6 = 0;

  for (;;)
  {
    struct timespec ts = { 1, 0 };
    unsigned e2, e4, e6, d2, d4, d6;

    nanosleep(&ts, NULL);

    e2 = pistorm_ipl_ep2;  e4 = pistorm_ipl_ep4;  e6 = pistorm_ipl_ep6;
    d2 = pistorm_ipl_lat2; d4 = pistorm_ipl_lat4; d6 = pistorm_ipl_lat6;
    /* VBLs taken: read at the same moment as the episode counters and
     * scaled to the real length of the window. Before, it was read after
     * the first fprintf; a slow log write in between (Bad Apple, regress
     * 12 Nov: "taken=70/s" in the same second as ep4=60, every level-4
     * gap 15-25 ms) moved the window, so a 60 Hz screen read 61 or 70. */
    const uint32_t vbl_now = pistorm_vbl_taken;
    const unsigned vrearm_now = pistorm_ipl_vbl_rearm, hrearm_now = pistorm_ipl_hbl_rearm;
    struct timespec vts;
    clock_gettime(CLOCK_MONOTONIC, &vts);
    const uint64_t vns = (uint64_t)vts.tv_sec * 1000000000ull + (uint64_t)vts.tv_nsec;

    fprintf(stderr,
            "[ipl] ep2=%u ep4=%u ep6=%u | del2=%u del4=%u del6=%u  (per second)\n",
            e2 - p2, e4 - p4, e6 - p6, d2 - q2, d4 - q4, d6 - q6);
    {
      static uint32_t pv;
      static unsigned pr;
      static uint64_t pvns;
      uint32_t nv = vbl_now;
      static unsigned ph;
      unsigned nr = vrearm_now, nh = hrearm_now;
      const uint64_t win = pvns ? vns - pvns : 1000000000ull;
      const unsigned per_s = (unsigned)(((uint64_t)(nv - pv) * 1000000000ull + win / 2) / win);
      fprintf(stderr, "[ipl]   vbl: taken=%u/s pre-empted+re-latched=%u/s"
              "  hbl: held level re-armed=%u/s\n",
              per_s, nr - pr, nh - ph);
      pv = nv; pr = nr; ph = nh; pvns = vns;
    }
    {
      static unsigned pp, pb, pt;
      unsigned np = pistorm_ipl_passes, nb = pistorm_ipl_busy,
               nt = pistorm_ipl_txn;
      fprintf(stderr,
              "[ipl]   loop: passes=%u/s busy=%u/s txn=%u/s%s\n",
              np - pp, nb - pb, nt - pt,
              (np - pp) < 1000 ? "   <- NOT SAMPLING: the loop is not going"
                                 " round, every count above is a loop pass"
                               : "");
      pp = np; pb = nb; pt = nt;
    }
    {
      /* Delivery age (see DELIVERY AGE above) and the longest unsampled
       * stretch. 54 ticks = 1 us on the Pi 4 arch timer; divided here, on
       * the thread that is allowed to. */
      static unsigned pl, pk, pr, pd, pm, pc;
      uint64_t f = psctrl_cntfrq ? psctrl_cntfrq : 54000000ULL;
      uint64_t dmax = pistorm_ipl_dlv_max;
      uint64_t bmax = pistorm_ipl_busy_run_max;
      unsigned nl = pistorm_ipl_dlv_late, nk = pistorm_ipl_rekicks;
      unsigned nr = ps_acia_kbd_rescued, nd = ps_acia_kbd_dropped;
      unsigned nm = pistorm_ipl_rescue_masked;
      unsigned nc = pistorm_ipl_rescue_incall;
      pistorm_ipl_dlv_max = 0;
      pistorm_ipl_busy_run_max = 0;
      fprintf(stderr,
              "[ipl]   delivery: max=%lluus >1ms=%u rekicks=%u "
              "acia-rescued=%u (masked %u, in-call %u) dropped=%u | "
              "longest unsampled=%lluus%s\n",
              (unsigned long long)(dmax * 1000000ULL / f), nl - pl, nk - pk,
              nr - pr, nm - pm, nc - pc, nd - pd,
              (unsigned long long)(bmax * 1000000ULL / f),
              (dmax * 1000000ULL / f) > 1280
                  ? "   <- LONGER THAN ONE ACIA CHARACTER (1.28ms)" : "");
      pl = nl; pk = nk; pr = nr; pd = nd; pm = nm; pc = nc;
      {
        static unsigned pmb;
        unsigned nmb = ps_handoff_mb_n;
        fprintf(stderr, "[ipl]   cycle hand-offs: %u/s (membarrier), overlaps %u total\n",
                nmb - pmb, ps_handoff_overlap_n);
        pmb = nmb;
      }
      {
        extern int stram_wb_on;         /* PISTORM_WRBEHIND, stram_wb.c */
        extern unsigned long stram_wb_deferred, stram_wb_direct_after,
                             stram_wb_pushed, stram_wb_flushes, stram_wb_max;
        if (stram_wb_on) {
          static unsigned long pd, pa, pp, pf;
          unsigned long d = stram_wb_deferred, a = stram_wb_direct_after,
                        pu = stram_wb_pushed, f = stram_wb_flushes;
          fprintf(stderr, "[ipl]   write-behind: %lu/s deferred in handlers, %lu/s queued "
                  "behind them, %lu/s pushed out (full), %lu/s forced flushes, deepest %lu\n",
                  d - pd, a - pa, pu - pp, f - pf, stram_wb_max);
          pd = d; pa = a; pp = pu; pf = f;
        }
      }
      {
        uint64_t cmax = pistorm_ipl_call_max;
        uint32_t cop  = pistorm_ipl_call_max_op;
        pistorm_ipl_call_max = 0;
        if (cmax * 1000000ULL / f >= 500)
        {
          char nm2[48];
          hostop_name(cop, nm2, sizeof nm2);
          fprintf(stderr, "[ipl]   longest host call (or back-to-back run of one): %lluus in %s\n",
                  (unsigned long long)(cmax * 1000000ULL / f), nm2);
        }
      }
    }
    {
      /* Where the late time went (WHAT THE CPU THREAD IS DOING). */
      char lb[400];
      int ll = 0;
      for (int ls = 0; ls < IPL_LATE_SLOTS; ls++)
      {
        unsigned n = pistorm_ipl_late_n[ls];
        if (!n)
          continue;
        char nm[48];
        hostop_name(pistorm_ipl_late_op[ls], nm, sizeof nm);
        if (ll < (int)sizeof lb - 64)
          ll += snprintf(lb + ll, sizeof lb - (size_t)ll, " %s=%u", nm, n);
      }
      for (int ls = 0; ls < IPL_LATE_SLOTS; ls++)
        pistorm_ipl_late_n[ls] = 0;
      if (ll)
        fprintf(stderr, "[ipl]   late in (x ~15us):%s\n", lb);
    }
    {
      static unsigned pg[4], pl[4];
      unsigned g[4], l[4];
      for (int i = 0; i < 4; i++) { g[i] = pistorm_ipl4_gap[i]; l[i] = pistorm_ipl4_len[i]; }
      fprintf(stderr,
              "[ipl]   level 4: gap <5ms=%u 5-15=%u 15-25=%u >25=%u | held <50us=%u <500us=%u <3ms=%u >=3ms=%u\n",
              g[0] - pg[0], g[1] - pg[1], g[2] - pg[2], g[3] - pg[3],
              l[0] - pl[0], l[1] - pl[1], l[2] - pl[2], l[3] - pl[3]);
      for (int i = 0; i < 4; i++) { pg[i] = g[i]; pl[i] = l[i]; }
    }

    /* WHAT THE VIDEO HARDWARE IS ACTUALLY DOING, beside the counters -
     * because "games run at 72 Hz" has two completely different causes
     * and ep4 alone does not separate them:
     *
     *   rez=2 (640x400)  the Shifter really IS in high resolution. The
     *                    machine makes 71.4 VBLs a second and ep4 is
     *                    telling the truth. TOS chose that from the
     *                    monitor-detect bit - look at mono/reads/glitch
     *                    below, and `monitor colour` in the build is the
     *                    override.
     *   rez=0 or 1, ep4 ~72   the Shifter is at 50/60 Hz and cannot make
     *                    that many VBLs. The extra ones are ours.
     *   del4 > ep4       redelivery inside one blanking interval.
     *
     * mono= is the debounced monitor-detect bit as the guest sees it,
     * reads= how many times the guest has looked at it, glitch= reads
     * that disagreed with the held value and were discarded. A high
     * glitch count with rez=2 is the wire; reads=0 with rez=2 means TOS
     * did not get high resolution from this bit at all.
     *
     * Read at FC=5 (supervisor data) rather than through the CPU
     * thread's shared fc global, and only once a second. */
    {
      uint8_t berr = 0;
      uint8_t rez  = ps_read_8_quiet (0x00FF8260u, 5, &berr) & 0x03u;
      uint8_t sync = ps_read_8_quiet (0x00FF820Au, 5, &berr) & 0x03u;
      /* The bus read above is one sample of a register over the wire.
       * rtg.hw_rez and pistorm_guest_hz are the SNOOPED truth - the last
       * value the guest actually wrote to $FF8260/$FF820A, captured in
       * st_video_snoop8(). If those two disagree with the bus read, the
       * bus read is the one to distrust, and 71.4 here with 320x200
       * there means the machine really did go to mono timing. */
      extern volatile double pistorm_guest_hz;
      fprintf(stderr,
              "[ipl]   shifter: rez=%u (%s) sync=%s | snooped rez=%02X "
              "guest=%.1fHz | mono=%s reads=%u glitch=%u\n",
              rez,
              rez == 0 ? "320x200" : rez == 1 ? "640x200" :
              rez == 2 ? "640x400 - 71.4 Hz" : "?",
              (sync & 2u) ? "50Hz" : "60Hz",
              (unsigned)rtg.hw_rez, (double)pistorm_guest_hz,
              ps_gpip7_force == 1 ? "FORCED mono" :
              ps_gpip7_force == 2 ? "FORCED colour" :
              ps_gpip7_stable < 0 ? "never read" :
              ps_gpip7_stable ? "colour" : "MONO",
              ps_gpip7_reads, ps_gpip7_glitches);
    }
    /* What is on the screen, for tools/regress games: a hash of the 32000
     * bytes at the guest's screen base, read from the emulator's RAM image
     * (no bus access), and the guest pc at that moment. A hash that stops
     * changing is a static screen; the pc says whether it is the program's
     * code or TOS's. */
    if (natmem_offset) {
      const uint32_t sb = ((uint32_t)rtg.high << 16) | ((uint32_t)rtg.mid << 8);
      uint32_t h = 2166136261u, spc = 0, sic = 0;
      uint8_t smask = 0, shnd = 0;
      if (sb + 32000u <= 0x00400000u) {
        const uint8_t *q = natmem_offset + sb;
        for (unsigned i = 0; i < 32000u; i++)
          h = (h ^ q[i]) * 16777619u;
      }
      pistorm_cpu_peek(&spc, &sic, &smask, &shnd);
      fprintf(stderr, "[ipl]   screen: base=%06X crc=%08X pc=%06X\n",
              (unsigned)sb, (unsigned)h, (unsigned)spc);
    }

    /* A screen in 320x200 at 50 Hz makes 50 VBLs. More than 60 delivered
     * in a second is the fault, so dump what led up to it - once. */
    if (!pistorm_ipl_trc_shown && (d4 - q4) > 60)
    {
      unsigned n = pistorm_ipl_trc_n;
      unsigned have = n < IPL_TRC_MAX ? n : IPL_TRC_MAX;
      unsigned first = n - have;
      uint64_t t0 = pistorm_ipl_trc[first % IPL_TRC_MAX].t;
      fprintf(stderr, "[ipl] --- BAD SECOND (del4=%u): last %u transitions, "
                      "us since the first ---\n", d4 - q4, have);
      for (unsigned i = 0; i < have; i++)
      {
        unsigned k = (first + i) % IPL_TRC_MAX;
        fprintf(stderr, "[ipltrc] %8llu  %u->%u  %s\n",
                (unsigned long long)((pistorm_ipl_trc[k].t - t0) / 54u),
                pistorm_ipl_trc[k].from, pistorm_ipl_trc[k].to,
                ipl_trc_act[pistorm_ipl_trc[k].act < 6
                            ? pistorm_ipl_trc[k].act : 5]);
      }
      fprintf(stderr, "[ipl] --- end of trace ---\n");
      pistorm_ipl_trc_shown = 1;   /* stops recording too - see IPL_TRC */
    }

    p2 = e2; p4 = e4; p6 = e6;
    q2 = d2; q4 = d4; q6 = d6;
  }
  return NULL;
}

/* Falcon TOS mode (see the ROM detection in main): Videl, the DSP and
 * the sound matrix answer from reset, as on a Falcon, and $FF8006 tells
 * TOS what a Falcon would: VGA monitor and the ST-RAM size it sizes
 * memory from (bits 5, 4, 1; bits 3-2 = 01, two ROM wait states). */
static int g_falcon_tos;
int emulator_falcon_tos(void) { return g_falcon_tos; }
/* the CT60's own TOS (ct60tos) on `machine ct60`: the card's flash, SDRAM
 * module and registers answer (falcon/ct60_card.c, mapped in jit_mem_init) */
static int g_ct60_tos;
extern "C" int emulator_ct60_tos(void) { return g_ct60_tos; }

/* the temperature the CT60 TOS shows as its 68060's: the Pi's */
extern "C" int emulator_ct60_temp(void)
{
  int mc = 40000;
  FILE *f = fopen ("/sys/class/thermal/thermal_zone0/temp", "r");
  if (f) {
    if (fscanf (f, "%d", &mc) != 1) mc = 40000;
    fclose (f);
  }
  return mc / 1000;
}
/* TOS 3.0x on `machine tt`: the TT's own chips answered on the Pi
 * (platforms/atari/tt/tt_hw.c, doc/TT-DESIGN.md) */
static int g_tt;
int emulator_tt(void) { return g_tt; }

extern "C" uint32_t pistorm_stram_top(void);   /* pistorm_natmem.cpp */
static void falcon_tos_arm(int cold)
{
  if (ct60_card_present ())
    ct60_card_reset ();
  if (g_tt) {                          /* a TT: RTC, SCC, 5380 (falcon_tos) */
    falcon_tos_reset();                /* and the TT's own (tt_hw)          */
    tt_hw_reset(cold);
    return;
  }
  if (!g_falcon_tos)
    return;
  falcon_tos_reset();                  /* RTC interrupt bits, SCC pointers */
  if (cold && psvidel_configured())
    psvidel_cold();                    /* TOS boots cold: $FF8007 bit 6 */
  extern uint32_t emulator_config_stram_size(void);
  uint32_t ram = emulator_config_stram_size();
  if (!ram || ram > 0x00400000u)
    ram = 0x00400000u;                 /* the flat 4MB guest model */
  if (pistorm_stram_top() > 0x00400000u)
    ram = pistorm_stram_top();         /* falcon_stram 14M */
  /* TOS 4.04 (E0013A): d1 = b1 | b4<<1 | b5<<2 of $FF8006's high byte,
   * RAM = 512K << d1, d1 = 5 meaning 14MB. Bits 3-2 = 01: ROM waits. */
  uint8_t mem = ram >= 0x00E00000u ? 0x26 :
                ram >= 0x00400000u ? 0x16 : ram >= 0x00200000u ? 0x14 :
                ram >= 0x00100000u ? 0x06 : 0x04;
  if (psvidel_configured()) {
    psvidel_set_sysconfig((uint8_t)(0x80u | mem));   /* VGA */
    psvidel_enable(0x001Au);                          /* VGA 640x480x16 */
  }
  if (falcon_configured())
    falcon_arm();
}

extern "C" {
volatile uint64_t pistorm_l6_hold_ticks;   /* last level-6 episode length */
volatile uint8_t  pistorm_vbl_from6;       /* last VBL sighting left a 6  */
}
static void *ipl_task(void *)
{
  cpu_set_t cpuset;
  pthread_t thread;
  uint16_t status;
  uint8_t ipl;
  uint64_t irq_diag_next = 0;
  uint64_t irq_watch_next = 0;
  uint32_t raw_ipl0 = 0, raw_ipl2 = 0, raw_ipl4 = 0, raw_ipl6 = 0, raw_other = 0;
  uint32_t latched_ipl2 = 0, latched_ipl4 = 0, latched_ipl6 = 0;
  uint8_t ipl_cand = 0;                 /* synchronizer candidate level  */
  uint64_t ipl_cand_tick = 0;           /* arch-timer stamp of candidate */
  /* sampling period, see the wait at the end of the pass */
  uint64_t ipl_pass_ns = 15000;
  {
    const char *e = getenv("PISTORM_IPL_PASS_NS");
    if (e && *e)
    {
      long v = atol(e);
      if (v >= 250 && v <= 100000)
      {
        ipl_pass_ns = (uint64_t)v;
        fprintf(stderr, "[MAIN] IPL sampled every %ld ns (PISTORM_IPL_PASS_NS; default 15000)\n", v);
      }
      else
        fprintf(stderr, "[MAIN] PISTORM_IPL_PASS_NS=%s ignored (250..100000)\n", e);
    }
  }
  /* IDLE CPU, FAST LOOK: see the wait at the end of the pass */
  uint64_t ipl_idle_ns = 1000;
  {
    const char *e = getenv("PISTORM_IPL_IDLE_NS");
    if (e && *e)
    {
      long v = atol(e);
      if (v == 0 || (v >= 250 && v <= 100000))
      {
        ipl_idle_ns = (uint64_t)v;
        fprintf(stderr, "[MAIN] IPL sampled every %ld ns while the CPU thread waits "
                "(PISTORM_IPL_IDLE_NS; default 1000, 0 = off)\n", v);
      }
      else
        fprintf(stderr, "[MAIN] PISTORM_IPL_IDLE_NS=%s ignored (0, or 250..100000)\n", e);
    }
  }
  uint64_t ipl_pass_ticks, ipl_idle_ticks;
  {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f)
      f = 54000000ULL;                  /* Pi 4 arch-timer fallback */
    ipl_pass_ticks = ipl_pass_ns * f / 1000000000ULL;
    ipl_idle_ticks = ipl_idle_ns * f / 1000000000ULL;
  }
  /* av_held for level 2 expires after one line - see "HBL HELD" below */
  uint64_t av2_rearm_ticks, av2_tick = 0;
  {
    uint64_t ns = 64000;
    const char *e = getenv("PISTORM_HBL_REARM_NS");
    if (e && *e)
    {
      long v = atol(e);
      if (v == 0 || (v >= 20000 && v <= 1000000))
        ns = (uint64_t)v;
      else
        fprintf(stderr, "[MAIN] PISTORM_HBL_REARM_NS=%s ignored (0, or 20000..1000000)\n", e);
    }
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f)
      f = 54000000ULL;                  /* Pi 4 arch-timer fallback */
    av2_rearm_ticks = ns * f / 1000000000ULL;
    if (ns != 64000)
      fprintf(stderr, "[MAIN] HBL held-level re-arm %s (PISTORM_HBL_REARM_NS=%llu; default 64000)\n",
              ns ? "on" : "off", (unsigned long long)ns);
  }
  const char *ipl_raw_env = getenv("PISTORM_IPL_RAW");
  const int ipl_raw = (ipl_raw_env && *ipl_raw_env == '1');
  uint8_t trc_last = 0;                 /* last level put in the trace */
#define IPL_TRC(f, t_, a)                                              \
  do {                                                                 \
    if (tl_on == 1 && ((a) != 2 || tl_min == 2) &&                     \
        (TL_LVL(f) || TL_LVL(t_)))                                     \
      tl_push(0, 'I', (f), (t_), (a),                                  \
              ((uint32_t)g_irq << 8) | g_irq_mask);                    \
    if (pst_dbg_ipl_stats && !pistorm_ipl_trc_shown) {                 \
      unsigned n_ = pistorm_ipl_trc_n % IPL_TRC_MAX;                   \
      uint64_t tt_;                                                    \
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(tt_));              \
      pistorm_ipl_trc[n_].t    = tt_;                                  \
      pistorm_ipl_trc[n_].from = (f);                                  \
      pistorm_ipl_trc[n_].to   = (t_);                                 \
      pistorm_ipl_trc[n_].act  = (a);                                  \
      pistorm_ipl_trc_n++;                                             \
    }                                                                  \
  } while (0)
  /* ipl_confirm_ticks and av4_refract_ticks used to be locals computed
   * once here. They are now published globals (psctrl_tunables), because
   * this loop runs on core 3 at SCHED_FIFO and must not divide: the
   * settings handler does the ns -> tick conversion on the CPU thread and
   * stores the result, and this loop just reads it. */
#define ipl_confirm_ticks  ((uint64_t)pst_ipl_confirm_ticks)
#define av4_refract_ticks  ((uint64_t)pst_vbl_refract_ticks)
  uint8_t  av_held = 0;                 /* autovector level already latched
                                           this assertion episode (2/4)   */
  uint64_t av4_last_tick = 0;           /* last level-4 latch (refractory) */
  /* VBL PRE-EMPTED. A level-4 latch the CPU had not yet taken when a
   * higher level overwrote g_irq. Turrican II (PISTORM_IPL_TIMELINE,
   * 30 Oct 2026): the VBL latched 0.1 us after the line went to 4, Timer C
   * raised the line to 6 about 18 us later - before the CPU took the 4 -
   * and g_irq became 6. The line came back to 4 after Timer C's IACK, but
   * the 5 ms refractory (meant for the SAME VBL seen again) refused it:
   * that VBL arrived only when the refractory ran out, 5-10 ms late, and
   * VBL-to-VBL ran 10-30 ms. The game re-syncs its raster code every VBL;
   * the screen jumped. The refractory now lets the line back in once,
   * but only if the CPU has still taken no VBL since this one latched
   * (vbl_latch_seq vs pistorm_vbl_taken): an earlier attempt compared
   * against the count at pre-emption time, raced a CPU that was already
   * taking the 4, and gave ~10 doubled VBLs a second. */
  uint8_t  vbl_preempt = 0;
  uint32_t vbl_latch_seq = 0;
  {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f)
      f = 54000000ULL;                  /* Pi 4 arch-timer fallback */
    psctrl_cntfrq = f;                  /* the setter needs it too */
    psctrl_tunables_ipl_recalc();
  }

  /* CPU-EXIT REQUESTS THAT GET LOST.
   *
   * jit_request_cpu_exit() does two things: it ORs SPCFLAG_BRK into
   * regs.spcflags (atomic) and stores -1 into the JIT's countdown
   * (pissoff). Only the SECOND one stops compiled code: a translated
   * block ends with
   *     ldr w, [countdown]; sub w, w, #cycles; str w, [countdown];
   *     tbnz w, #31, popall_do_nothing
   * and never looks at spcflags (only a call-out to an interpreted
   * opcode inside a block checks them, and most blocks have none).
   * That load/sub/store is not atomic with respect to this thread. If
   * our -1 lands between the CPU thread's ldr and its str, the str
   * writes back (old - cycles) - positive unless the budget was nearly
   * spent anyway - and the request is gone: compiled code keeps
   * chaining until the countdown runs out ON ITS OWN, one whole
   * jit_power budget. That fits what doc/PERF-TUNING.md
   * records - a bigger jit_power makes the keyboard beep - when with a
   * reliable exit request the budget would have nothing to do with
   * interrupt latency at all.
   *
   * So a request is not fire-and-forget. From the latch until the CPU
   * thread consumes g_irq, it is re-issued once per loop pass, no more
   * often than kick_retry_ticks (10 us) - in practice every ~15 us, the
   * pass period: a lost one now costs one pass, not a chain budget. The compiled code is untouched - no extra load per block,
   * nothing added on the CPU thread's side. While nothing is pending
   * this is one untaken branch per pass.
   *
   * If the guest raises its mask above the pending level before taking
   * it, the follow-up stops here; MakeFromSR (newcpu.cpp) requests the
   * exit itself, on its own thread, when the mask comes back down. */
  const uint64_t kick_retry_ticks = psctrl_cntfrq / 100000u;      /* 10 us */
  /* STALL PROBE threshold (timeline only): PISTORM_STALL_US, default 25,
   * 0 = off; then a sample every 5 us while it lasts */
  uint64_t stall_ticks = 0, stall_last = 0;
  const uint64_t stall_every = psctrl_cntfrq / 200000u;           /* 5 us  */
  {
    const char *se = getenv("PISTORM_STALL_US");
    unsigned long su = se ? strtoul(se, NULL, 10) : 25ul;
    stall_ticks = (uint64_t)su * psctrl_cntfrq / 1000000ull;
  }
  /* FAST TIMER C WATCHDOG: on by default, PISTORM_MFP_WD_FAST=0 turns it
   * off. See the MFP in-service orphan watchdog in the loop below: it
   * samples once a second and acts on two samples, so a Timer C wedge
   * (garbled IACK) holds hz200 - and with it AES timers, MiNT, every game
   * clock - still for 1-2 s. This extra check looks at Timer C alone,
   * every 125 ms by the ARM counter (the same on every board), with the
   * same two-sample rule, so such a wedge would clear in 125-250 ms.
   *
   * Measured on the Pi 5 (PSCROWD, Dec 2026): with this check off, 5
   * Timer C wedges in 168 s of play, each a 2-3 s freeze; with it on, 0
   * in 272 s - and over 1,280 checks Timer C was never once caught in
   * service AND pending, the wedge's first sign: it did not form at all,
   * so the check never had to clear anything. Why its two reads 8 times a
   * second prevent the wedge is not known (MFP register reads have no
   * side effects; bus timing is the likely route). Every other channel
   * keeps the once-a-second rule untouched. */
  int wd_fast = 1;
  const uint64_t wdf_step = (psctrl_cntfrq ? psctrl_cntfrq : 54000000ULL) / 8u;
  {
    const char *e = getenv("PISTORM_MFP_WD_FAST");
    if (e && *e == '0')
    {
      wd_fast = 0;
      fprintf(stderr, "[MFP-WD] fast Timer C check off (PISTORM_MFP_WD_FAST=0)\n");
    }
  }
  const uint64_t dlv_late_ticks   = psctrl_cntfrq / 1000u;        /* 1 ms  */
  /* KEYBOARD ACIA RESCUE. A level 6 pending and unmasked this long has
   * not been taken because the CPU thread is somewhere it cannot take
   * one, however often we ask: field-measured, FVDI BLIT_AREA while
   * scrolling a picture held it off for up to 6.5 ms, 78 times in one
   * second, and a 6 ms stall outside every marked host call followed.
   * The keyboard ACIA overruns 1.28 ms after a byte arrives. So from
   * here on each pass empties the ACIA's receiver into the FIFO in
   * ps_protocol.c (see "keyboard ACIA receive rescue" there), which the
   * guest's own reads then serve first. No condition on WHERE the CPU
   * thread is: every guest read of the ACIA takes the FIFO and the chip
   * together under the bus lock, so a rescue is correct at any point.
   * 250 us leaves a full character of margin and is ten times the
   * normal delivery time, so a healthy system never gets here. */
  const uint64_t acia_rescue_ticks = psctrl_cntfrq / 4000u;       /* 250 us */
  /* ...and the same rescue when the level is MASKED. The follow-up above
   * only exists for a latch, and nothing is latched while the guest's
   * mask is at 6 or 7 - so a host call made with interrupts masked, or a
   * guest that keeps them masked, left the ACIA with no one to empty it.
   * Here the trigger is the confirmed LINE: level 6 held for 250 us means
   * nothing has acknowledged it, whatever the mask.
   *
   * ALL THREE TRIGGERS share one rate limit: a rescue at most every
   * 250 us. Each rescue is a bus-cycle hand-off, and that is a membarrier
   * (ps_protocol.c BUS OWNERSHIP): an IPI to the CPU thread's core. The
   * pending-6 trigger had no limit at all - GEMBench, 3 Nov 2026: 28,888
   * hand-offs a second, one per pass, while level-6 delivery ran late.
   * 250 us is still safe: a byte is taken within 250 us of the trigger,
   * and the next cannot complete for 1.28 ms. */
  const uint64_t acia_poll_ticks   = psctrl_cntfrq / 4000u;       /* 250 us */
  uint64_t l6_since = 0;                /* confirmed line entered 6    */
  /* THIRD TRIGGER: the CPU thread inside one host call for 250 us. A
   * byte arriving while the guest is already INSIDE its keyboard
   * interrupt raises nothing at all: channel 6 is in service, so the MFP
   * holds IRQ back and the IPL line never shows it - and a mouse packet
   * completing inside that handler calls the mouse vector, which draws
   * the pointer through fVDI, i.e. through a NatFeat. Neither trigger
   * above can see that case; this one does not look at the line. */
  uint64_t call_since = 0;              /* hostop seen non-zero since  */
  uint32_t call_op = 0;                 /* ...and which call it was    */
  uint64_t acia_polled = 0;             /* last rescue, any trigger    */
  uint8_t  kick_armed = 0;              /* a latch is waiting on the CPU  */
  uint64_t kick_latch_tick = 0;         /* when g_irq was raised          */
  uint64_t kick_last_tick = 0;          /* when the exit was last asked   */
  uint64_t busy_run_start = 0;          /* first failed trylock of a run  */
  /* 20 us: with the CPU thread's lock-free bus path a clean sample needs
   * ~0.7 us with no CPU bus access, which heavy bus traffic rarely leaves;
   * after 20 us of that the hand-off (ps_bus_lock_within) stops the CPU
   * thread for one sample instead (~0.7 us). */
  const uint64_t busy_spin_after = psctrl_cntfrq / 50000u;        /* 20 us */
  const uint64_t busy_spin_ticks = psctrl_cntfrq / 20000u;        /* 50 us  */
#define IPL_KICK()                                                     \
  do {                                                                 \
    uint64_t kt_;                                                      \
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(kt_));                \
    if (!kick_armed) {             /* age runs from the OLDEST latch */\
      kick_armed = 1;                                                  \
      kick_latch_tick = kt_;                                           \
    }                                                                  \
    kick_last_tick = kt_;                                              \
    jit_request_cpu_exit();                                            \
  } while (0)
  bool seen_ipl6 = false;
  unsigned no_ipl6_seconds = 0;
#ifdef ATARI_IRQ_RATE_PROFILE
  uint64_t irq_profile_next = 0;
  uint32_t irq_profile_ipl2 = 0;
  uint32_t irq_profile_ipl4 = 0;
  uint32_t irq_profile_ipl6 = 0;
#endif

  /* anchor this task to cpu3 */
  CPU_ZERO (&cpuset);
  CPU_SET (3, &cpuset);
  thread = pthread_self();
  pthread_setaffinity_np(thread, sizeof(cpuset), &cpuset);

  /* Keep the sampler under the normal scheduler. Running it as SCHED_FIFO at
   * priority 99 can starve the CPU/render paths when ET4000 is active. */
 

  while (!cpu_emulation_running);

  usleep(1000000);

  /* FDD 50 Hz "VBL" tick pacing, folded in from the old fdd_vbl_thread:
   * this loop owns core 3 outright and mostly burns it in wait_ns, so the
   * spare time services the tick for free. Paced on the arch timer
   * (CNTVCT_EL0, same clock as wait_ns) - no syscalls on the isolated core. */
  uint64_t fdd_freq;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(fdd_freq));
  if (!fdd_freq)
    fdd_freq = 54000000ULL;                 /* Pi 4 arch-timer fallback */
  const uint64_t fdd_step = fdd_freq / 50;  /* 20 ms */
  uint64_t fdd_next = 0;                    /* 0 = tick on first pass */

  while (cpu_emulation_running)
  {
    /* Pending-interrupt follow-up (see CPU-EXIT REQUESTS above). First in
     * the pass, ahead of every `continue`, so a busy bus cannot hold it
     * off. Reads g_irq/g_irq_mask only while a latch is outstanding. */
    if (kick_armed)
    {
      uint64_t kn;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(kn));
      const uint8_t pend = g_irq;
      if (pend == 0 || pend <= g_irq_mask)
      {
        /* Taken (g_irq consumed), or now masked - either by the guest,
         * after which MakeFromSR asks for the exit when the mask comes
         * back down, or by do_interrupt() itself, which raises the mask
         * before it clears g_irq. Both end the wait this latch put on
         * the line, so both are timed: a late delivery must not escape
         * the figure by being observed inside that window. */
        uint64_t age = kn - kick_latch_tick;
        if (age > pistorm_ipl_dlv_max)
          pistorm_ipl_dlv_max = age;
        if (age > dlv_late_ticks)
          pistorm_ipl_dlv_late++;
        kick_armed = 0;
      }
      else
      {
        if (pend == 6 && kn - kick_latch_tick > acia_rescue_ticks &&
            kn - acia_polled >= acia_poll_ticks)
        {
          acia_polled = kn;
          (void)ps_acia_kbd_rescue();
        }
      }
      if (kick_armed && tl_on == 1 && stall_ticks &&
          kn - kick_latch_tick >= stall_ticks && kn - stall_last >= stall_every)
      {
        /* STALL PROBE: latched, unmasked, still not taken */
        uint32_t spc = 0, sic = 0;
        uint8_t smask = 0, shnd = 0;
        stall_last = kn;
        pistorm_cpu_peek(&spc, &sic, &smask, &shnd);
        uint64_t age_us = (kn - kick_latch_tick) * 1000000ull / psctrl_cntfrq;
        tl_push(0, 'S', pistorm_cpu_phase, g_irq, smask, spc);
        tl_push(0, 'N', stram_wb_n > 255 ? 255 : (uint8_t)stram_wb_n, shnd,
                age_us / 4 > 255 ? 255 : (uint8_t)(age_us / 4), sic);
        tl_push(0, 'T', 0, 0, 0, ps_cpu_seq_peek());
      }
      if (kick_armed && kn - kick_last_tick >= kick_retry_ticks)
      {
        if (kn - kick_latch_tick > dlv_late_ticks)
        {
          /* already late: note what the CPU thread is inside (see
           * WHAT THE CPU THREAD IS DOING). A full table drops the
           * sample; the reader empties it once a second. */
          const uint32_t op = pistorm_cpu_hostop;
          for (int ls = 0; ls < IPL_LATE_SLOTS; ls++)
          {
            if (pistorm_ipl_late_n[ls] == 0)
            {
              pistorm_ipl_late_op[ls] = op;
              pistorm_ipl_late_n[ls] = 1;
              break;
            }
            if (pistorm_ipl_late_op[ls] == op)
            {
              pistorm_ipl_late_n[ls]++;
              break;
            }
          }
        }
        kick_last_tick = kn;
        pistorm_ipl_rekicks++;
        jit_request_cpu_exit();
      }
    }

    /* Host-call rescue and profile (see THIRD TRIGGER). One load per
     * pass; the timer is read only while a call is in progress. */
    {
      const uint32_t ho = pistorm_cpu_hostop;
      if (ho)
      {
        uint64_t cn;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cn));
        if (!call_since || ho != call_op)
        {
          call_since = cn;
          call_op = ho;
        }
        else
        {
          if (cn - call_since > pistorm_ipl_call_max)
          {
            pistorm_ipl_call_max = cn - call_since;
            pistorm_ipl_call_max_op = ho;
          }
          if (cn - call_since > acia_rescue_ticks &&
              cn - acia_polled >= acia_poll_ticks)
          {
            acia_polled = cn;
            if (ps_acia_kbd_rescue())
              pistorm_ipl_rescue_incall++;
          }
        }
      }
      else
        call_since = 0;
    }

    /* Housekeeping slot, checked before the bus-busy branch so a busy
     * stretch cannot stall it. fdd_vbl() is pure memory work (motor
     * timeout counters - no syscalls, no locks, tens of ns) and its timing
     * needs are loose, so the IPL sample below is never meaningfully
     * delayed. Admission rule for anything else added here: no syscalls,
     * no locks, bounded sub-microsecond work only. */
    if (FDD_enabled)
    {
      uint64_t hk_now;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(hk_now));
      if (hk_now >= fdd_next)
      {
        fdd_vbl();
        fdd_next = hk_now + fdd_step;
      }
    }

    /* _MCH cookie watcher: independent of FDD, stride-gated (~every
     * 32768 passes = roughly every half-second). Bounded memory work. */
    {
      static unsigned mch_stride;
      if (!(++mch_stride & 0x7FFFu))
        machine_cookie_tick();
    }

    /* MFP in-service orphan watchdog. A garbled IACK vector read can
     * leave the real chip with a channel's in-service bit set that no
     * guest handler will ever EOI - that channel and everything below
     * it then go silent forever. Field cases, both caught in [STOP-MFP]
     * register dumps: Timer A (isra=20) killing Paula's replay, and
     * Timer C (isrb=20) killing hz200 so the whole machine crawls. The
     * BADMFPACK->ISRDELIVER fix covers the path we identified; this
     * covers whichever rare siblings remain. Signature that no healthy
     * machine shows: in-service AND same-channel pending, persisting
     * across two ~1s samples (real handlers hold in-service for
     * microseconds). Recovery: host-side EOI (write a 0 to the bit;
     * 1s leave other channels untouched), logged loudly. */
    {
      static unsigned wd_stride;
      static uint16_t wd_prev;
      if (!(++wd_stride & 0xFFFFu))          /* ~every second at 15us/pass */
      {
        /* FC=5 explicitly, and never through g_buserr. These used to go
         * through ps_read_8/ps_write_8, which drive the CPU thread's
         * CURRENT function code: whenever the guest was in user mode
         * (every MiNT/TOS application) the reads went out at FC 1/2,
         * the GLUE bus-errored them - the ST's I/O page is supervisor
         * only - and ps_protocol then set g_buserr, the CPU thread's
         * sticky flag. Landing between the CPU thread's clear and its
         * check, that is a bus error delivered to the guest for an
         * access it never made. A bus-errored sample is discarded. */
        uint8_t wb = 0, eb = 0;
        uint16_t isr = ((uint16_t)ps_read_8_quiet(0x00FFFA0Fu, 5, &eb) << 8);
        wb |= eb;
        isr |= ps_read_8_quiet(0x00FFFA11u, 5, &eb);
        wb |= eb;
        uint16_t ipr = ((uint16_t)ps_read_8_quiet(0x00FFFA0Bu, 5, &eb) << 8);
        wb |= eb;
        ipr |= ps_read_8_quiet(0x00FFFA0Du, 5, &eb);
        wb |= eb;
        uint16_t orph = isr & ipr;           /* in-service + re-pending  */

        /* Sanity gate. A genuine orphaned-IACK wedge is ONE channel (the
         * field cases were single Timer A / Timer C). 0xFFFF - or any byte
         * reading all-ones - is a floating/bus-errored read, not a real MFP
         * state: the CPU services one interrupt at a time, so "every channel
         * in-service AND pending at once" cannot happen. Acting on it fired
         * 16 host-side EOIs into the real MFP on an already-erroring bus.
         * Reject any implausible sample (all-ones bytes, or more than one
         * orphaned channel) and drop the persistence chain so a bad read
         * cannot combine with the next sample to trigger a recovery. */
        int orph_n = __builtin_popcount((unsigned)orph);
        if (wb || isr == 0xFFFFu || ipr == 0xFFFFu ||
            (isr & 0x00FFu) == 0x00FFu || (isr & 0xFF00u) == 0xFF00u ||
            orph_n > 1)
        {
          /* more than one channel in service and pending again, on a clean
           * read: not acted on (see above), but say so - a freeze with the
           * MFP's interrupts gone shows it here */
          static unsigned multi_n;
          if (!wb && orph_n > 1 && isr != 0xFFFFu && ipr != 0xFFFFu &&
              (multi_n < 8 || !(multi_n & 63)))
            fprintf(stderr, "[MFP-WD] %d channels in service and pending again "
                    "(isr=%04X ipr=%04X) - not acted on (count %u)\n",
                    orph_n, isr, ipr, multi_n + 1);
          if (!wb && orph_n > 1)
            multi_n++;
          wd_prev = 0;                       /* invalid: distrust, don't act */
        }
        else
        {
          uint16_t fire = orph & wd_prev;    /* same channel, two samples    */
          wd_prev = orph;
          if (fire)
          {
            int ch;
            for (ch = 15; ch >= 0; ch--)
            {
              if (fire & (1u << ch))
              {
                uint32_t reg = (ch >= 8) ? 0x00FFFA0Fu : 0x00FFFA11u;
                ps_write_8_quiet(reg, (uint8_t)~(1u << (ch & 7)), 5, &eb);
                fprintf(stderr, "[MFP-WD] orphaned in-service ch%d cleared "
                        "(isr=%04X ipr=%04X) - garbled-IACK wedge recovered\n",
                        ch, isr, ipr);
              }
            }
            wd_prev = 0;
          }
        }
      }
    }

    /* Fast Timer C check (on unless PISTORM_MFP_WD_FAST=0; set up before
     * the loop).
     * Two register reads, 8 times a second; same signature, same sanity
     * gate and same host-side EOI as the watchdog above, for channel 5
     * (Timer C: ISRB/IPRB bit 5) only. Admission: bounded bus work, no
     * syscalls or locks; the fprintf is only on a recovery, as above. */
    if (wd_fast)
    {
      static uint64_t wdf_next;
      static uint8_t wdf_prev;
      uint64_t wdf_now;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(wdf_now));
      if (wdf_now >= wdf_next)
      {
        uint8_t wb = 0, eb = 0;
        uint8_t isrb = ps_read_8_quiet(0x00FFFA11u, 5, &eb);
        wb |= eb;
        uint8_t iprb = ps_read_8_quiet(0x00FFFA0Du, 5, &eb);
        wb |= eb;
        wdf_next = wdf_now + wdf_step;
        if (wb || isrb == 0xFFu || iprb == 0xFFu)
          wdf_prev = 0;                      /* invalid: distrust, don't act */
        else
        {
          uint8_t orph = isrb & iprb & 0x20u; /* Timer C in-service + re-pending */
          if (orph & wdf_prev)
          {
            ps_write_8_quiet(0x00FFFA11u, (uint8_t)~0x20u, 5, &eb);
            fprintf(stderr, "[MFP-WD] Timer C (ch5) orphaned in-service cleared by "
                    "the fast check (isrb=%02X iprb=%02X)\n", isrb, iprb);
            wdf_prev = 0;
          }
          else
            wdf_prev = orph;
        }
      }
    }

    /* STBOX sandbox micro-slice: the second, Musashi-emulated ST. Admission
     * rule compliant by construction - stbox_slice() is memory-only (the
     * whole sandbox machine lives in process memory; file I/O, DRM and
     * input feeding happen in stbox_host.c on the normal cores) and runs
     * at most one 64-guest-cycle burst per call (~200-400 ns host), only
     * when the 8 MHz pace owes one. stbox_core_armed() is a plain load,
     * false whenever no box is running. */
    if (stbox_core_armed_flag)
    {
      uint64_t sb_now;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(sb_now));
      stbox_slice(sb_now);
    }

    /* Read IPL lines only when no thread owns the bus: while ps_bus_active
     * the Pi may be DRIVING the GPIO bank (address/data phases), and
     * GPLEV0 reads back the driven values - the IPL field then carries
     * data pattern bits, not the CPLD's IPL lines. Field-measured: ~13
     * phantom level-4/s + ~90 phantom level-2/s riding on IDE streaming
     * traffic, pacing Bad Apple's VBL-gated player ~12% fast. The sample
     * is taken under the bus lock, so it cannot overlap a transaction at
     * all; the persistence filter below is then only what it was built
     * to be - a filter for transients on the CPLD's own lines. */
    pistorm_ipl_passes++;

    /* EXCLUSION, not a probability argument.
     *
     * The previous shape of this was a bracket: test ps_bus_active, read
     * GPLEV0, test it again. Nothing in that stops a transaction from
     * starting after the first test - it only relies on a transaction
     * outliving the two instructions between the tests, and on the
     * persistence filter below to mop up whatever slips through. The
     * filter is built for TRANSIENTS, and the failure that matters is not
     * transient: a guest polling the ACIA in a tight loop (Xenon 2, every
     * 10 us) drives the same bus pattern every time, so its raced samples
     * all show the SAME bogus level and the filter confirms them -
     * 72 level-4/s delivered on a 50 Hz screen, the game 44% fast, on
     * some boots and not others, and gone the moment anything thinned
     * that loop. ipl_confirm_ns made no difference at any value, which is
     * what told a race apart from a glitch.
     *
     * ps_read_ipl() - the CPU thread's own sampler, called from
     * intlev_ack - has always taken the bus lock for exactly this
     * reason. This is that, without the wait: ipl_task must never block
     * behind the CPU thread, so it takes the lock only if it is free and
     * skips the sample otherwise. Nothing is lost by skipping - the next
     * pass is 15 us away and every real IPL source (VBL, HBL, MFP) is
     * level-held until serviced. Held for two instructions, so the CPU
     * thread's worst case is a few ns in ps_lock_bus(). */
    /* STARVATION. One look per pass is enough while the bus has gaps;
     * it is not when the CPU thread (or two bus users trading the lock)
     * leaves none - measured, 2.56 ms without a single sample, and the
     * ACIA rescue needs the same lock. Once a busy run passes 100 us,
     * spin for the lock (up to 50 us) and take part in the hand-off. */
    int got_bus;
    {
      uint64_t bn = 0;
      if (busy_run_start)
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(bn));
      got_bus = (busy_run_start && bn - busy_run_start > busy_spin_after)
                  ? ps_bus_lock_within (busy_spin_ticks)
                  : ps_bus_trylock ();
    }
    if (!got_bus)
    {
      /* Back off instead of spinning. MEASURED: ~139,000 of ~205,000
       * passes a second find the bus busy, and `continue` skips the
       * wait at the bottom of the loop - so two thirds of this core's
       * passes were hammering the same atomic flag the CPU thread takes
       * for every transaction, on a different core, for nothing. 1 us
       * keeps the sampling cadence well inside the 15 us the loop
       * targets while leaving the cacheline alone. */
      pistorm_ipl_busy++;
      if (!busy_run_start)
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(busy_run_start));
      asm volatile("yield" ::: "memory");
      wait_ns (1000);
      continue;                         /* a transaction owns the bus */
    }
    status = *ioread;
    {
      /* the CPU thread is not stopped for this sample (ps_protocol.c BUS
       * OWNERSHIP): keep it only if no CPU transaction overlapped it */
      int samp_ok = ps_bus_sample_ok ();
      ps_bus_unlock ();
      if (!samp_ok)
      {
        pistorm_ipl_busy++;
        if (!busy_run_start)
          __asm__ volatile("mrs %0, cntvct_el0" : "=r"(busy_run_start));
        continue;                       /* overlapped: same as a busy bus */
      }
    }
    if (busy_run_start)
    {
      /* a run of failed trylocks just ended: how long was the line
       * unsampled? (only pays the timer read when there WAS a run) */
      uint64_t be;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(be));
      if (be - busy_run_start > pistorm_ipl_busy_run_max)
        pistorm_ipl_busy_run_max = be - busy_run_start;
      busy_run_start = 0;
    }
    if (status & 0x01)
    {
      pistorm_ipl_txn++;
      // A very short sleep here is fine as it's just waiting for a hardware cycle finish
      asm volatile("yield" ::: "memory");
      wait_ns (250);
      continue;
    }

    /*
     * gpio 5 & 6 = ipl 1 & 2
     * Assumes CPLD has already inverted active-low to active-high binary values
     * ipl results in: 0, 2, 4, or 6 (ipl = xx0)
    */
    ipl = (status & 0x60) >> 4;

    /* IPL synchronizer: honour a CHANGED level only after it has held
     * stable for a persistence window (default 2us, PISTORM_IPL_CONFIRM_NS).
     * The ST drives IPL from two chips (GLUE: HBL/VBL levels 2/4, MFP:
     * level 6) and the lines do not switch atomically - transitions of a
     * level-6 edge pass through the phantom codes %100 (4) and %010 (2).
     * Field-measured with the i2/i4/i6 counters: ~75 level-4/s and ~150
     * level-2/s latched on a 60 Hz screen riding on ~350 level-6/s - and
     * Bad Apple, whose player is VBL-paced, ran ~12% fast on the phantom
     * VBLs (stg=37 vs ev/s=31, intermittent per boot).
     * Two consecutive samples agreeing (the 68000's own rule) did NOT
     * filter them: *ioread is the CPLD's PRESENTED status, and a phantom
     * the CPLD latched at its own sample moment is held until its next
     * refresh - back-to-back host reads agree on the same held phantom.
     * Stability across TIME is required instead. Real sources lose
     * nothing: VBL/HBL/MFP are level-sensitive and hold until serviced,
     * so a 2us confirm only kills transients.
     * PISTORM_IPL_RAW=1 restores single-sample latching (A/B probe);
     * PISTORM_IPL_CONFIRM_NS=0 leaves a two-sample minimum. */
    if (!ipl_raw)
    {
      if (ipl != ipl_cand)
      {
        if (tl_on == 1 && tl_min == 2 && ipl_cand != g_ipl &&
            (TL_LVL(g_ipl) || TL_LVL(ipl_cand) || TL_LVL(ipl)))
        {                               /* candidate never confirmed */
          uint64_t nowt;
          __asm__ volatile("mrs %0, cntvct_el0" : "=r"(nowt));
          tl_push(0, 'C', g_ipl, ipl_cand, ipl,
                  (uint32_t)(nowt - ipl_cand_tick));
        }
        ipl_cand = ipl;                 /* new candidate: stamp and wait */
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ipl_cand_tick));
        continue;
      }
      if (ipl_confirm_ticks && ipl != g_ipl)
      {
        uint64_t nowt;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(nowt));
        if (nowt - ipl_cand_tick < ipl_confirm_ticks)
          continue;                     /* not stable long enough yet */
      }
    }

    /* Only write g_ipl when it actually changes. This poller spins on cpu3 at
     * millions of iterations/sec; writing g_ipl every pass dirtied the cache
     * line it shares with g_irq/g_irq_mask, which the CPU thread reads in
     * intlev()/get_ipl() - false sharing that taxed guest execution on every
     * interrupt check. */
    if (g_ipl != ipl)
    {
      /* Count the ENTRY into each level - one per assertion episode,
       * whatever we later decide to deliver. Cheap: this branch is
       * already the rare one (see the false-sharing note above). */
      if (ipl == 2)      pistorm_ipl_ep2++;
      else if (ipl == 4) pistorm_ipl_ep4++;
      else if (ipl == 6) pistorm_ipl_ep6++;
      rt_ipl(ipl);                 /* PISTORM_RASTER_TRACE: off = one load */
      if (pst_dbg_ipl_stats)
      {
        /* shape of level 4: gap since the last entry, length of the last
         * episode (arch timer, 54 MHz: 54 ticks = 1 us) */
        static uint64_t l4_entry;
        uint64_t nowt;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(nowt));
        if (g_ipl == 4)                     /* leaving level 4 */
        {
          uint64_t us = (nowt - l4_entry) / 54u;
          pistorm_ipl4_len[us < 50u ? 0 : us < 500u ? 1 : us < 3000u ? 2 : 3]++;
        }
        if (ipl == 4)                       /* entering level 4 */
        {
          uint64_t us = l4_entry ? (nowt - l4_entry) / 54u : 0;
          pistorm_ipl4_gap[us < 5000u ? 0 : us < 15000u ? 1 : us < 25000u ? 2 : 3]++;
          l4_entry = nowt;
        }
      }
      /* PISTORM_ST_PAL_DEBUG evidence: how long the line sat at level 6
       * before it dropped, and whether a VBL sighting came out of a level
       * 6 - the encoded IPL shows only the highest level, so an MFP
       * request held across the VBL hides it until the MFP is serviced. */
      {
        static uint64_t l6_on;
        uint64_t t6;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t6));
        if (ipl == 6 && g_ipl != 6)
          l6_on = t6;
        if (g_ipl == 6 && ipl != 6)
          pistorm_l6_hold_ticks = t6 - l6_on;
        if (ipl == 4)
          pistorm_vbl_from6 = (g_ipl == 6);
      }
      g_ipl = ipl;

      /* The real VBL: the GLUE's level-4 line has just come on. Copy the
       * ST screen for the HDMI mirror as it stands now (see ST NATIVE
       * SNAPSHOT in et4000.c). The same refractory as VBL delivery keeps
       * a 4->6->4 interleave inside one blanking interval, or a phantom
       * level 4, from taking a second copy mid-frame. */
      if (ipl == 4)
      {
        static uint64_t snap_last;
        uint64_t sn;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(sn));
        if (!av4_refract_ticks || sn - snap_last >= av4_refract_ticks)
        {
          snap_last = sn;
          et4000_native_vbl_snapshot();
          psvidel_vbl();
          falcon_vbl();
        }
      }
    }

    /* Line-based keyboard ACIA rescue (see acia_poll_ticks above). */
    if (ipl == 6)
    {
      uint64_t ln;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ln));
      if (!l6_since)
        l6_since = ln;
      else if (ln - l6_since > acia_rescue_ticks &&
               ln - acia_polled >= acia_poll_ticks)
      {
        acia_polled = ln;
        if (ps_acia_kbd_rescue() && g_irq_mask >= 6)
          pistorm_ipl_rescue_masked++;
      }
    }
    else
      l6_since = 0;

    /* Autovector edge semantics: one latch per ASSERTION EPISODE for the
     * GLUE-driven levels 2/4. On real hardware the CPU's IACK (a 6800-
     * style VPA/VMA handshake for autovectors) clears the GLUE's pending
     * state - one exception per VBL/HBL. Our IACK cycle evidently does
     * not complete that handshake: the line stays asserted for the whole
     * blanking interval, and every RTE inside that window met the still-
     * asserted line and delivered the SAME VBL again. Field-measured:
     * 75-84 level-4/s on a screen that can only make 50/60/71.4 - and
     * varying with guest load (extra deliveries per blank = blank time /
     * handler time), which no physical clock does. Bad Apple's VBL-gated
     * player hence ran ~12% fast, intermittently, for weeks.
     * av_held remembers the level latched this episode; it re-arms when
     * the line visibly leaves that level. The level-4 refractory (5ms,
     * PISTORM_VBL_REFRACT_NS, well under any frame period) covers the
     * 4->6->4 interleave where an MFP interrupt mid-blank briefly masks
     * the line and would otherwise re-arm the same VBL. Level 2 gets no
     * refractory: HBL's period is 64us. Level 6 (MFP, vector handshake
     * works) is untouched. */
    if (ipl != trc_last)
    {
      IPL_TRC(trc_last, ipl, 0);
      trc_last = ipl;
    }

    if (ipl != av_held)
      av_held = 0;                      /* line left the level: re-arm */
    else if (av_held == 2 && av2_rearm_ticks)
    {
      /* HBL HELD. Level 2 still asserted one line after it was latched:
       * re-arm. The GLUE holds HBL until an IACK clears it, and the IACK
       * of each HBL taken normally does (the line is seen low at the first
       * sample after the take - PISTORM_IPL_TIMELINE=2, Nov 2026). Now and
       * then one does not, and the line then reads 2 without a break; av_held
       * refused it until a VBL or Timer C moved the line (2->4/6->2) - up
       * to 5 ms, 71 lines, of no HBL: 60-92% of all the HBLs the
       * regression suite's irq_hbl check lost (3-12%). The one HBL
       * delivered after the move cleared it every time. A 68000 takes a
       * still-asserted level again at its RTE; re-arming one line later
       * delivers it no sooner than the next line's HBL would come, so the
       * rate can never exceed one per line. VBL (level 4, whose IACK
       * does not clear it - see above) is untouched.
       * PISTORM_HBL_REARM_NS=0 restores the old behaviour. */
      uint64_t nowt;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(nowt));
      if (nowt - av2_tick >= av2_rearm_ticks)
      {
        av_held = 0;
        pistorm_ipl_hbl_rearm++;
      }
    }
    if (tl_on == 1 && TL_LVL(ipl))
    {
      static uint8_t tl_last_why, tl_last_lvl;
      const uint8_t why = ipl == av_held ? 1 : ipl <= g_irq ? 2
                        : ipl <= g_irq_mask ? 3 : 0;
      if (why != tl_last_why || ipl != tl_last_lvl)
      {
        if (why)
          tl_push(0, 'B', ipl, why, 0, ((uint32_t)g_irq << 8) | g_irq_mask);
        tl_last_why = why;
        tl_last_lvl = ipl;
      }
    }
    if (ipl != 0 && ipl > g_irq && ipl > g_irq_mask && ipl != av_held)
    {
      /* HBL fast-reject: the GLUE asserts level 2 every scan line (~15 kHz).
       * If the guest's HBL autovector is a bare RTE, delivering it does
       * nothing - so skip the entire CPU-thread round-trip (block exit,
       * do_interrupt, re-entry) that do_interrupt() would only suppress
       * anyway. Latch the episode (av_held) so we re-check once per HBL line,
       * not per sample; the line self-clears after the blank, re-arming
       * av_held. A real HBL handler returns 0 here and is delivered normally. */
      if (ipl == 2)
      {
        /* `hbl 0` (pst_hbl): never deliver level 2. For guests that have
         * no use for it - APJ-OS: an ARAnyM EmuTOS, MiNT, XaAES, fVDI.
         * MiNT idles in STOP at mask 0; every line's HBL woke it (EmuTOS's
         * int_hbl raises the mask, MiNT lowers it again), and the
         * taskbar read 30-100% CPU on an idle desktop (10 Dec 2026, 3600
         * HBLs a second with re-arming off, every line with it on). */
        if (!pst_hbl || pistorm_hbl_handler_is_rte())
        {
          av_held = 2;
          __asm__ volatile("mrs %0, cntvct_el0" : "=r"(av2_tick));
          pistorm_ipl_hbl_skipped++;
          IPL_TRC(g_ipl, ipl, 2);
          continue;
        }
      }
      if (ipl == 4 && av4_refract_ticks)
      {
        uint64_t nowt;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(nowt));
        if (nowt - av4_last_tick < av4_refract_ticks)
        {
          if (!(vbl_preempt && pistorm_vbl_taken == vbl_latch_seq))
          {
            IPL_TRC(g_ipl, ipl, 3);
            continue;                   /* same VBL blanking interval */
          }
          pistorm_ipl_vbl_rearm++;      /* pre-empted, never taken: again */
        }
        av4_last_tick = nowt;
        vbl_preempt = 0;
        vbl_latch_seq = pistorm_vbl_taken;
      }
      if (g_irq == 4 && ipl > 4)
        vbl_preempt = 1;                /* overwriting an untaken VBL */
      if (ipl == 2 || ipl == 4)
        av_held = ipl;                  /* one latch per assertion */
      if (ipl == 2)
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(av2_tick));
#ifdef ATARI_LAT_DIAG
      /* Latency instrumentation: stamp the moment a level becomes pending;
       * intlev() measures the latch->delivery delta. */
      extern volatile uint64_t g_irq_latch_us;
      if (g_irq == 0)
        g_irq_latch_us = get_time_us();
#endif
      IPL_TRC(g_irq, ipl, 1);
      g_irq = ipl;
      if (ipl == 2)      pistorm_ipl_lat2++;
      else if (ipl == 4) pistorm_ipl_lat4++;
      else               pistorm_ipl_lat6++;
      IPL_KICK();
    }

    /* Virtual MFP channels (mfp_hub): keyboard injection (GPIP4 ch6),
     * dmasnd Timer A (ch13) / GPIP7 (ch15). The real MFP cannot raise
     * any of these - synthesise the level-6 here; intlev_ack() gets the
     * vector from mfp_hub_iack() without a bus IACK cycle. dmasnd_pump()
     * advances the host-side frame clock (it feeds hub events); it must
     * run on THIS thread only - the frame clock has a single-writer
     * t0+=dur sequence (see dmasnd_capture.c field lesson). */
    if (DMA_Sound_enabled)
      dmasnd_pump();
    /* pst_fdd_mfp_irq joins the gate so the emulated FDC/ACSI can reach
     * the hub's channel 7 (GPIP5). It is 0 unless asked for, so the cost
     * when it is off is the load of one int. */
    if ((KBD_USB_enabled || DMA_Sound_enabled || pst_fdd_mfp_irq) &&
        mfp_hub_irq_wanted() && 6 > g_irq && 6 > g_irq_mask)
    {
      /* A VBL/HBL latched but not yet taken is pre-empted here. Its line
       * stays asserted (the GLUE only drops it on the IACK it now never
       * gets), and av_held - one latch per episode - would then refuse
       * it for good: no VBL until a real level-6 interrupt moved the
       * line (ACE Tracker: song display frozen while the Falcon sound
       * Timer A ran, moving only with the mouse). Re-arm it, so the
       * still-asserted line is latched again once the CPU has taken
       * this one. */
      if (g_irq == 2 || g_irq == 4)
      {
        av_held = 0;
        if (g_irq == 4)
          vbl_preempt = 1;              /* see VBL PRE-EMPTED */
      }
      IPL_TRC(g_irq, 6, 7);
      g_irq = 6;
      IPL_KICK();
    }

    /* Falcon DSP host port HREQ: a level-6 interrupt the DSP vectors
     * itself (IVR at IACK, jit_glue.cpp intlev_ack). A level: raised again
     * after the handler's RTE for as long as the guest leaves RXDF/TXDE
     * pending with the request enabled. Two atomic loads when no request
     * is enabled - the common case. */
    if (falcon_hreq() && 6 > g_irq && 6 > g_irq_mask)
    {
      if (g_irq == 2 || g_irq == 4)     /* as above: re-arm a pre-empted VBL/HBL */
      {
        av_held = 0;
        if (g_irq == 4)
          vbl_preempt = 1;
      }
      g_irq = 6;
      IPL_KICK();
    }

#ifdef ATARI_LAT_DIAG
    /* Stall watchdog (measurement only): while a latched interrupt is
     * waiting on delivery, sample the CPU thread's state from this thread. */
    {
      extern volatile uint64_t g_irq_latch_us;
      extern void jit_stall_probe(uint32_t age_us);
      const uint64_t t_latch = g_irq_latch_us;
      if (t_latch)
      {
        const uint64_t age = get_time_us() - t_latch;
        if (age > 2500)
          jit_stall_probe((uint32_t)age);
      }
    }
#endif /* ATARI_LAT_DIAG */
    /*
     * IPL pulses are short enough that scheduler sleep jitter can miss them,
     * especially under MiNT/ET4000 load. Keep this as a short busy wait on the
     * dedicated IPL core; the CPU side still owns the actual acknowledge/frame.
     *
     * The wait IS the sampling period: an interrupt is seen up to one
     * period (plus the confirm) after the line rose. 15 us was measured
     * as the cause of Shadow of the Beast II's sky-band wobble (1 Nov
     * 2026): Timer B seen 0-25 us late, spread evenly, so the colour
     * write landed anywhere in the first ~130 pixels of the line. Each
     * sample stops the CPU thread's bus for the hand-off (~0.7 us), so a
     * shorter period costs bus time: PISTORM_IPL_PASS_NS sets it.
     *
     * IDLE CPU, FAST LOOK (PISTORM_IPL_IDLE_NS, default 1000; 0 = off).
     * That cost is only paid while the CPU thread is using the bus. While
     * it sits in a governor wait (pistorm_cpu_phase 1) it is not, and a
     * sample costs it nothing - yet the wait ends only when g_irq is set,
     * i.e. at this loop's next look. So while it waits, look every 1 us.
     * A real 68000 sees its IPL lines at the end of the instruction in
     * hand: the MFP's request 4 cycles after it rises, plus the tail of
     * the instruction (Hatari mfp.c MFP_IRQ_DELAY_TO_CPU). Measured here
     * (Turrican II raster trace, 17 Nov 2026): Timer B seen 7.5 us late at
     * the median, 17.9 us at the 95th percentile, 62.8 us at worst - up to
     * a quarter of a line, a different amount every frame: the colour
     * changes and register writes an interrupt makes wander along the line
     * and now and then onto the next. With the CPU waiting (most of the
     * time at 8 MHz) that becomes ~1 us plus the 2 us confirm.
     */
    {
      uint64_t w0, w;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(w0));
      do
      {
        asm volatile("yield" ::: "memory");
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(w));
        if (ipl_idle_ticks && w - w0 >= ipl_idle_ticks && pistorm_cpu_phase == 1)
          break;
      } while (w - w0 < ipl_pass_ticks);
    }

  }

  return (void*) NULL;
}

struct termios oldt, newt;
int oldf;
extern void logo(void);

#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <execinfo.h>
#include <dlfcn.h>
#if defined(__linux__)
#include <ucontext.h>
#endif

#define PISTORM_NATMEM_LIMIT ((uintptr_t)0x09000000u)

static void crash_dump_host_context(void *uctx)
{
#if defined(__linux__) && defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)uctx;
  fprintf(stderr, "       pc=%016llX lr=%016llX sp=%016llX\n",
          (unsigned long long)uc->uc_mcontext.pc,
          (unsigned long long)uc->uc_mcontext.regs[30],
          (unsigned long long)uc->uc_mcontext.sp);
  fprintf(stderr,
          "       x0=%016llX x1=%016llX x2=%016llX x3=%016llX x4=%016llX x5=%016llX x6=%016llX x7=%016llX\n",
          (unsigned long long)uc->uc_mcontext.regs[0],
          (unsigned long long)uc->uc_mcontext.regs[1],
          (unsigned long long)uc->uc_mcontext.regs[2],
          (unsigned long long)uc->uc_mcontext.regs[3],
          (unsigned long long)uc->uc_mcontext.regs[4],
          (unsigned long long)uc->uc_mcontext.regs[5],
          (unsigned long long)uc->uc_mcontext.regs[6],
          (unsigned long long)uc->uc_mcontext.regs[7]);
#elif defined(__linux__) && defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)uctx;
  fprintf(stderr, "       rip=%016llX rsp=%016llX\n",
          (unsigned long long)uc->uc_mcontext.gregs[REG_RIP],
          (unsigned long long)uc->uc_mcontext.gregs[REG_RSP]);
#else
  (void)uctx;
#endif
}

static void crash_dump_symbol(const char *label, uintptr_t addr)
{
  Dl_info info;
  memset(&info, 0, sizeof info);
  if (addr && dladdr((void *)addr, &info) && info.dli_sname)
  {
    fprintf(stderr, "[SYM] %s=%p %s+0x%llx (%s)\n",
            label, (void *)addr, info.dli_sname,
            (unsigned long long)(addr - (uintptr_t)info.dli_saddr),
            info.dli_fname ? info.dli_fname : "?");
  }
}

static void crash_dump_mapping(const char *label, uintptr_t addr)
{
#if defined(__linux__)
  FILE *f = fopen("/proc/self/maps", "r");
  char line[512];

  if (!addr)
    return;
  if (!f)
  {
    fprintf(stderr, "[MAP] %s=%p maps unavailable\n", label, (void *)addr);
    return;
  }

  while (fgets(line, sizeof line, f))
  {
    unsigned long long lo, hi;
    char perms[8];
    if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) == 3 &&
        addr >= (uintptr_t)lo && addr < (uintptr_t)hi)
    {
      size_t len = strlen(line);
      if (len && line[len - 1] == '\n')
        line[len - 1] = 0;
      fprintf(stderr, "[MAP] %s=%p in %s +0x%llx\n",
              label, (void *)addr, line, (unsigned long long)(addr - (uintptr_t)lo));
      fclose(f);
      return;
    }
  }

  fclose(f);
  fprintf(stderr, "[MAP] %s=%p <unmapped>\n", label, (void *)addr);
#else
  (void)label;
  (void)addr;
#endif
}

#ifdef __cplusplus
extern "C" void pistorm_crash_dump_guest(void);
#else
extern void pistorm_crash_dump_guest(void);
#endif

/* WILD-PC GUARD support (see m68k_run_jit in cpu/newcpu.cpp).
 *
 * Which guest addresses may INSTRUCTIONS be fetched from? Data accesses
 * to bad addresses already bus-error through the banks, but natmem is
 * one flat mapping, so a wild PC resolves to a readable host pointer
 * and the JIT happily dispatches it - Xenon 2 under FreeMiNT rode an
 * RTS to odd $CCC9D3 (the 4-16MB hole) into a NULL block handler and
 * killed the HOST at pc=0. Permissive by design: the full 4MB ST-RAM
 * window is allowed even if less is fitted - the goal is keeping the
 * host alive, not perfect decode. */
/* Machine MMU flavour for the ST-RAM alias model (pistorm_natmem.cpp):
 * plain ST folds small-chip-in-big-config by dropping col/row MSBs
 * (A10/A20 in 2M mode); STE and later fold modulo. Driven by the cfg
 * "machine" key; no key = plain ST, matching the _MCH default. */
#ifdef __cplusplus
extern "C"
#endif
int emulator_machine_is_ste(void)
{
  uint32_t mch;
  if (!emulator_config_machine_set(&mch))
    return 0;                      /* no machine key: plain ST default */
  return mch >= 0x00010000u;       /* STE, MegaSTE, TT, Falcon         */
}

#ifdef __cplusplus
extern "C"
#endif
int pistorm_pc_executable(unsigned int pc)
{
  /* 24-bit machine: address bits 24-31 do not exist on a 68000's bus.
   * Mac software (via Spectre) tags pointers there and jumps through
   * them; judging the untruncated value declared perfectly good PCs
   * unmapped. Mask first, judge after. */
  {
    extern int pistorm_addr24;                          /* jit_glue.cpp  */
    if (pistorm_addr24)
      pc &= 0x00FFFFFFu;
  }
  if (pc < pistorm_stram_top())                         /* ST-RAM window */
    return 1;
  if (tt_ram_available &&
      pc >= 0x01000000u && pc - 0x01000000u < tt_ram_size)
    return 1;                                           /* TT/alt-RAM    */
  if (pc >= 0xE00000u && pc < 0xF00000u)                /* TOS 2.x ROM   */
    return 1;
  if (pc >= 0xFA0000u && pc < 0xFF0000u)                /* cart + TOS 1.x */
    return 1;
  return 0;
}

static void crash_handler(int sig, siginfo_t *si, void *uctx)
{
  extern void *pushall_call_handler;
  extern unsigned char *compiled_code;
  extern unsigned char *current_compile_p;
  extern unsigned char *popallspace;
  extern const int POPALLSPACE_SIZE;
  uintptr_t host = (uintptr_t)si->si_addr;
  uintptr_t base = (uintptr_t)natmem_offset;
  uintptr_t guest = host - base;
  uintptr_t pc = 0, lr = 0, sp = 0;
  uintptr_t et4k_vram = (uintptr_t)et4000_engine_vram_ptr();

  fprintf(stderr, "[%s] host=%p natmem=%p",
          sig == SIGILL ? "SIGILL" :
          sig == SIGBUS ? "SIGBUS" :
          sig == SIGFPE ? "SIGFPE" :
          sig == SIGABRT ? "SIGABRT" : "SIGSEGV",
          si->si_addr, (void *)natmem_offset);
  if (natmem_offset && host >= base && guest < PISTORM_NATMEM_LIMIT)
    fprintf(stderr, " guest_addr=0x%08lX\n", (unsigned long)guest);
  else
    fprintf(stderr, " guest_addr=<outside-natmem>\n");

  crash_dump_host_context(uctx);

#if defined(__linux__) && defined(__aarch64__)
  {
    ucontext_t *uc = (ucontext_t *)uctx;
    pc = (uintptr_t)uc->uc_mcontext.pc;
    lr = (uintptr_t)uc->uc_mcontext.regs[30];
    sp = (uintptr_t)uc->uc_mcontext.sp;
  }
#elif defined(__linux__) && defined(__x86_64__)
  {
    ucontext_t *uc = (ucontext_t *)uctx;
    pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
  }
#endif

  crash_dump_mapping("fault", host);
  crash_dump_mapping("pc", pc);
  crash_dump_mapping("lr", lr);
  crash_dump_mapping("sp", sp);
  crash_dump_mapping("natmem", base);
  crash_dump_mapping("et4k_vram", et4k_vram);
  crash_dump_symbol("pc", pc);
  crash_dump_symbol("lr", lr);
  if (lr >= 16)
  {
    const uint32_t *lr_code = (const uint32_t *)(lr - 16);
    fprintf(stderr, "[LRCODE] %08X %08X %08X %08X\n",
            lr_code[0], lr_code[1], lr_code[2], lr_code[3]);
  }
  if (popallspace || compiled_code)
  {
    uintptr_t popall_start = (uintptr_t)popallspace;
    uintptr_t popall_end = popall_start + (uintptr_t)POPALLSPACE_SIZE;
    uintptr_t jit_start = (uintptr_t)compiled_code;
    uintptr_t jit_end = (uintptr_t)current_compile_p;

    fprintf(stderr,
            "[JITRANGE] popall=%p-%p compiled=%p-%p pushall=%p pc_in_popall=%d pc_in_compiled=%d fault_in_compiled=%d\n",
            (void *)popall_start, (void *)popall_end,
            (void *)jit_start, (void *)jit_end,
            pushall_call_handler,
            popall_start && pc >= popall_start && pc < popall_end,
            jit_start && pc >= jit_start && pc < jit_end,
            jit_start && host >= jit_start && host < jit_end);
  }
  if (et4k_vram)
  {
    fprintf(stderr, "[DELTA] fault-et4k_vram=%lld pc-et4k_vram=%lld\n",
            (long long)(host - et4k_vram),
            (long long)(pc - et4k_vram));
  }

  if (sig == SIGILL)
  {
    uint32_t insn = si->si_addr ? *(volatile uint32_t *)si->si_addr : 0;
    fprintf(stderr, "       insn=0x%08x delta_from_pushall=+0x%lx\n",
            insn, (unsigned long)((char *)si->si_addr - (char *)pushall_call_handler));
  }

  if (sig == SIGSEGV || sig == SIGBUS || sig == SIGABRT || sig == SIGFPE)
  {
    void *bt[32];
    int n = backtrace(bt, 32);
    fprintf(stderr, "[%s] si_addr=%p si_code=%d backtrace=%d\n",
            sig == SIGBUS ? "BUS" : sig == SIGFPE ? "FPE" :
            sig == SIGABRT ? "ABRT" : "SEGV",
            si->si_addr, si->si_code, n);
    backtrace_symbols_fd(bt, n, STDERR_FILENO);
  }

  /* guest-side post-mortem: m68k regs, vectors, sysvars, stack */
  pistorm_crash_dump_guest();

  _exit(42);
}

// call once during init (top of main, before the CPU threads start):
static void install_crash_handler(void)
{
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);

  sa.sa_sigaction = crash_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGILL, &sa, NULL);
  sigaction(SIGSEGV, &sa, NULL);
}

/* PISTORM_FOLDCHK: see the creation site in main(). Reads the screen
 * base from the model's sysvar, then compares REAL DRAM rows (over the
 * bus, cache bypassed) against each other and against the model. */
void *foldchk_thread(void *arg)
{
  (void)arg;
  sleep(15);

  if (!natmem_offset) return NULL;
  uint32_t vb = ((uint32_t)natmem_offset[0x44E] << 24) |
                ((uint32_t)natmem_offset[0x44F] << 16) |
                ((uint32_t)natmem_offset[0x450] << 8)  |
                 (uint32_t)natmem_offset[0x451];
  vb &= 0x00FFFFFEu;
  if (!vb || vb >= 0x400000u) {
    fprintf(stderr, "[FOLDCHK] v_bas_ad=%08X implausible - the guest has "
            "not reached screen setup; dumping guest state to show where "
            "it is stuck:\n", vb);
    pistorm_crash_dump_guest();
    return NULL;
  }
  fprintf(stderr, "[FOLDCHK] v_bas_ad=%08X\n", vb);

  uint16_t real0[8], real4[8], model0[8];
  int berr_seen = 0;
  fc = 5;                                   /* supervisor data */
  for (int i = 0; i < 8; i++) {
    real0[i]  = ps_read_16(vb + 2*i);
    if (g_buserr) { berr_seen = 1; g_buserr = 0; }
    real4[i]  = ps_read_16(vb + 0x400 + 2*i);
    if (g_buserr) { berr_seen = 1; g_buserr = 0; }
    model0[i] = (uint16_t)((natmem_offset[vb + 2*i] << 8) |
                            natmem_offset[vb + 2*i + 1]);
  }
  /* CRITICAL: our probe reads must not leave a sticky BERR latched for
   * the CPU thread to blame on an unrelated guest instruction - the
   * first version of this diagnostic double-faulted the guest that way
   * (halt reason 2 at PC=0x70, mid-VBL). */
  g_buserr = 0;
  if (berr_seen)
    fprintf(stderr, "[FOLDCHK] NOTE: bus error during real reads - the "
            "screen base lies BEYOND the real MMU's configured banks "
            "(guest sized more RAM than the machine has)\n");
  fprintf(stderr, "[FOLDCHK] real %06X :", vb);
  for (int i = 0; i < 8; i++) fprintf(stderr, " %04X", real0[i]);
  fprintf(stderr, "\n[FOLDCHK] real %06X :", vb + 0x400);
  for (int i = 0; i < 8; i++) fprintf(stderr, " %04X", real4[i]);
  fprintf(stderr, "\n[FOLDCHK] model %06X:", vb);
  for (int i = 0; i < 8; i++) fprintf(stderr, " %04X", model0[i]);
  fprintf(stderr, "\n");

  int eq_model = 1, eq_fold = 1;
  for (int i = 0; i < 8; i++) {
    if (real0[i] != model0[i]) eq_model = 0;
    if (real0[i] != real4[i])  eq_fold = 0;
  }
  /* always include the guest state: when the screen looks right but the
   * machine is stalled (compat-core bring-up), the stuck PC is the
   * evidence that matters */
  pistorm_crash_dump_guest();

  if (eq_model)
    fprintf(stderr, "[FOLDCHK] VERDICT: real DRAM matches the model - real "
            "MMU is sane; suspect the shifter base registers\n");
  else if (eq_fold)
    fprintf(stderr, "[FOLDCHK] VERDICT: real DRAM FOLDS at +0x400 (plain-ST "
            "A10 fold) - the REAL MMU is still in 2M muxing; the guest's "
            "memcfg write never reached the chip\n");
  else
    fprintf(stderr, "[FOLDCHK] VERDICT: neither clean match nor clean fold - "
            "send me these three rows\n");
  return NULL;
}

/*
 * The orderly teardown, without the _exit - shared by the Ctrl-C / SIGTERM
 * handler and the PSCTRL restart/shutdown actions, so all three quit the
 * same proven way: stop the CPU, dump JIT stats, restore the tty.
 */
static void orderly_teardown(void)
{
  cpu_emulation_running = 0;

  printf("\n[MAIN] Exiting\n");

  usleep(20000);                /* let the CPU thread leave its loop */
  pistorm_exit_state_dump();    /* PISTORM_CPU_DIAG=1: where the CPU was */
  rt_dump();                    /* PISTORM_RASTER_TRACE: write the file   */

  /* JIT statistics (PROFILE_UNTRANSLATED_INSNS: top-50 interpreted opcodes) */
  compiler_dump_stats();

  usleep(100000);

  /* reset stdio tty properties */
  oldt.c_lflag |= ECHO;
  tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
  fcntl(STDIN_FILENO, F_SETFL, oldf);
}

/* atexit: the terminal must come back whatever happens - see main() */
void restore_tty(void)
{
  oldt.c_lflag |= ECHO;
  tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
  fcntl(STDIN_FILENO, F_SETFL, oldf);
}

/* what the ST and HDMI are left showing when nothing runs after us */
#define GOODBYE_STOP1 "The emulator has stopped"
#define GOODBYE_STOP2 "To start it again:  sudo systemctl restart pistorm"
#define GOODBYE_HALT1 "The Pi is shutting down"
#define GOODBYE_HALT2 "Switch the Atari off when the Pi's activity light stops"

/* The threads that drive the ST's bus. Set in main(); used by the stop
 * path below. */
static pthread_t g_main_tid, g_cpu_tid, g_ipl_tid;
static int g_have_cpu_tid, g_have_ipl_tid;

/* Stop the CPU thread and ipl_task before anything else touches the bus.
 *
 * Clearing cpu_emulation_running is not enough on its own: the CPU thread
 * only looks at it between jit_cpu_execute() calls, and jit_cpu_execute()
 * runs m68k_go() until quit_program says UAE_QUIT - so the 68000 kept
 * executing guest code, with real bus cycles, while ss_goodbye() reset the
 * state machine, pulsed RESET and redrew the Shifter. On 17 Dec that left a
 * write stuck ("[PS] write cycle STUCK") and the process never exited
 * after SIGINT - every regression boot since 4242dba (3 Dec) hung at its
 * end. Here: ask m68k_go to quit (jit_request_cpu_quit: UAE_QUIT plus
 * SPCFLAG_MODE_CHANGE - BRK alone does not end the run loop), and wait
 * for both threads to end, at most 500 ms each. */
extern "C" void jit_request_cpu_quit(void);   /* jit_glue.cpp */

/* Returns 1 when the CPU thread has stopped (or there is none). */
static int stop_bus_threads(void)
{
  int cpu_stopped = 1;
  cpu_emulation_running = 0;
  jit_request_cpu_quit();               /* quit_program = UAE_QUIT + MODE_CHANGE */

  struct { int have; pthread_t tid; const char *name; } t[2] = {
    { g_have_cpu_tid, g_cpu_tid, "CPU" },
    { g_have_ipl_tid, g_ipl_tid, "IPL" },
  };
  for (int k = 0; k < 2; k++) {
    if (!t[k].have || pthread_equal(t[k].tid, pthread_self()))
      continue;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 500000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    int e = pthread_timedjoin_np(t[k].tid, NULL, &ts);
    if (e) {
      fprintf(stderr, "[MAIN] %s thread did not stop within 500 ms (%s)\n",
              t[k].name, strerror(e));
      if (k == 0)
        cpu_stopped = 0;
    }
  }
  return cpu_stopped;
}

void sigint_handler(int sig_num)
{
  /* Do the stop on the main thread only. A signal can land on any thread
   * that does not block it - including the CPU thread itself, in the
   * middle of a bus cycle - so pass it on to main and return. */
  if (!pthread_equal(pthread_self(), g_main_tid)) {
    pthread_kill(g_main_tid, sig_num);
    return;
  }
  orderly_teardown();
  /* Never draw on the bus under a CPU that is still running: that is what
   * wedged it. Without the goodbye screen the ST just keeps its last
   * picture - the process still ends. */
  if (stop_bus_threads())
    ss_goodbye(GOODBYE_STOP1, GOODBYE_STOP2);   /* Ctrl+C, systemctl stop */
  else
    fprintf(stderr, "[MAIN] goodbye screen skipped: the CPU is still on the bus\n");
  _exit(0);
}

/*
 * Restart / stop / halt, from the PSCTRL taskbar or the keyboard hotkeys.
 * Runs on the CPU thread (NatFeat) or wherever the hotkey was seen;
 * _exit() ends the process there and then. The exit code tells the
 * launcher (run-pistorm.sh) what to do next:
 *
 *   1 (restart) -> 42: relaunch - the same code the crash
 *       handler, the ST's reset button and power loss use; the .cfg is
 *       re-read, so a restart after saving settings is a cold boot with them
 *   0 (stop)    ->  0: stop, back to the console
 *   2 (halt)    -> 43: shut Linux down (Ctrl+Alt+Shift+Undo)
 *
 * Run ./emulator by hand and 42/43 just end it, like 0.
 */
extern "C" void pistorm_request_exit(int mode)
{
  orderly_teardown();
  if (mode == 2)                  /* 43: Linux shuts down after us        */
    ss_goodbye(GOODBYE_HALT1, GOODBYE_HALT2);
  else if (mode == 0)             /* 0: the console (or STL, which draws  */
    ss_goodbye(GOODBYE_STOP1, GOODBYE_STOP2);  /* over it straight away) */
  _exit(mode == 1 ? 42 : mode == 2 ? 43 : 0);
}

/*
 * The ST's power has gone (gpio/ps_protocol.c: the CPLD stopped answering
 * its firmware revision - sensed on the CPU thread inside a stuck cycle,
 * or by main's poll). Nothing on the bus is real any more, so stop the
 * machine the proven way and exit 42: the launcher relaunches, and the
 * new process waits in check_cpld_firmware -> ps_power_wait() until the
 * ST is powered and out of its own reset, then boots as from cold. Runs
 * on whichever thread sensed it; the other threads die with the process.
 */
extern "C" void pistorm_power_lost(void)
{
  static volatile int once;
  if (__atomic_exchange_n(&once, 1, __ATOMIC_SEQ_CST))
    for (;;) pause();                   /* a second sensor: let the first finish */
  fprintf(stderr, "\n[POWER] Atari power lost (CPLD no longer answers firmware rev $%03X)"
                  " - stopping, will reboot when power returns\n", (unsigned)ps_fw_rev);
  orderly_teardown();
  _exit(42);
}


/* `fastboot enabled`: TOS 2.06 (and the later TOSes built the same way)
 * runs its cold-boot block only while hz200 < 16000, the first 80 s after
 * reset. Inside it are the ROM CRC check and the memory test, and the
 * block does not end when the test does: it draws a bar and waits for
 * hz200 to reach 16000 so a hard disk can spin up, unless a key is
 * pressed (TOS 2.06 UK, $E0097A):
 *     move.l  #16000,d7 ; cmp.l $4BA,d7 ; bcs.w past_the_wait
 * and the CRC check ($E007EC):
 *     cmpi.l  #16000,$4BA ; bcc.w past_the_check
 * A warm reset (hz200 already past 16000) takes both branches. Making
 * the two branches unconditional gives every boot the warm-reset path:
 * nothing else changes. The patterns are searched for, not addressed,
 * so any ROM holding them is patched and any other ROM (TOS 1.0x,
 * EmuTOS) is left as it is. The RAM image is patched, never the file. */
static void tos_fastboot_patch(uint8_t *rom, int size)
{
  static const uint8_t wait_pat[] = { 0x2E,0x3C,0x00,0x00,0x3E,0x80,
                                      0xBE,0xB9,0x00,0x00,0x04,0xBA, 0x65,0x00 };
  static const uint8_t crc_pat[]  = { 0x0C,0xB9,0x00,0x00,0x3E,0x80,
                                      0x00,0x00,0x04,0xBA, 0x64,0x00 };
  int nwait = 0, ncrc = 0;
  if (!rom || size < 16)
    return;
  for (int i = 0; i + (int)sizeof wait_pat <= size; i += 2) {
    if (!memcmp(rom + i, wait_pat, sizeof wait_pat)) {
      rom[i + 12] = 0x60;            /* bcs.w -> bra.w */
      printf ("[ROM] fastboot: memory test / hard-disk wait skipped (ROM+$%05X)\n", i + 12);
      nwait++;
    } else if (!memcmp(rom + i, crc_pat, sizeof crc_pat)) {
      rom[i + 10] = 0x60;            /* bcc.w -> bra.w */
      printf ("[ROM] fastboot: cold-boot ROM CRC check skipped (ROM+$%05X)\n", i + 10);
      ncrc++;
    }
  }
  if (!nwait && !ncrc)
    printf ("[ROM] fastboot: this ROM has no cold-boot wait to skip\n");
}

void *cpu_task(void *)
{
  cpu_set_t cpuset;
  pthread_t thread;
  struct sched_param param;

  /* anchor this task to cpu2 */
  CPU_ZERO(&cpuset);
  CPU_SET(2, &cpuset);
  thread = pthread_self();
  pthread_setaffinity_np(thread, sizeof(cpuset), &cpuset);

  /* this thread's bus transactions take no lock (ps_protocol.c BUS
   * OWNERSHIP); every other thread hands off to it */
  ps_bus_cpu_thread(1);

  /* set real-time priority for this task */
  param.sched_priority = 99; // Highest possible priority
  sched_setscheduler(0, SCHED_FIFO, &param);

  /* Lock memory to prevent swapping to SD card (causes random hangs).
   *
   * MCL_ONFAULT: lock pages as they are first touched instead of faulting
   * every mapping in now. Without it, MCL_CURRENT pre-populates the whole
   * natmem reserve (ST 16 MB + the 256 MB TT-RAM ceiling), the 16 MB fVDI
   * framebuffer and the 112 MB PSVIDEL VRAM window regardless of what the
   * cfg actually uses - ~300 MB locked (~410 MB with psvidel) before TOS
   * runs a byte, which is why the 512 MB boards (Pi 3A+, Zero 2 W) could
   * not boot. The MAP_NORESERVE on those mmaps was being defeated here.
   * Pages the guest never touches now cost nothing; pages it does touch are
   * locked exactly as before. PISTORM_MLOCK=all restores the old behaviour
   * for A/B testing on big-RAM boards. */
  {
    const char *m = getenv("PISTORM_MLOCK");
    int flags = MCL_CURRENT | MCL_FUTURE;
    if (!(m && !strcmp(m, "all")))
      flags |= MCL_ONFAULT;
    if (mlockall(flags) != 0)
      printf("[CPU] mlockall failed: %s\n", strerror(errno));
  }

  while (!cpu_emulation_running);

  /* main() has now returned from jit_cpu_init(), so the translation cache
   * exists: this is the moment the 2 MB-page coverage of natmem / JIT cache /
   * fVDI FB is final. (Before the spin-wait it would race jit_cpu_init and
   * usually miss the cache.) With MCL_ONFAULT only the pages touched so far
   * are resident, so natmem coverage reads lower than it used to; that is
   * the point. One pass over /proc/self/smaps, once. */
  pistorm_hugepage_report();

  usleep(1000000);

  /*
   * Run emulation until user intervention
   */
  while (cpu_emulation_running)
  {
    jit_cpu_execute();
  }

  printf("[CPU] End of CPU thread\n");
  ps_bus_cpu_thread(0);

  return (void *)NULL;
}


/* The setup page's F12 / Help: same file naming and encoder as the
 * console's `s` (et4000.c), which is not running yet while the page is. */
extern "C" void screendump_next_path(char *out, size_t n);
extern "C" int  write_png_rgb(const char *path, const uint32_t *pixels,
                              uint32_t w, uint32_t h, uint32_t stride_px);
static int setup_page_dump(const uint32_t *xrgb, int w, int h, char *path, unsigned long n)
{
  screendump_next_path(path, n);
  return write_png_rgb(path, xrgb, (uint32_t)w, (uint32_t)h, (uint32_t)w);
}

/* The Pi-side protocol and the CPLD firmware are a matched pair. This tree
 * needs firmware 0.83a (rev $253) or later:
 *   - single-strobe protocol (fw $251+): GPIO4 is no longer a read strobe,
 *     so older (two-strobe) firmware cannot even be talked to reliably;
 *   - bus arbitration (fw $253): real ACSI and real floppy DMA.
 * Revision word (status bits 10:0): $2xx = alpha 0.xxa, $4xx beta,
 * $6xx release - anything beta/release is newer than every alpha.
 * PISTORM_FW_ANY=1 skips the check (firmware development only). */
#define CPLD_FW_MIN_ALPHA 0x253u

static void check_cpld_firmware(void)
{
  unsigned fw   = (ps_read_status_reg() >> 8) & 0x07FFu;
  unsigned kind = fw & 0x600u;
  bool     ok   = fw != 0x7FFu &&             /* all ones: not answering */
                  ((kind == 0x400u || kind == 0x600u) ||
                   (kind == 0x200u && fw >= CPLD_FW_MIN_ALPHA));
  const char *any = getenv("PISTORM_FW_ANY");

  /* Not answering at all (all ones / all zeros / no release type): the
   * ST is off - the CPLD is powered from it. Wait for power rather than
   * fail: this is also where the relaunch after a power loss at run time
   * (pistorm_power_lost -> exit 42) sits until the ST comes back. Then
   * take the firmware word afresh and check it as usual. */
  if (!ok && (fw == 0x7FFu || fw == 0x000u || kind == 0x600u) &&
      !(any && *any && *any != '0')) {
    ps_power_wait();
    ps_get_firmware_revision();
    fw   = (ps_read_status_reg() >> 8) & 0x07FFu;
    kind = fw & 0x600u;
    ok   = fw != 0x7FFu &&
           ((kind == 0x400u || kind == 0x600u) ||
            (kind == 0x200u && fw >= CPLD_FW_MIN_ALPHA));
  }

  if (ok)
    return;
  fprintf(stderr,
    "\n[INIT] *** PiSTorm CPLD firmware is too old (or not answering): rev $%03X ***\n"
    "[INIT] This build needs firmware 0.%ua or later (rev $%03X). Older firmware\n"
    "[INIT] uses a different Pi<->CPLD protocol and has no working bus arbitration.\n"
    "[INIT] Flash the bitstream shipped in rtl/:\n"
    "[INIT]     sudo rtl/pistormflash -s rtl/EPM240_bitstream_dev_1_1b.svf\n"
    "[INIT] (EPM570 boards: rtl/EPM570_bitstream_dev_1_1b.svf)\n"
    "[INIT] then power-cycle the ST.\n",
    fw, CPLD_FW_MIN_ALPHA & 0xFFu, CPLD_FW_MIN_ALPHA);
  if (any && *any && *any != '0') {
    fprintf(stderr, "[INIT] PISTORM_FW_ANY set - continuing anyway.\n\n");
    return;
  }
  exit(1);
}

/*
 * The ST's RESET line went low - its reset button (or its own power-on
 * reset) - seen on GPIO4 (CPLD firmware $256+, ps_st_reset_pin). The real
 * peripherals have just been reset under the emulated CPU, so carry on
 * running and the guest is talking to chips that forgot everything. Stop
 * the machine the proven way, as Ctrl+Alt+Undo does: orderly teardown and
 * exit 42, the launcher relaunches and the emulator boots afresh. Wait for
 * the button to be let go first (bounded: a power loss mid-wait also ends
 * up here, and the relaunch's ps_power_wait handles that). Main thread.
 */
static void pistorm_st_reset(void)
{
  fprintf(stderr, "\n[RESET] Atari RESET asserted (reset button) - stopping, "
                  "will restart when it is released\n");
  orderly_teardown();
  /* held: GPIO4 low, or the CPLD's raw RESET_n (status bit 13) low - the
   * emulation is stopped, so a plain status read */
  int held = 1;
  for (int i = 0; i < 1000 && held; i++) {  /* <= 10 s */
    held = ps_st_reset_pin() == 1 || !((ps_read_status_reg() >> 8) & 0x2000);
    if (held)
      usleep(10000);
  }
  fprintf(stderr, "[RESET] %s - restarting\n",
          held ? "RESET still low after 10 s" : "RESET released");
  _exit(42);
}

int main (int argc, char *argv[])
{
  struct emulator_config *config;
  int g;
  int err;
  pthread_t rtg_tid, e4k_tid, cpu_tid, flush_tid, ipl_tid, vbl_id;
  time_t t;
  char config_file[256];
  int  no_setup = 0;              /* --no-setup: never show the setup page */
  char forced_build[32] = "";     /* --build <section>: the build to boot */

  /* STL: when ./stl is built, the machine boots into it, not into the
   * setup page. A service (or a hand-typed command) that still starts the
   * emulator directly - the old pistorm.service ran ./emulator - is handed
   * to run-pistorm.sh, which starts STL and runs this emulator again
   * with --no-setup --build <the build STL chose>. Never when the
   * emulator was given a build or --no-setup, and PISTORM_STL=0 keeps
   * the setup page (run-pistorm.sh sets it for its own page loop). */
  {
    int direct = 1;
    for (int a = 1; a < argc; a++)
      if (!strcmp(argv[a], "--build") || !strcmp(argv[a], "--no-setup"))
        direct = 0;
    const char *pa = getenv("PISTORM_STL");
    if (direct && !(pa && !strcmp(pa, "0")) &&
        access("./stl", X_OK) == 0 && access("./run-pistorm.sh", R_OK) == 0) {
      printf("[MAIN] STL is built: starting it through run-pistorm.sh\n");
      fflush(stdout);
      execl("/bin/sh", "sh", "./run-pistorm.sh", (char *)NULL);
      perror("[MAIN] exec run-pistorm.sh");   /* fall through: the page */
    }
  }

  /* Claim the bus before anything touches the GPIO (gpio/bus_lock.c).
   * Two processes driving the same pins mid-cycle is not a cosmetic
   * problem, so refuse to start if ataritest - or a second emulator -
   * already holds it. The kernel drops this lock whenever the holder
   * dies, so it can never be left stale. */
  if (pistorm_bus_lock("emulator") != 0) {
    fprintf(stderr, "[MAIN] the PiStorm bus is already in use - "
                    "stop the other process first\n");
    return 1;
  }

  {
    // extern unsigned char *natmem_offset;       /* defined in pistorm_natmem.cpp */
    extern void *pushall_call_handler; /* defined in compemu_support */
    static struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    /* SIGBUS was previously unhandled: on AArch64 a store to a mapped-but-not-
     * backed page (e.g. past the end of the natmem/TT-RAM mmap) raises SIGBUS,
     * not SIGSEGV, so such a fault killed the process silently ("Bus error",
     * no dump). Route it - plus SIGFPE/SIGABRT - through the same post-mortem.
     * Signal handlers add no bus/pipeline traffic; they run only at death. */
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    PS_INFO("[DBG] crash handler installed\n");
  }

  /* assign signal handlers
   *
   * SIGHUP and SIGTERM go to the same place as SIGINT, and that matters more
   * than it looks. SIGHUP is what closing a terminal window sends, and its
   * default action is to terminate immediately - no orderly shutdown at all,
   * while the JIT is mid-block, a film's decode and present threads are
   * running and the SDL audio callback is live. SIGTERM is what systemd sends
   * to stop the service, and had the same problem.
   *
   * sigint_handler() clears cpu_emulation_running, restores the tty and
   * _exit()s: the path that is actually exercised every time anyone presses
   * Ctrl-C. Routing all three there makes "close the window" and
   * "systemctl stop" behave the same way.
   *
   * SIGPIPE is ignored rather than handled. Once the terminal has gone, a
   * write to the old stdout raises it, and the default action would kill the
   * process during the very shutdown this is trying to make orderly. */
  g_main_tid = pthread_self();          /* sigint_handler runs the stop here */
  signal(SIGINT,  sigint_handler);
  signal(SIGHUP,  sigint_handler);
  signal(SIGTERM, sigint_handler);
  signal(SIGPIPE, SIG_IGN);

  /*
   * save stdio tty properties and ammend for emulator use
   * tty properties are restored in sigint_handler ()
   * if the emulator abnormally aborts, it is possible the tty characteristics are not restored,
   * which may result in no command line echo. Blindly enter "stty echo" to restore
   */

  tcgetattr(STDIN_FILENO, &oldt);
  newt = oldt;
  newt.c_lflag &= ~(ICANON | ECHO);
  tcsetattr(STDIN_FILENO, TCSANOW, &newt);
  oldf = fcntl(STDIN_FILENO, F_GETFL, 0);
  fcntl(STDIN_FILENO, F_SETFL, oldf | O_NONBLOCK);

  /* Put the terminal back however we leave, not only through the orderly
   * path: ps_setup_protocol() exits straight out when /dev/mem cannot be
   * opened (not run as root), and every early failure below does the
   * same, which used to leave the shell with no echo and no line editing
   * until the user typed a blind "stty sane". */
  atexit(restore_tty);

  /* Initialise PiSTorm */
  pulse_reset_inprogress = 0;

  ps_setup_protocol();
  ps_get_firmware_revision();
  check_cpld_firmware();
  ps_pulse_halt();
  ps_reset_state_machine();
  ps_pulse_reset();

  FDD_enabled = false;
  DMA_Sound_enabled = false;
  tt_ram_available = false;
  pistorm_rom_ptr = NULL;
  pistorm_rom_start = 0;
  pistorm_rom_end = 0;
  pistorm_rom_mask = 0;
  et4k_addr_ptr = NULL;
  screenGrab = false;

  /*
   * read command line arguments to determine config file to load
   */

  /* psctrl.cfg is found the way INSTALL-README section 2 lays the tree
   * out (see sc_locate), not through $HOME - under pistorm.service and
   * under sudo that is /root. An explicit --config still wins, and a
   * flat .cfg with no [sections] loads exactly as it always did. */
  {
    char located[512];
    int made = 0;
    if (sc_locate(located, sizeof located, &made) == 0) {
      memset(config_file, 0, sizeof(config_file));
      strncpy(config_file, located, sizeof(config_file) - 1);
      if (made)
        printf("[CFG] created %s from the shipped default\n", config_file);
    } else {
      strcpy (config_file, "../configs/atari.cfg"); // pre-psctrl.cfg tree
    }
  }

  for (g = 1; g < argc; g++)
  {
    if (strcmp(argv[g], "--no-setup") == 0)
    {
      no_setup = 1;
      continue;
    }

    /* --build <section>: boot this psctrl.cfg build, no setup page. STL
     * (platforms/stl/) picks the build and run-pistorm.sh passes it. */
    if (strcmp(argv[g], "--build") == 0 && g + 1 < argc)
    {
      g++;
      memset(forced_build, 0, sizeof forced_build);
      strncpy(forced_build, argv[g], sizeof forced_build - 1);
      no_setup = 1;
      continue;
    }

    if (strcmp(argv[g], "--config") == 0)
    {
      if (g + 1 >= argc)
      {
        printf("%s switch found, but no config filename specified.\n", argv[g]);
      }

      else
      {
        g++;
        FILE *chk = fopen(argv[g], "rb");

        if (chk == NULL)
        {
          printf("Config file %s does not exist, please check that you've specified the path correctly.\n", argv[g]);
        }

        else
        {
          fclose(chk);
          memset(config_file, 0, sizeof(config_file));
          strcpy(config_file, argv[g]);
          /* keep scanning: run-pistorm.sh puts --config first, and a
           * `break` here used to hide every switch after it (--no-setup
           * was silently ignored) */
        }
      }
    }
  }

  /*
   * The pre-boot setup page. The board is reset and the 68k is halted at
   * this point and no .cfg has been read yet, which is exactly what the
   * page needs: it drives the real shifter itself and edits the file.
   *
   * It runs when psctrl.cfg has sections. The section it returns is the
   * one loaded below. --no-setup (or [psctrl] countdown 0) skips the page
   * and boots [psctrl] boot straight away; a flat .cfg has no sections
   * and no page at all.
   */
  char boot_section[32];
  int  have_sections = 0;
  memset(boot_section, 0, sizeof boot_section);
  /* First start on this board: no My Machine ([my-machine]) build yet. Ask
   * the board what it is and write one (native_probe.c) - now, with the 68k halted and
   * nothing loaded, so the page lists it. The real TOS is copied to
   * rom_path/native-tos.rom on the way. PISTORM_NATIVE_PROBE=0 skips it. */
  {
    const char *np = getenv("PISTORM_NATIVE_PROBE");
    if (!(np && *np == '0'))
      np_ensure_native_section(config_file);
  }
  {
    static struct sc_cfg probe;
    char secs[8][SC_SEC_LEN];
    if (sc_load(&probe, config_file) == 0 &&
        sc_sections(&probe, secs, 8) > 0) {
      const char *last = sc_get(&probe, "psctrl", "boot");
      int countdown = sc_get_int(&probe, "psctrl", "countdown", 5);
      have_sections = 1;
      for (int i = 0; i < 8 && !boot_section[0]; i++)
        if (strcasecmp(secs[i], "psctrl"))
          strncpy(boot_section, secs[i], sizeof boot_section - 1);
      /* [psctrl] is the page's own block, never a machine: booting it
       * would feed countdown/boot to the .cfg parser and nothing else. */
      if (last && *last && strcasecmp(last, "psctrl"))
        strncpy(boot_section, last, sizeof boot_section - 1);
      if (forced_build[0]) {
        char all[64][SC_SEC_LEN];
        int nall = sc_sections(&probe, all, 64), found = 0;
        for (int i = 0; i < nall; i++)
          if (!strcasecmp(all[i], forced_build))
            found = 1;
        if (!found) {
          fprintf(stderr, "[CFG] *** --build %s: no such section in %s ***\n",
                  forced_build, config_file);
          return 1;
        }
        memset(boot_section, 0, sizeof boot_section);
        strncpy(boot_section, forced_build, sizeof boot_section - 1);
      }

      if (!no_setup && countdown > 0) {
        static struct ss_screen scr;
        ss_bringup(&scr, SS_MODE_AUTO, 1);
        /* The page goes to both outputs: the real shifter, and HDMI for a
         * machine with no ST monitor on it (or no ST-RAM answering). If
         * neither is there, there is nobody to show it to. */
        int hdmi = sh_open() == 0;
        if (scr.shifter || hdmi) {
          char chosen[SC_SEC_LEN] = "";
          printf("[SETUP] page on %s%s%s\n",
                 scr.shifter ? "the ST monitor" : "",
                 (scr.shifter && hdmi) ? " and " : "",
                 hdmi ? "HDMI" : "");
          si_open(1, 1);
          sp_set_dumper(setup_page_dump);
          enum sp_result r = sp_run(&scr, config_file, chosen, sizeof chosen);
          si_close();
          if (hdmi)
            sh_close();       /* give DRM back before the emulator takes it */
          if (r == SP_BOOT && chosen[0])
            strncpy(boot_section, chosen, sizeof boot_section - 1);
          /* the page left its own memcfg, screen base and resolution in
           * the chips; TOS re-initialises all of it, but reset first so
           * the machine boots from a clean state either way */
          ps_reset_state_machine();
          ps_pulse_reset();
          usleep(250000);
        } else {
          printf("[SETUP] no ST-RAM and no HDMI - skipping the setup page\n");
        }
      }
      printf("[CFG] booting section [%s]\n", boot_section);

      /* `engine metal`: this build is run by stboxmetal (the box ST in the
       * Pi, driving the real Shifter, YM and IKBD - stbox_metal.c), not by
       * this emulator. It takes the process over: same PID, same console,
       * and its exit code goes to run-pistorm.sh as ours would (42 from
       * its Ctrl+Alt+Undo = back to this page). The bus lock is handed
       * over first - stboxmetal takes its own. The file is re-read: the
       * page may just have switched the engine. */
      {
        const char *eng;
        if (sc_load(&probe, config_file) == 0 &&
            (eng = sc_get(&probe, boot_section, "engine")) &&
            !strncasecmp(eng, "metal", 5)) {
#ifdef PI5
          /* metal is Pi 4 only: it times its writes to the real Shifter
           * to one 500 ns bus slot, and through the Pi 5's RP1 a bus
           * write takes 2.7-6.8 us (beamtest, 5 Dec 2026). Exit 1: under
           * STL that is "ended", and STL comes back. */
          fprintf(stderr, "[CFG] *** [%s] is a metal build: metal runs on a Pi 4 only "
                          "(the Pi 5's GPIO is too slow for its bus timing). Use an "
                          "emulator build on this Pi. ***\n", boot_section);
          return 1;
#endif
          char self[512], prog[600];
          ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
          if (n > 0) {
            self[n] = '\0';
            char *slash = strrchr(self, '/');
            if (slash) *slash = '\0';
            snprintf(prog, sizeof prog, "%s/stboxmetal", self);
          } else
            snprintf(prog, sizeof prog, "./stboxmetal");
          printf("[CFG] [%s] has engine metal - starting %s\n", boot_section, prog);
          fflush(stdout);
          fflush(stderr);
          pistorm_bus_unlock();
          char *const args[] = { prog, (char *)"--config", (char *)config_file,
                                 (char *)"--build", boot_section, NULL };
          execv(prog, args);
          fprintf(stderr, "[CFG] *** cannot start %s: %s - run make (it builds "
                          "stboxmetal), or set the build's engine to emulator ***\n",
                  prog, strerror(errno));
          return 1;
        }
      }
    }
  }

  /* 
   * load the config 
   */
  printf("[CFG] Loading from %s\n", config_file);
  config = have_sections ? load_config_file_section(config_file, boot_section)
                         : load_config_file(config_file);
  if (!config)
  {
    fprintf(stderr, "[CFG] Failed to load config %s\n", config_file);
    return 1;
  }
  emulator_config_set_current(config);
  /* The board's clock chip, if it has one (Mega ST, or an ST with one at
   * $FFFC20): TOS/EmuTOS read the date from it, not from the IKBD, so it
   * is set from the Pi's clock here, before the ST runs (native_probe.c). */
  np_rtc_set_pi_time ();
  /* EmuTOS reads the TT/Falcon clock at $FF8961, which an ST has not - the
   * Aranym build reads nothing else (no IKBD $1C), so its date was wrong:
   * that clock is answered from the Pi's (falcon_tos.c). PISTORM_NVRAM_CLOCK=0
   * leaves it to the bus. */
  if (config->rom.rom_ptr && config->rom.rom_size > 0x30 &&
      !memcmp ((const uint8_t *)config->rom.rom_ptr + 0x2C, "ETOS", 4))
  {
    const char *nc = getenv ("PISTORM_NVRAM_CLOCK");
    if (!(nc && *nc == '0'))
    {
      falcon_tos_st_clock (1);
      fprintf (stderr, "[RTC] EmuTOS: its TT/Falcon clock ($FF8961) answered from the Pi's "
               "time (PISTORM_NVRAM_CLOCK=0: off)\n");
    }
  }

  /* THE STE SHIFTER ON AN ST BOARD. `shifter ste` (machine ste) gives the
   * guest the STE video registers - fine screen address $FF820D, line
   * width $FF820F, fine scroll $FF8265 - and the HDMI mirror plays them.
   * A plain ST's Shifter has none of them, so a program that uses them
   * shows wrong on the ST monitor: Bad Apple puts every frame at
   * base+$10 (the ST starts it 32 pixels early - picture shifted right),
   * FastBobs sets 256-byte lines (the ST draws them 160 apart). Nothing
   * here re-lays the screen for the ST (no extra buffer: they cost time),
   * so the STE build always has HDMI on, and an ST board says so. */
  if (emulator_config_shifter_ste()) {
    if (!config->native_hdmi) {
      config->native_hdmi = true;
      fprintf(stderr, "[CFG] shifter ste: native_hdmi switched on - the HDMI mirror "
             "is the display that shows STE video right\n");
    }
    if (np_board_ste() == 0) {
      fprintf(stderr, "[STE] WARNING: shifter ste on an ST board - the ST's Shifter has "
             "no $FF820D/$FF820F/$FF8265, so STE screens (fine screen address, "
             "line width, fine scroll) can be wrong on the ST monitor. HDMI "
             "shows them right.\n");
      /* ... so the HDMI mirror takes video writes at the guest's own time,
       * as an STE would get them, not when they reached the ST's bus
       * (shm_set_write_lag). PISTORM_SHM_GUEST_TIME=0: the bus's time. */
      const char *gt = getenv("PISTORM_SHM_GUEST_TIME");
      if (!(gt && *gt == '0')) {
        shm_set_write_lag(pistorm_gov_write_lag_ns);
        fprintf(stderr, "[STE] HDMI mirror: video writes at the 68000's time "
               "(PISTORM_SHM_GUEST_TIME=0: as they reach the ST's bus)\n");
      }
    }
  }
  /* Order matters: the .cfg has already set whatever tunables it named
   * (load_config_file hands unknown keys to psctrl_settings_config_key),
   * and this now lets a PISTORM_* in the launch script override it, which
   * is the precedence people already have in their fingers. */
  psctrl_tunables_init();
  pistorm_set_blitter_mode(emulator_config_blitter_mode());

  /*
   * initialise emulator with config file parameters
   */
  if (config->cpu_type)
    cpu_type = config->cpu_type;

  /*
   * point to rom image
   */
  //for (int ix = 0; ix < cfg->rom_count; ix++)
  //{
    if (config->rom.rom_size != 0)
    {
      /* config_file.c has already derived the base from the image length:
       * TOS 1.x is 192K at 0x00FC0000, EmuTOS / TOS 2.06 are 256K or more
       * at 0x00E00000. Use it. This used to test `rom_size >= 256K` and
       * hardcode 0x00E00000 with no else, so every 192K TOS 1.x image was
       * read off disk and then never mapped: ROM_START/ROM_END stayed 0,
       * the `address >= ROM_START && address < ROM_END` tests in the read
       * paths were all false, pistorm_rom_size came out 0 in jit_mem_init,
       * and pistorm_seed_reset_vector() copied 8 zero bytes to address 0.
       * The CPU then reset to SSP=0 PC=0 and executed nothing at all. */
      if (ct60_is_tos ((const uint8_t *)config->rom.rom_ptr, (uint32_t)config->rom.rom_size))
      {
        extern int emulator_config_ct60 (void);
        uint8_t *fl = emulator_config_ct60 () ? (uint8_t *)malloc (CT60_FLASH_SIZE) : NULL;
        if (fl)
        {
          /* the card's whole flash: the image, then erased to the end */
          memset (fl, 0xFF, CT60_FLASH_SIZE);
          memcpy (fl, config->rom.rom_ptr, (size_t)config->rom.rom_size);
          free (config->rom.rom_ptr);
          config->rom.rom_ptr = fl;
          config->rom.rom_size = CT60_FLASH_SIZE;
          g_ct60_tos = 1;
        }
        else
          printf ("[INIT] this ROM is a CT60 TOS: it needs `machine ct60`\n");
      }
      ROM_START = config->rom.rom_address;
      ROM_END = ROM_START + config->rom.rom_size;
      ROM_MASK = config->rom.rom_size - 1;

      pistorm_rom_ptr = config->rom.rom_ptr;
      pistorm_rom_start = ROM_START;
      pistorm_rom_end = ROM_END;
      pistorm_rom_mask = ROM_MASK;

      /* setup ROM boot vector interception */
      //for (int n = 0; n < 8; n++ )
      //  rom_vector [n] = *pistorm_rom_ptr++;

      printf ("[INIT] ROM loaded - %dK mapped at 0x%06X-0x%06X\n",
              config->rom.rom_size / 1024,
              (unsigned) ROM_START, (unsigned) ROM_END);

      if (config->fastboot)
        tos_fastboot_patch (config->rom.rom_ptr, config->rom.rom_size);

      /* Falcon TOS (4.0x: the version word at ROM+2) on `machine falcon`:
       * it drives Videl, the sound matrix and the DSP from its first
       * instructions, so they are armed at power-on and after every reset
       * instead of by PSVIDEL.PRG (falcon_tos_arm). PISTORM_FALCON_TOS=0/1
       * overrides the detection. */
      {
        extern int emulator_config_machine_kind(void);
        const uint8_t *r = config->rom.rom_ptr;
        unsigned ver = (config->rom.rom_size >= 4) ? ((unsigned)r[2] << 8 | r[3]) : 0;
        extern int emulator_config_ct60(void);
        g_falcon_tos = (emulator_config_machine_kind() == 3 && (ver & 0xFF00u) == 0x0400u);
        /* machine ct60: the Falcon's chips answer from reset whatever the
         * ROM (EmuTOS probes Videl and the DSP from its first steps, as
         * TOS 4.0x does); stock TOS 4.0x itself halts on the 68060 */
        if (emulator_config_ct60 ()) {
          g_falcon_tos = 1;
          if (g_ct60_tos)
            printf ("[INIT] machine ct60: CT60 TOS - the card's flash, SDRAM module and registers are on the Pi\n");
          else if ((ver & 0xFF00u) == 0x0400u)
            printf ("[INIT] machine ct60: TOS %u.%02X is the stock Falcon TOS - it programs the 68030's "
                    "MMU (PMOVE) at reset and halts on a 68060; use EmuTOS or a CT60 TOS\n",
                    ver >> 8, ver & 0xFFu);
          else
            printf ("[INIT] machine ct60: Falcon chips armed from reset for a %s ROM on the 68060\n",
                    ver ? "non-Atari" : "?");
        }
        const char *e = getenv("PISTORM_FALCON_TOS");
        if (e && *e)
          g_falcon_tos = (*e == '1');
        /* TT TOS (3.0x) on `machine tt` */
        g_tt = (emulator_config_machine_kind() == 4 && (ver & 0xFF00u) == 0x0300u);
        if (emulator_config_machine_kind() == 4 && !g_tt)
          printf ("[INIT] machine tt: TOS %u.%02X is not TT TOS (3.0x) - the TT's chips stay off\n",
                  ver >> 8, ver & 0xFFu);
        else if (g_tt)
          printf ("[INIT] TT TOS %u.%02X: TT Shifter (HDMI), TT MFP, SCU, RTC, SCC and 5380 on the Pi\n",
                  ver >> 8, ver & 0xFFu);
        if (g_falcon_tos)
          printf ("[INIT] Falcon TOS %u.%02X: Videl, DSP and sound matrix armed from reset\n",
                  ver >> 8, ver & 0xFFu);
        else if ((ver & 0xFF00u) == 0x0400u)
          printf ("[INIT] TOS %u.%02X is Falcon TOS: it needs `machine falcon`, `psvidel` and `falcon_dsp`\n",
                  ver >> 8, ver & 0xFFu);
      }
    }
  //}
  else {
    printf ("[INIT] ERROR - NO ROM\n");
  }

  

  /*
   * NOTE JIT configures the memory map, so local allocation has been removed
   * configure memory for TT-RAM if > 68000
   */
  if (config->ttram)
  {
    if (cpu_type < 2)
    {
      /* 68000/68010 are 24-bit parts: TT-RAM at 0x01000000 is unreachable and
       * enabling it would switch the core to 32-bit addressing, breaking the
       * 24-bit wraparound real STs (and their software) rely on. */
      printf("[INIT] TT-RAM requested but CPU is 680%s0 - ignored (24-bit bus)\n",
             cpu_type == 0 ? "0" : "1");
    }
    else
    {
      tt_ram_available = true;
      tt_ram_size = config->ttram_size ? config->ttram_size : (128u * 1024u * 1024u);
      /* Clamp to the natmem reserve ceiling (TT_RAM_SIZE in pistorm_natmem.cpp,
       * currently 256MB). Going higher needs both that reserve raised AND the
       * FVDI framebuffer at 0x20000000 relocated - see the note there. */
      if (tt_ram_size > 256u * 1024u * 1024u)
        tt_ram_size = 256u * 1024u * 1024u;
      printf("[INIT] TT-RAM allocated - %uMB\n", tt_ram_size >> 20);
    }
  }

  /*
   * Configure emulator interfaces
   */

  if (emulator_config_stram_cache_enabled())
    printf("[INIT] ST-RAM cache enabled\n");
  if (emulator_config_stram_direct_enabled())
    printf("[INIT] ST-RAM direct enabled\n");
  if (!emulator_config_native_hdmi_enabled())
    printf("[INIT] Native ST HDMI disabled\n");

  if (display_enabled())
    screenGrab = true;

  if (et4k_enabled())
  {
    et4k_addr_ptr = &et4kaddresses[et4k_driver()];
  }

  if (config->ide) {
    InitIDE();   /* byte order per image, automatic (disk_order.c) */
  }

  /* 24-bit address space decision, needed BEFORE the bank table is
   * built: map_region replicates every mapping across the 256 16MB
   * mirrors of the 32-bit space when the machine is 24-bit (a 68000
   * ignores address bits 24-31 - Mac software under Spectre tags
   * pointers there and jumps through them). jit_cpu_init() computes the
   * same value later from the same inputs; this must exist first. */
  {
    extern int pistorm_addr24;                 /* jit_glue.cpp */
    pistorm_addr24 = !(tt_ram_available || config->addr32);
  }

  /* Initialise JIT memory mapping before any emulation thread exists. The
   * bank table depends on the config-driven flags above, and cpu_task enters
   * the JIT path once cpu_emulation_running is raised below. */
  jit_mem_init();
  rtg.natmem = natmem_offset;
  // printf ("main: natmem_offset %p\n", natmem_offset);

  if (config->fdd.enabled)
  {
    FDD_enabled = true;

    platform_fdd_init (config->fdd.img_path, config->fdd.img_path_b);
  }
  else if (acsi_enabled())
  {
    /* Emulated ACSI targets without floppy emulation: the DMA-port
     * window still routes through fdd_io_* (which passes FDC traffic to
     * the real bus), so its state must be initialised. Images were
     * attached at cfg parse time ("acsi" lines). fdd_init is declared
     * with C linkage in atari_fdd.h (included above). */
    fdd_init_passthrough ();
    printf ("[INIT] Emulated ACSI target(s) active, floppy passthrough\n");
  }
  else
  {
    /* No "fdd" lines, no emulated ACSI: real floppy (drive / Gotek) and
     * real ACSI only. Route the DMA-port window through fdd_io_* anyway
     * so real bus-master DMA keeps the RAM image coherent. */
    fdd_init_passthrough ();
    printf ("[INIT] Real floppy / ACSI passthrough\n");
  }

  if (config->kbd_usb || config->usb_gamepad)
  {
    /* "kbd usb" and/or "usb gamepad": both ride on the same ACIA/IKBD
     * injection layer (real-IKBD detection included), the mask only
     * says which evdev devices feed it. */
    const int devs = (config->kbd_usb     ? KBD_USB_DEV_KBDMOUSE : 0) |
                     (config->usb_gamepad ? KBD_USB_DEV_GAMEPAD  : 0);
    KBD_USB_enabled = true;
    JOY_USB_enabled = config->usb_gamepad;
    /* the build's pad mapping (its pad_map line, chosen on STL's Input
     * tab); the mappings themselves are [psctrl] map_<name>_<button>,
     * edited on STL's Pad mappings page. pad_key lines only under Normal */
    joy_usb_map_clear ();
    {
      static struct sc_cfg pm;
      const char *map = config->pad_map;
      if (*map && sc_load (&pm, config_file) == 0 && strcasecmp (map, "normal") && strcasecmp (map, "none"))
      {
        int n = 0;
        for (int i = 0; i < PADMAP_NBTN; i++)
        {
          char key[SC_KEY_LEN];
          snprintf (key, sizeof key, "map_%s_%s", map, padmap_btns[i].name);
          const char *v = sc_get (&pm, "psctrl", key);
          if (v && *v && joy_usb_map_set (padmap_btns[i].name, v) == 0)
            n++;
        }
        printf ("[JOY] pad mapping: %s (%d button%s mapped)\n", map, n, n == 1 ? "" : "s");
      }
      else
        for (int k = 0; k < config->n_pad_key; k++)
          joy_usb_key_line (config->pad_key[k]);
    }
    padlive_init (config_file, boot_section, config->pad_map);
    kbd_usb_force_mode = config->kbd_mode;
    kbd_usb_mouse_div  = config->kbd_mouse_div > 0 ? config->kbd_mouse_div : 1;
    if (kbd_usb_init (config->kbd_grab || !config->kbd_usb ? 1 : 0, devs) != 0)
      KBD_USB_enabled = JOY_USB_enabled = false;
  }

  if (platform_network_init_from_config(config) != 0)
    fprintf(stderr, "[NET] network init failed; continuing without network backend\n");

  /* --------------------------- */

  // install_crash_handler ();

  /* --------------------------- */

  /* Audio -> HDMI. ym2149 (emulated PSG shadowing the real chip) is
   * machine-independent - every ST has a PSG. DMA sound is STE hardware,
   * and an explicit `machine` line is the AUTHORITATIVE statement of
   * machine identity: ste/megaste switch it on, st/tt/falcon switch it
   * off, either way overriding a legacy `dma_sound` entry. Rationale
   * (field case): `dma_sound` in an otherwise-ST config made the bank
   * absorb $FF89xx, so EmuTOS's boot probe found DMA sound hardware and
   * set _SND - an "ST" that had quietly grown STE sound. Without a
   * machine line the old key still works, with a hint. */
  /* THE DEFAULT MACHINE IS A PLAIN ST. STE hardware exists only when
   * the cfg says so: `machine ste` (or megaste) is the one switch for
   * everything STE - DMA sound, STE shifter personality, _MCH cookie.
   * A dma_sound line on its own enables NOTHING (loud notice below, so
   * an old config cannot fail silently). On machine ste / falcon DMA
   * sound is on with no line, and `dma_sound disabled` turns it off -
   * the setup page offers the row on those two machines only. */
  bool want_dmasnd = false;
  {
    extern int emulator_config_machine_kind(void);
    bool ste_class = (emulator_config_machine_kind() == 1 ||
                      emulator_config_machine_kind() == 3 ||  /* STE, Falcon, */
                      emulator_config_machine_kind() == 4);   /* TT: its DMA sound */
    /* on with no line; `dma_sound disabled` turns it off on these two */
    want_dmasnd = ste_class && (!config->dma_sound_set || config->dma_sound);
    if (config->dma_sound && !ste_class)
      printf ("[CFG] dma_sound line IGNORED - STE hardware needs "
              "`machine ste` (default machine is a plain ST)\n");
    else if (ste_class && !want_dmasnd)
      PS_INFO ("[CFG] machine STE-class: DMA sound OFF (dma_sound disabled)\n");
    else if (want_dmasnd)
      PS_INFO ("[CFG] machine STE-class: DMA sound ON\n");
    /* The LMC1992 shadow hears Microwire writes only through the DMA
     * sound bank, so without DMA sound an `lmc` line does nothing. */
    if (config->lmc_set && !want_dmasnd)
      printf ("[CFG] lmc line IGNORED - the LMC1992 is STE sound hardware "
              "(needs `machine ste` with DMA sound) - remove it\n");
  }
  /* the Falcon DAC (falcon_dsp) plays through the same SDL device */
  if (want_dmasnd || config->ym2149 || config->falcon_dsp) {
    if (dmasnd_init (NULL) == 0) {
      if (want_dmasnd) {
        if (dmasnd_capture_start() == 0) {
          DMA_Sound_enabled = true;
          PS_INFO ("[INIT] DMA Sound enabled\n");
        } else {
          DMA_Sound_enabled = false;
          fprintf(stderr, "[INIT] DMA Sound failed to start\n");
        }
      } else {
        PS_INFO ("[INIT] DMA Sound disabled\n");
      }
      if (config->ym2149) {
        if (ym2149_init () == 0)
          PS_INFO ("[INIT] YM2149 emulation enabled\n");
        else
          fprintf(stderr, "[INIT] YM2149 emulation failed to start\n");
      } else {
        PS_INFO ("[INIT] YM2149 emulation disabled\n");
      }
    } else {
      DMA_Sound_enabled = false;
      fprintf(stderr, "[INIT] audio device failed; DMA Sound / YM2149 unavailable\n");
    }
  } else {
    PS_INFO ("[INIT] DMA Sound disabled\n");
    PS_INFO ("[INIT] YM2149 emulation disabled\n");
  }

  /* Falcon DSP56001 + sound matrix (doc/FALCON-DSP.md): its engine thread
   * is created here, on the main thread, with explicit scheduling -
   * never from the CPU thread (doc/VIDEO.md, "scheduling inheritance") */
  if (config->falcon_dsp) {
    uint32_t gsz = 0x01000000u + (tt_ram_available ? tt_ram_size : 0u);
    if (falcon_init (natmem_offset, gsz) != 0)
      fprintf (stderr, "[INIT] Falcon DSP failed to start\n");
  }

  falcon_tos_arm(1);

  /* start threads */
  tl_init();                            /* PISTORM_IPL_TIMELINE: before both */
  err = pthread_create(&cpu_tid, NULL, &cpu_task, NULL);

  if (err != 0)
    printf("[ERROR] Cannot create CPU thread: [%s]", strerror(err));

  else
  {
    g_cpu_tid = cpu_tid;
    g_have_cpu_tid = 1;
    pthread_setname_np(cpu_tid, "pistorm: cpu");
    PS_INFO("[MAIN] CPU thread created successfully\n");
  }
#if !PISTORM_SERIAL_IRQ
  err = pthread_create(&ipl_tid, NULL, &ipl_task, NULL);

  if (err != 0)
    printf("[ERROR] Cannot create IPL thread: [%s]", strerror(err));

  else
  {
    g_ipl_tid = ipl_tid;
    g_have_ipl_tid = 1;
    pthread_setname_np(ipl_tid, "pistorm: ipl");
    PS_INFO("[MAIN] IPL thread created successfully\n");
    /* Unconditional, so "is this the build with the fix in it?" is never
     * a question anyone has to spend a boot on. */
    printf("[MAIN] IPL sampling: bus-locked (ps_bus_trylock)\n");
  }

  /* One line per second of interrupt rates. Runs in its own thread so
   * nothing is printed from ipl_task, which spins on cpu3 and must not
   * syscall. Off unless the ipl flag is on (cfg `debug ipl`, the Debug
   * tab, or PISTORM_IPL_STATS). The thread is only ever created here, so
   * turning the flag on later needs a restart - the flag itself is
   * checked once. */
  {
    if (pst_dbg_ipl_stats)
    {
      pthread_t stats_tid;
      if (pthread_create(&stats_tid, NULL, &ipl_stats_task, NULL) != 0)
        printf("[ERROR] Cannot create IPL stats thread\n");
      else
      {
        pthread_setname_np(stats_tid, "pistorm: iplstat");
        pthread_detach(stats_tid);
        printf("[MAIN] IPL stats enabled (1 Hz)\n");
      }
    }
  }
  {
    static const char *pcp;
    pcp = getenv("PISTORM_PC_PROFILE");
    if (pcp && *pcp) {
      pthread_t pcp_tid;
      if (pthread_create(&pcp_tid, NULL, pc_profile_task, (void *)pcp) == 0) {
        pthread_setname_np(pcp_tid, "pistorm: pcprof");
        pthread_detach(pcp_tid);
        printf("[MAIN] guest pc profile every 1 ms -> %s\n", pcp);
      }
    }
  }
#else
  printf("[MAIN] IPL thread disabled; CPU path polls IPL serially\n");
#endif

  if (display_enabled())
  {
    err = pthread_create(&e4k_tid, NULL, &render_frame, NULL);

    if (err != 0)
      printf("[ERROR] Cannot create display thread: [%s]", strerror(err));

    else
    {
      pthread_setname_np (e4k_tid, "pistorm: display");
      PS_INFO("[MAIN] Display thread created successfully\n");

      while (et4000_thread_ready == 0)
        usleep(1000);
      if (et4000_thread_ready < 0)
      {
        /* No HDMI/SDL surface available (e.g. headless Pi): don't abort the
         * whole emulator — carry on without the mirror; the real Atari video
         * output is unaffected. */
        fprintf(stderr, "[WARN] Display/native-HDMI init failed; continuing without screen mirror\n");
      }
    }
  }
  
  if ( FDD_enabled )
  {
#if PISTORM_SERIAL_IRQ
    /* No IPL task in this build to host the tick: keep the VBL thread. */
    err = pthread_create ( &vbl_id, NULL, &fdd_vbl_thread, NULL );

    if ( err != 0 )
      printf ( "[ERROR] Cannot create VBL thread: [%s]", strerror (err) );

    else
    {
      pthread_setname_np ( vbl_id, "pistorm: vbl" );
      PS_INFO ( "[MAIN] VBL thread created successfully\n" );
    }
#else
    /* The 50 Hz FDD tick rides the IPL poll loop on core 3 (see ipl_task);
     * the dedicated VBL thread is gone. */
    PS_INFO ( "[MAIN] FDD VBL tick folded into IPL task (no VBL thread)\n" );
#endif
  }
//FDD_enabled = false;

  /* PISTORM_FOLDCHK=1: one-shot real-vs-model screen RAM comparison,
   * ~15s after boot (desktop idle, screen static). Decides the
   * multiple-Fuji question with data instead of theory:
   *   - real DRAM at v_bas_ad == the natmem model  -> real MMU is sane,
   *     suspect the shifter base registers instead;
   *   - real row at base == real row at base+0x400 (the plain-ST A10
   *     fold) while both differ from the model -> the REAL MMU is still
   *     in 2M muxing over smaller chips: the guest's memcfg write never
   *     reached the chip. */
  {
    extern void *foldchk_thread(void *);
    if (getenv("PISTORM_FOLDCHK")) {
      pthread_t fold_tid;
      if (pthread_create(&fold_tid, NULL, foldchk_thread, NULL) == 0)
        pthread_setname_np(fold_tid, "pistorm: foldchk");
    }
  }

  time(&t); /* get date and time */

  printf("[MAIN] Emulation Running [%s] %s\n",
         (cpu_type == 0 ? "68000" : 
          cpu_type == 1 ? "68010" : 
          cpu_type == 2 ? "68020" : 
          cpu_type == 3 ? "68030" : 
          cpu_type == 4 ? "68040" : 
          "68060"), ctime(&t));

  printf("[MAIN] Press CTRL-C to terminate\n");
  printf("\n");

  /* Host-side _MCH cookie forcing (cfg "machine ..."): retires
   * AUTO\SETMCH.PRG for emulator boots. */
  {
    uint32_t mch;
    extern int emulator_config_machine_kind(void);
    if (emulator_config_machine_set(&mch)) {
      machine_cookie_set(mch);
      /* STE: _VDO and _SND too - TOS 2.06's STE probe fails on the real
       * ST shifter and writes ST values (machine_cookie.c) */
      if (emulator_config_machine_kind() == 1)
        machine_cookie_set_ste_hw();
    }
  }

  /* Initialise JIT CPU core */
  PS_INFO("[MAIN] calling jit_cpu_init cpu_type=%d\n", cpu_type);
  fflush(stderr);
  jit_cpu_set_compatible(config->cpu_compatible ? 1 : 0);
  jit_cpu_set_speed(config->cpu_speed_khz);
  jit_cpu_set_mmu(config->mmu ? 1 : config->mmu_jit ? 2 : 0);

  /* Monitor-detect force lives at the ps_protocol layer (see the note
   * in ps_read_txn): dispatcher-level shims provably missed TOS's
   * boot-time read, so the wire itself is overridden. Must be armed
   * BEFORE the CPU thread starts booting TOS - the deciding read is in
   * the ROM's first dozen instructions. */
  {
    extern volatile int ps_gpip7_force;
    ps_gpip7_force = config->monitor_force;
  }
  /* And when it is NOT forced, seed the debounce from 17 reads rather
   * than letting TOS's single boot-time read set it - see
   * ps_gpip7_seed(). This also prints what the wire says, which is the
   * first thing to look at when a game runs 44% fast. */
  ps_gpip7_seed ();
  /* Likewise the mirror's palette: start from what the chip holds, not
   * from 000s - a guest that only sets some entries (the field-service
   * cartridge) relies on the rest being whatever was there. */
  st_palette_seed_from_chip ();

  /* Probe the board's real DRAM banks and take $FF8001 off the guest.
   * After jit_mem_init (so stram_alias_init has had its go at the
   * register) and before the CPU thread starts, because TOS programs
   * memcfg in its first hundred instructions. */
  pistorm_stram_phys_init ();
  jit_cpu_set_perf_options(config->jit_cache,
                           config->jit_cache_set ? 1 : 0);
  jit_cpu_init (cpu_type,
                config->fpu ? 1 : 0,
                tt_ram_available ? 1 : 0,  /* not config->ttram: may be vetoed for 68000/010 */
                config->addr32 ? 1 : 0,
                config->jit ? 1 : 0); /* cpu_type: 0=68000 1=010 2=020 3=030 4=040 */
  PS_INFO("[MAIN] jit_cpu_init returned\n");
  fflush(stderr);

  /* Start Emulation */
  cpu_emulation_running = 1; /* start the threads running - up until now, they are just waiting/looping  */

  /* Main thread: wait for the CPU thread, sensing the ST's power on the
   * way (gpio/ps_protocol.c: a status sample through the bus lock every
   * 250 ms, "no sample" while the CPU thread holds it). PISTORM_POWER=0
   * turns the run-time sensing off; start-up's wait-for-power stays.
   *
   * And the ST's RESET line (GPIO4, CPLD firmware $256+): a GPLEV0 read
   * every 10 ms, no bus lock. Two consecutive low samples (>= 10 ms low;
   * the CPLD already drops anything under 2 us and our own reset pulses)
   * -> pistorm_st_reset, exits 42. PISTORM_RESET_PIN=0 turns it off. */
  {
    const char *pe = getenv("PISTORM_POWER");
    int sense = !(pe && *pe == '0');
    const char *re = getenv("PISTORM_RESET_PIN");
    int rsense = !(re && *re == '0') && ps_st_reset_pin() >= 0;
    /* PISTORM_RESET_PIN=2: log every change of the ST's RESET line as
     * the CPLD sees it (status bit 13, raw M68K_RESET_n, read with the
     * power sample every 250 ms) and of GPIO4 (the CPLD's filtered
     * PI_RESET, every 10 ms) - which of the two a press does not reach */
    int rtrace = re && *re == '2';
    int last_raw = -1, last_pin = -1;
    unsigned tick = 0, rlow = 0;
    /* The ST's RESET line also as the CPLD reads it: status bit 13, raw
     * M68K_RESET_n, in every power sample (250 ms). On the Pi 5 GPIO4
     * stays high through a press (27 Dec 2026, pinctrl, every profile),
     * so the button did nothing; the status word is read through the
     * bus protocol that works on both Pis. Two fresh samples low in a row
     * (>= 250 ms) is the button: our own RESET pulse is 15 us. Needs the
     * power sensing (PISTORM_POWER=0 turns both off); PISTORM_RESET_PIN=0
     * turns this off with GPIO4. */
    int ssense = sense && !(re && *re == '0');
    uint32_t last_samples = 0;
    unsigned slow = 0;

    printf("[MAIN] ST reset button sensing: %s\n",
           rsense ? "on (GPIO4)" :
           ps_st_reset_pin() < 0 ? "off (CPLD firmware has no RESET pin - needs 1.0b)"
                                 : "off (PISTORM_RESET_PIN=0)");

    while (pthread_tryjoin_np(cpu_tid, NULL) == EBUSY) {
      usleep(10000);
      if (rtrace) {
        int pin = ps_st_reset_pin();
        if (pin != last_pin) {
          fprintf(stderr, "[RESET] trace: GPIO4 (CPLD PI_RESET) %s\n",
                  pin == 1 ? "LOW - reset seen" : pin == 0 ? "high" : "not available");
          last_pin = pin;
        }
        if (ps_last_status) {
          int raw = (int)((ps_last_status >> 21) & 1);
          if (raw != last_raw) {
            fprintf(stderr, "[RESET] trace: ST RESET line at the CPLD (status bit 13) %s "
                    "(status $%04X)\n", raw ? "high" : "LOW",
                    (unsigned)((ps_last_status >> 8) & 0xFFFF));
            last_raw = raw;
          }
        }
      }
      if (ssense && cpu_emulation_running && ps_status_samples != last_samples) {
        last_samples = ps_status_samples;
        slow = ((ps_last_status >> 21) & 1) ? 0 : slow + 1;
        if (slow >= 2)
          pistorm_st_reset();           /* exits 42 */
      }
      if (rsense && cpu_emulation_running) {
        rlow = ps_st_reset_pin() == 1 ? rlow + 1 : 0;
        if (rlow >= 2)
          pistorm_st_reset();           /* exits 42 */
      }
      if (++tick % 25 == 0 &&
          sense && cpu_emulation_running && ps_power_poll() > 0)
        pistorm_power_lost();           /* exits 42 */
    }
  }

  printf("[MAIN] Emulation Ended\n");
  platform_network_shutdown();
  kbd_usb_shutdown();

  return 0;
}

/*
 * CPU RESET instruction has been called
 * NOTE this instruction toggles the hardware RESET signal. It DOES NOT reset the CPU,
 * nor should it touch the HALT signal
 */
void cpu_pulse_reset(void)
{
  pulse_reset_inprogress = 1;

  /* Log the guest's state AT the RESET instruction. Software that
   * switches worlds (Spectre GCR drops into Macintosh mode this way)
   * issues RESET to clear the peripherals and then continues executing
   * - the CPU, its registers and RAM must survive untouched. This is
   * the last known-good instant before that switch, so record where the
   * guest was: everything we had previously captured was aftermath.
   * PISTORM_RESET_DEBUG=1 also dumps the registers. */
  pistorm_reset_state_dump();     /* newcpu.cpp - see note above */

  ide_boot_hide_on_reset();  /* one-shot floppy boot: arm -> hide -> back */

  ps_pulse_reset();
  mfp_hub_reset();   /* stale virtual pending/in-service dies with the reset */
  if (DMA_Sound_enabled)
    dmasnd_capture_reset();
  ym2149_reset();
  st_blitter_reset();
  psvidel_reset();   /* the Videl disarms: the ST shifter is back on HDMI */
  falcon_reset();    /* DSP held in reset, sound DMA stopped */
  falcon_tos_arm(0); /* ...unless Falcon TOS owns the machine (warm) */

  pulse_reset_inprogress = 0;
}

/* Full cold-boot of the Atari.
 * call ONLY from the host key handler / main thread — never a signal
 * handler and never the JIT hot loop. */
void atari_hard_reset(void)
{
  extern void m68k_reset(void);    /* newcpu.cpp:3789 */
  extern void jit_cpu_reset(void); /* invalidate JIT translations */

  pulse_reset_inprogress = 1;

  ps_reset_state_machine(); /* resync CPLD bus engine, clear any wedged S-state */
  ps_pulse_reset();         /* pulse Atari RESET: MFP / GLUE / DMA / FDC / PSG */
  if (DMA_Sound_enabled)
    dmasnd_capture_reset();
  ym2149_reset();
  st_blitter_reset();
  psvidel_reset();
  falcon_reset();
  falcon_tos_arm(1); /* hard reset: Falcon TOS boots cold */
  pistorm_net_reset();

  jit_cpu_reset(); /* drop stale translations before re-fetch */
  m68k_reset();    /* reload SSP from (0), PC from (4) */

  pulse_reset_inprogress = 0;
}

inline void cpu_set_fc(unsigned int _fc)
{
  fc = _fc;
}

/*
 * emulator_mem_dispatch.c — Optimized memory access functions
 *
 * Drop-in replacement for the m68k_read/write_memory_N() functions and
 * platform_read_check / platform_write_check in emulator.c.
 *
 * Uses mem_dispatch page-table for O(1) device routing instead of
 * sequential if-chains.
 *
 * Integration into emulator.c:
 *   1. Add  #include "gpio/mem_dispatch.h"  at the top
 *   2. Call  mem_dispatch_init(cfg)  after setup_platform_atari() in cpu_task()
 *   3. Either:
 *      a) Replace the m68k_read/write_memory functions with these, or
 *      b) Wrap the old functions with:
 *         #ifdef USE_MEM_DISPATCH
 *           #include "emulator_mem_dispatch.c"
 *         #else
 *           ... old code ...
 *         #endif
 *
 * Performance improvement:
 *   Before: ~40-60ns dispatch overhead per memory access
 *   After:  ~3-5ns dispatch overhead (single array lookup)
 *   Net:    ~10-15% emulation speedup at ~2-3M accesses/sec
 *
 * April 2026
 */

#ifdef __cplusplus
extern "C"
{
#endif

  extern uint8_t et4000_io_read8(ET4000State *, uint32_t);
  extern uint16_t et4000_io_read16(ET4000State *, uint32_t);
  extern int et4000_io_write8(ET4000State *, uint32_t, uint8_t);
  extern int et4000_io_write16(ET4000State *, uint32_t, uint16_t);
  extern int et4000_io_write32(ET4000State *, uint32_t, uint32_t);
  extern uint8_t et4000_vram_read8(ET4000State *, uint32_t);
  extern uint16_t et4000_vram_read16(ET4000State *, uint32_t);
  extern uint32_t et4000_vram_read32(ET4000State *, uint32_t);
  extern void et4000_vram_write8(ET4000State *, uint32_t, uint8_t);
  extern void et4000_vram_write16(ET4000State *, uint32_t, uint16_t);
  extern void et4000_vram_write32(ET4000State *, uint32_t, uint32_t);
#ifdef __cplusplus
}
#endif

//#define RTG
#define NOT_OBSOLETE 0
#if NOT_OBSOLETE
extern bool IDE_enabled;
bool RAM_CACHE_enabled = false;//true;
#define STRAM_MAX_ADDR 0x00400000
//volatile uint8_t rom_vector[8];
//volatile uint8_t *st_ram_cache;
#endif
/*
 * ================================================================
 * RTG write snoop
 *
 * RTG is NOT a full interceptor — it observes writes to system variables
 * and palette registers, then lets the write pass through to the bus.
 * This must be called BEFORE the dispatch table for pages 0x00 and 0xFF.
 * ================================================================
 */
#ifdef RTG

#define OP_TYPE_BYTE 1
#define OP_TYPE_WORD 2
#define OP_TYPE_LONGWORD 4
#define SYS_VARS 0x420
#define SYS_VARS_TOP 0x5b4
#define PALETTE_REGS 0xFF8240 // through to 0xFF825F = 16 words

uint8_t RTG_PALETTE_REG[0x20];
uint8_t RTG_enabled = 1;

/* ST Shifter palette cache: $FF8240..$FF825E, 16 big-endian words. */
volatile uint16_t st_palette[16];
extern "C" void st_palette_log(unsigned idx, uint16_t val);  /* et4000.c */

static inline void rtg_write_snoop(uint8_t type, uint32_t addr, uint32_t val)
{
  if (__builtin_expect(!RTG_enabled, 1))
    return;

  /* System variables 0x420-0x5B4 */
  if (addr >= SYS_VARS && addr < SYS_VARS_TOP)
  {
    if (addr == 0x448)
      rtg.PAL = val;
    else if (addr == 0x44c)
    {
      if (rtg.shift_mode != val)
      {
        rtg.shift_mode = val;
        rtg.res_changed = 1;
      }
    }
    else if (addr == 0x44e)
      rtg.vram_base = val;
  }

  if (addr == 0xFFFF820C)
    rtg.vram_base = val;

  /* Palette registers 0xFF8240-0xFF825F */
  if ((addr & 0x00FFFFFF) >= PALETTE_REGS &&
      (addr & 0x00FFFFFF) < (PALETTE_REGS + 0x20))
  {
    if (type == OP_TYPE_WORD)
      RTG_PALETTE_REG[((addr & 0x00FFFFFF) - PALETTE_REGS) >> 1] = val; // toRGB565((uint16_t)val);
    else if (type == OP_TYPE_LONGWORD)
    {
      RTG_PALETTE_REG[((addr & 0x00FFFFFF) - PALETTE_REGS) >> 1] = val;       // toRGB565((uint16_t)(val >> 16));
      RTG_PALETTE_REG[(((addr & 0x00FFFFFF) - PALETTE_REGS) >> 1) + 1] = val; // toRGB565((uint16_t)(val));
    }
  }

  /* VRAM snoop (pass-through, does NOT intercept) */
  // if (addr >= (uint32_t)rtg_s.vram_base &&
  //     addr < ((uint32_t)rtg_s.vram_base + 0x8000)) {
  //   if (type == OP_TYPE_BYTE)
  //     et4000_vram_write8  (g_et4000, addr, (uint8_t)val);
  //   else if (type == OP_TYPE_WORD)
  //     et4000_vram_write16 (g_et4000, addr, (uint16_t)val);
  //   else
  //     et4000_vram_write32 (g_et4000, addr, val);
  // }
}
#endif

/* ST Shifter palette cache: $FF8240..$FF825E, 16 big-endian words. */
#ifndef RTG
volatile uint16_t st_palette[16];
extern "C" void st_palette_log(unsigned idx, uint16_t val);  /* et4000.c */
#endif

/* --- Logging & Sniffing Logic --- */
/*
void log_dma_event(void) {
    uint16_t status = ps_read_16(ADDR_DMA_STATUS);
    uint16_t count  = ps_read_16(ADDR_DMA_DATA);

    printf("\n[DMA INTERRUPT DETECTED]\n");
    printf("  Status (0xFF8606): 0x%04X\n", status);
    printf("  Sector Count:      %u\n", count);

    if (status & 0x01) printf("  >> [!] ERROR: DMA Bus/Device Error\n");
    if (status & 0x02) printf("  >> [OK] SUCCESS: Sector count is zero\n");
    if (status & 0x04) printf("  >> [i] DRQ: Data Request is Active\n");
    printf("--------------------------\n");
}
*/


/* DMA Snooping Flag: Set true when physical FDC/ACSI is actively updating ST-RAM */
// static std::atomic<bool> physical_dma_active(false);

/* --- Helper to notify emulator when EmuTOS toggles DMA controller registers --- */
// inline void set_dma_transfer_state(bool active) {
//     physical_dma_active.store(active, std::memory_order_relaxed);
// }

static inline uint32_t check_ff_st(uint32_t add)
{
  if ((add & 0xFF000000) == 0xFF000000)
    add &= 0x00FFFFFF;

  return add;
}

/* In "shifter ste" mode the mirror acts as the STE shifter the ST host
 * lacks. A hi/mid base write clears ONLY the base low byte, as the STE
 * shifter itself does - that alone is the stale-value guard for an OS
 * that believes the machine is an ST: EmuTOS's boot probe leaves a test
 * value in $FF820D that would otherwise skew the desktop forever.
 * Line width ($FF820F) and fine scroll ($FF8265) survive base writes on
 * the STE, and must here: FastBobs writes $FF820F=$30 (a 256-byte line)
 * ONCE, then hi/mid every VBL to flip buffers - clearing all three per
 * base write threw the line width away every frame and the HDMI copy
 * showed the 256-byte screen at 160 bytes per line (bobs in stripes).
 * The extras a finished program leaves set are dropped at its Pterm
 * (pistorm_ste_extras_reset below) instead. */
static inline void st_video_ste_base_written(void)
{
  rtg.low = 0;
}

static inline void st_video_ste_extras_clear(void)
{
  rtg.low = 0;
  rtg.linewidth = 0;
  rtg.hscroll = 0;
}


/* PISTORM_VID_DEBUG=1: trace every shifter-register write the guest
 * makes (base hi/mid, STE low/linewidth/hscroll, shift mode) so screen
 * programming sequences are measured, not assumed. Low-rate registers:
 * at most a few hundred lines/second during a demo. */
static inline int vid_dbg(void)
{
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("PISTORM_VID_DEBUG");
    v = (e && *e == '1') ? 1 : 0;
  }
  return v;
}

static inline void vid_dbg_w(uint32_t a, uint32_t value)
{
  if (vid_dbg())
    fprintf(stderr, "[vid] W %06X=%02X\n", a, value & 0xFF);
}

/* cpu/newcpu.cpp's GEMDOS hook: a program has ended (Pterm0/Pterm) */
extern "C" void pistorm_ste_extras_reset(void)
{
  if (vid_dbg() && (rtg.low || rtg.linewidth || rtg.hscroll))
    fprintf(stderr, "[vid] Pterm: STE extras reset (low %02X linewidth %02X hscroll %X)\n",
            rtg.low, rtg.linewidth, rtg.hscroll);
  st_video_ste_extras_clear();
}

static inline void st_video_snoop8(uint32_t address, uint8_t value)
{
  uint32_t a = address & 0x00FFFFFFu;

  if (a == 0x00FF8201) {
    rtg.high = value;
    st_video_ste_base_written();
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF8203) {
    rtg.mid = value;
    st_video_ste_base_written();
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF820D) {
    rtg.low = value;
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF820F) {
    rtg.linewidth = value;         /* STE: extra words per scanline */
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF8265) {
    rtg.hscroll = value & 0x0F;    /* STE: fine horizontal scroll */
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF8260) {
    rtg.shift_mode = value;
    rtg.hw_rez = value;              /* hardware truth for the renderer */
    pistorm_rez_sync_trace(a, (uint8_t)value);  /* legacy path was invisible */
    vid_dbg_w(a, value);
  }
  else if (a >= 0x00FF8240 && a < 0x00FF8260) {
    /* a byte of a palette entry (see pistorm_natmem.cpp) */
    unsigned i = (a - 0x00FF8240) >> 1;
    uint16_t w = st_palette[i];
    w = (a & 1) ? (uint16_t)((w & 0xFF00u) | value)
                : (uint16_t)((w & 0x00FFu) | ((uint16_t)value << 8));
    st_palette[i] = w;
  }
}

static inline void st_video_snoop16(uint32_t address, uint16_t value)
{
  uint32_t a = address & 0x00FFFFFFu;

  if (a == 0x00FF8200) {
    rtg.high = (uint8_t)value;
    st_video_ste_base_written();
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF8202) {
    rtg.mid = (uint8_t)value;
    st_video_ste_base_written();
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF820C) {
    rtg.low = (uint8_t)value;
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF820E) {
    rtg.linewidth = (uint8_t)value;
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF8264) {
    rtg.hscroll = (uint8_t)(value & 0x0F);
    vid_dbg_w(a, value);
  }
  else if (a == 0x00FF8260) {
    rtg.shift_mode = (uint8_t)(value >> 8);
    rtg.hw_rez = (uint8_t)(value >> 8);  /* hardware truth for the renderer */
    pistorm_rez_sync_trace(a, (uint8_t)(value >> 8));
  }
  else if (a >= 0x00FF8240 && a < 0x00FF8260) {
    st_palette[(a - 0x00FF8240) >> 1] = value;
    st_palette_log((a - 0x00FF8240) >> 1, value);
    rt_palette((a - 0x00FF8240) >> 1, value);
  }
}

static inline void st_video_snoop32(uint32_t address, uint32_t value)
{
  uint32_t a = address & 0x00FFFFFFu;

  if (a == 0x00FF8200) {
    rtg.high = (uint8_t)(value >> 16);
    rtg.mid = (uint8_t)value;
    st_video_ste_base_written();
    vid_dbg_w(a, value >> 16);
    vid_dbg_w(a + 2, value);
  } else if (a == 0x00FF820C) {
    rtg.low = (uint8_t)(value >> 16);
    rtg.linewidth = (uint8_t)value;
    vid_dbg_w(a, value >> 16);
    vid_dbg_w(a + 2, value);
  } else if (a >= 0x00FF8240 && a < 0x00FF8260) {
    unsigned i = (a - 0x00FF8240) >> 1;
    st_palette[i] = (uint16_t)(value >> 16);
    st_palette_log(i, (uint16_t)(value >> 16));
    rt_palette(i, (uint16_t)(value >> 16));
    if (i + 1 < 16) {
      st_palette[i + 1] = (uint16_t)value;
      st_palette_log(i + 1, (uint16_t)value);
      rt_palette(i + 1, (uint16_t)value);
    }
  }
}

/* musashi hooks follow */
/* musashi should no longer be used - jit needs address banks for performance */
#if (0)
/* FDD */
//extern "C" {
//extern "C" uint32_t  fdd_io_read  (uint32_t addr, int size);
extern  void      fdd_io_write (uint32_t addr, uint32_t val, int size);
extern  bool      fdd_owns_address (uint32_t addr);
/* fdd_route_address / acsi_* come from atari_fdd.h / acsi.h up top */
extern "C" int  dma_snoop_active (void);
extern "C" int  dma_snoop_owns   (uint32_t addr);
extern "C" void dma_snoop_write  (uint32_t addr, uint32_t val, int size);
extern "C" void dma_snoop_read   (uint32_t addr, uint32_t val, int size);
//}
//extern volatile uint8_t psg_latch;
//extern void psg_intercept_write(uint32_t, uint8_t);
//extern volatile int fdc_interrupt_pending;
//volatile uint8_t g_gpip;


/* --- Musashi READ Callbacks --- */
extern "C"
{

  unsigned int m68k_read_memory_8(unsigned int address)
  {
    /*
     * main r/w io for emulation - JIT Enigine uses these too
     * seperate 32bit transfers and 24bit transfers
     * Note: g_buserr is cleared at the top of each r/w to avoid any malingerers
	    */
	    g_buserr = 0;

	    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size), 1))
	      return natmem_offset[address];

#if (NOT_OBSOLETE)
    // if (address < et4kaddresses [ET4K_driver].vram_base && address >= et4kaddresses [ET4K_driver].vram_top)
    //   printf ("rd8: address 0x%X\n", address);

    // if (address == 0xD012EE)
    //   printf ("rd8: bad address 0x%X\n", address);

    // if ( ET4K_enabled && rtg.vram_base ) {
    //   if (address >= rtg.vram_base && address < rtg.vram_base + 0x8000) {
    //    uint32_t off = et4kaddresses [ET4K_driver].vram_base + (address - rtg.vram_base);
    //    printf ("native vram rd8 0x%X\n", off);
    //   // et4000_vram_write32 (g_et4000, off, value);
    //  }
    //}
#if (1)
    //if (__builtin_expect(address < 0x8, 0))
    //  return rom_vector[address];

    // if (__builtin_expect (RAM_CACHE_enabled && (address > 7) && (address < STRAM_MAX_ADDR), 1))
    if (__builtin_expect(RAM_CACHE_enabled && (address < STRAM_MAX_ADDR), 1))
      // return ps_read_8(address);
      return st_ram_cache[address];

    if (__builtin_expect(address >= ROM_START && address < ROM_END, 1))
      return natmem_offset[address];

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size), 1))
      return natmem_offset[address];

    if (IDE_enabled && !IDE_boot_hidden)
    {
      uint32_t add = address & 0x00FFFFFF;
      if (add >= IDEBASEADDR && add < IDETOPADDR)
        return readIDEB(add);
    }

    if (et4k_enabled())
    {
      if (in_et4k_vram(address))
        return et4000_vram_read8(g_et4000, address);

      else if (address >= et4kaddresses[et4k_driver()].io_base && address < et4kaddresses[et4k_driver()].io_top)
        return et4000_io_read8(g_et4000, address);
    }
#endif
#endif
    /* 24bit address space */
    // address &= 0x00FFFFFF;
    address = check_ff_st(address);

    if (address & 0xFF000000)
      return 0;

    if (blitter_disabled_addr(address))
      return 0xFF;

    {   /* $FF8001: give the guest back the value IT wrote */
      unsigned int mc;
      if (pistorm_stram_memcfg_read_shim(address, 1, &mc))
        return mc;
    }

    /* host-emulated STE DMA sound: serve reads from the register shadow
       (the range bus-errors on the real ST bus - hardware is host-side) */
    if (DMA_Sound_enabled && dmasnd_owns(address))
      return dmasnd_reg_read8(address);

    /* FDD / emulated ACSI */
    if (fdd_dma_routed()) {
      if (address == MFP_GPIP) {
        cpu_data_fc();
        return pistorm_mfp_gpip_shim (ps_read_8 (address));
      }

      if (fdd_route_address (address))
        return fdd_io_read (address, 1);
	    }
    /* Real bus-master DMA (no "fdd" line): snoop the registers on their way
     * past so the transfer window is known, and sync the mirror when it
     * completes. See dma_snoop.h - without this the guest cannot see what a
     * real DMA controller wrote, because ST-RAM reads come from the mirror. */
    else if (dma_snoop_active () && dma_snoop_owns (address))
    {
      cpu_data_fc();
      uint8_t v = ps_read_8 (address);
      dma_snoop_read (address, v, 1);
      return v;
    }

    /* USB/Bluetooth keyboard injection shadows */
    if (KBD_USB_enabled) {
      if (address == MFP_GPIP) {
        cpu_data_fc();
        return pistorm_mfp_gpip_shim (ps_read_8 (address));
      }
      if (address == 0x00FFFC00) {
        cpu_data_fc();
        return kbd_usb_acia_status_shim (ps_read_8 (address));
      }
      if (address == 0x00FFFC02) {
        cpu_data_fc();
        return kbd_usb_acia_data_shim ();
      }
    }
    /* Native mouse threshold without USB injection. Only the ACIA data
     * register is touched, and exactly once - reading it clears RDRF, so
     * the filter is handed the byte rather than reading it again. */
    else if (address == 0x00FFFC02 &&
             (kbd_native_mouse_enabled () || kbd_ikbd_divert_active ())) {
      cpu_data_fc();
      /* hotkeys see only FRESH bytes - status (RDRF) sampled first, a
       * status read clears nothing; same as natmem's kbd_acia_data_read */
      int fresh = (kbd_hotkeys_on () || ikbd_clock_on () ||
                   kbd_mouse_debounce_on ()) &&
                  (ps_read_8 (0x00FFFC00) & 0x01);
      uint8_t v = ikbd_clock_rx (ps_read_8 (address), fresh);
      if (kbd_hotkeys_on ())
        kbd_hotkey_ikbd_byte (v, fresh);
      return kbd_native_rx_filter (v, fresh);
    }

    /* STE enhanced joypad ports ("usb gamepad"): merge the pads into what
     * the real chip returned; a plain ST bus-errors first, nothing merged */
    if (JOY_USB_enabled && joy_usb_ste_addr(address)) {
      cpu_data_fc();
      unsigned int jv = ps_read_8(address);
      if (!g_buserr)
        jv = joy_usb_ste_read(address, 1, jv);
      return jv;
    }

	    cpu_data_fc();
	    return ps_read_8(address);
  }

	  unsigned int m68k_read_memory_16(unsigned int address)
	  {
	    g_buserr = 0;

	    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size - 2), 1))
	      return __builtin_bswap16(*(uint16_t *)&natmem_offset[address]);

#if (NOT_OBSOLETE)
    // if (address < et4kaddresses [ET4K_driver].vram_base && address >= et4kaddresses [ET4K_driver].vram_top - 2)
    //   printf ("rd16: address 0x%X\n", address);

    // if (address == 0xD012EE) {
    //   printf ("rd16: bad address 0x%X\n", address);
    //   return 0;
    // }

    // if ( ET4K_enabled && rtg.vram_base ) {
    //   if (address >= rtg.vram_base && address < rtg.vram_base + 0x8000) {
    //    uint32_t off = et4kaddresses [ET4K_driver].vram_base + (address - rtg.vram_base);
    //    printf ("native vram rd16 0x%X\n", off);
    //   // et4000_vram_write32 (g_et4000, off, value);
    //  }
    //}
#if (1)
   // if (__builtin_expect(address < 0x8, 0))
   //   return __builtin_bswap16(*(uint16_t *)&rom_vector[address]);

    // if (__builtin_expect(RAM_CACHE_enabled && (address > 7) && (address < STRAM_MAX_ADDR), 1))
    if (__builtin_expect(RAM_CACHE_enabled && (address < STRAM_MAX_ADDR - 2), 1))
      return __builtin_bswap16(*(uint16_t *)&st_ram_cache[address]);

    if (__builtin_expect(address >= ROM_START && address < ROM_END, 1))
      return __builtin_bswap16(*(uint16_t *)&natmem_offset[address]);

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size - 2), 1))
      return __builtin_bswap16(*(uint16_t *)&natmem_offset[address]);

    if (IDE_enabled && !IDE_boot_hidden)
    {
      uint32_t add = address & 0x00FFFFFF;
      if (add >= IDEBASEADDR && add < IDETOPADDR)
      {
        return readIDE(add);
      }
    }

    if (et4k_enabled())
    {
      if (in_et4k_vram(address))
        return et4000_vram_read16(g_et4000, address);

      else if (address >= et4kaddresses[et4k_driver()].io_base && address < et4kaddresses[et4k_driver()].io_top - 2)
        return et4000_io_read16(g_et4000, address);
    }
#endif
#endif

    /* 24bit address space */
    // address &= 0x00FFFFFF;
    address = check_ff_st(address);

    if (address & 0xFF000000)
      return 0;

    if (blitter_disabled_addr(address))
      return 0xFFFF;

    /* host-emulated STE DMA sound: serve reads from the register shadow */
    if (DMA_Sound_enabled && dmasnd_owns(address))
      return dmasnd_reg_read16(address);

    /* FDD / emulated ACSI */
    if (fdd_dma_routed())
    {
      if (address == MFP_GPIP) {
        cpu_data_fc();
        return pistorm_mfp_gpip_shim ((uint8_t)ps_read_16 (address));
      }

      if (fdd_route_address (address))
          return fdd_io_read (address, 2);
    }

    /* USB/Bluetooth keyboard injection shadows (register on high byte) */
    if (KBD_USB_enabled) {
      if (address == MFP_GPIP) {
        cpu_data_fc();
        return pistorm_mfp_gpip_shim ((uint8_t)ps_read_16 (address));
      }
      if (address == 0x00FFFC00) {
        cpu_data_fc();
        uint16_t v = ps_read_16 (address);
        return (uint16_t)((kbd_usb_acia_status_shim ((uint8_t)(v >> 8)) << 8) | (v & 0xFF));
      }
      if (address == 0x00FFFC02) {
        cpu_data_fc();
        return (uint16_t)((kbd_usb_acia_data_shim () << 8) | 0xFF);
      }
    }
    else if (address == 0x00FFFC02 &&
             (kbd_native_mouse_enabled () || kbd_ikbd_divert_active ())) {
      cpu_data_fc();
      int fresh = (kbd_hotkeys_on () || ikbd_clock_on () ||
                   kbd_mouse_debounce_on ()) &&
                  (ps_read_8 (0x00FFFC00) & 0x01);
      uint8_t v = ikbd_clock_rx (ps_read_8 (address), fresh);
      if (kbd_hotkeys_on ())
        kbd_hotkey_ikbd_byte (v, fresh);
      return (uint16_t)((kbd_native_rx_filter (v, fresh) << 8) | 0xFF);
    }

    /* STE enhanced joypad ports ("usb gamepad"): merge the pads into what
     * the real chip returned; a plain ST bus-errors first, nothing merged */
    if (JOY_USB_enabled && joy_usb_ste_addr(address)) {
      cpu_data_fc();
      unsigned int jv = ps_read_16(address);
      if (!g_buserr)
        jv = joy_usb_ste_read(address, 2, jv);
      return jv;
    }

	    cpu_data_fc();
	    return ps_read_16(address);
  }

	  unsigned int m68k_read_memory_32(unsigned int address)
	  {
	    g_buserr = 0;

	    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size - 4), 1))
	      return __builtin_bswap32(*(uint32_t *)&natmem_offset[address]);

#if (NOT_OBSOLETE)
    // if (address < et4kaddresses [ET4K_driver].vram_base && address >= et4kaddresses [ET4K_driver].vram_top - 4)
    //   printf ("rd32: address 0x%X\n", address);

    // if (address == 0xD012EE)
    //   printf ("rd32: bad address 0x%X\n", address);

    // if ( ET4K_enabled && rtg.vram_base ) {
    //   if (address >= rtg.vram_base && address < rtg.vram_base + 0x8000) {
    //     uint32_t off = et4kaddresses [ET4K_driver].vram_base + (address - rtg.vram_base);
    //    printf ("native vram rd32 0x%X\n", off);
    //   // et4000_vram_write32 (g_et4000, off, value);
    //  }
    //}
#if (1)
    //if (__builtin_expect(address < 0x8, 0))
    //  return __builtin_bswap32(*(uint32_t *)&rom_vector[address]);

    // if (__builtin_expect(RAM_CACHE_enabled && (address > 7) && (address < STRAM_MAX_ADDR), 1))
    if (__builtin_expect(RAM_CACHE_enabled && (address < STRAM_MAX_ADDR - 4), 1))
      // return ps_read_32(address);
      return __builtin_bswap32(*(uint32_t *)&st_ram_cache[address]);

    if (__builtin_expect(address >= ROM_START && address < ROM_END, 1))
      return __builtin_bswap32(*(uint32_t *)&natmem_offset[address]);

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size - 4), 1))
      return __builtin_bswap32(*(uint32_t *)&natmem_offset[address]);

    if (IDE_enabled && !IDE_boot_hidden)
    {
      uint32_t add = address & 0x00FFFFFF;
      if (add >= IDEBASEADDR && add < IDETOPADDR)
      {
        return readIDEL(add);
      }
    }

    if (et4k_enabled())
    {
      if (in_et4k_vram(address))
        return et4000_vram_read32(g_et4000, address);

      /* xVDI reads this address to see if card is present */
      else if (address >= et4kaddresses[et4k_driver()].io_base && address < et4kaddresses[et4k_driver()].io_top - 4)
        return 0x00000000;
    }
#endif
#endif

    /* 24bit address space */
    // address &= 0x00FFFFFF;
    address = check_ff_st(address);

    if (address & 0xFF000000)
      return 0;

    if (blitter_disabled_addr(address))
      return 0xFFFFFFFF;

    /* host-emulated STE DMA sound: serve reads from the register shadow */
    if (DMA_Sound_enabled && dmasnd_owns(address))
      return dmasnd_reg_read32(address);

     /* FDD / emulated ACSI */
    if (fdd_dma_routed())
    {
      if (fdd_route_address (address))
          return fdd_io_read (address, 4);
    }

    /* STE enhanced joypad ports ("usb gamepad"): merge the pads into what
     * the real chip returned; a plain ST bus-errors first, nothing merged */
    if (JOY_USB_enabled && joy_usb_ste_addr(address)) {
      cpu_data_fc();
      unsigned int jv = ps_read_32(address);
      if (!g_buserr)
        jv = joy_usb_ste_read(address, 4, jv);
      return jv;
    }

    cpu_data_fc();
    return ps_read_32(address);
  }

  /* --- Musashi WRITE Callbacks --- */

  void m68k_write_memory_8(unsigned int address, unsigned int value)
  {
    g_buserr = 0;

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size), 1))
    {
      natmem_offset[address] = value;
      return;
    }

    st_video_snoop8(address, (uint8_t)value);

    /* PSG shadow for the HDMI sink. The natmem dispatcher snoops this
     * (HW_PAGE_PSG); this legacy path did not, so any PSG write routed
     * here reached the real chip but never the emulated one - native
     * audio perfect, HDMI audio missing writes. */
    /* Unconditional: the snoop tests g_on itself, and it must see the
     * SELECT writes even with the emulated chip off so
     * ym2149_selected_reg() stays true (stbox_realfdc restores through
     * it). See ym2149_snoop8(). */
    ym2149_snoop8(address, (uint8_t)value);

    if (DMA_Sound_enabled && dmasnd_owns(address))
    {
      dmasnd_snoop8 (address, (uint8_t)value); /* host owns the STE sound regs */
      return;                                  /* don't BERR the real ST bus */
    }

#if (NOT_OBSOLETE)
    if (__builtin_expect(RAM_CACHE_enabled && (address < STRAM_MAX_ADDR), 1))
    {

      st_ram_cache[address] = value;
      /* Immediately sync to physical motherboard so MFP/PSG/Video chips stay current */
      cpu_data_fc();
      ps_write_8(address, value);
      return;
    }

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size), 1))
    {
      natmem_offset[address] = value; // max 16 MB
      return;
    }

    if (IDE_enabled && !IDE_boot_hidden)
    {
      uint32_t add = address & 0x00FFFFFF;
      if (add >= IDEBASEADDR && add < IDETOPADDR)
      {
        writeIDEB(add, value);
        return;
      }
    }

    if (et4k_enabled())
    {
      if (address >= 0x00D00300 && address < 0x00D00400)
        printf("emulator ET4000 0x%X\n", address);
      if (in_et4k_vram(address))
      {
        et4000_vram_write8(g_et4000, address, (uint8_t)value);
        return;
      }

      else if (address >= et4kaddresses[et4k_driver()].io_base && address < et4kaddresses[et4k_driver()].io_top)
      {
        et4000_io_write8(g_et4000, address, (uint8_t)value);
        return;
      }
    }
#endif

    /* 24bit address space */
    // address &= 0x00FFFFFF;
    address = check_ff_st(address);

    if (address & 0xFF000000)
      return;

    if (blitter_disabled_addr(address))
      return;

    /* FDD */
    if (fdd_dma_routed())
    {
      if (fdd_route_address (address)) {
          fdd_io_write (address, value, 1);
          return;
      }
    }
    else if (dma_snoop_active () && dma_snoop_owns (address))
    {
      cpu_data_fc();
      ps_write_8 (address, (uint8_t)value);
      dma_snoop_write (address, value, 1);
      return;
    }

    cpu_data_fc();
    /* keep the ST-RAM alias model in sync with guest memcfg writes -
     * this legacy path is the one that runs for IO when the JIT is off,
     * and it forwarded $FF8001 to the real chip while the natmem model
     * kept its boot value (1MB Mega ST field case) */
    pistorm_stram_memcfg_snoop(address, value, 1);
    value = pistorm_stram_memcfg_bus_value(address, value, 1);
    mfp_note_eoi_write(address, value, false);
    mfp_hub_write_snoop (address, value, 0);  /* one shadow for all virtual channels */
    if (KBD_USB_enabled)
    {
      if (address == 0x00FFFC00)
      {
        kbd_usb_ctrl_snoop ((uint8_t)value);
        value = kbd_usb_ctrl_filter ((uint8_t)value);
      }
      else if (address == 0x00FFFC02)
        kbd_usb_tx_snoop ((uint8_t)value);
    }
    else if (address == 0x00FFFC02 && kbd_native_tx_wanted ())
      kbd_native_tx_snoop ((uint8_t)value);
    if (JOY_USB_enabled && joy_usb_ste_addr(address))
      joy_usb_ste_write(address, 1, value);   /* STE joypad column select */
    ps_write_8 (address, (uint8_t)value);
    if (address == 0x00FFFC00)
      ps_acia_kbd_cr_note ((uint8_t)value);   /* for the keyboard IRQ re-edge */
    ps_mfp_ierb_written (address, value, 1);
  }

#if (0)
  /* Coherent ST-RAM writer for non-CPU bus masters (FDC/IDE DMA).
   * DMA bypasses the CPU snoop-on-write in m68k_write_memory_8, so mirror
   * the bytes into st_ram_cache here to keep the cache coherent. */
  void stram_dma_write(uint32_t addr, const uint8_t *buf, unsigned int count)
  {
    if (RAM_CACHE_enabled && addr < STRAM_MAX_ADDR)
    {
      unsigned int n = count;
      if (addr + n > STRAM_MAX_ADDR)
        n = STRAM_MAX_ADDR - addr; /* clamp to cache size */

      memcpy(st_ram_cache + addr, buf, n);
    }
    for (unsigned int i = 0; i < count; i++)
      ps_write_8(addr + i, buf[i]);
  }
#endif

  void m68k_write_memory_16 (unsigned int address, unsigned int value)
  {
    g_buserr = 0;

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size - 2), 1))
    {
      uint16_t *ptr = (uint16_t *)(&natmem_offset[address]);
      *ptr = __builtin_bswap16(value);
      return;
    }

    st_video_snoop16(address, (uint16_t)value);

    ym2149_snoop16(address, (uint16_t)value);    /* see the 8-bit path */

    if (DMA_Sound_enabled && dmasnd_owns(address))
    {
      dmasnd_snoop16 (address, (uint16_t)value); /* host owns the STE sound regs */
      return;
    }

#if (NOT_OBSOLETE)
    // if ( ET4K_enabled && rtg.vram_base) {
    //   if (address >= rtg.vram_base && address < rtg.vram_base + 0x8000) {
    //     uint32_t off = et4kaddresses [ET4K_driver].vram_base + (address - rtg.vram_base);
    //     printf ("native vram wr16 0x%X\n", off);
    //     et4000_vram_write16 (g_et4000, off, (uint16_t)value);
    //  }
    //}

    if (__builtin_expect(RAM_CACHE_enabled && (address < STRAM_MAX_ADDR - 2), 1))
    {
      *(uint16_t *)(st_ram_cache + address) = __builtin_bswap16(value);
      cpu_data_fc();
      ps_write_16(address, value);
      return;
    }

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < 0x01000000u + tt_ram_size - 2), 1))
    {
      uint16_t *ptr = (uint16_t *)(&natmem_offset[address]);
      *ptr = __builtin_bswap16(value);
      return;
    }

    if (IDE_enabled && !IDE_boot_hidden)
    {
      uint32_t add = address & 0x00FFFFFF;
      if (add >= IDEBASEADDR && add < IDETOPADDR)
      {
        writeIDE(add, value);
        return;
      }
    }

    if (et4k_enabled())
    {
      if (in_et4k_vram(address))
      {
        et4000_vram_write16(g_et4000, address, (uint16_t)value);
        return;
      }

      else if (address >= et4kaddresses[et4k_driver()].io_base && address < et4kaddresses[et4k_driver()].io_top - 2)
      {
        {
          et4000_io_write16(g_et4000, address, (uint16_t)value);
          return;
        }
      }
    }
#endif
    /* 24bit address space */
    // address &= 0x00FFFFFF;
    address = check_ff_st (address);

    if (address & 0xFF000000)
      return;

    if (blitter_disabled_addr(address))
      return;

    /* FDD */
    if (fdd_dma_routed())
    {
      if (fdd_route_address (address)) {
          fdd_io_write (address, value, 2);
          return;
      }

      //if (address == 0x4C2) {
      //  ps_write_16 (0x4C2, 3);
      //  return;
      //}
    }

    cpu_data_fc();
    pistorm_stram_memcfg_snoop(address, value, 2);
    value = pistorm_stram_memcfg_bus_value(address, value, 2);
    mfp_note_eoi_write(address, value, true);
    mfp_hub_write_snoop (address, value, 1);  /* one shadow for all virtual channels */
    if (KBD_USB_enabled)
    {
      if (address == 0x00FFFC00)
      {
        kbd_usb_ctrl_snoop ((uint8_t)(value >> 8));
        value = (value & 0x00FF) |
                ((unsigned int)kbd_usb_ctrl_filter ((uint8_t)(value >> 8)) << 8);
      }
      else if (address == 0x00FFFC02)
        kbd_usb_tx_snoop ((uint8_t)(value >> 8));
    }
    else if (address == 0x00FFFC02 && kbd_native_tx_wanted ())
      kbd_native_tx_snoop ((uint8_t)(value >> 8));
    if (JOY_USB_enabled && joy_usb_ste_addr(address))
      joy_usb_ste_write(address, 2, value);   /* STE joypad column select */
    ps_write_16 (address, (uint16_t)value);
    if (address == 0x00FFFC00)
      ps_acia_kbd_cr_note ((uint8_t)(value >> 8));
    ps_mfp_ierb_written (address, value, 2);
  }

  void m68k_write_memory_32 (unsigned int address, unsigned int value)
  {
    g_buserr = 0;

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < (0x01000000u + tt_ram_size - 4)), 1))
    {
      uint32_t *ptr = (uint32_t *)(&natmem_offset[address]);
      *ptr = __builtin_bswap32(value);
      return;
    }

    st_video_snoop32(address, (uint32_t)value);
    pistorm_stram_memcfg_snoop(address & 0x00FFFFFFu, value, 4);
    value = pistorm_stram_memcfg_bus_value(address & 0x00FFFFFFu, value, 4);

    /* see the 8-bit path; catches the classic
     * move.l #$RR00VV00,$FF8800 */
    ym2149_snoop32(address, (uint32_t)value);

    if (DMA_Sound_enabled && dmasnd_owns(address))
    {
      dmasnd_snoop32 (address, (uint32_t)value); /* host owns the STE sound regs */
      return;
    }

#if (NOT_OBSOLETE)
    // if (address < et4kaddresses [ET4K_driver].vram_base && address >= et4kaddresses [ET4K_driver].vram_top - 4) {
    //   printf ("wr32: address 0x%X\n", address);
    //   return;
    // }

    // if (address == 0xD012EE)
    //   printf ("wr21: bad address 0x%X\n", address);

    // if ( ET4K_enabled && rtg.vram_base ) {
    //   if (address >= rtg.vram_base && address < rtg.vram_base + 0x8000) {
    //    uint32_t off = et4kaddresses [ET4K_driver].vram_base + (address - rtg.vram_base);
    //    printf ("native vram wr32 0x%X\n", off);
    //    et4000_vram_write32 (g_et4000, off, value);
    //  }
    //}

    if (__builtin_expect(RAM_CACHE_enabled && (address < STRAM_MAX_ADDR - 4), 1))
    {
      *(uint32_t *)(st_ram_cache + address) = __builtin_bswap32(value);
      cpu_data_fc();
      ps_write_32(address, value);
      return;
    }

    if (__builtin_expect(tt_ram_available && (address >= 0x01000000 && address < (0x01000000u + tt_ram_size - 4)), 1))
    {
      uint32_t *ptr = (uint32_t *)(&natmem_offset[address]);
      *ptr = __builtin_bswap32(value);
      return;
    }

    if (IDE_enabled && !IDE_boot_hidden)
    {
      uint32_t add = address & 0x00FFFFFF;
      if (add >= IDEBASEADDR && add < IDETOPADDR)
      {
        writeIDEL(add, value);
        return;
      }
    }

    if (et4k_enabled())
    {
      if (in_et4k_vram(address))
      {
        et4000_vram_write32(g_et4000, address, value);
        return;
      }

      else if (address >= et4kaddresses[et4k_driver()].io_base && address < et4kaddresses[et4k_driver()].io_top - 4)
      {
        et4000_io_write32(g_et4000, address, value);
        return;
      }
    }
#endif

    /* 24 bit address space */
    // address &= 0x00FFFFFF;
    address = check_ff_st(address);

    if (address & 0xFF000000)
      return;

    if (blitter_disabled_addr(address))
      return;

    if (fdd_dma_routed())
    {
      if (fdd_route_address (address)) {
          fdd_io_write (address, value, 4);
          return;
      }
    }

    if (JOY_USB_enabled && joy_usb_ste_addr(address))
      joy_usb_ste_write(address, 4, value);   /* STE joypad column select */
    cpu_data_fc();
    ps_write_32 (address, value);
    ps_mfp_ierb_written (address, value, 4);
  }

} // end extern "C"

#endif
