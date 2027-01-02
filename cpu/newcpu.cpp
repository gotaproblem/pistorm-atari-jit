/*
 * UAE - The Un*x Amiga Emulator
 *
 * MC68000 emulation
 *
 * (c) 1995 Bernd Schmidt
 */

#define MMUOP_DEBUG 0
#define DEBUG_CD32CDTVIO 0
#define EXCEPTION3_DEBUGGER 0
#define CPUTRACE_DEBUG 0
/* CPU diagnostics are compiled IN but RUNTIME-gated: silent unless the
 * environment has PISTORM_CPU_DIAG=1. Covers: exception trace (EXC),
 * bus-error trace (HWX2/BE), and the PC-history ring + register dump at
 * a RESET instruction (PCRING/RSTDBG). No rebuild needed to
 * investigate a crash/boot-loop - just set the env var.
 * (ATARI_MFP_IACK_DIAG stays compile-time: it fires on routine real
 * IACK glitches and is only wanted for interrupt-plumbing work.) */
#define CPU_EXCEPTION_TRACE 1
#define CPU_BUSERR_TRACE 1
#define CPU_MMU30_TRACE 0
#include <stdlib.h>
static inline int pistorm_cpu_diag(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("PISTORM_CPU_DIAG");
		v = (e && *e == '1') ? 1 : 0;
	}
	return v;
}
#ifndef ATARI_MFP_IACK_DIAG
/* Runtime via PISTORM_CPU_DIAG=1 (was compile-time 0): the IACK drop
 * paths are exactly where in-service orphans are born - Timer A's wedge
 * (Paula, isra=20) came from BADMFPACK, and a Timer C wedge (isrb=20,
 * hz200 dead, machine crawls) followed from a path these prints would
 * have named while the compile-time 0 kept them dark. */
#define ATARI_MFP_IACK_DIAG pistorm_cpu_diag()

/* Ring of the last 256 interpreter PCs (stored always - one cheap write
 * per instruction); dumped at a RESET instruction when diag is on. */
#define CPU_PC_RING 1
#if CPU_PC_RING
static unsigned int pistorm_pc_ring[256];
static unsigned pistorm_pc_ring_i;
#endif
#endif
#ifndef ATARI_VBS_MON
#define ATARI_VBS_MON 0
#endif
#ifndef ATARI_JIT_IRQ_POLL_INTERVAL
#define ATARI_JIT_IRQ_POLL_INTERVAL 0
#endif

#define VALIDATE_68030_DATACACHE 0
#define VALIDATE_68040_DATACACHE 0
#define DISABLE_68040_COPYBACK 0

#define MORE_ACCURATE_68020_PIPELINE 1

#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "events.h"
#include "uae.h"
#include "memory.h"
#include "custom.h"
#include "newcpu.h"
#include "mmu_jit.h"
extern "C" void psctrl_jit_flush_now(void);
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "platforms/atari/psctrl/psctrl_settings.h"
#include "cpummu.h"
#include "cpummu030.h"
#include "cputbl.h"
#include "cpu_prefetch.h"
#include "autoconf.h"
#include "traps.h"
#include "debug.h"
#include "debugmem.h"
#include "gui.h"

static inline void pistorm_fetch_guard(uaecptr pc);   /* below exception2_fetch() */

#if CPU_PC_RING
/* One ring entry per instruction - except in UNDECODED space (the dummy
 * bank): a wild jump that lands there and slides through fetched zeros
 * is kept as ONE entry, its first PC, so the jump that started it is not
 * flushed out of the ring by the slide (field case 15 Oct: 256 entries of
 * $01DFFxxx, the jump long gone). One array load + compare per insn. */
extern addrbank pistorm_dummy_bank;
static unsigned pistorm_pc_ring_in_dummy;
/* FROZEN at the first PC in undecoded space: interrupts keep firing
 * during a slide and each one's handler PCs would flush the jump out
 * again (field case 15 Oct, second run). The ring then holds the 255
 * PCs that LED to the jump plus its landing; it thaws once dumped. */
static unsigned pistorm_pc_ring_frozen;
/* PISTORM_WATCH=addr[,addr...] (up to 4, ST-RAM/TT-RAM longs): before
 * every interpreted instruction, compare each watched long in the host
 * mirror with its last value and log any change with the PC of the
 * instruction that ran just before - plus the one before that, the
 * opcode words and the registers. The mirror is what the CPU reads, so
 * this sees every writer: a guest store, an exception frame, and host
 * code (DMA, blitter, natfeats) writing guest RAM directly. If the
 * previous instruction cannot write that address, a host writer did.
 * Off (one load of a zero count) when the variable is unset. */
#define PS_WATCH_N   4
static int      ps_watch_n = -1;           /* -1: env not read yet */
static uae_u32  ps_watch_a[PS_WATCH_N], ps_watch_v[PS_WATCH_N];
static FILE    *ps_watch_f;                /* every change, unthrottled */
static uaecptr  ps_watch_prev, ps_watch_prev2;
static void ps_watch_init(void)
{
	ps_watch_n = 0;
	const char *s = getenv("PISTORM_WATCH");
	if (!s || !*s)
		return;
	/* A pointer the guest rewrites every frame changes 50 times a
	 * second - far too much for the console, so it goes to a file
	 * (PISTORM_WATCH_LOG, default /tmp/pistorm-watch.log). */
	const char *fn = getenv("PISTORM_WATCH_LOG");
	ps_watch_f = fopen(fn && *fn ? fn : "/tmp/pistorm-watch.log", "w");
	if (!ps_watch_f)
		ps_watch_f = stderr;
	setvbuf(ps_watch_f, NULL, _IOLBF, 0);
	while (s && *s && ps_watch_n < PS_WATCH_N) {
		char *e = NULL;
		unsigned long a = strtoul(s, &e, 0);
		if (e == s)
			break;
		ps_watch_a[ps_watch_n] = (uae_u32)a & ~1u;
		ps_watch_v[ps_watch_n] = do_get_mem_long((uae_u32 *)(natmem_offset + ps_watch_a[ps_watch_n]));
		fprintf(ps_watch_f, "[WATCH] watching long at %08X (now %08X)\n",
				ps_watch_a[ps_watch_n], ps_watch_v[ps_watch_n]);
		ps_watch_n++;
		s = (*e == ',') ? e + 1 : e;
	}
}
static void ps_watch_check(uaecptr pc)
{
	for (int i = 0; i < ps_watch_n; i++) {
		uae_u32 v = do_get_mem_long((uae_u32 *)(natmem_offset + ps_watch_a[i]));
		if (v == ps_watch_v[i])
			continue;
		{
			uae_u8 *p = natmem_offset + (ps_watch_prev & 0x00FFFFFEu);
			fprintf(ps_watch_f, "[WATCH] %08X: %08X -> %08X  after pc=%08X (before it %08X)  next pc=%08X sr=%04X\n"
					"[WATCH]   code@after: %02X%02X %02X%02X %02X%02X %02X%02X\n"
					"[WATCH]   D: %08X %08X %08X %08X %08X %08X %08X %08X\n"
					"[WATCH]   A: %08X %08X %08X %08X %08X %08X %08X %08X\n",
					ps_watch_a[i], ps_watch_v[i], v, ps_watch_prev, ps_watch_prev2, pc, regs.sr,
					p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
					m68k_dreg(regs, 0), m68k_dreg(regs, 1), m68k_dreg(regs, 2), m68k_dreg(regs, 3),
					m68k_dreg(regs, 4), m68k_dreg(regs, 5), m68k_dreg(regs, 6), m68k_dreg(regs, 7),
					m68k_areg(regs, 0), m68k_areg(regs, 1), m68k_areg(regs, 2), m68k_areg(regs, 3),
					m68k_areg(regs, 4), m68k_areg(regs, 5), m68k_areg(regs, 6), m68k_areg(regs, 7));
		}
		ps_watch_v[i] = v;
	}
	ps_watch_prev2 = ps_watch_prev;
	ps_watch_prev = pc;
}

static inline void pistorm_pc_ring_push(uaecptr pc)
{
	if (__builtin_expect(ps_watch_n != 0, 0)) {
		if (ps_watch_n < 0)
			ps_watch_init();
		if (ps_watch_n > 0)
			ps_watch_check(pc);
	}
	if (pistorm_pc_ring_frozen)
		return;
	unsigned d = (mem_banks[bankindex(pc)] == &pistorm_dummy_bank);
	if (d && pistorm_pc_ring_in_dummy)
		return;
	pistorm_pc_ring_in_dummy = d;
	pistorm_pc_ring[pistorm_pc_ring_i++ & 255] = pc;
	if (d)
		pistorm_pc_ring_frozen = 1;
}
/* A slide through zero words (ori.b #0,d0 - which no real code writes)
 * inside DECODED space - ROM padding, empty RAM - is a wild jump too, but
 * not one the dummy-bank rule above sees (field case 23 Oct, EmuTOS on
 * the compat core: 256 entries of $E3FExx, the ROM's zero padding). Freeze
 * at its first instruction. Called only when the opcode word is 0. */
static void pistorm_pc_ring_zero_slide(uaecptr pc)
{
	if (pistorm_pc_ring_frozen)
		return;
	if (get_word(pc + 2) != 0)
		return;                      /* a real ori.b #n,d0 */
	pistorm_pc_ring_frozen = 1;
	fprintf(stderr, "[PCRING] frozen: zero-word slide starts at pc=%08X\n", (unsigned)pc);
}

/* The compat core (m68k_run_1) executes regs.ir, which the prefetch
 * pipeline loaded from memory - so the opcode word it runs should be the
 * word at the PC. PISTORM_CPU_DIAG=1 checks that on every instruction
 * whose PC is in ST-RAM (host mirror) or the ROM, records the executed
 * opcode beside each ring PC, and freezes the ring at the first mismatch
 * (field case 23 Oct: EmuTOS slid through the ROM's zero padding two
 * bytes at a time - a one-word opcode, not the ori.b #0,d0 in memory). */
static uae_u16 pistorm_op_ring[256];

/* INTERRUPT TIMELINE (PISTORM_CPU_DIAG=1). The PC ring says in what order
 * code ran; this says WHEN. Every interrupt taken, RTE, STOP and TRAP, with
 * the real time (arch timer), the guest's 8 MHz clock and where the
 * governor had the guest against real time - the last 1024, dumped with the
 * crash capture. Written for Turrican II's music crash (18 Nov 2026): the
 * Timer C handler mixes the next sample block with the mask down, one
 * sample per Timer C tick, and must be back out before the block now
 * playing ends; whether it is late, and by what, is a question of when. */
struct pistorm_irqtl_e {
	uint64_t t;             /* cntvct ticks                         */
	uint32_t cyc;           /* guest 8 MHz cycles (low 32 bits)     */
	int32_t  ahead_ns;      /* governor: guest ahead (+) / behind   */
	int32_t  parked_ns;     /* governor: lead parked for a handler  */
	uint32_t pc, sp;        /* I: handler, R: return pc, S/T: pc     */
	uint16_t sr;            /* I: sr now, R: sr restored, S: new sr  */
	char     k;             /* I interrupt, R rte, S stop, T trap,
	                         * L lead written off (events.cpp)      */
	uint8_t  lvl, vec;
	uint8_t  fl;            /* governor: 1 handler window, 2 beam-timed
	                         * handler live, 4 parked lead held      */
};
#define IRQTL_N 8192u
static pistorm_irqtl_e pistorm_irqtl[IRQTL_N];
static unsigned pistorm_irqtl_i;
extern "C" long long pistorm_gov_ahead_now(long long *parked);   /* events.cpp */
extern "C" int pistorm_gov_beam_live(void);                       /* events.cpp */
int pistorm_handler_running(void);
static void pistorm_irqtl_rec(char k, int lvl, int vec, uae_u32 pc, uae_u32 sp, uae_u16 sr)
{
	pistorm_irqtl_e *e = &pistorm_irqtl[pistorm_irqtl_i++ & (IRQTL_N - 1)];
	uint64_t t;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
	long long parked = 0;
	const long long ah = pistorm_gov_ahead_now(&parked);
	e->t = t;
	e->cyc = (uint32_t)(get_cycles() / (CYCLE_UNIT / 2));
	e->ahead_ns = (int32_t)(ah > 2000000000LL ? 2000000000LL : ah < -2000000000LL ? -2000000000LL : ah);
	e->parked_ns = (int32_t)parked;
	e->pc = pc; e->sp = sp; e->sr = sr;
	e->k = k; e->lvl = (uint8_t)lvl; e->vec = (uint8_t)vec;
	e->fl = (uint8_t)((pistorm_handler_running() ? 1 : 0) | (pistorm_gov_beam_live() ? 2 : 0) |
	                  (parked ? 4 : 0));
}
/* events.cpp: the governor wrote a lead off (GOV_LEAD_MAX) */
extern "C" void pistorm_irqtl_lead(void)
{
	if (pistorm_cpu_diag())
		pistorm_irqtl_rec('L', 0, 0, m68k_getpc(), m68k_areg(regs, 7), regs.sr);
}
static void pistorm_irqtl_dump(void)
{
	const unsigned n = pistorm_irqtl_i < IRQTL_N ? pistorm_irqtl_i : IRQTL_N;
	if (!n)
		return;
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	if (!f)
		f = 54000000ULL;
	const pistorm_irqtl_e *last = &pistorm_irqtl[(pistorm_irqtl_i - 1) & (IRQTL_N - 1)];
	fprintf(stderr, "[IRQTL] last %u interrupts / RTEs / STOPs / TRAPs, oldest first:\n"
	        "[IRQTL]  t_us(to the last) dt_us dcyc kind lvl vec pc sp sr ahead_us parked_us "
	        "flags(1 window 2 beam 4 parked)\n", n);
	const pistorm_irqtl_e *prev = 0;
	for (unsigned k = 0; k < n; k++) {
		const pistorm_irqtl_e *e = &pistorm_irqtl[(pistorm_irqtl_i - n + k) & (IRQTL_N - 1)];
		const double t_us  = -(double)(last->t - e->t) * 1e6 / (double)f;
		const double dt_us = prev ? (double)(e->t - prev->t) * 1e6 / (double)f : 0.0;
		const uint32_t dcyc = prev ? e->cyc - prev->cyc : 0;
		fprintf(stderr, "[IRQTL] %10.1f %7.1f %6u %c %u %02X %06X %06X %04X %8.1f %7.1f %u\n",
		        t_us, dt_us, (unsigned)dcyc, e->k, e->lvl, e->vec,
		        (unsigned)(e->pc & 0xFFFFFFu), (unsigned)(e->sp & 0xFFFFFFu), e->sr,
		        e->ahead_ns / 1000.0, e->parked_ns / 1000.0, e->fl);
		prev = e;
	}
}

extern "C" void pistorm_gov_rte(uint32_t sp);   /* events.cpp, BEAM-TIMED HANDLERS */
extern "C" void dmasnd_live_tick(void);          /* platforms/atari/audio/dmasnd_capture.c */
extern "C" volatile int dmasnd_live_run;
static void pistorm_compat_op(unsigned slot_before, uaecptr pc, uae_u16 op)
{
	if (pistorm_pc_ring_i != slot_before)
		pistorm_op_ring[(pistorm_pc_ring_i - 1) & 255] = op;
	if (__builtin_expect(op == 0x4E73u, 0) && regs.s)
		pistorm_gov_rte((uint32_t)m68k_areg(regs, 7));
	if (!pistorm_cpu_diag())
		return;
	if (__builtin_expect((op & 0xFFF0u) == 0x4E70u, 0) || (op & 0xFFF0u) == 0x4E40u) {
		extern uae_u8 *natmem_offset;
		const uae_u32 sp = m68k_areg(regs, 7);
		if (op == 0x4E73u) {                /* RTE: where it goes back to */
			uae_u32 rpc = 0; uae_u16 rsr = 0;
			if (natmem_offset && sp + 6 < 0x00400000u) {
				const uae_u8 *m = natmem_offset + sp;
				rsr = (uae_u16)(m[0] << 8 | m[1]);
				rpc = (uae_u32)m[2] << 24 | (uae_u32)m[3] << 16 | (uae_u32)m[4] << 8 | m[5];
			}
			pistorm_irqtl_rec('R', (rsr >> 8) & 7, 0, rpc, sp, rsr);
		} else if (op == 0x4E72u) {         /* STOP #imm */
			uae_u16 imm = 0;
			const uae_u32 a = (pc + 2) & 0x00FFFFFEu;
			if (natmem_offset && a < 0x00400000u)
				imm = (uae_u16)(natmem_offset[a] << 8 | natmem_offset[a + 1]);
			pistorm_irqtl_rec('S', (imm >> 8) & 7, 0, pc, sp, imm);
		} else if ((op & 0xFFF0u) == 0x4E40u) {
			pistorm_irqtl_rec('T', 0, op & 15, pc, sp, regs.sr);
		}
	}
	static int said;
	if (said)
		return;
	uaecptr a = pc & 0x00FFFFFEu;
	uae_u16 mem;
	if (a < 0x00400000u)
		mem = (uae_u16)(natmem_offset[a] << 8 | natmem_offset[a + 1]);
	else if (a >= 0x00E00000u && a < 0x00F00000u)
		mem = (uae_u16)get_word(a);
	else
		return;
	if (mem == op)
		return;
	said = 1;
	pistorm_pc_ring_frozen = 1;
	fprintf(stderr, "[PREFETCH] pc=%08X executes %04X but memory holds %04X "
		"(irc=%04X sr=%04X) - ring frozen\n", (unsigned)pc, op, mem,
		(unsigned)regs.irc, regs.sr);
}
#endif
#include "savestate.h"
#include "blitter.h"
#include "ar.h"
#include "inputrecord.h"
#include "audio.h"
#include "fpp.h"
#include "statusline.h"
#ifdef WITH_PPC
#include "uae/ppc.h"
#endif
#include "cpuboard.h"
#include "threaddep/thread.h"
#include "cpu_thread.h"
#ifdef WITH_X86
#include "x86.h"
#endif
#include "devices.h"
#include "platforms/atari/psctrl/psctrl.h"
extern "C" void stbox_errand_pump(void);   /* real-FDC bus errands (STBOX) */
extern "C" { extern volatile int stbox_errand_active; }
static inline void stbox_errand_pump_if_active(void) { if (stbox_errand_active) stbox_errand_pump(); }

extern void warpmode(int mode);

#ifdef WITH_DRACO
#include "draco.h"
#endif
#ifdef JIT
#include "jit/compemu.h"
#include <signal.h>
volatile int jit_exception_pending = 0;
/* True while exec_nostats()/execute_normal() interpret instructions under
 * the JIT run loop. In that state guest registers are CURRENT in `regs`,
 * so a bus error may be delivered synchronously (longjmp) - which boot-time
 * hardware probes with tight catch windows require. In compiled code the
 * registers live in host registers and only DEFERRED delivery is safe. */
volatile int jit_in_interpreter = 0;
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
#include <setjmp.h>
jmp_buf jit_bus_error_jmpbuf;
volatile bool jit_in_compiled_code = false;
#endif
#else
/* Need to have these somewhere */
bool check_prefs_changed_comp(bool checkonly) { return false; }
#endif
/* For faster JIT cycles handling */
// int pissoff = 0;

/* Opcode of faulting instruction */
static uae_u32 last_op_for_exception_3;
/* PC at fault time */
static uaecptr last_addr_for_exception_3;
/* Address that generated the exception */
static uaecptr last_fault_for_exception_3;
/* read (0) or write (1) access */
static bool last_writeaccess_for_exception_3;
/* size */
static bool last_size_for_exception_3;
/* FC */
static int last_fc_for_exception_3;
/* Data (1) or instruction fetch (0) */
static int last_di_for_exception_3;
/* not instruction */
static bool last_notinstruction_for_exception_3;
/* set when writing exception stack frame */
static int exception_in_exception;
/* secondary SR for handling 68040 bug */
static uae_u16 last_sr_for_exception3;

static void exception3_read_special(uae_u32 opcode, uaecptr addr, int size, int fc);

// uint8_t real_irq;

int mmu_enabled, mmu_triggered;
int cpu_cycles;
int hardware_bus_error;
static int baseclock;
int m68k_pc_indirect;
bool m68k_interrupt_delay;
int slow_cpu_access;
static bool m68k_accurate_ipl;
static bool m68k_reset_delay;
static bool ismoves_nommu;
static bool need_opcode_swap;

static volatile uae_atomic uae_interrupt;
static volatile uae_atomic uae_interrupts2[IRQ_SOURCE_MAX];
static volatile uae_atomic uae_interrupts6[IRQ_SOURCE_MAX];

static int cacheisets04060, cacheisets04060mask, cacheitag04060mask;
static int cachedsets04060, cachedsets04060mask, cachedtag04060mask;

static int cpu_prefs_changed_flag;

int cpuipldelay2, cpuipldelay4;
int cpucycleunit;
int cpu_tracer;

const int areg_byteinc[] = {1, 1, 1, 1, 1, 1, 1, 2};
const int imm8_table[] = {8, 1, 2, 3, 4, 5, 6, 7};

int movem_index1[256];
int movem_index2[256];
int movem_next[256];

cpuop_func *cpufunctbl[65536];
cpuop_func_noret *cpufunctbl_noret[65536];
cpuop_func *loop_mode_table[65536];

struct cputbl_data
{
	uae_s16 length;
	uae_s8 disp020[2];
	uae_s8 branch;
};
static struct cputbl_data cpudatatbl[65536];

struct mmufixup mmufixup[2];

#define COUNT_INSTRS 0
#define MC68060_PCR 0x04300000
#define MC68EC060_PCR 0x04310000

static uae_u64 fake_srp_030, fake_crp_030;
static uae_u32 fake_tt0_030, fake_tt1_030, fake_tc_030;
static uae_u16 fake_mmusr_030;

static struct cache020 caches020[CACHELINES020];
static struct cache030 icaches030[CACHELINES030];
static struct cache030 dcaches030[CACHELINES030];
static int icachelinecnt, icachehalfline;
static int dcachelinecnt;
static struct cache040 icaches040[CACHESETS060];
static struct cache040 dcaches040[CACHESETS060];
static int cache_lastline;

static int fallback_cpu_model, fallback_mmu_model, fallback_fpu_model;
static bool fallback_cpu_compatible, fallback_cpu_address_space_24;
static struct regstruct fallback_regs;
static int fallback_new_cpu_model;

int cpu_last_stop_vpos, cpu_stopped_lines;

/* flush_icache is only (re)assigned inside JIT init (compemu_support_arm:
 * build_comp), which never runs when cachesize==0. But the 040-MMU opcode
 * handlers (op_f408_31 etc: CINV/CPUSH with bit7 set) call it UNGUARDED -
 * first EmuTOS CPUSHA under 'mmu 68040' jumped through NULL (host pc=0,
 * lr in op_f408_31_ff). Give it a no-op default so interpreter-only runs
 * are safe; JIT init overwrites it with the real lazy/hard flush. */
static void flush_icache_noop(int v) { (void)v; }
void (*flush_icache)(int) = flush_icache_noop;

#if COUNT_INSTRS
static unsigned long int instrcount[65536];
static uae_u16 opcodenums[65536];

static int compfn(const void *el1, const void *el2)
{
	return instrcount[*(const uae_u16 *)el1] < instrcount[*(const uae_u16 *)el2];
}

static TCHAR *icountfilename(void)
{
	TCHAR *name = getenv("INSNCOUNT");
	if (name)
		return name;
	return COUNT_INSTRS == 2 ? "frequent.68k" : "insncount";
}

void dump_counts(void)
{
	FILE *f = fopen(icountfilename(), "w");
	unsigned long int total;
	int i;

	write_log(_T("Writing instruction count file...\n"));
	for (i = 0; i < 65536; i++)
	{
		opcodenums[i] = i;
		total += instrcount[i];
	}
	qsort(opcodenums, 65536, sizeof(uae_u16), compfn);

	fprintf(f, "Total: %lu\n", total);
	for (i = 0; i < 65536; i++)
	{
		unsigned long int cnt = instrcount[opcodenums[i]];
		struct instr *dp;
		struct mnemolookup *lookup;
		if (!cnt)
			break;
		dp = table68k + opcodenums[i];
		for (lookup = lookuptab; lookup->mnemo != dp->mnemo; lookup++)
			;
		fprintf(f, "%04x: %lu %s\n", opcodenums[i], cnt, lookup->name);
	}
	fclose(f);
}
#else
void dump_counts()
{
}
#endif

/*

 ok, all this to "record" current instruction state
 for later 100% cycle-exact restoring

 */

static uae_u32 (*x2_prefetch)(int);
static uae_u32 (*x2_prefetch_long)(int);
static uae_u32 (*x2_next_iword)();
static uae_u32 (*x2_next_ilong)();
static uae_u32 (*x2_get_ilong)(int);
static uae_u32 (*x2_get_iword)(int);
static uae_u32 (*x2_get_ibyte)(int);
static uae_u32 (*x2_get_long)(uaecptr);
static uae_u32 (*x2_get_word)(uaecptr);
static uae_u32 (*x2_get_byte)(uaecptr);
static void (*x2_put_long)(uaecptr, uae_u32);
static void (*x2_put_word)(uaecptr, uae_u32);
static void (*x2_put_byte)(uaecptr, uae_u32);
static void (*x2_do_cycles)(int);
static void (*x2_do_cycles_pre)(int);
static void (*x2_do_cycles_post)(int, uae_u32);

uae_u32 (*x_prefetch)(int);
uae_u32 (*x_next_iword)();
uae_u32 (*x_next_ilong)();
uae_u32 (*x_get_ilong)(int);
uae_u32 (*x_get_iword)(int);
uae_u32 (*x_get_ibyte)(int);
uae_u32 (*x_get_long)(uaecptr);
uae_u32 (*x_get_word)(uaecptr);
uae_u32 (*x_get_byte)(uaecptr);
void (*x_put_long)(uaecptr, uae_u32);
void (*x_put_word)(uaecptr, uae_u32);
void (*x_put_byte)(uaecptr, uae_u32);

uae_u32 (*x_cp_next_iword)();
uae_u32 (*x_cp_next_ilong)();
uae_u32 (*x_cp_get_long)(uaecptr);
uae_u32 (*x_cp_get_word)(uaecptr);
uae_u32 (*x_cp_get_byte)(uaecptr);
void (*x_cp_put_long)(uaecptr, uae_u32);
void (*x_cp_put_word)(uaecptr, uae_u32);
void (*x_cp_put_byte)(uaecptr, uae_u32);
uae_u32(REGPARAM3 *x_cp_get_disp_ea_020)(uae_u32 base, int idx) REGPARAM;

void (*x_do_cycles)(int);
void (*x_do_cycles_pre)(int);
void (*x_do_cycles_post)(int, uae_u32);

uae_u32 (*x_phys_get_iword)(uaecptr);
uae_u32 (*x_phys_get_ilong)(uaecptr);
uae_u32 (*x_phys_get_byte)(uaecptr);
uae_u32 (*x_phys_get_word)(uaecptr);
uae_u32 (*x_phys_get_long)(uaecptr);
void (*x_phys_put_byte)(uaecptr, uae_u32);
void (*x_phys_put_word)(uaecptr, uae_u32);
void (*x_phys_put_long)(uaecptr, uae_u32);

bool (*is_super_access)(bool);

static void set_x_cp_funcs()
{
	x_cp_put_long = x_put_long;
	x_cp_put_word = x_put_word;
	x_cp_put_byte = x_put_byte;
	x_cp_get_long = x_get_long;
	x_cp_get_word = x_get_word;
	x_cp_get_byte = x_get_byte;
	x_cp_next_iword = x_next_iword;
	x_cp_next_ilong = x_next_ilong;
	x_cp_get_disp_ea_020 = x_get_disp_ea_020;

	if (currprefs.mmu_model == 68030)
	{
		if (currprefs.cpu_compatible)
		{
			x_cp_put_long = put_long_mmu030c_state;
			x_cp_put_word = put_word_mmu030c_state;
			x_cp_put_byte = put_byte_mmu030c_state;
			x_cp_get_long = get_long_mmu030c_state;
			x_cp_get_word = get_word_mmu030c_state;
			x_cp_get_byte = get_byte_mmu030c_state;
			x_cp_next_iword = next_iword_mmu030c_state;
			x_cp_next_ilong = next_ilong_mmu030c_state;
			x_cp_get_disp_ea_020 = get_disp_ea_020_mmu030c;
		}
		else
		{
			x_cp_put_long = put_long_mmu030_state;
			x_cp_put_word = put_word_mmu030_state;
			x_cp_put_byte = put_byte_mmu030_state;
			x_cp_get_long = get_long_mmu030_state;
			x_cp_get_word = get_word_mmu030_state;
			x_cp_get_byte = get_byte_mmu030_state;
			x_cp_next_iword = next_iword_mmu030_state;
			x_cp_next_ilong = next_ilong_mmu030_state;
			x_cp_get_disp_ea_020 = get_disp_ea_020_mmu030;
		}
	}
}

static struct cputracestruct cputrace;

#if CPUTRACE_DEBUG
static void validate_trace(void)
{
	for (int i = 0; i < cputrace.memoryoffset; i++)
	{
		struct cputracememory *ctm = &cputrace.ctm[i];
		if (ctm->data == 0xdeadf00d)
		{
			write_log(_T("unfinished write operation %d %08x\n"), i, ctm->addr);
		}
	}
}
#endif

static void debug_trace()
{
	if (cputrace.writecounter > 10000 || cputrace.readcounter > 10000)
		write_log(_T("cputrace.readcounter=%d cputrace.writecounter=%d\n"), cputrace.readcounter, cputrace.writecounter);
}

STATIC_INLINE void clear_trace()
{
#if CPUTRACE_DEBUG
	validate_trace();
#endif
	if (cputrace.memoryoffset == MAX_CPUTRACESIZE)
		return;
	struct cputracememory *ctm = &cputrace.ctm[cputrace.memoryoffset++];
	if (cputrace.memoryoffset == MAX_CPUTRACESIZE)
	{
		write_log(_T("CPUTRACE overflow, stopping tracing.\n"));
		return;
	}
	ctm->mode = 0;
	cputrace.cyclecounter = 0;
	cputrace.cyclecounter_pre = cputrace.cyclecounter_post = 0;
}
static void set_trace(uaecptr addr, int accessmode, int size)
{
#if CPUTRACE_DEBUG
	validate_trace();
#endif
	if (cputrace.memoryoffset == MAX_CPUTRACESIZE)
		return;
	struct cputracememory *ctm = &cputrace.ctm[cputrace.memoryoffset++];
	if (cputrace.memoryoffset == MAX_CPUTRACESIZE)
	{
		write_log(_T("CPUTRACE overflow, stopping tracing.\n"));
		return;
	}
	ctm->addr = addr;
	ctm->data = 0xdeadf00d;
	ctm->mode = accessmode | (size << 4);
	ctm->flags = 1;
	cputrace.cyclecounter_pre = -1;
	if (accessmode == 1)
		cputrace.writecounter++;
	else
		cputrace.readcounter++;
	debug_trace();
}
static void add_trace(uaecptr addr, uae_u32 val, int accessmode, int size)
{
	if (cputrace.memoryoffset < 1)
	{
#if CPUTRACE_DEBUG
		write_log(_T("add_trace memoryoffset=%d!\n"), cputrace.memoryoffset);
#endif
		return;
	}
	int mode = accessmode | (size << 4);
	struct cputracememory *ctm = &cputrace.ctm[cputrace.memoryoffset - 1];
	ctm->addr = addr;
	ctm->data = val;
	if (!ctm->mode)
	{
		ctm->mode = mode;
		if (accessmode == 1)
			cputrace.writecounter++;
		else
			cputrace.readcounter++;
	}
	ctm->flags = 0;
	debug_trace();
	cputrace.cyclecounter_pre = cputrace.cyclecounter_post = 0;
}

static void check_trace2()
{
	if (cputrace.readcounter || cputrace.writecounter ||
		cputrace.cyclecounter || cputrace.cyclecounter_pre || cputrace.cyclecounter_post)
		write_log(_T("CPU tracer invalid state during playback!\n"));
}

static bool check_trace()
{
	if (!cpu_tracer)
		return true;
	if (!cputrace.readcounter && !cputrace.writecounter && !cputrace.cyclecounter)
	{
		if (cpu_tracer != -2)
		{
			write_log(_T("CPU trace: dma_cycle() enabled. %08x %08x NOW=%08x\n"),
					  cputrace.cyclecounter_pre, cputrace.cyclecounter_post, get_cycles());
			cpu_tracer = -2; // dma_cycle() allowed to work now
		}
	}
	if (cputrace.readcounter || cputrace.writecounter ||
		cputrace.cyclecounter || cputrace.cyclecounter_pre || cputrace.cyclecounter_post)
		return false;
	x_prefetch = x2_prefetch;
	x_get_ilong = x2_get_ilong;
	x_get_iword = x2_get_iword;
	x_get_ibyte = x2_get_ibyte;
	x_next_iword = x2_next_iword;
	x_next_ilong = x2_next_ilong;
	x_put_long = x2_put_long;
	x_put_word = x2_put_word;
	x_put_byte = x2_put_byte;
	x_get_long = x2_get_long;
	x_get_word = x2_get_word;
	x_get_byte = x2_get_byte;
	x_do_cycles = x2_do_cycles;
	x_do_cycles_pre = x2_do_cycles_pre;
	x_do_cycles_post = x2_do_cycles_post;
	set_x_cp_funcs();
	write_log(_T("CPU tracer playback complete. STARTCYCLES=%016llx NOWCYCLES=%016llx\n"), cputrace.startcycles, get_cycles());
	cputrace.needendcycles = 1;
	cpu_tracer = 0;
	return true;
}

static bool get_trace(uaecptr addr, int accessmode, int size, uae_u32 *data)
{
	int mode = accessmode | (size << 4);
	for (int i = 0; i < cputrace.memoryoffset; i++)
	{
		struct cputracememory *ctm = &cputrace.ctm[i];
		if (ctm->addr == addr && ctm->mode == mode)
		{
			ctm->mode = 0;
			write_log(_T("CPU trace: GET %d: PC=%08x %08x=%08x %d %d %08x/%08x/%08x %d/%d (%08x)\n"),
					  i, cputrace.pc, addr, ctm->data, accessmode, size,
					  cputrace.cyclecounter, cputrace.cyclecounter_pre, cputrace.cyclecounter_post,
					  cputrace.readcounter, cputrace.writecounter, get_cycles());
			if (accessmode == 1)
				cputrace.writecounter--;
			else
				cputrace.readcounter--;
			if (cputrace.writecounter == 0 && cputrace.readcounter == 0)
			{
				if (ctm->flags & 4)
				{
					if (cputrace.cyclecounter_post)
					{
						int c = cputrace.cyclecounter_post;
						cputrace.cyclecounter_post = 0;
						x_do_cycles(c);
						check_trace();
						*data = ctm->data;
						if ((ctm->flags & 1) && !(ctm->flags & 2))
						{
							return true; // argh, need to rerun the memory access..
						}
					}
					// if cyclecounter_pre > 0, it gets handled during memory access rerun
					check_trace();
					*data = ctm->data;
					if ((ctm->flags & 1) && !(ctm->flags & 2))
					{
						return true; // argh, need to rerun the memory access..
					}
				}
				else
				{
					if (cputrace.cyclecounter_post)
					{
						int c = cputrace.cyclecounter_post;
						cputrace.cyclecounter_post = 0;
						x_do_cycles(c);
					}
					else if (cputrace.cyclecounter_pre)
					{
						check_trace();
						*data = ctm->data;
						return true; // argh, need to rerun the memory access..
					}
				}
			}
			check_trace();

			// Partially fix 6.0.0-6.0.3 statefiles where 68000 word read value was stored as a zero.
			// This can be only fixed when it was 68000 instruction prefetch.
			int statefile_version = get_statefile_version();
			if (statefile_version >= 0x00060000 && statefile_version <= 0x00060003)
			{
				if (!ctm->data && accessmode == 2 && currprefs.cpu_model <= 68010 && currprefs.cpu_cycle_exact && addr > regs.pc && addr < regs.pc + 20)
				{
					return true;
				}
			}

			*data = ctm->data;
			return false;
		}
	}
	if (cputrace.cyclecounter_post)
	{
		int c = cputrace.cyclecounter_post;
		cputrace.cyclecounter_post = 0;
		check_trace();
		check_trace2();
		x_do_cycles(c);
		return false;
	}
	if ((cputrace.writecounter > 0 || cputrace.readcounter > 0) && cputrace.cyclecounter_pre)
	{
		gui_message(_T("CPU trace: GET %08x %d %d (%d %d %d) NOT FOUND!\n"),
					addr, accessmode, size, cputrace.readcounter, cputrace.writecounter, cputrace.cyclecounter_pre);
	}
	check_trace();
	*data = 0;
	return true;
}

static uae_u32 cputracefunc_x_prefetch(int o)
{
	uae_u32 pc = m68k_getpc();
	set_trace(pc + o, 2, 2);
	uae_u32 v = x2_prefetch(o);
	add_trace(pc + o, v, 2, 2);
	return v;
}
static uae_u32 cputracefunc2_x_prefetch(int o)
{
	uae_u32 v;
	if (get_trace(m68k_getpc() + o, 2, 2, &v))
	{
		v = x2_prefetch(o);
		check_trace2();
	}
	return v;
}

static uae_u32 cputracefunc_x_next_iword()
{
	uae_u32 pc = m68k_getpc();
	set_trace(pc, 2, 2);
	uae_u32 v = x2_next_iword();
	add_trace(pc, v, 2, 2);
	return v;
}
static uae_u32 cputracefunc_x_next_ilong()
{
	uae_u32 pc = m68k_getpc();
	set_trace(pc, 2, 4);
	uae_u32 v = x2_next_ilong();
	add_trace(pc, v, 2, 4);
	return v;
}
static uae_u32 cputracefunc2_x_next_iword()
{
	uae_u32 v;
	if (get_trace(m68k_getpc(), 2, 2, &v))
	{
		v = x2_next_iword();
		check_trace2();
	}
	return v;
}
static uae_u32 cputracefunc2_x_next_ilong()
{
	uae_u32 v;
	if (get_trace(m68k_getpc(), 2, 4, &v))
	{
		v = x2_next_ilong();
		check_trace2();
	}
	return v;
}

static uae_u32 cputracefunc_x_get_ilong(int o)
{
	uae_u32 pc = m68k_getpc();
	set_trace(pc + o, 2, 4);
	uae_u32 v = x2_get_ilong(o);
	add_trace(pc + o, v, 2, 4);
	return v;
}
static uae_u32 cputracefunc_x_get_iword(int o)
{
	uae_u32 pc = m68k_getpc();
	set_trace(pc + o, 2, 2);
	uae_u32 v = x2_get_iword(o);
	add_trace(pc + o, v, 2, 2);
	return v;
}
static uae_u32 cputracefunc_x_get_ibyte(int o)
{
	uae_u32 pc = m68k_getpc();
	set_trace(pc + o, 2, 1);
	uae_u32 v = x2_get_ibyte(o);
	add_trace(pc + o, v, 2, 1);
	return v;
}
static uae_u32 cputracefunc2_x_get_ilong(int o)
{
	uae_u32 v;
	if (get_trace(m68k_getpc() + o, 2, 4, &v))
	{
		v = x2_get_ilong(o);
		check_trace2();
	}
	return v;
}
static uae_u32 cputracefunc2_x_get_iword(int o)
{
	uae_u32 v;
	if (get_trace(m68k_getpc() + o, 2, 2, &v))
	{
		v = x2_get_iword(o);
		check_trace2();
	}
	return v;
}
static uae_u32 cputracefunc2_x_get_ibyte(int o)
{
	uae_u32 v;
	if (get_trace(m68k_getpc() + o, 2, 1, &v))
	{
		v = x2_get_ibyte(o);
		check_trace2();
	}
	return v;
}

static uae_u32 cputracefunc_x_get_long(uaecptr o)
{
	set_trace(o, 0, 4);
	uae_u32 v = x2_get_long(o);
	add_trace(o, v, 0, 4);
	return v;
}
static uae_u32 cputracefunc_x_get_word(uaecptr o)
{
	set_trace(o, 0, 2);
	uae_u32 v = x2_get_word(o);
	add_trace(o, v, 0, 2);
	return v;
}
static uae_u32 cputracefunc_x_get_byte(uaecptr o)
{
	set_trace(o, 0, 1);
	uae_u32 v = x2_get_byte(o);
	add_trace(o, v, 0, 1);
	return v;
}
static uae_u32 cputracefunc2_x_get_long(uaecptr o)
{
	uae_u32 v;
	if (get_trace(o, 0, 4, &v))
	{
		v = x2_get_long(o);
		check_trace2();
	}
	return v;
}
static uae_u32 cputracefunc2_x_get_word(uaecptr o)
{
	uae_u32 v;
	if (get_trace(o, 0, 2, &v))
	{
		v = x2_get_word(o);
		check_trace2();
	}
	return v;
}
static uae_u32 cputracefunc2_x_get_byte(uaecptr o)
{
	uae_u32 v;
	if (get_trace(o, 0, 1, &v))
	{
		v = x2_get_byte(o);
		check_trace2();
	}
	return v;
}

static void cputracefunc_x_put_long(uaecptr o, uae_u32 val)
{
	clear_trace();
	add_trace(o, val, 1, 4);
	x2_put_long(o, val);
}
static void cputracefunc_x_put_word(uaecptr o, uae_u32 val)
{
	clear_trace();
	add_trace(o, val, 1, 2);
	x2_put_word(o, val);
}
static void cputracefunc_x_put_byte(uaecptr o, uae_u32 val)
{
	clear_trace();
	add_trace(o, val, 1, 1);
	x2_put_byte(o, val);
}
static void cputracefunc2_x_put_long(uaecptr o, uae_u32 val)
{
	uae_u32 v;
	if (get_trace(o, 1, 4, &v))
	{
		x2_put_long(o, val);
		check_trace2();
	}
	if (v != val)
		write_log(_T("cputracefunc2_x_put_long %d <> %d\n"), v, val);
}
static void cputracefunc2_x_put_word(uaecptr o, uae_u32 val)
{
	uae_u32 v;
	if (get_trace(o, 1, 2, &v))
	{
		x2_put_word(o, val);
		check_trace2();
	}
	if (v != val)
		write_log(_T("cputracefunc2_x_put_word %d <> %d\n"), v, val);
}
static void cputracefunc2_x_put_byte(uaecptr o, uae_u32 val)
{
	uae_u32 v;
	if (get_trace(o, 1, 1, &v))
	{
		x2_put_byte(o, val);
		check_trace2();
	}
	if (v != val)
		write_log(_T("cputracefunc2_x_put_byte %d <> %d\n"), v, val);
}

static void cputracefunc_x_do_cycles(int cycles)
{
	while (cycles >= CYCLE_UNIT)
	{
		cputrace.cyclecounter += CYCLE_UNIT;
		cycles -= CYCLE_UNIT;
		x2_do_cycles(CYCLE_UNIT);
	}
	if (cycles > 0)
	{
		cputrace.cyclecounter += cycles;
		x2_do_cycles(cycles);
	}
}

static void cputracefunc2_x_do_cycles(int cycles)
{
	if (cputrace.cyclecounter > cycles)
	{
		cputrace.cyclecounter -= cycles;
		return;
	}
	cycles -= cputrace.cyclecounter;
	cputrace.cyclecounter = 0;
	check_trace();
	x_do_cycles = x2_do_cycles;
	if (cycles > 0)
		x_do_cycles(cycles);
}

static void cputracefunc_x_do_cycles_pre(int cycles)
{
	cputrace.cyclecounter_post = 0;
	cputrace.cyclecounter_pre = 0;
	while (cycles >= CYCLE_UNIT)
	{
		cycles -= CYCLE_UNIT;
		cputrace.cyclecounter_pre += CYCLE_UNIT;
		x2_do_cycles_pre(CYCLE_UNIT);
	}
	if (cycles > 0)
	{
		x2_do_cycles_pre(cycles);
		cputrace.cyclecounter_pre += cycles;
	}
	cputrace.cyclecounter_pre = 0;
}
// cyclecounter_pre = how many cycles we need to SWALLOW
// -1 = rerun whole access
static void cputracefunc2_x_do_cycles_pre(int cycles)
{
	if (cputrace.cyclecounter_pre == -1)
	{
		cputrace.cyclecounter_pre = 0;
		check_trace();
		check_trace2();
		x_do_cycles(cycles);
		return;
	}
	if (cputrace.cyclecounter_pre > cycles)
	{
		cputrace.cyclecounter_pre -= cycles;
		return;
	}
	cycles -= cputrace.cyclecounter_pre;
	cputrace.cyclecounter_pre = 0;
	check_trace();
	if (cycles > 0)
		x_do_cycles(cycles);
}

static void cputracefunc_x_do_cycles_post(int cycles, uae_u32 v)
{
	if (cputrace.memoryoffset < 1)
	{
#if CPUTRACE_DEBUG
		write_log(_T("cputracefunc_x_do_cycles_post memoryoffset=%d!\n"), cputrace.memoryoffset);
#endif
		x2_do_cycles_post(cycles, v);
		return;
	}
	struct cputracememory *ctm = &cputrace.ctm[cputrace.memoryoffset - 1];
	ctm->data = v;
	ctm->flags = 0;
	cputrace.cyclecounter_post = cycles;
	cputrace.cyclecounter_pre = 0;
	while (cycles >= CYCLE_UNIT)
	{
		cycles -= CYCLE_UNIT;
		cputrace.cyclecounter_post -= CYCLE_UNIT;
		x2_do_cycles_post(CYCLE_UNIT, v);
	}
	if (cycles > 0)
	{
		cputrace.cyclecounter_post -= cycles;
		x2_do_cycles_post(cycles, v);
	}
	cputrace.cyclecounter_post = 0;
}
// cyclecounter_post = how many cycles we need to WAIT
static void cputracefunc2_x_do_cycles_post(int cycles, uae_u32 v)
{
	int c;
	if (cputrace.cyclecounter_post)
	{
		c = cputrace.cyclecounter_post;
		cputrace.cyclecounter_post = 0;
	}
	else
	{
		c = cycles;
	}
	check_trace();
	if (c > 0)
		x_do_cycles(c);
}

static void do_cycles_post(int cycles, uae_u32 v)
{
	do_cycles(cycles);
}
static void do_cycles_ce_post(int cycles, uae_u32 v)
{
	do_cycles_ce(cycles);
}
static void do_cycles_ce020_post(int cycles, uae_u32 v)
{
	do_cycles_ce020(cycles);
}

static uae_u8 dcache_check_nommu(uaecptr addr, bool write, uae_u32 size)
{
	return ce_cachable[addr >> 16];
}

static void mem_access_delay_long_write_ce030_cicheck(uaecptr addr, uae_u32 v)
{
	mem_access_delay_long_write_ce020(addr, v);
	mmu030_cache_state = ce_cachable[addr >> 16];
}
static void mem_access_delay_word_write_ce030_cicheck(uaecptr addr, uae_u32 v)
{
	mem_access_delay_word_write_ce020(addr, v);
	mmu030_cache_state = ce_cachable[addr >> 16];
}
static void mem_access_delay_byte_write_ce030_cicheck(uaecptr addr, uae_u32 v)
{
	mem_access_delay_byte_write_ce020(addr, v);
	mmu030_cache_state = ce_cachable[addr >> 16];
}

static void put_long030_cicheck(uaecptr addr, uae_u32 v)
{
	put_long(addr, v);
	mmu030_cache_state = ce_cachable[addr >> 16];
}
static void put_word030_cicheck(uaecptr addr, uae_u32 v)
{
	put_word(addr, v);
	mmu030_cache_state = ce_cachable[addr >> 16];
}
static void put_byte030_cicheck(uaecptr addr, uae_u32 v)
{
	put_byte(addr, v);
	mmu030_cache_state = ce_cachable[addr >> 16];
}

static uae_u32 (*icache_fetch)(uaecptr);
static uae_u16 (*icache_fetch_word)(uaecptr);
static uae_u32 (*dcache_lget)(uaecptr);
static uae_u32 (*dcache_wget)(uaecptr);
static uae_u32 (*dcache_bget)(uaecptr);
static uae_u8 (*dcache_check)(uaecptr, bool, uae_u32);
static void (*dcache_lput)(uaecptr, uae_u32);
static void (*dcache_wput)(uaecptr, uae_u32);
static void (*dcache_bput)(uaecptr, uae_u32);

uae_u32 (*read_data_030_bget)(uaecptr);
uae_u32 (*read_data_030_wget)(uaecptr);
uae_u32 (*read_data_030_lget)(uaecptr);
void (*write_data_030_bput)(uaecptr, uae_u32);
void (*write_data_030_wput)(uaecptr, uae_u32);
void (*write_data_030_lput)(uaecptr, uae_u32);

uae_u32 (*read_data_030_fc_bget)(uaecptr, uae_u32);
uae_u32 (*read_data_030_fc_wget)(uaecptr, uae_u32);
uae_u32 (*read_data_030_fc_lget)(uaecptr, uae_u32);
void (*write_data_030_fc_bput)(uaecptr, uae_u32, uae_u32);
void (*write_data_030_fc_wput)(uaecptr, uae_u32, uae_u32);
void (*write_data_030_fc_lput)(uaecptr, uae_u32, uae_u32);

static void set_x_ifetches()
{
	if (m68k_pc_indirect)
	{
		if (currprefs.cachesize)
		{
			// indirect via addrbank
			x_get_ilong = get_iilong_jit;
			x_get_iword = get_iiword_jit;
			x_get_ibyte = get_iibyte_jit;
			x_next_iword = next_iiword_jit;
			x_next_ilong = next_iilong_jit;
		}
		else
		{
			// indirect via addrbank
			x_get_ilong = get_iilong;
			x_get_iword = get_iiword;
			x_get_ibyte = get_iibyte;
			x_next_iword = next_iiword;
			x_next_ilong = next_iilong;
		}
	}
	else
	{
		// direct to memory
		x_get_ilong = get_dilong;
		x_get_iword = get_diword;
		x_get_ibyte = get_dibyte;
		x_next_iword = next_diword;
		x_next_ilong = next_dilong;
	}
}

static bool is_super_access_68000(bool read)
{
	return regs.s;
}
static bool nommu_is_super_access(bool read)
{
	if (!ismoves_nommu)
	{
		return regs.s;
	}
	else
	{
		uae_u32 fc = read ? regs.sfc : regs.dfc;
		return (fc & 4) != 0;
	}
}

// indirect memory access functions
static void set_x_funcs()
{
	if (currprefs.cpu_model >= 68010)
	{
		if (currprefs.mmu_model == 68030)
		{
			is_super_access = mmu030_is_super_access;
		}
		else if (currprefs.mmu_model >= 68040)
		{
			is_super_access = mmu_is_super_access;
		}
		else
		{
			is_super_access = nommu_is_super_access;
		}
	}
	else
	{
		is_super_access = is_super_access_68000;
	}

	if (currprefs.mmu_model)
	{
		if (currprefs.cpu_model == 68060)
		{

			x_prefetch = get_iword_mmu060;
			x_get_ilong = get_ilong_mmu060;
			x_get_iword = get_iword_mmu060;
			x_get_ibyte = get_ibyte_mmu060;
			x_next_iword = next_iword_mmu060;
			x_next_ilong = next_ilong_mmu060;
			x_put_long = put_long_mmu060;
			x_put_word = put_word_mmu060;
			x_put_byte = put_byte_mmu060;
			x_get_long = get_long_mmu060;
			x_get_word = get_word_mmu060;
			x_get_byte = get_byte_mmu060;
		}
		else if (currprefs.cpu_model == 68040)
		{

			x_prefetch = get_iword_mmu040;
			x_get_ilong = get_ilong_mmu040;
			x_get_iword = get_iword_mmu040;
			x_get_ibyte = get_ibyte_mmu040;
			x_next_iword = next_iword_mmu040;
			x_next_ilong = next_ilong_mmu040;
			x_put_long = put_long_mmu040;
			x_put_word = put_word_mmu040;
			x_put_byte = put_byte_mmu040;
			x_get_long = get_long_mmu040;
			x_get_word = get_word_mmu040;
			x_get_byte = get_byte_mmu040;
		}
		else
		{

			if (currprefs.cpu_memory_cycle_exact)
			{
				x_prefetch = get_iword_mmu030c_state;
				x_get_ilong = get_ilong_mmu030c_state;
				x_get_iword = get_iword_mmu030c_state;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_mmu030c_state;
				x_next_ilong = next_ilong_mmu030c_state;
			}
			else if (currprefs.cpu_compatible)
			{
				x_prefetch = get_iword_mmu030c_state;
				x_get_ilong = get_ilong_mmu030c_state;
				x_get_iword = get_iword_mmu030c_state;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_mmu030c_state;
				x_next_ilong = next_ilong_mmu030c_state;
			}
			else
			{
				x_prefetch = get_iword_mmu030;
				x_get_ilong = get_ilong_mmu030;
				x_get_iword = get_iword_mmu030;
				x_get_ibyte = get_ibyte_mmu030;
				x_next_iword = next_iword_mmu030;
				x_next_ilong = next_ilong_mmu030;
			}
			x_put_long = put_long_mmu030;
			x_put_word = put_word_mmu030;
			x_put_byte = put_byte_mmu030;
			x_get_long = get_long_mmu030;
			x_get_word = get_word_mmu030;
			x_get_byte = get_byte_mmu030;
			if (currprefs.cpu_data_cache)
			{
				x_put_long = put_long_dc030;
				x_put_word = put_word_dc030;
				x_put_byte = put_byte_dc030;
				x_get_long = get_long_dc030;
				x_get_word = get_word_dc030;
				x_get_byte = get_byte_dc030;
			}
		}
		if (currprefs.cpu_cycle_exact)
		{
			x_do_cycles = do_cycles_ce020;
			x_do_cycles_pre = do_cycles_ce020;
			x_do_cycles_post = do_cycles_ce020_post;
		}
		else
		{
			x_do_cycles = do_cycles;
			x_do_cycles_pre = do_cycles;
			x_do_cycles_post = do_cycles_post;
		}
	}
	else if (currprefs.cpu_model < 68020)
	{
		// 68000/010
		if (currprefs.cpu_cycle_exact)
		{
			x_prefetch = get_word_ce000_prefetch;
			x_get_ilong = nullptr;
			x_get_iword = get_wordi_ce000;
			x_get_ibyte = nullptr;
			x_next_iword = nullptr;
			x_next_ilong = nullptr;
			x_put_long = put_long_ce000;
			x_put_word = put_word_ce000;
			x_put_byte = put_byte_ce000;
			x_get_long = get_long_ce000;
			x_get_word = get_word_ce000;
			x_get_byte = get_byte_ce000;
			x_do_cycles = do_cycles_ce;
			x_do_cycles_pre = do_cycles_ce;
			x_do_cycles_post = do_cycles_ce_post;
		}
		else if (currprefs.cpu_memory_cycle_exact)
		{
			// cpu_memory_cycle_exact + cpu_compatible
			x_prefetch = get_word_000_prefetch;
			x_get_ilong = nullptr;
			x_get_iword = get_iiword;
			x_get_ibyte = get_iibyte;
			x_next_iword = nullptr;
			x_next_ilong = nullptr;
			x_put_long = put_long_ce000;
			x_put_word = put_word_ce000;
			x_put_byte = put_byte_ce000;
			x_get_long = get_long_ce000;
			x_get_word = get_word_ce000;
			x_get_byte = get_byte_ce000;
			x_do_cycles = do_cycles;
			x_do_cycles_pre = do_cycles;
			x_do_cycles_post = do_cycles_post;
		}
		else if (currprefs.cpu_compatible)
		{
			// cpu_compatible only
			x_prefetch = get_word_000_prefetch;
			x_get_ilong = nullptr;
			x_get_iword = get_iiword;
			x_get_ibyte = get_iibyte;
			x_next_iword = nullptr;
			x_next_ilong = nullptr;
			x_put_long = put_long_compatible;
			x_put_word = put_word_compatible;
			x_put_byte = put_byte_compatible;
			x_get_long = get_long_compatible;
			x_get_word = get_word_compatible;
			x_get_byte = get_byte_compatible;
			x_do_cycles = do_cycles;
			x_do_cycles_pre = do_cycles;
			x_do_cycles_post = do_cycles_post;
		}
		else
		{
			x_prefetch = nullptr;
			x_get_ilong = get_dilong;
			x_get_iword = get_diword;
			x_get_ibyte = get_dibyte;
			x_next_iword = next_diword;
			x_next_ilong = next_dilong;
			x_put_long = put_long;
			x_put_word = put_word;
			x_put_byte = put_byte;
			x_get_long = get_long;
			x_get_word = get_word;
			x_get_byte = get_byte;
			x_do_cycles = do_cycles;
			x_do_cycles_pre = do_cycles;
			x_do_cycles_post = do_cycles_post;
		}
	}
	else if (!currprefs.cpu_cycle_exact)
	{
		// 68020+ no ce
		if (currprefs.cpu_memory_cycle_exact)
		{
			// cpu_memory_cycle_exact + cpu_compatible
			if (currprefs.cpu_model == 68020 && !currprefs.cachesize)
			{
				x_prefetch = get_word_020_prefetch;
				x_get_ilong = get_long_020_prefetch;
				x_get_iword = get_word_020_prefetch;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_020_prefetch;
				x_next_ilong = next_ilong_020_prefetch;
				x_put_long = put_long_ce020;
				x_put_word = put_word_ce020;
				x_put_byte = put_byte_ce020;
				x_get_long = get_long_ce020;
				x_get_word = get_word_ce020;
				x_get_byte = get_byte_ce020;
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
			else if (currprefs.cpu_model == 68030 && !currprefs.cachesize)
			{
				x_prefetch = get_word_030_prefetch;
				x_get_ilong = get_long_030_prefetch;
				x_get_iword = get_word_030_prefetch;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_030_prefetch;
				x_next_ilong = next_ilong_030_prefetch;
				x_put_long = put_long_ce030;
				x_put_word = put_word_ce030;
				x_put_byte = put_byte_ce030;
				x_get_long = get_long_ce030;
				x_get_word = get_word_ce030;
				x_get_byte = get_byte_ce030;
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
			else if (currprefs.cpu_model < 68040)
			{
				// JIT or 68030+ does not have real prefetch only emulation
				x_prefetch = nullptr;
				set_x_ifetches();
				x_put_long = put_long;
				x_put_word = put_word;
				x_put_byte = put_byte;
				x_get_long = get_long;
				x_get_word = get_word;
				x_get_byte = get_byte;
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
			else
			{
				// 68040+ (same as below)
				x_prefetch = nullptr;
				x_get_ilong = get_ilong_cache_040;
				x_get_iword = get_iword_cache_040;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_cache040;
				x_next_ilong = next_ilong_cache040;
				if (currprefs.cpu_data_cache)
				{
					x_put_long = put_long_cache_040;
					x_put_word = put_word_cache_040;
					x_put_byte = put_byte_cache_040;
					x_get_long = get_long_cache_040;
					x_get_word = get_word_cache_040;
					x_get_byte = get_byte_cache_040;
				}
				else
				{
					x_get_byte = mem_access_delay_byte_read_c040;
					x_get_word = mem_access_delay_word_read_c040;
					x_get_long = mem_access_delay_long_read_c040;
					x_put_byte = mem_access_delay_byte_write_c040;
					x_put_word = mem_access_delay_word_write_c040;
					x_put_long = mem_access_delay_long_write_c040;
				}
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
		}
		else if (currprefs.cpu_compatible)
		{
			// cpu_compatible only
			if (currprefs.cpu_model == 68020 && !currprefs.cachesize)
			{
				x_prefetch = get_word_020_prefetch;
				x_get_ilong = get_long_020_prefetch;
				x_get_iword = get_word_020_prefetch;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_020_prefetch;
				x_next_ilong = next_ilong_020_prefetch;
				x_put_long = put_long_compatible;
				x_put_word = put_word_compatible;
				x_put_byte = put_byte_compatible;
				x_get_long = get_long_compatible;
				x_get_word = get_word_compatible;
				x_get_byte = get_byte_compatible;
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
			else if (currprefs.cpu_model == 68030 && !currprefs.cachesize)
			{
				x_prefetch = get_word_030_prefetch;
				x_get_ilong = get_long_030_prefetch;
				x_get_iword = get_word_030_prefetch;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_030_prefetch;
				x_next_ilong = next_ilong_030_prefetch;
				x_put_long = put_long_030;
				x_put_word = put_word_030;
				x_put_byte = put_byte_030;
				x_get_long = get_long_030;
				x_get_word = get_word_030;
				x_get_byte = get_byte_030;
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
			else if (currprefs.cpu_model < 68040)
			{
				// JIT or 68030+ does not have real prefetch only emulation
				x_prefetch = nullptr;
				set_x_ifetches();
				x_put_long = put_long;
				x_put_word = put_word;
				x_put_byte = put_byte;
				x_get_long = get_long;
				x_get_word = get_word;
				x_get_byte = get_byte;
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
			else
			{
				x_prefetch = nullptr;
				x_get_ilong = get_ilong_cache_040;
				x_get_iword = get_iword_cache_040;
				x_get_ibyte = nullptr;
				x_next_iword = next_iword_cache040;
				x_next_ilong = next_ilong_cache040;
				if (currprefs.cpu_data_cache)
				{
					x_put_long = put_long_cache_040;
					x_put_word = put_word_cache_040;
					x_put_byte = put_byte_cache_040;
					x_get_long = get_long_cache_040;
					x_get_word = get_word_cache_040;
					x_get_byte = get_byte_cache_040;
				}
				else
				{
					x_put_long = put_long;
					x_put_word = put_word;
					x_put_byte = put_byte;
					x_get_long = get_long;
					x_get_word = get_word;
					x_get_byte = get_byte;
				}
				x_do_cycles = do_cycles;
				x_do_cycles_pre = do_cycles;
				x_do_cycles_post = do_cycles_post;
			}
		}
		else
		{
			x_prefetch = nullptr;
			set_x_ifetches();
			if (currprefs.cachesize)
			{
				x_put_long = put_long_jit;
				x_put_word = put_word_jit;
				x_put_byte = put_byte_jit;
				x_get_long = get_long_jit;
				x_get_word = get_word_jit;
				x_get_byte = get_byte_jit;
			}
			else
			{
				x_put_long = put_long;
				x_put_word = put_word;
				x_put_byte = put_byte;
				x_get_long = get_long;
				x_get_word = get_word;
				x_get_byte = get_byte;
			}
			x_do_cycles = do_cycles;
			x_do_cycles_pre = do_cycles;
			x_do_cycles_post = do_cycles_post;
		}
		// 68020+ cycle exact
	}
	else if (currprefs.cpu_model == 68020)
	{
		x_prefetch = get_word_ce020_prefetch;
		x_get_ilong = get_long_ce020_prefetch;
		x_get_iword = get_word_ce020_prefetch;
		x_get_ibyte = nullptr;
		x_next_iword = next_iword_020ce;
		x_next_ilong = next_ilong_020ce;
		x_put_long = put_long_ce020;
		x_put_word = put_word_ce020;
		x_put_byte = put_byte_ce020;
		x_get_long = get_long_ce020;
		x_get_word = get_word_ce020;
		x_get_byte = get_byte_ce020;
		x_do_cycles = do_cycles_ce020;
		x_do_cycles_pre = do_cycles_ce020;
		x_do_cycles_post = do_cycles_ce020_post;
	}
	else if (currprefs.cpu_model == 68030)
	{
		x_prefetch = get_word_ce030_prefetch;
		x_get_ilong = get_long_ce030_prefetch;
		x_get_iword = get_word_ce030_prefetch;
		x_get_ibyte = nullptr;
		x_next_iword = next_iword_030ce;
		x_next_ilong = next_ilong_030ce;
		if (currprefs.cpu_data_cache)
		{
			x_put_long = put_long_dc030;
			x_put_word = put_word_dc030;
			x_put_byte = put_byte_dc030;
			x_get_long = get_long_dc030;
			x_get_word = get_word_dc030;
			x_get_byte = get_byte_dc030;
		}
		else
		{
			x_put_long = put_long_ce030;
			x_put_word = put_word_ce030;
			x_put_byte = put_byte_ce030;
			x_get_long = get_long_ce030;
			x_get_word = get_word_ce030;
			x_get_byte = get_byte_ce030;
		}
		x_do_cycles = do_cycles_ce020;
		x_do_cycles_pre = do_cycles_ce020;
		x_do_cycles_post = do_cycles_ce020_post;
	}
	else if (currprefs.cpu_model >= 68040)
	{
		x_prefetch = nullptr;
		x_get_ilong = get_ilong_cache_040;
		x_get_iword = get_iword_cache_040;
		x_get_ibyte = nullptr;
		x_next_iword = next_iword_cache040;
		x_next_ilong = next_ilong_cache040;
		if (currprefs.cpu_data_cache)
		{
			x_put_long = put_long_cache_040;
			x_put_word = put_word_cache_040;
			x_put_byte = put_byte_cache_040;
			x_get_long = get_long_cache_040;
			x_get_word = get_word_cache_040;
			x_get_byte = get_byte_cache_040;
		}
		else
		{
			x_get_byte = mem_access_delay_byte_read_c040;
			x_get_word = mem_access_delay_word_read_c040;
			x_get_long = mem_access_delay_long_read_c040;
			x_put_byte = mem_access_delay_byte_write_c040;
			x_put_word = mem_access_delay_word_write_c040;
			x_put_long = mem_access_delay_long_write_c040;
		}
		x_do_cycles = do_cycles_ce020;
		x_do_cycles_pre = do_cycles_ce020;
		x_do_cycles_post = do_cycles_ce020_post;
	}
	x2_prefetch = x_prefetch;
	x2_get_ilong = x_get_ilong;
	x2_get_iword = x_get_iword;
	x2_get_ibyte = x_get_ibyte;
	x2_next_iword = x_next_iword;
	x2_next_ilong = x_next_ilong;
	x2_put_long = x_put_long;
	x2_put_word = x_put_word;
	x2_put_byte = x_put_byte;
	x2_get_long = x_get_long;
	x2_get_word = x_get_word;
	x2_get_byte = x_get_byte;
	x2_do_cycles = x_do_cycles;
	x2_do_cycles_pre = x_do_cycles_pre;
	x2_do_cycles_post = x_do_cycles_post;

	if (cpu_tracer > 0)
	{
		x_prefetch = cputracefunc_x_prefetch;
		x_get_ilong = cputracefunc_x_get_ilong;
		x_get_iword = cputracefunc_x_get_iword;
		x_get_ibyte = cputracefunc_x_get_ibyte;
		x_next_iword = cputracefunc_x_next_iword;
		x_next_ilong = cputracefunc_x_next_ilong;
		x_put_long = cputracefunc_x_put_long;
		x_put_word = cputracefunc_x_put_word;
		x_put_byte = cputracefunc_x_put_byte;
		x_get_long = cputracefunc_x_get_long;
		x_get_word = cputracefunc_x_get_word;
		x_get_byte = cputracefunc_x_get_byte;
		x_do_cycles = cputracefunc_x_do_cycles;
		x_do_cycles_pre = cputracefunc_x_do_cycles_pre;
		x_do_cycles_post = cputracefunc_x_do_cycles_post;
	}
	else if (cpu_tracer < 0)
	{
		if (!check_trace())
		{
			x_prefetch = cputracefunc2_x_prefetch;
			x_get_ilong = cputracefunc2_x_get_ilong;
			x_get_iword = cputracefunc2_x_get_iword;
			x_get_ibyte = cputracefunc2_x_get_ibyte;
			x_next_iword = cputracefunc2_x_next_iword;
			x_next_ilong = cputracefunc2_x_next_ilong;
			x_put_long = cputracefunc2_x_put_long;
			x_put_word = cputracefunc2_x_put_word;
			x_put_byte = cputracefunc2_x_put_byte;
			x_get_long = cputracefunc2_x_get_long;
			x_get_word = cputracefunc2_x_get_word;
			x_get_byte = cputracefunc2_x_get_byte;
			x_do_cycles = cputracefunc2_x_do_cycles;
			x_do_cycles_pre = cputracefunc2_x_do_cycles_pre;
			x_do_cycles_post = cputracefunc2_x_do_cycles_post;
		}
	}

	set_x_cp_funcs();
	mmu_set_funcs();
	mmu030_set_funcs();

	dcache_lput = put_long;
	dcache_wput = put_word;
	dcache_bput = put_byte;
	dcache_lget = get_long;
	dcache_wget = get_word;
	dcache_bget = get_byte;
	dcache_check = dcache_check_nommu;

	icache_fetch = get_longi;
	icache_fetch_word = nullptr;
	if (currprefs.cpu_memory_cycle_exact)
	{
		icache_fetch = mem_access_delay_longi_read_ce020;
	}
	if (currprefs.cpu_model >= 68040 && currprefs.cpu_memory_cycle_exact)
	{
		icache_fetch = mem_access_delay_longi_read_c040;
		dcache_bget = mem_access_delay_byte_read_c040;
		dcache_wget = mem_access_delay_word_read_c040;
		dcache_lget = mem_access_delay_long_read_c040;
		dcache_bput = mem_access_delay_byte_write_c040;
		dcache_wput = mem_access_delay_word_write_c040;
		dcache_lput = mem_access_delay_long_write_c040;
	}

	if (currprefs.cpu_model == 68030)
	{

		if (currprefs.cpu_data_cache)
		{
			read_data_030_bget = read_dcache030_mmu_bget;
			read_data_030_wget = read_dcache030_mmu_wget;
			read_data_030_lget = read_dcache030_mmu_lget;
			write_data_030_bput = write_dcache030_mmu_bput;
			write_data_030_wput = write_dcache030_mmu_wput;
			write_data_030_lput = write_dcache030_mmu_lput;

			read_data_030_fc_bget = read_dcache030_bget;
			read_data_030_fc_wget = read_dcache030_wget;
			read_data_030_fc_lget = read_dcache030_lget;
			write_data_030_fc_bput = write_dcache030_bput;
			write_data_030_fc_wput = write_dcache030_wput;
			write_data_030_fc_lput = write_dcache030_lput;
		}
		else
		{
			read_data_030_bget = dcache_bget;
			read_data_030_wget = dcache_wget;
			read_data_030_lget = dcache_lget;
			write_data_030_bput = dcache_bput;
			write_data_030_wput = dcache_wput;
			write_data_030_lput = dcache_lput;

			read_data_030_fc_bget = mmu030_get_fc_byte;
			read_data_030_fc_wget = mmu030_get_fc_word;
			read_data_030_fc_lget = mmu030_get_fc_long;
			write_data_030_fc_bput = mmu030_put_fc_byte;
			write_data_030_fc_wput = mmu030_put_fc_word;
			write_data_030_fc_lput = mmu030_put_fc_long;
		}

		if (currprefs.mmu_model)
		{
			if (currprefs.cpu_compatible)
			{
				icache_fetch = uae_mmu030_get_ilong_fc;
				icache_fetch_word = uae_mmu030_get_iword_fc;
			}
			else
			{
				icache_fetch = uae_mmu030_get_ilong;
				icache_fetch_word = uae_mmu030_get_iword_fc;
			}
			dcache_lput = uae_mmu030_put_long_fc;
			dcache_wput = uae_mmu030_put_word_fc;
			dcache_bput = uae_mmu030_put_byte_fc;
			dcache_lget = uae_mmu030_get_long_fc;
			dcache_wget = uae_mmu030_get_word_fc;
			dcache_bget = uae_mmu030_get_byte_fc;
			if (currprefs.cpu_data_cache)
			{
				read_data_030_bget = read_dcache030_mmu_bget;
				read_data_030_wget = read_dcache030_mmu_wget;
				read_data_030_lget = read_dcache030_mmu_lget;
				write_data_030_bput = write_dcache030_mmu_bput;
				write_data_030_wput = write_dcache030_mmu_wput;
				write_data_030_lput = write_dcache030_mmu_lput;
				dcache_check = uae_mmu030_check_fc;
			}
			else
			{
				read_data_030_bget = uae_mmu030_get_byte;
				read_data_030_wget = uae_mmu030_get_word;
				read_data_030_lget = uae_mmu030_get_long;
				write_data_030_bput = uae_mmu030_put_byte;
				write_data_030_wput = uae_mmu030_put_word;
				write_data_030_lput = uae_mmu030_put_long;
			}
		}
		else if (currprefs.cpu_memory_cycle_exact)
		{
			icache_fetch = mem_access_delay_longi_read_ce020;
			dcache_lget = mem_access_delay_long_read_ce020;
			dcache_wget = mem_access_delay_word_read_ce020;
			dcache_bget = mem_access_delay_byte_read_ce020;
			if (currprefs.cpu_data_cache)
			{
				dcache_lput = mem_access_delay_long_write_ce030_cicheck;
				dcache_wput = mem_access_delay_word_write_ce030_cicheck;
				dcache_bput = mem_access_delay_byte_write_ce030_cicheck;
			}
			else
			{
				dcache_lput = mem_access_delay_long_write_ce020;
				dcache_wput = mem_access_delay_word_write_ce020;
				dcache_bput = mem_access_delay_byte_write_ce020;
			}
		}
		else if (currprefs.cpu_data_cache)
		{
			dcache_lput = put_long030_cicheck;
			dcache_wput = put_word030_cicheck;
			dcache_bput = put_byte030_cicheck;
		}
	}
}

bool can_cpu_tracer()
{
	return (currprefs.cpu_model == 68000 || currprefs.cpu_model == 68020) && currprefs.cpu_memory_cycle_exact;
}

bool is_cpu_tracer()
{
	return cpu_tracer > 0;
}
bool set_cpu_tracer(bool state)
{
	if (cpu_tracer < 0)
		return false;
	int old = cpu_tracer;
	if (input_record)
		state = true;
	cpu_tracer = 0;
	if (state && can_cpu_tracer())
	{
		cpu_tracer = 1;
		set_x_funcs();
		if (old != cpu_tracer)
			write_log(_T("CPU tracer enabled\n"));
	}
	if (old > 0 && state == false)
	{
		set_x_funcs();
		write_log(_T("CPU tracer disabled\n"));
	}
	return is_cpu_tracer();
}

static void invalidate_cpu_data_caches()
{
	if (currprefs.cpu_model == 68030)
	{
		for (auto &i : dcaches030)
		{
			i.valid[0] = false;
			i.valid[1] = false;
			i.valid[2] = false;
			i.valid[3] = false;
		}
	}
	else if (currprefs.cpu_model >= 68040)
	{
		dcachelinecnt = 0;
		for (int i = 0; i < CACHESETS060; i++)
		{
			for (int j = 0; j < CACHELINES040; j++)
			{
				dcaches040[i].valid[j] = false;
			}
		}
	}
}

#ifdef DEBUGGER
static void flush_cpu_cache_debug(uaecptr addr, int size)
{
	debugmem_flushcache(0, -1);
	debug_smc_clear(0, -1);
}
#endif

void flush_cpu_caches(bool force)
{
	bool doflush = currprefs.cpu_compatible || currprefs.cpu_memory_cycle_exact;

	if (currprefs.cpu_model == 68020)
	{
		if ((regs.cacr & 0x08) || force)
		{ // clear instr cache
			for (auto &i : caches020)
				i.valid = false;
			regs.cacr &= ~0x08;
#ifdef DEBUGGER
			flush_cpu_cache_debug(0, -1);
#endif
		}
		if (regs.cacr & 0x04)
		{ // clear entry in instr cache
			caches020[(regs.caar >> 2) & (CACHELINES020 - 1)].valid = false;
			regs.cacr &= ~0x04;
#ifdef DEBUGGER
			flush_cpu_cache_debug(regs.caar, CACHELINES020);
#endif
		}
	}
	else if (currprefs.cpu_model == 68030)
	{
		if ((regs.cacr & 0x08) || force)
		{ // clear instr cache
			if (doflush)
			{
				for (auto &i : icaches030)
				{
					i.valid[0] = false;
					i.valid[1] = false;
					i.valid[2] = false;
					i.valid[3] = false;
				}
			}
			regs.cacr &= ~0x08;
#ifdef DEBUGGER
			flush_cpu_cache_debug(0, -1);
#endif
		}
		if (regs.cacr & 0x04)
		{ // clear entry in instr cache
			icaches030[(regs.caar >> 4) & (CACHELINES030 - 1)].valid[(regs.caar >> 2) & 3] = false;
			regs.cacr &= ~0x04;
#ifdef DEBUGGER
			flush_cpu_cache_debug(regs.caar, CACHELINES030);
#endif
		}
		if ((regs.cacr & 0x800) || force)
		{ // clear data cache
			if (doflush)
			{
				for (auto &i : dcaches030)
				{
					i.valid[0] = false;
					i.valid[1] = false;
					i.valid[2] = false;
					i.valid[3] = false;
				}
			}
			regs.cacr &= ~0x800;
		}
		if (regs.cacr & 0x400)
		{ // clear entry in data cache
			dcaches030[(regs.caar >> 4) & (CACHELINES030 - 1)].valid[(regs.caar >> 2) & 3] = false;
			regs.cacr &= ~0x400;
		}
	}
	else if (currprefs.cpu_model >= 68040)
	{
		if (doflush && force)
		{
			mmu_flush_cache();
			icachelinecnt = 0;
			icachehalfline = 0;
			for (int i = 0; i < CACHESETS060; i++)
			{
				for (int j = 0; j < CACHELINES040; j++)
				{
					icaches040[i].valid[j] = false;
				}
			}
#ifdef DEBUGGER
			flush_cpu_cache_debug(0, -1);
#endif
		}
	}
}

#if VALIDATE_68040_DATACACHE > 1
static void validate_dcache040(void)
{
	for (int i = 0; i < cachedsets04060; i++)
	{
		struct cache040 *c = &dcaches040[i];
		for (int j = 0; j < CACHELINES040; j++)
		{
			if (c->valid[j])
			{
				uae_u32 addr = (c->tag[j] & cachedtag04060mask) | (i << 4);
				if (addr < 0x200000 || (addr >= 0xd80000 && addr < 0xe00000) || (addr >= 0xe80000 && addr < 0xf00000) || (addr >= 0xa00000 && addr < 0xc00000))
				{
					write_log(_T("Chip RAM or IO address cached! %08x\n"), addr);
				}
				for (int k = 0; k < 4; k++)
				{
					if (!c->dirty[j][k])
					{
						uae_u32 v = get_long(addr + k * 4);
						if (v != c->data[j][k])
						{
							write_log(_T("Address %08x data cache mismatch %08x != %08x\n"), addr, v, c->data[j][k]);
						}
					}
				}
			}
		}
	}
}
#endif

static void dcache040_push_line(int index, int line, bool writethrough, bool invalidate)
{
	struct cache040 *c = &dcaches040[index];
#if VALIDATE_68040_DATACACHE
	if (!c->valid[line])
	{
		write_log("dcache040_push_line pushing invalid line!\n");
	}
#endif
	if (c->gdirty[line])
	{
		uae_u32 addr = (c->tag[line] & cachedtag04060mask) | (index << 4);
		for (int i = 0; i < 4; i++)
		{
			if (c->dirty[line][i] || (!writethrough && currprefs.cpu_model == 68060))
			{
				dcache_lput(addr + i * 4, c->data[line][i]);
				c->dirty[line][i] = false;
			}
		}
		c->gdirty[line] = false;
	}
	if (invalidate)
		c->valid[line] = false;

#if VALIDATE_68040_DATACACHE > 1
	validate_dcache040();
#endif
}

static void flush_cpu_caches_040_2(int cache, int scope, uaecptr addr, bool push, bool pushinv)
{
#if VALIDATE_68040_DATACACHE
	write_log(_T("push %d %d %d %08x %d %d\n"), cache, scope, areg, addr, push, pushinv);
#endif

	if ((cache & 1) && !currprefs.cpu_data_cache)
	{
		cache &= ~1;
	}
	if (cache & 2)
	{
		regs.prefetch020addr = 0xffffffff;
	}
	for (int k = 0; k < 2; k++)
	{
		if (cache & (1 << k))
		{
			if (scope == 3)
			{
				// all
				if (!k)
				{
					// data
					for (int i = 0; i < cachedsets04060; i++)
					{
						struct cache040 *c = &dcaches040[i];
						for (int j = 0; j < CACHELINES040; j++)
						{
							if (c->valid[j])
							{
								if (push)
								{
									dcache040_push_line(i, j, false, pushinv);
								}
								else
								{
									c->valid[j] = false;
								}
							}
						}
					}
					dcachelinecnt = 0;
				}
				else
				{
					// instruction
					flush_cpu_caches(true);
				}
			}
			else
			{
				uae_u32 pagesize;
				if (scope == 2)
				{
					// page
					pagesize = mmu_pagesize_8k ? 8192 : 4096;
				}
				else
				{
					// line
					pagesize = 16;
				}
				addr &= ~(pagesize - 1);
				for (uae_u32 j = 0; j < pagesize; j += 16, addr += 16)
				{
					int index;
					uae_u32 tag;
					uae_u32 tagmask;
					struct cache040 *c;
					if (k)
					{
						tagmask = cacheitag04060mask;
						index = (addr >> 4) & cacheisets04060mask;
						c = &icaches040[index];
#ifdef DEBUGGER
						flush_cpu_cache_debug(addr, 16);
#endif
					}
					else
					{
						tagmask = cachedtag04060mask;
						index = (addr >> 4) & cachedsets04060mask;
						c = &dcaches040[index];
					}
					tag = addr & tagmask;
					for (int i = 0; i < CACHELINES040; i++)
					{
						if (c->valid[i] && c->tag[i] == tag)
						{
							if (push)
							{
								dcache040_push_line(index, i, false, pushinv);
							}
							else
							{
								c->valid[i] = false;
							}
						}
					}
				}
			}
		}
	}
}

void flush_cpu_caches_040(uae_u16 opcode)
{
	// 0 (1) = data, 1 (2) = instruction
	int cache = (opcode >> 6) & 3;
	int scope = (opcode >> 3) & 3;
	int areg = opcode & 7;
	uaecptr addr = m68k_areg(regs, areg);
	bool push = (opcode & 0x20) != 0;
	bool pushinv = (regs.cacr & 0x01000000) == 0; // 68060 DPI

	flush_cpu_caches_040_2(cache, scope, addr, push, pushinv);
	mmu_flush_cache();
}

void cpu_invalidate_cache(uaecptr addr, int size)
{
	if (!currprefs.cpu_data_cache)
		return;
	if (currprefs.cpu_model == 68030)
	{
		uaecptr end = addr + size;
		addr &= ~3;
		while (addr < end)
		{
			dcaches030[(addr >> 4) & (CACHELINES030 - 1)].valid[(addr >> 2) & 3] = false;
			addr += 4;
		}
	}
	else if (currprefs.cpu_model >= 68040)
	{
		uaecptr end = addr + size;
		while (addr < end)
		{
			flush_cpu_caches_040_2(0, 1, addr, true, true);
			addr += 16;
		}
	}
}

void set_cpu_caches(bool flush)
{
	regs.prefetch020addr = 0xffffffff;
	regs.cacheholdingaddr020 = 0xffffffff;
	cache_default_data &= ~CACHE_DISABLE_ALLOCATE;

	// 68060 FIC 1/2 instruction cache
	cacheisets04060 = currprefs.cpu_model == 68060 && !(regs.cacr & 0x00002000) ? CACHESETS060 : CACHESETS040;
	cacheisets04060mask = cacheisets04060 - 1;
	cacheitag04060mask = ~((cacheisets04060 << 4) - 1);
	// 68060 FOC 1/2 data cache
	cachedsets04060 = currprefs.cpu_model == 68060 && !(regs.cacr & 0x08000000) ? CACHESETS060 : CACHESETS040;
	cachedsets04060mask = cachedsets04060 - 1;
	cachedtag04060mask = ~((cachedsets04060 << 4) - 1);
	cache_lastline = 0;

#ifdef JIT
	if (currprefs.cachesize)
	{
		if (currprefs.cpu_model < 68040)
		{
			set_cache_state(regs.cacr & 1);
			if (regs.cacr & 0x08)
			{
					flush_icache(3);
			}
		}
		else
		{
			set_cache_state((regs.cacr & 0x8000) ? 1 : 0);
		}
	}
#endif
	flush_cpu_caches(flush);
}

STATIC_INLINE void count_instr(uae_u32 opcode)
{
}

static uae_u32 opcode_swap(uae_u16 opcode)
{
	if (!need_opcode_swap)
		return opcode;
	return do_byteswap_16(opcode);
}

uae_u32 REGPARAM2 op_illg_1(uae_u32 opcode)
{
	opcode = opcode_swap(opcode);
	op_illg(opcode);
	return 4;
}
void REGPARAM2 op_illg_1_noret(uae_u32 opcode)
{
	op_illg_1(opcode);
}
/* ARAnyM NatFeat fast entry (PiStorm).
 *
 * 0x7300/0x7301 are i_ILLG in table68k, so they used to arrive at the handler
 * through op_illg_1 -> op_illg, paying for the whole illegal-instruction
 * prologue (m68k_getpc, in_rom/in_rtarea, the 0x4afc probe, the BKPT range
 * test, debugmem_illg) on every single call. fVDI issues thousands of these
 * per second, so the prologue is pure overhead on a hot path. Installing this
 * directly in cpufunctbl[]/nfcpufunctbl[] jumps straight at the dispatcher and
 * keeps op_illg as the fallback for the (impossible) unhandled case. */
uae_u32 REGPARAM2 op_natfeat_1(uae_u32 opcode)
{
	opcode = opcode_swap(opcode);
	uae_u32 cycles = 4;
	if (atari_natfeat_handle_opcode(opcode, &cycles))
		return cycles;
	op_illg(opcode);
	return 4;
}
void REGPARAM2 op_natfeat_1_noret(uae_u32 opcode)
{
	op_natfeat_1(opcode);
}
uae_u32 REGPARAM2 op_unimpl_1(uae_u32 opcode)
{
	opcode = opcode_swap(opcode);
	if ((opcode & 0xf000) == 0xf000 || currprefs.cpu_model < 68060)
		op_illg(opcode);
	else
		op_unimpl(opcode);
	return 4;
}
void REGPARAM2 op_unimpl_1_noret(uae_u32 opcode)
{
	op_unimpl_1(opcode);
}

// generic+direct, generic+direct+jit, generic+indirect, more compatible, cycle-exact, mmu, mmu+more compatible, mmu+mc+ce
static const struct cputbl *cputbls[6][8] =
	{
		// 68000
		{op_smalltbl_5, op_smalltbl_45, op_smalltbl_55, op_smalltbl_12, op_smalltbl_14, nullptr, nullptr, nullptr},
		// 68010
		{op_smalltbl_4, op_smalltbl_44, op_smalltbl_54, op_smalltbl_11, op_smalltbl_13, nullptr, nullptr, nullptr},
		// 68020
		{op_smalltbl_3, op_smalltbl_43, op_smalltbl_53, op_smalltbl_20, op_smalltbl_21, nullptr, nullptr, nullptr},
		// 68030
		{op_smalltbl_2, op_smalltbl_42, op_smalltbl_52, op_smalltbl_22, op_smalltbl_23, op_smalltbl_32, op_smalltbl_34, op_smalltbl_35},
		// 68040
		{op_smalltbl_1, op_smalltbl_41, op_smalltbl_51, op_smalltbl_25, op_smalltbl_25, op_smalltbl_31, op_smalltbl_31, op_smalltbl_31},
		// 68060
		{op_smalltbl_0, op_smalltbl_40, op_smalltbl_50, op_smalltbl_24, op_smalltbl_24, op_smalltbl_33, op_smalltbl_33, op_smalltbl_33}};

#ifdef JIT

const struct cputbl *uaegetjitcputbl(void)
{
	int lvl = (currprefs.cpu_model - 68000) / 10;
	if (lvl > 4)
		lvl--;
	int index = currprefs.comptrustbyte ? 0 : 1;
	return cputbls[lvl][index];
}

const struct cputbl *getjitcputbl(int cpulvl, int direct)
{
	return cputbls[cpulvl][1 + direct];
}

#endif

static void build_cpufunctbl()
{
	int i, opcnt;
	uae_u32 opcode;
	const struct cputbl *tbl = nullptr;
	int lvl, mode, jit;

	jit = 0;
	if (!currprefs.cachesize)
	{
		if (currprefs.mmu_model)
		{
			if (currprefs.cpu_cycle_exact)
				mode = 7;
			else if (currprefs.cpu_compatible)
				mode = 6;
			else
				mode = 5;
		}
		else if (currprefs.cpu_cycle_exact)
		{
			mode = 4;
		}
		else if (currprefs.cpu_compatible)
		{
			mode = 3;
		}
		else
		{
			mode = 0;
		}
		m68k_pc_indirect = mode != 0 ? 1 : 0;
	}
	else
	{
		mode = 1;
		m68k_pc_indirect = 0;
		jit = 1;
		if (currprefs.comptrustbyte)
		{
			mode = 2;
			m68k_pc_indirect = -1;
		}
	}
	lvl = (currprefs.cpu_model - 68000) / 10;
	if (lvl == 6)
		lvl = 5;
	tbl = cputbls[lvl][mode];

	if (tbl == nullptr)
	{
		write_log(_T("no CPU emulation cores available CPU=%d!"), currprefs.cpu_model);
		abort();
	}

	for (opcode = 0; opcode < 65536; opcode++)
	{
		cpufunctbl[opcode] = op_illg_1;
		cpufunctbl_noret[opcode] = op_illg_1_noret;
	}
	for (i = 0; tbl[i].handler_ff != nullptr || tbl[i].handler_ff_noret != nullptr; i++)
	{
		opcode = tbl[i].opcode;
		cpufunctbl[opcode] = tbl[i].handler_ff;
		cpufunctbl_noret[opcode] = tbl[i].handler_ff_noret;
		cpudatatbl[opcode].length = tbl[i].length;
		cpudatatbl[opcode].disp020[0] = tbl[i].disp020[0];
		cpudatatbl[opcode].disp020[1] = tbl[i].disp020[1];
		cpudatatbl[opcode].branch = tbl[i].branch;
	}

	/* hack fpu to 68000/68010 mode */
	if (currprefs.fpu_model && currprefs.cpu_model < 68020)
	{
		tbl = op_smalltbl_3;
		for (i = 0; tbl[i].handler_ff != nullptr || tbl[i].handler_ff_noret != nullptr; i++)
		{
			if ((tbl[i].opcode & 0xfe00) == 0xf200)
			{
				cpufunctbl[tbl[i].opcode] = tbl[i].handler_ff;
				cpufunctbl_noret[tbl[i].opcode] = tbl[i].handler_ff_noret;
				cpudatatbl[tbl[i].opcode].length = tbl[i].length;
				cpudatatbl[tbl[i].opcode].disp020[0] = tbl[i].disp020[0];
				cpudatatbl[tbl[i].opcode].disp020[1] = tbl[i].disp020[1];
				cpudatatbl[tbl[i].opcode].branch = tbl[i].branch;
			}
		}
	}

	opcnt = 0;
	for (opcode = 0; opcode < 65536; opcode++)
	{
		struct instr *table = &table68k[opcode];

		if (table->mnemo == i_ILLG)
			continue;

		/* unimplemented opcode? */
		if (table->unimpclev > 0 && lvl >= table->unimpclev)
		{
			if (currprefs.cpu_model == 68060)
			{
				// remove unimplemented integer instructions
				// unimpclev == 5: not implemented in 68060,
				// generates unimplemented instruction exception.
				if (currprefs.int_no_unimplemented && table->unimpclev == 5)
				{
					cpufunctbl[opcode] = op_unimpl_1;
					cpufunctbl_noret[opcode] = op_unimpl_1_noret;
					continue;
				}
				// remove unimplemented instruction that were removed in previous models,
				// generates normal illegal instruction exception.
				// unimplclev < 5: instruction was removed in 68040 or previous model.
				// clev=4: implemented in 68040 or later. unimpclev=5: not in 68060
				if (table->unimpclev < 5 || (table->clev == 4 && table->unimpclev == 5))
				{
					cpufunctbl[opcode] = op_illg_1;
					cpufunctbl_noret[opcode] = op_illg_1_noret;
					continue;
				}
			}
			else
			{
				cpufunctbl[opcode] = op_illg_1;
				cpufunctbl_noret[opcode] = op_illg_1_noret;
				continue;
			}
		}

		if (currprefs.fpu_model && currprefs.cpu_model < 68020)
		{
			/* more hack fpu to 68000/68010 mode */
			if (table->clev > lvl && (opcode & 0xfe00) != 0xf200)
				continue;
		}
		else if (table->clev > lvl)
		{
			continue;
		}

		if (table->handler != -1)
		{
			int idx = table->handler;
			if (cpufunctbl[idx] == op_illg_1 || cpufunctbl_noret[idx] == op_illg_1_noret)
				abort();
			cpufunctbl[opcode] = cpufunctbl[idx];
			cpufunctbl_noret[opcode] = cpufunctbl_noret[idx];
			memcpy(&cpudatatbl[opcode], &cpudatatbl[idx], sizeof(struct cputbl_data));
			opcnt++;
		}

		if (opcode_loop_mode(opcode))
		{
			loop_mode_table[opcode] = cpufunctbl[opcode];
		}
	}

	/* NatFeat fast entry: bypass the op_illg prologue for 0x7300/0x7301.
	 * Done after every table pass above (the i_ILLG entries are skipped by
	 * all of them, but this keeps the override unconditional) and before the
	 * unswapped-opcode remap below so it is relocated with everything else. */
	cpufunctbl[0x7300] = op_natfeat_1;
	cpufunctbl[0x7301] = op_natfeat_1;
	cpufunctbl_noret[0x7300] = op_natfeat_1_noret;
	cpufunctbl_noret[0x7301] = op_natfeat_1_noret;

	need_opcode_swap = false;
#ifdef HAVE_GET_WORD_UNSWAPPED
	if (jit)
	{
		cpuop_func **tmp = xmalloc(cpuop_func *, 65536);
		memcpy(tmp, cpufunctbl, sizeof(cpuop_func *) * 65536);
		for (int i = 0; i < 65536; i++)
		{
			int offset = do_byteswap_16(i);
			cpufunctbl[offset] = tmp[i];
		}
		xfree(tmp);
		need_opcode_swap = 1;
	}
#endif

	write_info(_T("Building CPU, %d opcodes (%d %d %d)\n"),
			  opcnt, lvl,
			  currprefs.cpu_cycle_exact ? -2 : currprefs.cpu_memory_cycle_exact ? -1
										   : currprefs.cpu_compatible			? 1
																				: 0,
			  currprefs.address_space_24);
#ifdef JIT
	if (currprefs.cachesize)
	{
		write_info(_T("JIT: &countdown =  %p\n"), &countdown);
		write_info(_T("JIT: &build_comp = %p\n"), &build_comp);
		build_comp();
	}
#endif

	write_info(_T("CPU=%d, FPU=%d%s, MMU=%d, JIT%s=%d."),
			  currprefs.cpu_model,
			  currprefs.fpu_model, currprefs.fpu_model ? (currprefs.fpu_mode > 0 ? _T(" (softfloat)") : (currprefs.fpu_mode < 0 ? _T(" (host 80b)") : _T(" (host 64b)"))) : _T(""),
			  currprefs.mmu_model,
			  currprefs.cachesize ? (currprefs.compfpu ? _T("=CPU/FPU") : _T("=CPU")) : _T(""),
			  currprefs.cachesize);

	regs.address_space_mask = 0xffffffff;
	if (currprefs.cpu_compatible)
	{
		if (currprefs.address_space_24 && currprefs.cpu_model >= 68040)
			currprefs.address_space_24 = false;
	}
	m68k_interrupt_delay = false;
	m68k_accurate_ipl = false;
	if (currprefs.cpu_cycle_exact)
	{
		if (tbl == op_smalltbl_14 || tbl == op_smalltbl_13 || tbl == op_smalltbl_21 || tbl == op_smalltbl_23)
			m68k_interrupt_delay = true;
		if (tbl == op_smalltbl_14 || tbl == op_smalltbl_13)
			m68k_accurate_ipl = true;
	}
	else if (currprefs.cpu_compatible)
	{
		if (currprefs.cpu_model <= 68010 && currprefs.m68k_speed == 0)
		{
			m68k_interrupt_delay = true;
		}
	}

	if (currprefs.cpu_cycle_exact)
	{
		if (currprefs.cpu_model == 68000)
			write_info(_T(" prefetch and cycle-exact"));
		else
			write_info(_T(" ~cycle-exact"));
	}
	else if (currprefs.cpu_memory_cycle_exact)
	{
		write_info(_T(" ~memory-cycle-exact"));
	}
	else if (currprefs.cpu_compatible)
	{
		if (currprefs.cpu_model <= 68020)
		{
			write_info(_T(" prefetch"));
		}
		else
		{
			write_info(_T(" fake prefetch"));
		}
	}
	if (currprefs.m68k_speed < 0)
		write_info(_T(" fast"));
	if (currprefs.int_no_unimplemented && currprefs.cpu_model == 68060)
	{
		write_info(_T(" no unimplemented integer instructions"));
	}
	if (currprefs.fpu_no_unimplemented && currprefs.fpu_model)
	{
		write_info(_T(" no unimplemented floating point instructions"));
	}
	if (currprefs.address_space_24)
	{
		regs.address_space_mask = 0x00ffffff;
		write_info(_T(" 24-bit"));
	}
	write_info(_T("\n"));

	cpuipldelay2 = 2 * cpucycleunit;
	cpuipldelay4 = 4 * cpucycleunit;

	set_cpu_caches(true);
	target_cpu_speed();
}

#define CYCLES_DIV 8192
static uae_u32 cycles_mult;

static void update_68k_cycles()
{
	cycles_mult = 0;

	if (currprefs.m68k_speed == 0)
	{ // approximate
		cycles_mult = CYCLES_DIV;
		if (currprefs.cpu_model >= 68040)
		{
			if (currprefs.mmu_model)
			{
				cycles_mult = CYCLES_DIV / 24;
			}
			else
			{
				cycles_mult = CYCLES_DIV / 16;
			}
		}
		else if (currprefs.cpu_model >= 68020)
		{
			if (currprefs.mmu_model)
			{
				cycles_mult = CYCLES_DIV / 12;
			}
			else
			{
				cycles_mult = CYCLES_DIV / 8;
			}
		}

		if (!currprefs.cpu_cycle_exact)
		{
			if (currprefs.m68k_speed_throttle < 0)
			{
				cycles_mult = static_cast<uae_u32>((static_cast<double>(cycles_mult) * 1000.0) / (1000.0 + currprefs.m68k_speed_throttle));
			}
			else if (currprefs.m68k_speed_throttle > 0)
			{
				cycles_mult = static_cast<uae_u32>((static_cast<double>(cycles_mult) * 1000.0) / (1000.0 + currprefs.m68k_speed_throttle));
			}
		}
	}
	else if (currprefs.m68k_speed < 0)
	{
		cycles_mult = CYCLES_DIV / 21;
	}
	else
	{
		if (currprefs.m68k_speed >= 0 && !currprefs.cpu_cycle_exact && !currprefs.cpu_compatible)
		{
			if (currprefs.m68k_speed_throttle < 0)
			{
				cycles_mult = static_cast<uae_u32>((CYCLES_DIV * 1000.0 / (1000.0 + currprefs.m68k_speed_throttle)));
			}
			else if (currprefs.m68k_speed_throttle > 0)
			{
				cycles_mult = static_cast<uae_u32>((CYCLES_DIV * 1000.0 / (1000.0 + currprefs.m68k_speed_throttle)));
			}
		}
	}
	cycles_mult &= ~0x7f;
	if (cycles_mult < 0x80)
	{
		cycles_mult = 0x80;
	}

	currprefs.cpu_clock_multiplier = changed_prefs.cpu_clock_multiplier;
	currprefs.cpu_frequency = changed_prefs.cpu_frequency;

	baseclock = (currprefs.ntscmode ? CHIPSET_CLOCK_NTSC : CHIPSET_CLOCK_PAL) * 8;
	cpucycleunit = CYCLE_UNIT / 2;
	if (currprefs.cpu_clock_multiplier)
	{
		if (currprefs.cpu_clock_multiplier >= 256)
		{
			cpucycleunit = CYCLE_UNIT / (currprefs.cpu_clock_multiplier >> 8);
		}
		else
		{
			cpucycleunit = CYCLE_UNIT * currprefs.cpu_clock_multiplier;
		}
		if (currprefs.cpu_model >= 68040)
		{
			cpucycleunit /= 2;
		}
	}
	else if (currprefs.cpu_frequency)
	{
		cpucycleunit = CYCLE_UNIT * baseclock / currprefs.cpu_frequency;
	}
	else if (currprefs.cpu_memory_cycle_exact && currprefs.cpu_clock_multiplier == 0)
	{
		if (currprefs.cpu_model >= 68040)
		{
			cpucycleunit = CYCLE_UNIT / 16;
		}
		if (currprefs.cpu_model == 68030)
		{
			cpucycleunit = CYCLE_UNIT / 8;
		}
		else if (currprefs.cpu_model == 68020)
		{
			cpucycleunit = CYCLE_UNIT / 4;
		}
		else
		{
			cpucycleunit = CYCLE_UNIT / 2;
		}
	}
	if (cpucycleunit < 1)
		cpucycleunit = 1;

	// cpucycleunit = 512;
	write_info(_T("CPU cycleunit: %d (%.3f)\n"), cpucycleunit, static_cast<float>(cpucycleunit) / CYCLE_UNIT);
	set_config_changed();
}

static void prefs_changed_cpu()
{
	fixup_cpu(&changed_prefs);
	check_prefs_changed_comp(false);
	currprefs.cpu_model = changed_prefs.cpu_model;
	currprefs.fpu_model = changed_prefs.fpu_model;
	currprefs.fpu_revision = changed_prefs.fpu_revision;
	if (currprefs.mmu_model != changed_prefs.mmu_model)
	{
		int oldmmu = currprefs.mmu_model;
		currprefs.mmu_model = changed_prefs.mmu_model;
		if (currprefs.mmu_model >= 68040)
		{
			uae_u32 tcr = regs.tcr;
			mmu_reset();
			mmu_set_tc(tcr);
			mmu_set_super(regs.s != 0);
			mmu_tt_modified();
		}
		else if (currprefs.mmu_model == 68030)
		{
			mmu030_reset(-1);
			mmu030_flush_atc_all();
			tc_030 = fake_tc_030;
			tt0_030 = fake_tt0_030;
			tt1_030 = fake_tt1_030;
			srp_030 = fake_srp_030;
			crp_030 = fake_crp_030;
			mmu030_decode_tc(tc_030, false);
		}
		else if (oldmmu == 68030)
		{
			fake_tc_030 = tc_030;
			fake_tt0_030 = tt0_030;
			fake_tt1_030 = tt1_030;
			fake_srp_030 = srp_030;
			fake_crp_030 = crp_030;
		}
	}
	currprefs.mmu_ec = changed_prefs.mmu_ec;
	if (currprefs.cpu_compatible != changed_prefs.cpu_compatible)
	{
		currprefs.cpu_compatible = changed_prefs.cpu_compatible;
		flush_cpu_caches(true);
		invalidate_cpu_data_caches();
	}
	if (currprefs.cpu_data_cache != changed_prefs.cpu_data_cache)
	{
		currprefs.cpu_data_cache = changed_prefs.cpu_data_cache;
		invalidate_cpu_data_caches();
	}
	currprefs.address_space_24 = changed_prefs.address_space_24;
	currprefs.cpu_cycle_exact = changed_prefs.cpu_cycle_exact;
	currprefs.cpu_memory_cycle_exact = changed_prefs.cpu_memory_cycle_exact;
	currprefs.int_no_unimplemented = changed_prefs.int_no_unimplemented;
	currprefs.fpu_no_unimplemented = changed_prefs.fpu_no_unimplemented;
	currprefs.blitter_cycle_exact = changed_prefs.blitter_cycle_exact;
	mman_set_barriers(false);
}

static int check_prefs_changed_cpu2()
{
	int changed = 0;

#ifdef JIT
	changed = check_prefs_changed_comp(true) ? 1 : 0;
#endif
	if (changed || currprefs.cpu_model != changed_prefs.cpu_model || currprefs.fpu_model != changed_prefs.fpu_model || currprefs.fpu_revision != changed_prefs.fpu_revision || currprefs.mmu_model != changed_prefs.mmu_model || currprefs.mmu_ec != changed_prefs.mmu_ec || currprefs.cpu_data_cache != changed_prefs.cpu_data_cache || currprefs.int_no_unimplemented != changed_prefs.int_no_unimplemented || currprefs.fpu_no_unimplemented != changed_prefs.fpu_no_unimplemented || currprefs.cpu_compatible != changed_prefs.cpu_compatible || currprefs.cpu_cycle_exact != changed_prefs.cpu_cycle_exact || currprefs.cpu_memory_cycle_exact != changed_prefs.cpu_memory_cycle_exact || currprefs.fpu_mode != changed_prefs.fpu_mode)
	{
		cpu_prefs_changed_flag |= 1;
	}
	if (changed || currprefs.m68k_speed != changed_prefs.m68k_speed || currprefs.m68k_speed_throttle != changed_prefs.m68k_speed_throttle || currprefs.cpu_clock_multiplier != changed_prefs.cpu_clock_multiplier || currprefs.reset_delay != changed_prefs.reset_delay || currprefs.cpu_frequency != changed_prefs.cpu_frequency)
	{
		cpu_prefs_changed_flag |= 2;
	}
	return cpu_prefs_changed_flag;
}

void check_prefs_changed_cpu()
{
	if (!config_changed)
		return;

	currprefs.cpu_idle = changed_prefs.cpu_idle;
	currprefs.ppc_cpu_idle = changed_prefs.ppc_cpu_idle;
	currprefs.reset_delay = changed_prefs.reset_delay;
	currprefs.cpuboard_settings = changed_prefs.cpuboard_settings;

	if (check_prefs_changed_cpu2())
	{
		set_special(SPCFLAG_MODE_CHANGE);
		reset_frame_rate_hack();
	}
}

void init_m68k()
{
	prefs_changed_cpu();
	update_68k_cycles();

	for (int i = 0; i < 256; i++)
	{
		int j;
		for (j = 0; j < 8; j++)
		{
			if (i & (1 << j))
				break;
		}
		movem_index1[i] = j;
		movem_index2[i] = 7 - j;
		movem_next[i] = i & (~(1 << j));
	}

#if COUNT_INSTRS
	{
		FILE *f = fopen(icountfilename(), "r");
		memset(instrcount, 0, sizeof instrcount);
		if (f)
		{
			uae_u32 opcode, count, total;
			TCHAR name[20];
			write_log(_T("Reading instruction count file...\n"));
			fscanf(f, "Total: %lu\n", &total);
			while (fscanf(f, "%x: %lu %s\n", &opcode, &count, name) == 3)
			{
				instrcount[opcode] = count;
			}
			fclose(f);
		}
	}
#endif

	init_table68k();

	write_info(_T("%d CPU functions\n"), nr_cpuop_funcs);
}

struct regstruct regs, mmu_backup_regs;
struct flag_struct regflags;
static int m68kpc_offset;

STATIC_INLINE int in_rom(uaecptr pc)
{
	return (munge24(pc) & 0xFFF80000) == 0xF80000;
}

STATIC_INLINE int in_rtarea(uaecptr pc)
{
	return (munge24(pc) & 0xFFFF0000) == rtarea_base && (uae_boot_rom_type || currprefs.uaeboard > 0);
}

STATIC_INLINE void wait_memory_cycles()
{
	if (regs.memory_waitstate_cycles)
	{
		x_do_cycles(regs.memory_waitstate_cycles);
		regs.memory_waitstate_cycles = 0;
	}
	if (regs.ce020extracycles >= 16)
	{
		regs.ce020extracycles = 0;
		x_do_cycles(2 * cpucycleunit);
	}
}

STATIC_INLINE int adjust_cycles(int cycles)
{
	int mc = regs.memory_waitstate_cycles;
	regs.memory_waitstate_cycles = 0;
	cycles *= cycles_mult;
	cycles /= CYCLES_DIV;
	return cycles + mc;
}

void m68k_cancel_idle()
{
	cpu_last_stop_vpos = -1;
}

static void m68k_set_stop(int stoptype)
{
	if (regs.stopped)
	{
		return;
	}
	regs.stopped = stoptype;
	if (regs.intmask == 7)
	{
		gui_data.cpu_stopped = 1;
		gui_led(LED_CPU, 0, -1);
	}
	if (cpu_last_stop_vpos >= 0)
	{
		cpu_last_stop_vpos = vpos;
	}
}

static void m68k_unset_stop()
{
	regs.stopped = 0;
	if (gui_data.cpu_stopped)
	{
		gui_data.cpu_stopped = 0;
		gui_led(LED_CPU, 0, -1);
	}
	if (cpu_last_stop_vpos >= 0)
	{
		cpu_stopped_lines += vpos - cpu_last_stop_vpos;
		cpu_last_stop_vpos = vpos;
	}
}

static void activate_trace()
{
	unset_special(SPCFLAG_TRACE);
	set_special(SPCFLAG_DOTRACE);
}

// make sure interrupt is checked immediately after current instruction
void checkint ()
{
	return; // cryptodad not for Atari
	// doint();
	// intlev (); // cryptodad check for real interrupts

	if (!m68k_accurate_ipl && !currprefs.cachesize && !(regs.spcflags & SPCFLAG_INT) && (regs.spcflags & SPCFLAG_DOINT))
	{
		intlev (); // cryptodad check for real interrupts
		// set_special(SPCFLAG_INT);
		set_special (SPCFLAG_DOINT);
	}
}

void REGPARAM2 MakeSR()
{
	regs.sr = ((regs.t1 << 15) | (regs.t0 << 14) | (regs.s << 13) | (regs.m << 12) | (regs.intmask << 8) | (GET_XFLG() << 4) | (GET_NFLG() << 3) | (GET_ZFLG() << 2) | (GET_VFLG() << 1) | GET_CFLG());
}

static void SetSR(uae_u16 sr)
{
	regs.sr &= 0xff00;
	regs.sr |= sr;

	SET_XFLG((regs.sr >> 4) & 1);
	SET_NFLG((regs.sr >> 3) & 1);
	SET_ZFLG((regs.sr >> 2) & 1);
	SET_VFLG((regs.sr >> 1) & 1);
	SET_CFLG(regs.sr & 1);
}

extern volatile uint8_t g_irq_mask;
extern volatile uint8_t g_irq;
extern volatile uint8_t g_ipl;
extern volatile uint8_t g_buserr;
/* host-work marker sampled by ipl_task (emulator.c) */
extern "C" volatile uint32_t pistorm_cpu_hostop;
extern "C" int pistorm_tl_hbl(void);           /* emulator.c, timeline mode 2 */
extern "C" void pistorm_tl_cpu(uint8_t k, uint8_t a, uint8_t b, uint8_t c, uint32_t d);
extern "C" volatile uint32_t pistorm_vbl_taken;   /* emulator.c */
/* NOTE: the linked implementation (gpio/ps_protocol.c) takes a POINTER and
 * returns void - it waits for bus idle internally and stores the shifted
 * IPL value ((raw & 0x60) >> 4). The old zero-argument declaration here
 * matched the SMI protocol variant, which is NOT in the build: calling it
 * argument-less made the implementation store through whatever garbage was
 * in x0 - a random one-byte memory scribble on every call (crashed in
 * ps_read_ipl with si_addr=0 under heavy IDE+TimerA load). */
extern "C" void ps_read_ipl(uint8_t *ipl);
extern "C" uint8_t ps_read_8(uint32_t address);
extern "C" uint16_t ps_read_16(uint32_t address);
extern "C" uint8_t ps_read_8_fc(uint32_t addr, uint8_t fc_value, uint8_t *berr_out);
extern "C" volatile uint32_t pistorm_mfp_iack_counts[16];
extern "C" volatile uint8_t pistorm_mfp_last_iack_vector;

#ifndef PISTORM_SERIAL_IRQ
#define PISTORM_SERIAL_IRQ 0
#endif

static inline void atari_serial_irq_poll(void)
{
#if PISTORM_SERIAL_IRQ
	uint8_t irq = 0;
	ps_read_ipl(&irq);   /* already shifted; waits for bus idle itself */
	if (!irq)
		return;

	g_irq = irq;
	regs.ipl_pin = irq;
	regs.ipl[0] = irq;
#endif
}

extern "C" void pistorm_cpu_irqwatch_dump(uint32_t raw6, uint32_t latched6, uint32_t raw4, uint32_t latched4)
{
#if 0
	uaecptr pc = m68k_getpc();
	fprintf(stderr,
		"[IRQCPU] raw6=%u latched6=%u raw4=%u latched4=%u pc=%08X op=%04X sr=%04X srmask=%d intmask=%d irqmask=%u g_irq=%u stopped=%d spc=%08X\n",
		raw6, latched6, raw4, latched4,
		(unsigned)pc, (unsigned)regs.ir, regs.sr, (regs.sr >> 8) & 7,
		regs.intmask, (unsigned)g_irq_mask, (unsigned)g_irq,
		regs.stopped, (unsigned)regs.spcflags);
#endif
}

void atari_request_irq_level(uae_u8 level)
{
	if (level == 0 || level > 7)
		return;

	if (level > g_irq)
		g_irq = level;
	regs.ipl_pin = g_irq;
	regs.ipl[0] = g_irq;
	set_special(SPCFLAG_BRK);
}

static void MakeFromSR_x(int t0trace)
{

	int oldm = regs.m;
	int olds = regs.s;
	int oldt0 = regs.t0;
	int oldt1 = regs.t1;

	SET_XFLG((regs.sr >> 4) & 1);
	SET_NFLG((regs.sr >> 3) & 1);
	SET_ZFLG((regs.sr >> 2) & 1);
	SET_VFLG((regs.sr >> 1) & 1);
	SET_CFLG(regs.sr & 1);

	//int sr_intmask = (regs.sr >> 8) & 7;

	if (regs.t1 == ((regs.sr >> 15) & 1) &&
		regs.t0 == ((regs.sr >> 14) & 1) &&
		regs.s == ((regs.sr >> 13) & 1) &&
		regs.m == ((regs.sr >> 12) & 1) &&
		regs.intmask == ((regs.sr >> 8) & 7))
		//g_irq_mask == sr_intmask)
		return;

	regs.t1 = (regs.sr >> 15) & 1;
	regs.t0 = (regs.sr >> 14) & 1;
	regs.s = (regs.sr >> 13) & 1;
	regs.m = (regs.sr >> 12) & 1;

	if (regs.intmask != ((regs.sr >> 8) & 7)) {
		int newimask = (regs.sr >> 8) & 7;
		
			if (regs.ipl_pin <= regs.intmask && regs.ipl_pin > newimask) {
#ifndef PISTORM_ATARI
				if (!currprefs.cachesize) {
					set_special(SPCFLAG_INT);
				} else {
					set_special(SPCFLAG_DOINT);
				}
#endif
			}
#ifdef PISTORM_ATARI
		/* The mask came DOWN past an interrupt that is already latched.
		 * ipl_task latches g_irq only while it is unmasked; if the guest
		 * raised its mask before taking it (ori #$0700,sr ... ), g_irq
		 * stays set and ipl_task will not ask again - it only acts on a
		 * level ABOVE g_irq. Nothing then broke the compiled chain when
		 * the mask came back down (RTE, move to sr), so the interrupt
		 * waited for the countdown to run out by itself: a whole
		 * jit_power budget. Ask for the exit here. This is the CPU
		 * thread, so the countdown store cannot race the block-end
		 * load/sub/store, and it costs one byte load per mask change. */
		if (newimask < regs.intmask && g_irq > newimask)
			set_special(SPCFLAG_BRK);
#endif

		{	/* PISTORM_IPL_TIMELINE=2 (emulator.c): mask changes */
			if (pistorm_tl_hbl())
				pistorm_tl_cpu('M', (uint8_t)regs.intmask, (uint8_t)newimask, 0,
				               m68k_getpc() & 0x00FFFFFFu);
		}
		regs.intmask = newimask;
		g_irq_mask = newimask;
	}

	if (currprefs.cpu_model >= 68020)
	{
		/* 68060 does not have MSP but does have M-bit.. */
		if (currprefs.cpu_model >= 68060)
			regs.msp = regs.isp;
		if (olds != regs.s)
		{
			if (olds)
			{
				if (oldm)
					regs.msp = m68k_areg(regs, 7);
				else
					regs.isp = m68k_areg(regs, 7);
				m68k_areg(regs, 7) = regs.usp;
			}
			else
			{
				regs.usp = m68k_areg(regs, 7);
				m68k_areg(regs, 7) = regs.m ? regs.msp : regs.isp;
			}
		}
		else if (olds && oldm != regs.m)
		{
			if (oldm)
			{
				regs.msp = m68k_areg(regs, 7);
				m68k_areg(regs, 7) = regs.isp;
			}
			else
			{
				regs.isp = m68k_areg(regs, 7);
				m68k_areg(regs, 7) = regs.msp;
			}
		}
		if (currprefs.cpu_model >= 68060)
			regs.t0 = 0;
	}
	else
	{
		regs.t0 = regs.m = 0;
		if (olds != regs.s)
		{
			if (olds)
			{
				regs.isp = m68k_areg(regs, 7);
				m68k_areg(regs, 7) = regs.usp;
			}
			else
			{
				regs.usp = m68k_areg(regs, 7);
				m68k_areg(regs, 7) = regs.isp;
			}
		}
	}
	if (currprefs.mmu_model)
		mmu_set_super(regs.s != 0);

#ifdef JIT
	// if JIT enabled and T1, T0 or M changes: end compile.
	if (currprefs.cachesize && (oldt0 != regs.t0 || oldt1 != regs.t1 || oldm != regs.m))
	{
		set_special(SPCFLAG_END_COMPILE);
	}
#endif

	if (regs.t1 || regs.t0)
	{
		set_special(SPCFLAG_TRACE);
	}
	else
	{
		/* Keep SPCFLAG_DOTRACE, we still want a trace exception for
		SR-modifying instructions (including STOP).  */
		unset_special(SPCFLAG_TRACE);
	}
	// Stop SR-modification does not generate T0
	// If this SR modification set Tx bit, no trace until next instruction.
	if (!regs.stopped && ((oldt0 && t0trace && currprefs.cpu_model >= 68020) || oldt1))
	{
		// Always trace if Tx bits were already set, even if this SR modification cleared them.
		activate_trace();
	}
}

void REGPARAM2 MakeFromSR_T0()
{
	MakeFromSR_x(1);
}
void REGPARAM2 MakeFromSR()
{
	MakeFromSR_x(0);
}
void REGPARAM2 MakeFromSR_STOP()
{
	MakeFromSR_x(-1);
}

static bool internalexception(const int nr)
{
	return nr == 5 || nr == 6 || nr == 7 || (nr >= 32 && nr <= 47);
}

static bool is_interrupt_exception_vector(const int nr)
{
	return nr >= 24 && nr < 24 + 8;
}

static bool is_interrupt_level_vector(const int nr)
{
	return nr > 24 && nr < 24 + 8;
}

static int pistorm_spurious_interrupt_level;

static int interrupt_level_from_vector(const int nr)
{
	if (nr == 24)
		return pistorm_spurious_interrupt_level;
	if (is_interrupt_level_vector(nr))
		return nr - 24;
	return 0;
}

static bool set_interrupt_mask_from_vector(const int nr)
{
	const int level = interrupt_level_from_vector(nr);
	if (!level)
		return false;

	regs.intmask = level;
	g_irq_mask = level;
	regs.sr = (regs.sr & ~0x0700) | (level << 8);
	return true;
}

extern "C" int ps_host_is_bcm2837(void);
static uae_u8 atari_recover_mfp_vector_from_isrb(void)
{
#ifdef PISTORM_ATARI
	uint8_t berr = 0;

	/* ISRA first: channels 8-15 (Timer A/B, GPIP4-7) OUTRANK all of
	 * ISRB, and the channel the chip just acknowledged is by definition
	 * the highest in-service bit. The original ISRB-only read could not
	 * see a stuck Timer A (ch 13) - which is exactly what wedged under
	 * Paula: isra=20 held forever, everything at or below ch13 deaf. */
	const uae_u8 isra = ps_read_8_fc(0x00FFFA0Fu, 5, &berr);
	if (berr)
	{
		g_buserr = 0;
		return 0;
	}
	for (int bit = 7; bit >= 0; bit--)
	{
		if (isra & (1u << bit))
			return 0x48 + bit;
	}

	const uae_u8 isrb = ps_read_8_fc(0x00FFFA11u, 5, &berr);
	if (berr)
	{
		g_buserr = 0;
		return 0;
	}
	for (int bit = 7; bit >= 0; bit--)
	{
		if (isrb & (1u << bit))
			return 0x40 + bit;
	}
#endif
	return 0;
}

static uae_u8 atari_live_ipl_level(void)
{
#ifdef PISTORM_ATARI
	uint8_t ipl = 0;
	ps_read_ipl(&ipl);   /* already shifted; waits for bus idle itself */
	return ipl;
#else
	return 0;
#endif
}

/* Set by intlev_ack (jit_glue.cpp) when the level-6 vector came from the
 * Falcon DSP's host port (its IVR, $FFA203), not from the MFP. Any
 * vector is legitimate then - DSPBench and TOS put $FF there (vector
 * $3FC) - so the MFP-only checks below must not touch it. */
extern "C" volatile uint8_t pistorm_iack_dsp;

/* IACK GUARD - a level-6 vector that is in the MFP's range but names a
 * channel the guest has not enabled.
 *
 * Turrican II, Pi 4, fw 1.1b, 12 Nov 2026 (t2d capture): a level-6 IACK
 * that was on the bus at the moment Timer B's event arrived (88 lines
 * after its start, to within 2 us) came back $40 - channel 0, the printer
 * BUSY input, which nothing had enabled. $40 passed every check there was
 * (they only reject vectors OUTSIDE $40-$4F), the guest went through
 * vector $100 at IPL 6 and never came back: black screen, no sound. In
 * over 3 million level-6 interrupts logged before it there is not one
 * $40.
 *
 * The 68901 only ever passes the vector of a channel that is ENABLED
 * (IERA/IERB). pistorm_mfp_ier_ok holds the channels known enabled:
 * taken from the guest's own byte writes to $FFFA07/$FFFA09, and read
 * off the chip when it is not known (first use, or after a word/long
 * write). A vector for any other channel is checked against the chip
 * before it is called bad, so the shadow is only ever a fast path. A
 * bad one is logged with the chip's state and then handled exactly as a
 * vector outside the range always has been (in-service recovery, else
 * the IACK is not delivered and the MFP raises again whatever it still
 * has pending). PISTORM_IACK_GUARD=0 turns it off. */
extern "C" volatile uint8_t pistorm_iack_real;
extern "C" volatile uint32_t pistorm_iack_ticks;
static volatile uint16_t pistorm_mfp_ier_ok;      /* channels known enabled      */
static volatile uint8_t  pistorm_mfp_ier_known;   /* bit0 IERB, bit1 IERA valid  */
extern "C" void pistorm_mfp_ier_note(uint32_t addr, uint32_t value, int size)
{
	addr &= 0x00FFFFFFu;
	if (addr + size <= 0x00FFFA06u || addr > 0x00FFFA09u)
		return;
	if (size == 1 && addr == 0x00FFFA07u) {
		pistorm_mfp_ier_ok = (uint16_t)((pistorm_mfp_ier_ok & 0x00FFu) | ((value & 0xFFu) << 8));
		pistorm_mfp_ier_known |= 2;
	} else if (size == 1 && addr == 0x00FFFA09u) {
		pistorm_mfp_ier_ok = (uint16_t)((pistorm_mfp_ier_ok & 0xFF00u) | (value & 0xFFu));
		pistorm_mfp_ier_known |= 1;
	} else if (size != 1)
		pistorm_mfp_ier_known = 0;        /* word/long: ask the chip     */
}

/* true = `vec` ($40-$4F) names a channel that is not enabled */
static bool atari_mfp_vector_not_enabled(const uae_u8 vec)
{
#ifdef PISTORM_ATARI
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("PISTORM_IACK_GUARD");
		on = !(e && *e == '0');
	}
	if (!on || !pistorm_iack_real)
		return false;
	const uint16_t bit = (uint16_t)(1u << (vec & 0x0F));
	if (pistorm_mfp_ier_known == 3 && (pistorm_mfp_ier_ok & bit))
		return false;                     /* the usual case: one test    */
	uint8_t be = 0, wb = 0;
	const uae_u8 iera = ps_read_8_fc(0x00FFFA07u, 5, &be); wb |= be;
	const uae_u8 ierb = ps_read_8_fc(0x00FFFA09u, 5, &be); wb |= be;
	if (wb) {
		g_buserr = 0;
		return false;                     /* cannot tell: leave it alone */
	}
	pistorm_mfp_ier_ok = (uint16_t)((iera << 8) | ierb);
	pistorm_mfp_ier_known = 3;
	if (pistorm_mfp_ier_ok & bit)
		return false;
	{
		static uint32_t n;
		const uae_u8 ipra = ps_read_8_fc(0x00FFFA0Bu, 5, &be);
		const uae_u8 iprb = ps_read_8_fc(0x00FFFA0Du, 5, &be);
		const uae_u8 isra = ps_read_8_fc(0x00FFFA0Fu, 5, &be);
		const uae_u8 isrb = ps_read_8_fc(0x00FFFA11u, 5, &be);
		const uae_u8 imra = ps_read_8_fc(0x00FFFA13u, 5, &be);
		const uae_u8 imrb = ps_read_8_fc(0x00FFFA15u, 5, &be);
		const uae_u8 vr   = ps_read_8_fc(0x00FFFA17u, 5, &be);
		uint8_t live = 0xEE;
		ps_read_ipl(&live);
		g_buserr = 0;
		n++;
		if (n <= 32 || (n & 0x3ff) == 0)
			fprintf(stderr, "[IACK-GUARD] level-6 vector $%02X: channel %u is not enabled "
				"(IER %02X/%02X IPR %02X/%02X ISR %02X/%02X IMR %02X/%02X VR %02X) "
				"iack cycle %u ticks, IPL now %u, pc %06X - not delivered (count %u)\n",
				(unsigned)vec, (unsigned)(vec & 0x0F), iera, ierb, ipra, iprb,
				isra, isrb, imra, imrb, vr, (unsigned)pistorm_iack_ticks,
				(unsigned)live, (unsigned)(m68k_getpc() & 0x00FFFFFFu), n);
	}
	return true;
#else
	(void)vec;
	return false;
#endif
}

static bool atari_iack_vector_is_valid(const int level, const int bus_vector)
{
	if (level == 6 && pistorm_iack_dsp)
		return bus_vector >= 0 && bus_vector <= 0xff;
#ifdef PISTORM_ATARI
	/* Atari GLUE autovectors IPL2/IPL4. The MFP on IPL6 supplies vectors from
	 * its 0x40..0x4f block. Anything outside that range is not a usable Atari
	 * interrupt vector and must not be stacked or looked up as one. */
	return level == 6 && bus_vector >= 0x40 && bus_vector <= 0x4f;
#else
	return bus_vector >= 0 && bus_vector <= 0xff;
#endif
}

static int effective_interrupt_vector(const int nr, const int vector_nr)
{
	extern uae_u16 pistorm_iack_vector;
	const int level = interrupt_level_from_vector(nr);
	const int bus_vector = pistorm_iack_vector & 0xFF;

	if (!is_interrupt_exception_vector(nr))
		return vector_nr;

	/* EmuTOS' default vector 24 handler panics. Do not let a stale failed-IACK
	 * marker leak into a later autovector exception. */
	/* Level-6 resolution trace (diag): whether each MFP interrupt was
	 * dispatched VECTORED (bus IACK vector 0x40-0x4F) or fell back to
	 * AUTOVECTOR - and through which VBR. Real hardware never uses the
	 * level-6 autovector: the MFP always supplies its vector. EmuTOS'
	 * default table hides an autovector fallback (it has a handler
	 * there); a guest that installs its own VBR (Basilisk) leaves that
	 * slot as garbage and dies on the first fallback. This line is the
	 * difference between those two dispatches, per interrupt. */
	if (level == 6 && pistorm_cpu_diag())
	{
		/* Budgeted PER VBR VALUE, not globally: the first attempt spent
		 * its whole budget on EmuTOS' boot traffic (vbr=0) and the run
		 * of interest - after the guest moved the VBR - was never
		 * sampled. A VBR change re-arms the counter. */
		static int shown;
		static uae_u32 last_vbr = 0xFFFFFFFFu;
		if (regs.vbr != last_vbr)
		{
			last_vbr = regs.vbr;
			shown = 0;
			fprintf(stderr, "[IACKRES] --- vbr changed to %08X ---\n",
					regs.vbr);
		}
		if (shown < 48)
		{
			shown++;
			fprintf(stderr, "[IACKRES] raw=%04X -> %s vec=%02X vbr=%08X\n",
					pistorm_iack_vector,
					(pistorm_iack_vector == 0xFFFE) ? "FAILED->auto" :
					(pistorm_iack_vector == 0xFFFF) ? "none->auto" :
					atari_iack_vector_is_valid(level, bus_vector)
					    ? "VECTORED" : "invalid->auto",
					bus_vector, regs.vbr);
		}
	}

	if (pistorm_iack_vector == 0xFFFE)
		return vector_nr;

	if (pistorm_iack_vector == 0xFFFF)
		return vector_nr;

	if (atari_iack_vector_is_valid(level, bus_vector))
		return bus_vector;

	return vector_nr;
}

static void exception_check_trace(int nr)
{
	unset_special(SPCFLAG_TRACE | SPCFLAG_DOTRACE);
	if (regs.t1)
	{
		/* trace stays pending if exception is div by zero, chk,
		 * trapv or trap #x. Except if 68040 or 68060.
		 */
		if (currprefs.cpu_model < 68040 && internalexception(nr))
		{
			set_special(SPCFLAG_DOTRACE);
		}
		// 68010 and RTE format error: trace is not cleared
		if (nr == 14 && currprefs.cpu_model == 68010)
		{
			set_special(SPCFLAG_DOTRACE);
		}
	}
	regs.t1 = regs.t0 = 0;
}

static void exception_debug(int nr)
{
#ifdef DEBUGGER
	if (!exception_debugging)
		return;
	console_out_f(_T("Exception %d, PC=%08X\n"), nr, M68K_GETPC);
#endif
}

#ifdef CPUEMU_13

/* cycle-exact exception handler, 68000 only */

/*

68000 Address/Bus Error:

- [memory access causing bus/address error]
- 8 idle cycles (+4 if bus error)
- write PC low word
- write SR
- write PC high word
- write instruction word
- write fault address low word
- write status code
- write fault address high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

68010 Address/Bus Error:

- [memory access causing bus/address error]
- 8 idle cycles (+4 if bus error)
- write word 28
- write word 26
- write word 27
- write word 25
- write word 23
- write word 24
- write word 22
- write word 21
- write word 20
- write word 19
- write word 18
- write word 17
- write word 16
- write word 15
- write word 13
- write word 14
- write instruction buffer
- (skipped)
- write data input buffer
- (skipped)
- write data output buffer
- (skipped)
- write fault address low word
- write fault address high word
- write special status word
- write PC low word
- write SR
- write PC high word
- write frame format
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch


Division by Zero:

- 4 idle cycles (EA + 4 cycles in cpuemu)
- write PC low word
- write SR
- write PC high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

Traps:

- 4 idle cycles
- write PC low word
- write SR
- write PC high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

TrapV:

(- normal prefetch done by TRAPV)
- write PC low word
- write SR
- write PC high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

CHK:

- 4 idle cycles (EA + 4/6 cycles in cpuemu)
- write PC low word
- write SR
- write PC high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

Illegal Instruction:
Privilege violation:
Trace:
Line A:
Line F:

- 4 idle cycles
- write PC low word
- write SR
- write PC high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

Interrupt:

- 6 idle cycles
- write PC low word
- read exception number byte from (0xfffff1 | (interrupt number << 1))
- 4 idle cycles
- write SR
- write PC high word
- read exception address high word
- read exception address low word
- prefetch
- 2 idle cycles
- prefetch

68010:

...
- write SR
- write PC high word
- write frame format
- read exception address high word
...

*/

#ifndef PISTORM_ATARI
static int iack_cycle(int nr)
{ // returning here makes emulation slower???
	// return nr; // neutralised - interrupts are handled in intlevel()

	int vector = nr;

	if (true)
	{
		// non-autovectored
		if (currprefs.cpu_model >= 68020)
		{
			return vector;
		}
		// this is basically normal memory access and takes 4 cycles (without wait states).
		vector = x_get_byte(0x00fffff1 | ((nr - 24) << 1));
		x_do_cycles(4 * cpucycleunit);
	}
	else
	{
		// autovectored
	}
	return vector;
}
#endif

static void Exception_ce000(int nr)
{
	uae_u32 currpc = m68k_getpc(), newpc;
	int sv = regs.s;
	int start, interrupt;
	int vector_nr = nr;
	int frame_id = 0;

	start = 6;
	interrupt = is_interrupt_exception_vector(nr);
	if (!interrupt)
	{
		start = 4;
		if (nr == 7)
		{ // TRAPV
			start = 0;
		}
		else if (nr == 3)
		{
			if (currprefs.cpu_model == 68000)
				start = 8;
			else
				start = 4;
		}
		else if (nr == 2)
		{
			if (currprefs.cpu_model == 68000)
				start = 12;
			else
				start = 8;
		}
	}

	if (start)
		x_do_cycles(start * cpucycleunit);

	exception_debug(nr);
	MakeSR();
	if (interrupt)
		vector_nr = effective_interrupt_vector(nr, vector_nr);

	bool g1 = generates_group1_exception(regs.ir);
	if (!regs.s)
	{
		regs.usp = m68k_areg(regs, 7);
		m68k_areg(regs, 7) = regs.isp;
		regs.s = 1;
	}
	if (nr == 2 || nr == 3)
	{ /* 2=bus error, 3=address error */
		if ((m68k_areg(regs, 7) & 1) || exception_in_exception < 0)
		{
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
			return;
		}
#ifdef DEBUGGER
		write_log(_T("Exception %d (%08x %x) at %x -> %x!\n"),
				  nr, last_op_for_exception_3, last_addr_for_exception_3, currpc, get_long_debug(4 * nr));
#endif
		if (currprefs.cpu_model == 68000)
		{
			// 68000 bus/address error
			uae_u16 mode = (sv ? 4 : 0) | last_fc_for_exception_3;
			mode |= last_writeaccess_for_exception_3 ? 0 : 16;
			mode |= last_notinstruction_for_exception_3 ? 8 : 0;
			// undocumented bits contain opcode
			mode |= last_op_for_exception_3 & ~31;
			m68k_areg(regs, 7) -= 7 * 2;
			exception_in_exception = -1;
			x_put_word(m68k_areg(regs, 7) + 12, last_addr_for_exception_3);
			x_put_word(m68k_areg(regs, 7) + 8, regs.sr);
			x_put_word(m68k_areg(regs, 7) + 10, last_addr_for_exception_3 >> 16);
			x_put_word(m68k_areg(regs, 7) + 6, last_op_for_exception_3);
			x_put_word(m68k_areg(regs, 7) + 4, last_fault_for_exception_3);
			x_put_word(m68k_areg(regs, 7) + 0, mode);
			x_put_word(m68k_areg(regs, 7) + 2, last_fault_for_exception_3 >> 16);
			goto kludge_me_do;
		}
		else
		{
			// 68010 bus/address error (partially implemented only)
			uae_u16 in = regs.read_buffer;
			uae_u16 out = regs.write_buffer;
			uae_u16 ssw = (sv ? 4 : 0) | last_fc_for_exception_3;
			ssw |= last_di_for_exception_3 > 0 ? 0x0000 : (last_di_for_exception_3 < 0 ? (0x2000 | 0x1000) : 0x2000);
			ssw |= (!last_writeaccess_for_exception_3 && last_di_for_exception_3) ? 0x1000 : 0x000; // DF
			ssw |= (last_op_for_exception_3 & 0x10000) ? 0x0400 : 0x0000;							// HB
			ssw |= last_size_for_exception_3 == 0 ? 0x0200 : 0x0000;								// BY
			ssw |= last_writeaccess_for_exception_3 ? 0 : 0x0100;									// RW
			if (last_op_for_exception_3 & 0x20000)
				ssw &= 0x00ff;
			m68k_areg(regs, 7) -= (29 - 4) * 2;
			exception_in_exception = -1;
			frame_id = 8;
			for (int i = 0; i < 15; i++)
			{
				x_put_word(m68k_areg(regs, 7) + 20 + i * 2, ((i + 1) << 8) | ((i + 2) << 0));
			}
			x_put_word(m68k_areg(regs, 7) + 18, 0);							// version
			x_put_word(m68k_areg(regs, 7) + 16, regs.irc);					// instruction input buffer
			x_put_word(m68k_areg(regs, 7) + 12, in);						// data input buffer
			x_put_word(m68k_areg(regs, 7) + 8, out);						// data output buffer
			x_put_word(m68k_areg(regs, 7) + 4, last_fault_for_exception_3); // fault addr
			x_put_word(m68k_areg(regs, 7) + 2, last_fault_for_exception_3 >> 16);
			x_put_word(m68k_areg(regs, 7) + 0, ssw); // ssw
		}
	}
	if (currprefs.cpu_model == 68010)
	{
		// 68010 creates only format 0 and 8 stack frames
		m68k_areg(regs, 7) -= 4 * 2;
		if (m68k_areg(regs, 7) & 1)
		{
			exception3_notinstruction(regs.ir, m68k_areg(regs, 7) + 4);
			return;
		}
		exception_in_exception = 1;
		x_put_word(m68k_areg(regs, 7) + 4, currpc); // write low address
		// if (interrupt) {
		//	vector_nr = iack_cycle(nr);
		// }
		x_put_word(m68k_areg(regs, 7) + 0, regs.sr);	  // write SR
		x_put_word(m68k_areg(regs, 7) + 2, currpc >> 16); // write high address
		x_put_word(m68k_areg(regs, 7) + 6, (frame_id << 12) | (vector_nr * 4));
	}
	else
	{
		m68k_areg(regs, 7) -= 3 * 2;
		if (m68k_areg(regs, 7) & 1)
		{
			exception3_notinstruction(regs.ir, m68k_areg(regs, 7) + 4);
			return;
		}
		exception_in_exception = 1;
		x_put_word(m68k_areg(regs, 7) + 4, currpc); // write low address
		// if (interrupt) {
		//	vector_nr = iack_cycle(nr);
		// }
		x_put_word(m68k_areg(regs, 7) + 0, regs.sr);	  // write SR
		x_put_word(m68k_areg(regs, 7) + 2, currpc >> 16); // write high address
	}
kludge_me_do:
	if ((regs.vbr & 1) && currprefs.cpu_model <= 68010)
	{
		cpu_halt(CPU_HALT_DOUBLE_FAULT);
		return;
	}
		if (interrupt)
		{
			set_interrupt_mask_from_vector(nr);
		}

	newpc = x_get_word(regs.vbr + 4 * vector_nr) << 16; // read high address
	newpc |= x_get_word(regs.vbr + 4 * vector_nr + 2);	// read low address
	exception_in_exception = 0;
	if (newpc & 1)
	{
		if (nr == 2 || nr == 3)
		{
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
			return;
		}
			if (currprefs.cpu_model == 68000)
			{
				// if exception vector is odd:
				// opcode is last opcode executed, address is address of exception vector
				// pc is last prefetch address
				regs.t1 = 0;
				MakeSR();
				m68k_setpc(regs.vbr + 4 * vector_nr);
				if (interrupt)
				{
					regs.ir = interrupt_level_from_vector(nr);
					exception3_read_access(regs.ir | 0x20000 | 0x10000, newpc, sz_word, 2);
				}
				else
				{
					exception3_read_access(regs.ir | 0x40000 | 0x20000 | (g1 ? 0x10000 : 0), newpc, sz_word, 2);
				}
		}
		else if (currprefs.cpu_model == 68010)
		{
			// offset, not vbr + offset
			regs.t1 = 0;
			MakeSR();
			regs.write_buffer = 4 * vector_nr;
			regs.read_buffer = newpc;
			regs.irc = regs.read_buffer;
			exception3_read_access(regs.opcode, newpc, sz_word, 2);
		}
		else
		{
			exception_check_trace(nr);
			exception3_notinstruction(regs.ir, newpc);
		}
		return;
	}
	m68k_setpc(newpc);
#ifdef DEBUGGER
	branch_stack_push(currpc, currpc);
#endif
	regs.ir = x_get_word(m68k_getpc()); // prefetch 1
	if (hardware_bus_error)
	{
		if (nr == 2 || nr == 3)
		{
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
			return;
		}
		exception2_fetch(regs.irc, 0, 0);
		return;
	}
	regs.ird = regs.ir;
	x_do_cycles(2 * cpucycleunit);
	if (m68k_accurate_ipl)
	{
		ipl_fetch_next();
	}
	regs.irc = x_get_word(m68k_getpc() + 2); // prefetch 2
	if (hardware_bus_error)
	{
		if (nr == 2 || nr == 3)
		{
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
			return;
		}
		exception2_fetch(regs.ir, 0, 2);
		return;
	}
#ifdef JIT
	if (currprefs.cachesize)
	{
		set_special(SPCFLAG_END_COMPILE);
	}
#endif
	exception_check_trace(nr);
}
#endif




#if (1)
// 68030 MMU
static void Exception_mmu030(int nr, uaecptr oldpc)
{
	uae_u32 currpc = m68k_getpc(), newpc;
	int interrupt, vector_nr = nr;

	interrupt = is_interrupt_exception_vector(nr);
	// cryptodad - Atari - int vec has been decided by real-bus read
	// if (interrupt)
	//	vector_nr = iack_cycle(nr);

	// exception_debug (nr);
	MakeSR();
	if (interrupt)
		vector_nr = effective_interrupt_vector(nr, vector_nr);

	if (!regs.s)
	{
		regs.usp = m68k_areg(regs, 7);
		m68k_areg(regs, 7) = regs.m ? regs.msp : regs.isp;
		regs.s = 1;
		mmu_set_super(true);
	}

	newpc = x_get_long(regs.vbr + 4 * vector_nr);

	if (regs.m && interrupt)
	{ /* M + Interrupt */
		Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x0);
		MakeSR();
		regs.m = 0;
		regs.msp = m68k_areg(regs, 7);
		m68k_areg(regs, 7) = regs.isp;
		Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x1);
	}
	else if (nr == 2)
	{
		if (mmu030_state[1] & MMU030_STATEFLAG1_LASTWRITE)
		{
			Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0xA);
		}
		else
		{
			Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0xB);
		}
	}
	else if (nr == 3)
	{
		regs.mmu_fault_addr = last_fault_for_exception_3;
		mmu030_state[0] = mmu030_state[1] = 0;
		mmu030_data_buffer_out = 0;
		Exception_build_stack_frame(last_fault_for_exception_3, currpc, MMU030_SSW_RW | MMU030_SSW_SIZE_W | (regs.s ? 6 : 2), vector_nr, 0xB);
	}
	else
	{
		Exception_build_stack_frame_common(oldpc, currpc, regs.mmu_ssw, nr, vector_nr);
	}

	if (newpc & 1)
	{
		if (nr == 2 || nr == 3)
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
		else
			exception3_read_special(regs.ir, newpc, 1, 1);
		return;
	}
	if (interrupt)
	{
		set_interrupt_mask_from_vector(nr);
	}

	m68k_setpci(newpc);
	fill_prefetch();
	exception_check_trace(nr);
}

#else

static void Exception_mmu030 (int nr, uaecptr oldpc)
{
	uae_u32 currpc = m68k_getpc (), newpc;
	int interrupt, vector_nr = nr;

	interrupt = nr >= 24 && nr < 24 + 8;
	if (interrupt)
		vector_nr = nr;

	exception_debug (nr);
	MakeSR ();

	if (!regs.s) {
		regs.usp = m68k_areg (regs, 7);
		m68k_areg(regs, 7) = regs.m ? regs.msp : regs.isp;
		regs.s = 1;
		mmu_set_super (true);
	}

	newpc = x_get_long (regs.vbr + 4 * vector_nr);

	if (regs.m && interrupt) { /* M + Interrupt */
		Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x0);
		MakeSR ();
		regs.m = 0;
		regs.msp = m68k_areg (regs, 7);
		m68k_areg (regs, 7) = regs.isp;
		Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x1);
	} else if (nr == 2) {
		if (mmu030_state[1] & MMU030_STATEFLAG1_LASTWRITE) {
			Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0xA);
		} else {
			Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0xB);
		}
	} else if (nr == 3) {
		regs.mmu_fault_addr = last_fault_for_exception_3;
		mmu030_state[0] = mmu030_state[1] = 0;
		mmu030_data_buffer_out = 0;
		Exception_build_stack_frame(last_fault_for_exception_3, currpc, MMU030_SSW_RW | MMU030_SSW_SIZE_W | (regs.s ? 6 : 2), vector_nr,  0xB);
	} else {
		Exception_build_stack_frame_common(oldpc, currpc, regs.mmu_ssw, nr, vector_nr);
	}

	if (newpc & 1) {
		if (nr == 2 || nr == 3)
			cpu_halt (CPU_HALT_DOUBLE_FAULT);
		else
			exception3_read_special(regs.ir, newpc, 1, 1);
		return;
	}
	if (interrupt)
		regs.intmask = nr - 24;
	m68k_setpci (newpc);
	fill_prefetch ();
	exception_check_trace (nr);
}


#endif



// 68040/060 MMU
static void Exception_mmu(int nr, uaecptr oldpc)
{
	uae_u32 currpc = m68k_getpc(), newpc;
	int interrupt;
	int vector_nr = nr;

	interrupt = is_interrupt_exception_vector(nr);
	// if (interrupt)
	//	vector_nr = iack_cycle(nr);

	// exception vector fetch and exception stack frame
	// operations don't allocate new cachelines
	cache_default_data |= CACHE_DISABLE_ALLOCATE;

	exception_debug(nr);
	MakeSR();
	if (interrupt)
		vector_nr = effective_interrupt_vector(nr, vector_nr);

	if (!regs.s)
	{
		regs.usp = m68k_areg(regs, 7);
		if (currprefs.cpu_model >= 68020 && currprefs.cpu_model < 68060)
		{
			m68k_areg(regs, 7) = regs.m ? regs.msp : regs.isp;
		}
		else
		{
			m68k_areg(regs, 7) = regs.isp;
		}
		regs.s = 1;
		mmu_set_super(true);
	}

	newpc = x_get_long(regs.vbr + 4 * vector_nr);
#if 0
	write_log (_T("Exception %d: %08x -> %08x\n"), nr, currpc, newpc);
#endif

	if (nr == 2)
	{	// bus error
		// write_log (_T("Exception_mmu %08x %08x %08x\n"), currpc, oldpc, regs.mmu_fault_addr);
		if (currprefs.mmu_model == 68040)
			Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x7);
		else
			Exception_build_stack_frame(regs.mmu_fault_addr, currpc, regs.mmu_fslw, vector_nr, 0x4);
	}
	else if (nr == 3)
	{ // address error
		Exception_build_stack_frame(last_fault_for_exception_3, currpc, 0, vector_nr, 0x2);
#ifdef DEBUGGER
		write_log(_T("Exception %d (%x) at %x -> %x!\n"), nr, last_fault_for_exception_3, currpc, get_long_debug(regs.vbr + 4 * nr));
#endif
	}
	else if (regs.m && interrupt)
	{ /* M + Interrupt */
		Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x0);
		MakeSR();
		regs.m = 0;
		if (currprefs.cpu_model < 68060)
		{
			regs.msp = m68k_areg(regs, 7);
			Exception_build_stack_frame(oldpc, currpc, regs.mmu_ssw, vector_nr, 0x1);
		}
	}
	else
	{
		Exception_build_stack_frame_common(oldpc, currpc, regs.mmu_ssw, nr, vector_nr);
	}

	if (newpc & 1)
	{
		if (nr == 2 || nr == 3)
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
		else
			exception3_read_special(regs.ir, newpc, 2, 1);
		return;
	}

	cache_default_data &= ~CACHE_DISABLE_ALLOCATE;

	m68k_setpci(newpc);
	if (interrupt)
	{
		if (nr < 24 || nr >= 32)
			fprintf(stderr, "Exception_mmu(): invalid nr 0x%X to set mask\n", nr);
		set_interrupt_mask_from_vector(nr);
	}
	fill_prefetch();
	exception_check_trace(nr);
}

static void add_approximate_exception_cycles(int nr)
{
	int cycles;

	if (currprefs.cpu_model == 68000)
	{
		if (nr >= 24 && nr <= 31)
		{
			/* Interrupts */
			cycles = 44;
#ifdef PISTORM_ATARI
			/* An ST's interrupts cost more than the generic 44: the IACK
			 * bus cycle comes on top (Hatari cpu/newcpu.c, m68000.h, all
			 * measured on real STs):
			 *   level 6, the MFP: 12 cycles before the IACK, the MFP's
			 *     vectored IACK 12, then 32 for the frame and the vector:
			 *     56 cycles.
			 *   level 2 HBL / level 4 VBL: autovectored - VPA makes the
			 *     IACK wait for the E clock (every 10 cycles): 12, then
			 *     0..9 to the next E edge, then 10, then 32: 54..63 cycles.
			 * The real IACK has already happened on the real bus; this is
			 * the guest's clock, which the governor paces and the
			 * beam-timed handlers are placed by - 12 cycles (1.5 us) short
			 * for every interrupt otherwise. The E clock's phase is the
			 * guest clock's here, as in Hatari (CyclesGlobalClockCounter):
			 * the same 0..9 spread a real ST shows. */
			if (nr == 30)
				cycles = 56;
			else if (nr == 26 || nr == 28) {
				const evt_t c8 = get_cycles() / (CYCLE_UNIT / 2) + 12;
				const int e = (int)((10 - c8 % 10) % 10);
				cycles = 54 + e;
			}
#endif
		}
		else if (nr >= 32 && nr <= 47)
		{
			/* Trap */
			cycles = 34;
		}
		else
		{
			switch (nr)
			{
			case 2:
				cycles = 58;
				break; /* Bus error */
			case 3:
				cycles = 54;
				break; /* Address error */
			case 4:
				cycles = 34;
				break; /* Illegal instruction */
			case 5:
				cycles = 34;
				break; /* Division by zero */
			case 6:
				cycles = 34;
				break; /* CHK */
			case 7:
				cycles = 30;
				break; /* TRAPV */
			case 8:
				cycles = 34;
				break; /* Privilege violation */
			case 9:
				cycles = 34;
				break; /* Trace */
			case 10:
				cycles = 34;
				break; /* Line-A */
			case 11:
				cycles = 34;
				break; /* Line-F */
			default:
				cycles = 4;
				break;
			}
		}
	}
	else if (currprefs.cpu_model == 68010)
	{
		if (nr >= 24 && nr <= 31)
		{
			/* Interrupts */
			cycles = 48;
		}
		else if (nr >= 32 && nr <= 47)
		{
			/* Trap */
			cycles = 38;
		}
		else
		{
			switch (nr)
			{
			case 2:
				cycles = 140;
				break; /* Bus error */
			case 3:
				cycles = 136;
				break; /* Address error */
			case 4:
				cycles = 38;
				break; /* Illegal instruction */
			case 5:
				cycles = 38;
				break; /* Division by zero */
			case 6:
				cycles = 38;
				break; /* CHK */
			case 7:
				cycles = 40;
				break; /* TRAPV */
			case 8:
				cycles = 38;
				break; /* Privilege violation */
			case 9:
				cycles = 38;
				break; /* Trace */
			case 10:
				cycles = 38;
				break; /* Line-A */
			case 11:
				cycles = 38;
				break; /* Line-F */
			case 14:
				cycles = 38;
				break; /* RTE frame error */
			default:
				cycles = 4;
				break;
			}
		}
	}
	else
	{
		return;
	}
	cycles = adjust_cycles(cycles * CYCLE_UNIT / 2);
	x_do_cycles(cycles);
}

static void Exception_normal(int nr)
{
	extern addrbank pistorm_dummy_bank; // cryptodad
	uae_u32 newpc;
	uae_u32 currpc = m68k_getpc();
	uae_u32 nextpc;
	int sv = regs.s;
	int interrupt;
	int vector_nr = nr;
	bool g1 = false;
	// extern volatile uint8_t g_buserr;

	// if (nr == 2)
	//	g_buserr = 0;

	cache_default_data |= CACHE_DISABLE_ALLOCATE;

	interrupt = is_interrupt_exception_vector(nr);
	// #if (0) // cryptodad this has already been done for real on the bus
	// if (interrupt)
	//	vector_nr = iack_cycle(nr);
	// #endif
	if (currprefs.cpu_model <= 68010)
	{
		g1 = generates_group1_exception(regs.ir);
	}

	exception_debug(nr);
	MakeSR();
	if (interrupt)
		vector_nr = effective_interrupt_vector(nr, vector_nr);

	if (!regs.s)
	{
		regs.usp = m68k_areg(regs, 7);
		if (currprefs.cpu_model >= 68020 && currprefs.cpu_model < 68060)
		{
			m68k_areg(regs, 7) = regs.m ? regs.msp : regs.isp;
		}
		else
		{
			m68k_areg(regs, 7) = regs.isp;
		}
		regs.s = 1;
		if (currprefs.mmu_model)
			mmu_set_super(regs.s != 0);
	}

	if ((m68k_areg(regs, 7) & 1) && currprefs.cpu_model < 68020)
	{
		if (nr == 2 || nr == 3)
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
		else
			exception3_notinstruction(regs.ir, m68k_areg(regs, 7));
		return;
	}
	if ((nr == 2 || nr == 3) && exception_in_exception < 0)
	{
		cpu_halt(CPU_HALT_DOUBLE_FAULT);
		return;
	}

	if (!currprefs.cpu_compatible)
	{
		addrbank *ab = &get_mem_bank(m68k_areg(regs, 7) - 4);
		// Not plain RAM check because some CPU type tests that
		// don't need to return set stack to ROM..
		if (!ab || ab == &pistorm_dummy_bank || (ab->flags & ABFLAG_IO))
		{
			cpu_halt(CPU_HALT_SSP_IN_NON_EXISTING_ADDRESS);
			return;
		}
	}

	bool used_exception_build_stack_frame = false;

	if (currprefs.cpu_model > 68000)
	{
		uae_u32 oldpc = regs.instruction_pc;
		nextpc = exception_pc(nr);
		if (nr == 2 || nr == 3)
		{
			int i;
			if (currprefs.cpu_model >= 68040)
			{
				if (nr == 2)
				{
					if (currprefs.mmu_model)
					{
						// 68040/060 mmu bus error
						for (i = 0; i < 7; i++)
						{
							m68k_areg(regs, 7) -= 4;
							x_put_long(m68k_areg(regs, 7), 0);
						}
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), regs.wb3_data);
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), regs.mmu_fault_addr);
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), regs.mmu_fault_addr);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), regs.wb3_status);
						regs.wb3_status = 0;
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), regs.mmu_ssw);
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), regs.mmu_fault_addr);

						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0x7000 + vector_nr * 4);
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), regs.instruction_pc);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), regs.sr);
						newpc = x_get_long(regs.vbr + 4 * vector_nr);
						if (newpc & 1)
						{
							if (nr == 2 || nr == 3)
								cpu_halt(CPU_HALT_DOUBLE_FAULT);
							else
								exception3_read_special(regs.ir, newpc, 2, 1);
							return;
						}
						m68k_setpc(newpc);
#ifdef JIT
						if (currprefs.cachesize)
						{
							set_special(SPCFLAG_END_COMPILE);
						}
#endif
						exception_check_trace(nr);
						return;
					}
					else
					{

						// 68040 bus error (not really, some garbage?)
						for (i = 0; i < 18; i++)
						{
							m68k_areg(regs, 7) -= 2;
							x_put_word(m68k_areg(regs, 7), 0);
						}
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), last_fault_for_exception_3);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0x0140 | (sv ? 6 : 2)); /* SSW */
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), last_addr_for_exception_3);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), 0x7000 + vector_nr * 4);
						m68k_areg(regs, 7) -= 4;
						x_put_long(m68k_areg(regs, 7), regs.instruction_pc);
						m68k_areg(regs, 7) -= 2;
						x_put_word(m68k_areg(regs, 7), regs.sr);
						goto kludge_me_do;
					}
				}
				else
				{
					// 68040/060 odd PC address error
					Exception_build_stack_frame(last_fault_for_exception_3, currpc, 0, vector_nr, 0x02);
					used_exception_build_stack_frame = true;
				}
			}
			else if (currprefs.cpu_model >= 68020)
			{
				// 68020/030 odd PC address error (partially implemented only)
				// annoyingly this generates frame B, not A.
				uae_u16 ssw = (sv ? 4 : 0) | last_fc_for_exception_3;
				ssw |= MMU030_SSW_RW | MMU030_SSW_SIZE_W;
				regs.mmu_fault_addr = last_fault_for_exception_3;
				mmu030_state[0] = mmu030_state[1] = 0;
				mmu030_data_buffer_out = 0;
				Exception_build_stack_frame(last_fault_for_exception_3, currpc, ssw, vector_nr, 0x0b);
				used_exception_build_stack_frame = true;
			}
			else
			{
				// 68010 bus/address error (partially implemented only)
				uae_u16 ssw = (sv ? 4 : 0) | last_fc_for_exception_3;
				ssw |= last_di_for_exception_3 > 0 ? 0x0000 : (last_di_for_exception_3 < 0 ? (0x2000 | 0x1000) : 0x2000);
				ssw |= (!last_writeaccess_for_exception_3 && last_di_for_exception_3) ? 0x1000 : 0x000; // DF
				ssw |= (last_op_for_exception_3 & 0x10000) ? 0x0400 : 0x0000;							// HB
				ssw |= last_size_for_exception_3 == 0 ? 0x0200 : 0x0000;								// BY
				ssw |= last_writeaccess_for_exception_3 ? 0x0000 : 0x0100;								// RW
				if (last_op_for_exception_3 & 0x20000)
					ssw &= 0x00ff;
				regs.mmu_fault_addr = last_fault_for_exception_3;
				Exception_build_stack_frame(oldpc, currpc, ssw, vector_nr, 0x08);
				used_exception_build_stack_frame = true;
			}
#ifdef DEBUGGER
			write_log(_T("Exception %d (%x) at %x -> %x!\n"), nr, regs.instruction_pc, currpc, get_long_debug(regs.vbr + 4 * vector_nr));
#endif
		}
		else if (regs.m && interrupt)
		{ /* M + Interrupt */
			m68k_areg(regs, 7) -= 2;
			x_put_word(m68k_areg(regs, 7), vector_nr * 4);
			if (currprefs.cpu_model < 68060)
			{
				m68k_areg(regs, 7) -= 4;
				x_put_long(m68k_areg(regs, 7), currpc);
				m68k_areg(regs, 7) -= 2;
				x_put_word(m68k_areg(regs, 7), regs.sr);
				regs.sr |= (1 << 13);
				regs.msp = m68k_areg(regs, 7);
				regs.m = 0;
				m68k_areg(regs, 7) = regs.isp;
				m68k_areg(regs, 7) -= 2;
				x_put_word(m68k_areg(regs, 7), 0x1000 + vector_nr * 4);
			}
		}
		else
		{
			Exception_build_stack_frame_common(oldpc, currpc, regs.mmu_ssw, nr, vector_nr);
			used_exception_build_stack_frame = true;
		}
	}
	else
	{
		nextpc = m68k_getpc();
		if (nr == 2 || nr == 3)
		{
			// 68000 bus/address error
			uae_u16 mode = (sv ? 4 : 0) | last_fc_for_exception_3;
			mode |= last_writeaccess_for_exception_3 ? 0 : 16;
			mode |= last_notinstruction_for_exception_3 ? 8 : 0;
			exception_in_exception = -1;
			Exception_build_68000_address_error_stack_frame(mode, last_op_for_exception_3, last_fault_for_exception_3, last_addr_for_exception_3);
#ifdef DEBUGGER
			write_log(_T("Exception %d (%x) at %x -> %x!\n"), nr, last_fault_for_exception_3, currpc, get_long_debug(regs.vbr + 4 * vector_nr));
#endif
			goto kludge_me_do;
		}
	}
	if (!used_exception_build_stack_frame)
	{
		m68k_areg(regs, 7) -= 4;
		x_put_long(m68k_areg(regs, 7), nextpc);
		m68k_areg(regs, 7) -= 2;
		x_put_word(m68k_areg(regs, 7), regs.sr);
	}
	if (currprefs.cpu_model == 68060 && interrupt)
	{
		regs.m = 0;
	}
	if (currprefs.cpu_model == 68040 && nr == 3 && (last_op_for_exception_3 & 0x10000))
	{
		// Weird 68040 bug with RTR and RTE. New SR when exception starts. Stacked SR is different!
		// Just replace it in stack, it is safe enough because we are in address error exception
		// any other exception would halt the CPU.
		x_put_word(m68k_areg(regs, 7), last_sr_for_exception3);
	}
kludge_me_do:
	if ((regs.vbr & 1) && currprefs.cpu_model <= 68010)
	{
		cpu_halt(CPU_HALT_DOUBLE_FAULT);
		return;
	}
	if (interrupt)
	{
		if (nr < 24 || nr >= 32)
			fprintf(stderr, "Exception_normal(): invalid nr 0x%X to set mask\n", nr);
		set_interrupt_mask_from_vector(nr);
	}

	newpc = x_get_long(regs.vbr + 4 * vector_nr);

#ifdef JIT_DEBUG_MEM_CORRUPTION
	// v41: Multi-vector shadow guard — protect against blitter DMA corrupting
	// exception vectors 1-6 (0x004-0x01B) during Kickstart init.
	// v40 only guarded vector 2 (Bus Error). v40 testing proved vector 4
	// (Illegal Instruction) also gets corrupted, causing infinite exception
	// loops and stack overflow crashes.
	// v41 also fixes v40 byte-order bug: shadows now stored in M68k BE format
	// matching x_get_long() output, so comparisons work correctly on LE ARM64.
	if (vector_nr >= 1 && vector_nr <= 6)
	{
		extern uae_u32 jit_vec_shadow[];
		uae_u32 shadow_val = jit_vec_shadow[vector_nr];
		if (shadow_val != 0 && newpc != shadow_val)
		{
			// Vector differs from shadow — likely blitter DMA corruption
			write_log("JIT_VEC v41: Exception %d: vec=0x%08x shadow=0x%08x "
					  "— using shadow!\n",
					  vector_nr, newpc, shadow_val);
			newpc = shadow_val;
		}
	}
#endif
	exception_in_exception = 0;
	if (newpc & 1)
	{
		if (nr == 2 || nr == 3)
		{
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
			return;
		}
		// 4 idle, write pc low, write sr, write pc high, read vector high, read vector low
		x_do_cycles(adjust_cycles(6 * 4 * CYCLE_UNIT / 2));
		if (currprefs.cpu_model == 68000)
		{
			regs.t1 = 0;
			MakeSR();
			m68k_setpc(regs.vbr + 4 * vector_nr);
			if (interrupt)
			{
				regs.ir = interrupt_level_from_vector(nr);
				exception3_read_access(regs.ir | 0x20000 | 0x10000, newpc, sz_word, 2);
			}
			else
			{
				exception3_read_access(regs.ir | 0x40000 | 0x20000 | (g1 ? 0x10000 : 0), newpc, sz_word, 2);
			}
		}
		else if (currprefs.cpu_model == 68010)
		{
			regs.t1 = 0;
			MakeSR();
			regs.write_buffer = 4 * vector_nr;
			regs.read_buffer = newpc;
			regs.irc = regs.read_buffer;
			exception3_read_access(regs.ir, newpc, sz_word, 2);
		}
		else
		{
			exception_check_trace(nr);
			exception3_notinstruction(regs.ir, newpc);
		}
		return;
	}
	add_approximate_exception_cycles(nr);
	m68k_setpc(newpc);
	cache_default_data &= ~CACHE_DISABLE_ALLOCATE;
#ifdef JIT
	if (currprefs.cachesize)
	{
		set_special(SPCFLAG_END_COMPILE);
	}
#endif
#ifdef DEBUGGER
	branch_stack_push(currpc, nextpc);
#endif
	// extern volatile uint8_t g_irq;
	// regs.ipl_pin = regs.intmask;//g_irq;//real_irq;//intlev();
	ipl_fetch_now();
	fill_prefetch();
	exception_check_trace(nr);
}

// address = format $2 stack frame address field
/* PISTORM_XBIOS_TRACE=1: log the XBIOS calls that change the screen -
 * Setscreen (5), VsetMode (88) - with their arguments and the caller.
 * Taken at TRAP #14 entry, before the frame is pushed, so a7 is the
 * caller's stack and points at the opcode word. For finding who resets
 * the line-A screen size under fVDI (the 320x200 pointer box). */
/* The basepage of the running process (os_header->p_run, TOS 1.02+ and
 * EmuTOS), 0 if it cannot be read. */
static uae_u32 g_rez_owner;          /* process that last set an ST rez */
static uae_u32 pistorm_cur_basepage(void)
{
	uae_u32 sb = get_long(0x4F2);
	if (!sb || (sb & 1) || sb >= 0x01000000)
		return 0;
	uae_u32 pr = get_long(sb + 0x28);
	if (!pr || (pr & 1) || pr >= 0x01000000)
		return 0;
	return get_long(pr);
}

/* TRAP #1 entry: when the process that changed the ST rez (Setscreen with
 * a rez) ends with Pterm0/Pterm, hand fVDI its line-A screen size back -
 * EmuTOS left it at the ST rez and fVDI clips the pointer to it. */
extern "C" void pistorm_fvdi_linea_restore(void);
extern "C" void pistorm_fvdi_set_st_yield(int on);
extern "C" void pistorm_ste_extras_reset(void);
static void pistorm_gemdos_hook(void)
{
	uae_u16 op = get_word(m68k_areg(regs, 7));
	if (op != 0x00 && op != 0x4C)
		return;
	/* Any program ending (Pterm0/Pterm): drop the STE-only screen
	 * extras the HDMI copy honours - base low byte, line width, fine
	 * scroll. A demo that used them and exits leaves them set, and TOS
	 * (which thinks it is on an ST) never writes them back: the real ST
	 * shifter ignores them, the HDMI copy drew the desktop shifted
	 * (field: Bad Apple's exit, medium-res desktop with the two planes
	 * 16 px apart on HDMI, ST monitor fine). */
	pistorm_ste_extras_reset();
	if (!g_rez_owner)
		return;
	if (pistorm_cur_basepage() != g_rez_owner)
		return;
	g_rez_owner = 0;
	pistorm_fvdi_linea_restore();
	pistorm_fvdi_set_st_yield(0);
}

static void pistorm_xbios_trace(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("PISTORM_XBIOS_TRACE");
		on = (e && *e == '1');
	}
	uaecptr sp = m68k_areg(regs, 7);
	if (get_word(sp) == 5 && (uae_s16)get_word(sp + 10) != -1) {
		uae_s16 rez = (uae_s16)get_word(sp + 10);
		uae_u32 phys = get_long(sp + 6);
		g_rez_owner = pistorm_cur_basepage();   /* see pistorm_gemdos_hook */
		/* an ST rez with its own screen: an ST program, not GEM */
		if (g_rez_owner && rez >= 0 && rez <= 2 && phys != 0xFFFFFFFFu && phys != 0)
			pistorm_fvdi_set_st_yield(1);
	}
	uae_u16 op = get_word(sp);
	if (!on)
		return;
	if (op == 5)
		fprintf(stderr, "[XBIOS] Setscreen(log $%08X, phys $%08X, rez %d, mode $%04X) from pc $%08X%s\n",
				(unsigned)get_long(sp + 2), (unsigned)get_long(sp + 6),
				(int)(uae_s16)get_word(sp + 10), (unsigned)get_word(sp + 12),
				(unsigned)m68k_getpc(), regs.s ? " (super)" : "");
	else if (op == 88)
		fprintf(stderr, "[XBIOS] VsetMode($%04X) from pc $%08X\n",
				(unsigned)get_word(sp + 2), (unsigned)m68k_getpc());
}

static void ExceptionX(int nr, uaecptr address, uaecptr oldpc)
{
	uaecptr pc = m68k_getpc();
	if (nr == 46)
		pistorm_xbios_trace();
	else if (nr == 33)
		pistorm_gemdos_hook();
	regs.exception = nr;
	regs.loop_mode = 0;

#ifdef DEBUGGER
	if (debug_dma)
	{
		record_dma_event_data(DMA_EVENT_CPUINS, 0x20000);
	}
#endif
	if (cpu_tracer)
	{
		cputrace.state = nr;
	}
	if (!regs.s)
	{
		regs.instruction_pc_user_exception = pc;
	}
	if (oldpc != 0xffffffff)
	{
		regs.instruction_pc = oldpc;
	}
#ifdef DEBUGGER
	debug_exception(nr);
#endif
	m68k_resumestopped();

#ifdef CPUEMU_13
	if (currprefs.cpu_cycle_exact && currprefs.cpu_model <= 68010)
		Exception_ce000(nr);
	else
#endif
	{
		if (currprefs.cpu_model == 68060)
		{
			regs.buscr &= 0xa0000000;
			regs.buscr |= regs.buscr >> 1;
		}
		if (currprefs.mmu_model)
		{
			if (currprefs.cpu_model == 68030)
				Exception_mmu030(nr, m68k_getpc());
			else
				Exception_mmu(nr, m68k_getpc());
		}
		else
		{
			Exception_normal(nr);
		}
	}
	regs.exception = 0;
	if (cpu_tracer)
	{
		cputrace.state = 0;
	}
}

void REGPARAM2 Exception_cpu_oldpc(int nr, uaecptr oldpc)
{
	bool t0 = currprefs.cpu_model >= 68020 && regs.t0 && !regs.t1;
	ExceptionX(nr, 0xffffffff, oldpc);
	// Check T0 trace
	// RTE format error ignores T0 trace
	if (nr != 14)
	{
		if (currprefs.cpu_model >= 68040 && internalexception(nr))
		{
			t0 = false;
		}
		if (t0)
		{
			activate_trace();
		}
	}
}
void REGPARAM2 Exception_cpu(int nr)
{
	Exception_cpu_oldpc(nr, 0xffffffff);
}

/* Ring of the LAST 64 exceptions (diag mode): caps and scrollback can
 * hide the first bad exception of a cascade; the ring, dumped at
 * cpu_halt, cannot. Fault-class entries (vec 2/3/4/11) additionally
 * carry 10 code bytes host-read at pc and the full register file, so
 * patient zero of a cascade can be disassembled from the dump alone. */
extern "C" int pistorm_pc_executable(unsigned int pc);
struct pistorm_exc_ring_e {
	uae_u16 vec, sr;
	uae_u32 pc, sp, fault, target;
	uae_u16 code[5];        /* words at pc (0 = pc unmapped)  */
	uae_u16 pre[6];         /* the 12 bytes BEFORE pc         */
	uae_u16 effvec;         /* interrupt: vector actually used
	                         * after IACK substitution (0 = n/a) */
	uae_u32 efftarget;      /* ...and where it dispatches      */
	uae_u8  has_regs;
	uae_u32 dreg[8], areg[8];
};
static pistorm_exc_ring_e pistorm_exc_ring[64];
static unsigned pistorm_exc_ring_i;

/* Memory snapshot taken THE MOMENT the ring freezes, i.e. at the first
 * sign of a cascade - not at halt. This distinction matters: a runaway
 * smears exception frames over everything, so by the time the machine
 * halts, whatever the guest was pointing at has been destroyed. Dumping
 * a GEMDOS argument at halt showed only the cascade's own debris.
 * PISTORM_DUMP_ADDR=addr[,addr...] selects up to 4 regions. */
#define SNAP_N     4
#define SNAP_BYTES 64
static struct { uae_u32 addr; uae_u8 data[SNAP_BYTES]; int valid; }
	pistorm_snap[SNAP_N];
/* Re-captured at the START OF EVERY fault run, overwriting the previous.
 * A one-shot capture is wrong: the first bus error of a session is
 * typically TOS's own memory probe during boot, so the snapshot showed
 * cleared RAM from long before the guest of interest had even loaded.
 * Recording is confined to `!frozen`, so the last capture to survive is
 * the one taken as the fatal cascade began - which is what we want. */
static void pistorm_snap_capture(void)
{
	const char *spec = getenv("PISTORM_DUMP_ADDR");
	if (!spec || !natmem_offset)
		return;
	for (int i = 0; i < SNAP_N; i++)
		pistorm_snap[i].valid = 0;
	for (int i = 0; i < SNAP_N && spec && *spec; i++) {
		char *end = NULL;
		unsigned long a = strtoul(spec, &end, 0);
		if (end == spec)
			break;
		/* Full 32-bit addresses: TT-RAM lives at $01000000+ and a guest
		 * with a relocated VBR keeps its vector table there. The old
		 * 24-bit mask silently dumped ST-RAM at the truncated address -
		 * a page of zeros presented as the guest's vector table. Guard
		 * against the natmem ceiling instead of masking. */
		uae_u32 base = (uae_u32)(a & 0xFFFFFFF0u);
		pistorm_snap[i].addr = base;
		for (int b = 0; b < SNAP_BYTES; b++) {
			uae_u32 at = base + (uae_u32)b;
			pistorm_snap[i].data[b] =
				(at < 0x09000000u) ? natmem_offset[at] : 0xEE;
		}
		pistorm_snap[i].valid = 1;
		spec = (*end == ',') ? end + 1 : end;
	}
}

static void pistorm_snap_print(void)
{
	for (int i = 0; i < SNAP_N; i++) {
		if (!pistorm_snap[i].valid)
			continue;
		fprintf(stderr, "[SNAP] @%06X captured at first fault "
				"(pre-cascade):\n", pistorm_snap[i].addr);
		for (int row = 0; row < SNAP_BYTES / 16; row++) {
			fprintf(stderr, "[SNAP]   %06X:",
					pistorm_snap[i].addr + row * 16);
			for (int b = 0; b < 16; b++)
				fprintf(stderr, "%s%02X", (b & 1) ? "" : " ",
						pistorm_snap[i].data[row * 16 + b]);
			fprintf(stderr, "  ");
			for (int b = 0; b < 16; b++) {
				uae_u8 c = pistorm_snap[i].data[row * 16 + b];
				fputc((c >= 0x20 && c < 0x7F) ? c : '.', stderr);
			}
			fprintf(stderr, "\n");
		}
	}
}

/* Guest state at a RESET instruction (called from cpu_pulse_reset).
 *
 * RESET pulses the peripheral reset line for 124 clocks; the CPU, its
 * registers and RAM are untouched and execution continues at the next
 * instruction. Software that switches worlds uses it that way - Spectre
 * GCR issues one on its way into Macintosh mode - so this is the last
 * known-good instant before that switch. Worth logging unconditionally:
 * a RESET is rare in normal operation, and every crash dump we had until
 * now showed only the aftermath. */
/* Current guest PC for IO-side diagnostics (pistorm_natmem.cpp cannot
 * reach the regs machinery directly). WHO reads a hardware register is
 * often the entire question - e.g. distinguishing TOS's boot-time
 * monitor-detect read from its once-per-VBL monitor-swap poll. */
extern "C" uae_u32 pistorm_guest_pc(void)
{
	return m68k_getpc();
}

/* Twelve longs from a guest stack, off the host mirror (cannot fault). */
static void pistorm_dump_stack_longs(const char *tag, uae_u32 sp)
{
	extern uae_u8 *natmem_offset;
	extern uint32_t tt_ram_size;
	const uae_u32 top = 0x01000000u + tt_ram_size - 0x40u;
	if (!natmem_offset || sp < 0x400u || sp >= top || (sp & 1u) ||
	    (sp >= 0x00E00000u && sp < 0x01000000u))
		return;
	fprintf(stderr, "[RESET]   %s %08X:", tag, sp);
	for (int i = 0; i < 12; i++) {
		const uae_u8 *q = natmem_offset + sp + i * 4;
		fprintf(stderr, " %02X%02X%02X%02X", q[0], q[1], q[2], q[3]);
	}
	fprintf(stderr, "\n");
}

/* PISTORM_CPU_DIAG=1: where the CPU was when the emulator is stopped
 * (Ctrl-C / restart / shutdown) - for a guest that hangs without an
 * exception, which leaves nothing else in the log. Called from
 * emulator.c's orderly_teardown after the CPU thread has been told to
 * stop. */
static void pistorm_mfp_exit_dump(void);
extern "C" void pistorm_exit_state_dump(void)
{
	if (!pistorm_cpu_diag())
		return;
	fprintf(stderr, "[EXIT] pc=%08X sr=%04X (%s) usp=%08X isp=%08X stopped=%d\n",
		m68k_getpc(), regs.sr, regs.s ? "SUP" : "usr", regs.usp, regs.isp,
		regs.stopped);
	fprintf(stderr, "[EXIT]   D:");
	for (int i = 0; i < 8; i++)
		fprintf(stderr, " %08X", m68k_dreg(regs, i));
	fprintf(stderr, "\n[EXIT]   A:");
	for (int i = 0; i < 8; i++)
		fprintf(stderr, " %08X", m68k_areg(regs, i));
	fprintf(stderr, "\n");
	pistorm_dump_stack_longs("ssp", regs.s ? m68k_areg(regs, 7) : regs.isp);
	fprintf(stderr, "[EXIT]   cacr=%08X vbr=%08X\n", (unsigned)regs.cacr, (unsigned)regs.vbr);
	/* a program hung in user mode: its stack (return addresses) and the
	 * code round the PC, to find the routine in the program's own file */
	{
		extern uint32_t tt_ram_size;
		const uae_u32 top = 0x01000000u + tt_ram_size;
		uae_u32 u = regs.s ? regs.usp : m68k_areg(regs, 7), pc = m68k_getpc();
		if (natmem_offset && u >= 0x400u && u + 256u * 4u < top && !(u & 1u) &&
		    !(u >= 0x00E00000u && u < 0x01000000u)) {
			fprintf(stderr, "[EXIT]   usp stack %08X:", u);
			for (int i = 0; i < 256; i++) {
				const uae_u8 *q = natmem_offset + u + i * 4;
				fprintf(stderr, "%s%02X%02X%02X%02X", (i & 7) ? " " : "\n[EXIT]   ",
					q[0], q[1], q[2], q[3]);
			}
			fprintf(stderr, "\n");
		}
		if (natmem_offset && pc >= 0x400u + 128u && pc + 128u < top &&
		    !(pc >= 0x00E00000u && pc < 0x01000000u)) {
			fprintf(stderr, "[EXIT]   code %08X:", pc - 128u);
			for (int i = 0; i < 256; i++)
				fprintf(stderr, "%s%02X", (i & 31) ? "" : "\n[EXIT]   ",
					natmem_offset[pc - 128u + i]);
			fprintf(stderr, "\n");
		}
	}
	/* PISTORM_EXIT_RAMDUMP=<file>: ST-RAM ($000000-$3FFFFF) as the guest
	 * left it, to disassemble a hang the PC alone cannot explain */
	{
		const char *fn = getenv("PISTORM_EXIT_RAMDUMP");
		if (fn && *fn && natmem_offset) {
			FILE *f = fopen(fn, "wb");
			size_t n = f ? fwrite(natmem_offset, 1, 0x400000u, f) : 0;
			if (f) fclose(f);
			fprintf(stderr, "[EXIT]   ST-RAM $000000-$3FFFFF -> %s%s\n", fn,
				n == 0x400000u ? "" : " - FAILED");
		}
	}
	void pistorm_exc_ring_dump(void);
	pistorm_mfp_exit_dump();
	pistorm_exc_ring_dump();
#if CPU_PC_RING
	fprintf(stderr, "[PCRING] last 256 pcs:opcode executed, oldest first:");
	for (unsigned k = 0; k < 256; k++)
		fprintf(stderr, "%s%08X:%04X", (k & 7) ? " " : "\n[PCRING] ",
			pistorm_pc_ring[(pistorm_pc_ring_i + k) & 255],
			pistorm_op_ring[(pistorm_pc_ring_i + k) & 255]);
	fprintf(stderr, "\n");
#endif
	fflush(stderr);
}

/* Always on: a RESET is rare, and TOS issues one first thing after a
 * restart - so on a silent reboot this is the only record of who jumped
 * into the ROM. The stacks are still the jumper's at that point (TOS has
 * not moved them yet), so their return addresses name the caller. */
extern "C" void pistorm_ste_extras_reset(void);
extern "C" void pistorm_reset_state_dump(void)
{
	/* TOS's own RESET at startup: a warm boot (Ctrl+Alt+Del, a demo that
	 * leaves through the reset vector) must not carry STE line width /
	 * fine scroll into the new session's HDMI copy. A base write no
	 * longer clears them (STE-correct), and TOS here believes it is on
	 * an ST, so it never writes them itself. */
	pistorm_ste_extras_reset();
	fprintf(stderr, "[RESET] RESET instruction at pc=%08X sr=%04X (%s) "
			"usp=%08X isp=%08X\n",
			m68k_getpc(), regs.sr, regs.s ? "SUP" : "usr",
			regs.usp, regs.isp);
	fprintf(stderr, "[RESET]   D:");
	for (int i = 0; i < 8; i++)
		fprintf(stderr, " %08X", m68k_dreg(regs, i));
	fprintf(stderr, "\n[RESET]   A:");
	for (int i = 0; i < 8; i++)
		fprintf(stderr, " %08X", m68k_areg(regs, i));
	fprintf(stderr, "\n");
	pistorm_dump_stack_longs("ssp", regs.s ? m68k_areg(regs, 7) : regs.isp);
	pistorm_dump_stack_longs("usp", regs.s ? regs.usp : m68k_areg(regs, 7));
	if (pistorm_cpu_diag()) {
		void pistorm_exc_ring_dump(void);
		pistorm_exc_ring_dump();     /* the last 64 exceptions and traps */
	}
#if CPU_PC_RING
	if (pistorm_cpu_diag()) {
		/* the last 256 instruction PCs, oldest first (interpreter loops
		 * only) - the transition out of RAM into the ROM is the jump */
		fprintf(stderr, "[PCRING] last 256 pcs, oldest first:");
		for (unsigned k = 0; k < 256; k++)
			fprintf(stderr, "%s%08X", (k & 7) ? " " : "\n[PCRING] ",
				pistorm_pc_ring[(pistorm_pc_ring_i + k) & 255]);
		fprintf(stderr, "\n"); pistorm_pc_ring_frozen = 0;   /* dumped: thaw */
	}
#endif
	fflush(stderr);
}

/* k = 0..255, oldest first - for the crash dump in pistorm_natmem.cpp */
extern "C" unsigned pistorm_pc_ring_get(unsigned k)
{
	return pistorm_pc_ring[(pistorm_pc_ring_i + k) & 255];
}

/* The last level-6 interrupts and what became of each IACK: what the bus
 * gave (FFFE = the cycle failed), the vector delivered, and the path the
 * repair logic in do_interrupt() took. For a freeze with the MFP's
 * interrupts gone (Timer C, the keyboard ACIA): the exit dump shows them
 * with the MFP's own registers. Paths: R real vector, F failed - retry,
 * S ISR fast (BCM2837), C candidate, I ISR recovered, L live (kept
 * latched), D stale (dropped), B bad vector - ISR delivered, b bad vector -
 * retry, H hub/other */
struct pistorm_l6_e { uint64_t t; uae_u32 pc; uae_u16 raw, vec; char path; uae_u8 taken, sr; };
#define L6RING_N 256u
static pistorm_l6_e pistorm_l6ring[L6RING_N];
static unsigned pistorm_l6ring_i;
static uint32_t pistorm_l6_paths[128];
static void pistorm_l6_rec(uae_u16 raw, char path, int taken)
{
	extern uae_u16 pistorm_iack_vector;
	pistorm_l6_e *e = &pistorm_l6ring[pistorm_l6ring_i++ & (L6RING_N - 1)];
	uint64_t t;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
	e->t = t;
	e->pc = m68k_getpc();
	e->raw = raw;
	e->vec = (uae_u16)(pistorm_iack_vector & 0xFFFFu);
	e->path = path;
	e->taken = (uae_u8)taken;
	e->sr = (uae_u8)(regs.sr >> 8);
	pistorm_l6_paths[(unsigned char)path & 127]++;
}

extern "C" uint8_t ps_read_8_quiet(uint32_t addr, uint8_t fc_value, uint8_t *berr_out);
static void pistorm_mfp_exit_dump(void)
{
#ifdef PISTORM_ATARI
	static const struct { uae_u32 a; const char *n; } r[] = {
		{ 0xFFFA01u, "gpip" }, { 0xFFFA03u, "aer" }, { 0xFFFA05u, "ddr" },
		{ 0xFFFA07u, "iera" }, { 0xFFFA09u, "ierb" }, { 0xFFFA0Bu, "ipra" },
		{ 0xFFFA0Du, "iprb" }, { 0xFFFA0Fu, "isra" }, { 0xFFFA11u, "isrb" },
		{ 0xFFFA13u, "imra" }, { 0xFFFA15u, "imrb" }, { 0xFFFA17u, "vr" },
		{ 0xFFFA19u, "tacr" }, { 0xFFFA1Bu, "tbcr" }, { 0xFFFA1Du, "tcdcr" },
		{ 0xFFFC00u, "kbd-acia-ctl" },
	};
	fprintf(stderr, "[EXIT-MFP] registers (FC5; '!' = bus error):");
	for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++) {
		uint8_t be = 0;
		const uint8_t v = ps_read_8_quiet(r[i].a, 5, &be);
		fprintf(stderr, " %s=%02X%s", r[i].n, v, be ? "!" : "");
	}
	fprintf(stderr, "\n[EXIT-MFP] g_irq=%u g_irq_mask=%u intmask=%u live-ipl=%u\n",
		(unsigned)g_irq, (unsigned)g_irq_mask, (unsigned)regs.intmask,
		(unsigned)atari_live_ipl_level());
	{
		extern volatile uint32_t pistorm_mfp_iack_counts[16];
		fprintf(stderr, "[EXIT-MFP] vectors delivered $40-$4F:");
		for (int i = 0; i < 16; i++)
			fprintf(stderr, " %u", (unsigned)pistorm_mfp_iack_counts[i]);
		fprintf(stderr, "\n[EXIT-MFP] level-6 paths, whole run:");
		for (int i = 0; i < 128; i++)
			if (pistorm_l6_paths[i])
				fprintf(stderr, " %c=%u", i, (unsigned)pistorm_l6_paths[i]);
		fprintf(stderr, "\n");
	}
	const unsigned n = pistorm_l6ring_i < L6RING_N ? pistorm_l6ring_i : L6RING_N;
	if (n) {
		uint64_t hz;
		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
		const pistorm_l6_e *last = &pistorm_l6ring[(pistorm_l6ring_i - 1) & (L6RING_N - 1)];
		uint64_t now;
		__asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
		fprintf(stderr, "[EXIT-L6] last %u level-6 interrupts, oldest first; the last was %.0f ms "
		        "before this dump. t_ms (to the last) path raw->vec taken sr pc\n", n,
		        hz ? (double)(now - last->t) * 1e3 / (double)hz : 0.0);
		for (unsigned k = 0; k < n; k++) {
			const pistorm_l6_e *e = &pistorm_l6ring[(pistorm_l6ring_i - n + k) & (L6RING_N - 1)];
			fprintf(stderr, "[EXIT-L6] %9.3f %c %04X->%04X %u %02X %08X\n",
				hz ? -(double)(last->t - e->t) * 1e3 / (double)hz : 0.0,
				e->path, e->raw, e->vec, e->taken, e->sr, e->pc);
		}
	}
#endif
}

void pistorm_exc_ring_dump(void)
{
	if (!pistorm_exc_ring_i)
		return;
	fprintf(stderr, "[EXCRING] last %u exceptions, oldest first:\n",
			pistorm_exc_ring_i < 64 ? pistorm_exc_ring_i : 64);
	unsigned n = pistorm_exc_ring_i < 64 ? pistorm_exc_ring_i : 64;
	for (unsigned k = 0; k < n; k++) {
		pistorm_exc_ring_e *e =
			&pistorm_exc_ring[(pistorm_exc_ring_i - n + k) & 63];
		fprintf(stderr, "[EXCRING] vec=%2u pc=%08X sp=%08X sr=%04X fault=%08X vect->%08X",
				e->vec, e->pc, e->sp, e->sr, e->fault, e->target);
		if (e->effvec)
			fprintf(stderr, "  EFF=%02X->%08X", e->effvec, e->efftarget);
		fprintf(stderr, "\n");
		if (e->has_regs) {
			fprintf(stderr, "[EXCRING]   pre-pc : %04X %04X %04X %04X %04X %04X\n",
					e->pre[0], e->pre[1], e->pre[2], e->pre[3], e->pre[4], e->pre[5]);
			fprintf(stderr, "[EXCRING]   code@pc: %04X %04X %04X %04X %04X\n",
					e->code[0], e->code[1], e->code[2], e->code[3], e->code[4]);
			fprintf(stderr, "[EXCRING]   D 0-7: %08X %08X %08X %08X %08X %08X %08X %08X\n",
					e->dreg[0], e->dreg[1], e->dreg[2], e->dreg[3],
					e->dreg[4], e->dreg[5], e->dreg[6], e->dreg[7]);
			fprintf(stderr, "[EXCRING]   A 0-7: %08X %08X %08X %08X %08X %08X %08X %08X\n",
					e->areg[0], e->areg[1], e->areg[2], e->areg[3],
					e->areg[4], e->areg[5], e->areg[6], e->areg[7]);
		}
	}
	pistorm_snap_print();
}

/* An illegal / Line F exception names a PC that is running something
 * that is not code (Line A is not one: TOS and GEM applications call the
 * Line A graphics routines that way, so vector 10 is normal traffic). Say what is there - 32 bytes either side and
 * the top of the stack, read from the host mirror so it cannot fault -
 * the first 8 times, without PISTORM_CPU_DIAG: a TOS/MiNT panic shows
 * the registers only, and by then the evidence is gone. */
/* PISTORM_CPU_DIAG=1, the FIRST address error outside the ROM: everything
 * needed to tell a guest bug from an emulator one, in one go, as it
 * happens (Turrican II, 17 Nov 2026: printed at the emulator's stop, the
 * exception ring had rolled past the fault).
 *   - the exception ring NOW (the interrupts leading in, with registers)
 *   - the code around the PC (128 bytes) and every RAM handler the
 *     interrupt vectors point at (autovectors $64-$7C, MFP $100-$13C,
 *     96 bytes each) - to disassemble
 *   - the last video-counter reads and what the guest was given
 *     (pistorm_natmem.cpp: back-dated reads), and the governor's beam
 *     counters (cpu/events.cpp) */
void pistorm_exc_ring_dump(void);
extern "C" void pistorm_vcr_dump(void);                 /* pistorm_natmem.cpp */
extern "C" void pistorm_gov_beam_dump(void);            /* cpu/events.cpp */
static void pistorm_crash_capture(void)
{
	extern uae_u8 *natmem_offset;
	const uaecptr pc = regs.instruction_pc ? regs.instruction_pc : m68k_getpc();
	fprintf(stderr, "[CRASH] ===== first address error outside the ROM: pc %08X sr %04X "
		"usp %08X ssp %08X =====\n", (unsigned)pc, (unsigned)regs.sr,
		(unsigned)(regs.s ? regs.usp : m68k_areg(regs, 7)),
		(unsigned)(regs.s ? m68k_areg(regs, 7) : regs.isp));
	pistorm_exc_ring_dump();
	auto mem = [&](const char *what, uae_u32 a, uae_u32 n) {
		a &= 0x00FFFFFEu;
		if (a < 0x400u || a + n >= 0x00400000u)
			return;
		fprintf(stderr, "[CRASH] %s %06X:", what, (unsigned)a);
		for (uae_u32 i = 0; i < n; i += 2) {
			if (i && !(i & 31))
				fprintf(stderr, "\n[CRASH] %s %06X:", what, (unsigned)(a + i));
			fprintf(stderr, " %02X%02X", natmem_offset[a + i], natmem_offset[a + i + 1]);
		}
		fprintf(stderr, "\n");
	};
	mem("code", pc - 64, 128);
	uae_u32 seen[40]; int ns = 0;
	for (uae_u32 v = 0x64; v <= 0x13C; v += 4) {
		if (v > 0x7C && v < 0x100)
			continue;
		const uae_u32 t = ((uae_u32)natmem_offset[v] << 24 | (uae_u32)natmem_offset[v + 1] << 16 |
		                   (uae_u32)natmem_offset[v + 2] << 8 | natmem_offset[v + 3]) & 0x00FFFFFFu;
		fprintf(stderr, "[CRASH] vector %03X -> %06X\n", (unsigned)v, (unsigned)t);
		bool dup = false;
		for (int i = 0; i < ns; i++) dup |= seen[i] == t;
		if (!dup && ns < 40 && t >= 0x400u && t < 0x00400000u) {
			seen[ns++] = t;
			char w[24]; snprintf(w, sizeof w, "handler@%03X", (unsigned)v);
			mem(w, t, 96);
		}
	}
	/* the code the last 256 pcs ran through, 64-byte blocks (RAM only) -
	 * enough to disassemble what led here, not only the crash site */
	{
		uae_u32 blk[32]; int nb = 0;
		for (unsigned k = 0; k < 256 && nb < 32; k++) {
			const uae_u32 a = pistorm_pc_ring[(pistorm_pc_ring_i + k) & 255] & 0x00FFFFC0u;
			if (a < 0x400u || a >= 0x00400000u)
				continue;
			bool dup = false;
			for (int i = 0; i < nb; i++) dup |= blk[i] == a;
			if (!dup)
				blk[nb++] = a;
		}
		for (int i = 0; i < nb; i++)
			mem("ring", blk[i], 64);
	}
	pistorm_irqtl_dump();
	pistorm_vcr_dump();
	pistorm_gov_beam_dump();
	fprintf(stderr, "[CRASH] ===== end =====\n");
	fflush(stderr);
}

extern "C" void falcon_trace_mark(const char *why);   /* falcon_hw.c */
static void pistorm_bad_opcode_dump(int nr)
{
	static int shown, shown3;
	extern uae_u8 *natmem_offset;
	/* address errors (3) count apart: the illegal-instruction probes
	 * every TOS boot makes must not use up the ones a crash needs */
	int *cnt = nr == 3 ? &shown3 : &shown;
	if (*cnt >= 8 || !natmem_offset)
		return;
	(*cnt)++;
	extern uint32_t tt_ram_size;
	const uae_u32 top = 0x01000000u + tt_ram_size - 0x40u;   /* mirrored */
	uaecptr pc = regs.instruction_pc ? regs.instruction_pc : m68k_getpc();
	uaecptr sp = m68k_areg(regs, 7);
	/* One line always, WITH the opcode word (regs.ir): TOS, MiNT and every
	 * HD driver probe the CPU type by executing movec / move sr and taking
	 * this exception on purpose, so the line is routine. The 30-line body
	 * (code, stack, registers, 256-entry PC ring) is for a genuine fault
	 * and only with PISTORM_CPU_DIAG=1 - 19 Oct 2026, it was drowning
	 * every boot log. */
	fprintf(stderr, "[CPU] %s %04X at %08X (sr %04X sp %08X)%s\n",
		nr == 4 ? "illegal instruction" : nr == 3 ? "address error" : "Line F",
		(unsigned)regs.opcode,
		(unsigned)pc, (unsigned)regs.sr, (unsigned)sp,
		pistorm_cpu_diag() ? ":" : "  (PISTORM_CPU_DIAG=1 for code/stack/registers/PC ring)");
	if (nr == 3)
		fprintf(stderr, "[CPU]   address error: %s %08X (instruction at %08X, opcode %04X)\n",
			last_writeaccess_for_exception_3 ? "write to" : "read of",
			(unsigned)last_fault_for_exception_3, (unsigned)last_addr_for_exception_3,
			(unsigned)last_op_for_exception_3);
	if (!pistorm_cpu_diag())
		return;
	{
		/* PISTORM_DSP_TRACE: hold the Falcon host-port trace as it was
		 * when the 68k went astray, and write it (no-op otherwise) */
		falcon_trace_mark(nr == 4 ? "68k illegal instruction" : nr == 3 ? "68k address error" : "68k Line F");
	}
	if (pc >= 0x20u && pc < top && !(pc >= 0x00E00000u && pc < 0x01000000u)) {
		uaecptr a0 = (pc - 0x20u) & ~1u;
		for (int row = 0; row < 4; row++) {
			fprintf(stderr, "[CPU]   %08X:", (unsigned)(a0 + row * 16));
			for (int b = 0; b < 16; b += 2)
				fprintf(stderr, " %02X%02X", natmem_offset[a0 + row * 16 + b],
					natmem_offset[a0 + row * 16 + b + 1]);
			fprintf(stderr, "%s\n", (pc >= a0 + row * 16 && pc < a0 + row * 16 + 16) ? "  <" : "");
		}
	}
	if (sp >= 0x400u && sp < top && !(sp >= 0x00E00000u && sp < 0x01000000u)) {
		fprintf(stderr, "[CPU]   stack:");
		for (int i = 0; i < 12; i++) {
			uae_u8 *p = natmem_offset + sp + i * 4;
			fprintf(stderr, " %02X%02X%02X%02X", p[0], p[1], p[2], p[3]);
		}
		fprintf(stderr, "\n");
	}
	fprintf(stderr, "[CPU]   D0-7:");
	for (int i = 0; i < 8; i++)
		fprintf(stderr, " %08X", (unsigned)m68k_dreg(regs, i));
	fprintf(stderr, "\n[CPU]   A0-7:");
	for (int i = 0; i < 8; i++)
		fprintf(stderr, " %08X", (unsigned)m68k_areg(regs, i));
	fprintf(stderr, "\n");
	if (pc == 0x30u)
		/* TOS maps the ROM's first longs at 0: BRA.S $30, so a jump to
		 * 0 (a NULL function pointer) ends at $30; the jump's return
		 * address, if it was a JSR, is the top of the stack */
		fprintf(stderr, "[CPU]   pc $30: the program jumped to address 0\n");
	{
		/* the running program: _sysbase -> OS header (ROM) -> p_run ->
		 * basepage. RAM is read from the host mirror, the ROM header
		 * through the memory banks */
#define PS_L(a) ((uae_u32)natmem_offset[(a)] << 24 | (uae_u32)natmem_offset[(a) + 1] << 16 | \
		 (uae_u32)natmem_offset[(a) + 2] << 8 | natmem_offset[(a) + 3])
		uae_u32 osh = PS_L(0x4F2u);
		uae_u32 prun = (osh >= 0x00E00000u && osh < 0x00F00000u) ? get_long(osh + 0x28) : 0;
		uae_u32 bp = (prun >= 0x400u && prun < top) ? PS_L(prun) : 0;
		if (bp >= 0x400u && bp < top - 0x20u)
			fprintf(stderr, "[CPU]   basepage %08X text %08X+%X data %08X+%X bss %08X+%X\n",
				(unsigned)bp, (unsigned)PS_L(bp + 8), (unsigned)PS_L(bp + 12),
				(unsigned)PS_L(bp + 16), (unsigned)PS_L(bp + 20),
				(unsigned)PS_L(bp + 24), (unsigned)PS_L(bp + 28));
#undef PS_L
	}
	{
		void pistorm_fpu_ring_dump(void);   /* cpu/fpp.cpp, PISTORM_FPU_RING=1 */
		pistorm_fpu_ring_dump();
	}
#if CPU_PC_RING
	/* the last 256 instruction PCs, oldest first. Filled by the
	 * interpreter loops only: with the JIT on, compiled blocks leave
	 * no entries, so run with the JIT off to see the path here */
	fprintf(stderr, "[CPU]   last 256 pcs, oldest first:");
	for (unsigned k = 0; k < 256; k++)
		fprintf(stderr, "%s%08X", (k & 7) ? " " : "\n[CPU]   ",
			pistorm_pc_ring[(pistorm_pc_ring_i + k) & 255]);
	fprintf(stderr, "\n"); pistorm_pc_ring_frozen = 0;   /* dumped: thaw */
#endif
}

extern "C" int pistorm_tl_enabled(void);       /* emulator.c */
extern "C" void pistorm_tl_cpu(uint8_t k, uint8_t a, uint8_t b, uint8_t c, uint32_t d);
#include "platforms/atari/video/shifter_mirror.h"

void REGPARAM2 Exception(int nr)
{
	/* level-4 autovector taken: emulator.c ipl_task, VBL PRE-EMPTED */
	if (nr == 28) {
		pistorm_vbl_taken++;
		shm_cpu_vbl_taken();       /* exact HDMI mirror: screen latched */
	}
	/* PISTORM_IPL_TIMELINE (emulator.c): every interrupt taken, with the
	 * vector the IACK produced and the SR mask it was taken at */
	if (nr >= 24 && nr <= 31 && pistorm_tl_enabled())
	{
		extern uae_u16 pistorm_iack_vector;
		/* the IACK result for every level: the vector, FE failed, FF none */
		pistorm_tl_cpu('X', (uint8_t)nr,
		               (uint8_t)(pistorm_iack_vector & 0xFFu),
		               (uint8_t)regs.intmask, m68k_getpc() & 0x00FFFFFFu);
	}
	/* illegal instruction only: Line F (vector 11) is routine - TOS 1.x
	 * makes its internal calls through it, and Spectre/FPU emulators
	 * trap through it constantly - so dumping it buried the console */
	if (nr == 4)
		pistorm_bad_opcode_dump(nr);
	/* an address error outside the ROM: a program crashing (TOS draws
	 * three bombs). Turrican II, 17 Nov 2026: one at $2432C in the game's
	 * main loop, now and then - the exception ring had rolled past it by
	 * the time it was printed, so dump it as it happens */
	else if (nr == 3) {
		uaecptr apc = regs.instruction_pc ? regs.instruction_pc : m68k_getpc();
		if (!(apc >= 0x00E00000u && apc < 0x01000000u)) {
			static int full;
			pistorm_bad_opcode_dump(nr);
			if (!full++ && pistorm_cpu_diag())
				pistorm_crash_capture();
		}
	}
#if CPU_EXCEPTION_TRACE
	extern volatile uint8_t g_buserr;
	extern volatile uint32_t g_buserr_addr; /* your ps_protocol fault address */

	if (pistorm_cpu_diag() && nr >= 0 && nr < 256)
	{
		/* FREEZE the ring once a fault cascade is under way: a cascade
		 * runs thousands of laps and flushes the interesting part (the
		 * transition from healthy execution) straight out of a rolling
		 * ring. 48 consecutive fault-class exceptions with the same
		 * fault address = cascade; stop recording, keeping ~16 healthy
		 * entries plus the first cascade rounds. */
		static unsigned same_fault_run;
		static uae_u32 last_fault;
		static bool frozen;
		if (!frozen)
		{
			pistorm_exc_ring_e *e = &pistorm_exc_ring[pistorm_exc_ring_i++ & 63];
			e->vec = (uae_u16)nr;
			e->sr = regs.sr;
			/* instruction_pc, NOT m68k_getpc(): getpc derives from
			 * pc + (pc_p - pc_oldp), which is stale mid-cascade - it
			 * reported $20B2 while the CPU was demonstrably executing
			 * at $0109A64E (pc_p agreed). The code/pre-pc captures key
			 * off this, so they were sampling the wrong memory too. */
			e->pc = regs.instruction_pc ? regs.instruction_pc : m68k_getpc();
			e->sp = m68k_areg(regs, 7);
			e->fault = g_buserr_addr;
			{
				/* the address this exception will dispatch to, read
				 * host-side from the mirror (cannot fault) */
				/* FULL 32-bit vbr arithmetic. A guest with the VBR moved
				 * into TT-RAM ($0109B800) had this masked to 24 bits, so
				 * every vect-> shown came from the wrong address. */
				uae_u32 va = (regs.vbr + 4u * (uae_u32)nr) & 0xFFFFFFFCu;
				uae_u8 *nm = natmem_offset;
				e->target = (va + 3 < 0x09000000u)
				    ? (((uae_u32)nm[va] << 24) | ((uae_u32)nm[va+1] << 16) |
				       ((uae_u32)nm[va+2] << 8) | nm[va+3])
				    : 0xEEEEEEEEu;

				/* For interrupts, the AUTOVECTOR label above is not what
				 * dispatches: effective_interrupt_vector() substitutes
				 * the bus IACK vector (MFP 0x40-0x4F) when valid. Record
				 * the substituted vector and ITS target too - the ring
				 * otherwise cannot distinguish "MFP vectored through
				 * $45" from "genuine autovector fallback", and that
				 * distinction IS the question when a guest's autovector
				 * slot and its MFP slots point at different worlds. */
				e->effvec = 0;
				e->efftarget = 0;
				if (nr >= 25 && nr <= 31) {
					extern uae_u16 pistorm_iack_vector;
					int bus_vec = pistorm_iack_vector & 0xFF;
					if (pistorm_iack_vector != 0xFFFE &&
					    pistorm_iack_vector != 0xFFFF &&
					    bus_vec >= 0x40 && bus_vec <= 0x4F) {
						uae_u32 ea = (regs.vbr + 4u * (uae_u32)bus_vec)
						             & 0xFFFFFFFCu;
						e->effvec = (uae_u16)bus_vec;
						e->efftarget = (ea + 3 < 0x09000000u)
						    ? (((uae_u32)nm[ea] << 24) |
						       ((uae_u32)nm[ea+1] << 16) |
						       ((uae_u32)nm[ea+2] << 8) | nm[ea+3])
						    : 0xEEEEEEEEu;
					}
				}
			}

			/* Capture registers+code for anything that might be a fault.
			 * Vector 11 (line-F) is included because an F-line at a wild
			 * PC is a real symptom - but see the freeze rule below: it
			 * must NOT be treated as cascade evidence, because software
			 * that dispatches through line-F legitimately (Spectre's Mac
			 * trap handler fires thousands of them) would otherwise
			 * freeze the ring during normal operation and we would never
			 * see the actual crash. */
			bool faultclass = (nr == 2 || nr == 3 || nr == 4 || nr == 11);

			/* fault-class: capture the instruction and register file so
			 * the first bad lap is self-explanatory in the dump */
			/* registers for EVERY entry (interrupts too): a crash that a
			 * handler set up shows as a register changed between two
			 * interrupt entries; code words only for fault-class */
			e->has_regs = 1;
			for (int r = 0; r < 8; r++) {
				e->dreg[r] = m68k_dreg(regs, r);
				e->areg[r] = m68k_areg(regs, r);
			}
			memset(e->code, 0, sizeof e->code);
			memset(e->pre, 0, sizeof e->pre);
			if (faultclass) {
				/* full 32-bit pc (TT-RAM code!); only strip the odd bit.
				 * 24-bit map: pistorm_pc_executable() judges the PC with
				 * bits 24-31 masked, so READ it masked too - the mirror is
				 * only 272 MB, and a tagged PC ($353AF992, Bad Apple 15 Oct)
				 * read unmasked faulted the HOST: SIGSEGV in Exception(). */
				extern int pistorm_addr24;
				uae_u32 cpc = e->pc & (pistorm_addr24 ? 0x00FFFFFEu
				                                      : 0xFFFFFFFEu);
				if (pistorm_pc_executable(cpc)) {
					uae_u8 *nm = natmem_offset;
					for (int w = 0; w < 5; w++)
						e->code[w] = ((uae_u16)nm[cpc + 2*w] << 8) | nm[cpc + 2*w + 1];
					/* ...and the 6 words BEFORE it. On a 68000 group-0
					 * frame the reported PC is approximate and sits past
					 * the offending instruction, so the store that
					 * actually faulted - and whatever loaded the address
					 * register it went through - is behind us, not at pc. */
					for (int w = 0; w < 6; w++) {
						uae_u32 a = (cpc - 12 + 2 * (uae_u32)w) &
						            (pistorm_addr24 ? 0x00FFFFFFu : 0xFFFFFFFFu);
						e->pre[w] = pistorm_pc_executable(a)
						            ? (uae_u16)(((uae_u16)nm[a] << 8) | nm[a + 1])
						            : 0;
					}
				}
				for (int r = 0; r < 8; r++) {
					e->dreg[r] = m68k_dreg(regs, r);
					e->areg[r] = m68k_areg(regs, r);
				}

				/* One-shot: dump the ring the FIRST time a fault arrives
				 * with a wild PC (above all mapped guest memory - ST-RAM/
				 * ROM/IO < 0x01000000, TT-RAM < 0x09000000). Field case:
				 * Petra/Paula corruption crashes jump to a different wild
				 * address each run (43F00014, 5DB00118, 5DEA0000) at a
				 * rez switch; the run never halts, so the halt-time dump
				 * never fires and the launch instruction was never seen.
				 * The ring at this moment holds the JSR/RTS/vector that
				 * went wild plus the code stream leading to it. */
				if (faultclass && e->pc >= 0x09000000u && pistorm_cpu_diag()) {
					static int wild_dumped;
					if (!wild_dumped) {
						wild_dumped = 1;
						fprintf(stderr, "[WILDPC] first fault with pc=%08X "
								"(vec=%d) - ring follows\n", e->pc, nr);
						pistorm_exc_ring_dump();
					}
				}
			}

			/* Cascade detection. Two conditions beyond "same fault twice",
			 * both learned the hard way:
			 *
			 *   - vector 11 does NOT count. Spectre dispatches the Mac
			 *     Toolbox through line-F, so a healthy machine emits
			 *     thousands of them; counting those froze the ring during
			 *     normal execution and the run that mattered captured
			 *     nothing but working trap dispatch.
			 *   - a fault address of 0 does NOT count. g_buserr_addr is
			 *     sticky, so exceptions that are not bus faults at all
			 *     leave it at whatever it was - usually 0 - which made
			 *     any repeated exception look like a cascade. */
			/* GEMDOS call trace, PISTORM_GEMDOS_DEBUG=1: name the calls
			 * that matter for file access, with their string arguments
			 * read host-side from the mirror. Exists because a guest
			 * (Spectre) was observed retrying a failing Pexec until it
			 * destroyed itself, and nothing in the wreckage says WHAT
			 * file it wanted - this does. At trap entry the frame is
			 * already pushed, so the caller's args start at sp+6 for a
			 * supervisor caller, or at the USP for a user caller. */
			if (nr == 33 && pst_dbg_gemdos)
			{
				static int logged;
				if (logged < 200) {
					uae_u8 *nm = natmem_offset;
					uae_u32 args = (regs.sr & 0x2000)
					               ? (m68k_areg(regs, 7) + 6) & 0x00FFFFFF
					               : regs.usp & 0x00FFFFFF;
					uae_u16 fn = ((uae_u16)nm[args] << 8) | nm[args + 1];
					char what[128] = "";
					if (fn == 0x4B || fn == 0x3D || fn == 0x4E || fn == 0x3B) {
						/* Pexec(mode.w,name.l..) / Fopen(name.l,mode.w)
						 * / Fsfirst(name.l,attr.w) / Dsetpath(name.l) */
						uae_u32 strp = (fn == 0x4B)
						    ? (((uae_u32)nm[args+4]<<24)|((uae_u32)nm[args+5]<<16)|
						       ((uae_u32)nm[args+6]<<8)|nm[args+7])
						    : (((uae_u32)nm[args+2]<<24)|((uae_u32)nm[args+3]<<16)|
						       ((uae_u32)nm[args+4]<<8)|nm[args+5]);
						strp &= 0x00FFFFFF;
						int i;
						for (i = 0; i < 63; i++) {
							uae_u8 c = nm[(strp + i) & 0x00FFFFFF];
							if (c < 0x20 || c > 0x7E) break;
							what[i] = (char)c;
						}
						what[i] = 0;
					}
					logged++;
					fprintf(stderr, "[GEMDOS] fn=$%02X%s%s%s%s pc=%08X sp=%08X sr=%04X\n",
							fn,
							fn==0x4B?" Pexec":fn==0x3D?" Fopen":
							fn==0x4E?" Fsfirst":fn==0x3B?" Dsetpath":"",
							what[0]?" \"":"", what, what[0]?"\"":"",
							m68k_getpc(), m68k_areg(regs, 7), regs.sr);
				}
			}

			bool cascade_evidence = (nr == 2 || nr == 3 || nr == 4);
			(void)last_fault;

			/* Freeze on a RUN of bus/address faults, not on a repeated
			 * fault ADDRESS. The address is the wrong signal: a runaway
			 * marches its stack pointer downwards, so every lap faults
			 * at a different address (00FFA662, 00FFA666, ...) and an
			 * equality test never fires - the ring then rolls until
			 * nothing but cascade is left, which is precisely what it
			 * did. A healthy machine never takes 32 bus faults in a row
			 * without an interrupt or trap in between, so that is the
			 * reliable tell. Freezing here keeps the ~32 entries before
			 * the cascade, which is where patient zero lives. */
			if (cascade_evidence)
			{
				/* Snapshot on the FIRST fault, before the runaway has a
				 * chance to overwrite what the guest was pointing at. */
				if (same_fault_run == 0)
					pistorm_snap_capture();
				if (++same_fault_run >= 32)
					frozen = true;
			}
			else if (nr != 11)
			{
				/* Line-F is NEUTRAL: it neither proves a cascade nor
				 * disproves one. Counting it froze the ring during
				 * Spectre's normal Toolbox dispatch; letting it RESET
				 * the run meant the 2/11-alternating cascade (the shape
				 * of the first Spectre crash) never froze at all. Only
				 * a genuinely normal exception - an interrupt or trap -
				 * breaks the run. */
				same_fault_run = 0;
			}
		}
	}

	if (pistorm_cpu_diag() && nr < 48)
	{
		static unsigned exc_count[48];
		static uaecptr exc_last_pc[48];
		static uae_u16 exc_last_op[48];
		static uae_u32 exc_last_buserr[48];
		uaecptr pc = m68k_getpc();
		/* NOTE: do NOT get_word(pc) here - fetching the opcode inside the
		 * exception path can itself fault (pc may point at unreadable
		 * space) and wedge the machine inside the fault handler. */
		uae_u16 op = 0;
		bool changed = pc != exc_last_pc[nr] || g_buserr_addr != exc_last_buserr[nr];

		/* async vectors (autovectors/traps, nr >= 24) interrupt at random
		 * pcs - "changed" would flood; hard-cap those at 8 total.
		 * Sync vectors are ALSO capped now: a fault cascade changes pc
		 * every round and flooded the scrollback right past patient
		 * zero (Spectre Mac-launch case). The first 16 of each vector
		 * always include the one that started it. */
		if (nr >= 24 ? (exc_count[nr] < 8)
		             : ((changed || exc_count[nr] < 8) && exc_count[nr] < 16))
		{
			fprintf(stderr, "EXC vec=%d pc=%08X op=%04X g_buserr_addr=%08X stopped=%d\n",
					nr, (unsigned)pc, (unsigned)op,
					(unsigned)g_buserr_addr, (int)regs.stopped);
			exc_last_pc[nr] = pc;
			exc_last_op[nr] = op;
			exc_last_buserr[nr] = g_buserr_addr;
		}
		if (exc_count[nr] < 0xffffffffU)
			exc_count[nr]++;
	}
#endif

	// if (!g_buserr)
	ExceptionX(nr, 0xffffffff, 0xffffffff);

	// else
	//	ExceptionX(nr, g_buserr_addr, m68k_getpc());
}

void REGPARAM2 ExceptionL(int nr, uaecptr address)
{
	ExceptionX(nr, address, 0xffffffff);
}

/* Total budget for the bus-error traces (BE/HWX2), shared between them.
 *
 * The per-address de-duplication these had was useless against the case
 * that matters: a runaway moves BOTH its PC and its fault address every
 * lap, so nothing ever repeated and every single fault printed. A single
 * crash produced thousands of lines and pushed the EXCRING - the part
 * that actually identifies the fault - off the top of the scrollback.
 * The ring is the diagnostic; these traces are just colour, so they get
 * a hard cap. PISTORM_BE_TRACE=n raises it (0 = silent). */
static int pistorm_be_budget(void)
{
	static int budget = -1;
	if (budget < 0) {
		const char *e = getenv("PISTORM_BE_TRACE");
		budget = e ? atoi(e) : 24;
		if (budget < 0)
			budget = 0;
	}
	if (budget == 0)
		return 0;
	if (--budget == 0)
		fprintf(stderr, "[BE] trace budget exhausted - further bus errors "
				"silent (PISTORM_BE_TRACE=n raises it). The EXCRING dump "
				"at halt is the authoritative record.\n");
	return 1;
}

static void bus_error()
{
#if CPU_BUSERR_TRACE
	if (pistorm_cpu_diag() && pistorm_be_budget())
	{
		extern uae_u8 *natmem_offset;
		uae_u32 vbank = get_long(regs.vbr + 0x08);
		uae_u32 vmirr = do_get_mem_long((uae_u32 *)(natmem_offset + regs.vbr + 0x08));
		uae_u32 vbus = ((uae_u32)ps_read_16(regs.vbr + 0x08) << 16) | ps_read_16(regs.vbr + 0x0A);
		fprintf(stderr, "[BE] getpc=%08x instr_pc=%08x fault=%08x sp=%08x sr=%04x vec2: bank=%08x mirror=%08x bus=%08x%s\n",
				m68k_getpc(), regs.instruction_pc, last_fault_for_exception_3,
				m68k_areg(regs, 7), regs.sr, vbank, vmirr, vbus,
				(vbank != vmirr || vbank != vbus) ? "  <-- DISAGREE" : "");
	}
#endif

	TRY(prb2)
	{
		Exception(2);
	}
	CATCH(prb2)
	{
		cpu_halt(CPU_HALT_BUS_ERROR_DOUBLE_FAULT);
	}
	ENDTRY
}

static int get_ipl()
{
	return regs.ipl[0];
}

/* HBL fast-reject verdict for the IPL sampler (emulator.c, core 3).
 *
 * The GLUE asserts IPL=2 (HBL) every scan line (~15 kHz). When the guest's
 * level-2 autovector is a bare RTE, delivering it has zero effect - but the
 * old path still yanked the CPU thread out of compiled code, ran the whole
 * do_interrupt() suppression, and re-entered, ~14 k times/sec (measured 3.5%
 * in do_interrupt alone, several times that counting the block exit/re-entry).
 *
 * This lets the sampler decide, BEFORE raising the interrupt, whether the HBL
 * handler is a no-op, so it can skip the round-trip entirely. Reads are from
 * natmem (host memory, no bus); regs.vbr is read racily but VBR is effectively
 * static after boot. Bound the reads to the low 16 MB (ST-RAM + TOS ROM), the
 * only place a level-2 handler ever lives. Returns 1 only for a bare RTE - a
 * real handler (or EmuTOS int_hbl, which has a small effect) returns 0 and is
 * delivered normally so do_interrupt() handles it as before. */
extern "C" int pistorm_hbl_handler_is_rte(void)
{
	extern uae_u8 *natmem_offset;
	if (!natmem_offset)
		return 0;
	/* A STOPped CPU must get the HBL whatever its handler does: taking the
	 * interrupt is what wakes it, and do_interrupt() already refuses to
	 * suppress level 2 while stopped for exactly that reason. This check
	 * runs earlier, in the IPL sampler (emulator.c), so without it the
	 * HBL never got that far. Field case 16 Oct, sndh44 INTRO: HBL vector
	 * a bare RTE, Timer A routine syncs with `stop #$2100` (wait for the
	 * next HBL). Skipped, it slept until the VBL, which nested inside the
	 * IPL-3 Timer A routine every frame; the stack sank ~$230 a frame into
	 * the program's variables (screen pointers, the Timer A vector) and
	 * the intro crashed. regs.stopped is the CPU thread's; a stale read
	 * costs at most one HBL line here. */
	if (regs.stopped)
		return 0;
	const uae_u32 LOWLIM = 0x01000000u;   /* ST-RAM + ROM window */
	uae_u32 vecaddr = regs.vbr + 0x68;    /* level-2 autovector (vector 26) */
	if (vecaddr + 4 > LOWLIM)
		return 0;
	uae_u32 h = ((uae_u32)natmem_offset[vecaddr]     << 24) |
	            ((uae_u32)natmem_offset[vecaddr + 1] << 16) |
	            ((uae_u32)natmem_offset[vecaddr + 2] << 8)  |
	             (uae_u32)natmem_offset[vecaddr + 3];
	if (h == 0 || (h & 1) || h + 12 > LOWLIM)
		return 0;
	/* Read up to 6 opcode words of the handler (big-endian in natmem). */
	uae_u16 w[6];
	for (int i = 0; i < 6; i++)
		w[i] = ((uae_u16)natmem_offset[h + 2*i] << 8) | natmem_offset[h + 2*i + 1];

	/* kind 1: bare RTE - no effect at all. */
	if (w[0] == 0x4e73)
		return 1;

	/* kind 2: EmuTOS int_hbl (3F00 302F 0002 0240 0700 6606 ...). Its only
	 * observable effect is "if the interrupted IPL was 0, raise it to 3" -
	 * which the guest undoes every line (hence the 15 kHz storm), so it never
	 * persists and dropping it is a wash. Same skip as kind 1. A real raster
	 * handler matches neither pattern and returns 0 -> delivered normally. */
	if (w[0] == 0x3f00 && w[1] == 0x302f && w[2] == 0x0002 &&
	    w[3] == 0x0240 && w[4] == 0x0700 && w[5] == 0x6606)
		return 1;

	return 0;
}

#include "platforms/atari/raster_trace.h"
void pistorm_handler_enter(void);
extern void pistorm_gov_irq_entry(void);   /* events.cpp */
void pistorm_handler_pre(void);
void pistorm_handler_post(void);
static void do_interrupt (int nr)
{
	rt_irq(nr);                                 /* PISTORM_RASTER_TRACE */

	/* governor: no pauses from here - the IACK, the frame push and the
	 * vector fetch are the handler's time too - until the handler's own
	 * window opens (pistorm_handler_enter) or this returns without one */
	pistorm_handler_pre();
	struct hnd_pre_guard_t { ~hnd_pre_guard_t() { pistorm_handler_post(); } } _hnd_pre_guard;

	extern uae_u16 pistorm_iack_vector;
	extern void intlev_ack(uint8_t nr);
	extern volatile uint8_t g_irq;
	extern volatile uint8_t g_intmask;

	/* Interrupt-servicing cost meter, placed at the do_interrupt() chokepoint
	 * so it catches every delivery path (intlev, do_specialties, the run-loop
	 * forks). Fully self-contained: NO DIAG build needed, no [LAT] machinery.
	 * Enable at runtime with PISTORM_IRQ_STATS=1. The scope guard's destructor
	 * fires on every return path, so the timing is complete regardless of which
	 * early-out do_interrupt takes. First call prints a confirmation line so a
	 * stale build or wrong path is immediately obvious. */
	extern uint64_t get_time_us(void);
	const int irq_stats = pst_dbg_irq_stats;
	struct irq_meter_t {
		int on, lvl; uint64_t t0;
		irq_meter_t(int o, int l) : on(o), lvl(l) { if (on) t0 = get_time_us(); }
		~irq_meter_t() {
			if (!on) return;
			static uint64_t win = 0, acc = 0, mx = 0;
			static uint32_t n = 0, per[8] = {0};
			uint64_t d = get_time_us() - t0;
			acc += d; n++; if (d > mx) mx = d;
			if (lvl >= 0 && lvl < 8) per[lvl]++;
			if (!win) win = t0;
			if (t0 - win >= 1000000) {
				fprintf(stderr,
					"[IRQSTAT] n=%u total=%lluus max=%lluus (%.2f%% of 1s) "
					"by-level l1=%u l2=%u l3=%u l4=%u l5=%u l6=%u l7=%u\n",
					n, (unsigned long long)acc, (unsigned long long)mx,
					acc / 10000.0,
					per[1], per[2], per[3], per[4], per[5], per[6], per[7]);
				win = t0; n = 0; acc = 0; mx = 0;
				for (int i = 0; i < 8; i++) per[i] = 0;
			}
		}
	} _irq_meter(irq_stats, nr);

	bool interrupt_taken = true;
	bool clear_irq_latch = true;
	int exception_nr = nr + 24;
	pistorm_spurious_interrupt_level = 0;
#ifdef DEBUGGER
	if (debug_dma)
		record_dma_event(DMA_EVENT_CPUIRQ);
#endif
#if (0) // ATARI does not need this
	if (inputrecord_debug & 2)
	{
		if (input_record > 0)
			inprec_recorddebug_cpu(2, 0);
		else if (input_play > 0)
			inprec_playdebug_cpu(2, 0);
	}
#endif
	/* IRQ 7 (NMI) is not used on Atari - it can't as only IPL2,1 are used (0,2,4,6) */
	assert(nr < 8 && nr > 0);


	/* Match the old Musashi contract: once a level has been latched, acknowledge
	 * it on the real bus and build the CPU exception frame. */
	intlev_ack (nr);
	rt_irq_vector(pistorm_iack_vector);         /* PISTORM_RASTER_TRACE */

	/* HBL suppression: under MiNT the level-2 autovector (HBL) fires at
	 * video line rate (~15.7kHz) into a do-nothing RTE handler - each one
	 * a full exception+RTE round trip, several % of total CPU (measured
	 * via IRQHIST: l2 ~15700/s at idle desktop). If the guest's level-2
	 * vector points at a bare RTE, delivering it has no observable effect,
	 * so after the IACK above (GLUE handshake preserved) we skip the
	 * exception. Programs that install a real HBL handler (raster effects)
	 * do not point the vector at RTE and get normal delivery. */
	if (nr == 2)
	{
		/* Fast-path the guest HBL handler host-side when its complete
		 * observable effect is known (verdict cached per vector value):
		 *  kind 1: bare RTE - no effect at all.
		 *  kind 2: EmuTOS int_hbl (identified via [HBLVEC] at E007AC:
		 *          3F00 302F 0002 0240 0700 6606 ...) - d0 saved/restored,
		 *          CCR changes discarded by RTE, so the entire effect is
		 *          "if the interrupted IPL was 0, raise it to 3". */
		static uae_u32 hbl_fp_vec = 0xffffffffu;
		static int hbl_fp_kind = 0;
		const uae_u32 hblvec = get_long(regs.vbr + 0x68);
		if (hblvec != hbl_fp_vec)
		{
			hbl_fp_vec = hblvec;
			hbl_fp_kind = 0;
			if (hblvec != 0 && (hblvec & 1) == 0)
			{
				if (get_word(hblvec) == 0x4e73)
					hbl_fp_kind = 1;
				else if (get_word(hblvec)      == 0x3f00 &&
				         get_word(hblvec + 2)  == 0x302f &&
				         get_word(hblvec + 4)  == 0x0002 &&
				         get_word(hblvec + 6)  == 0x0240 &&
				         get_word(hblvec + 8)  == 0x0700 &&
				         get_word(hblvec + 10) == 0x6606)
					hbl_fp_kind = 2;
			}
		}
		/* Never suppress while the CPU is STOPped: on real hardware any
		 * unmasked interrupt WAKES a stopped CPU (execution resumes after
		 * the STOP), and in this core it is Exception() that clears the
		 * stopped state. Suppressing here left the guest asleep until
		 * Timer C, up to 5ms - visible as laggy/missing window redraws. */
		if (regs.stopped)
			;
		else if (hbl_fp_kind == 1)
			interrupt_taken = false;
		else if (hbl_fp_kind == 2)
		{
			if (regs.intmask == 0)
			{
				regs.intmask = 3;
				regs.sr = (regs.sr & ~0x0700) | 0x0300;
				g_irq_mask = 3;
			}
			interrupt_taken = false;
		}
	}

#ifdef ATARI_LAT_DIAG
	{
		extern uint32_t g_irqhist_vec[16];
		extern uint32_t g_irqhist_lvl[8];
		extern uint32_t g_irqhist_hblskip;
		if (nr == 2 && !interrupt_taken)
			g_irqhist_hblskip++;
		else if (nr == 6 && (pistorm_iack_vector & 0xfff0) == 0x0040)
			g_irqhist_vec[pistorm_iack_vector & 0x0f]++;
		else
			g_irqhist_lvl[nr & 7]++;
	}
#endif
#if (1)
	/* a DSP host-port vector is the DSP's IVR: none of the MFP repair
	 * below applies (it would take $FF for a garbled MFP byte) */
	const uae_u16 l6_raw = (uae_u16)(pistorm_iack_vector & 0xFFFFu);
	char l6_path = 'H';
	if (nr == 6 && !pistorm_iack_dsp)
	{
		const uae_u8 vec = pistorm_iack_vector & 0xff;
		l6_path = 'R';
		static uint32_t noack_retries;
		static uae_u8 noack_candidate_vec;

		if (pistorm_iack_vector == 0xFFFE)
		{
			static uint32_t spurious_iack_count;
			if (ATARI_MFP_IACK_DIAG && (spurious_iack_count < 8 || (spurious_iack_count & 0x3ff) == 0))
			{
				fprintf(stderr, "[MFPACK->NOACK] iack=%04X pc=%08X stopped=%d count=%u\n",
					(unsigned)pistorm_iack_vector,
				(unsigned)m68k_getpc(), regs.stopped, spurious_iack_count + 1);
			}
			spurious_iack_count++;
			/* FIRST, not after two retries: did the MFP service this IACK?
			 * Pi 3A+ / H5, 2026-10-18 (ataritest --mfp iack=yes): the IACK
			 * cycle has an intrinsic failure rate on this board - 5 bus
			 * errors in 100000 with the CPU halted, ~1e-3 live - where the
			 * 68901 sets the channel in service and drops IRQ but the
			 * cycle is reported BERR to the Pi. That is CPLD-vs-MFP IACK
			 * termination timing (firmware), not something this side can
			 * cure; but the chip itself says which channel it acked, so
			 * one ISR read delivers the right vector at once instead of
			 * two more failed bus IACKs (the retry path fired them into a
			 * now-idle MFP: erratic mouse, keyboard-buffer beeps). Only
			 * if nothing is in service did the cycle not reach the MFP,
			 * and then the old retry logic applies unchanged.
			 * BCM2837 boards only (measured on the 3A+): the Pi 4 keeps
			 * main's retry-first path until tested there.
			 * PISTORM_IACK_ISRFAST=1 forces it on, =0 off, on any board. */
			static int isr_fast = -1;
			if (isr_fast < 0)
			{
				const char *e = getenv("PISTORM_IACK_ISRFAST");
				isr_fast = e ? (*e != '0') : ps_host_is_bcm2837();
			}
			const uae_u8 early_isr_vector = isr_fast ? atari_recover_mfp_vector_from_isrb() : 0;
			if (isr_fast && early_isr_vector >= 0x40 && early_isr_vector <= 0x4F)
			{
				static uint32_t fast_recover_count;
				pistorm_iack_vector = early_isr_vector;
				l6_path = 'S';
				if (ATARI_MFP_IACK_DIAG && (fast_recover_count < 8 || (fast_recover_count & 0x3ff) == 0))
				{
					fprintf(stderr, "[MFPACK->ISRFAST] vec=%02X pc=%08X stopped=%d count=%u\n",
						(unsigned)pistorm_iack_vector, (unsigned)m68k_getpc(),
						regs.stopped, fast_recover_count + 1);
				}
				fast_recover_count++;
				noack_retries = 0;
				noack_candidate_vec = 0;
			}
			else if (++noack_retries < 2)
			{
				l6_path = 'F';
				pistorm_iack_vector = 0xFFFF;
				interrupt_taken = false;
				clear_irq_latch = false;
			}
			else if (noack_candidate_vec >= 0x40 && noack_candidate_vec <= 0x4F)
			{
				static uint32_t last_iack_count;
				pistorm_iack_vector = noack_candidate_vec;
				l6_path = 'C';
				if (ATARI_MFP_IACK_DIAG && (last_iack_count < 8 || (last_iack_count & 0x3ff) == 0))
				{
					fprintf(stderr, "[MFPACK->CANDNOACK] vec=%02X pc=%08X stopped=%d count=%u\n",
						(unsigned)pistorm_iack_vector,
					(unsigned)m68k_getpc(), regs.stopped, last_iack_count + 1);
				}
				last_iack_count++;
				noack_retries = 0;
				noack_candidate_vec = 0;
				}
				else
				{
					static uint32_t stale_noack_count;
					static uint32_t live_noack_count;
					static uint32_t isr_recover_count;
					const uae_u8 isr_vector = atari_recover_mfp_vector_from_isrb();

					if (isr_vector >= 0x40 && isr_vector <= 0x4F)
					{
						pistorm_iack_vector = isr_vector;
						l6_path = 'I';
						if (ATARI_MFP_IACK_DIAG && (isr_recover_count < 8 || (isr_recover_count & 0x3ff) == 0))
						{
							fprintf(stderr,
								"[MFPACK->ISRNOACK] vec=%02X pc=%08X stopped=%d count=%u\n",
								(unsigned)isr_vector, (unsigned)m68k_getpc(),
								regs.stopped, isr_recover_count + 1);
						}
						isr_recover_count++;
					}
					else
					{
						const uae_u8 live_ipl = atari_live_ipl_level();
						interrupt_taken = false;
						pistorm_iack_vector = 0xFFFF;

						if (live_ipl == nr || live_ipl == 0xff)
						{
							l6_path = 'L';
							clear_irq_latch = false;
							if (ATARI_MFP_IACK_DIAG && (live_noack_count < 8 || (live_noack_count & 0x3ff) == 0))
							{
								fprintf(stderr,
									"[MFPACK->LIVENOACK] level=%d live=%02X pc=%08X stopped=%d count=%u\n",
									nr, (unsigned)live_ipl, (unsigned)m68k_getpc(),
									regs.stopped, live_noack_count + 1);
							}
							live_noack_count++;
						}
						else
						{
							l6_path = 'D';
							clear_irq_latch = true;
							if (ATARI_MFP_IACK_DIAG && (stale_noack_count < 8 || (stale_noack_count & 0x3ff) == 0))
							{
								fprintf(stderr,
									"[MFPACK->DROPSTALE] level=%d live=%02X pc=%08X stopped=%d count=%u\n",
									nr, (unsigned)live_ipl, (unsigned)m68k_getpc(),
									regs.stopped, stale_noack_count + 1);
							}
							stale_noack_count++;
						}
					}
					if (interrupt_taken || clear_irq_latch)
						noack_retries = 0;
					noack_candidate_vec = 0;
				}
			}
		else if (vec < 0x40 || vec > 0x4F || atari_mfp_vector_not_enabled(vec))
		{
			/* The physical IACK cycle COMPLETED - the MFP set the acked
			 * channel's in-service bit and cleared its pending bit - but
			 * the vector byte arrived garbled. The old response (drop and
			 * retry the IACK) re-acknowledged a chip whose pending was
			 * already consumed, so the first channel's in-service bit was
			 * never delivered against and never EOI'd: it WEDGED,
			 * blocking itself and every lower channel. Field case: Paula's
			 * Timer A at replay rate - isra=20 stuck with ipra=20 pending,
			 * machine deaf below ch13 within seconds of the tune starting.
			 * The chip itself knows which channel it acked: the highest
			 * in-service bit. Recover the vector from ISRA/ISRB and
			 * DELIVER. Only if no in-service bit is found (IACK probably
			 * did not complete after all) fall back to the old retry. */
			const uae_u8 isr_vector = atari_recover_mfp_vector_from_isrb();
			static uint32_t bad_iack_count;
			noack_retries = 0;
			noack_candidate_vec = 0;
			if (isr_vector >= 0x40 && isr_vector <= 0x4F)
			{
				pistorm_iack_vector = isr_vector;
				l6_path = 'B';
				if (ATARI_MFP_IACK_DIAG && (bad_iack_count < 8 || (bad_iack_count & 0x3ff) == 0))
				{
					fprintf(stderr, "[BADMFPACK->ISRDELIVER] iack-vec=%02X recovered=%02X pc=%08X stopped=%d count=%u\n",
						(unsigned)vec, (unsigned)isr_vector,
						(unsigned)m68k_getpc(), regs.stopped, bad_iack_count + 1);
				}
				bad_iack_count++;
				/* interrupt_taken stays true: deliver via the recovered
				 * vector (Exception(nr+24) resolves through
				 * pistorm_iack_vector / effective_interrupt_vector). */
			}
			else
			{
				if (ATARI_MFP_IACK_DIAG && (bad_iack_count < 8 || (bad_iack_count & 0x3ff) == 0))
				{
					fprintf(stderr, "[BADMFPACK->RETRY] iack=%04X vec=%02X no-isr pc=%08X stopped=%d count=%u\n",
						(unsigned)pistorm_iack_vector, (unsigned)vec,
						(unsigned)m68k_getpc(), regs.stopped, bad_iack_count + 1);
				}
				bad_iack_count++;
				l6_path = 'b';
				interrupt_taken = false;
				/* IACK GUARD (in-range vector, channel not enabled): drop
				 * the latch - the sampler latches level 6 again within one
				 * pass if the MFP still asks. No IACK is fired blind. */
				clear_irq_latch = (vec >= 0x40 && vec <= 0x4F);
			}
		}
		else
		{
			noack_retries = 0;
			noack_candidate_vec = 0;
		}
	}
	if (nr == 6)
		pistorm_l6_rec(l6_raw, l6_path, interrupt_taken ? 1 : 0);
	if (nr == 6 && !interrupt_taken && pistorm_tl_enabled())
		pistorm_tl_cpu('Q', (uint8_t)nr, (uint8_t)(pistorm_iack_vector & 0xFFu),
		               (uint8_t)((interrupt_taken ? 1 : 0) | (clear_irq_latch ? 2 : 0) |
		                         ((pistorm_iack_vector & 0xFFFFu) == 0xFFFEu ? 4 : 0)),
		               m68k_getpc() & 0x00FFFFFFu);
	if (interrupt_taken) {
		/* STE DMA sound, LIVE CAPTURE: the bytes played so far are taken
		 * before the handler can refill them (dmasnd_capture.c) */
		if (__builtin_expect(dmasnd_live_run, 0))
			dmasnd_live_tick();
		Exception (exception_nr);
		if (pistorm_cpu_diag())
			pistorm_irqtl_rec('I', nr, pistorm_iack_vector & 0xFF, m68k_getpc(),
			                  m68k_areg(regs, 7), regs.sr);
		pistorm_handler_post();
		pistorm_handler_enter();            /* governor: no pauses in here */
	}
#else
	if (pistorm_iack_vector == 0xFFFF)
		Exception (nr + 24);

	else if (pistorm_iack_vector == 0xFFFE)
	{
		fprintf(stderr, "do_interrupt(): spurious interrupt 0x%X\n", nr);
		//Exception (24);
	}

	else {
		Exception (pistorm_iack_vector);
	}

	regs.intmask = nr;
	regs.sr = (regs.sr & ~0x0700) | (nr << 8);
	g_irq_mask = regs.intmask;

	g_irq = 0;
	regs.ipl_pin = 0;
	return;
#endif

  
interrupt_done:
//#define IRQ_PROFILE
#if defined(IRQ_PROFILE) || defined(ATARI_LAT_DIAG)
	if (nr == 2)
	{
		/* One-shot per distinct vector: identify the guest's HBL handler so
		 * the suppression fast path can match it exactly. */
		static uae_u32 hbl_dumped_vec = 0xffffffffu;
		uae_u32 hblvec = get_long(regs.vbr + 0x68); /* autovector level 2 */
		if (hblvec != hbl_dumped_vec)
		{
			hbl_dumped_vec = hblvec;
			fprintf(stderr, "[HBLVEC] vbr=%08X vec2=%08X code=%04X %04X %04X %04X %04X %04X\n",
					regs.vbr, hblvec,
					get_word(hblvec), get_word(hblvec + 2), get_word(hblvec + 4),
					get_word(hblvec + 6), get_word(hblvec + 8), get_word(hblvec + 10));
		}
	}
#endif

	
	#if ATARI_VBS_MON
		/* VBL = level-4 autovector = vector 0x1C. Count, print once/sec, reset. */
	{
		static uint32_t vbl4, irq2, mfp6, others;
		static uint32_t last_mfp45, last_mfp46;
		static time_t t = 0;
		time_t now = time(NULL);

			if (interrupt_taken)
			{
				if (nr == 2) /* or: vector == 0x1C if you only have the resolved vector */
					irq2++;
				else if (nr == 4)
					vbl4++;
				else if (nr == 6)
					mfp6++;
				else
					others++;
			}

		if (now != t)
		{
			uint32_t cur_mfp45 = pistorm_mfp_iack_counts[5];
			uint32_t cur_mfp46 = pistorm_mfp_iack_counts[6];
			uint32_t delta_mfp45 = cur_mfp45 - last_mfp45;
			uint32_t delta_mfp46 = cur_mfp46 - last_mfp46;
			last_mfp45 = cur_mfp45;
			last_mfp46 = cur_mfp46;
			t = now;
			printf("[INTS/s] ipl2 %u,  vbl %u, mfp %u  mfp45 %u mfp46 %u - g_intmask %d, g_irq_mask %d, g_irq %d, intmask %d, ipl_pin %d\n",
				irq2, vbl4, mfp6, delta_mfp45, delta_mfp46, g_intmask, g_irq_mask, g_irq, regs.intmask, regs.ipl_pin);
			fflush(stdout);
			vbl4 = 0; irq2 = 0; mfp6 = 0; others = 0;
		}
	}
#endif
		
	/* Only clear the CPU-side latch after a completed acknowledge/exception or
		* a stale request. A malformed IACK value is not a completed interrupt; keep
		* the level pending so the next intlev() pass can retry the real bus ACK. */
	/* g_irq is shared with ipl_task, which may have raised it to a HIGHER
	 * level while this one was being delivered (it only ever raises it,
	 * and only above the current value). A plain store here threw that
	 * one away: a VBL latched during an HBL delivery was lost outright,
	 * because av_held then stops ipl_task latching the same assertion
	 * again. So clear only what we took, and never lower it.
	 *
	 * g_ipl is no longer touched here. It is ipl_task's own record of the
	 * CONFIRMED line level, not a latch; zeroing it after every delivery
	 * made ipl_task count the still-held line as a brand-new assertion on
	 * its next pass, so the ep2/ep4/ep6 figures in the debug ipl stats
	 * (and the level-4 gap/held histogram) gained one for every delivery
	 * after which the line was still held - the very counters meant to
	 * tell redelivery from a real extra VBL. */
	if (clear_irq_latch)
	{
		uae_u8 expect = (uae_u8)nr;
		__atomic_compare_exchange_n(&g_irq, &expect, (uae_u8)0, false,
		                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		regs.ipl_pin = 0;
	}
	else
	{
		uae_u8 cur = __atomic_load_n(&g_irq, __ATOMIC_SEQ_CST);
		while (cur < (uae_u8)nr &&
		       !__atomic_compare_exchange_n(&g_irq, &cur, (uae_u8)nr, false,
		                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			;
		regs.ipl_pin = nr;
		set_special(SPCFLAG_BRK);
	}
}


volatile uint8_t g_intmask = 0;
/* ---- interrupt delivery latency instrumentation (measurement only) ----
 * Hypothesis under test (SB): heavy JIT/render load delays interrupt
 * servicing beyond the ACIA's one-byte tolerance; lost input bytes then
 * cause the beeping/erratic symptoms. The tolerance is ONE character
 * time, 10 bits at 7812.5 baud = 1.28 ms (the 6850 has one receive data
 * register: the next byte completing while RDRF is still set is an
 * overrun), not 2.56 ms - so the >2.5ms counter below undercounts.
 * Requirement: level-6 latch->delivery under 1ms at all times. */
volatile uint64_t g_irq_latch_us = 0;

/* JIT stall attribution counters (all CPU-thread only, no races).
 * smc  = cache_invalidate() calls (guest write hit a marked code page)
 * lazy = full lazy flushes (walk of every active block)
 * hard = hard flushes (cache full / reset)
 * comp = compile_block calls;  chk = calc_checksum calls
 * NOTE: chk includes compile-time checksum calcs, so chkus overlaps compus. */
uint32_t g_jp_smc, g_jp_lazy, g_jp_lazy_maxus, g_jp_hard;
uint32_t g_jp_comp, g_jp_comp_us, g_jp_comp_maxus;
uint32_t g_jp_chk,  g_jp_chk_us,  g_jp_chk_maxus;
/* irq = do_interrupt() servicing cost: full exception delivery (frame build,
 * MakeSR/MakeFromSR, vector fetch) measured at the intlev() call site. This is
 * the "interrupt penalty" - n per second, total us, worst single us. */
uint32_t g_jp_irq, g_jp_irq_us, g_jp_irq_maxus;

uint64_t get_time_us(void);    /* emulator.c (built as C++) */

#include <sys/syscall.h>
#include <signal.h>
#include <ucontext.h>
#include <dlfcn.h>
volatile int g_cpu_tid = 0;

/* Host-PC sampler: the ipl thread fires SIGUSR2 at the CPU thread during a
 * stall; this handler records where the CPU thread actually was. */
static volatile uintptr_t g_stall_hostpc, g_stall_hostlr;
static void stall_pc_handler(int sig, siginfo_t *si, void *uc_)
{
	(void)sig; (void)si;
	ucontext_t *uc = (ucontext_t *)uc_;
#if defined(__aarch64__)
	g_stall_hostpc = (uintptr_t)uc->uc_mcontext.pc;
	g_stall_hostlr = (uintptr_t)uc->uc_mcontext.regs[30];
#endif
}

/* [IDE] per-second stats dump (defined in platforms/atari/IDE.c). */
extern "C" void ide_dump_stats(void);

/* Interrupt source histogram (diag): level-6 deliveries binned by MFP
 * vector nibble (0x40+n), plus autovector levels. Identifies what is
 * firing ~16k times/sec under MiNT. */
uint32_t g_irqhist_vec[16];
uint32_t g_irqhist_lvl[8];
uint32_t g_irqhist_hblskip;

/* Called from ipl_task while a latched interrupt has been waiting >2.5ms:
 * samples what the CPU thread is doing DURING the stall (measurement only).
 * Discriminates: BRK set + incomp=1 for the whole stall -> translated code
 * not honoring spcflags; incomp=0 -> CPU thread blocked host-side (lock,
 * syscall, scheduler); BRK clear -> the kick itself was lost. */
extern "C" {
//extern volatile uint32_t g_cpu_where;       /* ps_protocol.c */
//extern volatile uint32_t g_cpu_where_addr;
}

void jit_stall_probe(uint32_t age_us)
{
	static uint64_t last_us;
	const uint64_t now = get_time_us();
	if (now - last_us < 5000)      /* one line per 5ms of stall */
		return;
	last_us = now;
	/* Scheduler view of the CPU thread, read from /proc:
	 * st   = R running/runnable, S sleeping, D uninterruptible
	 * cpu  = core it last ran on
	 * drun/dwait = ns actually ran / ns spent runnable-but-waiting since the
	 * previous probe line (5ms apart). dwait~5ms => starved of CPU;
	 * drun~5ms => spinning somewhere; neither => blocked (futex/io). */
	char st = '?'; int core = -1;
	unsigned long long run_ns = 0, wait_ns = 0;
	static unsigned long long prev_run, prev_wait;
	extern volatile int g_cpu_tid;
	if (g_cpu_tid) {
		char path[64], buf[512];
		snprintf(path, sizeof path, "/proc/self/task/%d/stat", g_cpu_tid);
		FILE *f = fopen(path, "r");
		if (f) {
			size_t n = fread(buf, 1, sizeof buf - 1, f);
			fclose(f);
			buf[n] = 0;
			char *cp = strrchr(buf, ')');   /* comm may contain spaces */
			if (cp && cp[1]) {
				st = cp[2] == ' ' ? cp[3] : cp[2];
				int fld = 3; core = -1;
				char *tok = cp + 2;
				for (char *q = strtok(tok, " "); q; q = strtok(NULL, " "), fld++)
					if (fld == 39) { core = atoi(q); break; }
			}
		}
		snprintf(path, sizeof path, "/proc/self/task/%d/schedstat", g_cpu_tid);
		f = fopen(path, "r");
		if (f) {
			if (fscanf(f, "%llu %llu", &run_ns, &wait_ns) != 2)
				run_ns = wait_ns = 0;
			fclose(f);
		}
	}
	/* Resolve the host PC captured by the previous SIGUSR2 (5ms ago). */
	const uintptr_t hpc = g_stall_hostpc, hlr = g_stall_hostlr;
	const char *pcn = "?", *lrn = "?";
	uintptr_t pco = 0, lro = 0;
	{
		extern uae_u8 *compiled_code;
		Dl_info di;
		if (hpc) {
			if (dladdr((void *)hpc, &di) && di.dli_sname) {
				pcn = di.dli_sname; pco = hpc - (uintptr_t)di.dli_saddr;
			} else if (compiled_code && hpc >= (uintptr_t)compiled_code &&
			           hpc < (uintptr_t)compiled_code + (64u << 20)) {
				pcn = "JITCACHE"; pco = hpc - (uintptr_t)compiled_code;
			}
		}
		if (hlr) {
			if (dladdr((void *)hlr, &di) && di.dli_sname) {
				lrn = di.dli_sname; lro = hlr - (uintptr_t)di.dli_saddr;
			} else if (compiled_code && hlr >= (uintptr_t)compiled_code &&
			           hlr < (uintptr_t)compiled_code + (64u << 20)) {
				lrn = "JITCACHE"; lro = hlr - (uintptr_t)compiled_code;
			}
		}
	}
	fprintf(stderr,
		"[STALLW] age=%uus spc=%08X incomp=%d countdown=%d pcp=%p where=%u wa=%06X "
		"st=%c cpu=%d drun=%lluus dwait=%lluus hpc=%lx<%s+0x%lx> hlr=%lx<%s+0x%lx>\n",
		age_us, (unsigned)regs.spcflags, (int)jit_in_compiled_code,
		(int)pissoff, (void*)regs.pc_p,
		//(unsigned)g_cpu_where, (unsigned)g_cpu_where_addr,
		0,0,
		st, core,
		(run_ns  - prev_run)  / 1000ULL,
		(wait_ns - prev_wait) / 1000ULL,
		(unsigned long)hpc, pcn, (unsigned long)pco,
		(unsigned long)hlr, lrn, (unsigned long)lro);
	prev_run = run_ns; prev_wait = wait_ns;

	/* Arm the next sample: interrupt the CPU thread wherever it is. */
	if (g_cpu_tid)
		syscall(SYS_tgkill, (int)getpid(), g_cpu_tid, SIGUSR2);
}

static struct {
	uint32_t n;          /* deliveries measured this window            */
	uint32_t over1ms;    /* exceeded the 1ms requirement               */
	uint32_t over2500us; /* exceeded the ACIA tolerance                */
	uint32_t max_us;     /* worst this window                          */
	uint32_t alltime_max_us;
	uint64_t win_start_us;
} irqlat;

/* ---- the governor's view of interrupt handlers ------------------------
 *
 * A raster or sample handler has to do its bus write within a few us of
 * the interrupt (Shadow of the Beast II's sky: before the next line's
 * picture starts, ~24 us). The governor pauses every 250 cycles to hold
 * 8 MHz, and a pause landing between the interrupt and that write moved
 * the colour change into the picture - measured 31 Oct 2026, raster
 * trace: 10-15 us normally, 20-90 us whenever a pause fell inside.
 *
 * So the governor does not pause while a handler runs. "Running" needs
 * no RTE hook in the generated cores: when the interrupt is taken, the
 * supervisor stack pointer after the frame is pushed is remembered; the
 * handler is still running while the CPU is in supervisor mode with the
 * stack at or below that point (RTE pops the frame and ends it, as does
 * a switch to user mode). Nested interrupts keep the outermost. A cap
 * (PISTORM_GOV_HANDLER cycles, default 2000 = 250 us; 0 = off) puts a
 * handler that never returns - or a game that never leaves supervisor
 * mode with its stack moved - back under pacing. The time a handler runs
 * ahead is paid back at the next pause outside it. */
static uae_u32 hnd_sp0;
static evt_t   hnd_cyc0;
static int     hnd_on;
static evt_t   hnd_cap = -1;
/* Set from the start of do_interrupt() until the handler's window is
 * opened after the frame push (or do_interrupt returns without one). The frame push and vector fetch are bus
 * cycles, and the governor's check can fall in them: Shadow of the Beast
 * II, 1 Nov 2026 (0037 trace) - 2363 of 3103 late sky-band colour writes
 * had a pause taken 4-5 us after the Timer B interrupt, inside Exception(),
 * before pistorm_handler_enter() had marked the handler; the pauses it
 * did skip fell at 10-12 us. (0035 blamed an older handler's window -
 * wrong.) Bounded by the cap too, in case Exception() never returns here. */
static int     hnd_pre;
static evt_t   hnd_pre_cyc;

static evt_t pistorm_handler_cap(void)
{
	if (hnd_cap < 0) {
		const char *e = getenv("PISTORM_GOV_HANDLER");
		long c = e ? atol(e) : 2000;
		if (c < 0 || c > 1000000)
			c = 2000;
		hnd_cap = (evt_t)c * (CYCLE_UNIT / 2);
		if (c != 2000)
			fprintf(stderr, "[GOV] no pauses for the first %ld cycles of an "
			        "interrupt handler%s\n", c, c ? "" : " - off");
	}
	return hnd_cap;
}

evt_t pistorm_irq_cyc;      /* events.cpp, BEAM-TIMED HANDLERS: do_interrupt's start */
void pistorm_handler_pre(void)
{
	pistorm_irq_cyc = get_cycles();
	if (pistorm_handler_cap() == 0)
		return;
	hnd_pre_cyc = get_cycles();
	hnd_pre = 1;
}

void pistorm_handler_post(void)
{
	hnd_pre = 0;
}

int pistorm_handler_running(void)
{
	if (hnd_pre) {
		if (get_cycles() - hnd_pre_cyc <= pistorm_handler_cap())
			return 1;
		hnd_pre = 0;
	}
	if (!hnd_on)
		return 0;
	if (!regs.s || m68k_areg(regs, 7) > hnd_sp0 ||
	    get_cycles() - hnd_cyc0 > pistorm_handler_cap()) {
		hnd_on = 0;
		return 0;
	}
	return 1;
}

void pistorm_handler_enter(void)
{
	if (pistorm_handler_cap() == 0)
		return;
	if (pistorm_handler_running()) {
		/* NESTED: keep the outer handler's window, but this interrupt
		 * also happens NOW - park the lead the outer one has built up.
		 * Turrican II title (t2f, 12 Nov 2026): the Timer C handler
		 * lowers its mask to 3 and plays the music inside its window,
		 * unpaced; the line-198 Timer B came in on top of it with the
		 * guest 55-178 us ahead, its first $FF8209 read (pistorm_gov_sync)
		 * waited all of that out and missed the border window - 2 of the
		 * 4 failed frames in the raster trace. */
		pistorm_gov_irq_entry();
		return;
	}
	hnd_sp0  = m68k_areg(regs, 7);
	hnd_cyc0 = get_cycles();
	hnd_on   = 1;
	pistorm_gov_irq_entry();            /* events.cpp: the handler starts from real time */
}

/* events.cpp's governor: is an interrupt waiting that the CPU would take
 * now? Same test as intlev() below. */
/* STALL PROBE (emulator.c): read from ipl_task, diagnostics only */
extern "C" void pistorm_cpu_peek(uint32_t *pc, uint32_t *icnt, uint8_t *mask,
                                 uint8_t *in_handler)
{
	*pc = (uint32_t)regs.instruction_pc & 0x00FFFFFFu;
	*icnt = (uint32_t)regs.instruction_cnt;
	*mask = (uint8_t)regs.intmask;
	*in_handler = (uint8_t)pistorm_handler_running();
}

extern "C" uint32_t pistorm_cur_pc(void)
{
	return (uint32_t)regs.instruction_pc & 0x00FFFFFFu;
}

extern "C" uint16_t pistorm_cur_sr(void)
{
	MakeSR();
	return (uint16_t)regs.sr;
}

/* events.cpp, BEAM-TIMED HANDLERS: the supervisor stack pointer now, and
 * whether a handler that started with the stack at `sp` is still running
 * (supervisor, the stack no higher: its RTE has not popped its frame) */
extern "C" uint32_t pistorm_cur_ssp(void)
{
	return regs.s ? (uint32_t)m68k_areg(regs, 7) : 0xFFFFFFFFu;
}

extern "C" int pistorm_sp_live(uint32_t sp)
{
	return regs.s && (uint32_t)m68k_areg(regs, 7) <= sp;
}

int pistorm_irq_deliverable(void)
{
	return g_irq > regs.intmask;
}

int intlev (void)
{
	uint8_t ipl;

#ifdef ATARI_LAT_DIAG
	if (!g_cpu_tid) {
		g_cpu_tid = (int)syscall(SYS_gettid);
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		sa.sa_sigaction = stall_pc_handler;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigaction(SIGUSR2, &sa, NULL);
	}
#endif

	ipl = g_irq;

	if (ipl > regs.intmask)
	{
#ifdef ATARI_LAT_DIAG
		/* latency sample: latch (sampler thread) -> here (delivery) */
		{
			const uint64_t t_latch = g_irq_latch_us;
			if (t_latch)
			{
				const uint64_t now = get_time_us();
				const uint32_t d = (uint32_t)(now - t_latch);
				g_irq_latch_us = 0;

				irqlat.n++;
				if (d > irqlat.max_us) irqlat.max_us = d;
				if (d > irqlat.alltime_max_us) irqlat.alltime_max_us = d;
				if (d > 1000) irqlat.over1ms++;
				if (d > 2500)
				{
					irqlat.over2500us++;
					/* immediate: what was the guest doing? Rate-limited. */
					static uint32_t burst; static uint64_t burst_t;
					if (now - burst_t > 1000000) { burst_t = now; burst = 0; }
					if (burst < 8)
					{
						burst++;
						fprintf(stderr, "[LAT-STALL] %uus lvl=%u pc=%08X\n",
							d, ipl, (unsigned)m68k_getpc());
					}
				}
				if (now - irqlat.win_start_us >= 1000000)
				{
					if (irqlat.win_start_us && irqlat.n)
						fprintf(stderr,
							"[LAT] n=%u max=%uus >1ms=%u >2.5ms=%u alltime=%uus\n",
							irqlat.n, irqlat.max_us, irqlat.over1ms,
							irqlat.over2500us, irqlat.alltime_max_us);
					if (irqlat.win_start_us &&
					    (g_jp_smc | g_jp_lazy | g_jp_hard | g_jp_comp | g_jp_chk | g_jp_irq))
						fprintf(stderr,
							"[JIT] smc=%u lazy=%u lazymax=%uus hard=%u "
							"comp=%u compus=%u compmax=%uus "
							"chk=%u chkus=%u chkmax=%uus "
							"irq=%u irqus=%u irqmax=%uus\n",
							g_jp_smc, g_jp_lazy, g_jp_lazy_maxus, g_jp_hard,
							g_jp_comp, g_jp_comp_us, g_jp_comp_maxus,
							g_jp_chk, g_jp_chk_us, g_jp_chk_maxus,
							g_jp_irq, g_jp_irq_us, g_jp_irq_maxus);
					g_jp_smc = g_jp_lazy = g_jp_lazy_maxus = g_jp_hard = 0;
					g_jp_comp = g_jp_comp_us = g_jp_comp_maxus = 0;
					g_jp_chk = g_jp_chk_us = g_jp_chk_maxus = 0;
					g_jp_irq = g_jp_irq_us = g_jp_irq_maxus = 0;
					{
						char hb[256];
						int hl = 0, any = 0;
						for (int hv = 0; hv < 16; hv++) {
							if (!g_irqhist_vec[hv]) continue;
							hl += snprintf(hb + hl, sizeof hb - (size_t)hl,
								" v4%X:%u", hv, g_irqhist_vec[hv]);
							g_irqhist_vec[hv] = 0;
							any = 1;
						}
						for (int hv = 0; hv < 8; hv++) {
							if (!g_irqhist_lvl[hv]) continue;
							hl += snprintf(hb + hl, sizeof hb - (size_t)hl,
								" l%d:%u", hv, g_irqhist_lvl[hv]);
							g_irqhist_lvl[hv] = 0;
							any = 1;
						}
						if (g_irqhist_hblskip) {
							hl += snprintf(hb + hl, sizeof hb - (size_t)hl,
								" hblskip:%u", g_irqhist_hblskip);
							g_irqhist_hblskip = 0;
							any = 1;
						}
						if (any)
							fprintf(stderr, "[IRQHIST]%s\n", hb);
					}
					/* [IDE] per-second transfer stats; self-silencing
					 * when the disk is idle. */
					ide_dump_stats();
					irqlat.win_start_us = now;
					irqlat.n = 0; irqlat.max_us = 0;
					irqlat.over1ms = 0; irqlat.over2500us = 0;
				}
			}
		}
#endif /* ATARI_LAT_DIAG */

		//printf ("[INTLEV] got interrupt level %d, intmask %d\n", ipl, regs.intmask);
		/* (no `g_irq = ipl` here: it stored back the value just read,
		 * and in between ipl_task may have raised it - the store then
		 * lowered it again, un-latching the higher level) */
		g_intmask = regs.intmask;
		//set_special (SPCFLAG_DOINT);
		do_interrupt (ipl);
		return ipl;
	}

	return 0;
}

void NMI()
{
	printf("[DOINT] got NMI\n");
	do_interrupt(7);
}

static void cpu_halt_clear(void)
{
	regs.halted = 0;
	if (gui_data.cpu_halted || gui_data.cpu_stopped)
	{
		gui_data.cpu_halted = 0;
		gui_data.cpu_stopped = 0;
		gui_led(LED_CPU, 0, -1);
	}
}

static void maybe_disable_fpu()
{
	if (currprefs.cpu_model == 68060 && currprefs.cpuboard_type == 0 && (rtarea_base != 0xf00000 || !need_uae_boot_rom(&currprefs)))
	{
		// disable FPU at reset if no 68060 accelerator board and no $f0 ROM.
		regs.pcr |= 2;
	}
	if (!currprefs.fpu_model)
	{
		regs.pcr |= 2;
	}
}

static void m68k_reset_sr()
{
	SET_XFLG((regs.sr >> 4) & 1);
	SET_NFLG((regs.sr >> 3) & 1);
	SET_ZFLG((regs.sr >> 2) & 1);
	SET_VFLG((regs.sr >> 1) & 1);
	SET_CFLG(regs.sr & 1);
	regs.t1 = (regs.sr >> 15) & 1;
	regs.t0 = (regs.sr >> 14) & 1;
	regs.s = (regs.sr >> 13) & 1;
	regs.m = (regs.sr >> 12) & 1;
	regs.intmask = (regs.sr >> 8) & 7;
	g_irq_mask = regs.intmask;

	/* set stack pointer */
	if (regs.s)
		m68k_areg(regs, 7) = regs.isp;
	else
		m68k_areg(regs, 7) = regs.usp;
}

static void m68k_reset2(bool hardreset)
{
	uae_u32 v;

	cpu_halt_clear();

	regs.spcflags = 0;
	m68k_reset_delay = false;
	regs.ipl[0] = regs.ipl[1] = regs.ipl_pin = 0;
	for (int i = 0; i < IRQ_SOURCE_MAX; i++)
	{
		uae_interrupts2[i] = 0;
		uae_interrupts6[i] = 0;
		uae_interrupt = 0;
	}

	// Force config changes (CPU speed) into effect on hard reset
	update_68k_cycles();

#ifdef SAVESTATE
	if (isrestore())
	{
		m68k_reset_sr();
		m68k_setpc_normal(regs.pc);
		return;
	}
	else
	{
		m68k_reset_delay = currprefs.reset_delay;
		set_special(SPCFLAG_CHECK);
	}
#endif
	regs.s = 1;
	if (currprefs.cpuboard_type)
	{
		uaecptr stack;
		v = cpuboard_get_reset_pc(&stack);
		m68k_areg(regs, 7) = stack;
	}
	else
	{
		v = get_long(4);
		m68k_areg(regs, 7) = get_long(0);
	}

	m68k_setpc_normal(v);

	write_info("[PROBE] reset2: PC=0x%08x SSP=0x%08x natmem=%p\n",
			(unsigned)v, (unsigned)m68k_areg(regs, 7), natmem_offset);

	regs.m = 0;
	regs.stopped = 0;
	regs.t1 = 0;
	regs.t0 = 0;
	SET_ZFLG(0);
	SET_XFLG(0);
	SET_CFLG(0);
	SET_VFLG(0);
	SET_NFLG(0);
	regs.intmask = 7;
	regs.lastipl = 0;
	regs.vbr = regs.sfc = regs.dfc = 0;
	regs.irc = 0xffff;

#ifdef FPUEMU
	fpu_reset();
#endif

	regs.caar = regs.cacr = 0;
	regs.itt0 = regs.itt1 = regs.dtt0 = regs.dtt1 = 0;
	regs.tcr = regs.mmusr = regs.urp = regs.srp = regs.buscr = 0;
	mmujit_reset();
	mmu_tt_modified();
	if (currprefs.cpu_model == 68020)
	{
		regs.cacr |= 8;
		set_cpu_caches(false);
	}

	mmufixup[0].reg = -1;
	mmufixup[1].reg = -1;
	mmu030_cache_state = CACHE_ENABLE_ALL;
	mmu_cache_state = CACHE_ENABLE_ALL;
	if (currprefs.cpu_model >= 68040)
	{
		set_cpu_caches(false);
	}
	if (currprefs.mmu_model >= 68040)
	{
		mmu_reset();
		mmu_set_tc(regs.tcr);
		mmu_set_super(regs.s != 0);
	}
	else if (currprefs.mmu_model == 68030)
	{
		mmu030_reset(hardreset || regs.halted);
	}
	else
	{
		// a3000_fakekick (0);
		/* only (E)nable bit is zeroed when CPU is reset, A3000 SuperKickstart expects this */
		fake_tc_030 &= ~0x80000000;
		fake_tt0_030 &= ~0x80000000;
		fake_tt1_030 &= ~0x80000000;
		if (hardreset || regs.halted)
		{
			fake_srp_030 = fake_crp_030 = 0;
			fake_tt0_030 = fake_tt1_030 = fake_tc_030 = 0;
		}
		fake_mmusr_030 = 0;
		mmujit_set030(fake_tc_030, fake_tt0_030, fake_tt1_030, fake_srp_030, fake_crp_030);
	}

	/* 68060 FPU is not compatible with 68040,
	 * 68060 accelerators' boot ROM disables the FPU
	 */
	regs.pcr = 0;
	if (currprefs.cpu_model == 68060)
	{
		regs.pcr = currprefs.fpu_model == 68060 ? MC68060_PCR : MC68EC060_PCR;
		regs.pcr |= (currprefs.cpu060_revision & 0xff) << 8;
		maybe_disable_fpu();
	}
	//	regs.ce020memcycles = 0;
	regs.ce020startcycle = regs.ce020endcycle = 0;

	fill_prefetch();

	write_info("[PROBE] reset2 DONE\n");
}

void m68k_reset()
{
	m68k_reset2(false);
}

void cpu_change(const int newmodel)
{
	if (newmodel == currprefs.cpu_model)
		return;
	fallback_new_cpu_model = newmodel;
	cpu_halt(CPU_HALT_ACCELERATOR_CPU_FALLBACK);
}

void cpu_fallback(int mode)
{
	int fallbackmodel;
	if (currprefs.chipset_mask & CSMASK_AGA)
	{
		fallbackmodel = 68020;
	}
	else
	{
		fallbackmodel = 68000;
	}
	if (mode < 0)
	{
		if (currprefs.cpu_model > fallbackmodel)
		{
			cpu_change(fallbackmodel);
		}
		else if (fallback_new_cpu_model)
		{
			cpu_change(fallback_new_cpu_model);
		}
	}
	else if (mode == 0)
	{
		cpu_change(fallbackmodel);
	}
	else if (mode)
	{
		if (fallback_cpu_model)
		{
			cpu_change(fallback_cpu_model);
		}
	}
}

static void cpu_do_fallback()
{
	bool fallbackmode = false;
	if ((fallback_new_cpu_model < 68020 && !(currprefs.chipset_mask & CSMASK_AGA)) || (fallback_new_cpu_model == 68020 && (currprefs.chipset_mask & CSMASK_AGA)))
	{
		// -> 68000/68010 or 68EC020
		fallback_cpu_model = currprefs.cpu_model;
		fallback_fpu_model = currprefs.fpu_model;
		fallback_mmu_model = currprefs.mmu_model;
		fallback_cpu_compatible = currprefs.cpu_compatible;
		fallback_cpu_address_space_24 = currprefs.address_space_24;
		changed_prefs.cpu_model = currprefs.cpu_model_fallback && fallback_new_cpu_model <= 68020 ? currprefs.cpu_model_fallback : fallback_new_cpu_model;
		changed_prefs.fpu_model = 0;
		changed_prefs.mmu_model = 0;
		changed_prefs.cpu_compatible = true;
		changed_prefs.address_space_24 = true;
		memcpy(&fallback_regs, &regs, sizeof(struct regstruct));
		fallback_regs.pc = M68K_GETPC;
		fallbackmode = true;
	}
	else
	{
		// -> 68020+
		changed_prefs.cpu_model = fallback_cpu_model;
		changed_prefs.fpu_model = fallback_fpu_model;
		changed_prefs.mmu_model = fallback_mmu_model;
		changed_prefs.cpu_compatible = fallback_cpu_compatible;
		changed_prefs.address_space_24 = fallback_cpu_address_space_24;
		fallback_cpu_model = 0;
	}
	init_m68k();
	build_cpufunctbl();
	m68k_reset2(false);
	if (!fallbackmode)
	{
		// restore original 68020+
		memcpy(&regs, &fallback_regs, sizeof(regs));
		restore_banks();
		memory_restore();
#ifdef DEBUGGER
		memory_map_dump();
#endif
		m68k_setpc(fallback_regs.pc);
	}
	else
	{
		// 68000/010/EC020
		memory_restore();
		expansion_cpu_fallback();
#ifdef DEBUGGER
		memory_map_dump();
#endif
	}
}

static void m68k_reset_restore()
{
	// hardreset and 68000/68020 fallback mode? Restore original mode.
	if (fallback_cpu_model)
	{
		fallback_new_cpu_model = fallback_cpu_model;
		fallback_regs.pc = 0;
		cpu_do_fallback();
	}
}

void REGPARAM2 op_unimpl(uae_u32 opcode)
{
	static int warned;
	if (warned < 1000)
	{
		write_log(_T("68060 unimplemented opcode %04X, PC=%08x SP=%08x -> illegal instruction\n"), opcode, regs.instruction_pc, regs.regs[15]);
		warned++;
	}
	Exception(4);
}

uae_u32 REGPARAM2 op_illg(uae_u32 opcode)
{
	uaecptr pc = m68k_getpc();
	static int warned;
	int inrom = in_rom(pc);
	int inrt = in_rtarea(pc);

	if (opcode == 0x4afc || opcode == 0xfc4a)
	{
		if (!valid_address(pc, 4) && valid_address(pc - 4, 4))
		{
			// PC fell off the end of RAM
			bus_error();
			return 4;
		}
	}

	// BKPT?
	if (opcode >= 0x4848 && opcode <= 0x484f && currprefs.cpu_model >= 68020)
	{
		// some boards hang because there is no break point cycle acknowledge
		if (currprefs.cs_bkpthang)
		{
			cpu_halt(CPU_HALT_BKPT);
			return 4;
		}
	}

#ifdef DEBUGGER
	if (debugmem_illg(opcode))
	{
		m68k_incpc_normal(2);
		return 4;
	}
#endif

	if (opcode == 0x7300 || opcode == 0x7301)
	{
		uae_u32 cycles = 4;
		if (atari_natfeat_handle_opcode(opcode, &cycles))
			return cycles;
	}

	if (cloanto_rom && (opcode & 0xF100) == 0x7100)
	{
		m68k_dreg(regs, (opcode >> 9) & 7) = static_cast<uae_s8>(opcode & 0xFF);
		m68k_incpc_normal(2);
		fill_prefetch();
		return 4;
	}

	if (opcode == 0x4E7B && inrom)
	{
		if (get_long(0x10) == 0)
		{
			notify_user(NUMSG_KS68020);
			uae_restart(&currprefs, -1, nullptr);
			m68k_setstopped(1);
			return 4;
		}
	}

#ifdef AUTOCONFIG
	if (opcode == 0xFF0D && inrt)
	{
		/* User-mode STOP replacement */
		m68k_setstopped(1);
		return 4;
	}

	if ((opcode & 0xF000) == 0xA000 && inrt)
	{
		/* Calltrap. */
		m68k_incpc_normal(2);
		m68k_handle_trap(opcode & 0xFFF);
		fill_prefetch();
		return 4;
	}
#endif

	if ((opcode & 0xF000) == 0xF000)
	{
		// Missing MMU or FPU cpSAVE/cpRESTORE privilege check
		if (privileged_copro_instruction(opcode))
		{
			Exception(8);
		}
		else
		{
			if (warned < 20)
			{
#ifdef DEBUGGER
				write_log(_T("B-Trap %04X at %08X -> %08X\n"), opcode, pc, get_long_debug(regs.vbr + 0x2c));
#endif
				warned++;
			}
			Exception(0xB);
		}
		// activate_debugger_new();
		return 4;
	}
	if ((opcode & 0xF000) == 0xA000)
	{
		if (warned < 20)
		{
#ifdef DEBUGGER
			write_log(_T("A-Trap %04X at %08X -> %08X\n"), opcode, pc, get_long_debug(regs.vbr + 0x28));
#endif
			warned++;
		}
		Exception(0xA);
		// activate_debugger_new();
		return 4;
	}
	if ((opcode & 0xFF00) == 0x7100)
	{
		/* $71xx is used both by ARAnyM EMULOPs and by Basilisk II's
		 * EMUL_OP mechanism: Basilisk patches the Mac ROM with $71xx
		 * opcodes and services them from its own illegal-instruction
		 * handler (vector 4). Falling through to Exception(4) below is
		 * therefore CORRECT and required - but it also means this path
		 * is red-hot while Basilisk runs, so the diagnostic must be
		 * capped or it floods the log and wrecks performance. */
		static int emulop_warned = 0;
		if (emulop_warned < 8)
		{
			write_log(_T("ARAnyM EMULOP %04X at %08X -> illegal instruction exception (Basilisk EMUL_OP? further messages suppressed after 8)\n"), opcode, pc);
			emulop_warned++;
		}
	}
	else if (opcode == 0x7300 || opcode == 0x7301)
	{
		static int natfeat_warned = 0;
		if (natfeat_warned < 8)
		{
			write_log(_T("ARAnyM NatFeat opcode %04X reached illegal handler at %08X\n"), opcode, pc);
			natfeat_warned++;
		}
	}
	if (warned < 20)
	{
#ifdef DEBUGGER
		write_log(_T("Illegal instruction: %04x at %08X -> %08X\n"), opcode, pc, get_long_debug(regs.vbr + 0x10));
#endif
		warned++;
		// activate_debugger_new();
	}

	/* PISTORM_CPU_DIAG=1: what will Exception(4) dispatch to? HDDriver's
	 * CPU probe (19 Oct 2026, 68000, JIT off) wrote its handler to $10 with
	 * move.l a3,$10.w, executed movec, and the exception went to TOS's
	 * default vector instead - so show vector 4 as the bank sees it, as the
	 * mirror holds it, and (JIT off, so the bus is quiet) as the real ST
	 * RAM holds it. One line per illegal instruction, capped. */
	if (ATARI_MFP_IACK_DIAG)
	{
		static int illg_diag;
		if (illg_diag < 16)
		{
			extern uae_u8 *natmem_offset;
			uae_u32 vbank = get_long(regs.vbr + 0x10);
			uae_u32 vmirr = do_get_mem_long((uae_u32 *)(natmem_offset + regs.vbr + 0x10));
			uae_u32 vbus = ((uae_u32)ps_read_16(regs.vbr + 0x10) << 16) | ps_read_16(regs.vbr + 0x12);
			write_log("[ILLG] %04X at %08X vbr=%08X vec4: bank=%08X mirror=%08X bus=%08X%s\n",
					  opcode, pc, regs.vbr, vbank, vmirr, vbus,
					  (vbank != vmirr || vbank != vbus) ? "  <-- DISAGREE" : "");
			illg_diag++;
		}
	}

	Exception(4);
	return 4;
}
void REGPARAM2 op_illg_noret(uae_u32 opcode)
{
	op_illg(opcode);
}

#ifdef CPUEMU_0

static bool mmu_op30_invea(uae_u32 opcode)
{
	int eamode = (opcode >> 3) & 7;
	int rreg = opcode & 7;

	// Dn, An, (An)+, -(An), immediate and PC-relative not allowed
	if (eamode == 0 || eamode == 1 || eamode == 3 || eamode == 4 || (eamode == 7 && rreg > 1))
		return true;
	return false;
}

static bool mmu_op30fake_pmove(uaecptr pc, uae_u32 opcode, uae_u16 next, uaecptr extra)
{
	int preg = (next >> 10) & 31;
	int rw = (next >> 9) & 1;
	int fd = (next >> 8) & 1;
	int unused = (next & 0xff);
	const TCHAR *reg = nullptr;
	uae_u32 otc = fake_tc_030;
	int siz;

	if (mmu_op30_invea(opcode))
		return true;
	// unused low 8 bits must be zeroed
	if (unused)
		return true;
	// read and fd set?
	if (rw && fd)
		return true;

	switch (preg)
	{
	case 0x10: // TC
		reg = _T("TC");
		siz = 4;
		if (rw)
			x_put_long(extra, fake_tc_030);
		else
			fake_tc_030 = x_get_long(extra);
		break;
	case 0x12: // SRP
		reg = _T("SRP");
		siz = 8;
		if (rw)
		{
			x_put_long(extra, fake_srp_030 >> 32);
			x_put_long(extra + 4, static_cast<uae_u32>(fake_srp_030));
		}
		else
		{
			fake_srp_030 = static_cast<uae_u64>(x_get_long(extra)) << 32;
			fake_srp_030 |= x_get_long(extra + 4);
		}
		break;
	case 0x13: // CRP
		reg = _T("CRP");
		siz = 8;
		if (rw)
		{
			x_put_long(extra, fake_crp_030 >> 32);
			x_put_long(extra + 4, static_cast<uae_u32>(fake_crp_030));
		}
		else
		{
			fake_crp_030 = static_cast<uae_u64>(x_get_long(extra)) << 32;
			fake_crp_030 |= x_get_long(extra + 4);
		}
		break;
	case 0x18: // MMUSR
		if (fd)
		{
			// FD must be always zero when MMUSR read or write
			return true;
		}
		reg = _T("MMUSR");
		siz = 2;
		if (rw)
			x_put_word(extra, fake_mmusr_030);
		else
			fake_mmusr_030 = x_get_word(extra);
		break;
	case 0x02: // TT0
		reg = _T("TT0");
		siz = 4;
		if (rw)
			x_put_long(extra, fake_tt0_030);
		else
			fake_tt0_030 = x_get_long(extra);
		break;
	case 0x03: // TT1
		reg = _T("TT1");
		siz = 4;
		if (rw)
			x_put_long(extra, fake_tt1_030);
		else
			fake_tt1_030 = x_get_long(extra);
		break;
	}

	if (!reg)
		return true;

#if MMUOP_DEBUG > 0
	{
		uae_u32 val;
		if (siz == 8)
		{
			uae_u32 val2 = x_get_long(extra);
			val = x_get_long(extra + 4);
			if (rw)
				write_log(_T("PMOVE %s,%08X%08X"), reg, val2, val);
			else
				write_log(_T("PMOVE %08X%08X,%s"), val2, val, reg);
		}
		else
		{
			if (siz == 4)
				val = x_get_long(extra);
			else
				val = x_get_word(extra);
			if (rw)
				write_log(_T("PMOVE %s,%08X"), reg, val);
			else
				write_log(_T("PMOVE %08X,%s"), val, reg);
		}
		write_log(_T(" PC=%08X\n"), pc);
	}
#endif
	/* cfg `mmu jit`: the layer translates from these registers */
	if (mmujit_enabled && !rw && preg != 0x18)
	{
		mmujit_set030(fake_tc_030, fake_tt0_030, fake_tt1_030, fake_srp_030, fake_crp_030);
		mmujit_update();
	}
	if ((currprefs.cs_mbdmac & 1) && currprefs.mbresmem_low.size > 0)
	{
		if (otc != fake_tc_030)
		{
			a3000_fakekick(fake_tc_030 & 0x80000000);
		}
	}
	return false;
}

static bool mmu_op30fake_ptest(uaecptr pc, uae_u32 opcode, uae_u16 next, uaecptr extra)
{
	int eamode = (opcode >> 3) & 7;
	int rreg = opcode & 7;
	int level = (next & 0x1C00) >> 10;
	int a = (next >> 8) & 1;

	if (mmu_op30_invea(opcode))
		return true;
	if (!level && a)
		return true;

#if MMUOP_DEBUG > 0
	TCHAR tmp[10];

	tmp[0] = 0;
	if ((next >> 8) & 1)
		_stprintf(tmp, _T(",A%d"), (next >> 4) & 15);
	write_log(_T("PTEST%c %02X,%08X,#%X%s PC=%08X\n"),
			  ((next >> 9) & 1) ? 'W' : 'R', (next & 15), extra, (next >> 10) & 7, tmp, pc);
#endif
	fake_mmusr_030 = 0;
	return false;
}

static bool mmu_op30fake_pload(uaecptr pc, uae_u32 opcode, uae_u16 next, uaecptr extra)
{
	int unused = (next & (0x100 | 0x80 | 0x40 | 0x20));

	if (mmu_op30_invea(opcode))
		return true;
	if (unused)
		return true;
	write_log(_T("PLOAD\n"));
	return false;
}

static bool mmu_op30fake_pflush(uaecptr pc, uae_u32 opcode, uae_u16 next, uaecptr extra)
{
	int flushmode = (next >> 8) & 31;
	int fc = next & 31;
	int mask = (next >> 5) & 3;
	int fc_bits = next & 0x7f;
	TCHAR fname[100];

	switch (flushmode)
	{
	case 0x00:
	case 0x02:
		return mmu_op30fake_pload(pc, opcode, next, extra);
	case 0x18:
		if (mmu_op30_invea(opcode))
			return true;
		_sntprintf(fname, sizeof fname, _T("FC=%x MASK=%x EA=%08x"), fc, mask, 0);
		break;
	case 0x10:
		_sntprintf(fname, sizeof fname, _T("FC=%x MASK=%x"), fc, mask);
		break;
	case 0x04:
		if (fc_bits)
			return true;
		_tcscpy(fname, _T("ALL"));
		break;
	default:
		return true;
	}
#if MMUOP_DEBUG > 0
	write_log(_T("PFLUSH %s PC=%08X\n"), fname, pc);
#endif
	if (mmujit_on)
		mmujit_update();
	return false;
}

// 68030 (68851) MMU instructions only
bool mmu_op30(uaecptr pc, uae_u32 opcode, uae_u16 extra, uaecptr extraa)
{
	int type = extra >> 13;
	int fline = 0;
	bool use_real_mmu = currprefs.mmu_model && !currprefs.cachesize;

#if CPU_MMU30_TRACE
	{
		static unsigned mmu30_log_count;
		if (mmu30_log_count < 16)
		{
			fprintf(stderr, "[MMU30] pc=%08X opcode=%04X extra=%04X extraa=%08X type=%d mmu_model=%d cachesize=%d real=%d\n",
					(unsigned)pc, (unsigned)opcode, (unsigned)extra, (unsigned)extraa,
					type, currprefs.mmu_model, currprefs.cachesize, use_real_mmu ? 1 : 0);
			mmu30_log_count++;
		}
	}
#endif

	switch (type)
	{
	case 0:
	case 2:
	case 3:
		if (use_real_mmu)
			fline = mmu_op30_pmove(pc, opcode, extra, extraa);
		else
			fline = mmu_op30fake_pmove(pc, opcode, extra, extraa);
		break;
	case 1:
		if (use_real_mmu)
			fline = mmu_op30_pflush(pc, opcode, extra, extraa);
		else
			fline = mmu_op30fake_pflush(pc, opcode, extra, extraa);
		break;
	case 4:
		if (use_real_mmu)
			fline = mmu_op30_ptest(pc, opcode, extra, extraa);
		else
			fline = mmu_op30fake_ptest(pc, opcode, extra, extraa);
		break;
	}
	if (fline > 0)
	{
		m68k_setpc(pc);
		op_illg(opcode);
	}
	return fline != 0;
}

/* check if an address matches a ttr */
static int fake_mmu_do_match_ttr(uae_u32 ttr, uaecptr addr, bool super)
{
	if (ttr & MMU_TTR_BIT_ENABLED)
	{ /* TTR enabled */
		uae_u8 msb, mask;

		msb = ((addr ^ ttr) & MMU_TTR_LOGICAL_BASE) >> 24;
		mask = (ttr & MMU_TTR_LOGICAL_MASK) >> 16;

		if (!(msb & ~mask))
		{

			if ((ttr & MMU_TTR_BIT_SFIELD_ENABLED) == 0)
			{
				if (((ttr & MMU_TTR_BIT_SFIELD_SUPER) == 0) != (super == 0))
				{
					return TTR_NO_MATCH;
				}
			}

			return (ttr & MMU_TTR_BIT_WRITE_PROTECT) ? TTR_NO_WRITE : TTR_OK_MATCH;
		}
	}
	return TTR_NO_MATCH;
}

static int fake_mmu_match_ttr(uaecptr addr, bool super, bool data)
{
	int res;

	if (data)
	{
		res = fake_mmu_do_match_ttr(regs.dtt0, addr, super);
		if (res == TTR_NO_MATCH)
			res = fake_mmu_do_match_ttr(regs.dtt1, addr, super);
	}
	else
	{
		res = fake_mmu_do_match_ttr(regs.itt0, addr, super);
		if (res == TTR_NO_MATCH)
			res = fake_mmu_do_match_ttr(regs.itt1, addr, super);
	}
	return res;
}

// 68040+ MMU instructions only
void mmu_op(uae_u32 opcode, uae_u32 extra)
{
	if (currprefs.mmu_model)
	{
		mmu_op_real(opcode, extra);
		return;
	}
#if MMUOP_DEBUG > 1
	write_log(_T("mmu_op %04X PC=%08X\n"), opcode, m68k_getpc());
#endif
	if ((opcode & 0xFE0) == 0x0500)
	{
		/* PFLUSH */
		regs.mmusr = 0;
		if (mmujit_on)
			mmujit_update();      /* cfg `mmu jit`: drop cached translations */
#if MMUOP_DEBUG > 0
		write_log(_T("PFLUSH\n"));
#endif
		return;
	}
	else if ((opcode & 0x0FD8) == 0x0548)
	{
		if (currprefs.cpu_model < 68060)
		{ /* PTEST not in 68060 */
			/* PTEST */
			int regno = opcode & 7;
			uae_u32 addr = m68k_areg(regs, regno);
			bool write = (opcode & 32) == 0;
			bool super = (regs.dfc & 4) != 0;
			bool data = (regs.dfc & 3) != 2;

			regs.mmusr = 0;
			if (fake_mmu_match_ttr(addr, super, data) != TTR_NO_MATCH)
			{
				regs.mmusr = MMU_MMUSR_T | MMU_MMUSR_R;
			}
			regs.mmusr |= addr & 0xfffff000;
#if MMUOP_DEBUG > 0
			write_log(_T("PTEST%c %08x\n"), write ? 'W' : 'R', addr);
#endif
			return;
		}
	}
	else if ((opcode & 0x0FB8) == 0x0588)
	{
		/* PLPA */
		if (currprefs.cpu_model == 68060)
		{
			int regno = opcode & 7;
			uae_u32 addr = m68k_areg(regs, regno);
			int write = (opcode & 0x40) == 0;
			bool data = (regs.dfc & 3) != 2;
			bool super = (regs.dfc & 4) != 0;

			if (fake_mmu_match_ttr(addr, super, data) == TTR_NO_MATCH)
			{
				m68k_areg(regs, regno) = mmujit_on
					? mmujit_plpa(addr, super, data, write) : addr;
			}
#if MMUOP_DEBUG > 0
			write_log(_T("PLPA\n"));
#endif
			return;
		}
	}
#if MMUOP_DEBUG > 0
	write_log(_T("Unknown MMU OP %04X\n"), opcode);
#endif
	m68k_setpc_normal(m68k_getpc() - 2);
	op_illg(opcode);
}

#endif

static void do_trace()
{
	if (regs.stopped)
	{
		return;
	}
	// need to store PC because of branch instructions
	regs.trace_pc = m68k_getpc();
	if (regs.t0 && !regs.t1 && currprefs.cpu_model >= 68020)
	{
		// this is obsolete
		return;
	}
	if (regs.t1)
	{
		activate_trace();
	}
}

static void int_request_do(bool i6)
{
	if (i6)
	{
		if (currprefs.cs_compatible == CP_DRACO || currprefs.cs_compatible == CP_CASABLANCA)
		{
#ifdef WITH_DRACO
			draco_ext_interrupt(true);
#endif
		}
		else
		{
			INTREQ_f(0x8000 | 0x2000);
		}
	}
	else
	{
		if (currprefs.cs_compatible == CP_DRACO || currprefs.cs_compatible == CP_CASABLANCA)
		{
#ifdef WITH_DRACO
			draco_ext_interrupt(false);
#endif
		}
		else
		{
			INTREQ_f(0x8000 | 0x0008);
		}
	}
}

#ifdef AMIGA_
static void check_uae_int_request(void)
{
	bool irq2 = false;
	bool irq6 = false;
	if (atomic_and(&uae_interrupt, 0))
	{
		for (int i = 0; i < IRQ_SOURCE_MAX; i++)
		{
			if (!irq2 && uae_interrupts2[i])
			{
				uae_atomic v = atomic_and(&uae_interrupts2[i], 0);
				if (v)
				{
					int_request_do(false);
					irq2 = true;
				}
			}
			if (!irq6 && uae_interrupts6[i])
			{
				uae_atomic v = atomic_and(&uae_interrupts6[i], 0);
				if (v)
				{
					int_request_do(true);
					irq6 = true;
				}
			}
		}
	}
	if (uae_int_requested)
	{
		if (!irq2 && (uae_int_requested & 0x00ff))
		{
			int_request_do(false);
			irq2 = true;
		}
		if (!irq6 && (uae_int_requested & 0xff00))
		{
			int_request_do(true);
			irq6 = true;
		}
		if (uae_int_requested & 0xff0000)
		{
#ifdef WITH_PPC
			if (!cpuboard_is_ppcboard_irq())
			{
#endif
				atomic_and(&uae_int_requested, ~0x010000);
#ifdef WITH_PPC
			}
#endif
		}
	}
	if (irq2 || irq6)
	{
		doint();
	}
}
#endif

void safe_interrupt_set(int num, int id, bool i6)
{
	if (!is_mainthread())
	{
		set_special_exter(SPCFLAG_UAEINT);
		volatile uae_atomic *p;
		if (i6)
			p = &uae_interrupts6[num];
		else
			p = &uae_interrupts2[num];
		atomic_or(p, 1 << id);
		atomic_or(&uae_interrupt, 1);
	}
	else
	{
		if (currprefs.cs_compatible == CP_DRACO || currprefs.cs_compatible == CP_CASABLANCA)
		{
#ifdef WITH_DRACO
			draco_ext_interrupt(i6);
#endif
		}
		else
		{
			int inum = i6 ? 13 : 3;
			uae_u16 v = 1 << inum;
			if (currprefs.cpu_cycle_exact || currprefs.cpu_compatible)
			{
				INTREQ_INT(inum, 0);
			}
			else if (!(intreq & v))
			{
				INTREQ_0(0x8000 | v);
			}
		}
	}
}

int cpu_sleep_millis(int ms)
{
	int ret = 0;
#ifdef WITH_PPC
	int state = ppc_state;
	if (state)
		uae_ppc_spinlock_release();
#endif
#if defined(WITH_X86) || defined(AMIBERRY)
	//	if (x86_turbo_on) {
	//		execute_other_cpu(read_processor_time() + vsynctimebase / 20);
	//	} else {
	ret = sleep_millis_main(ms);
//	}
#endif
#ifdef WITH_PPC
	if (state)
		uae_ppc_spinlock_get();
#endif
	return ret;
}

#define PPC_HALTLOOP_SCANLINES 25
// ppc_cpu_idle
// 0 = busy
// 1-9 = wait, levels
// 10 = max wait

static bool haltloop_do(int vsynctimeline, frame_time_t rpt_end, int lines)
{
	int ovpos = vpos;
	while (lines-- >= 0)
	{
		ovpos = vpos;
		while (ovpos == vpos)
		{
			x_do_cycles(8 * CYCLE_UNIT);
			unset_special(SPCFLAG_UAEINT);
			// check_uae_int_request();
#ifdef WITH_PPC
			ppc_interrupt(intlev());
			uae_ppc_execute_check();
#endif
			if (regs.spcflags & (SPCFLAG_BRK | SPCFLAG_MODE_CHANGE))
			{
				if (regs.spcflags & SPCFLAG_BRK)
				{
					unset_special(SPCFLAG_BRK);
#ifdef DEBUGGER
					if (debugging)
						debug();
#endif
				}
				return true;
			}
		}

		// sync chipset with real time
		for (;;)
		{
			// check_uae_int_request();
#ifdef WITH_PPC
			ppc_interrupt(intlev());
			uae_ppc_execute_check();
#endif
			if (event_wait)
				break;
			frame_time_t d = read_processor_time() - rpt_end;
			if (d < -2 * vsynctimeline || d >= 0)
				break;
		}
	}
	return false;
}

static bool haltloop()
{
#ifdef WITH_PPC
	if (regs.halted < 0)
	{
		int rpt_end = 0;
		int ovpos = vpos;

		while (regs.halted)
		{
			int vsynctimeline = static_cast<int>(vsynctimebase / (maxvpos_display + 1));
			int lines;
			frame_time_t rpt_scanline = read_processor_time();
			frame_time_t rpt_end = rpt_scanline + vsynctimeline;

			// See expansion handling.
			// Dialog must be opened from main thread.
			if (regs.halted == -2)
			{
				regs.halted = -1;
				notify_user(NUMSG_UAEBOOTROM_PPC);
			}

			if (currprefs.ppc_cpu_idle)
			{

				int maxlines = 100 - (currprefs.ppc_cpu_idle - 1) * 10;
				int i;

				event_wait = false;
				for (i = 0; i < ev_max; i++)
				{
					if (i == ev_audio)
						continue;
					if (!eventtab[i].active)
						continue;
					if (eventtab[i].evtime - currcycle < maxlines * maxhpos * CYCLE_UNIT)
						break;
				}
				if (currprefs.ppc_cpu_idle >= 10 || (i == ev_max && vpos > 0 && vpos < maxvpos - maxlines))
				{
					cpu_sleep_millis(1);
				}
				check_uae_int_request();
				uae_ppc_execute_check();

				lines = static_cast<int>(read_processor_time() - rpt_scanline) / vsynctimeline + 1;
			}
			else
			{

				event_wait = true;
				lines = 0;
			}

			if (lines > maxvpos / 2)
				lines = maxvpos / 2;

			if (haltloop_do(vsynctimeline, rpt_end, lines))
				return true;
		}
	}
	else
	{
#endif
		while (regs.halted)
		{
			static int prevvpos;
			if (vpos == 0 && prevvpos)
			{
				prevvpos = 0;
				cpu_sleep_millis(8);
			}
			if (vpos)
				prevvpos = 1;
			x_do_cycles(8 * CYCLE_UNIT);

			if (regs.spcflags)
			{
				if ((regs.spcflags & (SPCFLAG_BRK | SPCFLAG_MODE_CHANGE)))
					return true;
			}
		}
#ifdef WITH_PPC
	}
#endif

	return false;
}

#ifdef WITH_PPC
static bool uae_ppc_poll_check_halt()
{
	if (regs.halted)
	{
		if (haltloop())
			return true;
	}
	return false;
}
#endif

// check if interrupt active
static int time_for_interrupt()
{
	return 0; // cryptodad ints use g_irq

	int ipl = get_ipl();
	if (ipl > regs.intmask || ipl == 7)
	{
		return ipl;
	}
	return 0;
}

// ipl check mid next memory cycle
void ipl_fetch_next_pre()
{
	ipl_fetch_next();
	regs.ipl_evt_pre = get_cycles();
	regs.ipl_evt_pre_mode = 1;
}

void ipl_fetch_now_pre()
{
	ipl_fetch_now();
	regs.ipl_evt_pre = get_cycles();
	regs.ipl_evt_pre_mode = 0;
}

// ipl check was early enough, interrupt possible after current instruction
void ipl_fetch_now()
{
	evt_t c = get_cycles();

	regs.ipl_evt = c;
	regs.ipl[0] = regs.ipl_pin;
	regs.ipl[1] = 0;
}

// ipl check max 4 cycles before end of instruction.
// interrupt starts after current instruction if IPL was changed earlier.
// if not early enough: interrupt starts after following instruction.
void ipl_fetch_next()
{
	evt_t c = get_cycles();

	evt_t cd = c - regs.ipl_pin_change_evt;
	evt_t cdp = c - regs.ipl_pin_change_evt_p;
	if (cd >= cpuipldelay4)
	{
		regs.ipl[0] = regs.ipl_pin;
		regs.ipl[1] = 0;
	}
	else if (cdp >= cpuipldelay2)
	{
		regs.ipl[0] = regs.ipl_pin_p;
		regs.ipl[1] = 0;
	}
	else
	{
		regs.ipl[1] = regs.ipl_pin;
	}
}

void intlev_load()
{
	return; // cryptodad not for ATARI
	 if (m68k_accurate_ipl) {
		ipl_fetch_now();
	 }
	 doint();
}

static void update_ipl(int ipl)
{
	return; // cryptodad not for ATARI

	evt_t c = get_cycles();
	regs.ipl_pin_change_evt_p = regs.ipl_pin_change_evt;
	regs.ipl_pin_p = regs.ipl_pin;
	regs.ipl_pin_change_evt = c;
	regs.ipl_pin = ipl;
	if (m68k_accurate_ipl)
	{
		// check if 68000/010 interrupt was detected mid memory access,
		// 2 cycles from start of memory cycle
		if (ipl > 0 && c == regs.ipl_evt_pre + cpuipldelay2)
		{
			if (regs.ipl_evt_pre_mode)
			{
				ipl_fetch_next();
			}
			else
			{
				ipl_fetch_now();
			}
		}
	}
#ifdef DEBUGGER
	if (debug_dma)
	{
		record_dma_ipl();
	}
#endif
}

#ifdef AMIGA_
static void doint_delayed(uae_u32 v)
{
	update_ipl(v);
}
#endif

#ifdef AMIGA_
void doint()
{
#ifdef WITH_PPC
	if (ppc_state)
	{
		if (!ppc_interrupt(intlev()))
			return;
	}
#endif
	int ipl = intlev();

	if (regs.ipl_pin != ipl)
	{

		// Paula does low to high IPL changes about 1.5 CPU clocks later than high to low.
		// -> CPU detects IPL change 1 CCK later if any IPL pin has high to low transition.
		// (In real world IPL is active low and delay is added if 0 to 1 transition)
		if (currprefs.cs_ipldelay && m68k_accurate_ipl && regs.ipl_pin >= 0 && ipl >= 0 && (((regs.ipl_pin & 1) && !(ipl & 1)) || ((regs.ipl_pin & 2) && !(ipl & 2)) || ((regs.ipl_pin & 4) && !(ipl & 4))))
		{
			event2_newevent_xx(-1, CYCLE_UNIT, ipl, doint_delayed);
			return;
		}

		update_ipl(ipl);
	}

	if (m68k_interrupt_delay)
	{
		if (!m68k_accurate_ipl && regs.ipl_pin > regs.intmask)
		{
			set_special(SPCFLAG_DOINT);
		}
		return;
	}

	if (regs.ipl_pin > regs.intmask || currprefs.cachesize)
	{
		if (currprefs.cpu_compatible && currprefs.cpu_model < 68020)
			set_special(SPCFLAG_INT);
		else
			set_special(SPCFLAG_DOINT);
	}
}
#endif

static void check_debugger()
{
	if (regs.spcflags & SPCFLAG_BRK)
	{
		unset_special(SPCFLAG_BRK);
#ifdef DEBUGGER
		if (debugging)
		{
			debug();
		}
#endif
	}
}

static void debug_cpu_stop()
{
#ifdef DEBUGGER
	record_dma_event(DMA_EVENT_CPUSTOP);
	if (time_for_interrupt())
	{
		record_dma_event(DMA_EVENT_CPUSTOPIPL);
	}
#endif
}

extern "C" void jit_cpu_reset(void);
static int do_specialties(int cycles)
{
	uae_atomic spcflags = regs.spcflags;

	if (spcflags & SPCFLAG_MODE_CHANGE)
		return 1;

	while (spcflags & SPCFLAG_CPUINRESET)
	{
		cpu_halt_clear();
		x_do_cycles(4 * CYCLE_UNIT);
		spcflags = regs.spcflags;
		if (!(spcflags & SPCFLAG_CPUINRESET) || (spcflags & SPCFLAG_BRK) || (spcflags & SPCFLAG_MODE_CHANGE))
		{
			break;
		}
	}

	if (spcflags & SPCFLAG_CHECK)
	{

		if (regs.halted)
		{
			if (regs.halted == CPU_HALT_ACCELERATOR_CPU_FALLBACK)
			{
				return 1;
			}
			unset_special(SPCFLAG_CHECK);
			if (haltloop())
				return 1;
		}
		if (m68k_reset_delay)
		{
			int vsynccnt = 60;
			int vsyncstate = -1;
			while (vsynccnt > 0 && !quit_program)
			{
				x_do_cycles(8 * CYCLE_UNIT);
				spcflags = regs.spcflags;
				if (vsync_counter != vsyncstate)
				{
					vsyncstate = vsync_counter;
					vsynccnt--;
				}
			}
		}
		m68k_reset_delay = false;
		unset_special(SPCFLAG_CHECK);
	}

#ifdef ACTION_REPLAY
	uaecptr pc = m68k_getpc();
#ifdef ACTION_REPLAY_HRTMON
	if ((spcflags & SPCFLAG_ACTION_REPLAY) && hrtmon_flag != ACTION_REPLAY_INACTIVE)
	{
		int isinhrt = pc >= hrtmem_start && pc < hrtmem_start + hrtmem_size;
		/* exit from HRTMon? */
		if (hrtmon_flag == ACTION_REPLAY_ACTIVE && !isinhrt)
			hrtmon_hide();
		/* HRTMon breakpoint? (not via IRQ7) */
		if (hrtmon_flag == ACTION_REPLAY_IDLE && isinhrt)
			hrtmon_breakenter();
		if (hrtmon_flag == ACTION_REPLAY_ACTIVATE)
			hrtmon_enter();
	}
#endif
	if ((spcflags & SPCFLAG_ACTION_REPLAY) && action_replay_flag != ACTION_REPLAY_INACTIVE)
	{
		/*if (action_replay_flag == ACTION_REPLAY_ACTIVE && !is_ar_pc_in_rom ())*/
		/*	write_log (_T("PC:%p\n"), m68k_getpc ());*/

		if (action_replay_flag == ACTION_REPLAY_ACTIVATE || action_replay_flag == ACTION_REPLAY_DORESET)
			action_replay_enter();
		if ((action_replay_flag == ACTION_REPLAY_HIDE || action_replay_flag == ACTION_REPLAY_ACTIVE) && !is_ar_pc_in_rom())
		{
			action_replay_hide();
			unset_special(SPCFLAG_ACTION_REPLAY);
		}
		if (action_replay_flag == ACTION_REPLAY_WAIT_PC)
		{
			/*write_log (_T("Waiting for PC: %p, current PC= %p\n"), wait_for_pc, m68k_getpc ());*/
			if (pc == wait_for_pc)
			{
				action_replay_flag = ACTION_REPLAY_ACTIVATE; /* Activate after next instruction. */
			}
		}
	}
#endif

#ifdef JIT
	if (spcflags & SPCFLAG_END_COMPILE)
	{
		unset_special(SPCFLAG_END_COMPILE);
	}
#endif

#ifndef PISTORM_ATARI
	while ((spcflags & SPCFLAG_BLTNASTY) && dmaen(DMA_BLITTER) && cycles > 0 && ((currprefs.waiting_blits && currprefs.cpu_model >= 68020) || !currprefs.blitter_cycle_exact))
	{
		int c = blitnasty();
		if (c < 0)
		{
			break;
		}
		else if (c > 0)
		{
			cycles -= c * CYCLE_UNIT * 2;
			if (cycles < CYCLE_UNIT)
				cycles = 0;
		}
		else
		{
			c = 4;
		}
		x_do_cycles(c * CYCLE_UNIT);
		spcflags = regs.spcflags;
#ifdef WITH_PPC
		if (ppc_state)
		{
			if (uae_ppc_poll_check_halt())
				return true;
			uae_ppc_execute_check();
		}
#endif
	}
#endif

#ifndef PISTORM_ATARI
	if (spcflags & SPCFLAG_CPU_SLOW)
	{

		evt_t c = get_cck_cycles();
		int cnt = 0;
		while (regs.spcflags == SPCFLAG_CPU_SLOW && c == get_cck_cycles())
		{
			x_do_cycles(4 * CYCLE_UNIT);
			cnt++;
		}
		unset_special(SPCFLAG_CPU_SLOW);
	}
#endif

	if (spcflags & SPCFLAG_MMURESTART)
	{
		// can't have interrupt when 040/060 CPU reruns faulted instruction
		unset_special(SPCFLAG_MMURESTART);

		if (spcflags & SPCFLAG_TRACE)
		{
			do_trace();
		}
	}
	else
	{

		extern volatile uint8_t g_irq;
		extern volatile uint8_t g_buserr;

		if (spcflags & SPCFLAG_DOTRACE)
		{
			Exception(9);
		}

		if (spcflags & SPCFLAG_TRAP)
		{
			unset_special(SPCFLAG_TRAP);
			Exception(3);
		}

		if (spcflags & SPCFLAG_TRACE)
		{
			do_trace();
		}

		//if (spcflags & SPCFLAG_UAEINT)
		//{
			// check_uae_int_request();
		//	unset_special(SPCFLAG_UAEINT);
		//}

		// if (m68k_interrupt_delay && m68k_accurate_ipl) {
		//	printf ("INT path 1\n");
		//	int ipl = time_for_interrupt();
		//	if (ipl) {
		//		unset_special(SPCFLAG_INT);
		//		do_interrupt(ipl);
		//	}
		// } else
		//{
		/* Non-Atari cores still use the UAE special-flag interrupt route.
		 * Atari consumes intlev() directly after a block/instruction instead. */
#ifdef PISTORM_ATARI
		if (spcflags & (SPCFLAG_DOINT | SPCFLAG_INT))
		{
#if (0)
			unset_special (SPCFLAG_DOINT | SPCFLAG_INT);

			uint8_t irq = g_irq;
			regs.ipl_pin = irq;

			if (irq > regs.intmask) {
				if (regs.stopped) {
					//printf ("[STOPPED] irq %d, intmask %d, stopped %d\n", irq, regs.intmask, regs.stopped);
					m68k_resumestopped ();
				}

				do_interrupt (irq);
			}
			else if (irq) {
				g_irq = 0;
				regs.ipl_pin = 0;
			}
			regs.lastipl = irq;
#else
			
				//int intr = g_irq;//intlev();
				unset_special(SPCFLAG_INT | SPCFLAG_DOINT);
				
				//if (intr > regs.intmask || (intr == 7 && intr > regs.lastipl)) {
				//if (g_irq > g_intmask || (g_irq == 7 && g_irq > regs.lastipl)) {
				//	printf ("[INTMASK] regs.intmask %d, g_intmask %d, g_irq %d\n", regs.intmask, g_intmask, g_irq);
				//	regs.ipl_pin = g_irq;
				//	do_interrupt (g_irq);
			
				//regs.lastipl = intr;
			
#endif
			
		}
#endif
/*
		if (spcflags & SPCFLAG_INT)
		{
			unset_special(SPCFLAG_INT);
			//set_special (SPCFLAG_DOINT);
			printf ("[INT] got special flag - unexpected - irq %d, intmask %d, stopped %d\n", g_irq, regs.intmask, regs.stopped);
		}

		if (spcflags & SPCFLAG_DOINT)
		{
			unset_special(SPCFLAG_DOINT);
			//set_special (SPCFLAG_INT);
			printf ("[DOINT] got special flag - unexpected - irq %d, intmask %d, stopped %d\n", g_irq, regs.intmask, regs.stopped);
		}
*/
	}

	if (spcflags & SPCFLAG_BRK)
	{
		unset_special(SPCFLAG_BRK);
#ifdef DEBUGGER
		if (debugging)
		{
			debug();
		}
#endif
	}

	return 0;
}

// static uae_u32 pcs[1000];

#if DEBUG_CD32CDTVIO

static uae_u32 cd32nextpc, cd32request;

static void out_cd32io2(void)
{
	uae_u32 request = cd32request;
	write_log(_T("%08x returned\n"), request);
	// write_log (_T("ACTUAL=%d ERROR=%d\n"), get_long (request + 32), get_byte (request + 31));
	cd32nextpc = 0;
	cd32request = 0;
}

static void out_cd32io(uae_u32 pc)
{
	TCHAR out[100];
	int ioreq = 0;
	uae_u32 request = m68k_areg(regs, 1);

	if (pc == cd32nextpc)
	{
		out_cd32io2();
		return;
	}
	out[0] = 0;
	switch (pc)
	{
	case 0xe57cc0:
	case 0xf04c34:
		_stprintf(out, _T("opendevice"));
		break;
	case 0xe57ce6:
	case 0xf04c56:
		_stprintf(out, _T("closedevice"));
		break;
	case 0xe57e44:
	case 0xf04f2c:
		_stprintf(out, _T("beginio"));
		ioreq = 1;
		break;
	case 0xe57ef2:
	case 0xf0500e:
		_stprintf(out, _T("abortio"));
		ioreq = -1;
		break;
	}
	if (out[0] == 0)
		return;
	if (cd32request)
		write_log(_T("old request still not returned!\n"));
	cd32request = request;
	cd32nextpc = get_long(m68k_areg(regs, 7));
	write_log(_T("%s A1=%08X\n"), out, request);
	if (ioreq)
	{
		static int cnt = 0;
		int cmd = get_word(request + 28);
#if 0
		if (cmd == 33) {
			uaecptr data = get_long (request + 40);
			write_log (_T("CD_CONFIG:\n"));
			for (int i = 0; i < 16; i++) {
				write_log (_T("%08X=%08X\n"), get_long (data), get_long (data + 4));
				data += 8;
			}
		}
#endif
#if 0
		if (cmd == 37) {
			cnt--;
			if (cnt <= 0)
				activate_debugger ();
		}
#endif
		write_log(_T("CMD=%d DATA=%08X LEN=%d %OFF=%d PC=%x\n"),
				  cmd, get_long(request + 40),
				  get_long(request + 36), get_long(request + 44), M68K_GETPC);
	}
	if (ioreq < 0)
		; // activate_debugger ();
}

#endif

#ifndef CPUEMU_11

static void m68k_run_1(void)
{
}

#else

/* It's really sad to have two almost identical functions for this, but we
do it all for performance... :(
This version emulates 68000's prefetch "cache" */
static void m68k_run_1()
{
	struct regstruct *r = &regs;
	bool exit = false;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
			while (!exit)
			{
#ifdef PISTORM_ATARI
				/* Same treatment as m68k_run_2_000: this fork delivers
				 * interrupts by calling intlev() from the run loop (the
				 * do_specialties SPCFLAG route is compiled out for
				 * Atari). Without this the compat core executed
				 * flawlessly but NO interrupt was ever taken - hz_200
				 * stayed at zero and TOS 2.06 hung at the logo inside a
				 * disk-poll whose timeout needs Timer C to tick. */
				if (regs.stopped)
				{
					do_cycles_stop(4);
					intlev();
					if (r->spcflags)
					{
						if (do_specialties(0))
							exit = true;
					}
					regs.ipl[0] = regs.ipl_pin;
					continue;
				}
#endif
				r->opcode = r->ir;

				count_instr(r->opcode);

#if DEBUG_CD32CDTVIO
				out_cd32io(m68k_getpc());
#endif

#if 0
				int pc = m68k_getpc ();
				if (pc == 0xdff002)
					write_log (_T("hip\n"));
				if (pc != pcs[0] && (pc < 0xd00000 || pc > 0x1000000)) {
					memmove (pcs + 1, pcs, 998 * 4);
					pcs[0] = pc;
					//write_log (_T("%08X-%04X "), pc, r->opcode);
				}
#endif
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif
				r->instruction_pc = m68k_getpc();
#if CPU_PC_RING
				{
					unsigned slot = pistorm_pc_ring_i;
					pistorm_pc_ring_push(r->instruction_pc);   /* compat core too */
					pistorm_compat_op(slot, r->instruction_pc, (uae_u16)r->opcode);
				}
				if (__builtin_expect(r->opcode == 0, 0))
					pistorm_pc_ring_zero_slide(r->instruction_pc);
#endif
				cpu_cycles = (*cpufunctbl[r->opcode])(r->opcode) & 0xffff;
				if (!regs.loop_mode)
					regs.ird = regs.opcode;
#ifdef PISTORM_ATARI
				/* THE ST'S 4-CYCLE BUS GRID (PISTORM_ROUND4=0: off). On an
				 * ST every 68000 bus cycle starts on a 4-clock boundary (the
				 * MMU/GLUE hold it off otherwise), so an instruction whose
				 * length is not a multiple of 4 costs the next one the
				 * difference: dbra taken is 10 clocks on paper and 12 on an
				 * ST, lsl.l by an odd count 8+2n -> the next multiple of 4.
				 * This core counts the paper figure. Measured in Hatari with
				 * the regression suite's first CPU test, a dbra loop: 6675
				 * kHz where the paper says 8000. Delay loops are built from
				 * exactly these instructions: Turrican II's lower border
				 * (12 Nov 2026) pads with lsl.l and dbra between its counter
				 * read and its 60 Hz write, which Hatari lands at line 199
				 * cycle 420 in every frame and we landed at 384-392, 8 clocks
				 * past the line end it must stay behind. Each instruction is
				 * rounded up to a multiple of 4 (Hatari's long-standing
				 * rule; the rare "pairing" cases that save 4 are not
				 * modelled). */
				{
					static int round4 = -1;
					if (round4 < 0) {
						const char *e = getenv("PISTORM_ROUND4");
						round4 = !(e && *e == '0');
					}
					if (round4) {
						const int g = 4 * (CYCLE_UNIT / 2);
						cpu_cycles = (cpu_cycles + g - 1) / g * g;
					}
				}
#endif
				cpu_cycles = adjust_cycles(cpu_cycles);
				do_cycles(cpu_cycles);
				regs.instruction_cnt++;
				atari_serial_irq_poll();
#ifdef PISTORM_ATARI
				intlev();          /* the fork's interrupt delivery */
#endif
				if (r->spcflags || regs.ipl[0] > 0)
				{
					if (do_specialties(cpu_cycles))
						exit = true;
				}
				regs.ipl[0] = regs.ipl_pin;
				if (!currprefs.cpu_compatible || (currprefs.cpu_cycle_exact && currprefs.cpu_model <= 68010))
					exit = true;
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(cpu_cycles))
					exit = true;
			}
			regs.ipl[0] = regs.ipl[1] = regs.ipl_pin;
		}
		ENDTRY
	}
}

#endif /* CPUEMU_11 */

#ifndef CPUEMU_13

static void m68k_run_1_ce(void)
{
}

#else

/* cycle-exact m68k_run () */

static void m68k_run_1_ce()
{
	struct regstruct *r = &regs;
	bool first = true;
	bool exit = false;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
			if (first)
			{
				if (cpu_tracer < 0)
				{
					memcpy(&r->regs, &cputrace.regs, 16 * sizeof(uae_u32));
					r->ir = cputrace.ir;
					r->irc = cputrace.irc;
					r->ird = cputrace.ird;
					r->sr = cputrace.sr;
					r->usp = cputrace.usp;
					r->isp = cputrace.isp;
					r->intmask = cputrace.intmask;
					r->stopped = cputrace.stopped;
					r->read_buffer = cputrace.read_buffer;
					r->write_buffer = cputrace.write_buffer;
					m68k_setpc(cputrace.pc);
					if (!r->stopped)
					{
						if (cputrace.state > 1)
						{
							write_log(_T("CPU TRACE: EXCEPTION %d\n"), cputrace.state);
							Exception(cputrace.state);
						}
						else if (cputrace.state == 1)
						{
							write_log(_T("CPU TRACE: %04X\n"), cputrace.opcode);
							(*cpufunctbl_noret[cputrace.opcode])(cputrace.opcode);
						}
					}
					else
					{
						write_log(_T("CPU TRACE: STOPPED\n"));
					}
					set_cpu_tracer(false);
					goto cont;
				}
				set_cpu_tracer(false);
				first = false;
			}

			while (!exit)
			{
				r->opcode = r->ir;

#if DEBUG_CD32CDTVIO
				out_cd32io(m68k_getpc());
#endif
				if (cpu_tracer)
				{
					memcpy(&cputrace.regs, &r->regs, 16 * sizeof(uae_u32));
					cputrace.opcode = r->opcode;
					cputrace.ir = r->ir;
					cputrace.irc = r->irc;
					cputrace.ird = r->ird;
					cputrace.sr = r->sr;
					cputrace.usp = r->usp;
					cputrace.isp = r->isp;
					cputrace.intmask = r->intmask;
					cputrace.stopped = r->stopped;
					cputrace.read_buffer = r->read_buffer;
					cputrace.write_buffer = r->write_buffer;
					cputrace.state = 1;
					cputrace.pc = m68k_getpc();
					cputrace.startcycles = get_cycles();
					cputrace.memoryoffset = 0;
					cputrace.cyclecounter = cputrace.cyclecounter_pre = cputrace.cyclecounter_post = 0;
					cputrace.readcounter = cputrace.writecounter = 0;
				}

				if (inputrecord_debug & 4)
				{
					if (input_record > 0)
						inprec_recorddebug_cpu(1, r->opcode);
					else if (input_play > 0)
						inprec_playdebug_cpu(1, r->opcode);
				}

#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif

				r->instruction_pc = m68k_getpc();
#ifdef DEBUGGER
				if (debug_dma)
				{
					record_dma_event_data(DMA_EVENT_CPUINS, r->opcode);
				}
#endif

				(*cpufunctbl_noret[r->opcode])(r->opcode);
				if (!regs.loop_mode)
					regs.ird = regs.opcode;
				regs.instruction_cnt++;
				wait_memory_cycles();
				if (cpu_tracer)
				{
					cputrace.state = 0;
				}
			cont:
				if (cputrace.needendcycles)
				{
					cputrace.needendcycles = 0;
					write_log(_T("STARTCYCLES=%016llx ENDCYCLES=%016llx\n"), cputrace.startcycles, get_cycles());
#ifdef DEBUGGER
					log_dma_record();
#endif
				}

				atari_serial_irq_poll();
				if (r->spcflags || regs.ipl[0] > 0)
				{
					if (do_specialties(0))
						exit = true;
				}

				regs.ipl[0] = regs.ipl[1];
				regs.ipl[1] = 0;

				if (!currprefs.cpu_cycle_exact || currprefs.cpu_model > 68010)
					exit = true;
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(0))
					exit = true;
			}
		}
		ENDTRY
	}
}

#endif

#if defined(CPUEMU_20) && defined(JIT)
// emulate simple prefetch
static uae_u16 get_word_020_prefetchf(uae_u32 pc)
{
	if (pc == regs.prefetch020addr)
	{
		uae_u16 v = regs.prefetch020[0];
		regs.prefetch020[0] = regs.prefetch020[1];
		regs.prefetch020[1] = regs.prefetch020[2];
		regs.prefetch020[2] = x_get_word(pc + 6);
		regs.prefetch020addr += 2;
		return v;
	}
	else if (pc == regs.prefetch020addr + 2)
	{
		uae_u16 v = regs.prefetch020[1];
		regs.prefetch020[0] = regs.prefetch020[2];
		regs.prefetch020[1] = x_get_word(pc + 4);
		regs.prefetch020[2] = x_get_word(pc + 6);
		regs.prefetch020addr = pc + 2;
		return v;
	}
	else if (pc == regs.prefetch020addr + 4)
	{
		uae_u16 v = regs.prefetch020[2];
		regs.prefetch020[0] = x_get_word(pc + 2);
		regs.prefetch020[1] = x_get_word(pc + 4);
		regs.prefetch020[2] = x_get_word(pc + 6);
		regs.prefetch020addr = pc + 2;
		return v;
	}
	else
	{
		regs.prefetch020addr = pc + 2;
		regs.prefetch020[0] = x_get_word(pc + 2);
		regs.prefetch020[1] = x_get_word(pc + 4);
		regs.prefetch020[2] = x_get_word(pc + 6);
		return x_get_word(pc);
	}
}
#endif

#ifdef WITH_THREADED_CPU
static volatile int cpu_thread_active;
uae_sem_t cpu_in_sema, cpu_out_sema, cpu_wakeup_sema;

static volatile int cpu_thread_ilvl;
static volatile uae_atomic cpu_thread_indirect_mode;
static volatile uae_u32 cpu_thread_indirect_addr;
static volatile uae_u32 cpu_thread_indirect_val;
static volatile uae_u32 cpu_thread_indirect_size;
static volatile uae_atomic cpu_thread_reset;
static SDL_Thread *cpu_thread;
static SDL_ThreadID cpu_thread_tid;

static bool m68k_cs_initialized;

static int do_specialties_thread()
{
	uae_atomic spcflags = regs.spcflags;

	if (spcflags & SPCFLAG_MODE_CHANGE)
		return 1;

	if (spcflags & SPCFLAG_UAEINT)
	{
		check_uae_int_request();
		unset_special(SPCFLAG_UAEINT);
	}

#ifdef JIT
	if (currprefs.cachesize)
	{
		unset_special(SPCFLAG_END_COMPILE);
	}
#endif

	if (spcflags & SPCFLAG_MMURESTART)
	{
		unset_special(SPCFLAG_MMURESTART);
		if (spcflags & SPCFLAG_TRACE)
		{
			do_trace();
		}
	}
	else
	{
		if (spcflags & SPCFLAG_DOTRACE)
			Exception(9);

		if (spcflags & SPCFLAG_TRAP)
		{
			unset_special(SPCFLAG_TRAP);
			Exception(3);
		}

		if (spcflags & SPCFLAG_TRACE)
			do_trace();

		if (spcflags & (SPCFLAG_INT | SPCFLAG_DOINT))
		{
#ifdef PISTORM_ATARI
			unset_special(SPCFLAG_INT | SPCFLAG_DOINT);
#else
			int intr = cpu_thread_ilvl;
			if (intr > regs.intmask || (intr == 7 && intr > regs.lastipl))
			{
				do_interrupt(intr);
			}
			regs.lastipl = intr;
			unset_special(SPCFLAG_INT | SPCFLAG_DOINT);
#endif
		}
	}
	if (spcflags & SPCFLAG_BRK)
	{
		unset_special(SPCFLAG_BRK);
#ifdef DEBUGGER
		if (debugging)
		{
			debug();
		}
#endif
	}
	if (spcflags & (SPCFLAG_BRK | SPCFLAG_MODE_CHANGE))
	{
		return 1;
	}

	return 0;
}

static void init_cpu_thread()
{
	if (!currprefs.cpu_thread)
		return;
	if (m68k_cs_initialized)
		return;
	uae_sem_init(&cpu_in_sema, 0, 0);
	uae_sem_init(&cpu_out_sema, 0, 0);
	uae_sem_init(&cpu_wakeup_sema, 0, 0);
	m68k_cs_initialized = true;
}

extern addrbank *thread_mem_banks[MEMORY_BANKS];

uae_u32 process_cpu_indirect_memory_read(uae_u32 addr, int size)
{
	// Do direct access if call is from filesystem etc thread
	if (cpu_thread_tid != uae_thread_get_id(nullptr))
	{
		uae_u32 data = 0;
		addrbank *ab = thread_mem_banks[bankindex(addr)];
		switch (size)
		{
		case 0:
			data = ab->bget(addr) & 0xff;
			break;
		case 1:
			data = ab->wget(addr) & 0xffff;
			break;
		case 2:
			data = ab->lget(addr);
			break;
		}
		return data;
	}

	cpu_thread_indirect_addr = addr;
	cpu_thread_indirect_size = size;
	// Signal request: set mode LAST (after addr/size are visible) with release semantics.
	// The main thread polls cpu_thread_indirect_mode with acquire - no semaphore needed.
	__atomic_store_n(&cpu_thread_indirect_mode, 2, __ATOMIC_RELEASE);

	// Spin-wait for main thread to complete the read.
	// The main thread sets mode to 0xfe when done (data in cpu_thread_indirect_val).
	for (;;)
	{
		uae_u32 mode = __atomic_load_n(&cpu_thread_indirect_mode, __ATOMIC_ACQUIRE);
		if (mode == 0xfe)
		{
			return cpu_thread_indirect_val;
		}
		// Break out if mode change requested (shutdown)
		if (regs.spcflags & SPCFLAG_MODE_CHANGE)
		{
			return 0;
		}
#if defined(CPU_arm) || defined(CPU_AARCH64)
		__asm__ __volatile__("yield");
#elif defined(CPU_x86_64) || defined(CPU_i386)
		__asm__ __volatile__("pause");
#elif defined(__riscv)
		__asm__ __volatile__(".insn i 0x0f, 0, x0, x0, 0x010");
#endif
	}
}

void process_cpu_indirect_memory_write(uae_u32 addr, uae_u32 data, int size)
{
	if (cpu_thread_tid != uae_thread_get_id(nullptr))
	{
		addrbank *ab = thread_mem_banks[bankindex(addr)];
		switch (size)
		{
		case 0:
			ab->bput(addr, data & 0xff);
			break;
		case 1:
			ab->wput(addr, data & 0xffff);
			break;
		case 2:
			ab->lput(addr, data);
			break;
		}
		return;
	}

	cpu_thread_indirect_addr = addr;
	cpu_thread_indirect_size = size;
	cpu_thread_indirect_val = data;
	// Signal request: set mode LAST with release semantics.
	__atomic_store_n(&cpu_thread_indirect_mode, 1, __ATOMIC_RELEASE);

	// Spin-wait for main thread to complete the write.
	// The main thread sets mode to 0xff when done.
	for (;;)
	{
		uae_u32 mode = __atomic_load_n(&cpu_thread_indirect_mode, __ATOMIC_ACQUIRE);
		if (mode == 0xff)
		{
			return;
		}
		// Break out if mode change requested (shutdown)
		if (regs.spcflags & SPCFLAG_MODE_CHANGE)
		{
			return;
		}
#if defined(CPU_arm) || defined(CPU_AARCH64)
		__asm__ __volatile__("yield");
#elif defined(CPU_x86_64) || defined(CPU_i386)
		__asm__ __volatile__("pause");
#elif defined(__riscv)
		__asm__ __volatile__(".insn i 0x0f, 0, x0, x0, 0x010");
#endif
	}
}

// Service one indirect memory request from the CPU thread.
// Returns true if a request was processed.
static inline bool service_cpu_indirect_request(void)
{
	uae_u32 mode = __atomic_load_n(&cpu_thread_indirect_mode, __ATOMIC_ACQUIRE);
	if (mode != 1 && mode != 2)
		return false;

	uaecptr addr = cpu_thread_indirect_addr;
	uae_u32 data = cpu_thread_indirect_val;
	uae_u32 size = cpu_thread_indirect_size;

	if (mode == 1)
	{
		// Write
		addrbank *ab = thread_mem_banks[bankindex(addr)];
		switch (size)
		{
		case 0:
			ab->bput(addr, data & 0xff);
			break;
		case 1:
			ab->wput(addr, data & 0xffff);
			break;
		case 2:
			ab->lput(addr, data);
			break;
		}
		__atomic_store_n(&cpu_thread_indirect_mode, 0xff, __ATOMIC_RELEASE);
	}
	else
	{
		// Read
		addrbank *ab = thread_mem_banks[bankindex(addr)];
		switch (size)
		{
		case 0:
			data = ab->bget(addr) & 0xff;
			break;
		case 1:
			data = ab->wget(addr) & 0xffff;
			break;
		case 2:
			data = ab->lget(addr);
			break;
		}
		cpu_thread_indirect_val = data;
		__atomic_store_n(&cpu_thread_indirect_mode, 0xfe, __ATOMIC_RELEASE);
	}
	return true;
}

static void run_cpu_thread(int (*f)(void *))
{
	int vp = 0;
	int intlev_prev = 0;
	int cck_cnt = 0;

	cpu_thread_active = 0;
	cpu_thread_tid = 0;
	cpu_thread_indirect_mode = 0xff;
	atomic_set(&cpu_thread_reset, 0);

	uae_sem_init(&cpu_in_sema, 0, 0);
	uae_sem_init(&cpu_out_sema, 0, 0);
	uae_sem_init(&cpu_wakeup_sema, 0, 0);

	if (!uae_start_thread(_T("cpu"), f, nullptr, &cpu_thread))
		return;
	cpu_thread_tid = uae_thread_get_id(cpu_thread);
	while (!cpu_thread_active)
	{
		sleep_millis(1);
	}

	while (!(regs.spcflags & SPCFLAG_MODE_CHANGE))
	{
		// Service any pending indirect memory request (lockless fast path)
		service_cpu_indirect_request();

		// Flush any batched register operations from the CPU thread
		cpu_thread_flush_register_batch();

		// Check for CPU reset request
		uae_u32 reset_val = __atomic_load_n(&cpu_thread_reset, __ATOMIC_ACQUIRE);
		if (reset_val & 1)
		{
			bool hardreset = reset_val & 2;
			bool keyboardreset = reset_val & 4;
			custom_reset(hardreset, keyboardreset);
			__atomic_store_n(&cpu_thread_reset, 0, __ATOMIC_RELEASE);
			uae_sem_post(&cpu_in_sema);
		}

		// Advance time - determine how many CCKs to run before re-checking IO
		// When idle (no pending request), run more cycles per iteration.
		// When a request just completed, re-check immediately after 1 cycle.
		int cycles_to_do;
		if (__atomic_load_n(&cpu_thread_indirect_mode, __ATOMIC_RELAXED) > 2)
		{
			cycles_to_do = currprefs.m68k_speed < 0 ? 256 : 128;
		}
		else
		{
			cycles_to_do = 1;
		}

		for (int i = 0; i < cycles_to_do; i++)
		{
			// Check for incoming IO request EVERY cycle for minimal latency
			if (i > 0 && service_cpu_indirect_request())
			{
				// Serviced a request - flush register batch too while we're at it
				cpu_thread_flush_register_batch();
			}

			do_cycles(CYCLE_UNIT);

			if (++cck_cnt >= 227)
			{
				cck_cnt = 0;
			}

			if ((cck_cnt & 1) == 0)
				{
					check_uae_int_request();
					int intr = intlev();
					if (intr != intlev_prev)
					{
						cpu_thread_ilvl = intr;
						if (intr > 0)
						{
						cycles_do_special();
						uae_sem_post(&cpu_wakeup_sema);
					}
					intlev_prev = intr;
				}
			}
		}

		if (regs.spcflags & SPCFLAG_BRK)
		{
			unset_special(SPCFLAG_BRK);
#ifdef DEBUGGER
			if (debugging)
			{
				debug();
			}
#endif
		}

		if (regs.spcflags & SPCFLAG_UAEINT)
		{
			check_uae_int_request();
			unset_special(SPCFLAG_UAEINT);
		}

		// Horizontal position sync and frame rate limiter
		if (vp != vpos)
		{
			vp = vpos;
			if (((vpos & 31) == 0 || vpos >= maxvpos - 32) && (currprefs.m68k_speed >= 0 || !currprefs.turbo_emulation))
			{
				frame_time_t next = vsyncmintimepre + (vsynctimebase * vpos / (maxvpos + 1));
				frame_time_t c = read_processor_time();
				while (next > c && next - c < vsyncmaxtime * 2)
				{
					// Even during frame limiter sleep, service IO requests
					if (service_cpu_indirect_request())
					{
						cpu_thread_flush_register_batch();
					}
					c = read_processor_time();
				}
			}
		}
	}

	while (cpu_thread_active)
	{
		uae_sem_post(&cpu_in_sema);
		uae_sem_post(&cpu_wakeup_sema);
		sleep_millis(1);
	}
	uae_wait_thread(&cpu_thread);
	cpu_thread = nullptr;
}

#endif

static void custom_reset_cpu(bool hardreset, bool keyboardreset)
{
#ifdef WITH_THREADED_CPU
	if (cpu_thread_tid == uae_thread_get_id(nullptr))
	{
		__atomic_store_n(&cpu_thread_reset, 1 | (hardreset ? 2 : 0) | (keyboardreset ? 4 : 0), __ATOMIC_RELEASE);
		uae_sem_post(&cpu_wakeup_sema);
		uae_sem_wait(&cpu_in_sema);
	}
	else
	{
		custom_reset(hardreset, keyboardreset);
	}
#else
	custom_reset(hardreset, keyboardreset);
#endif
}

#ifdef JIT /* Completely different run_2 replacement */

#ifdef CPU_AARCH64 // Used by the AARCH64 JIT implementation
void execute_exception(uae_u32 cycles)
{
	countdown -= cycles;
	Exception_cpu(regs.jit_exception);
	regs.jit_exception = 0;
	cpu_cycles = adjust_cycles(4 * CYCLE_UNIT / 2);
	do_cycles(cpu_cycles);
	// after leaving this function, we fall back to execute_normal()
}
#endif

void do_nothing(void)
{
#ifdef JIT_DEBUG_MEM_CORRUPTION
	{
		// v34: Vec2 check in do_nothing — called on every cycle budget expiration.
		// This is the MOST CRITICAL check: compiled blocks chain via hash table,
		// and do_nothing is the only C function called during that chaining
		// (when spcflags != 0 and countdown goes negative).
		extern void jit_dbg_check_vec2_dispatch(const char *func_name);
		jit_dbg_check_vec2_dispatch("do_nothing");
	}
#endif

	if (!currprefs.cpu_thread)
	{
		/* What did you expect this to do? */
		do_cycles(0);
		/* I bet you didn't expect *that* ;-) */
	}
}

static uae_u32 get_jit_opcode(void)
{
	uae_u32 opcode;
	if (currprefs.cpu_compatible)
	{
		opcode = get_word_020_prefetchf(m68k_getpc());
#ifdef HAVE_GET_WORD_UNSWAPPED
		opcode = do_byteswap_16(opcode);
#endif
	}
	else
	{
#ifdef HAVE_GET_WORD_UNSWAPPED
		opcode = do_get_mem_word_unswapped((uae_u16 *)get_real_address(m68k_getpc()));
#else
		opcode = x_get_iword(0);
#endif
	}
	return opcode;
}

void exec_nostats(void)
{
#ifdef JIT_DEBUG_MEM_CORRUPTION
	{
		// v34: Vec2 check at entry to exec_nostats — M68k interpreter loop.
		// If detected here, corruption came from compiled code chain before interpret.
		extern void jit_dbg_check_vec2_dispatch(const char *func_name);
		jit_dbg_check_vec2_dispatch("exec_nostats");
	}
#endif

	struct regstruct *r = &regs;

	jit_in_interpreter = 1;
	for (;;)
	{
		r->instruction_pc = m68k_getpc();
		r->opcode = get_jit_opcode();

		(*cpufunctbl[r->opcode])(r->opcode);

		cpu_cycles = 4 * CYCLE_UNIT; // adjust_cycles(cpu_cycles);

		if (!currprefs.cpu_thread)
		{
			do_cycles(cpu_cycles);

#ifdef WITH_PPC
			if (ppc_state)
				ppc_interrupt(intlev());
#endif
		}

		if (end_block(r->opcode) || r->spcflags || uae_int_requested)
		{
			jit_in_interpreter = 0;
			return; /* We will deal with the spcflags in the caller */
		}
	}
}

void execute_normal(void)
{
#ifdef JIT_DEBUG_MEM_CORRUPTION
	{
		// v34: Vec2 check at ENTRY to execute_normal.
		// If detected here, corruption came from compiled code chain BEFORE
		// the interpreter + compile_block runs. This is a key transition point.
		extern void jit_dbg_check_vec2_dispatch(const char *func_name);
		jit_dbg_check_vec2_dispatch("execute_normal_ENTRY");
	}
#endif

	extern int pistorm_jit_xbranch(void);
	extern int pistorm_xb_fwd_bcc(const uae_u8 *p);
	struct regstruct *r = &regs;
	int blocklen;
	cpu_history pc_hist[MAXRUN];
	int total_cycles;

	if (check_for_cache_miss())
		return;

	psctrl_ctr_interp_calls++;			/* PSCTRL statistics */

	jit_in_interpreter = 1;
	total_cycles = 0;
	blocklen = 0;
	int xb_count = 0;
	start_pc_p = r->pc_oldp;
	start_pc = r->pc;
	for (;;)
	{
		/* Take note: This is the do-it-normal loop */
		r->instruction_pc = m68k_getpc();
		r->opcode = get_jit_opcode();

#if defined(JIT) && defined(CPU_x86_64)
		/* High x86-64 natmem uses jit_n_addr_unsafe for pointer-clean codegen
		 * decisions.  Keep pc_hist.specmem reserved for actual bank special
		 * flags; distrust_* and jit_use_memory_helpers() handle the synthetic
		 * comptrust defaults. */
		if (jit_n_addr_unsafe && !jit_n_addr_bank_unsafe)
		{
			special_mem = 0;
		}
		else
#endif
			special_mem = special_mem_default;
		pc_hist[blocklen].location = (uae_u16 *)r->pc_p;

		(*cpufunctbl[r->opcode])(r->opcode);

		cpu_cycles = 4 * CYCLE_UNIT;

		//		cpu_cycles = adjust_cycles(cpu_cycles);
		if (!currprefs.cpu_thread)
		{
			do_cycles(cpu_cycles);
		}
		total_cycles += cpu_cycles;

		pc_hist[blocklen].specmem = special_mem;
		blocklen++;
		/* PISTORM_JIT_XBRANCH (compemu_support_arm.cpp): carry the trace on
		 * through a forward Bcc instead of ending the block there */
		int xb_cont = 0;
		if (end_block(r->opcode) && xb_count < 16 && pistorm_jit_xbranch() &&
			pistorm_xb_fwd_bcc((const uae_u8 *)pc_hist[blocklen - 1].location)) {
			xb_cont = 1;
			xb_count++;
		}
		if ((end_block(r->opcode) && !xb_cont) || blocklen >= MAXRUN || r->spcflags || uae_int_requested)
		{
#ifdef JIT_DEBUG_MEM_CORRUPTION
			{
				// v34: Vec2 check AFTER interpreter loop, BEFORE compile_block.
				// If detected here, corruption happened during M68k interpretation
				// (between execute_normal entry and this point).
				extern void jit_dbg_check_vec2_dispatch(const char *func_name);
				jit_dbg_check_vec2_dispatch("execute_normal_PRE_COMPILE");
			}
#endif
			psctrl_ctr_interp_cycles += (uae_u32)total_cycles;	/* PSCTRL statistics */
			jit_in_interpreter = 0;
			{
				/* ipl_task's stall profile (emulator.c) */
				pistorm_cpu_hostop = 0x40000000u;
				compile_block(pc_hist, blocklen, total_cycles);
				pistorm_cpu_hostop = 0;
			}
			return; /* We will deal with the spcflags in the caller */
		}
		/* No need to check regs.spcflags, because if they were set,
		we'd have ended up inside that "if" */

#ifdef WITH_PPC
		if (ppc_state)
			ppc_interrupt(intlev());
#endif
	}
}

typedef void compiled_handler(void);

#ifdef WITH_THREADED_CPU
static int cpu_thread_run_jit(void *v)
{
	cpu_thread_tid = uae_thread_get_id(nullptr);
	__atomic_store_n(&cpu_thread_indirect_mode, 0xff, __ATOMIC_RELEASE);
	__atomic_store_n(&cpu_thread_reset, 0, __ATOMIC_RELEASE);
	cpu_thread_active = 1;
#ifdef USE_STRUCTURED_EXCEPTION_HANDLING
	__try
#endif
	{
		for (;;)
		{
			check_debugger();
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
			{
				int bus_error_exc = setjmp(jit_bus_error_jmpbuf);
				if (bus_error_exc != 0)
				{
					jit_in_compiled_code = false;
					jit_in_interpreter = 0;
					Exception(bus_error_exc);
					continue;
				}
			}
			jit_in_compiled_code = true;
#endif
			((compiled_handler *)(pushall_call_handler))();
			/* Pending exception: from the x86-64 SIGSEGV handler, or from
			 * hardware_exception2() deferring a bus error raised inside
			 * compiled code (all architectures) */
#if defined(CPU_x86_64) || defined(_M_AMD64) || defined(JIT_HAS_BUS_ERROR_RECOVERY)
			if (jit_exception_pending)
			{
				int exc = jit_exception_pending;
				jit_exception_pending = 0;
				write_log(_T("JIT: Processing pending bus error in cpu_thread (exception %d, PC=%08x)\n"),
						  exc, (unsigned int)M68K_GETPC);
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
				jit_in_compiled_code = false;
#endif
				Exception(exc);
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
				jit_in_compiled_code = true;
#endif
			}
#endif
			/* Whenever we return from that, we should check spcflags */
			if (regs.spcflags || cpu_thread_ilvl > 0)
			{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
				jit_in_compiled_code = false;
#endif
				if (do_specialties_thread())
				{
					break;
				}
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
				jit_in_compiled_code = true;
#endif
			}
			if (regs.stopped)
			{
				uae_sem_wait(&cpu_wakeup_sema);
			}
		}
	}
#ifdef USE_STRUCTURED_EXCEPTION_HANDLING
#ifdef JIT
	__except (EvalException(GetExceptionInformation()))
#else
	__except (DummyException(GetExceptionInformation(), GetExceptionCode()))
#endif
	{
		// EvalException does the good stuff...
	}
#endif
	cpu_thread_active = 0;
	return 0;
}
#endif

#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
/* Number of consecutive identical faults (same PC + same fault address) that
 * counts as a runaway storm. A guest whose vector handler is missing or wild
 * can otherwise re-fault the same instruction forever, flooding the host and
 * pinning a core. Tune freely. */
#ifndef JIT_FAULT_STORM_LIMIT
#define JIT_FAULT_STORM_LIMIT 64
#endif

/* Last-resort recovery for an m68k_exception that escaped the JIT dispatch
 * loop on a path with no local TRY/CATCH. The usual culprit is:
 *   do_specialties() -> do_interrupt() -> Exception() -> a memory access that
 *   bus-errors -> hardware_exception2() -> THROW() while jit_in_compiled_code
 *   was false. With no handler on the C++ stack, that throw reaches
 *   std::terminate and aborts the host (the "terminate called after throwing
 *   an instance of 'm68k_exception'" crash). Here we instead take the fault
 *   properly so the guest's own handler runs; if taking it double-faults, the
 *   CPU is halted rather than the host process killed. A circuit breaker stops
 *   runaway fault storms. */
static void jit_recover_from_fault(int vec)
{
	static uae_u32 last_pc = 0xffffffffu, last_fault = 0xffffffffu;
	static int repeat = 0;

	jit_in_compiled_code = false;

	uae_u32 pc = m68k_getpc();
	uae_u32 fault = last_fault_for_exception_3;

	if (pc == last_pc && fault == last_fault)
	{
		if (++repeat >= JIT_FAULT_STORM_LIMIT)
		{
			write_log(_T("JIT: fault storm vec=%d pc=%08x fault=%08x - halting CPU\n"),
					  vec, pc, fault);
			repeat = 0;
			last_pc = last_fault = 0xffffffffu;
			cpu_halt(CPU_HALT_DOUBLE_FAULT);
			return;
		}
	}
	else
	{
		repeat = 0;
		last_pc = pc;
		last_fault = fault;
	}

	TRY(prb_rec)
	{
		Exception(vec); /* stack frame + vector the fault */
	}
	CATCH(prb_rec)
	{
		cpu_halt(CPU_HALT_BUS_ERROR_DOUBLE_FAULT);
	}
	ENDTRY
}
#endif

#ifdef PISTORM_ATARI
/* WILD-PC GUARD: which guest addresses may instructions be fetched
 * from. Defined in emulator.c, next to the RAM-layout globals. */
extern "C" int pistorm_pc_executable(unsigned int pc);
/* guest post-mortem printer (pistorm_natmem.cpp) - used by cpu_halt */
extern "C" void pistorm_crash_dump_guest(void);
#endif

static void m68k_run_jit(void)
{
	/* Guard against a silent JIT init failure: calling a NULL
	 * pushall_call_handler would crash at host PC=0.  Turn the cache
	 * off and fall back to the interpreter on the next scheduler pass
	 * instead.  Must run before the cpu_thread dispatch below. */
	if (pushall_call_handler == NULL)
	{
		write_log(_T("JIT: pushall_call_handler is NULL; disabling JIT and falling back to interpreter.\n"));
		currprefs.cachesize = 0;
		changed_prefs.cachesize = 0;
		set_special(SPCFLAG_BRK);
		return;
	}

#ifdef WITH_THREADED_CPU
	if (currprefs.cpu_thread)
	{
		run_cpu_thread(cpu_thread_run_jit);
		return;
	}
#endif

	if (regs.spcflags)
	{
		if (do_specialties(0))
		{
			return;
		}
	}

#ifdef PISTORM_ATARI
#if ATARI_JIT_IRQ_POLL_INTERVAL > 0
	unsigned atari_irq_poll_countdown = 0;
#endif
#endif

	for (;;)
	{
#ifdef USE_STRUCTURED_EXCEPTION_HANDLING
		__try
		{
#endif
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
			/* setjmp point for bus error recovery from JIT-compiled code.
			 * When hardware_exception2() is called from within JIT code,
			 * it longjmps here instead of throwing (C++ throw can't
			 * unwind through JIT code). exception2_setup() has already
			 * saved the bus error details before the longjmp.
			 * Placed outside the inner loop so the cost of setjmp is not
			 * paid on every JIT dispatch. */
			{
				int bus_error_exc = setjmp(jit_bus_error_jmpbuf);
				if (bus_error_exc != 0)
				{
					jit_in_compiled_code = false;
					jit_in_interpreter = 0;
					// Exception(bus_error_exc);
					//TRY(prb2)
					//{
						Exception(bus_error_exc);
					//}
					//CATCH(prb2)
					//{
					//	cpu_halt(CPU_HALT_BUS_ERROR_DOUBLE_FAULT);
					//}
					//ENDTRY
				}
			}
			/* Set once before entering the hot dispatch loop.
			 * Only cleared on rare paths (spcflags, trace mode, exit).
			 * Safe because between JIT dispatches, only the pushall
			 * trampoline and compiled M68K code access Amiga memory;
			 * the C dispatch code does not. */
			jit_in_compiled_code = true;
#endif
#if defined(JIT_HAS_BUS_ERROR_RECOVERY) && !defined(USE_STRUCTURED_EXCEPTION_HANDLING)
			/* Catch any m68k_exception that escapes the dispatch loop on a
			 * non-compiled path (e.g. do_specialties -> do_interrupt ->
			 * Exception -> bus error -> THROW). Without this the throw unwinds
			 * past m68k_go into std::terminate and aborts the host. */
			try
			{
#endif
				for (;;)
				{

					//{ static int once = 0; if (!once) { once = 1;
					//	fprintf(stderr, "[PROBE] run_jit dispatch: pc=0x%08x natmem=%p pushall=%p\n",
					//		(unsigned)m68k_getpc(), natmem_offset, pushall_call_handler); } }

#ifdef PISTORM_ATARI
					if (regs.stopped)
					{
						psctrl_ctr_stop_iters++;	/* PSCTRL statistics */
						/* The STOPPED loop never reaches the post-dispatch
						 * spcflags site below, and an idle guest lives HERE.
						 * Field failure: box TOS waits on the FDC, pump never
						 * runs, input stays captured - everything "locks up".
						 * The pump is a single load when idle. */
						stbox_errand_pump_if_active();
						do_cycles_stop(4);
						const uae_u8 pending_irq = g_irq;
						if (pending_irq > regs.intmask)
						{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = false;
#endif
							intlev();
							if (regs.spcflags)
							{
								if (do_specialties(0))
								{
									STOPTRY;
									return;
								}
							}
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = true;
#endif
						}
						else if (regs.spcflags)
						{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = false;
#endif
							if (do_specialties(0))
							{
								STOPTRY;
								return;
							}
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = true;
#endif
						}
						continue;
					}
#endif

	#ifdef PISTORM_ATARI
					/* WILD-PC GUARD (Xenon 2 under FreeMiNT, 2026-08-28).
					 * MiNT's address-error handler RTS'd back to the odd
					 * address $CCC9D3 - in the unmapped 4-16MB hole. natmem
					 * is flat, so the wild PC resolved to a readable host
					 * pointer, the block-cache walk hit a NULL handler, and
					 * the HOST died at pc=0. Real silicon refuses first:
					 * odd PC = address error, unmapped fetch = bus error.
					 * Do exactly that. Cost: two predicted-not-taken
					 * compares per block dispatch, not per instruction. */
					{
						uae_u32 fpc = m68k_getpc();
						if (__builtin_expect((fpc & 1) || !pistorm_pc_executable(fpc), 0))
						{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = false;
#endif
							if (fpc & 1)
								exception3_read_prefetch(regs.ir, fpc);
							else
								exception2_fetch(regs.ir, 0, 0);
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = true;
#endif
							/* PC now points at the guest's handler; if THAT
							 * is wild too, this guard trips again and the
							 * exception machinery escalates to a guest
							 * double-fault halt - host stays up. */
							continue;
						}
					}
#endif
					((compiled_handler *)(pushall_call_handler))();

					/* Pending exception: x86-64 SIGSEGV handler, or a bus
					 * error deferred by hardware_exception2() from inside
					 * compiled code (all architectures) */
#if defined(CPU_x86_64) || defined(_M_AMD64) || defined(JIT_HAS_BUS_ERROR_RECOVERY)
					if (jit_exception_pending)
					{
						int exc = jit_exception_pending;
						jit_exception_pending = 0;
						write_log(_T("JIT: Processing pending bus error (exception %d, PC=%08x)\n"),
								  exc, (unsigned int)M68K_GETPC);
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
						jit_in_compiled_code = false;
#endif
						Exception(exc);
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
						jit_in_compiled_code = true;
#endif
					}
#endif

#ifdef PISTORM_ATARI
					/* Match the old Musashi contract: after each translated block,
					 * sample the latched IPL and build the interrupt frame if the
					 * current SR mask allows it.  The sampler normally wakes us with
					 * SPCFLAG_BRK; this countdown is only a cheap fallback for missed
					 * block breaks. */
#if ATARI_JIT_IRQ_POLL_INTERVAL > 0
					if (atari_irq_poll_countdown == 0) {
						atari_irq_poll_countdown = ATARI_JIT_IRQ_POLL_INTERVAL - 1;
						if (g_irq > regs.intmask)
							intlev();
					} else {
						atari_irq_poll_countdown--;
					}
#endif
					//if (regs.stopped) {
					//	do_cycles_stop(4);
					//}
#else
					// check_uae_int_request();
					intlev();
#endif
					if (g_irq > regs.intmask) {
						intlev();
						continue;
					}

					if (regs.spcflags)
					{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
						jit_in_compiled_code = false;
#endif
						/* Outside compiled code: the one safe place for
						 * host-driven bus traffic. No-op unless the STBOX
						 * real-FDC bridge has an errand posted. */
						stbox_errand_pump_if_active();
						/* Same reasoning, same place: a PSCTRL setting that
						 * reallocates or flushes the translation cache was
						 * parked by the NatFeat handler (which ran inside a
						 * translated block) and is applied here, where there
						 * is no compiled frame on the host stack - the same
						 * nesting level at which the T0/T1/M path below
						 * already calls flush_icache(3). Before
						 * do_specialties(), which can return out of the
						 * function. One predictable load when idle. */
						if (psctrl_pending_armed)
							psctrl_apply_pending();
						/* cfg `mmu jit`: translation went on or off - drop
						 * every compiled block, here where no compiled frame
						 * is on the stack (the lazy flush would revalidate
						 * blocks compiled for the other state) */
						if (mmujit_flush_pending) {
							mmujit_flush_pending = 0;
							psctrl_jit_flush_now();
							mmujit_flushed();
						}
						if (do_specialties(0))
						{
							STOPTRY;
							return;
						}

#ifdef PISTORM_ATARI
							//if (g_irq > regs.intmask)
							//	intlev();
#if ATARI_JIT_IRQ_POLL_INTERVAL > 0
							atari_irq_poll_countdown = 0;
#endif
#endif

#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
							jit_in_compiled_code = true;
#endif
					}

					// If T0, T1 or M got set: run normal emulation loop
					if (regs.t0 || regs.t1 || regs.m)
					{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
						jit_in_compiled_code = false;
#endif
						flush_icache(3);
						struct regstruct *r = &regs;
						bool exit = false;
						check_debugger();
						TRY(prb2)
						{
							while (!exit && (regs.t0 || regs.t1 || regs.m))
							{
								r->instruction_pc = m68k_getpc();
								r->opcode = x_get_iword(0);
								(*cpufunctbl[r->opcode])(r->opcode);
								count_instr(r->opcode);
								do_cycles(4 * CYCLE_UNIT);
#ifdef PISTORM_ATARI
								/* Interrupts while T0/T1/M are set. The
								 * Atari core delivers only through intlev()
								 * (do_specialties' INT/DOINT branch is off),
								 * and this loop never called it: with the
								 * trace bit set (a debugger single-stepping,
								 * a traced process under MiNT) nothing was
								 * delivered at all until tracing stopped. */
								if (g_irq > regs.intmask)
									intlev();
#endif
								if (r->spcflags)
								{
									if (do_specialties(cpu_cycles))
										exit = true;
								}
							}
						}
						CATCH(prb2)
						{
							bus_error();
						}
						ENDTRY
						unset_special(SPCFLAG_END_COMPILE);
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
						jit_in_compiled_code = true;
#endif
					}
				} // end of for loop

#if defined(JIT_HAS_BUS_ERROR_RECOVERY) && !defined(USE_STRUCTURED_EXCEPTION_HANDLING)
			}
			catch (m68k_exception &e)
			{
				/* Guest fault escaped the dispatch loop. Take it properly,
				 * then fall through: the outer for(;;) re-arms the setjmp
				 * site and re-enters dispatch, so we keep running. */
				jit_recover_from_fault((int)e);
			}
#endif
#ifdef USE_STRUCTURED_EXCEPTION_HANDLING
		}
		__except (EvalException(GetExceptionInformation()))
		{
			// Something very bad happened, generate fake bus error exception
			// Either emulation continues normally or crashes.
			// Without this it would have crashed in any case..
			uaecptr pc = M68K_GETPC;
			write_log(_T("Unhandled JIT exception! PC=%08x\n"), pc);
#ifdef DEBUGGER
			memory_map_dump();
#endif
			if (pc & 1)
				Exception(3);
			else
				Exception(2);
		}
#endif
	}
	// printf ("here 29\n");
}
#endif /* JIT */

#ifndef CPUEMU_0

static void m68k_run_2(void)
{
}

#else

static void opcodedebug(uae_u32 pc, uae_u16 opcode, bool full)
{
	struct mnemolookup *lookup;
	struct instr *dp;
	uae_u32 addr;
	int fault;

	if (cpufunctbl[opcode] == op_illg_1)
		opcode = 0x4AFC;
	dp = table68k + opcode;
	for (lookup = lookuptab; lookup->mnemo != dp->mnemo; lookup++)
		;
	fault = 0;
	TRY(prb)
	{
		addr = mmu_translate(pc, 0, (regs.mmu_ssw & 4) ? true : false, false, false, sz_word);
	}
	CATCH(prb)
	{
		fault = 1;
	}
	ENDTRY
	if (!fault)
	{
#ifdef DEBUGGER
		TCHAR buf[100];
		if (full)
			write_log(_T("mmufixup=%d %04x %04x\n"), mmufixup[0].reg, regs.wb3_status, regs.mmu_ssw);
		m68k_disasm_2(buf, sizeof buf / sizeof(TCHAR), addr, nullptr, 0, nullptr, 1, nullptr, nullptr, 0xffffffff, 0);
		write_log(_T("%s\n"), buf);
		if (full)
			m68k_dumpstate(nullptr, 0xffffffff);
#endif
	}
}

static void check_halt()
{
	if (regs.halted)
		do_specialties(0);
}

void cpu_inreset()
{
	set_special(SPCFLAG_CPUINRESET);
	regs.s = 1;
	regs.intmask = 7;
	MakeSR();
}

void cpu_halt(int id)
{
	// id < 0: m68k halted, PPC active.
	// id > 0: emulation halted.
	if (!regs.halted)
	{
		write_log(_T("CPU halted: reason = %d PC=%08x\n"), id, M68K_GETPC);
#ifdef PISTORM_ATARI
		{
			/* The one-line message names the vector, not the culprit.
			 * Dump the full guest state (registers, instruction_pc,
			 * opcode, vectors, stack) so a double fault names the
			 * instruction that started the cascade - a guest that has
			 * rebuilt its vector table (Spectre in Mac mode, games)
			 * leaves no other trace. */
			pistorm_exc_ring_dump();
			pistorm_crash_dump_guest();
		}
#endif
		if (currprefs.crash_auto_reset)
		{
			write_log(_T("Forcing hard reset\n"));
			uae_reset(true, false);
			quit_program = -quit_program;
			set_special(SPCFLAG_BRK | SPCFLAG_MODE_CHANGE);
			return;
		}
		regs.halted = id;
		gui_data.cpu_halted = id;
		gui_led(LED_CPU, 0, -1);
		if (id >= 0)
		{
			regs.intmask = 7;
			MakeSR();
			audio_deactivate();
#ifdef DEBUGGER
			if (debugging)
				activate_debugger();
#endif
		}
	}
	set_special(SPCFLAG_CHECK);
}

#ifdef CPUEMU_33

/* MMU 68060  */
static void m68k_run_mmu060()
{
	struct flag_struct f;
	int halt = 0;

	check_halt();
	while (!halt)
	{
		check_debugger();
		TRY(prb)
		{
			for (;;)
			{
#ifdef PISTORM_ATARI
				/* Real-IPL hooks, as in m68k_run_mmu040/_2_020: without
				 * them a STOP parks forever (stopped=1, spcflags==0). */
				if (regs.stopped)
				{
					do_cycles_stop(4);
					intlev();
					if (regs.spcflags)
					{
						if (do_specialties(0))
						{
							STOPTRY;
							return;
						}
					}
					continue;
				}
#endif
#if defined(CPU_i386) || defined(CPU_x86_64)
				f.cznv = regflags.cznv;
#else // we assume CPU_arm or CPU_AARCH64 here
				f.nzcv = regflags.nzcv;
#endif
				f.x = regflags.x;
				regs.instruction_pc = m68k_getpc();
#if CPU_PC_RING
				pistorm_pc_ring_push(regs.instruction_pc);
#endif

				do_cycles(cpu_cycles);

				mmu_opcode = -1;
				mmu060_state = 0;
				mmu_opcode = regs.opcode = x_prefetch(0);
				mmu060_state = 1;

				count_instr(regs.opcode);
				cpu_cycles = (*cpufunctbl[regs.opcode])(regs.opcode);

				cpu_cycles = adjust_cycles(cpu_cycles);
				regs.instruction_cnt++;
#ifdef PISTORM_ATARI
				intlev();
#endif

				if (regs.spcflags)
				{
					if (do_specialties(cpu_cycles))
					{
						STOPTRY;
						return;
					}
				}
			}
		}
		CATCH(prb)
		{
			m68k_setpci(regs.instruction_pc);
#if defined(CPU_i386) || defined(CPU_x86_64)
			regflags.cznv = f.cznv;
#else // we assume CPU_arm or CPU_AARCH64 here
			regflags.nzcv = f.nzcv;
#endif
			regflags.x = f.x;
			cpu_restore_fixup();
			TRY(prb2)
			{
				Exception(prb);
			}
			CATCH(prb2)
			{
				halt = 1;
			}
			ENDTRY
		}
		ENDTRY
	}
	cpu_halt(halt);
}

#endif

#ifdef CPUEMU_31

/* Aranym MMU 68040  */
static void m68k_run_mmu040()
{
	struct flag_struct f{};
	int halt = 0;

	check_halt();
	while (!halt)
	{
		check_debugger();
		TRY(prb)
		{
			for (;;)
			{
#ifdef PISTORM_ATARI
				/* Same real-IPL plumbing as m68k_run_2_020: the MFP's
				 * interrupt lines are physical pins polled by intlev(),
				 * which is what raises spcflags - stock UAE loops rely
				 * on an event scheduler this platform doesn't run. The
				 * mmu040 loop lacked both hooks, so EmuTOS' first STOP
				 * parked forever: stopped=1 with spcflags stuck at 0. */
				if (regs.stopped)
				{
					do_cycles_stop(4);
					intlev();
					if (regs.spcflags)
					{
						if (do_specialties(0))
						{
							STOPTRY;
							return;
						}
					}
					continue;
				}
#endif
#if defined(CPU_i386) || defined(CPU_x86_64)
				f.cznv = regflags.cznv;
#else // we assume CPU_arm or CPU_AARCH64 here
				f.nzcv = regflags.nzcv;
#endif
				f.x = regflags.x;
				mmu_restart = true;
				regs.instruction_pc = m68k_getpc();

				do_cycles(cpu_cycles);

				mmu_opcode = -1;
				mmu_opcode = regs.opcode = x_prefetch(0);
				count_instr(regs.opcode);
				cpu_cycles = (*cpufunctbl[regs.opcode])(regs.opcode);
				cpu_cycles = adjust_cycles(cpu_cycles);
				regs.instruction_cnt++;
#ifdef PISTORM_ATARI
				intlev();
#endif

				/* Diag heartbeat (PISTORM_MMU_DEBUG=1): pinned pc =
				 * spinning on an interrupt that never arrives; no
				 * lines at all = parked in do_specialties (STOP).
				 * Every ~4M instructions; the counter test is the only
				 * per-instruction cost when disarmed. */
				if (__builtin_expect((regs.instruction_cnt & 0x3FFFFF) == 0, 0)) {
					extern int pistorm_mmu_debug(void); /* cpummu.cpp */
					if (pistorm_mmu_debug())
						fprintf(stderr, "[MMU040] hb pc=%08X sr=%04X intmask=%d spc=%08X stopped=%d\n",
								m68k_getpc(), regs.sr, regs.intmask,
								regs.spcflags, regs.stopped);
				}

				if (regs.spcflags)
				{
					if (do_specialties(cpu_cycles))
					{
						STOPTRY;
						return;
					}
				}
			}
		}
		CATCH(prb)
		{

			if (mmu_restart)
			{
				/* restore state if instruction restart */
#if defined(CPU_i386) || defined(CPU_x86_64)
				regflags.cznv = f.cznv;
#else // we assume CPU_arm or CPU_AARCH64 here
				regflags.nzcv = f.nzcv;
#endif
				regflags.x = f.x;
				m68k_setpci(regs.instruction_pc);
			}
			cpu_restore_fixup();
			TRY(prb2)
			{
				Exception(prb);
			}
			CATCH(prb2)
			{
				halt = 1;
			}
			ENDTRY
		}
		ENDTRY
	}
	cpu_halt(halt);
}

#endif

#ifdef CPUEMU_32

// Previous MMU 68030
static void m68k_run_mmu030(void)
{
	struct flag_struct f;
	int halt = 0;

	mmu030_opcode_stageb = -1;
	mmu030_fake_prefetch = -1;
	check_halt();
	while (!halt)
	{
		check_debugger();
		TRY(prb)
		{
			for (;;)
			{
#ifdef PISTORM_ATARI
				/* Real-IPL hooks, as in m68k_run_mmu040/_2_020: without
				 * them a STOP parks forever (stopped=1, spcflags==0). */
				if (regs.stopped)
				{
					do_cycles_stop(4);
					intlev();
					if (regs.spcflags)
					{
						if (do_specialties(0))
						{
							STOPTRY;
							return;
						}
					}
					continue;
				}
#endif
				int cnt;
			insretry:
				regs.instruction_pc = m68k_getpc();
#if defined(CPU_i386) || defined(CPU_x86_64)
				f.cznv = regflags.cznv;
#else // we assume CPU_arm or CPU_AARCH64 here
				f.nzcv = regflags.nzcv;
#endif
				f.x = regflags.x;

				mmu030_state[0] = mmu030_state[1] = mmu030_state[2] = 0;
				mmu030_opcode = -1;
				if (mmu030_fake_prefetch >= 0)
				{
					// use fake prefetch opcode only if mapping changed
					uaecptr new_addr = mmu030_translate(regs.instruction_pc, regs.s != 0, false, false);
					if (mmu030_fake_prefetch_addr != new_addr)
					{
						regs.opcode = mmu030_fake_prefetch;
						write_log(_T("MMU030 fake prefetch remap: %04x, %08x -> %08x\n"), mmu030_fake_prefetch, mmu030_fake_prefetch_addr, new_addr);
					}
					else
					{
						if (mmu030_opcode_stageb < 0)
						{
							regs.opcode = x_prefetch(0);
						}
						else
						{
							regs.opcode = mmu030_opcode_stageb;
							mmu030_opcode_stageb = -1;
						}
					}
					mmu030_fake_prefetch = -1;
				}
				else if (mmu030_opcode_stageb < 0)
				{
					if (currprefs.cpu_compatible)
						regs.opcode = regs.irc;
					else
						regs.opcode = x_prefetch(0);
				}
				else
				{
					regs.opcode = mmu030_opcode_stageb;
					mmu030_opcode_stageb = -1;
				}

				mmu030_opcode = regs.opcode;
				mmu030_idx_done = 0;

				cnt = 50;
				for (;;)
				{
					regs.opcode = regs.irc = mmu030_opcode;
					mmu030_idx = 0;

					mmu030_retry = false;

					if (!currprefs.cpu_cycle_exact)
					{

						count_instr(regs.opcode);
						do_cycles(cpu_cycles);

						cpu_cycles = (*cpufunctbl[regs.opcode])(regs.opcode);
					}
					else
					{

						(*cpufunctbl_noret[regs.opcode])(regs.opcode);

						wait_memory_cycles();
					}

					cnt--; // so that we don't get in infinite loop if things go horribly wrong
					if (!mmu030_retry)
						break;
					if (cnt < 0)
					{
						cpu_halt(CPU_HALT_CPU_STUCK);
						break;
					}
					if (mmu030_retry && mmu030_opcode == -1)
						goto insretry; // urgh
				}

				mmu030_opcode = -1;

				if (!currprefs.cpu_cycle_exact)
				{

					cpu_cycles = adjust_cycles(cpu_cycles);
					regs.instruction_cnt++;
#ifdef PISTORM_ATARI
					intlev();
#endif
					if (regs.spcflags)
					{
						if (do_specialties(cpu_cycles))
						{
							STOPTRY;
							return;
						}
					}
				}
				else
				{

					regs.instruction_cnt++;
					regs.ipl[0] = regs.ipl_pin;
					if (regs.spcflags)
					{ // || time_for_interrupt ()) { // cryptodad ints use g_irq
						if (do_specialties(0))
						{
							STOPTRY;
							return;
						}
					}
				}
			}
		}
		CATCH(prb)
		{

			if (mmu030_opcode == -1)
			{
				// full prefetch fill access fault
				mmufixup[0].reg = -1;
				mmufixup[1].reg = -1;
			}
			else if (mmu030_state[1] & MMU030_STATEFLAG1_LASTWRITE)
			{
				mmufixup[0].reg = -1;
				mmufixup[1].reg = -1;
			}
			else
			{
#if defined(CPU_i386) || defined(CPU_x86_64)
				regflags.cznv = f.cznv;
#else // we assume CPU_arm or CPU_AARCH64 here
				regflags.nzcv = f.nzcv;
#endif
				regflags.x = f.x;
				cpu_restore_fixup();
			}

			m68k_setpci(regs.instruction_pc);

			TRY(prb2)
			{
				Exception(prb);
			}
			CATCH(prb2)
			{
				halt = 1;
			}
			ENDTRY
		}
		ENDTRY
	}
	cpu_halt(halt);
}

#endif

/* "cycle exact" 68040/060 */

static void m68k_run_3ce()
{
	struct regstruct *r = &regs;
	bool exit = false;
	int extracycles = 0;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
			while (!exit)
			{
				evt_t c = get_cycles();
				r->instruction_pc = m68k_getpc();
				r->opcode = get_iword_cache_040(0);
				// "prefetch"
				if (regs.cacr & 0x8000)
					fill_icache040(r->instruction_pc + 16);
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif
				(*cpufunctbl_noret[r->opcode])(r->opcode);

				if (r->spcflags)
				{
					if (do_specialties(0))
						exit = true;
				}

				// workaround for situation when all accesses are cached
				if (c == get_cycles())
				{
					extracycles++;
					if (extracycles >= 4)
					{
						extracycles = 0;
						x_do_cycles(CYCLE_UNIT);
					}
				}

				regs.instruction_cnt++;
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(0))
					exit = true;
			}
		}
		ENDTRY
	}
}

/* "prefetch" 68040/060 */

static void m68k_run_3p()
{
	struct regstruct *r = &regs;
	bool exit = false;
	int cycles;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
			while (!exit)
			{
				r->instruction_pc = m68k_getpc();
				r->opcode = get_iword_cache_040(0);
				// "prefetch"
				if (regs.cacr & 0x8000)
					fill_icache040(r->instruction_pc + 16);
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif

				(*cpufunctbl_noret[r->opcode])(r->opcode);

				cpu_cycles = 2 * CYCLE_UNIT;
				cycles = adjust_cycles(cpu_cycles);
				regs.instruction_cnt++;
				x_do_cycles(cycles);

				if (r->spcflags)
				{
					if (do_specialties(0))
						exit = true;
				}
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(0))
					exit = true;
			}
		}
		ENDTRY
	}
}

/* "cycle exact" 68020/030  */

static void m68k_run_2ce()
{
	struct regstruct *r = &regs;
	bool exit = false;
	bool first = true;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
			if (first)
			{
				if (cpu_tracer < 0)
				{
					memcpy(&r->regs, &cputrace.regs, 16 * sizeof(uae_u32));
					r->ir = cputrace.ir;
					r->irc = cputrace.irc;
					r->sr = cputrace.sr;
					r->usp = cputrace.usp;
					r->isp = cputrace.isp;
					r->intmask = cputrace.intmask;
					r->stopped = cputrace.stopped;

					r->msp = cputrace.msp;
					r->vbr = cputrace.vbr;
					r->caar = cputrace.caar;
					r->cacr = cputrace.cacr;
					r->cacheholdingdata020 = cputrace.cacheholdingdata020;
					r->cacheholdingaddr020 = cputrace.cacheholdingaddr020;
					r->prefetch020addr = cputrace.prefetch020addr;
					memcpy(&r->prefetch020, &cputrace.prefetch020, CPU_PIPELINE_MAX * sizeof(uae_u16));
					memcpy(&r->prefetch020_valid, &cputrace.prefetch020_valid, CPU_PIPELINE_MAX * sizeof(uae_u8));
					memcpy(&caches020, &cputrace.caches020, sizeof caches020);

					m68k_setpc(cputrace.pc);
					if (!r->stopped)
					{
						if (cputrace.state > 1)
							Exception(cputrace.state);
						else if (cputrace.state == 1)
							(*cpufunctbl_noret[cputrace.opcode])(cputrace.opcode);
					}
					set_cpu_tracer(false);
					goto cont;
				}
				set_cpu_tracer(false);
				first = false;
			}

			while (!exit)
			{
#if 0
				static int prevopcode;
#endif
				r->instruction_pc = m68k_getpc();

#if 0
				if (regs.irc == 0xfffb) {
					gui_message (_T("OPCODE %04X HAS FAULTY PREFETCH! PC=%08X"), prevopcode, r->instruction_pc);
				}
#endif

				// write_log (_T("%x %04x\n"), r->instruction_pc, regs.irc);

				r->opcode = regs.irc;
#if 0
				prevopcode = r->opcode;
				regs.irc = 0xfffb;
#endif
				// write_log (_T("%08x %04x\n"), r->instruction_pc, opcode);

#if DEBUG_CD32CDTVIO
				out_cd32io(r->instruction_pc);
#endif

				if (cpu_tracer)
				{

#if CPUTRACE_DEBUG
					validate_trace();
#endif
					memcpy(&cputrace.regs, &r->regs, 16 * sizeof(uae_u32));
					cputrace.opcode = r->opcode;
					cputrace.ir = r->ir;
					cputrace.irc = r->irc;
					cputrace.sr = r->sr;
					cputrace.usp = r->usp;
					cputrace.isp = r->isp;
					cputrace.intmask = r->intmask;
					cputrace.stopped = r->stopped;
					cputrace.state = 1;
					cputrace.pc = m68k_getpc();

					cputrace.msp = r->msp;
					cputrace.vbr = r->vbr;
					cputrace.caar = r->caar;
					cputrace.cacr = r->cacr;
					cputrace.cacheholdingdata020 = r->cacheholdingdata020;
					cputrace.cacheholdingaddr020 = r->cacheholdingaddr020;
					cputrace.prefetch020addr = r->prefetch020addr;
					memcpy(&cputrace.prefetch020, &r->prefetch020, CPU_PIPELINE_MAX * sizeof(uae_u16));
					memcpy(&cputrace.prefetch020_valid, &r->prefetch020_valid, CPU_PIPELINE_MAX * sizeof(uae_u8));
					memcpy(&cputrace.caches020, &caches020, sizeof caches020);

					cputrace.memoryoffset = 0;
					cputrace.cyclecounter = cputrace.cyclecounter_pre = cputrace.cyclecounter_post = 0;
					cputrace.readcounter = cputrace.writecounter = 0;
				}

				if (inputrecord_debug & 4)
				{
					if (input_record > 0)
						inprec_recorddebug_cpu(1, r->opcode);
					else if (input_play > 0)
						inprec_playdebug_cpu(1, r->opcode);
				}
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif

				(*cpufunctbl_noret[r->opcode])(r->opcode);

				wait_memory_cycles();
				regs.instruction_cnt++;
				regs.ce020extracycles++;

			cont:
				atari_serial_irq_poll();
				if (r->spcflags || regs.ipl[0] > 0)
				{
					if (do_specialties(0))
						exit = true;
				}
				ipl_fetch_now();
			}
		}
		CATCH(prb)
		{
			bus_error();
			/* cryptodad don't check for ints after bus error
			ipl_fetch_now();
			if (r->spcflags || time_for_interrupt()) {
				if (do_specialties(0))
					exit = true;
			}
			*/
		}
		ENDTRY
	}
}

#ifdef CPUEMU_20

// full prefetch 020 (more compatible)
static void m68k_run_2p()
{
	struct regstruct *r = &regs;
	bool exit = false;
	bool first = true;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{

			if (first)
			{
				if (cpu_tracer < 0)
				{
					memcpy(&r->regs, &cputrace.regs, 16 * sizeof(uae_u32));
					r->ir = cputrace.ir;
					r->irc = cputrace.irc;
					r->sr = cputrace.sr;
					r->usp = cputrace.usp;
					r->isp = cputrace.isp;
					r->intmask = cputrace.intmask;
					r->stopped = cputrace.stopped;

					r->msp = cputrace.msp;
					r->vbr = cputrace.vbr;
					r->caar = cputrace.caar;
					r->cacr = cputrace.cacr;
					r->cacheholdingdata020 = cputrace.cacheholdingdata020;
					r->cacheholdingaddr020 = cputrace.cacheholdingaddr020;
					r->prefetch020addr = cputrace.prefetch020addr;
					memcpy(&r->prefetch020, &cputrace.prefetch020, CPU_PIPELINE_MAX * sizeof(uae_u16));
					memcpy(&r->prefetch020_valid, &cputrace.prefetch020_valid, CPU_PIPELINE_MAX * sizeof(uae_u8));
					memcpy(&caches020, &cputrace.caches020, sizeof caches020);

					m68k_setpc(cputrace.pc);
					if (!r->stopped)
					{
						if (cputrace.state > 1)
							Exception(cputrace.state);
						else if (cputrace.state == 1)
							(*cpufunctbl[cputrace.opcode])(cputrace.opcode);
					}
					set_cpu_tracer(false);
					goto cont;
				}
				set_cpu_tracer(false);
				first = false;
			}

			while (!exit)
			{
				r->instruction_pc = m68k_getpc();
#if CPU_PC_RING
				pistorm_pc_ring_push(regs.instruction_pc);
#endif
				pistorm_fetch_guard(r->instruction_pc);
				r->opcode = regs.irc;

#if DEBUG_CD32CDTVIO
				out_cd32io(m68k_getpc());
#endif

				if (cpu_tracer)
				{

#if CPUTRACE_DEBUG
					validate_trace();
#endif
					memcpy(&cputrace.regs, &r->regs, 16 * sizeof(uae_u32));
					cputrace.opcode = r->opcode;
					cputrace.ir = r->ir;
					cputrace.irc = r->irc;
					cputrace.sr = r->sr;
					cputrace.usp = r->usp;
					cputrace.isp = r->isp;
					cputrace.intmask = r->intmask;
					cputrace.stopped = r->stopped;
					cputrace.state = 1;
					cputrace.pc = m68k_getpc();

					cputrace.msp = r->msp;
					cputrace.vbr = r->vbr;
					cputrace.caar = r->caar;
					cputrace.cacr = r->cacr;
					cputrace.cacheholdingdata020 = r->cacheholdingdata020;
					cputrace.cacheholdingaddr020 = r->cacheholdingaddr020;
					cputrace.prefetch020addr = r->prefetch020addr;
					memcpy(&cputrace.prefetch020, &r->prefetch020, CPU_PIPELINE_MAX * sizeof(uae_u16));
					memcpy(&cputrace.prefetch020_valid, &r->prefetch020_valid, CPU_PIPELINE_MAX * sizeof(uae_u8));
					memcpy(&cputrace.caches020, &caches020, sizeof caches020);

					cputrace.memoryoffset = 0;
					cputrace.cyclecounter = cputrace.cyclecounter_pre = cputrace.cyclecounter_post = 0;
					cputrace.readcounter = cputrace.writecounter = 0;
				}

				if (inputrecord_debug & 4)
				{
					if (input_record > 0)
						inprec_recorddebug_cpu(1, r->opcode);
					else if (input_play > 0)
						inprec_playdebug_cpu(1, r->opcode);
				}
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif

				if (currprefs.cpu_memory_cycle_exact)
				{

					evt_t c = get_cycles();
					(*cpufunctbl[r->opcode])(r->opcode);
					c = get_cycles() - c;
					cpu_cycles = 0;
					if (c <= cpucycleunit)
					{
						cpu_cycles = cpucycleunit;
					}
					regs.instruction_cnt++;
				}
				else
				{

					cpu_cycles = (*cpufunctbl[r->opcode])(r->opcode);
					cpu_cycles = adjust_cycles(cpu_cycles);
					regs.instruction_cnt++;
				}

				if (cpu_cycles > 0)
					x_do_cycles(cpu_cycles);

			cont:
				atari_serial_irq_poll();
				if (r->spcflags || regs.ipl[0] > 0)
				{
					if (do_specialties(cpu_cycles))
						exit = true;
				}
				ipl_fetch_now();
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(cpu_cycles))
					exit = true;
			}
			ipl_fetch_now();
		}
		ENDTRY
	}
}

#endif

#ifdef WITH_THREADED_CPU
static int cpu_thread_run_2(void *v)
{
	bool exit = false;
	struct regstruct *r = &regs;

	cpu_thread_tid = uae_thread_get_id(nullptr);
	__atomic_store_n(&cpu_thread_indirect_mode, 0xff, __ATOMIC_RELEASE);
	__atomic_store_n(&cpu_thread_reset, 0, __ATOMIC_RELEASE);

	cpu_thread_active = 1;
	while (!exit)
	{
		check_debugger();
		TRY(prb)
			{
				while (!exit)
				{
#ifdef PISTORM_ATARI
					if (regs.stopped)
					{
						do_cycles_stop(4);
						intlev();
						continue;
					}
#endif
					r->instruction_pc = m68k_getpc();

					r->opcode = x_get_iword(0);
				count_instr(r->opcode);
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif
				(*cpufunctbl[r->opcode])(r->opcode);

				if (regs.spcflags || cpu_thread_ilvl > 0)
				{
					if (do_specialties_thread())
						exit = true;
				}
				if (regs.stopped)
				{
					uae_sem_wait(&cpu_wakeup_sema);
				}
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties_thread())
					exit = true;
			}
		}
		ENDTRY
	}
	cpu_thread_active = 0;
	return 0;
}
#endif

/* Same thing, but don't use prefetch to get opcode.  */
static void m68k_run_2_000()
{
	struct regstruct *r = &regs;
	bool exit = false;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
			while (!exit)
			{
#ifdef PISTORM_ATARI
				if (regs.stopped)
				{
					do_cycles_stop(4);
					intlev();
					if (r->spcflags)
					{
						if (do_specialties(0))
							exit = true;
					}
					continue;
				}
#endif
				r->instruction_pc = m68k_getpc();
#if CPU_PC_RING
				pistorm_pc_ring_push(r->instruction_pc);
#endif
				pistorm_fetch_guard(r->instruction_pc);

				r->opcode = x_get_iword(0);
				count_instr(r->opcode);
#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif

					cpu_cycles = (*cpufunctbl[r->opcode])(r->opcode) & 0xffff;
					cpu_cycles = adjust_cycles(cpu_cycles);
					do_cycles(cpu_cycles);

#ifdef PISTORM_ATARI
					intlev();
#endif

					if (r->spcflags)
					{
						if (do_specialties(cpu_cycles))
						exit = true;
				}
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(cpu_cycles))
					exit = true;
			}
		}
		ENDTRY
	}
}

static void m68k_run_2_020()
{
#ifdef WITH_THREADED_CPU
	if (currprefs.cpu_thread)
	{
		run_cpu_thread(cpu_thread_run_2);
		return;
	}
#endif

	struct regstruct *r = &regs;
	bool exit = false;

	while (!exit)
	{
		check_debugger();
		TRY(prb)
		{
				while (!exit)
				{
#ifdef PISTORM_ATARI
					if (regs.stopped)
					{
						do_cycles_stop(4);
						intlev();
						if (r->spcflags)
						{
							if (do_specialties(0))
								exit = true;
						}
						continue;
					}
#endif
					r->instruction_pc = m68k_getpc();
#if CPU_PC_RING
					/* same ring as the 68000 loop: with jit off and
					 * PISTORM_CPU_DIAG=1 the RESET dump prints the last
					 * 256 PCs - the jump into the ROM among them */
					pistorm_pc_ring_push(r->instruction_pc);
#endif
					pistorm_fetch_guard(r->instruction_pc);

					r->opcode = x_get_iword(0);
					count_instr(r->opcode);

#ifdef DEBUGGER
				if (debug_opcode_watch)
				{
					debug_trainer_match();
				}
#endif

				cpu_cycles = (*cpufunctbl[r->opcode])(r->opcode) >> 16;
				cpu_cycles = adjust_cycles(cpu_cycles);
				do_cycles(cpu_cycles);

#ifdef PISTORM_ATARI
				intlev();
#endif

				if (r->spcflags)
				{
					if (do_specialties(cpu_cycles))
						exit = true;
				}
			}
		}
		CATCH(prb)
		{
			bus_error();
			if (r->spcflags)
			{
				if (do_specialties(cpu_cycles))
					exit = true;
			}
		}
		ENDTRY
	}
}

/* fake MMU 68k  */
#if 0
static void m68k_run_mmu (void)
{
	for (;;) {
		regs.opcode = get_iiword (0);
		do_cycles (cpu_cycles);
		mmu_backup_regs = regs;
		cpu_cycles = (*cpufunctbl[regs.opcode])(regs.opcode);
		cpu_cycles = adjust_cycles (cpu_cycles);
		if (mmu_triggered)
			mmu_do_hit ();
		if (regs.spcflags) {
			if (do_specialties (cpu_cycles))
				return;
		}
	}
}
#endif

#endif /* CPUEMU_0 */

int in_m68k_go = 0;

#if 0
static void exception2_handle (uaecptr addr, uaecptr fault)
{
	last_addr_for_exception_3 = addr;
	last_fault_for_exception_3 = fault;
	last_writeaccess_for_exception_3 = 0;
	last_fc_for_exception_3 = 0;
	Exception (2);
}
#endif

static bool cpu_hardreset, cpu_keyboardreset;

bool is_hardreset()
{
	return cpu_hardreset;
}
bool is_keyboardreset()
{
	return cpu_keyboardreset;
}

static void warpmode_reset()
{
	if (currprefs.turbo_boot && currprefs.turbo_emulation < 2)
	{
		warpmode(1);
		currprefs.turbo_emulation = changed_prefs.turbo_emulation = 2;
	}
}

void m68k_run(void)
{
	void (*run_func)(void);

	run_func = currprefs.cpu_cycle_exact && currprefs.cpu_model <= 68010 ? m68k_run_1_ce : currprefs.cpu_compatible && currprefs.cpu_model <= 68010 ? m68k_run_1
																					   :
#ifdef JIT
																					   currprefs.cpu_model >= 68020 && currprefs.cachesize ? m68k_run_jit
																					   :
#endif
																					   currprefs.cpu_model == 68030 && currprefs.mmu_model	 ? m68k_run_mmu030
																					   : currprefs.cpu_model == 68040 && currprefs.mmu_model ? m68k_run_mmu040
																					   : currprefs.cpu_model == 68060 && currprefs.mmu_model ? m68k_run_mmu060
																					   :

																					   currprefs.cpu_model >= 68040 && currprefs.cpu_cycle_exact   ? m68k_run_3ce
																					   : currprefs.cpu_model >= 68020 && currprefs.cpu_cycle_exact ? m68k_run_2ce
																					   :

																					   currprefs.cpu_model <= 68020 && currprefs.cpu_compatible	  ? m68k_run_2p
																					   : currprefs.cpu_model == 68030 && currprefs.cpu_compatible ? m68k_run_2p
																					   : currprefs.cpu_model >= 68040 && currprefs.cpu_compatible ? m68k_run_3p
																					   :

																					   currprefs.cpu_model < 68020 ? m68k_run_2_000
																												   : m68k_run_2_020;

	run_func();
}

void m68k_go(int may_quit)
{
	extern addrbank pistorm_dummy_bank; // cryptodad
	int hardboot = 1;

#ifdef WITH_THREADED_CPU
	init_cpu_thread();
#endif
	if (in_m68k_go || !may_quit)
	{
		write_log(_T("Bug! m68k_go is not reentrant.\n"));
		abort();
	}

	reset_frame_rate_hack();
	update_68k_cycles();
	start_cycles = 0;

	set_cpu_tracer(false);

	cpu_prefs_changed_flag = 0;
	in_m68k_go++;
	for (;;)
	{
		int restored = 0;

		cputrace.state = -1;

		if (regs.halted == CPU_HALT_ACCELERATOR_CPU_FALLBACK)
		{
			cpu_halt_clear();
			cpu_do_fallback();
		}

		if (currprefs.inprecfile[0] && input_play)
		{
			inprec_open(currprefs.inprecfile, nullptr);
			changed_prefs.inprecfile[0] = currprefs.inprecfile[0] = 0;
			quit_program = UAE_RESET;
		}
		if (input_play || input_record)
			inprec_startup();

		if (quit_program > 0)
		{
			cpu_keyboardreset = quit_program == UAE_RESET_KEYBOARD;
			cpu_hardreset = ((quit_program == UAE_RESET_HARD ? 1 : 0) || hardboot) != 0;
			hardboot |= quit_program == UAE_RESET_HARD ? 1 : 0;

			if (quit_program == UAE_QUIT)
				break;

			hsync_counter = 0;
			vsync_counter = 0;
			if (quit_program)
			{
				set_cycles(start_cycles);
				clear_events();
			}
			quit_program = 0;

#ifdef SAVESTATE
			if (savestate_state == STATE_DORESTORE)
			{
				savestate_state = STATE_RESTORE;
			}
			if (savestate_state == STATE_RESTORE)
			{
				restore_state(savestate_fname);
				cpu_hardreset = true;
			}
			else if (savestate_state == STATE_REWIND)
			{
				savestate_rewind();
			}
#endif
			if (cpu_hardreset)
			{
				m68k_reset_restore();
			}
			prefs_changed_cpu();
			build_cpufunctbl();
			set_x_funcs();
			set_cycles(start_cycles);
			custom_reset(cpu_hardreset != 0, cpu_keyboardreset);
			m68k_reset2(cpu_hardreset != 0);
			if (cpu_hardreset)
			{
				memory_clear();
				write_info(_T("hardreset, memory cleared\n"));
			}
#ifdef DEBUGGER
			if (debug_dma)
			{
				record_dma_reset(1);
				record_dma_reset(1);
			}
#endif
#ifdef SAVESTATE
			/* We may have been restoring state, but we're done now.  */
			if (isrestore())
			{
				restored = savestate_restore_finish();
#ifdef DEBUGGER
				memory_map_dump();
#endif
				if (currprefs.mmu_model == 68030)
				{
					mmu030_decode_tc(tc_030, true);
				}
				else if (currprefs.mmu_model >= 68040)
				{
					mmu_set_tc(regs.tcr);
				}
				hardboot = 1;
			}
#endif
			if (currprefs.produce_sound == 0)
				eventtab[ev_audio].active = false;
			m68k_setpc_normal(regs.pc);
			check_prefs_changed_audio();

			if (!restored || hsync_counter == 0)
				savestate_check();
			if (input_record == INPREC_RECORD_START)
				input_record = INPREC_RECORD_NORMAL;
			statusline_clear();
		}
		else
		{
			if (input_record == INPREC_RECORD_START)
			{
				input_record = INPREC_RECORD_NORMAL;
				savestate_init();
				hsync_counter = 0;
				vsync_counter = 0;
				savestate_check();
			}
		}

		if (changed_prefs.inprecfile[0] && input_record)
			inprec_prepare_record(savestate_fname[0] ? savestate_fname : nullptr);
#ifdef DEBUGGER
		if (changed_prefs.trainerfile[0])
			debug_init_trainer(changed_prefs.trainerfile);
#endif
		set_cpu_tracer(false);

#ifdef DEBUGGER
		if (debugging)
			debug();
#endif
		if (regs.spcflags & SPCFLAG_MODE_CHANGE)
		{
			if (cpu_prefs_changed_flag & 1)
			{
				uaecptr pc = m68k_getpc();
				prefs_changed_cpu();
				fpu_modechange();
				custom_cpuchange();
				build_cpufunctbl();
				m68k_setpc_normal(pc);
				fill_prefetch();
				update_68k_cycles();
				init_custom();
			}
			if (cpu_prefs_changed_flag & 2)
			{
				fixup_cpu(&changed_prefs);
				currprefs.m68k_speed = changed_prefs.m68k_speed;
				currprefs.m68k_speed_throttle = changed_prefs.m68k_speed_throttle;
				update_68k_cycles();
				target_cpu_speed();
			}
			cpu_prefs_changed_flag = 0;
		}

		set_x_funcs();
		if (hardboot)
		{
			custom_prepare();
			mman_set_barriers(false);
			protect_roms(true);
		}
		if ((cpu_keyboardreset || hardboot) && !restored)
		{
			warpmode_reset();
		}
		cpu_hardreset = false;
		cpu_keyboardreset = false;
		event_wait = true;
		unset_special(SPCFLAG_MODE_CHANGE);

		if (!restored && hardboot)
		{
			uaerandomizeseed();
			uae_u32 s = uaerandgetseed();
			uaesetrandseed(s);
			write_info("rndseed = %08x (%u)\n", s, s);
			// add random delay before CPU starts
			int t = uaerand() & 0x7fff;
			while (t > 255)
			{
				x_do_cycles(255 * CYCLE_UNIT);
				t -= 255;
			}
			x_do_cycles(t * CYCLE_UNIT);
		}

		hardboot = 0;

#ifdef SAVESTATE
		if (restored)
		{
			restored = 0;
			savestate_restore_final();
		}
#endif

		if (!regs.halted)
		{
			// check that PC points to something that looks like memory.
			uaecptr pc = m68k_getpc();
			addrbank *ab = get_mem_bank_real(pc);
			if (ab == nullptr || ab == &pistorm_dummy_bank || (!currprefs.cpu_compatible && !valid_address(pc, 2)) || (pc & 1))
			{ // cryptodad
				cpu_halt(CPU_HALT_INVALID_START_ADDRESS);
			}
		}
		if (regs.halted)
		{
			cpu_halt(regs.halted);
			if (regs.halted < 0)
			{
				haltloop();
				continue;
			}
		}

		m68k_run();

		custom_end_drawing();

		if (quit_program < 0)
		{
			quit_program = -quit_program;
		}
		if (quit_program == UAE_QUIT)
			break;
	}
	protect_roms(false);
	mman_set_barriers(true);
	in_m68k_go--;
}

void m68k_disasm_ea(uaecptr addr, uaecptr *nextpc, int cnt, uae_u32 *seaddr, uae_u32 *deaddr, uaecptr lastpc)
{
	TCHAR *buf;

	if (!cnt)
		return;
	int pcnt = cnt > 0 ? cnt : -cnt;
	buf = xcalloc(TCHAR, (MAX_LINEWIDTH + 1) * pcnt);
	if (!buf)
		return;
#ifdef DEBUGGER
	m68k_disasm_2(buf, MAX_LINEWIDTH * pcnt, addr, nullptr, 0, nextpc, cnt, seaddr, deaddr, lastpc, 1);
#endif
	xfree(buf);
}
void m68k_disasm(uaecptr addr, uaecptr *nextpc, uaecptr lastpc, int cnt)
{
	TCHAR *buf;

	if (!cnt)
		return;
	int pcnt = cnt > 0 ? cnt : -cnt;
	buf = xcalloc(TCHAR, (MAX_LINEWIDTH + 1) * pcnt);
	if (!buf)
		return;
#ifdef DEBUGGER
	m68k_disasm_2(buf, MAX_LINEWIDTH * pcnt, addr, nullptr, 0, nextpc, cnt, nullptr, nullptr, lastpc, 0);
#endif
	console_out_f(_T("%s"), buf);
	xfree(buf);
}

void m68k_dumpstate(uaecptr *nextpc, uaecptr prevpc)
{
	int i, j;
	uaecptr pc = M68K_GETPC;

	MakeSR();
	for (i = 0; i < 8; i++)
	{
		console_out_f(_T("  D%d %08X "), i, m68k_dreg(regs, i));
		if ((i & 3) == 3)
			console_out_f(_T("\n"));
	}
	for (i = 0; i < 8; i++)
	{
		console_out_f(_T("  A%d %08X "), i, m68k_areg(regs, i));
		if ((i & 3) == 3)
			console_out_f(_T("\n"));
	}
	if (regs.s == 0)
		regs.usp = m68k_areg(regs, 7);
	if (regs.s && regs.m)
		regs.msp = m68k_areg(regs, 7);
	if (regs.s && regs.m == 0)
		regs.isp = m68k_areg(regs, 7);
	j = 2;
	console_out_f(_T("USP  %08X ISP  %08X "), regs.usp, regs.isp);
#ifdef DEBUGGER
	for (i = 0; m2cregs[i].regno >= 0; i++)
	{
		if (!movec_illg(m2cregs[i].regno))
		{
			if (!_tcscmp(m2cregs[i].regname, _T("USP")) || !_tcscmp(m2cregs[i].regname, _T("ISP")))
				continue;
			if (j > 0 && (j % 4) == 0)
				console_out_f(_T("\n"));
			console_out_f(_T("%-4s %08X "), m2cregs[i].regname, val_move2c(m2cregs[i].regno));
			j++;
		}
	}
#endif
	if (j > 0)
		console_out_f(_T("\n"));
	console_out_f(_T("SR=%04X T=%d%d S=%d M=%d X=%d N=%d Z=%d V=%d C=%d IM=%d STP=%d\n"),
				  regs.sr, regs.t1, regs.t0, regs.s, regs.m,
				  GET_XFLG(), GET_NFLG(), GET_ZFLG(),
				  GET_VFLG(), GET_CFLG(),
				  regs.intmask, regs.stopped);
#ifdef FPUEMU
	if (currprefs.fpu_model)
	{
		uae_u32 fpsr;
		for (i = 0; i < 8; i++)
		{
			console_out_f(_T("%d: "), i);
			console_out_f(_T("%s "), fpp_print(&regs.fp[i], -1));
			console_out_f(_T("%s "), fpp_print(&regs.fp[i], 0));
			console_out_f(_T("\n"));
		}
		fpsr = fpp_get_fpsr();
		console_out_f(_T("FPSR: %08X FPCR: %08x FPIAR: %08x N=%d Z=%d I=%d NAN=%d\n"),
					  fpsr, regs.fpcr, regs.fpiar,
					  (fpsr & 0x8000000) != 0,
					  (fpsr & 0x4000000) != 0,
					  (fpsr & 0x2000000) != 0,
					  (fpsr & 0x1000000) != 0);
	}
#endif
	if (currprefs.mmu_model == 68030)
	{
		console_out_f(_T("SRP: %llX CRP: %llX\n"), srp_030, crp_030);
		console_out_f(_T("TT0: %08X TT1: %08X TC: %08X\n"), tt0_030, tt1_030, tc_030);
	}
	if (currprefs.cpu_compatible)
	{
		console_out_f(_T("Prefetch"));
		if (currprefs.cpu_model == 68020 || currprefs.cpu_model == 68030)
		{
			console_out_f(_T(" %08x %08x (%d)"),
						  regs.cacheholdingaddr020, regs.cacheholdingdata020, regs.cacheholdingdata_valid);
		}
		for (int i = 0; i < 3; i++)
		{
			uae_u16 w;
#ifdef DEBUGGER
			if (!debug_get_prefetch(i, &w))
				break;
#endif
			struct instr *dp;
			struct mnemolookup *lookup;
			dp = table68k + w;
			for (lookup = lookuptab; lookup->mnemo != dp->mnemo; lookup++)
				;
			console_out_f(_T(" %04x (%s)"), w, lookup->name);
		}
		console_out_f(_T(" Chip latch %08X\n"), regs.chipset_latch_rw);
	}
	if (prevpc != 0xffffffff && pc - prevpc < 100)
	{
		while (prevpc < pc)
		{
			m68k_disasm(prevpc, &prevpc, 0xffffffff, 1);
		}
	}
	m68k_disasm(pc, nextpc, pc, 1);
	if (nextpc)
	{
		console_out_f(_T("Next PC: %08x\n"), *nextpc);
		*nextpc = pc;
	}
}

void m68k_dumpcache(bool dc)
{
	if (!currprefs.cpu_compatible)
		return;
	if (currprefs.cpu_model == 68020)
	{
		if (dc)
		{
			return;
		}
		for (int i = 0; i < CACHELINES020; i += 4)
		{
			for (int j = 0; j < 4; j++)
			{
				int s = i + j;
				uaecptr addr;
				int fc;
				struct cache020 *c = &caches020[s];
				fc = c->tag & 1;
				addr = c->tag & ~1;
				addr |= s << 2;
				console_out_f(_T("%08X%c:%08X%c"), addr, fc ? 'S' : 'U', c->data, c->valid ? '*' : ' ');
			}
			console_out_f(_T("\n"));
		}
	}
	else if (currprefs.cpu_model == 68030)
	{
		for (int i = 0; i < CACHELINES030; i++)
		{
			struct cache030 *c = dc ? &dcaches030[i] : &icaches030[i];
			int fc;
			uaecptr addr;
			if (!dc)
			{
				fc = (c->tag & 1) ? 6 : 2;
			}
			else
			{
				fc = c->fc;
			}
			addr = c->tag & ~1;
			addr |= i << 4;
			console_out_f(_T("%08X %d: "), addr, fc);
			for (int j = 0; j < 4; j++)
			{
				console_out_f(_T("%08X%c "), c->data[j], c->valid[j] ? '*' : ' ');
			}
			console_out_f(_T("\n"));
		}
	}
	else if (currprefs.cpu_model >= 68040)
	{
		uae_u32 tagmask = dc ? cachedtag04060mask : cacheitag04060mask;
		for (int i = 0; i < cachedsets04060; i++)
		{
			struct cache040 *c = dc ? &dcaches040[i] : &icaches040[i];
			for (int j = 0; j < CACHELINES040; j++)
			{
				if (c->valid[j])
				{
					uae_u32 addr = (c->tag[j] & tagmask) | (i << 4);
					write_log(_T("%02d:%d %08x = %08x%c %08x%c %08x%c %08x%c\n"),
							  i, j, addr,
							  c->data[j][0], c->dirty[j][0] ? '*' : ' ',
							  c->data[j][1], c->dirty[j][1] ? '*' : ' ',
							  c->data[j][2], c->dirty[j][2] ? '*' : ' ',
							  c->data[j][3], c->dirty[j][3] ? '*' : ' ');
				}
			}
		}
	}
}

#ifdef SAVESTATE

/* CPU save/restore code */

#define CPUTYPE_EC 1
#define CPUMODE_HALT 1
#define CPUMODE_HALT2 2

uae_u8 *restore_cpu(uae_u8 *src)
{
	int flags, model;
	uae_u32 l;

	changed_prefs.fpu_model = currprefs.fpu_model = 0;
	changed_prefs.mmu_model = currprefs.mmu_model = 0;
	currprefs.cpu_model = changed_prefs.cpu_model = model = restore_u32();
	flags = restore_u32();
	changed_prefs.address_space_24 = false;
	if (flags & CPUTYPE_EC)
		changed_prefs.address_space_24 = true;
	currprefs.address_space_24 = changed_prefs.address_space_24;
	currprefs.cpu_compatible = changed_prefs.cpu_compatible;
	currprefs.cpu_cycle_exact = changed_prefs.cpu_cycle_exact;
	currprefs.cpu_memory_cycle_exact = changed_prefs.cpu_memory_cycle_exact;
	currprefs.blitter_cycle_exact = changed_prefs.blitter_cycle_exact;
	currprefs.cpu_frequency = changed_prefs.cpu_frequency = 0;
	currprefs.cpu_clock_multiplier = changed_prefs.cpu_clock_multiplier = 0;
	for (int i = 0; i < 15; i++)
		regs.regs[i] = restore_u32();
	regs.pc = restore_u32();
	regs.irc = restore_u16();
	regs.ir = restore_u16();
	regs.usp = restore_u32();
	regs.isp = restore_u32();
	regs.sr = restore_u16();
	l = restore_u32();
	if (l & CPUMODE_HALT)
	{
		regs.stopped = (l & CPUMODE_HALT2) ? 2 : 1;
	}
	else
	{
		regs.stopped = 0;
	}
	if (model >= 68010)
	{
		regs.dfc = restore_u32();
		regs.sfc = restore_u32();
		regs.vbr = restore_u32();
	}
	if (model >= 68020)
	{
		regs.caar = restore_u32();
		regs.cacr = restore_u32();
		regs.msp = restore_u32();
	}
	if (model >= 68030)
	{
		crp_030 = fake_crp_030 = restore_u64();
		srp_030 = fake_srp_030 = restore_u64();
		tt0_030 = fake_tt0_030 = restore_u32();
		tt1_030 = fake_tt1_030 = restore_u32();
		tc_030 = fake_tc_030 = restore_u32();
		mmusr_030 = fake_mmusr_030 = restore_u16();
	}
	if (model >= 68040)
	{
		regs.itt0 = restore_u32();
		regs.itt1 = restore_u32();
		regs.dtt0 = restore_u32();
		regs.dtt1 = restore_u32();
		regs.tcr = restore_u32();
		regs.urp = restore_u32();
		regs.srp = restore_u32();
	}
	if (model >= 68060)
	{
		regs.buscr = restore_u32();
		regs.pcr = restore_u32();
	}
	if (flags & 0x80000000)
	{
		int khz = restore_u32();
		restore_u32();
		if (khz > 0 && khz < 800000)
			currprefs.m68k_speed = changed_prefs.m68k_speed = 0;
	}
	set_cpu_caches(true);
	if (flags & 0x40000000)
	{
		if (model == 68020)
		{
			for (auto &i : caches020)
			{
				i.data = restore_u32();
				i.tag = restore_u32();
				i.valid = restore_u8() != 0;
			}
			regs.prefetch020addr = restore_u32();
			regs.cacheholdingaddr020 = restore_u32();
			regs.cacheholdingdata020 = restore_u32();
			if (flags & 0x20000000)
			{
				if (flags & 0x4000000)
				{
					// 3.6 new (back to 16 bits)
					for (int i = 0; i < CPU_PIPELINE_MAX; i++)
					{
						uae_u32 v = restore_u32();
						regs.prefetch020[i] = v >> 16;
						regs.prefetch020_valid[i] = (v & 1) != 0;
					}
				}
				else
				{
					// old
					uae_u32 v = restore_u32();
					regs.prefetch020[0] = v >> 16;
					regs.prefetch020[1] = static_cast<uae_u16>(v);
					v = restore_u32();
					regs.prefetch020[2] = v >> 16;
					regs.prefetch020[3] = static_cast<uae_u16>(v);
					restore_u32();
					restore_u32();
					regs.prefetch020_valid[0] = true;
					regs.prefetch020_valid[1] = true;
					regs.prefetch020_valid[2] = true;
					regs.prefetch020_valid[3] = true;
				}
			}
		}
		else if (model == 68030)
		{
			for (auto &i : icaches030)
			{
				for (int j = 0; j < 4; j++)
				{
					i.data[j] = restore_u32();
					i.valid[j] = restore_u8() != 0;
				}
				i.tag = restore_u32();
			}
			for (auto &i : dcaches030)
			{
				for (int j = 0; j < 4; j++)
				{
					i.data[j] = restore_u32();
					i.valid[j] = restore_u8() != 0;
				}
				i.tag = restore_u32();
			}
			regs.prefetch020addr = restore_u32();
			regs.cacheholdingaddr020 = restore_u32();
			regs.cacheholdingdata020 = restore_u32();
			if (flags & 0x4000000)
			{
				for (int i = 0; i < CPU_PIPELINE_MAX; i++)
				{
					uae_u32 v = restore_u32();
					regs.prefetch020[i] = v >> 16;
					regs.prefetch020_valid[i] = (v & 1) != 0;
				}
			}
			else
			{
				for (int i = 0; i < CPU_PIPELINE_MAX; i++)
				{
					regs.prefetch020[i] = restore_u32();
					regs.prefetch020_valid[i] = false;
				}
			}
		}
		else if (model == 68040)
		{
			if (flags & 0x8000000)
			{
				for (int i = 0; i < ((model == 68060 && (flags & 0x4000000)) ? CACHESETS060 : CACHESETS040); i++)
				{
					for (int j = 0; j < CACHELINES040; j++)
					{
						struct cache040 *c = &icaches040[i];
						c->data[j][0] = restore_u32();
						c->data[j][1] = restore_u32();
						c->data[j][2] = restore_u32();
						c->data[j][3] = restore_u32();
						c->tag[j] = restore_u32();
						c->valid[j] = restore_u16() & 1;
					}
				}
				regs.prefetch020addr = restore_u32();
				regs.cacheholdingaddr020 = restore_u32();
				regs.cacheholdingdata020 = restore_u32();
				for (int i = 0; i < CPU_PIPELINE_MAX; i++)
					regs.prefetch040[i] = restore_u32();
				if (flags & 0x4000000)
				{
					for (int i = 0; i < (model == 68060 ? CACHESETS060 : CACHESETS040); i++)
					{
						for (int j = 0; j < CACHELINES040; j++)
						{
							struct cache040 *c = &dcaches040[i];
							c->data[j][0] = restore_u32();
							c->data[j][1] = restore_u32();
							c->data[j][2] = restore_u32();
							c->data[j][3] = restore_u32();
							c->tag[j] = restore_u32();
							uae_u16 v = restore_u16();
							c->valid[j] = (v & 1) != 0;
							c->dirty[j][0] = (v & 0x10) != 0;
							c->dirty[j][1] = (v & 0x20) != 0;
							c->dirty[j][2] = (v & 0x40) != 0;
							c->dirty[j][3] = (v & 0x80) != 0;
							c->gdirty[j] = c->dirty[j][0] || c->dirty[j][1] || c->dirty[j][2] || c->dirty[j][3];
						}
					}
				}
			}
		}
		if (model >= 68020)
		{
			restore_u32(); // regs.ce020memcycles
			regs.ce020startcycle = regs.ce020endcycle = 0;
			restore_u32();
		}
	}
	if (flags & 0x10000000)
	{
		regs.chipset_latch_rw = restore_u32();
		regs.chipset_latch_read = restore_u32();
		regs.chipset_latch_write = restore_u32();
	}

	regs.pipeline_pos = -1;
	regs.pipeline_stop = 0;
	if ((flags & 0x4000000) && currprefs.cpu_model == 68020)
	{
		regs.pipeline_pos = restore_u16();
		regs.pipeline_r8[0] = restore_u16();
		regs.pipeline_r8[1] = restore_u16();
		regs.pipeline_stop = restore_u16();
	}

	if ((flags & 0x2000000) && currprefs.cpu_model <= 68010)
	{
		int v = restore_u32();
		regs.ird = restore_u16();
		regs.read_buffer = restore_u16();
		regs.write_buffer = restore_u16();
		if (v & 1)
		{
			regs.ipl[0] = restore_s8();
			regs.ipl[1] = restore_s8();
			regs.ipl_pin = restore_s8();
			regs.ipl_pin_p = restore_s8();
			regs.ipl_evt = restore_u64();
			regs.ipl_evt_pre = restore_u64();
			regs.ipl_pin_change_evt = restore_u64();
			regs.ipl_pin_change_evt_p = restore_u64();
		}
	}

	m68k_reset_sr();

	write_log(_T("CPU: %d%s%03d, PC=%08X\n"),
			  model / 1000, flags & 1 ? _T("EC") : _T(""), model % 1000, regs.pc);

	return src;
}

static void fill_prefetch_quick()
{
	if (currprefs.cpu_model >= 68020)
	{
		fill_prefetch();
		return;
	}
	// old statefile compatibility, this needs to done,
	// even in 68000 cycle-exact mode
	regs.ir = get_word(m68k_getpc());
	regs.ird = regs.ir;
	regs.irc = get_word(m68k_getpc() + 2);
}

void restore_cpu_finish(void)
{
	if (!currprefs.fpu_model)
		fpu_reset();
	init_m68k();
	m68k_setpc_normal(regs.pc);
	doint();
	fill_prefetch_quick();
	set_cycles(start_cycles);
	events_schedule();
	// activate_debugger ();
}

uae_u8 *save_cpu_trace(size_t *len, uae_u8 *dstptr)
{
	uae_u8 *dstbak, *dst;

	if (cputrace.state <= 0)
		return nullptr;

	if (dstptr)
		dstbak = dst = dstptr;
	else
		dstbak = dst = xmalloc(uae_u8, 10000);

	save_u32(2 | 4 | 16 | 32 | 64 | 128);
	save_u16(cputrace.opcode);
	for (int i = 0; i < 16; i++)
		save_u32(cputrace.regs[i]);
	save_u32(cputrace.pc);
	save_u16(cputrace.irc);
	save_u16(cputrace.ir);
	save_u32(cputrace.usp);
	save_u32(cputrace.isp);
	save_u16(cputrace.sr);
	save_u16(cputrace.intmask);
	save_u16((cputrace.stopped ? 1 : 0) | (regs.stopped ? 2 : 0));
	save_u16(cputrace.state);
	save_u32(cputrace.cyclecounter);
	save_u32(cputrace.cyclecounter_pre);
	save_u32(cputrace.cyclecounter_post);
	save_u32(cputrace.readcounter);
	save_u32(cputrace.writecounter);
	save_u32(cputrace.memoryoffset);
	write_log(_T("CPUT SAVE: PC=%08x C=%016llX %08x %08x %08x %d %d %d\n"),
			  cputrace.pc, cputrace.startcycles,
			  cputrace.cyclecounter, cputrace.cyclecounter_pre, cputrace.cyclecounter_post,
			  cputrace.readcounter, cputrace.writecounter, cputrace.memoryoffset);
	for (int i = 0; i < cputrace.memoryoffset; i++)
	{
		save_u32(cputrace.ctm[i].addr);
		save_u32(cputrace.ctm[i].data);
		save_u32(cputrace.ctm[i].mode);
		write_log(_T("CPUT%d: %08x %08x %08x %08x\n"), i, cputrace.ctm[i].addr, cputrace.ctm[i].data, cputrace.ctm[i].mode, cputrace.ctm[i].flags);
	}
	save_u32(static_cast<uae_u32>(cputrace.startcycles));

	if (currprefs.cpu_model == 68020)
	{
		for (auto &i : cputrace.caches020)
		{
			save_u32(i.data);
			save_u32(i.tag);
			save_u8(i.valid ? 1 : 0);
		}
		save_u32(cputrace.prefetch020addr);
		save_u32(cputrace.cacheholdingaddr020);
		save_u32(cputrace.cacheholdingdata020);
		for (int i = 0; i < CPU_PIPELINE_MAX; i++)
		{
			save_u16(cputrace.prefetch020[i]);
		}
		for (int i = 0; i < CPU_PIPELINE_MAX; i++)
		{
			save_u32(cputrace.prefetch020[i]);
		}
		for (int i = 0; i < CPU_PIPELINE_MAX; i++)
		{
			save_u8(cputrace.prefetch020_valid[i]);
		}
		save_u16(cputrace.pipeline_pos);
		save_u16(cputrace.pipeline_r8[0]);
		save_u16(cputrace.pipeline_r8[1]);
		save_u16(cputrace.pipeline_stop);
	}

	save_u16(cputrace.ird);
	save_u16(cputrace.read_buffer);
	save_u16(cputrace.writecounter);

	save_u32(cputrace.startcycles >> 32);

	for (int i = 0; i < cputrace.memoryoffset; i++)
	{
		save_u32(cputrace.ctm[i].flags | 4);
	}

	*len = dst - dstbak;
	cputrace.needendcycles = 1;
	return dstbak;
}

uae_u8 *restore_cpu_trace(uae_u8 *src)
{
	cpu_tracer = 0;
	cputrace.state = 0;
	uae_u32 v = restore_u32();
	if (!(v & 2))
		return src;
	cputrace.opcode = restore_u16();
	for (int i = 0; i < 16; i++)
		cputrace.regs[i] = restore_u32();
	cputrace.pc = restore_u32();
	cputrace.irc = restore_u16();
	cputrace.ir = restore_u16();
	cputrace.usp = restore_u32();
	cputrace.isp = restore_u32();
	cputrace.sr = restore_u16();
	cputrace.intmask = restore_u16();
	cputrace.stopped = restore_u16();
	cputrace.state = restore_u16();
	cputrace.cyclecounter = restore_u32();
	cputrace.cyclecounter_pre = restore_u32();
	cputrace.cyclecounter_post = restore_u32();
	cputrace.readcounter = restore_u32();
	cputrace.writecounter = restore_u32();
	cputrace.memoryoffset = restore_u32();
	for (int i = 0; i < cputrace.memoryoffset; i++)
	{
		cputrace.ctm[i].addr = restore_u32();
		cputrace.ctm[i].data = restore_u32();
		cputrace.ctm[i].mode = restore_u32();
	}
	cputrace.startcycles = restore_u32();

	if (v & 4)
	{
		if (currprefs.cpu_model == 68020)
		{
			for (int i = 0; i < CACHELINES020; i++)
			{
				cputrace.caches020[i].data = restore_u32();
				cputrace.caches020[i].tag = restore_u32();
				cputrace.caches020[i].valid = restore_u8() != 0;
			}
			cputrace.prefetch020addr = restore_u32();
			cputrace.cacheholdingaddr020 = restore_u32();
			cputrace.cacheholdingdata020 = restore_u32();
			for (int i = 0; i < CPU_PIPELINE_MAX; i++)
			{
				cputrace.prefetch020[i] = restore_u16();
			}
			if (v & 8)
			{
				// backwards compatibility
				uae_u32 v2 = restore_u32();
				cputrace.prefetch020[0] = v2 >> 16;
				cputrace.prefetch020[1] = static_cast<uae_u16>(v2);
				v2 = restore_u32();
				cputrace.prefetch020[2] = v2 >> 16;
				cputrace.prefetch020[3] = static_cast<uae_u16>(v2);
				restore_u32();
				restore_u32();
				cputrace.prefetch020_valid[0] = true;
				cputrace.prefetch020_valid[1] = true;
				cputrace.prefetch020_valid[2] = true;
				cputrace.prefetch020_valid[3] = true;

				cputrace.prefetch020[0] = cputrace.prefetch020[1];
				cputrace.prefetch020[1] = cputrace.prefetch020[2];
				cputrace.prefetch020[2] = cputrace.prefetch020[3];
				cputrace.prefetch020_valid[3] = false;
			}
			if (v & 16)
			{
				if ((v & 32) && !(v & 8))
				{
					restore_u32();
					restore_u32();
					restore_u32();
					restore_u32();
				}
				for (int i = 0; i < CPU_PIPELINE_MAX; i++)
				{
					cputrace.prefetch020_valid[i] = restore_u8() != 0;
				}
			}
			if (v & 32)
			{
				cputrace.pipeline_pos = restore_u16();
				cputrace.pipeline_r8[0] = restore_u16();
				cputrace.pipeline_r8[1] = restore_u16();
				cputrace.pipeline_stop = restore_u16();
			}
		}
		if (v & 64)
		{
			cputrace.ird = restore_u16();
			cputrace.read_buffer = restore_u16();
			cputrace.write_buffer = restore_u16();
		}

		if (v & 128)
		{
			cputrace.startcycles |= static_cast<uae_u64>(restore_u32()) << 32;
			for (int i = 0; i < cputrace.memoryoffset; i++)
			{
				cputrace.ctm[i].flags = restore_u32();
			}
		}
	}

	cputrace.needendcycles = 1;
	if (v && cputrace.state)
	{
		if (currprefs.cpu_model > 68000)
		{
			if (v & 4)
				cpu_tracer = -1;
			// old format?
			if ((v & (4 | 8)) != (4 | 8) && (v & (32 | 16 | 8 | 4)) != (32 | 16 | 4))
				cpu_tracer = 0;
		}
		else
		{
			cpu_tracer = -1;
		}
	}

	return src;
}

uae_u8 *restore_cpu_extra(uae_u8 *src)
{
	restore_u32();
	uae_u32 flags = restore_u32();

	currprefs.cpu_cycle_exact = changed_prefs.cpu_cycle_exact = (flags & 1) ? true : false;
	currprefs.cpu_memory_cycle_exact = changed_prefs.cpu_memory_cycle_exact = currprefs.cpu_cycle_exact;
	if ((flags & 32) && !(flags & 1))
		currprefs.cpu_memory_cycle_exact = changed_prefs.cpu_memory_cycle_exact = true;
	currprefs.blitter_cycle_exact = changed_prefs.blitter_cycle_exact = currprefs.cpu_cycle_exact;
	currprefs.cpu_compatible = changed_prefs.cpu_compatible = (flags & 2) ? true : false;
	currprefs.cpu_frequency = changed_prefs.cpu_frequency = restore_u32();
	currprefs.cpu_clock_multiplier = changed_prefs.cpu_clock_multiplier = restore_u32();
	// currprefs.cachesize = changed_prefs.cachesize = (flags & 8) ? 8192 : 0;

	currprefs.m68k_speed = changed_prefs.m68k_speed = 0;
	if (flags & 4)
		currprefs.m68k_speed = changed_prefs.m68k_speed = -1;
	if (flags & 16)
		currprefs.m68k_speed = changed_prefs.m68k_speed = (flags >> 24) * CYCLE_UNIT;

	currprefs.cpu060_revision = changed_prefs.cpu060_revision = restore_u8();
	currprefs.fpu_revision = changed_prefs.fpu_revision = restore_u8();

	return src;
}

uae_u8 *save_cpu_extra(size_t *len, uae_u8 *dstptr)
{
	uae_u8 *dstbak, *dst;
	uae_u32 flags;

	if (dstptr)
		dstbak = dst = dstptr;
	else
		dstbak = dst = xmalloc(uae_u8, 1000);
	save_u32(0); // version
	flags = 0;
	flags |= currprefs.cpu_cycle_exact ? 1 : 0;
	flags |= currprefs.cpu_compatible ? 2 : 0;
	flags |= currprefs.m68k_speed < 0 ? 4 : 0;
	flags |= currprefs.cachesize > 0 ? 8 : 0;
	flags |= currprefs.m68k_speed > 0 ? 16 : 0;
	flags |= currprefs.cpu_memory_cycle_exact ? 32 : 0;
	if (currprefs.m68k_speed > 0)
		flags |= (currprefs.m68k_speed / CYCLE_UNIT) << 24;
	save_u32(flags);
	save_u32(currprefs.cpu_frequency);
	save_u32(currprefs.cpu_clock_multiplier);
	save_u8(currprefs.cpu060_revision);
	save_u8(currprefs.fpu_revision);
	*len = dst - dstbak;
	return dstbak;
}

uae_u8 *save_cpu(size_t *len, uae_u8 *dstptr)
{
	uae_u8 *dstbak, *dst;
	int model, khz;

	if (dstptr)
		dstbak = dst = dstptr;
	else
		dstbak = dst = xmalloc(uae_u8, 1000 + 30000);
	model = currprefs.cpu_model;
	save_u32(model);																														/* MODEL */
	save_u32(0x80000000 | 0x40000000 | 0x20000000 | 0x10000000 | 0x8000000 | 0x4000000 | 0x2000000 | (currprefs.address_space_24 ? 1 : 0)); /* FLAGS */
	for (int i = 0; i < 15; i++)
		save_u32(regs.regs[i]); /* D0-D7 A0-A6 */
	save_u32(m68k_getpc());		/* PC */
	save_u16(regs.irc);			/* prefetch */
	save_u16(regs.ir);			/* instruction prefetch */
	MakeSR();
	save_u32(!regs.s ? regs.regs[15] : regs.usp);														   /* USP */
	save_u32(regs.s ? regs.regs[15] : regs.isp);														   /* ISP */
	save_u16(regs.sr);																					   /* SR/CCR */
	save_u32(regs.stopped == 1 ? CPUMODE_HALT : (regs.stopped == 2 ? (CPUMODE_HALT | CPUMODE_HALT2) : 0)); /* flags */
	if (model >= 68010)
	{
		save_u32(regs.dfc); /* DFC */
		save_u32(regs.sfc); /* SFC */
		save_u32(regs.vbr); /* VBR */
	}
	if (model >= 68020)
	{
		save_u32(regs.caar); /* CAAR */
		save_u32(regs.cacr); /* CACR */
		save_u32(regs.msp);	 /* MSP */
	}
	if (model >= 68030)
	{
		if (currprefs.mmu_model)
		{
			save_u64(crp_030);	 /* CRP */
			save_u64(srp_030);	 /* SRP */
			save_u32(tt0_030);	 /* TT0/AC0 */
			save_u32(tt1_030);	 /* TT1/AC1 */
			save_u32(tc_030);	 /* TCR */
			save_u16(mmusr_030); /* MMUSR/ACUSR */
		}
		else
		{
			save_u64(fake_crp_030);	  /* CRP */
			save_u64(fake_srp_030);	  /* SRP */
			save_u32(fake_tt0_030);	  /* TT0/AC0 */
			save_u32(fake_tt1_030);	  /* TT1/AC1 */
			save_u32(fake_tc_030);	  /* TCR */
			save_u16(fake_mmusr_030); /* MMUSR/ACUSR */
		}
	}
	if (model >= 68040)
	{
		save_u32(regs.itt0); /* ITT0 */
		save_u32(regs.itt1); /* ITT1 */
		save_u32(regs.dtt0); /* DTT0 */
		save_u32(regs.dtt1); /* DTT1 */
		save_u32(regs.tcr);	 /* TCR */
		save_u32(regs.urp);	 /* URP */
		save_u32(regs.srp);	 /* SRP */
	}
	if (model >= 68060)
	{
		save_u32(regs.buscr); /* BUSCR */
		save_u32(regs.pcr);	  /* PCR */
	}
	khz = -1;
	if (currprefs.m68k_speed == 0)
	{
		khz = currprefs.ntscmode ? 715909 : 709379;
		if (currprefs.cpu_model >= 68020)
			khz *= 2;
	}
	save_u32(khz); // clock rate in KHz: -1 = fastest possible
	save_u32(0);   // spare
	if (model == 68020)
	{
		for (int i = 0; i < CACHELINES020; i++)
		{
			save_u32(caches020[i].data);
			save_u32(caches020[i].tag);
			save_u8(caches020[i].valid ? 1 : 0);
		}
		save_u32(regs.prefetch020addr);
		save_u32(regs.cacheholdingaddr020);
		save_u32(regs.cacheholdingdata020);
		for (int i = 0; i < CPU_PIPELINE_MAX; i++)
			save_u32((regs.prefetch020[i] << 16) | (regs.prefetch020_valid[i] ? 1 : 0));
	}
	else if (model == 68030)
	{
		for (int i = 0; i < CACHELINES030; i++)
		{
			for (int j = 0; j < 4; j++)
			{
				save_u32(icaches030[i].data[j]);
				save_u8(icaches030[i].valid[j] ? 1 : 0);
			}
			save_u32(icaches030[i].tag);
		}
		for (int i = 0; i < CACHELINES030; i++)
		{
			for (int j = 0; j < 4; j++)
			{
				save_u32(dcaches030[i].data[j]);
				save_u8(dcaches030[i].valid[j] ? 1 : 0);
			}
			save_u32(dcaches030[i].tag);
		}
		save_u32(regs.prefetch020addr);
		save_u32(regs.cacheholdingaddr020);
		save_u32(regs.cacheholdingdata020);
		for (int i = 0; i < CPU_PIPELINE_MAX; i++)
			save_u32(regs.prefetch020[i]);
	}
	else if (model >= 68040)
	{
		for (int i = 0; i < (model == 68060 ? CACHESETS060 : CACHESETS040); i++)
		{
			for (int j = 0; j < CACHELINES040; j++)
			{
				struct cache040 *c = &icaches040[i];
				save_u32(c->data[j][0]);
				save_u32(c->data[j][1]);
				save_u32(c->data[j][2]);
				save_u32(c->data[j][3]);
				save_u32(c->tag[j]);
				save_u16(c->valid[j] ? 1 : 0);
			}
		}
		save_u32(regs.prefetch020addr);
		save_u32(regs.cacheholdingaddr020);
		save_u32(regs.cacheholdingdata020);
		for (int i = 0; i < CPU_PIPELINE_MAX; i++)
		{
			save_u32(regs.prefetch040[i]);
		}
		for (int i = 0; i < (model == 68060 ? CACHESETS060 : CACHESETS040); i++)
		{
			for (int j = 0; j < CACHELINES040; j++)
			{
				struct cache040 *c = &dcaches040[i];
				save_u32(c->data[j][0]);
				save_u32(c->data[j][1]);
				save_u32(c->data[j][2]);
				save_u32(c->data[j][3]);
				save_u32(c->tag[j]);
				uae_u16 v = c->valid[j] ? 1 : 0;
				v |= c->dirty[j][0] ? 0x10 : 0;
				v |= c->dirty[j][1] ? 0x20 : 0;
				v |= c->dirty[j][2] ? 0x40 : 0;
				v |= c->dirty[j][3] ? 0x80 : 0;
				save_u16(v);
			}
		}
	}
	if (currprefs.cpu_model >= 68020)
	{
		save_u32(0); // save_u32 (regs.ce020memcycles);
		save_u32(0);
	}
	save_u32(regs.chipset_latch_rw);
	save_u32(regs.chipset_latch_read);
	save_u32(regs.chipset_latch_write);
	if (currprefs.cpu_model == 68020)
	{
		save_u16(regs.pipeline_pos);
		save_u16(regs.pipeline_r8[0]);
		save_u16(regs.pipeline_r8[1]);
		save_u16(regs.pipeline_stop);
	}
	if (currprefs.cpu_model <= 68010)
	{
		save_u32(1);
		save_u16(regs.ird);
		save_u16(regs.read_buffer);
		save_u16(regs.write_buffer);
		save_s8(regs.ipl[0]);
		save_s8(regs.ipl[1]);
		save_s8(regs.ipl_pin);
		save_s8(regs.ipl_pin_p);
		save_u64(regs.ipl_evt);
		save_u64(regs.ipl_evt_pre);
		save_u64(regs.ipl_pin_change_evt);
		save_u64(regs.ipl_pin_change_evt_p);
	}
	*len = dst - dstbak;
	return dstbak;
}

uae_u8 *save_mmu(size_t *len, uae_u8 *dstptr)
{
	uae_u8 *dstbak, *dst;
	int model;

	model = currprefs.mmu_model;
	if (model != 68030 && model != 68040 && model != 68060)
		return nullptr;
	if (dstptr)
		dstbak = dst = dstptr;
	else
		dstbak = dst = xmalloc(uae_u8, 1000);
	save_u32(model); /* MODEL */
	save_u32(0);	 /* FLAGS */
	*len = dst - dstbak;
	return dstbak;
}

uae_u8 *restore_mmu(uae_u8 *src)
{
	int flags, model;

	changed_prefs.mmu_model = model = restore_u32();
	flags = restore_u32();
	write_log(_T("MMU: %d\n"), model);
	return src;
}

#endif /* SAVESTATE */

static void exception3f(uae_u32 opcode, uaecptr addr, bool writeaccess, bool instructionaccess, bool notinstruction, uaecptr pc, int size, int fc, uae_u16 secondarysr)
{
	if (currprefs.cpu_model >= 68040)
		addr &= ~1;
	if (currprefs.cpu_model >= 68020)
	{
		if (pc == 0xffffffff)
			last_addr_for_exception_3 = regs.instruction_pc;
		else
			last_addr_for_exception_3 = pc;
	}
	else if (pc == 0xffffffff)
	{
		last_addr_for_exception_3 = m68k_getpc();
	}
	else
	{
		last_addr_for_exception_3 = pc;
	}
	last_fault_for_exception_3 = addr;
	last_op_for_exception_3 = opcode;
	last_writeaccess_for_exception_3 = writeaccess;
	last_fc_for_exception_3 = fc >= 0 ? fc : (instructionaccess ? 2 : 1);
	last_notinstruction_for_exception_3 = notinstruction;
	last_size_for_exception_3 = size;
	last_sr_for_exception3 = secondarysr;
	Exception(3);
#if EXCEPTION3_DEBUGGER
	activate_debugger();
#endif
}

void exception3_notinstruction(uae_u32 opcode, uaecptr addr)
{
	last_di_for_exception_3 = 1;
	exception3f(opcode, addr, true, false, true, 0xffffffff, 1, -1, 0);
}
static void exception3_read_special(uae_u32 opcode, uaecptr addr, int size, int fc)
{
	exception3f(opcode, addr, false, false, false, 0xffffffff, size, fc, 0);
}

// 68010 special prefetch handling
void exception3_read_prefetch_only(uae_u32 opcode, uaecptr addr)
{
	if (currprefs.cpu_model == 68010)
	{
		uae_u16 prev = regs.read_buffer;
		x_get_word(addr & ~1);
		regs.irc = regs.read_buffer;
	}
	else
	{
		x_do_cycles(4 * cpucycleunit);
	}
	last_di_for_exception_3 = 0;
	exception3f(opcode, addr, false, true, false, m68k_getpc(), sz_word, -1, 0);
}

// Some hardware accepts address error aborted reads or writes as normal reads/writes.
void exception3_read_prefetch(uae_u32 opcode, uaecptr addr)
{
	x_do_cycles(4 * cpucycleunit);
	last_di_for_exception_3 = 0;
	if (currprefs.cpu_model == 68000)
	{
		m68k_incpci(2);
	}
	exception3f(opcode, addr, false, true, false, m68k_getpc(), sz_word, -1, 0);
}
void exception3_read_prefetch_68040bug(uae_u32 opcode, uaecptr addr, uae_u16 secondarysr)
{
	x_do_cycles(4 * cpucycleunit);
	last_di_for_exception_3 = 0;
	exception3f(opcode | 0x10000, addr, false, true, false, m68k_getpc(), sz_word, -1, secondarysr);
}

void exception3_read_access(uae_u32 opcode, uaecptr addr, int size, int fc)
{
	x_do_cycles(4 * cpucycleunit);
	exception3_read(opcode, addr, size, fc);
}
void exception3_read_access2(uae_u32 opcode, uaecptr addr, int size, int fc)
{
	// (An), -(An) and (An)+ and 68010: read happens twice!
	x_do_cycles(8 * cpucycleunit);
	exception3_read(opcode, addr, size, fc);
}
void exception3_write_access(uae_u32 opcode, uaecptr addr, int size, uae_u32 val, int fc)
{
	x_do_cycles(4 * cpucycleunit);
	exception3_write(opcode, addr, size, val, fc);
}

void exception3_read(uae_u32 opcode, uaecptr addr, int size, int fc)
{
	bool ni = false;
	bool ia = false;
	if (currprefs.cpu_model == 68000 && currprefs.cpu_compatible)
	{
		if (generates_group1_exception(regs.ir) && !(opcode & 0x20000))
		{
			ni = true;
			fc = -1;
		}
		if (opcode & 0x10000)
			ni = true;
		if (opcode & 0x40000)
			ia = true;
		opcode = regs.ir;
	}
	last_di_for_exception_3 = 1;
	exception3f(opcode, addr, false, ia, ni, 0xffffffff, size & 15, fc, 0);
}
void exception3_write(uae_u32 opcode, uaecptr addr, int size, uae_u32 val, int fc)
{
	bool ni = false;
	bool ia = false;
	if (currprefs.cpu_model == 68000 && currprefs.cpu_compatible)
	{
		if (generates_group1_exception(regs.ir) && !(opcode & 0x20000))
		{
			ni = true;
			fc = -1;
		}
		if (opcode & 0x10000)
			ni = true;
		if (opcode & 0x40000)
			ia = true;
		opcode = regs.ir;
	}
	last_di_for_exception_3 = 1;
	regs.write_buffer = val;
	exception3f(opcode, addr, true, ia, ni, 0xffffffff, size & 15, fc, 0);
}

void exception2_setup(uae_u32 opcode, uaecptr addr, bool read, int size, uae_u32 fc)
{
#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
	last_addr_for_exception_3 = jit_in_compiled_code ? regs.instruction_pc : m68k_getpc();
#else
	last_addr_for_exception_3 = m68k_getpc();
#endif
	last_fault_for_exception_3 = addr;
	last_writeaccess_for_exception_3 = read == 0;
	last_op_for_exception_3 = opcode;
	last_fc_for_exception_3 = fc;
	last_notinstruction_for_exception_3 = exception_in_exception != 0;
	last_size_for_exception_3 = size & 15;
	last_di_for_exception_3 = 1;
	hardware_bus_error = 0;

	if (currprefs.cpu_model == 68000 && currprefs.cpu_compatible)
	{
		if (generates_group1_exception(regs.ir) && !(opcode & 0x20000))
		{
			last_notinstruction_for_exception_3 = true;
			fc = -1;
		}
		if (opcode & 0x10000)
			last_notinstruction_for_exception_3 = true;
		if (!(opcode & 0x20000))
			last_op_for_exception_3 = regs.ir;
	}
}

// Common hardware bus error entry point. Both for MMU and non-MMU emulation.
void hardware_exception2(uaecptr addr, uae_u32 v, bool read, bool ins, int size)
{
	extern volatile uint8_t g_buserr;
#if CPU_BUSERR_TRACE
	static uaecptr last_addr;
	static uaecptr last_pc;
	static unsigned repeat_count;
	uaecptr pc = m68k_getpc();

	if (addr != last_addr || pc != last_pc)
	{
		last_addr = addr;
		last_pc = pc;
		repeat_count = 0;
	}
	if (pistorm_cpu_diag() && repeat_count < 8 && pistorm_be_budget())
	{
		/* include instruction_pc and the code bytes AROUND the faulting
		 * instruction (read host-side from the mirror - cannot fault),
		 * so a BERR-trap virtualizer's faulting instruction can be
		 * decoded straight from the log */
		uae_u8 *nm = natmem_offset;
		uaecptr ip = regs.instruction_pc & 0x00FFFFFF;
		fprintf(stderr, "[HWX2] addr=%08X pc=%08X ipc=%08X g_buserr=%u code@ipc:"
				" %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X\n",
				(unsigned)addr, (unsigned)pc, (unsigned)ip,
				(unsigned)g_buserr,
				nm[ip], nm[ip+1], nm[ip+2], nm[ip+3], nm[ip+4],
				nm[ip+5], nm[ip+6], nm[ip+7], nm[ip+8], nm[ip+9]);
		repeat_count++;
	}
#endif

	g_buserr = 0; /* clear now as the following trap jumps god knows where */

	if (currprefs.cpu_model <= 68010 && currprefs.cpu_compatible && HARDWARE_BUS_ERROR_EMULATION)
	{
		hardware_bus_error = 1;
	}
	else if (currprefs.mmu_model)
	{
		if (currprefs.mmu_model == 68030)
		{
			mmu030_hardware_bus_error(addr, v, read, ins, size);
		}
		else
		{
			mmu_hardware_bus_error(addr, v, read, ins, size);
		}

		return;
	}
	else
	{
		int fc = (regs.s ? 4 : 0) | (ins ? 2 : 1);
		if (ismoves_nommu)
		{
			ismoves_nommu = false;
			fc = read ? regs.sfc : regs.dfc;
		}
		// Non-MMU
		exception2_setup(regs.opcode, addr, read, size, fc);

#if defined(JIT_HAS_BUS_ERROR_RECOVERY)
		/* C++ exceptions cannot unwind through JIT-compiled code, and a
		 * longjmp out of a compiled block is NO BETTER: the no-spill
		 * guarded-access trampolines keep guest registers live in host
		 * callee-saved registers, which the longjmp destroys - Exception()
		 * then builds the bus-error frame from STALE regs and the guest
		 * resumes into garbage (field failure: SysInfo's compiled Alt-RAM
		 * scan probed past TT-RAM, one BERR here, exception storm, host
		 * SIGSEGV at a wild PC; boot-time probes survived only because
		 * they run interpreted with regs current). Defer instead: let the
		 * faulting access complete harmlessly, force the block to exit,
		 * and deliver the exception at the dispatch loop with regs
		 * flushed and consistent. exception2_setup() above has already
		 * recorded the fault details for the frame. */
		/* C++ exceptions cannot unwind through JIT-compiled code. When
		 * executing inside JIT code, return to the JIT loop where
		 * Exception() can be called with the M68K state saved above.
		 *
		 * KNOWN LIMITATION (do not "fix" without reading this): from a
		 * COMPILED block the longjmp rolls guest registers back to the
		 * last flush point - the bus-error frame is built from stale
		 * state. Boot-time probes survive this (their catchers longjmp
		 * guest-side and never resume via the frame; months of field
		 * evidence). Handlers that DO resume via the frame can storm
		 * (field case: SysInfo's Alt-RAM scan). Deferring delivery to
		 * the block boundary is NOT the fix: one-instruction catch
		 * windows (EmuTOS $FF8282 machine detection, compiled into its
		 * generic probe helper) then miss the fault and the boot
		 * panics - tried, failed, reverted. The real fix is specmem-
		 * style compilation: faulting-capable accesses compiled with
		 * full register sync, so synchronous delivery has true state. */
		if (jit_in_compiled_code)
		{
			jit_in_interpreter = 0;
			longjmp(jit_bus_error_jmpbuf, 2);
			/* not reached */
		}
#endif
		THROW(2);
	}
}

void exception2_read(uae_u32 opcode, uaecptr addr, int size, int fc)
{
	exception2_setup(opcode, addr, true, size & 15, fc);
	Exception(2);
}

void exception2_write(uae_u32 opcode, uaecptr addr, int size, uae_u32 val, int fc)
{
	exception2_setup(opcode, addr, false, size & 15, fc);
	if (size & 0x100)
	{
		regs.write_buffer = val;
	}
	else
	{
		if (size == sz_byte)
		{
			regs.write_buffer &= 0xff00;
			regs.write_buffer |= val & 0xff;
		}
		else
		{
			regs.write_buffer = val;
		}
	}
	Exception(2);
}

static void exception2_fetch_common(uae_u32 opcode, int offset)
{
	last_fault_for_exception_3 = m68k_getpc() + offset;
	// this is not yet fully correct
	last_addr_for_exception_3 = last_fault_for_exception_3;
	last_writeaccess_for_exception_3 = false;
	last_op_for_exception_3 = opcode;
	last_fc_for_exception_3 = 2;
	last_notinstruction_for_exception_3 = exception_in_exception != 0;
	last_size_for_exception_3 = sz_word;
	last_di_for_exception_3 = 0;
	hardware_bus_error = 0;

	if (currprefs.cpu_model == 68000 && currprefs.cpu_compatible)
	{
		if (generates_group1_exception(regs.ir) && !(opcode & 0x20000))
		{
			last_fc_for_exception_3 |= 8; // set N/I
		}
		if (opcode & 0x10000)
			last_fc_for_exception_3 |= 8;
	}
}

void exception2_fetch_opcode(uae_u32 opcode, int offset, int pcoffset)
{
	exception2_fetch_common(opcode, offset);
	last_addr_for_exception_3 += pcoffset;
	if (currprefs.cpu_model == 68010)
	{
		last_di_for_exception_3 = -1;
	}
	Exception(2);
}

void exception2_fetch(uae_u32 opcode, int offset, int pcoffset)
{
	exception2_fetch_common(opcode, offset);
	last_addr_for_exception_3 += pcoffset;
	Exception(2);
}

/* Instruction fetch from UNDECODED space (the dummy bank) = bus error.
 *
 * The interpreter fetches through regs.pc_p, a direct pointer into
 * natmem, and only re-derives it on a jump - so code that runs off the end
 * of TT-RAM, or a jump into the dummy bank (dm_xlate hands back natmem
 * too), executes the zeros there as ori.b #0,d0 forever. Field cases: Bad
 * Apple 15 Oct slid ~8 MB into the ROM mirror; TOS 3.06 17 Oct ran from
 * the end of TT-RAM to $11000000, the end of the natmem reservation, and
 * the HOST took SIGSEGV. A real 68000/030 with nothing decoding the
 * address takes a bus error on the fetch. pistorm_pc_executable() keeps
 * everything code can legitimately run from (ST-RAM, TT-RAM, TOS ROM,
 * cartridge) out of this. One bank-table load per instruction. */
extern addrbank pistorm_dummy_bank;
extern "C" int pistorm_pc_executable(unsigned int pc);
static inline void pistorm_fetch_guard(uaecptr pc)
{
	if (__builtin_expect(mem_banks[bankindex(pc)] != &pistorm_dummy_bank, 1))
		return;
	if (pistorm_pc_executable(pc))
		return;
	static unsigned shown;
	if (shown < 8) {
		shown++;
		fprintf(stderr, "[CPU] instruction fetch from undecoded $%08X - "
				"bus error (sr %04X)\n", (unsigned)pc, regs.sr);
	}
	exception2_fetch_common(regs.ir, 0);
	THROW(2);
}

bool cpureset(void)
{
	/* RESET hasn't increased PC yet, 1 word offset */
	uaecptr pc;
	// uaecptr ksboot = 0xf80002 - 2;
	uae_u16 ins;
	addrbank *ab;
	bool extreset = false;

	maybe_disable_fpu();
	m68k_reset_delay = currprefs.reset_delay;
	set_special(SPCFLAG_CHECK);
	unset_special(SPCFLAG_CPUINRESET);

	// send_internalevent(INTERNALEVENT_CPURESET);
	warpmode_reset();

	/* Atari: the 68k RESET instruction must pulse the real hardware reset
	 * line (MFP/GLUE/DMA/FDC/sound) WITHOUT resetting the CPU — exactly what
	 * the Musashi path did via cpu_pulse_reset(). custom_reset_cpu() below
	 * only resets Amiga custom chips, so without this the real Atari
	 * peripherals never get reset and EmuTOS spins re-reading them. */
	{
		extern void cpu_pulse_reset(void);
		cpu_pulse_reset();
	}

	// warpmode_reset();
	// if (cpuboard_forced_hardreset()) {
	//	//custom_reset_cpu(false, false);
	// m68k_reset();
	// return true;
	//}
	if (currprefs.cpu_compatible || currprefs.cpu_memory_cycle_exact)
	{
		// custom_reset_cpu(false, false);
		return false;
	}

	pc = m68k_getpc() + 2;
	ab = &get_mem_bank(pc);
	if (ab->check(pc, 2))
	{
		write_info(_T("CPU reset PC=%x (%s)..\n"), pc - 2, ab->name);
#if CPU_PC_RING
		if (pistorm_cpu_diag())
		{
			/* Debug: who brought us here? Dump registers and the top of
			 * both stacks so the call chain into the RESET instruction
			 * can be reconstructed from the log. */
			int i;
			write_log(_T("[RSTDBG] SR=%04X USP=%08X ISP=%08X\n"),
					  regs.sr, (unsigned)regs.usp, (unsigned)regs.isp);
			for (i = 0; i < 8; i++)
				write_log(_T("[RSTDBG] D%d=%08X A%d=%08X\n"), i,
						  (unsigned)m68k_dreg(regs, i), i,
						  (unsigned)m68k_areg(regs, i));
			for (i = 0; i < 12; i++)
				write_log(_T("[RSTDBG] (sp+%02X)=%08X\n"), i * 4,
						  (unsigned)get_long(m68k_areg(regs, 7) + i * 4));
		}
#endif
		ins = get_word(pc);
		// custom_reset_cpu(false, false);
		//  did memory disappear under us?
		if (ab == &get_mem_bank(pc))
			return false;
		// it did
		if ((ins & ~7) == 0x4ed0)
		{
			int reg = ins & 7;
			uae_u32 addr = m68k_areg(regs, reg);
			// if (addr < 0x80000)
			//	addr += 0xf80000;
			write_log(_T("reset/jmp (ax) combination at %08x emulated -> %x\n"), pc, addr);
			m68k_setpc_normal(addr - 2);
			return false;
		}
	}
	// the best we can do, jump directly to ROM entrypoint
	// (which is probably what program wanted anyway)
	// write_log (_T("CPU Reset PC=%x (%s), invalid memory -> %x.\n"), pc, ab->name, ksboot + 2);
	// custom_reset_cpu(false, false);
	m68k_setpc_normal(0x00E00030);

	return false;
}

void do_cycles_stop(int c)
{
	/* Diag (PISTORM_CPU_DIAG=1): the STOP parking lot. A guest frozen
	 * here forever is waiting on an interrupt - the mask says whether
	 * one CAN arrive (intmask 7 = the app HALTED ITSELF, only NMI
	 * wakes it; below 6 = MFP could wake it and our delivery failed).
	 * Field case: Paula parks after its rez switch - gdb could not
	 * read regs (-g1: no variable debug info), so the emulator reports
	 * the state itself, ~once per few million idle laps. */
	if (pistorm_cpu_diag()) {
		static unsigned n;
		if (!(++n & 0x3FFFFF)) {
			/* ep2/4/6 = ipl_task's per-level assertion-episode counters:
			 * frozen between heartbeats = the LINE is silent (fault on
			 * the real-hardware side); climbing while g_irq stays 0 =
			 * ipl_task's gating is eating deliverable interrupts. */
			extern volatile unsigned pistorm_ipl_ep2, pistorm_ipl_ep4,
			                         pistorm_ipl_ep6;
			extern volatile unsigned pistorm_ipl_lat2, pistorm_ipl_lat4,
			                         pistorm_ipl_lat6;
			/* icnt separates "never wakes" (frozen) from "wakes, runs the
			 * VBL handler, loops back into STOP because the handler never
			 * satisfies the wait" (climbing). vec28 = whose level-4
			 * handler runs. frc/vbc/sem = the VBL sysvars a Vsync-style
			 * wait polls (_frclock $462, _vbclock $466, vblsem $452):
			 * the one NOT advancing names the unsatisfied condition. */
			fprintf(stderr, "[STOP] pc=%08X sr=%04X intmask=%d spc=%08X "
					"g_irq=%d g_ipl=%d g_irq_mask=%d ep4=%u lat4=%u "
					"icnt=%llu vec28=%08X frc=%08X vbc=%08X sem=%08X\n",
					m68k_getpc(), regs.sr, regs.intmask, regs.spcflags,
					(int)g_irq, (int)g_ipl, (int)g_irq_mask,
					pistorm_ipl_ep4, pistorm_ipl_lat4,
					(unsigned long long)regs.instruction_cnt,
					get_long(regs.vbr + 0x70),
					get_long(0x462), get_long(0x466), get_long(0x452));
			/* one-shot: the code around the wait, so the loop condition
			 * can be read instead of guessed */
			{
				static int code_dumped;
				if (!code_dumped) {
					code_dumped = 1;
					uae_u32 cpc = m68k_getpc() & 0xFFFFFFFEu;
					fprintf(stderr, "[STOP] code@%08X:", cpc - 16);
					for (int w = -8; w < 12; w++)
						fprintf(stderr, " %04X", get_word(cpc + 2*w));
					fprintf(stderr, "\n");
				}
			}
			/* REAL MFP register dump, every 8th heartbeat: ep6 freezing
			 * mid-tune with VBL alive = level-6 totally silent. A stuck
			 * in-service bit on the REAL chip (an EOI that never landed)
			 * blocks that channel and everything below it - Timer A
			 * stuck would kill replay + Timer C + keyboard in one
			 * stroke, exactly the observed set. We ARE the CPU thread,
			 * so real bus reads are safe here. */
			{
				static unsigned mfp_n;
				if (!(mfp_n++ & 7)) {   /* ps_read_8: file-scope extern "C" above */
					fprintf(stderr, "[STOP-MFP] iera=%02X ierb=%02X "
							"ipra=%02X iprb=%02X isra=%02X isrb=%02X "
							"imra=%02X imrb=%02X tacr=%02X\n",
							ps_read_8(0x00FFFA07u), ps_read_8(0x00FFFA09u),
							ps_read_8(0x00FFFA0Bu), ps_read_8(0x00FFFA0Du),
							ps_read_8(0x00FFFA0Fu), ps_read_8(0x00FFFA11u),
							ps_read_8(0x00FFFA13u), ps_read_8(0x00FFFA15u),
							ps_read_8(0x00FFFA19u));
				}
			}
		}
	}
	c *= cpucycleunit;
	if (!currprefs.cpu_compatible)
	{
		do_cycles(c);
	}
	else
	{
#ifdef DEBUGGER
		if (debug_dma)
		{
			while (c > 0)
			{
				debug_cpu_stop();
				x_do_cycles(c > CYCLE_UNIT ? CYCLE_UNIT : c);
				c -= CYCLE_UNIT;
			}
		}
		else
		{
#endif
			x_do_cycles(c);
#ifdef DEBUGGER
		}
#endif
	}

	/* Atari STOP-wake fix (v3): the STOP wait loop can starve the JIT
	 * dispatcher's g_irq check for milliseconds because the cycle/event
	 * machinery above refills the countdown every iteration, and the
	 * sampler's one-shot SPCFLAG_BRK kick was consumed long ago. Kill the
	 * countdown AFTER the refill so the next block exit reaches the
	 * dispatcher, which delivers through the normal path. Gated on
	 * regs.stopped so it can only fire inside the STOP wait loop (v2
	 * kicked from checkint on every MOVE-to-SR too, storming the run-loop
	 * relaunch safety net during boot). No SPCFLAG is touched. */
	{
		extern volatile uint8_t g_irq;
		if (regs.stopped && g_irq > regs.intmask) {
			if (pissoff >= 0)
				pissoff = -1;
	}
	}
}

void m68k_setstopped(int stoptype)
{
	m68k_set_stop(stoptype);
}

void m68k_resumestopped(void)
{
	if (!regs.stopped)
	{
		return;
	}
	if (regs.stopped == 1)
	{
		// STOP
		m68k_incpci(4);
	}
	else if (regs.stopped == 2)
	{
		// LPSTOP
		m68k_incpci(6);
	}
	m68k_unset_stop();
}

uae_u32 mem_access_delay_word_read(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		v = wait_cpu_cycle_read(addr, 1);
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		v = get_word(addr);
		x_do_cycles_post(4 * cpucycleunit, v);
		break;
	default:
		v = get_word(addr);
		break;
	}
	regs.db = v;
	regs.read_buffer = v;
	return v;
}
uae_u32 mem_access_delay_wordi_read(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		v = wait_cpu_cycle_read(addr, 2);
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		v = get_wordi(addr);
		x_do_cycles_post(4 * cpucycleunit, v);
		break;
	default:
		v = get_wordi(addr);
		break;
	}
	regs.db = v;
	regs.read_buffer = v;
	return v;
}

uae_u32 mem_access_delay_byte_read(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		v = wait_cpu_cycle_read(addr, 0);
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		v = get_byte(addr);
		x_do_cycles_post(4 * cpucycleunit, v);
		break;
	default:
		v = get_byte(addr);
		break;
	}
	regs.db = (v << 8) | v;
	regs.read_buffer = v;
	return v;
}
void mem_access_delay_byte_write(uaecptr addr, uae_u32 v)
{
	regs.db = (v << 8) | v;
	regs.write_buffer = v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		wait_cpu_cycle_write(addr, 0, v);
		return;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		put_byte(addr, v);
		x_do_cycles_post(4 * cpucycleunit, v);
		return;
	}
	put_byte(addr, v);
}
void mem_access_delay_word_write(uaecptr addr, uae_u32 v)
{
	regs.db = v;
	regs.write_buffer = v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		wait_cpu_cycle_write(addr, 1, v);
		return;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		put_word(addr, v);
		x_do_cycles_post(4 * cpucycleunit, v);
		return;
	}
	put_word(addr, v);
}

static void start_020_cycle()
{
	regs.ce020startcycle = get_cycles();
}

static void start_020_cycle_prefetch(bool opcode)
{
	regs.ce020startcycle = get_cycles();
	// back to back prefetch cycles require 2 extra cycles (maybe)
	if (opcode && regs.ce020startcycle == regs.ce020prefetchendcycle && currprefs.cpu_cycle_exact)
	{
		x_do_cycles(2 * cpucycleunit);
		regs.ce020startcycle = get_cycles();
	}
}
static void end_020_cycle()
{
	regs.ce020endcycle = get_cycles();
}
static void end_020_cycle_prefetch(bool opcode)
{
	regs.ce020endcycle = get_cycles();
	if (opcode)
	{
		regs.ce020prefetchendcycle = regs.ce020endcycle;
	}
	else
	{
		regs.ce020prefetchendcycle = regs.ce020startcycle;
	}
}

// this one is really simple and easy
static void fill_icache020(uae_u32 addr, bool opcode)
{
	int index;
	uae_u32 tag;
	uae_u32 data;
	struct cache020 *c;

	regs.fc030 = (regs.s ? 4 : 0) | 2;
	addr &= ~3;
	if (regs.cacheholdingaddr020 == addr)
		return;
	index = (addr >> 2) & (CACHELINES020 - 1);
	tag = regs.s | (addr & ~((CACHELINES020 << 2) - 1));
	c = &caches020[index];
	if ((regs.cacr & 1) && c->valid && c->tag == tag)
	{
		// cache hit
		regs.cacheholdingaddr020 = addr;
		regs.cacheholdingdata020 = c->data;
		regs.cacheholdingdata_valid = 1;
		return;
	}

	// cache miss
#if 0
	// Prefetch apparently can be queued by bus controller
	// even if bus controller is currently processing
	// previous data access.
	// Other combinations are not possible.
	if (!regs.ce020memcycle_data) {
		if (regs.ce020memcycles > 0)
			x_do_cycles (regs.ce020memcycles);
		regs.ce020memcycles = 0;
	}
#endif

	start_020_cycle_prefetch(opcode);
	data = icache_fetch(addr);
	end_020_cycle_prefetch(opcode);

	// enabled and not frozen
	if ((regs.cacr & 1) && !(regs.cacr & 2))
	{
		c->tag = tag;
		c->valid = true;
		c->data = data;
	}
	regs.cacheholdingaddr020 = addr;
	regs.cacheholdingdata020 = data;
	regs.cacheholdingdata_valid = 1;
}

#if MORE_ACCURATE_68020_PIPELINE
#define PIPELINE_DEBUG 0
#if PIPELINE_DEBUG
static uae_u16 pipeline_opcode;
#endif
static void pipeline_020(uaecptr pc)
{
	uae_u16 w = regs.prefetch020[1];

	if (regs.prefetch020_valid[1] == 0)
	{
		regs.pipeline_stop = -1;
		return;
	}
	if (regs.pipeline_pos < 0)
		return;
	if (regs.pipeline_pos > 0)
	{
		// handle annoying 68020+ addressing modes
		if (regs.pipeline_pos == regs.pipeline_r8[0])
		{
			regs.pipeline_r8[0] = 0;
			if (w & 0x100)
			{
				int extra = 0;
				if ((w & 0x30) == 0x20)
					extra += 2;
				if ((w & 0x30) == 0x30)
					extra += 4;
				if ((w & 0x03) == 0x02)
					extra += 2;
				if ((w & 0x03) == 0x03)
					extra += 4;
				regs.pipeline_pos += extra;
			}
			return;
		}
		if (regs.pipeline_pos == regs.pipeline_r8[1])
		{
			regs.pipeline_r8[1] = 0;
			if (w & 0x100)
			{
				int extra = 0;
				if ((w & 0x30) == 0x20)
					extra += 2;
				if ((w & 0x30) == 0x30)
					extra += 4;
				if ((w & 0x03) == 0x02)
					extra += 2;
				if ((w & 0x03) == 0x03)
					extra += 4;
				regs.pipeline_pos += extra;
			}
			return;
		}
	}
	if (regs.pipeline_pos > 2)
	{
		regs.pipeline_pos -= 2;
		// If stop set, prefetches stop 1 word early.
		if (regs.pipeline_stop > 0 && regs.pipeline_pos == 2)
			regs.pipeline_stop = -1;
		return;
	}
	if (regs.pipeline_stop)
	{
		regs.pipeline_stop = -1;
		return;
	}
#if PIPELINE_DEBUG
	pipeline_opcode = w;
#endif
	regs.pipeline_r8[0] = cpudatatbl[w].disp020[0];
	regs.pipeline_r8[1] = cpudatatbl[w].disp020[1];
	regs.pipeline_pos = cpudatatbl[w].length;
#if PIPELINE_DEBUG
	if (!regs.pipeline_pos)
	{
		write_log(_T("Opcode %04x has no size PC=%08x!\n"), w, pc);
	}
#endif
	// illegal instructions, TRAP, TRAPV, A-line, F-line don't stop prefetches
	int branch = cpudatatbl[w].branch;
	if (regs.pipeline_pos > 0 && branch > 0)
	{
		// Short branches (Bcc.s) still do one more prefetch.
#if 0
		// RTS and other unconditional single opcode instruction stop immediately.
		if (branch == 2) {
			// Immediate stop
			regs.pipeline_stop = -1;
		} else {
			// Stop 1 word early than normally
			regs.pipeline_stop = 1;
		}
#else
		regs.pipeline_stop = 1;
#endif
	}
}

#endif

static uae_u32 get_word_ce020_prefetch_2(int o, bool opcode)
{
	uae_u32 pc = m68k_getpc() + o;
	uae_u32 v;

	v = regs.prefetch020[0];
	regs.prefetch020[0] = regs.prefetch020[1];
	regs.prefetch020[1] = regs.prefetch020[2];
#if MORE_ACCURATE_68020_PIPELINE
	pipeline_020(pc);
#endif
	if (pc & 2)
	{
		// branch instruction detected in pipeline: stop fetches until branch executed.
		if (!MORE_ACCURATE_68020_PIPELINE || regs.pipeline_stop >= 0)
		{
			fill_icache020(pc + 2 + 4, opcode);
		}
		regs.prefetch020[2] = regs.cacheholdingdata020 >> 16;
	}
	else
	{
		regs.prefetch020[2] = static_cast<uae_u16>(regs.cacheholdingdata020);
	}
	regs.db = regs.prefetch020[0];
	do_cycles_ce020_internal(2);
	return v;
}

uae_u32 get_word_ce020_prefetch(int o)
{
	return get_word_ce020_prefetch_2(o, false);
}

uae_u32 get_word_ce020_prefetch_opcode(int o)
{
	return get_word_ce020_prefetch_2(o, true);
}

uae_u32 get_word_020_prefetch(int o)
{
	uae_u32 pc = m68k_getpc() + o;
	uae_u32 v;

	v = regs.prefetch020[0];
	regs.prefetch020[0] = regs.prefetch020[1];
	regs.prefetch020[1] = regs.prefetch020[2];
#if MORE_ACCURATE_68020_PIPELINE
	pipeline_020(pc);
#endif
	if (pc & 2)
	{
		// branch instruction detected in pipeline: stop fetches until branch executed.
		if (!MORE_ACCURATE_68020_PIPELINE || regs.pipeline_stop >= 0)
		{
			fill_icache020(pc + 2 + 4, false);
		}
		regs.prefetch020[2] = regs.cacheholdingdata020 >> 16;
	}
	else
	{
		regs.prefetch020[2] = static_cast<uae_u16>(regs.cacheholdingdata020);
	}
	regs.db = regs.prefetch020[0];
	return v;
}

// these are also used by 68030.

#if 0
#define RESET_CE020_CYCLES   \
	regs.ce020memcycles = 0; \
	regs.ce020memcycle_data = true;
#define STORE_CE020_CYCLES \
	unsigned long cycs = get_cycles()
#define ADD_CE020_CYCLES \
	regs.ce020memcycles += get_cycles() - cycs
#endif

uae_u32 mem_access_delay_long_read_ce020(uaecptr addr)
{
	uae_u32 v;
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
		v = wait_cpu_cycle_read_ce020(addr + 0, 1) << 16;
		v |= wait_cpu_cycle_read_ce020(addr + 2, 1) << 0;
		break;
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) != 0)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 1) << 16;
			v |= wait_cpu_cycle_read_ce020(addr + 2, 1) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, -1);
		}
		break;
	case CE_MEMBANK_FAST32:
		v = get_long(addr);
		if ((addr & 3) != 0)
			do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		else
			do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	case CE_MEMBANK_FAST16:
		v = get_long(addr);
		do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		break;
	default:
		v = get_long(addr);
		break;
	}
	end_020_cycle();
	return v;
}

uae_u32 mem_access_delay_longi_read_ce020(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
		v = wait_cpu_cycle_read_ce020(addr + 0, 2) << 16;
		v |= wait_cpu_cycle_read_ce020(addr + 2, 2) << 0;
		break;
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) != 0)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 2) << 16;
			v |= wait_cpu_cycle_read_ce020(addr + 2, 2) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, -2);
		}
		break;
	case CE_MEMBANK_FAST32:
		v = get_longi(addr);
		if ((addr & 3) != 0)
			do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		else
			do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	case CE_MEMBANK_FAST16:
		v = get_longi(addr);
		do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		break;
	default:
		v = get_longi(addr);
		break;
	}
	return v;
}

uae_u32 mem_access_delay_wordi_read_ce020(uaecptr addr)
{
	uae_u32 v;
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) == 3)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 0) << 8;
			v |= wait_cpu_cycle_read_ce020(addr + 1, 0) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, 1);
		}
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		v = get_wordi(addr);
		if ((addr & 3) == 3)
			do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		else
			do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	default:
		v = get_wordi(addr);
		break;
	}
	end_020_cycle();
	return v;
}

uae_u32 mem_access_delay_word_read_ce020(uaecptr addr)
{
	uae_u32 v;
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) == 3)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 0) << 8;
			v |= wait_cpu_cycle_read_ce020(addr + 1, 0) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, 1);
		}
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		v = get_word(addr);
		if ((addr & 3) == 3)
			do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		else
			do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	default:
		v = get_word(addr);
		break;
	}
	end_020_cycle();
	return v;
}

uae_u32 mem_access_delay_byte_read_ce020(uaecptr addr)
{
	uae_u32 v;
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		v = wait_cpu_cycle_read_ce020(addr, 0);
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		v = get_byte(addr);
		do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	default:
		v = get_byte(addr);
		break;
	}
	end_020_cycle();
	return v;
}

void mem_access_delay_byte_write_ce020(uaecptr addr, uae_u32 v)
{
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		wait_cpu_cycle_write_ce020(addr, 0, v);
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		put_byte(addr, v);
		do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	default:
		put_byte(addr, v);
		break;
	}
	end_020_cycle();
}

void mem_access_delay_word_write_ce020(uaecptr addr, uae_u32 v)
{
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) == 3)
		{
			wait_cpu_cycle_write_ce020(addr + 0, 0, (v >> 8) & 0xff);
			wait_cpu_cycle_write_ce020(addr + 1, 0, (v >> 0) & 0xff);
		}
		else
		{
			wait_cpu_cycle_write_ce020(addr + 0, 1, v);
		}
		break;
	case CE_MEMBANK_FAST16:
	case CE_MEMBANK_FAST32:
		put_word(addr, v);
		if ((addr & 3) == 3)
			do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		else
			do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	default:
		put_word(addr, v);
		break;
	}
	end_020_cycle();
}

void mem_access_delay_long_write_ce020(uaecptr addr, uae_u32 v)
{
	start_020_cycle();
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
		wait_cpu_cycle_write_ce020(addr + 0, 1, (v >> 16) & 0xffff);
		wait_cpu_cycle_write_ce020(addr + 2, 1, (v >> 0) & 0xffff);
		break;
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) != 0)
		{
			wait_cpu_cycle_write_ce020(addr + 0, 1, (v >> 16) & 0xffff);
			wait_cpu_cycle_write_ce020(addr + 2, 1, (v >> 0) & 0xffff);
		}
		else
		{
			wait_cpu_cycle_write_ce020(addr + 0, -1, v);
		}
		break;
	case CE_MEMBANK_FAST32:
		put_long(addr, v);
		if ((addr & 3) != 0)
			do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		else
			do_cycles_ce020_mem(1 * CPU020_MEM_CYCLE, v);
		break;
	case CE_MEMBANK_FAST16:
		put_long(addr, v);
		do_cycles_ce020_mem(2 * CPU020_MEM_CYCLE, v);
		break;
	default:
		put_long(addr, v);
		break;
	}
	end_020_cycle();
}

// 68030 caches aren't so simple as 68020 cache..

STATIC_INLINE struct cache030 *geticache030(struct cache030 *cp, uaecptr addr, uae_u32 *tagp, int *lwsp)
{
	int index, lws;
	uae_u32 tag;
	struct cache030 *c;

	addr &= ~3;
	index = (addr >> 4) & (CACHELINES030 - 1);
	tag = regs.s | (addr & ~((CACHELINES030 << 4) - 1));
	lws = (addr >> 2) & 3;
	c = &cp[index];
	*tagp = tag;
	*lwsp = lws;
	return c;
}

STATIC_INLINE void update_icache030(struct cache030 *c, uae_u32 val, uae_u32 tag, int lws)
{
	if (c->tag != tag)
		c->valid[0] = c->valid[1] = c->valid[2] = c->valid[3] = false;
	c->tag = tag;
	c->valid[lws] = true;
	c->data[lws] = val;
}

STATIC_INLINE struct cache030 *getdcache030(struct cache030 *cp, uaecptr addr, uae_u32 *tagp, int *lwsp)
{
	int index, lws;
	uae_u32 tag;
	struct cache030 *c;

	addr &= ~3;
	index = (addr >> 4) & (CACHELINES030 - 1);
	tag = addr & ~((CACHELINES030 << 4) - 1);
	lws = (addr >> 2) & 3;
	c = &cp[index];
	*tagp = tag;
	*lwsp = lws;
	return c;
}

STATIC_INLINE void update_dcache030(struct cache030 *c, uae_u32 val, uae_u32 tag, uae_u8 fc, int lws)
{
	if (c->tag != tag)
		c->valid[0] = c->valid[1] = c->valid[2] = c->valid[3] = false;
	c->tag = tag;
	c->fc = fc;
	c->valid[lws] = true;
	c->data[lws] = val;
}

static bool maybe_icache030(uae_u32 addr)
{
	int lws;
	uae_u32 tag;
	struct cache030 *c;

	regs.fc030 = (regs.s ? 4 : 0) | 2;
	addr &= ~3;
	if (regs.cacheholdingaddr020 == addr || regs.cacheholdingdata_valid == 0)
		return true;
	c = geticache030(icaches030, addr, &tag, &lws);
	if ((regs.cacr & 1) && c->valid[lws] && c->tag == tag)
	{
		// cache hit
		regs.cacheholdingaddr020 = addr;
		regs.cacheholdingdata020 = c->data[lws];
		return true;
	}
	return false;
}

static void fill_icache030(uae_u32 addr)
{
	int lws;
	uae_u32 tag;
	uae_u32 data;
	struct cache030 *c;

	regs.fc030 = (regs.s ? 4 : 0) | 2;
	addr &= ~3;
	if (regs.cacheholdingaddr020 == addr || regs.cacheholdingdata_valid == 0)
		return;
	c = geticache030(icaches030, addr, &tag, &lws);
	if ((regs.cacr & 1) && c->valid[lws] && c->tag == tag)
	{
		// cache hit
		regs.cacheholdingaddr020 = addr;
		regs.cacheholdingdata020 = c->data[lws];
		return;
	}

	TRY(prb2)
	{
		// cache miss
		if (currprefs.cpu_cycle_exact)
		{
			regs.ce020memcycle_data = false;
			start_020_cycle_prefetch(false);
			data = icache_fetch(addr);
			end_020_cycle_prefetch(false);
		}
		else
		{
			data = icache_fetch(addr);
		}
	}
	CATCH(prb2)
	{
		// Bus error/MMU access fault: Delayed exception.
		regs.cacheholdingdata_valid = 0;
		regs.cacheholdingaddr020 = 0xffffffff;
		regs.cacheholdingdata020 = 0xffffffff;
		end_020_cycle_prefetch(false);
		STOPTRY;
		return;
	}
	ENDTRY

	if (mmu030_cache_state & CACHE_ENABLE_INS)
	{
		if ((regs.cacr & 0x03) == 0x01)
		{
			// instruction cache not frozen and enabled
			update_icache030(c, data, tag, lws);
		}

		// Do burst fetch if enabled, cache is not frozen, all line slots invalid, and 32-bit CPU local bus (no chip ram).
		//
		// Burst cycles 2-4 are handled by the 030 bus controller rather than the sequencing unit.
		// The MMU only translates the first cache fetch (above) and the following 3 fetches increment
		// address lines A2-A3 (optionally via external hardware).  If a bus error occurs, no exception
		// is generated and the remaining cache line slots are left invalid.
		//
		if ((mmu030_cache_state & CACHE_ENABLE_INS_BURST) && (regs.cacr & 0x11) == 0x11)
		{
			if (c->valid[0] + c->valid[1] + c->valid[2] + c->valid[3] == 1)
			{
				uaecptr physaddr = addr;
				if (currprefs.mmu_model)
				{
					physaddr = mmu030_translate(addr, regs.s != 0, false, false);
				}

				if (ce_banktype[physaddr >> 16] == CE_MEMBANK_FAST32)
				{
					int i;
					for (i = 0; i < 4; i++)
					{
						if (c->valid[i])
							break;
					}
					uaecptr baddr = physaddr & ~15;

					if (currprefs.mmu_model)
					{
						TRY(prb)
						{
							// TODO: Need memory functions for burst row and burst column access.
							for (int j = 0; j < 3; j++)
							{
								i++;
								i &= 3;
								c->data[i] = get_longi(baddr + i * 4);
								c->valid[i] = true;

								if (currprefs.cpu_cycle_exact)
									do_cycles_ce020_mem(1 * (CPU020_MEM_CYCLE - 1), c->data[i]);
							}
						}
						CATCH(prb)
						{
							; // abort burst fetch if bus error, do not report it.
						}
						ENDTRY
					}
					else
					{
						for (int j = 0; j < 3; j++)
						{
							i++;
							i &= 3;
							c->data[i] = get_longi(baddr + i * 4);
							c->valid[i] = true;

							if (currprefs.cpu_cycle_exact)
								do_cycles_ce020_mem(1 * (CPU020_MEM_CYCLE - 1), c->data[i]);
						}
					}
				}
			}
		}
	}
	regs.cacheholdingaddr020 = addr;
	regs.cacheholdingdata020 = data;
}

#if VALIDATE_68030_DATACACHE
static void validate_dcache030(void)
{
	for (int i = 0; i < CACHELINES030; i++)
	{
		struct cache030 *c = &dcaches030[i];
		uae_u32 addr = c->tag & ~((CACHELINES030 << 4) - 1);
		addr |= i << 4;
		for (int j = 0; j < 4; j++)
		{
			if (c->valid[j])
			{
				uae_u32 v = get_long(addr);
				if (v != c->data[j])
				{
					write_log(_T("Address %08x data cache mismatch %08x != %08x\n"), addr, v, c->data[j]);
				}
			}
			addr += 4;
		}
	}
}

static void validate_dcache030_read(uae_u32 addr, uae_u32 ov, int size)
{
	uae_u32 ov2;
	if (size == 2)
	{
		ov2 = get_long(addr);
	}
	else if (size == 1)
	{
		ov2 = get_word(addr);
		ov &= 0xffff;
	}
	else
	{
		ov2 = get_byte(addr);
		ov &= 0xff;
	}
	if (ov2 != ov)
	{
		write_log(_T("Address read %08x data cache mismatch %08x != %08x\n"), addr, ov2, ov);
	}
}
#endif

// and finally the worst part, 68030 data cache..
static void write_dcache030x(uaecptr addr, uae_u32 val, uae_u32 size, uae_u32 fc)
{
	if (regs.cacr & 0x100)
	{
		static const uae_u32 mask[3] = {0xff000000, 0xffff0000, 0xffffffff};
		struct cache030 *c1, *c2;
		int lws1, lws2;
		uae_u32 tag1, tag2;
		int aligned = addr & 3;
		int wa = regs.cacr & 0x2000;
		int width = 8 << size;
		int offset = 8 * aligned;
		int hit;

		c1 = getdcache030(dcaches030, addr, &tag1, &lws1);
		hit = c1->tag == tag1 && c1->fc == fc && c1->valid[lws1];

		// Write-allocate can create new valid cache entry if
		// long aligned long write and MMU CI is not active.
		// All writes ignore external CIIN signal.
		// CACHE_DISABLE_ALLOCATE = emulation only method to disable WA caching completely.

		if (width == 32 && offset == 0 && wa)
		{
			if (!(mmu030_cache_state & CACHE_DISABLE_MMU) && !(mmu030_cache_state & CACHE_DISABLE_ALLOCATE))
			{
				update_dcache030(c1, val, tag1, fc, lws1);
#if VALIDATE_68030_DATACACHE
				validate_dcache030();
#endif
			}
			else if (hit)
			{
				// Does real 68030 do this if MMU cache inhibited?
				c1->valid[lws1] = false;
			}
			return;
		}

		if (hit || wa)
		{
			if (hit)
			{
				uae_u32 val_left_aligned = val << (32 - width);
				c1->data[lws1] &= ~(mask[size] >> offset);
				c1->data[lws1] |= val_left_aligned >> offset;
			}
			else
			{
				c1->valid[lws1] = false;
			}
		}

		// do we need to update a 2nd cache entry ?
		if (width + offset > 32)
		{
			c2 = getdcache030(dcaches030, addr + 4, &tag2, &lws2);
			hit = c2->tag == tag2 && c2->fc == fc && c2->valid[lws2];
			if (hit || wa)
			{
				if (hit)
				{
					c2->data[lws2] &= 0xffffffff >> (width + offset - 32);
					c2->data[lws2] |= val << (32 - (width + offset - 32));
				}
				else
				{
					c2->valid[lws2] = false;
				}
			}
		}
#if VALIDATE_68030_DATACACHE
		validate_dcache030();
#endif
	}
}

void write_dcache030_bput(uaecptr addr, uae_u32 v, uae_u32 fc)
{
	regs.fc030 = fc;
	dcache_bput(addr, v);
	write_dcache030x(addr, v, 0, fc);
}
void write_dcache030_wput(uaecptr addr, uae_u32 v, uae_u32 fc)
{
	regs.fc030 = fc;
	dcache_wput(addr, v);
	write_dcache030x(addr, v, 1, fc);
}
void write_dcache030_lput(uaecptr addr, uae_u32 v, uae_u32 fc)
{
	regs.fc030 = fc;
	dcache_lput(addr, v);
	write_dcache030x(addr, v, 2, fc);
}

// 68030 MMU bus fault retry case, direct write, store to cache if enabled
void write_dcache030_retry(uaecptr addr, uae_u32 v, uae_u32 fc, int size, int flags)
{
	regs.fc030 = fc;
	mmu030_put_generic(addr, v, fc, size, flags);
	write_dcache030x(addr, v, size, fc);
}

static void dcache030_maybe_burst(uaecptr addr, struct cache030 *c, int lws)
{
	// Do burst fetch if enabled, cache not frozen, all line slots invalid, and 32-bit CPU local bus (no chip ram).
	// (See notes about burst fetches in icache routines)
	if (c->valid[0] + c->valid[1] + c->valid[2] + c->valid[3] == 1)
	{
		uaecptr physaddr = addr;
		if (currprefs.mmu_model)
		{
			physaddr = mmu030_translate(addr, regs.s != 0, true, false);
		}

		if (ce_banktype[physaddr >> 16] == CE_MEMBANK_FAST32)
		{
			int i;
			for (i = 0; i < 4; i++)
			{
				if (c->valid[i])
					break;
			}
			uaecptr baddr = physaddr & ~15;

			if (currprefs.mmu_model)
			{
				TRY(prb)
				{
					// TODO: Need memory functions for burst row and burst column access.
					for (int j = 0; j < 3; j++)
					{
						i++;
						i &= 3;
						c->data[i] = get_long(baddr + i * 4);
						c->valid[i] = true;

						if (currprefs.cpu_cycle_exact)
							do_cycles_ce020_mem(1 * (CPU020_MEM_CYCLE - 1), c->data[i]);
					}
				}
				CATCH(prb)
				{
					; // abort burst fetch if bus error
				}
				ENDTRY
			}
			else
			{
				for (int j = 0; j < 3; j++)
				{
					i++;
					i &= 3;
					c->data[i] = get_long(baddr + i * 4);
					c->valid[i] = true;

					if (currprefs.cpu_cycle_exact)
						do_cycles_ce020_mem(1 * (CPU020_MEM_CYCLE - 1), c->data[i]);
				}
			}
		}
#if VALIDATE_68030_DATACACHE
		validate_dcache030();
#endif
	}
}

#ifdef DEBUGGER
static uae_u32 read_dcache030_debug(uaecptr addr, uae_u32 size, uae_u32 fc, bool *cached)
{
	static const uae_u32 mask[3] = {0x000000ff, 0x0000ffff, 0xffffffff};
	struct cache030 *c1, *c2;
	int lws1, lws2;
	uae_u32 tag1, tag2;
	int aligned = addr & 3;
	uae_u32 v1, v2;
	int width = 8 << size;
	int offset = 8 * aligned;
	uae_u32 out;

	*cached = false;
	if (!currprefs.cpu_data_cache)
	{
		if (size == 0)
			return get_byte_debug(addr);
		if (size == 1)
			return get_word_debug(addr);
		return get_long_debug(addr);
	}

	c1 = getdcache030(dcaches030, addr, &tag1, &lws1);
	addr &= ~3;
	if (!c1->valid[lws1] || c1->tag != tag1 || c1->fc != fc)
	{
		v1 = get_long_debug(addr);
	}
	else
	{
		// Cache hit, inhibited caching do not prevent read hits.
		v1 = c1->data[lws1];
		*cached = true;
	}

	// only one long fetch needed?
	if (width + offset <= 32)
	{
		out = v1 >> (32 - (offset + width));
		out &= mask[size];
		return out;
	}

	// no, need another one
	addr += 4;
	c2 = getdcache030(dcaches030, addr, &tag2, &lws2);
	if (!c2->valid[lws2] || c2->tag != tag2 || c2->fc != fc)
	{
		v2 = get_long_debug(addr);
	}
	else
	{
		v2 = c2->data[lws2];
		*cached = true;
	}

	uae_u64 v64 = (static_cast<uae_u64>(v1) << 32) | v2;
	out = static_cast<uae_u32>(v64 >> (64 - (offset + width)));
	out &= mask[size];
	return out;
}
#endif

static bool read_dcache030_2(uaecptr addr, uae_u32 size, uae_u32 *valp)
{
	// data cache enabled?
	if (!(regs.cacr & 0x100))
		return false;

	uae_u32 addr_o = addr;
	uae_u32 fc = regs.fc030;
	static const uae_u32 mask[3] = {0x000000ff, 0x0000ffff, 0xffffffff};
	struct cache030 *c1, *c2;
	int lws1, lws2;
	uae_u32 tag1, tag2;
	int aligned = addr & 3;
	uae_u32 v1, v2;
	int width = 8 << size;
	int offset = 8 * aligned;
	uae_u32 out;

	c1 = getdcache030(dcaches030, addr, &tag1, &lws1);
	addr &= ~3;
	if (!c1->valid[lws1] || c1->tag != tag1 || c1->fc != fc)
	{
		// MMU validate address, returns zero if valid but uncacheable
		// throws bus error if invalid
		uae_u8 cs = dcache_check(addr_o, false, size);
		if (!(cs & CACHE_ENABLE_DATA))
			return false;
		v1 = dcache_lget(addr);
		update_dcache030(c1, v1, tag1, fc, lws1);
		if ((cs & CACHE_ENABLE_DATA_BURST) && (regs.cacr & 0x1100) == 0x1100)
			dcache030_maybe_burst(addr, c1, lws1);
#if VALIDATE_68030_DATACACHE
		validate_dcache030();
#endif
	}
	else
	{
		// Cache hit, inhibited caching do not prevent read hits.
		v1 = c1->data[lws1];
	}

	// only one long fetch needed?
	if (width + offset <= 32)
	{
		out = v1 >> (32 - (offset + width));
		out &= mask[size];
#if VALIDATE_68030_DATACACHE
		validate_dcache030_read(addr_o, out, size);
#endif
		*valp = out;
		return true;
	}

	// no, need another one
	addr += 4;
	c2 = getdcache030(dcaches030, addr, &tag2, &lws2);
	if (!c2->valid[lws2] || c2->tag != tag2 || c2->fc != fc)
	{
		uae_u8 cs = dcache_check(addr, false, 2);
		if (!(cs & CACHE_ENABLE_DATA))
			return false;
		v2 = dcache_lget(addr);
		update_dcache030(c2, v2, tag2, fc, lws2);
		if ((cs & CACHE_ENABLE_DATA_BURST) && (regs.cacr & 0x1100) == 0x1100)
			dcache030_maybe_burst(addr, c2, lws2);
#if VALIDATE_68030_DATACACHE
		validate_dcache030();
#endif
	}
	else
	{
		v2 = c2->data[lws2];
	}

	uae_u64 v64 = (static_cast<uae_u64>(v1) << 32) | v2;
	out = static_cast<uae_u32>(v64 >> (64 - (offset + width)));
	out &= mask[size];

#if VALIDATE_68030_DATACACHE
	validate_dcache030_read(addr_o, out, size);
#endif
	*valp = out;
	return true;
}

static uae_u32 read_dcache030(uaecptr addr, uae_u32 size, uae_u32 fc)
{
	uae_u32 val;
	regs.fc030 = fc;

	if (!read_dcache030_2(addr, size, &val))
	{
		// read from memory, data cache is disabled or inhibited.
		if (size == 2)
			return dcache_lget(addr);
		else if (size == 1)
			return dcache_wget(addr);
		else
			return dcache_bget(addr);
	}
	return val;
}

// 68030 MMU bus fault retry case, either read from cache or use direct reads
uae_u32 read_dcache030_retry(uaecptr addr, uae_u32 fc, int size, int flags)
{
	uae_u32 val;
	regs.fc030 = fc;

	if (!read_dcache030_2(addr, size, &val))
	{
		return mmu030_get_generic(addr, fc, size, flags);
	}
	return val;
}

uae_u32 read_dcache030_bget(uaecptr addr, uae_u32 fc)
{
	return read_dcache030(addr, 0, fc);
}
uae_u32 read_dcache030_wget(uaecptr addr, uae_u32 fc)
{
	return read_dcache030(addr, 1, fc);
}
uae_u32 read_dcache030_lget(uaecptr addr, uae_u32 fc)
{
	return read_dcache030(addr, 2, fc);
}

uae_u32 read_dcache030_mmu_bget(uaecptr addr)
{
	return read_dcache030_bget(addr, (regs.s ? 4 : 0) | 1);
}
uae_u32 read_dcache030_mmu_wget(uaecptr addr)
{
	return read_dcache030_wget(addr, (regs.s ? 4 : 0) | 1);
}
uae_u32 read_dcache030_mmu_lget(uaecptr addr)
{
	return read_dcache030_lget(addr, (regs.s ? 4 : 0) | 1);
}
void write_dcache030_mmu_bput(uaecptr addr, uae_u32 val)
{
	write_dcache030_bput(addr, val, (regs.s ? 4 : 0) | 1);
}
void write_dcache030_mmu_wput(uaecptr addr, uae_u32 val)
{
	write_dcache030_wput(addr, val, (regs.s ? 4 : 0) | 1);
}
void write_dcache030_mmu_lput(uaecptr addr, uae_u32 val)
{
	write_dcache030_lput(addr, val, (regs.s ? 4 : 0) | 1);
}

uae_u32 read_dcache030_lrmw_mmu_fcx(uaecptr addr, uae_u32 size, int fc)
{
	if (currprefs.cpu_data_cache)
	{
		mmu030_cache_state = CACHE_DISABLE_MMU;
		if (size == 0)
			return read_dcache030_bget(addr, fc);
		if (size == 1)
			return read_dcache030_wget(addr, fc);
		return read_dcache030_lget(addr, fc);
	}
	else
	{
		if (size == 0)
			return read_data_030_bget(addr);
		if (size == 1)
			return read_data_030_wget(addr);
		return read_data_030_lget(addr);
	}
}
uae_u32 read_dcache030_lrmw_mmu(uaecptr addr, uae_u32 size)
{
	return read_dcache030_lrmw_mmu_fcx(addr, size, (regs.s ? 4 : 0) | 1);
}
void write_dcache030_lrmw_mmu_fcx(uaecptr addr, uae_u32 val, uae_u32 size, int fc)
{
	if (currprefs.cpu_data_cache)
	{
		mmu030_cache_state = CACHE_DISABLE_MMU;
		if (size == 0)
			write_dcache030_bput(addr, val, fc);
		else if (size == 1)
			write_dcache030_wput(addr, val, fc);
		else
			write_dcache030_lput(addr, val, fc);
	}
	else
	{
		if (size == 0)
			write_data_030_bput(addr, val);
		else if (size == 1)
			write_data_030_wput(addr, val);
		else
			write_data_030_lput(addr, val);
	}
}
void write_dcache030_lrmw_mmu(uaecptr addr, uae_u32 val, uae_u32 size)
{
	write_dcache030_lrmw_mmu_fcx(addr, val, size, (regs.s ? 4 : 0) | 1);
}

static void do_access_or_bus_error(uaecptr pc, uaecptr pcnow)
{
	// TODO: handle external bus errors
	if (!currprefs.mmu_model)
		return;
	if (pc != 0xffffffff)
		regs.instruction_pc = pc;
	mmu030_opcode = -1;
	mmu030_page_fault(pcnow, true, -1, 0);
}

static uae_u32 get_word_ce030_prefetch_2(int o)
{
	uae_u32 pc = m68k_getpc() + o;
	uae_u32 v;

	v = regs.prefetch020[0];
	regs.prefetch020[0] = regs.prefetch020[1];
	regs.prefetch020[1] = regs.prefetch020[2];
#if MORE_ACCURATE_68020_PIPELINE
	pipeline_020(pc);
#endif
	if (pc & 2)
	{
		// branch instruction detected in pipeline: stop fetches until branch executed.
		if (!MORE_ACCURATE_68020_PIPELINE || regs.pipeline_stop >= 0)
		{
			fill_icache030(pc + 2 + 4);
		}
		else
		{
			if (regs.cacheholdingdata_valid > 0)
				regs.cacheholdingdata_valid++;
		}
		regs.prefetch020[2] = regs.cacheholdingdata020 >> 16;
	}
	else
	{
		pc += 4;
		// cacheholdingdata020 may be invalid if RTE from bus error
		if ((!MORE_ACCURATE_68020_PIPELINE || regs.pipeline_stop >= 0) && regs.cacheholdingaddr020 != pc)
		{
			fill_icache030(pc);
		}
		regs.prefetch020[2] = static_cast<uae_u16>(regs.cacheholdingdata020);
	}
	regs.db = regs.prefetch020[0];
	do_cycles_ce020_internal(2);
	return v;
}

uae_u32 get_word_ce030_prefetch(int o)
{
	return get_word_ce030_prefetch_2(o);
}
uae_u32 get_word_ce030_prefetch_opcode(int o)
{
	return get_word_ce030_prefetch_2(o);
}

uae_u32 get_word_030_prefetch(int o)
{
	uae_u32 pc = m68k_getpc() + o;
	uae_u32 v;

	v = regs.prefetch020[0];
	regs.prefetch020[0] = regs.prefetch020[1];
	regs.prefetch020[1] = regs.prefetch020[2];
	regs.prefetch020_valid[0] = regs.prefetch020_valid[1];
	regs.prefetch020_valid[1] = regs.prefetch020_valid[2];
	regs.prefetch020_valid[2] = false;
	if (!regs.prefetch020_valid[1])
	{
		if (regs.pipeline_stop)
		{
			regs.db = regs.prefetch020[0];
			return v;
		}
		do_access_or_bus_error(0xffffffff, pc + 4);
	}
#if MORE_ACCURATE_68020_PIPELINE
	pipeline_020(pc);
#endif
	if (pc & 2)
	{
		// branch instruction detected in pipeline: stop fetches until branch executed.
		if (!MORE_ACCURATE_68020_PIPELINE || regs.pipeline_stop >= 0)
		{
			fill_icache030(pc + 2 + 4);
		}
		else
		{
			if (regs.cacheholdingdata_valid > 0)
				regs.cacheholdingdata_valid++;
		}
		regs.prefetch020[2] = regs.cacheholdingdata020 >> 16;
	}
	else
	{
		pc += 4;
		// cacheholdingdata020 may be invalid if RTE from bus error
		if ((!MORE_ACCURATE_68020_PIPELINE || regs.pipeline_stop >= 0) && regs.cacheholdingaddr020 != pc)
		{
			fill_icache030(pc);
		}
		regs.prefetch020[2] = static_cast<uae_u16>(regs.cacheholdingdata020);
	}
	regs.prefetch020_valid[2] = regs.cacheholdingdata_valid;
	regs.db = regs.prefetch020[0];
	return v;
}

uae_u32 get_word_icache030(uaecptr addr)
{
	fill_icache030(addr);
	return regs.cacheholdingdata020 >> ((addr & 2) ? 0 : 16);
}
uae_u32 get_long_icache030(uaecptr addr)
{
	uae_u32 v;
	fill_icache030(addr);
	if ((addr & 2) == 0)
		return regs.cacheholdingdata020;
	v = regs.cacheholdingdata020 << 16;
	fill_icache030(addr + 4);
	v |= regs.cacheholdingdata020 >> 16;
	return v;
}

uae_u32 fill_icache040(uae_u32 addr)
{
	int index, lws;
	uae_u32 tag, addr2;
	struct cache040 *c;
	int line;

	addr2 = addr & ~15;
	lws = (addr >> 2) & 3;

	if (regs.prefetch020addr == addr2)
	{
		return regs.prefetch040[lws];
	}

	if (regs.cacr & 0x8000)
	{
		uae_u8 cs = mmu_cache_state;

		if (!(ce_cachable[addr >> 16] & CACHE_ENABLE_INS))
			cs = CACHE_DISABLE_MMU;

		index = (addr >> 4) & cacheisets04060mask;
		tag = addr & cacheitag04060mask;
		c = &icaches040[index];
		for (int i = 0; i < CACHELINES040; i++)
		{
			if (c->valid[cache_lastline] && c->tag[cache_lastline] == tag)
			{
				// cache hit
				if (!(cs & CACHE_ENABLE_INS) || (cs & CACHE_DISABLE_MMU))
				{
					c->valid[cache_lastline] = false;
					goto end;
				}
				if ((lws & 1) != icachehalfline)
				{
					icachehalfline ^= 1;
					icachelinecnt++;
				}
				return c->data[cache_lastline][lws];
			}
			cache_lastline++;
			cache_lastline &= (CACHELINES040 - 1);
		}
		// cache miss
		regs.prefetch020addr = 0xffffffff;
		regs.prefetch040[0] = icache_fetch(addr2 + 0);
		regs.prefetch040[1] = icache_fetch(addr2 + 4);
		regs.prefetch040[2] = icache_fetch(addr2 + 8);
		regs.prefetch040[3] = icache_fetch(addr2 + 12);
		regs.prefetch020addr = addr2;
		if (!(cs & CACHE_ENABLE_INS) || (cs & CACHE_DISABLE_MMU))
			goto end;
		if (regs.cacr & 0x00004000) // 68060 NAI
			goto end;
		if (c->valid[0] && c->valid[1] && c->valid[2] && c->valid[3])
		{
			line = icachelinecnt & (CACHELINES040 - 1);
			icachehalfline = (lws & 1) ? 0 : 1;
		}
		else
		{
			for (line = 0; line < CACHELINES040; line++)
			{
				if (c->valid[line] == false)
					break;
			}
		}
		c->tag[line] = tag;
		c->valid[line] = true;
		c->data[line][0] = regs.prefetch040[0];
		c->data[line][1] = regs.prefetch040[1];
		c->data[line][2] = regs.prefetch040[2];
		c->data[line][3] = regs.prefetch040[3];
		if ((lws & 1) != icachehalfline)
		{
			icachehalfline ^= 1;
			icachelinecnt++;
		}
		return c->data[line][lws];
	}

end:
	if (regs.prefetch020addr == addr2)
		return regs.prefetch040[lws];
	regs.prefetch020addr = addr2;
	regs.prefetch040[0] = icache_fetch(addr2 + 0);
	regs.prefetch040[1] = icache_fetch(addr2 + 4);
	regs.prefetch040[2] = icache_fetch(addr2 + 8);
	regs.prefetch040[3] = icache_fetch(addr2 + 12);
	return regs.prefetch040[lws];
}

STATIC_INLINE void do_cycles_c040_mem(int clocks, uae_u32 val)
{
	x_do_cycles_post(clocks * cpucycleunit, val);
}

uae_u32 mem_access_delay_longi_read_c040(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
		v = wait_cpu_cycle_read_ce020(addr + 0, 2) << 16;
		v |= wait_cpu_cycle_read_ce020(addr + 2, 2) << 0;
		break;
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) != 0)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 2) << 16;
			v |= wait_cpu_cycle_read_ce020(addr + 2, 2) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, -2);
		}
		break;
	case CE_MEMBANK_FAST16:
		v = get_longi(addr);
		do_cycles_c040_mem(1, v);
		break;
	case CE_MEMBANK_FAST32:
		v = get_longi(addr);
		break;
	default:
		v = get_longi(addr);
		break;
	}
	return v;
}
uae_u32 mem_access_delay_long_read_c040(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
		v = wait_cpu_cycle_read_ce020(addr + 0, 1) << 16;
		v |= wait_cpu_cycle_read_ce020(addr + 2, 1) << 0;
		break;
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) != 0)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 1) << 16;
			v |= wait_cpu_cycle_read_ce020(addr + 2, 1) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, -1);
		}
		break;
	case CE_MEMBANK_FAST16:
		v = get_long(addr);
		do_cycles_c040_mem(1, v);
		break;
	case CE_MEMBANK_FAST32:
		v = get_long(addr);
		break;
	default:
		v = get_long(addr);
		break;
	}
	return v;
}

uae_u32 mem_access_delay_word_read_c040(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) == 3)
		{
			v = wait_cpu_cycle_read_ce020(addr + 0, 0) << 8;
			v |= wait_cpu_cycle_read_ce020(addr + 1, 0) << 0;
		}
		else
		{
			v = wait_cpu_cycle_read_ce020(addr, 1);
		}
		break;
	case CE_MEMBANK_FAST16:
		v = get_word(addr);
		do_cycles_c040_mem(2, v);
		break;
	case CE_MEMBANK_FAST32:
		v = get_word(addr);
		break;
	default:
		v = get_word(addr);
		break;
	}
	return v;
}

uae_u32 mem_access_delay_byte_read_c040(uaecptr addr)
{
	uae_u32 v;
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		v = wait_cpu_cycle_read_ce020(addr, 0);
		break;
	case CE_MEMBANK_FAST16:
		v = get_byte(addr);
		do_cycles_c040_mem(1, v);
		break;
	case CE_MEMBANK_FAST32:
		v = get_byte(addr);
		break;
	default:
		v = get_byte(addr);
		break;
	}
	return v;
}

void mem_access_delay_byte_write_c040(uaecptr addr, uae_u32 v)
{
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		wait_cpu_cycle_write_ce020(addr, 0, v);
		break;
	case CE_MEMBANK_FAST16:
		put_byte(addr, v);
		do_cycles_c040_mem(1, v);
		break;
	case CE_MEMBANK_FAST32:
		put_byte(addr, v);
		break;
	default:
		put_byte(addr, v);
		break;
	}
}

void mem_access_delay_word_write_c040(uaecptr addr, uae_u32 v)
{
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) == 3)
		{
			wait_cpu_cycle_write_ce020(addr + 0, 0, (v >> 8) & 0xff);
			wait_cpu_cycle_write_ce020(addr + 1, 0, (v >> 0) & 0xff);
		}
		else
		{
			wait_cpu_cycle_write_ce020(addr + 0, 1, v);
		}
		break;
	case CE_MEMBANK_FAST16:
		put_word(addr, v);
		if ((addr & 3) == 3)
			do_cycles_c040_mem(2, v);
		else
			do_cycles_c040_mem(1, v);
		break;
	case CE_MEMBANK_FAST32:
		put_word(addr, v);
		break;
	default:
		put_word(addr, v);
		break;
	}
}

void mem_access_delay_long_write_c040(uaecptr addr, uae_u32 v)
{
	switch (ce_banktype[addr >> 16])
	{
	case CE_MEMBANK_CHIP16:
		wait_cpu_cycle_write_ce020(addr + 0, 1, (v >> 16) & 0xffff);
		wait_cpu_cycle_write_ce020(addr + 2, 1, (v >> 0) & 0xffff);
		break;
	case CE_MEMBANK_CHIP32:
		if ((addr & 3) != 0)
		{
			wait_cpu_cycle_write_ce020(addr + 0, 1, (v >> 16) & 0xffff);
			wait_cpu_cycle_write_ce020(addr + 2, 1, (v >> 0) & 0xffff);
		}
		else
		{
			wait_cpu_cycle_write_ce020(addr + 0, -1, v);
		}
		break;
	case CE_MEMBANK_FAST16:
		put_long(addr, v);
		do_cycles_c040_mem(1, v);
		break;
	case CE_MEMBANK_FAST32:
		put_long(addr, v);
		break;
	default:
		put_long(addr, v);
		break;
	}
}

static uae_u32 dcache040_get_data(uaecptr addr, struct cache040 *c, int line, int size)
{
	static const uae_u32 mask[3] = {0x000000ff, 0x0000ffff, 0xffffffff};
	int offset = (addr & 15) * 8;
	int offset32 = offset & 31;
	int slot = offset / 32;
	int width = 8 << size;
	uae_u32 vv;

	if (offset32 + width <= 32)
	{
		uae_u32 v = c->data[line][slot];
		v >>= 32 - (offset32 + width);
		v &= mask[size];
		vv = v;
	}
	else
	{
#if VALIDATE_68040_DATACACHE
		if (slot >= 3)
		{
			write_log(_T("invalid dcache040_get_data!\n"));
			return 0;
		}
#endif
		uae_u64 v = c->data[line][slot];
		v <<= 32;
		v |= c->data[line][slot + 1];
		v >>= 64 - (offset32 + width);
		vv = v & mask[size];
	}
	return vv;
}

static void dcache040_update(uaecptr addr, struct cache040 *c, int line, uae_u32 val, int size)
{
	static const uae_u64 mask64[3] = {0xff, 0xffff, 0xffffffff};
	static const uae_u32 mask32[3] = {0xff, 0xffff, 0xffffffff};
	int offset = (addr & 15) * 8;
	int offset32 = offset & 31;
	int slot = offset / 32;
	int width = 8 << size;

#if VALIDATE_68040_DATACACHE > 1
	validate_dcache040();
#endif

	if (offset32 + width <= 32)
	{
		int shift = 32 - (offset32 + width);
		uae_u32 v = c->data[line][slot];
		v &= ~(mask32[size] << shift);
		v |= val << shift;
		c->data[line][slot] = v;
		c->dirty[line][slot] = true;
	}
	else
	{
#if VALIDATE_68040_DATACACHE
		if (slot >= 3)
		{
			write_log(_T("invalid dcache040_update!\n"));
			return;
		}
#endif
		int shift = 64 - (offset32 + width);
		uae_u64 v = c->data[line][slot];
		v <<= 32;
		v |= c->data[line][slot + 1];
		v &= ~(mask64[size] << shift);
		v |= static_cast<uae_u64>(val) << shift;
		c->data[line][slot] = v >> 32;
		c->dirty[line][slot] = true;
		c->data[line][slot + 1] = static_cast<uae_u32>(v);
		c->dirty[line][slot + 1] = true;
	}
	c->gdirty[line] = true;
}

static int dcache040_fill_line(int index, uae_u32 tag, uaecptr addr)
{
	// cache miss
	struct cache040 *c = &dcaches040[index];
	int line;
	if (c->valid[0] && c->valid[1] && c->valid[2] && c->valid[3])
	{
		// all lines allocated, choose one, push and invalidate.
		line = dcachelinecnt & (CACHELINES040 - 1);
		dcachelinecnt++;
		dcache040_push_line(index, line, false, true);
	}
	else
	{
		// at least one invalid
		for (line = 0; line < CACHELINES040; line++)
		{
			if (c->valid[line] == false)
				break;
		}
	}
	c->tag[line] = tag;
	c->dirty[line][0] = false;
	c->dirty[line][1] = false;
	c->dirty[line][2] = false;
	c->dirty[line][3] = false;
	c->gdirty[line] = false;
	c->data[line][0] = dcache_lget(addr + 0);
	c->data[line][1] = dcache_lget(addr + 4);
	c->data[line][2] = dcache_lget(addr + 8);
	c->data[line][3] = dcache_lget(addr + 12);
	c->valid[line] = true;
	return line;
}

#ifdef DEBUGGER
static uae_u32 read_dcache040_debug(uae_u32 addr, int size, bool *cached)
{
	int index;
	uae_u32 tag;
	struct cache040 *c;
	int line;
	uae_u32 addr_o = addr;
	uae_u8 cs = mmu_cache_state;

	*cached = false;
	if (!currprefs.cpu_data_cache)
		goto nocache;
	if (!(regs.cacr & 0x80000000))
		goto nocache;

	addr &= ~15;
	index = (addr >> 4) & cachedsets04060mask;
	tag = addr & cachedtag04060mask;
	c = &dcaches040[index];
	for (line = 0; line < CACHELINES040; line++)
	{
		if (c->valid[line] && c->tag[line] == tag)
		{
			// cache hit
			return dcache040_get_data(addr_o, c, line, size);
		}
	}
nocache:
	if (size == 0)
		return get_byte_debug(addr);
	if (size == 1)
		return get_word_debug(addr);
	return get_long_debug(addr);
}
#endif

static uae_u32 read_dcache040(uae_u32 addr, int size, uae_u32 (*fetch)(uaecptr))
{
	int index;
	uae_u32 tag;
	struct cache040 *c;
	int line;
	uae_u32 addr_o = addr;
	uae_u8 cs = mmu_cache_state;

	if (!(regs.cacr & 0x80000000))
		goto nocache;

#if VALIDATE_68040_DATACACHE > 1
	validate_dcache040();
#endif

	// Simple because 68040+ caches physical addresses (68030 caches logical addresses)
	if (!(ce_cachable[addr >> 16] & CACHE_ENABLE_DATA))
		cs = CACHE_DISABLE_MMU;

	addr &= ~15;
	index = (addr >> 4) & cachedsets04060mask;
	tag = addr & cachedtag04060mask;
	c = &dcaches040[index];
	for (line = 0; line < CACHELINES040; line++)
	{
		if (c->valid[line] && c->tag[line] == tag)
		{
			// cache hit
			dcachelinecnt++;
			// Cache hit but MMU disabled: do not cache, push and invalidate possible existing line
			if (cs & CACHE_DISABLE_MMU)
			{
				dcache040_push_line(index, line, false, true);
				goto nocache;
			}
			return dcache040_get_data(addr_o, c, line, size);
		}
	}
	// Cache miss
	// 040+ always caches whole line
	if ((cs & CACHE_DISABLE_MMU) || !(cs & CACHE_ENABLE_DATA) || (cs & CACHE_DISABLE_ALLOCATE) || (regs.cacr & 0x40000000))
	{
	nocache:
		return fetch(addr_o);
	}
	// Allocate new cache line, return requested data.
	line = dcache040_fill_line(index, tag, addr);
	return dcache040_get_data(addr_o, c, line, size);
}

static void write_dcache040(uae_u32 addr, uae_u32 val, int size, void (*store)(uaecptr, uae_u32))
{
	static const uae_u32 mask[3] = {0x000000ff, 0x0000ffff, 0xffffffff};
	int index;
	uae_u32 tag;
	struct cache040 *c;
	int line;
	uae_u32 addr_o = addr;
	uae_u8 cs = mmu_cache_state;

	val &= mask[size];

	if (!(regs.cacr & 0x80000000))
		goto nocache;

	if (!(ce_cachable[addr >> 16] & CACHE_ENABLE_DATA))
		cs = CACHE_DISABLE_MMU;

	addr &= ~15;
	index = (addr >> 4) & cachedsets04060mask;
	tag = addr & cachedtag04060mask;
	c = &dcaches040[index];
	for (line = 0; line < CACHELINES040; line++)
	{
		if (c->valid[line] && c->tag[line] == tag)
		{
			// cache hit
			dcachelinecnt++;
			// Cache hit but MMU disabled: do not cache, push and invalidate possible existing line
			if (cs & CACHE_DISABLE_MMU)
			{
				dcache040_push_line(index, line, false, true);
				goto nocache;
			}
			dcache040_update(addr_o, c, line, val, size);
			// If not copyback mode: push modifications immediately (write-through)
			if (!(cs & CACHE_ENABLE_COPYBACK) || DISABLE_68040_COPYBACK)
			{
				dcache040_push_line(index, line, true, false);
			}
			return;
		}
	}
	// Cache miss
	// 040+ always caches whole line
	// Writes misses in write-through mode don't allocate new cache lines
	if (!(cs & CACHE_ENABLE_DATA) || (cs & CACHE_DISABLE_MMU) || (cs & CACHE_DISABLE_ALLOCATE) || !(cs & CACHE_ENABLE_COPYBACK) || (regs.cacr & 0x40000000))
	{
	nocache:
		store(addr_o, val);
		return;
	}
	// Allocate new cache line and update it with new data.
	line = dcache040_fill_line(index, tag, addr);
	dcache040_update(addr_o, c, line, val, size);
	if (DISABLE_68040_COPYBACK)
	{
		dcache040_push_line(index, line, true, false);
	}
}

// really unoptimized
uae_u32 get_word_icache040(uaecptr addr)
{
	uae_u32 v = fill_icache040(addr);
	return v >> ((addr & 2) ? 0 : 16);
}
uae_u32 get_long_icache040(uaecptr addr)
{
	uae_u32 v1, v2;
	v1 = fill_icache040(addr);
	if ((addr & 2) == 0)
		return v1;
	v2 = fill_icache040(addr + 4);
	return (v2 >> 16) | (v1 << 16);
}
uae_u32 get_ilong_cache_040(int o)
{
	return get_long_icache040(m68k_getpci() + o);
}
uae_u32 get_iword_cache_040(int o)
{
	return get_word_icache040(m68k_getpci() + o);
}

void put_long_cache_040(uaecptr addr, uae_u32 v)
{
	int offset = addr & 15;
	// access must not cross cachelines
	if (offset < 13)
	{
		write_dcache040(addr, v, 2, dcache_lput);
	}
	else if (offset == 13 || offset == 15)
	{
		write_dcache040(addr + 0, v >> 24, 0, dcache_bput);
		write_dcache040(addr + 1, v >> 8, 1, dcache_wput);
		write_dcache040(addr + 3, v >> 0, 0, dcache_bput);
	}
	else if (offset == 14)
	{
		write_dcache040(addr + 0, v >> 16, 1, dcache_wput);
		write_dcache040(addr + 2, v >> 0, 1, dcache_wput);
	}
}
void put_word_cache_040(uaecptr addr, uae_u32 v)
{
	int offset = addr & 15;
	if (offset < 15)
	{
		write_dcache040(addr, v, 1, dcache_wput);
	}
	else
	{
		write_dcache040(addr + 0, v >> 8, 0, dcache_bput);
		write_dcache040(addr + 1, v >> 0, 0, dcache_bput);
	}
}
void put_byte_cache_040(uaecptr addr, uae_u32 v)
{
	write_dcache040(addr, v, 0, dcache_bput);
}

uae_u32 get_long_cache_040(uaecptr addr)
{
	uae_u32 v;
	int offset = addr & 15;
	if (offset < 13)
	{
		v = read_dcache040(addr, 2, dcache_lget);
	}
	else if (offset == 13 || offset == 15)
	{
		v = read_dcache040(addr + 0, 0, dcache_bget) << 24;
		v |= read_dcache040(addr + 1, 1, dcache_wget) << 8;
		v |= read_dcache040(addr + 3, 0, dcache_bget) << 0;
	}
	else /* if (offset == 14) */
	{
		v = read_dcache040(addr + 0, 1, dcache_wget) << 16;
		v |= read_dcache040(addr + 2, 1, dcache_wget) << 0;
	}
	return v;
}
uae_u32 get_word_cache_040(uaecptr addr)
{
	uae_u32 v;
	int offset = addr & 15;
	if (offset < 15)
	{
		v = read_dcache040(addr, 1, dcache_wget);
	}
	else
	{
		v = read_dcache040(addr + 0, 0, dcache_bget) << 8;
		v |= read_dcache040(addr + 1, 0, dcache_bget) << 0;
	}
	return v;
}
uae_u32 get_byte_cache_040(uaecptr addr)
{
	return read_dcache040(addr, 0, dcache_bget);
}
uae_u32 next_iword_cache040()
{
	uae_u32 r = get_word_icache040(m68k_getpci());
	m68k_incpci(2);
	return r;
}
uae_u32 next_ilong_cache040()
{
	uae_u32 r = get_long_icache040(m68k_getpci());
	m68k_incpci(4);
	return r;
}

#ifdef DEBUGGER
uae_u32 get_byte_cache_debug(uaecptr addr, bool *cached)
{
	*cached = false;
	if (currprefs.cpu_model == 68030)
	{
		return read_dcache030_debug(addr, 0, regs.s ? 5 : 1, cached);
	}
	else if (currprefs.cpu_model >= 68040)
	{
		return read_dcache040_debug(addr, 0, cached);
	}
	return get_byte_debug(addr);
}
uae_u32 get_word_cache_debug(uaecptr addr, bool *cached)
{
	*cached = false;
	if (currprefs.cpu_model == 68030)
	{
		return read_dcache030_debug(addr, 1, regs.s ? 5 : 1, cached);
	}
	else if (currprefs.cpu_model >= 68040)
	{
		return read_dcache040_debug(addr, 1, cached);
	}
	return get_word_debug(addr);
}

uae_u32 get_long_cache_debug(uaecptr addr, bool *cached)
{
	*cached = false;
	if (currprefs.cpu_model == 68030)
	{
		return read_dcache030_debug(addr, 2, regs.s ? 5 : 1, cached);
	}
	else if (currprefs.cpu_model >= 68040)
	{
		return read_dcache040_debug(addr, 2, cached);
	}
	return get_long_debug(addr);
}
#endif

void check_t0_trace()
{
	if (regs.t0 && !regs.t1 && currprefs.cpu_model >= 68020)
	{
		unset_special(SPCFLAG_TRACE);
		set_special(SPCFLAG_DOTRACE);
	}
}

static void reset_pipeline_state()
{
#if MORE_ACCURATE_68020_PIPELINE
	regs.pipeline_pos = 0;
	regs.pipeline_stop = 0;
	regs.pipeline_r8[0] = regs.pipeline_r8[1] = -1;
#endif
}

static int add_prefetch_030(int idx, uae_u16 w, uaecptr pc)
{
	regs.prefetch020[0] = regs.prefetch020[1];
	regs.prefetch020_valid[0] = regs.prefetch020_valid[1];
	regs.prefetch020[1] = regs.prefetch020[2];
	regs.prefetch020_valid[1] = regs.prefetch020_valid[2];
	regs.prefetch020[2] = w;
	regs.prefetch020_valid[2] = regs.cacheholdingdata_valid;

#if MORE_ACCURATE_68020_PIPELINE
	if (idx >= 1)
	{
		pipeline_020(pc);
	}
#endif

	if (!regs.prefetch020_valid[2])
	{
		if (idx == 0 || !regs.pipeline_stop)
		{
			// Pipeline refill and first opcode word is invalid?
			// Generate previously detected bus error/MMU fault
			do_access_or_bus_error(pc, pc + idx * 2);
		}
	}
	return idx + 1;
}

void fill_prefetch_030_ntx()
{
	uaecptr pc = m68k_getpc();
	uaecptr pc2 = pc;
	int idx = 0;

	pc &= ~3;
	mmu030_idx = mmu030_idx_done = 0;
	reset_pipeline_state();
	regs.cacheholdingdata_valid = 1;
	regs.cacheholdingaddr020 = 0xffffffff;
	regs.prefetch020_valid[0] = regs.prefetch020_valid[1] = regs.prefetch020_valid[2] = 0;

	fill_icache030(pc);
	if (pc2 & 2)
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc2);
	}
	else
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc2);
		idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc2);
	}

	fill_icache030(pc + 4);
	if (pc2 & 2)
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc2);
		idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc2);
	}
	else
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc2);
	}

	ipl_fetch_now();
	if (currprefs.cpu_cycle_exact)
		regs.irc = get_word_ce030_prefetch_opcode(0);
	else
		regs.irc = get_word_030_prefetch(0);
}

void fill_prefetch_030_ntx_continue()
{
	uaecptr pc = m68k_getpc();
	uaecptr pc_orig = pc;
	int idx = 0;

	mmu030_idx = mmu030_idx_done = 0;
	reset_pipeline_state();
	regs.cacheholdingdata_valid = 1;
	regs.cacheholdingaddr020 = 0xffffffff;

	if (regs.prefetch020_valid[0] && regs.prefetch020_valid[1] && regs.prefetch020_valid[2])
	{
		for (int i = 2; i >= 0; i--)
		{
			regs.prefetch020[i + 1] = regs.prefetch020[i];
		}
		for (int i = 1; i <= 3; i++)
		{
#if MORE_ACCURATE_68020_PIPELINE
			pipeline_020(pc);
#endif
			regs.prefetch020[i - 1] = regs.prefetch020[i];
			pc += 2;
			idx++;
		}
	}
	else if (regs.prefetch020_valid[2] && !regs.prefetch020_valid[1])
	{
		regs.prefetch020_valid[1] = regs.prefetch020_valid[2];
		regs.prefetch020[1] = regs.prefetch020[2];
		regs.prefetch020_valid[2] = 0;
		pc += 2;
		idx++;
#if MORE_ACCURATE_68020_PIPELINE
		pipeline_020(pc);
#endif
		if (!regs.pipeline_stop)
		{
			if (maybe_icache030(pc))
			{
				regs.prefetch020[2] = regs.cacheholdingdata020 >> (regs.cacheholdingaddr020 == pc ? 16 : 0);
			}
			else
			{
				regs.prefetch020[2] = icache_fetch_word(pc);
			}
			regs.prefetch020_valid[2] = 1;
			pc += 2;
			idx++;
#if MORE_ACCURATE_68020_PIPELINE
			pipeline_020(pc);
#endif
		}
	}
	else if (regs.prefetch020_valid[2] && regs.prefetch020_valid[1])
	{
		pc += 2;
#if MORE_ACCURATE_68020_PIPELINE
		pipeline_020(pc);
#endif
		pc += 2;
#if MORE_ACCURATE_68020_PIPELINE
		pipeline_020(pc);
#endif
		idx += 2;
	}

	while (idx < 2)
	{
		regs.prefetch020[0] = regs.prefetch020[1];
		regs.prefetch020[1] = regs.prefetch020[2];
		regs.prefetch020_valid[0] = regs.prefetch020_valid[1];
		regs.prefetch020_valid[1] = regs.prefetch020_valid[2];
		regs.prefetch020_valid[2] = false;
		idx++;
	}

	if (idx < 3 && !regs.pipeline_stop)
	{
		uaecptr pc2 = pc;
		pc &= ~3;

		fill_icache030(pc);
		if (pc2 & 2)
		{
			idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc_orig);
		}
		else
		{
			idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc_orig);
			if (idx < 3)
				idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc_orig);
		}

		if (idx < 3)
		{
			fill_icache030(pc + 4);
			if (pc2 & 2)
			{
				idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc_orig);
				if (idx < 3)
					idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc_orig);
			}
			else
			{
				idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc_orig);
			}
		}
	}

	ipl_fetch_now();
	if (currprefs.cpu_cycle_exact)
		regs.irc = get_word_ce030_prefetch_opcode(0);
	else
		regs.irc = get_word_030_prefetch(0);
}

void fill_prefetch_020_ntx()
{
	uaecptr pc = m68k_getpc();
	uaecptr pc2 = pc;
	int idx = 0;

	pc &= ~3;
	reset_pipeline_state();

	fill_icache020(pc, true);
	if (pc2 & 2)
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc);
	}
	else
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc);
		idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc);
	}

	fill_icache020(pc + 4, true);
	if (pc2 & 2)
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc);
		idx = add_prefetch_030(idx, regs.cacheholdingdata020, pc);
	}
	else
	{
		idx = add_prefetch_030(idx, regs.cacheholdingdata020 >> 16, pc);
	}

	ipl_fetch_now();
	if (currprefs.cpu_cycle_exact)
		regs.irc = get_word_ce020_prefetch_opcode(0);
	else
		regs.irc = get_word_020_prefetch(0);
}

// Not exactly right, requires logic analyzer checks.
void continue_ce020_prefetch()
{
	fill_prefetch_020_ntx();
}
void continue_020_prefetch()
{
	fill_prefetch_020_ntx();
}

void continue_ce030_prefetch()
{
	fill_prefetch_030_ntx();
}
void continue_030_prefetch()
{
	fill_prefetch_030_ntx();
}

void fill_prefetch_020()
{
	fill_prefetch_020_ntx();
	check_t0_trace();
}

void fill_prefetch_030()
{
	fill_prefetch_030_ntx();
	check_t0_trace();
}

void fill_prefetch()
{
	if (currprefs.cachesize)
		return;
	if (!currprefs.cpu_compatible)
		return;
	reset_pipeline_state();
	if (currprefs.cpu_model >= 68040)
	{
		if (currprefs.cpu_compatible || currprefs.cpu_memory_cycle_exact)
		{
			fill_icache040(m68k_getpc() + 16);
			fill_icache040(m68k_getpc());
		}
	}
	else if (currprefs.cpu_model == 68020)
	{
		fill_prefetch_020();
	}
	else if (currprefs.cpu_model == 68030)
	{
		fill_prefetch_030();
	}
	else if (currprefs.cpu_model <= 68010)
	{
		uaecptr pc = m68k_getpc();
		regs.ir = x_get_word(pc);
		regs.ird = regs.ir;
		regs.irc = x_get_word(pc + 2);
		regs.read_buffer = regs.irc;
	}
}

uae_u32 sfc_nommu_get_byte(uaecptr addr)
{
	uae_u32 v;
	ismoves_nommu = true;
	if (!cpuboard_fc_check(addr, &v, 0, false))
		v = x_get_byte(addr);
	ismoves_nommu = false;
	return v;
}
uae_u32 sfc_nommu_get_word(uaecptr addr)
{
	uae_u32 v;
	ismoves_nommu = true;
	if (!cpuboard_fc_check(addr, &v, 1, false))
		v = x_get_word(addr);
	ismoves_nommu = false;
	return v;
}
uae_u32 sfc_nommu_get_long(uaecptr addr)
{
	uae_u32 v;
	ismoves_nommu = true;
	if (!cpuboard_fc_check(addr, &v, 2, false))
		v = x_get_long(addr);
	ismoves_nommu = false;
	return v;
}
void dfc_nommu_put_byte(uaecptr addr, uae_u32 v)
{
	ismoves_nommu = true;
	if (!cpuboard_fc_check(addr, &v, 0, true))
		x_put_byte(addr, v);
	ismoves_nommu = false;
}
void dfc_nommu_put_word(uaecptr addr, uae_u32 v)
{
	ismoves_nommu = true;
	if (!cpuboard_fc_check(addr, &v, 1, true))
		x_put_word(addr, v);
	ismoves_nommu = false;
}
void dfc_nommu_put_long(uaecptr addr, uae_u32 v)
{
	ismoves_nommu = true;
	if (!cpuboard_fc_check(addr, &v, 2, true))
		x_put_long(addr, v);
	ismoves_nommu = false;
}
