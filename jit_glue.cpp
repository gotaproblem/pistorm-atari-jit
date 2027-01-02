// SPDX-License-Identifier: MIT
//
// jit_glue.cpp — bridge between pistorm (emulator.c / ps_protocol.c) and the
// Amiberry ARM64 JIT CPU core. Implements the entry points emulator.c calls,
// plus the Atari interrupt-acknowledge and bus-error paths that replace
// Amiberry's Amiga (Paula) interrupt model.
//
// Companion: pistorm_natmem.cpp (the single-array guest map + natmem_offset).
//
// Verified against BlitterStudio/amiberry master:
//   init_m68k(), build_cpufunctbl() [build_comp() inside, when cachesize>0],
//   m68k_reset(), m68k_go(int),
//   do_interrupt()->intlev_ack(nr)->Exception(nr+24), Exception_normal()'s
//   `newpc = x_get_long(regs.vbr + 4*vector_nr)`, currprefs/changed_prefs fields,
//   JIT_HAS_BUS_ERROR_RECOVERY / jit_bus_error_jmpbuf / jit_in_compiled_code.
//
// CONFIRM against your live tree (/home/pistorm/pistorm-atari-jit/):
//   - exact translation-cache alloc call (check_prefs_changed_comp / alloc_cache)
//   - ps_read_ipl()/ps_read_16_fc() prototypes
//   - the one-line Exception_normal patch (shown at the bottom of this file)
//   - that m68k_go(1) is acceptable as the run entry, or whether the bare-CPU
//     build needs a trimmed run loop (see jit_cpu_execute note).

#include "sysconfig.h"
#include "sysdeps.h"
#include "options.h"
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "memory.h"
#include "newcpu.h"
#include "mmu_jit.h"
#include "uae.h" /* quit_program, UAE_RESET */
#include "jit/compemu.h"
#include "platforms/atari/kbd_usb.h"
#include "platforms/atari/audio/dmasnd.h"
#include "platforms/atari/mfp_hub.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Max consecutive top-level run-loop relaunches before jit_cpu_execute gives
 * up (see the safety net at the bottom of jit_cpu_execute). */
#ifndef JITGLUE_MAX_RELAUNCH
#define JITGLUE_MAX_RELAUNCH 16
#endif

static void sigill_handler(int sig, siginfo_t *si, void *uctx)
{
    extern void *pushall_call_handler;
    uint32_t insn = 0;
    if (si->si_addr)
        insn = *(volatile uint32_t *)si->si_addr;
    fprintf(stderr, "[SIGILL] host=%p insn=0x%08x  pushall=%p delta=+0x%lx\n",
            si->si_addr, insn, pushall_call_handler,
            (unsigned long)((char *)si->si_addr - (char *)pushall_call_handler));
    _exit(42);
}

static bool pistorm_jit_disabled_env()
{
    const char *v = getenv("PISTORM_JIT");
    if (v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "OFF") ||
              !strcmp(v, "false") || !strcmp(v, "FALSE") || !strcmp(v, "no") ||
              !strcmp(v, "NO")))
        return true;

    /* Environment variables are easy to lose through sudo/service wrappers.
     * This gives bring-up a launcher-independent JIT-off switch:
     *   touch /tmp/pistorm_jit_off
     *   rm /tmp/pistorm_jit_off
     */
    return access("/tmp/pistorm_jit_off", F_OK) == 0;
}

static void crash_handler(int sig, siginfo_t *si, void *uctx)
{
    extern void *pushall_call_handler;
    extern uae_u8 *natmem_offset;
    long guest = (char *)si->si_addr - (char *)natmem_offset;
    fprintf(stderr, "[%s] host=%p natmem=%p guest_addr=0x%lx\n",
            sig == SIGILL ? "SIGILL" : "SIGSEGV",
            si->si_addr, (void *)natmem_offset, guest);
    if (sig == SIGILL)
    {
        uint32_t insn = si->si_addr ? *(volatile uint32_t *)si->si_addr : 0;
        fprintf(stderr, "       insn=0x%08x delta_from_pushall=+0x%lx\n",
                insn, (unsigned long)((char *)si->si_addr - (char *)pushall_call_handler));
    }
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

extern "C"
{
    /* ps_protocol.c (pointer convention - see gpio/ps_protocol.h) */
    void ps_read_ipl(uint8_t *);
    uint8_t ps_read_8_fc(uint32_t, uint8_t, uint8_t *);
    int ps_host_is_bcm2837(void);
    uint16_t ps_read_16_fc(uint32_t, uint8_t, uint8_t *);

    /* pistorm_natmem.cpp */
    void jit_mem_init(void);
    void pistorm_seed_reset_vector(void);

    /* shared bus-error state defined in ps_protocol.c */
    extern volatile uint8_t g_buserr;
    extern volatile uint32_t g_buserr_addr;

    /* entry points emulator.c declares */
    void jit_cpu_set_perf_options(int jit_cache, int jit_cache_set);
    void jit_cpu_init(int cpu_level, int enable_fpu, int enable_ttram, int enable_addr32, int enable_jit);
    void jit_cpu_reset(void);
    void jit_cpu_execute(void);
    void jit_signal_buserr(void);
}

extern void alloc_cache(void);              // compemu_arm.h
extern bool check_prefs_changed_comp(bool); // compemu_prefs.cpp

static int perf_jit_cache;
static int perf_jit_cache_set;

/* cfg 'cpu_compatible' switch, set from emulator.c before jit_cpu_init().
 * The env var PISTORM_CPU_COMPAT=1 remains as an override for quick A/B
 * tests without editing the cfg. Both are honoured only for a 68000 with
 * the JIT disabled - the prefetch core exists for exact 68000 group-0
 * frames and has never been validated for anything else. */
static bool cfg_cpu_compatible;

/* 1 = the guest address space is 24-bit (no TT-RAM/addr32): address bits
 * 24-31 do not exist on the bus and must be ignored everywhere. */
extern "C" { int pistorm_addr24 = 0; }

extern "C" void jit_cpu_set_compatible(int on)
{
    cfg_cpu_compatible = on != 0;
}

/* cfg 'mmu enabled' switch, set from emulator.c before jit_cpu_init().
 * The MMU model follows the cpu model (68030/040/060). UAE's MMU cores
 * exist only in the interpreter loops, so enabling this forces the JIT
 * off. PISTORM_MMU=1/0 env override for quick A/B tests without
 * editing the cfg. */
static bool cfg_mmu_enable;
static bool cfg_mmu_jit;          /* cfg 'mmu jit' (mmu_jit.cpp) */

extern "C" void jit_cpu_set_mmu(int on)
{
    cfg_mmu_enable = on == 1;
    cfg_mmu_jit = on == 2;
}

/* cfg 'cpu_speed' (8000 or 16000 kHz, 0 = unthrottled), set from emulator.c before
 * jit_cpu_init(). Read by the governor in cpu/events.cpp. */
static int cfg_cpu_speed_khz;
extern "C" { int pistorm_gov_khz = 0; }

extern "C" void jit_cpu_set_speed(int khz)
{
    cfg_cpu_speed_khz = khz > 0 ? khz : 0;
}

extern "C" void jit_cpu_set_perf_options(int jit_cache, int jit_cache_set)
{
    perf_jit_cache = jit_cache;
    perf_jit_cache_set = jit_cache_set;
}

/* ============================================================= */
/* 1. CPU init — model select + JIT enable                       */
/* ============================================================= */
extern "C" void jit_cpu_init(int cpu_level, int enable_fpu, int enable_ttram, int enable_addr32, int enable_jit)
{
    bool disable_jit = !enable_jit || pistorm_jit_disabled_env();
    const bool disable_fpu = !enable_fpu;
    const int jit_cache = (perf_jit_cache_set && perf_jit_cache > 0) ? perf_jit_cache : 8192;
    /* UAE's speed knobs: max speed, default cycle unit. cpu_speed (the
     * governor) is the only cfg control now - m68k_speed and
     * cpu_clock_multiplier are retired keys. */
    int cpu_clock_multiplier = 0;
    int m68k_speed = -1;


    /* cpu_level 0..5 -> 68000/010/020/030/040/060. 68000 is a valid Atari
     * baseline and must remain 24-bit/no-FPU/no-JIT. */
    static const int model[] = {68000, 68010, 68020, 68030, 68040, 68060};
    int m = (cpu_level >= 0 && cpu_level < 6) ? model[cpu_level] : 68000;

    /* Resolve the MMU request BEFORE anything derived from disable_jit:
     * UAE's MMU cores exist only in the interpreter loops (m68k_run_mmu030
     * /040/060 are selected only when cachesize==0), so 'mmu' forces the
     * JIT off, loudly. The model follows the cpu line - each MMU core is
     * model-specific (mmu030's PMMU/PMOVE machinery vs the 040/060 ATC);
     * all three boot EmuTOS on this platform. A 68000/010/020 has no
     * MMU: enabled-with-such-a-cpu logs IGNORED. Env PISTORM_MMU=1/0
     * overrides the cfg for A/B tests. */
    int mmu_model = 0;
    {
        bool wanted = cfg_mmu_enable;
        const char *e = getenv("PISTORM_MMU");
        if (e && *e)
            wanted = atoi(e) != 0;
        if (wanted && (m == 68030 || m == 68040 || m == 68060))
        {
            mmu_model = m;
            if (!disable_jit)
                write_log("[JITGLUE] mmu enabled: %d MMU, forcing JIT OFF "
                          "(MMU runs interpreter-only)\n", m);
            disable_jit = true;
        }
        else if (wanted)
        {
            write_log("[JITGLUE] mmu requested but IGNORED: cpu %d has no "
                      "MMU (needs 68030/68040/68060)\n", m);
        }
    }

    /* cfg 'mmu jit' / env PISTORM_MMU_JIT=1/0: the 68030/040/060 translation
     * layer in mmu_jit.cpp, with the JIT left on. Not with the full MMU. */
    {
        bool want = cfg_mmu_jit;
        const char *e = getenv("PISTORM_MMU_JIT");
        if (e && *e)
            want = atoi(e) != 0;
        if (want && mmu_model) {
            write_log("[JITGLUE] mmu jit IGNORED: the full MMU is on\n");
            want = false;
        } else if (want && m != 68030 && m != 68040 && m != 68060) {
            write_log("[JITGLUE] mmu jit IGNORED: needs a 68030, 68040 or 68060 (cpu %d)\n", m);
            want = false;
        }
        mmujit_init(want, m);
    }

    const char *mode = mmu_model ? "interpreter + 68040 MMU"
                                 : disable_jit ? "interpreter requested" : "JIT enabled";

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);

    // install_crash_handler();

    currprefs.cpu_model = changed_prefs.cpu_model = m;
    currprefs.fpu_model = changed_prefs.fpu_model = (disable_fpu || m < 68020) ? 0 : ((m >= 68040) ? m : 68882);

    /* fpu_mode = 1 -> softfloat. REQUIRED on AArch64: the 68881/882/040 FPU is
     * 80-bit extended, which ARM has no native equivalent for. With fpu_mode==0
     * (the default), fpu_reset() takes the fp_init_native() x87 path, which on
     * ARM never assigns the fpp_* function pointers (fpp_get_support_flags etc.),
     * so get_features() then calls through a NULL pointer and SIGSEGVs. Softfloat
     * (WITH_SOFTFLOAT, fpp_softfloat.cpp) sets them all. compfpu=true below lets
     * the JIT compile FPU ops against this softfloat backend. */
#define HW_FPU_ON 1
#if HW_FPU_ON
    currprefs.fpu_mode = changed_prefs.fpu_mode = 0;  // deafult 1 softfloat, 0 hardware fpu for double the performance
    /* compfpu=1 + USE_JIT_FPU (sysconfig.h): the JIT compiles FPU ops to
     * native AArch64 FP instructions. With compfpu=0 every F-line op was an
     * interpretive fpuop_arithmetic() call even in "hardware" mode - the
     * measured 3-vs-6 score gap was just softfloat-vs-double inside the
     * same interpreter. */
    currprefs.compfpu = changed_prefs.compfpu = !disable_jit && !disable_fpu
                                              && pst_compfpu != 0;   /* cfg `compfpu 0` */
#else
    currprefs.fpu_mode = changed_prefs.fpu_mode = 1;  // deafult 1 softfloat, 0 hardware fpu for double the performance
    currprefs.compfpu = changed_prefs.compfpu = !disable_jit && !disable_fpu; // default true Pi must emulate the FPU, false if using hw fpu
    // currprefs.compfpu   = changed_prefs.fpu_softfloat = false;   // does not exist???
#endif
    /* mmu_model 0 (and cycle-exact off) is REQUIRED for the JIT loop to be
     * selected; when the cfg asks for 'mmu 68040', disable_jit was already
     * forced above so m68k_run() picks m68k_run_mmu040 and
     * build_cpufunctbl() installs op_smalltbl_31 (the 040-MMU handlers).
     * mmu_ec = EC040 (MMU-less 040 variant) - must stay 0: EC would make
     * MOVEC to TC/URP/SRP fault instead of translating. */
    currprefs.mmu_model = changed_prefs.mmu_model = mmu_model;
    currprefs.mmu_ec = changed_prefs.mmu_ec = false;
    currprefs.cpu_cycle_exact = changed_prefs.cpu_cycle_exact = false;
    currprefs.cpu_memory_cycle_exact = changed_prefs.cpu_memory_cycle_exact = false;

    /* cpu_compatible=false -> do_interrupt() takes one Exception and returns
     * (no get_ipl/intlev re-poll loop), which is what we want with real pins.
     *
     * PISTORM_CPU_COMPAT=1 (interpreter only): select the prefetch-accurate
     * 68000/68010 core instead. Its group-0 (bus/address error) exception
     * frames carry the EXACT PC, instruction register and access address -
     * which software that VIRTUALIZES hardware through bus-error traps
     * requires to decode and resume the faulted instruction. Field case:
     * Spectre (Mac emulator) traps the Mac ROM's VIA/IWM/SCC accesses via
     * BERR; with approximate frames its handler mis-decodes, RTEs into
     * garbage and the guest dies in a fault cascade at Mac launch.
     * Slower, and the interrupt path differs (re-poll loop) - treat as
     * experimental alongside real-pin IPL until proven. */
    {
        const char *e = getenv("PISTORM_CPU_COMPAT");
        bool wanted = cfg_cpu_compatible || (e && *e == '1');
        bool compat = wanted && disable_jit && m == 68000;
        currprefs.cpu_compatible = changed_prefs.cpu_compatible = compat;
        if (compat)
            write_log("[JITGLUE] cpu_compatible=1: prefetch-accurate 68000 "
                      "core, exact group-0 frames\n");
        else if (wanted)
            write_log("[JITGLUE] cpu_compatible requested but IGNORED: "
                      "needs 'cpu 68000' and 'jit disabled' (have %d, jit %s)\n",
                      m, disable_jit ? "off" : "on");
    }

    /* Keep the Atari bus map 24-bit unless TT-RAM or addr32 is explicitly
     * enabled. This lets us test 32-bit address decode without exposing TT-RAM. */
    currprefs.address_space_24 = changed_prefs.address_space_24 = !(enable_ttram || enable_addr32);
    /* published for C-side users (pistorm_pc_executable): a 68000 has 24
     * address pins, so with a 24-bit map, bits 24-31 of any address are
     * to be IGNORED, not judged - Mac software tags pointers there */
    pistorm_addr24 = currprefs.address_space_24 ? 1 : 0;

    currprefs.cachesize = changed_prefs.cachesize = disable_jit ? 0 : jit_cache; // KB; >0 enables JIT default 8192KB
    /* pissoff_value == compiled-chain budget (countdown is #defined to pissoff):
     * how many cycle-units the JIT runs compiled code before breaking back to C.
     * Bigger = longer runs = fewer C round-trips (do_cycles/do_nothing/poll), at
     * the cost of a wider *fallback* interrupt window. Real IPLs break the chain
     * through the countdown store in jit_request_cpu_exit(), NOT through
     * SPCFLAG_BRK (a translated block END never reads spcflags - only the
     * call-outs to interpreted opcodes inside a block do), and that store
     * can be lost to the block-end load/sub/store on the CPU thread - which is
     * why this budget ever affected keyboard beeping. ipl_task now re-issues
     * the request on each pass until the interrupt is taken, and MakeFromSR
     * asks for the exit when the mask drops below a latched level, so a lost
     * request costs one ipl_task pass (~15 us) rather than this whole budget.
     * Tune with PISTORM_PISSOFF (multiplier of CYCLE_UNIT, default 1024).
     * Default 1024 measured on HW: 68000 CoreMark 540->734 (~+36%), I/O clean,
     * plateau ~2048; 1024 keeps ~98% of the gain with 2x the fallback margin.
     * Watch for keyboard beep / erratic mouse = a break got delayed; back off. */
    /* The multiplier now lives in psctrl_tunables (seeded from the .cfg
     * key jit_power and then from PISTORM_PISSOFF, which still wins), so
     * the settings accessory can move it on a running machine: every
     * reload site in events.cpp reads pissoff_value, and writing it is a
     * single aligned store. */
    pissoff_value = currprefs.cachesize ? (pst_pissoff_mult * CYCLE_UNIT) : 0;
    pissoff_nojit_value = 0;
    pissoff = currprefs.cachesize ? pissoff_value : 0;
    jit_n_addr_unsafe = 1;

    if (disable_fpu)
        currprefs.fpu_mode = changed_prefs.fpu_mode = 0;
    else {
        /* PISTORM_FPU_SOFT=1: the 80-bit softfloat FPU (fpp_softfloat.cpp)
         * instead of host doubles, with FPU ops interpreted (the JIT's FPU
         * code assumes doubles). Slower; for comparing results. */
        const char *e = getenv("PISTORM_FPU_SOFT");
        if (e && *e == '1') {
            currprefs.fpu_mode = changed_prefs.fpu_mode = 1;
            currprefs.compfpu = changed_prefs.compfpu = false;
            fprintf(stderr, "[JITGLUE] FPU: 80-bit softfloat, FPU ops interpreted (PISTORM_FPU_SOFT=1)\n");
        }
    }

    /* cpu_speed: the governor paces the interpreter at a real 68000
     * clock. It needs timed scheduling (m68k_speed 0) and the default
     * cycle unit (no multiplier), and does nothing with the JIT on. */
    if (cfg_cpu_speed_khz) {
        if (disable_jit) {
            m68k_speed = 0;
            cpu_clock_multiplier = 0;
            pistorm_gov_khz = cfg_cpu_speed_khz;
        } else {
            fprintf(stderr, "[JITGLUE] cpu_speed %d MHz ignored: it needs the JIT off (jit_power 0)\n",
                    cfg_cpu_speed_khz / 1000);
        }
    }
    if (cpu_clock_multiplier < 0)
        cpu_clock_multiplier = 0;
    if (cpu_clock_multiplier != 0 && m68k_speed < 0) {
        fprintf(stderr, "[JITGLUE] cpu_clock_multiplier=%d needs timed CPU scheduling; overriding m68k_speed=max to m68k_speed=0\n",
                cpu_clock_multiplier);
        m68k_speed = 0;
    }

    PS_INFO("[JITGLUE] %s cachesize=%d fpu_model=%d compfpu=%d clockmul=%d m68k_speed=%d cfg_jit=%d cfg_fpu=%d cfg_ttram=%d cfg_addr32=%d addr24=%d jit_n_addr_unsafe=%d jit_env=%s jit_file=%d fpu_off=%d\n",
            mode, currprefs.cachesize, currprefs.fpu_model,
            currprefs.compfpu ? 1 : 0,
            cpu_clock_multiplier,
            m68k_speed,
            enable_jit ? 1 : 0,
            enable_fpu ? 1 : 0,
            enable_ttram ? 1 : 0,
            enable_addr32 ? 1 : 0,
            currprefs.address_space_24 ? 1 : 0,
            jit_n_addr_unsafe,
            getenv("PISTORM_JIT") ? getenv("PISTORM_JIT") : "<unset>",
            access("/tmp/pistorm_jit_off", F_OK) == 0 ? 1 : 0,
            disable_fpu ? 1 : 0);
    fflush(stderr);

    /* DIRECT memory: bang natmem for RAM/ROM/TT. The per-bank jit_read_flag /
     * jit_write_flag set in pistorm_natmem.cpp force I/O + ST-RAM writes onto
     * the handler (bus) path regardless, so comptrust stays 0 for speed. */
    currprefs.comptrustbyte = currprefs.comptrustword =
        currprefs.comptrustlong = currprefs.comptrustnaddr = 0; // default 0
    changed_prefs.comptrustbyte = changed_prefs.comptrustword =
        changed_prefs.comptrustlong = changed_prefs.comptrustnaddr = 0; // default 0

    /* needed for Atari to obviscate Amiga code */
    currprefs.reset_delay = changed_prefs.reset_delay = 0;
    currprefs.cpu_clock_multiplier = changed_prefs.cpu_clock_multiplier = cpu_clock_multiplier; // default 0, increases cpu cycleunit 2 is good
    currprefs.cpu_frequency = changed_prefs.cpu_frequency = 0;

    /* cryptodad optimisations */
    currprefs.turbo_emulation = changed_prefs.turbo_emulation = 0;
    currprefs.m68k_speed = changed_prefs.m68k_speed = m68k_speed;
    /* off unless the .cfg turns them on (compnf / comp_constjump, via
     * PSCTRL's tunables, -1 = no line) */
    currprefs.compnf = changed_prefs.compnf = pst_compnf >= 0 ? pst_compnf : 0;
    currprefs.comp_constjump = changed_prefs.comp_constjump = pst_comp_constjump >= 0 ? pst_comp_constjump : 0;

    init_m68k(); // prefs_changed_cpu(), init_table68k()
    // NOTE: build_cpufunctbl() is static inside newcpu.cpp and is invoked by
    // m68k_go()'s entry block on the first jit_cpu_execute() call (it runs
    // prefs_changed_cpu(); build_cpufunctbl(); set_x_funcs(); ...). So we do
    // NOT (and cannot) call it here. We only sync the JIT comp prefs/cache.
    if (currprefs.cachesize)
        check_prefs_changed_comp(false); // alloc/init translation cache

    /* Seed the reset vector. jit_mem_init() (called before us in emulator.c)
     * has already copied the ROM image to ROM_BASE, but the 68k reset reads
     * SSP@0 and PC@4 from low memory. Normally pistorm_seed_reset_vector()
     * does this from jit_cpu_reset(), but that path is disabled in emulator.c,
     * so do it here so the vector is in place before m68k_go's reset reads it. */
    pistorm_seed_reset_vector();

    /* NOTE: the power-on reset (quit_program = UAE_RESET) that drives m68k_go's
     * build/reset block is armed in jit_cpu_execute(), NOT here — anything set
     * here is consumed (cleared to 0) by an init-time m68k_go pass before the
     * CPU thread runs. See jit_cpu_execute(). */
}

/* ============================================================= */
/* 2. Reset — seed reset vector into mirror, then reset core      */
/* ============================================================= */
extern "C" void jit_cpu_reset(void)
{
    pistorm_seed_reset_vector(); // ROM[0..7] -> mirror[0..7] (ROM overlay at 0)
    m68k_reset();                // reads SSP@0 / PC@4 from the mirror
}

/* ============================================================= */
/* 3. Execute — run the JIT loop                                 */
/* ============================================================= */
extern "C" void jit_cpu_execute(void)
{
    /* Arm the power-on reset HERE, immediately before m68k_go(1), not in
     * jit_cpu_init: quit_program is consumed (set to 0 at newcpu.cpp:6952) by
     * the init-time m68k_go pass, so by the time the CPU thread reaches this
     * point it is already 0 and m68k_go's `if (quit_program > 0)` reset+build
     * block (build_cpufunctbl -> build_comp -> create_popalls, which generates
     * pushall_call_handler) is skipped. Setting it here guarantees the build
     * runs on the pass that actually feeds m68k_run_jit. build_cpufunctbl has
     * no "already built" guard, so this rebuild always reaches build_comp.
     * Primed once: m68k_go(1) then loops until UAE_QUIT, so a single arming is
     * enough and we avoid re-resetting the CPU if m68k_go ever returns. */
    static bool primed = false;
    if (!primed)
    {
        quit_program = UAE_RESET;
        primed = true;
    }

    /* m68k_go(1) runs the selected (JIT) run loop until quit_program; its
 * Atari interrupt delivery is intentionally not routed through SPCFLAG_INT or
 * SPCFLAG_DOINT. The CPU loop calls intlev() after a block/instruction and
 * immediately runs do_interrupt(). NOTE: m68k_go also pulls Amiga reset/device scaffolding — the
     * bare-CPU build must either stub those symbols (the "machine-layer" sweep)
     * or substitute a trimmed run loop that calls the JIT block executor. */
    /* Top-level safety net. m68k_run_jit now catches guest faults inside its own
     * dispatch loop (jit_recover_from_fault), so in normal operation nothing
     * reaches here. This only fires if an m68k_exception is thrown OUTSIDE that
     * loop — e.g. the reset/build path, or the pre-loop do_specialties() — where
     * an uncaught C++ throw would otherwise unwind into std::terminate and abort
     * the whole process. Bounded re-entry so a deterministic immediate re-throw
     * can't spin forever. m68k_exception is a bare struct (not std::exception),
     * so the catch-all (...) is what actually traps it here. */
    int relaunch = 0;
    for (;;)
    {
        try
        {
            m68k_go(1);
            return; /* normal exit: quit_program == UAE_QUIT */
        }
        catch (...)
        {
            fprintf(stderr, "[JITGLUE] escaped guest exception caught at top level "
                            "(relaunch %d/%d)\n",
                    relaunch + 1, JITGLUE_MAX_RELAUNCH);
        }
        if (++relaunch >= JITGLUE_MAX_RELAUNCH)
        {
            fprintf(stderr, "[JITGLUE] giving up after %d consecutive top-level faults\n",
                    relaunch);
            return;
        }
    }
}

/* ============================================================= */
/* 4. Interrupts — real pins, no INT/DOINT special-flag path      */
/*    ipl_task() latches g_irq and may request a neutral CPU exit. */
/*    newcpu.cpp consumes intlev() and then calls do_interrupt().  */
/* ============================================================= */

/* g_irq is latched by ipl_task() and consumed by newcpu.cpp:intlev(), which
 * performs do_interrupt() directly. intlev() intentionally lives in newcpu.cpp
 * because do_interrupt() is private to that file. */
extern volatile uint8_t g_irq;
extern volatile uint8_t g_irq_mask;

/* Captured by intlev_ack(), consumed by the Exception_normal patch below. */
volatile uint16_t pistorm_iack_vector = 0;
extern "C" volatile uint32_t pistorm_mfp_iack_counts[16];
extern "C" volatile uint8_t pistorm_mfp_last_iack_vector;
volatile uint32_t pistorm_mfp_iack_counts[16];
volatile uint8_t pistorm_mfp_last_iack_vector;

/* IACK read at FC=7. Hardware returns the vector number for all three levels
 * (no autovector branch). do_interrupt() calls this before Exception(nr+24);
 * Exception_normal() uses this vector for the actual vector-table lookup. */
/* Always-on, rate-limited (once a second) summary of how level-6 IACKs
 * resolve - virtual hub (Falcon sound Timer A / keyboard), real MFP bus
 * vector, or a failed ack (NOACK). Replaces the per-event CPU_DIAG flood
 * for spotting an interrupt storm (e.g. native mouse movement starving
 * ACE's sound interrupt). */
static volatile unsigned g_l6_virt, g_l6_real, g_l6_noack;
extern "C" int falcon_hreq(void);         /* platforms/atari/falcon/falcon_hw.c */
extern "C" uint8_t falcon_ivr(void);
static void l6_tick(void)
{
    static uint64_t last_ns;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (!last_ns) { last_ns = now; return; }
    if (now - last_ns < 1000000000ull) return;
    unsigned v = g_l6_virt, r = g_l6_real, e = g_l6_noack;
    g_l6_virt = g_l6_real = g_l6_noack = 0;
    last_ns = now;
    static int dbg = -1;
    if (dbg < 0) { const char *ev = getenv("PISTORM_FALCON_DEBUG"); dbg = (ev && *ev == '1'); }
    if (dbg && (v | r | e))
        fprintf(stderr, "[MFP6] last 1s: %u virtual, %u real-bus, %u NOACK\n", v, r, e);
}

extern "C" { volatile uint8_t pistorm_iack_dsp; }  /* vector is the DSP's IVR */

/* the last IACK came off the real bus (not the hub, not the DSP), and how
 * long that bus cycle took in arch-timer ticks - newcpu.cpp IACK GUARD */
extern "C" { volatile uint8_t pistorm_iack_real; volatile uint32_t pistorm_iack_ticks; }

extern "C" volatile uint8_t pistorm_cpu_phase;   /* emulator.c STALL PROBE */
extern "C" void pistorm_tl_cpu(uint8_t k, uint8_t a, uint8_t b, uint8_t c, uint32_t d);
static void intlev_ack_ (uint8_t nr);
void intlev_ack (uint8_t nr)
{
    const uint8_t ph = pistorm_cpu_phase;
    pistorm_cpu_phase = 4;
    intlev_ack_ (nr);
    pistorm_cpu_phase = ph;
    /* a real bus IACK longer than 10 us (54 ticks/us on the Pi 4) */
    if (pistorm_iack_real && pistorm_iack_ticks > 540u)
        pistorm_tl_cpu('A', nr, (uint8_t)(pistorm_iack_vector & 0xFFu), 0, pistorm_iack_ticks);
}
static void intlev_ack_ (uint8_t nr)
{
    pistorm_iack_dsp = 0;
    pistorm_iack_real = 0;
    if (nr == 6) l6_tick();
    /* Virtual keyboard (USB/Bluetooth -> IKBD injection): if the pending
     * level-6 was raised for an injected byte, the real MFP has nothing to
     * acknowledge - a bus IACK would BERR. Supply GPIP4's vector directly.
     * If the real IPL line is itself at 6, a real MFP interrupt raced us:
     * acknowledge that one on the bus first; the injected byte stays
     * pending and re-raises after the guest's RTE. */
    /* Virtual STE DMA sound frame interrupt (Timer A ch13 / GPIP7 ch15):
     * checked BEFORE the virtual keyboard (GPIP4 ch12) to match real MFP
     * channel priority. The real MFP has nothing to acknowledge for
     * either; a racing real level-6 wins the bus IACK and the
     * synthesised cause stays pending and re-raises. */
    /* Virtual MFP channels (mfp_hub): keyboard injection GPIP4 ch6,
     * dmasnd Timer A ch13 / GPIP7 ch15. One arbiter, one IACK, real
     * 68901 semantics (channel priority, in-service/EOI) - the per-
     * source copies each missed a different piece of that and died
     * different deaths (Petra kbd stack overflow, Paula Timer A
     * re-entry). The real MFP has nothing to acknowledge for any of
     * these; if the real IPL line is itself at 6, a real interrupt
     * raced us - acknowledge that on the bus first, the virtual cause
     * stays pending and re-raises after the guest's RTE. */
    if (nr == 6)
    {
        extern bool DMA_Sound_enabled;
        extern int mfp_hub_top_wanted(void);
        int vtop;
        if ((DMA_Sound_enabled || KBD_USB_enabled || pst_fdd_mfp_irq) &&
            (vtop = mfp_hub_top_wanted()) >= 0)
        {
            uint8_t live = 0;
            ps_read_ipl(&live);
            /* Service the virtual cause when no real level-6 is racing us,
             * OR when the virtual cause outranks the keyboard (channel > 6):
             * the Falcon sound Timer A (ch13)/GPIP7 (ch15) have higher MFP
             * channel priority than the keyboard ACIA, so a mouse byte must
             * not delay the sound interrupt (ACE Tracker overruns its buffer
             * and reports a CPU overload if it does). A real source higher
             * than ch13 is not present on this machine's level 6. */
            if (live < 6 || vtop > 6)
            {
                int vec = mfp_hub_iack();
                if (vec >= 0)
                {
                    pistorm_iack_vector = (uint16_t)vec;
                    pistorm_mfp_last_iack_vector = (uint16_t)vec;
                    pistorm_mfp_iack_counts[6]++;
                    kbd_usb_stat_virtual_iacks++;
                    if (nr == 6) g_l6_virt++;
                    return;
                }
            }
        }
    }

    /* Falcon DSP host port (falcon_hw.c falcon_hreq): level 6, vectored
     * by the DSP's IVR. After the virtual MFP channels (Hatari's order:
     * MFP first); a real level-6 on the bus is acknowledged first and
     * HREQ, a level, raises again after the guest's RTE. */
    if (nr == 6)
    {
        if (falcon_hreq())
        {
            uint8_t live = 0;
            ps_read_ipl(&live);
            if (live < 6)
            {
                pistorm_iack_vector = falcon_ivr();
                pistorm_iack_dsp = 1;    /* do_interrupt: not an MFP vector */
                return;
            }
        }
    }

#if (1)
    /* LIVE-LEVEL CHECK before a real bus IACK.
     *
     * Pi 3A+ (H5 board), 2026-10-18: with the CPU halted, 10000 level-6
     * IACK cycles answered correctly every time (ataritest --mfp iack=yes);
     * live, the same cycle came back $03/$83/$FF/$00 or NOACK. The
     * difference is where the level comes from: halted, the IACK was only
     * issued after reading IPL=6 off the CPLD; live, this fires blind on
     * the level the sampler decided on some microseconds earlier. If the
     * MFP is no longer (or never was) requesting when the cycle lands, the
     * GLUE routes it to a 68901 with nothing to say - timeout or whatever
     * the lines float at. A real 68000 cannot IACK a level that is not
     * asserted either: it samples IPL at the start of the cycle. So:
     * re-read IPL now; if it is below `nr`, report no-ack WITHOUT touching
     * the bus and let the retry path above re-evaluate. Counted and logged
     * (first 16, then every 1024th).
     *
     * BCM2837 boards only (measured on the 3A+; the Pi 4 keeps main's
     * behaviour until tested there). PISTORM_IACK_CHECK=1 forces it on,
     * =0 off, on any board. */
    {
        static int chk = -1;
        if (chk < 0) {
            const char *e = getenv("PISTORM_IACK_CHECK");
            chk = e ? (*e != '0') : ps_host_is_bcm2837();
        }
        if (chk && nr >= 6)
        {
            uint8_t live = 0;
            ps_read_ipl(&live);
            if (live < nr)
            {
                static uint32_t phantom;
                if (phantom < 16 || (phantom & 0x3ff) == 0)
                    fprintf(stderr, "[IACK-PHANTOM] level %u requested, live IPL=%u - IACK not issued (count %u)\n",
                            nr, live, phantom + 1);
                phantom++;
                pistorm_iack_vector = 0xFFFE;
                g_buserr = 0;
                if (nr == 6) g_l6_noack++;
                return;
            }
        }
    }

    uint8_t iack_berr = 0;
    uint64_t iack_t0, iack_t1;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(iack_t0));
    uint8_t vector = ps_read_8_fc (0x00FFFFF1u | (nr << 1), 7, &iack_berr);
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(iack_t1));
    pistorm_iack_ticks = (uint32_t)(iack_t1 - iack_t0);
    pistorm_iack_real = 1;               /* newcpu.cpp: IACK GUARD */
    if (iack_berr)
    {
        /* Mark a failed IACK. newcpu.cpp decides whether to retry/drop or
         * expose a real 680x0 spurious interrupt frame to the guest. */
        pistorm_iack_vector = 0xFFFE;
        g_buserr = 0;
        if (nr == 6) g_l6_noack++;
    }
    else
    {
        pistorm_iack_vector = vector;
        if (nr == 6) g_l6_real++;
    }

    if (!iack_berr && nr == 6 && (pistorm_iack_vector & 0xFF) >= 0x40 && (pistorm_iack_vector & 0xFF) <= 0x4F)
    {
        uint8_t v = pistorm_iack_vector & 0xFF;
        pistorm_mfp_last_iack_vector = v;
        pistorm_mfp_iack_counts[v & 0x0F]++;
    }
#else
    uint8_t iack_berr = 0;
    g_buserr = 0;
    uint8_t v = ps_read_8_fc (0xFFFFFFF1u | (nr << 1), 7, &iack_berr);

    /* A byte IACK returns the device's 8-bit vector on D0-D7. If no device
     * drove a vector (autovector levels 2/4 = HBL/VBL), the bus is idle and
     * reads 0xFF (or sets berr). Map that to the 0xFFFF autovector sentinel
     * do_interrupt() expects; otherwise pass the real vector through. */
    iack_berr = 0;
    if (g_buserr || v == 0xFE) {
        pistorm_iack_vector = 0xFFFE;     /* autovector */
        g_buserr = 0;                      /* clear bus error for next read */
    }
    else if (v == 0xFF) {
        pistorm_iack_vector = 0xFFFF;     /* autovector */
    }

    else {
        if (nr == 6) {
            if (v >= 0x40 && v <= 0x4F) {
                pistorm_iack_vector = v;          /* vectored (MFP: 0x40-0x4F) */
                //pistorm_mfp_last_iack_vector = v;
                //pistorm_mfp_iack_counts[v & 0x0F]++;
            }
            else if (v == 0x7D || v == 0x7E) {
                pistorm_iack_vector = v - 0x38;          /* correct bad vectors (MFP: 0x7D/0x7E) */
            }
            //else {
           //     pistorm_iack_vector = 24;          /* vectored (other) */
           // }
        }
    }
#endif
}

/* NOTE: doint() is NOT defined here. newcpu.cpp owns interrupt delivery. */

extern "C" void jit_request_cpu_exit(void)
{
    set_special(SPCFLAG_BRK);
    if (pissoff >= 0)
        pissoff = -1;
}

/* Stop for good (emulator.c stop_bus_threads): m68k_go() leaves on
 * quit_program == UAE_QUIT once the run loop returns. SPCFLAG_BRK alone
 * does not make it return - the Atari do_specialties() clears BRK and
 * returns 0 - but SPCFLAG_MODE_CHANGE makes it return 1 at once, in every
 * run loop (the compatible core's STOP path included). The countdown store
 * breaks a JIT block chain the same way jit_request_cpu_exit() does. */
extern "C" void jit_request_cpu_quit(void)
{
    quit_program = UAE_QUIT;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    set_special(SPCFLAG_MODE_CHANGE | SPCFLAG_BRK);
    if (pissoff >= 0)
        pissoff = -1;
}

/* ============================================================= */
/* 5. Bus error — dedicated bail, NOT SPCFLAG_DOINT               */
/* ============================================================= */
extern "C" void jit_signal_buserr(void)
{
    /* Called from ps_protocol.c the instant the real BERR pin asserts.
     * SPCFLAG_BRK breaks out of the compiled block with no interrupt semantics
     * (the bug we hit last time was abusing SPCFLAG_DOINT for this). */
    set_special (SPCFLAG_BRK);

#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
    /* If we faulted inside translated code, unwind to the dispatcher's setjmp
     * site (in compemu_support_arm.cpp). That site must, on return, raise
     * Exception(2) using g_buserr_addr. */
    if (jit_in_compiled_code)
        longjmp(jit_bus_error_jmpbuf, 1);
#endif
}

/* =============================================================
 * REQUIRED one-line core patch — in newcpu.cpp, Exception_normal():
 *
 *   Replace:
 *       newpc = x_get_long (regs.vbr + 4 * vector_nr);
 *   With:
 *       extern uae_u8 pistorm_iack_vector;
 *       int eff_vec = interrupt ? pistorm_iack_vector : vector_nr;
 *       newpc = x_get_long (regs.vbr + 4 * eff_vec);
 *
 * `interrupt` is already true on the do_interrupt() path; regs.intmask is still
 * set from (nr-24) so masking is unaffected. This is the only change that makes
 * the autovector path use the hardware-supplied vector instead.
 * ============================================================= */
