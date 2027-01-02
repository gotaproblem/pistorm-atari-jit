/*
 * mmu_jit.cpp - 68030/68040/68060 MMU translation WITH THE JIT ON (cfg
 * `mmu jit`).
 *
 * UAE's MMU cores (cpummu.cpp, `mmu enabled`) live in the interpreter
 * loops only, so a guest that turns translation on runs ~10x slower. Most
 * guests that need it set their tables up once and leave them (Rayman's
 * CT60 path: 4 KB pages relocating its low 2.2 MB and the cartridge into
 * FastRAM; Basilisk II's remapped page 0). This layer gives those guests
 * translation while the JIT keeps compiling.
 *
 * PHASE 1 (this file): translation sits in front of every CPU access.
 *   - The interpreter's memory_get/put_* (pistorm_stubs.cpp), the JIT's
 *     guarded slow paths (pistorm_grd_dispatch_*, pistorm_natmem.cpp) and
 *     memory_get_real_address (PC -> host pointer) call mmujit_* while
 *     translation is on.
 *   - The JIT: special_mem_default is forced to S_READ|S_WRITE|S_N_ADDR,
 *     so every compiled access goes through regs.mem_banks - pointed at a
 *     table whose every entry is mmujit_bank - and the ops that would
 *     touch natmem directly (MOVE16, FPU double/extended memory forms)
 *     fall back to the interpreter. Compiled code holds host pointers
 *     derived from the mapping, so the JIT cache is flushed whenever the
 *     mapping can change (TC, URP, SRP, TTx writes, PFLUSH, reset).
 *   - Devices (DMA, blitter, video, the PSVIDEL renderer) keep calling
 *     get_mem_bank()/mem_banks[] and see physical memory, as on hardware.
 * PHASE 2: the JIT's fast path reads a translated table instead of
 *   jit_grd_tab, so translated accesses stay inline.
 * PHASE 3: precise access-fault exceptions (frame format 4 / 7).
 *   Until then a translation fault is logged, a read returns 0 and a
 *   write is dropped.
 *
 * Translation: a lazily filled flat table per mode (supervisor / user),
 * one entry per 4 KB logical page: physical page | valid | writable |
 * from-TT. A miss walks the guest's tables (68040/060 format, 4 KB or
 * 8 KB pages, indirect descriptors), honours ITT/DTT, sets the used and
 * modified bits in the guest's descriptors as the hardware does, and
 * fills the entry. An entry is only writable once the page's M bit is
 * set, so the first store still goes through the walk.
 */

#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "newcpu.h"
#include "mmu_jit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int special_mem_default;
extern addrbank *mem_banks[MEMORY_BANKS];
extern "C" uae_u8 jit_grd_tab[65536];
extern "C" uae_u32 jit_fast_len;

int mmujit_enabled;          /* cfg/env: the layer may be used */
int mmujit_on;               /* translation active now (TC.E set) */
int mmujit_grd;              /* compiled code tries jit_grd_tab before the tables */
int mmujit_fast;             /* phase 2: compiled code uses the inline path */
int mmujit_flush_pending;
int mmujit_src;
unsigned mmujit_emitted;

extern int pistorm_jit_e68_active(void);

/* 68030: its MMU registers (mmu_op30fake_pmove keeps them, newcpu.cpp) */
static int m030;                     /* the CPU is a 68030 */
static uae_u32 tc30, tt30[2];
static uae_u64 srp30, crp30;

/* ------------------------------------------------------------------ */
/* the flat translation tables                                          */
/* ------------------------------------------------------------------ */

#define PAGES      (1u << 20)        /* 4 KB pages in 4 GB */
#define E_VALID    1u
#define E_WRITE    2u                /* store allowed without a walk */
#define E_TT       4u                /* identity from a TT register */

static uae_u32 *tab[2];              /* [0] user, [1] supervisor */
static uae_u32 *filled;              /* indices filled since the last flush */
static unsigned nfilled;
#define FILL_MAX   65536u
static int fill_overflow;
static int grd_open;                 /* 64 KB blocks opened since the last flush */

/* Phase 2: one host delta per logical 4 KB page for the JIT's inline
 * path (mmujit_rtab / mmujit_wtab): host address of the physical
 * page minus the logical page. 1 = slow path. Filled only for pages that
 * translate the same way for supervisor and user and whose physical bank
 * the JIT may access inline (jit_grd_tab bit clear). */
uintptr *mmujit_rtab, *mmujit_wtab;     /* read by compiled code */
#define ftab_r mmujit_rtab
#define ftab_w mmujit_wtab
static int fast_ok;                  /* the inline path is in use */

static int dbg;                      /* PISTORM_MMU_JIT_DEBUG=1 */
static int nofast;                   /* PISTORM_MMU_JIT_FAST=0 */
static unsigned nfault;
static unsigned long long nwalk;     /* table walks (debug rate line) */

static void tables_alloc(void)
{
    if (tab[0])
        return;
    tab[0] = (uae_u32 *)calloc(PAGES, sizeof(uae_u32));
    tab[1] = (uae_u32 *)calloc(PAGES, sizeof(uae_u32));
    filled = (uae_u32 *)malloc(FILL_MAX * sizeof(uae_u32));
    ftab_r = (uintptr *)malloc(PAGES * sizeof(uintptr));
    ftab_w = (uintptr *)malloc(PAGES * sizeof(uintptr));
    if (ftab_r && ftab_w)
        for (uae_u32 i = 0; i < PAGES; i++)
            ftab_r[i] = ftab_w[i] = 1;
    if (!tab[0] || !tab[1] || !filled || !ftab_r || !ftab_w) {
        fprintf(stderr, "[MMUJIT] out of memory for the translation tables - layer off\n");
        mmujit_enabled = 0;
    }
}

static void tables_flush(void)
{
    if (!tab[0])
        return;
    if (fill_overflow) {
        memset(tab[0], 0, PAGES * sizeof(uae_u32));
        memset(tab[1], 0, PAGES * sizeof(uae_u32));
        for (uae_u32 i = 0; i < PAGES; i++)
            ftab_r[i] = ftab_w[i] = 1;
    } else {
        for (unsigned i = 0; i < nfilled; i++) {
            uae_u32 k = filled[i];
            tab[k >> 20][k & (PAGES - 1)] = 0;
            ftab_r[k & (PAGES - 1)] = ftab_w[k & (PAGES - 1)] = 1;
        }
    }
    nfilled = 0;
    fill_overflow = 0;
    if (grd_open) {                     /* 68030: blocks opened by block_open */
        memset(jit_grd_tab, 0x03, 65536);
        grd_open = 0;
    }
}

static inline void tab_set(int s, uae_u32 page, uae_u32 e)
{
    if (!tab[s][page]) {
        if (nfilled < FILL_MAX)
            filled[nfilled++] = ((uae_u32)s << 20) | page;
        else
            fill_overflow = 1;
    }
    tab[s][page] = e;
}

/* ------------------------------------------------------------------ */
/* physical access (the real banks: mem_banks[] is never redirected)    */
/* ------------------------------------------------------------------ */

/* descriptors: always a supervisor access, whatever mode the CPU is in
 * (TOS 4.04 keeps its tables at $700, which user mode may not touch) */
static inline uae_u32 phys_lget(uae_u32 a)
{
    int s = regs.s;
    regs.s = 1;
    uae_u32 v = mem_banks[a >> 16]->lget(a);
    regs.s = s;
    return v;
}
static inline void phys_lput(uae_u32 a, uae_u32 v)
{
    int s = regs.s;
    regs.s = 1;
    mem_banks[a >> 16]->lput(a, v);
    regs.s = s;
}

/* ------------------------------------------------------------------ */
/* the walk                                                             */
/* ------------------------------------------------------------------ */

/* 68040/060 transparent translation register: E bit 15, logical base
 * 31-24, mask 23-16, S field 14-13 (00 user, 01 supervisor, 1x both),
 * W (write protect) bit 2. */
static inline int tt_match(uae_u32 tt, uae_u32 a, int s)
{
    if (!(tt & 0x8000))
        return 0;
    uae_u32 base = tt >> 24, mask = (tt >> 16) & 0xff;
    if (((a >> 24) ^ base) & ~mask & 0xff)
        return 0;
    switch ((tt >> 13) & 3) {
    case 0: return !s;
    case 1: return s;
    default: return 1;
    }
}

static void fault_log(uae_u32 a, int s, int write, const char *why)
{
    if (nfault < 16 || dbg) {
        fprintf(stderr, "[MMUJIT] fault: %s %08X (%s, %s) pc=%08X - %s%s\n",
                write ? "write" : "read", a, s ? "super" : "user", why,
                m68k_getpc(), write ? "dropped" : "reads 0",
                nfault == 15 && !dbg ? " (further faults not logged)" : "");
    }
    nfault++;
}

static uae_u8 grd_saved[65536];

/* the inline entries for a translation both modes share */
static void fast_fill(uae_u32 page, uae_u32 e)
{
    if (!fast_ok)
        return;
    uae_u32 phys = e & 0xfffff000;
    uae_u8 g = grd_saved[phys >> 16];
    uintptr delta = (uintptr)(natmem_offset + phys) - ((uintptr)page << 12);
    static int shown;
    if (dbg && !shown && !(g & 1)) {
        shown = 1;
        printf("[MMUJIT] first inline entry: page %05X -> phys %08X, natmem %p, delta %016llx\n",
               page, phys, natmem_offset, (unsigned long long)delta);
    }
    ftab_r[page] = (g & 1) ? 1 : delta;
    ftab_w[page] = ((e & E_WRITE) && !(g & 2)) ? delta : 1;
}

/* ------------------------------------------------------------------ */
/* the 68030's tables                                                   */
/* ------------------------------------------------------------------ */

/* TTx: base 31-24, mask 23-16, E bit 15, R/W bit 9, RWM bit 8 (1 = both),
 * function code base 6-4, mask 2-0. 0 = no match, 1 = reads and writes,
 * 2 = this direction only. */
static int tt30_match(uae_u32 tt, uae_u32 a, int fc, int write)
{
    if (!(tt & 0x8000))
        return 0;
    if (((a ^ tt) >> 24) & ~(tt >> 16) & 0xff)
        return 0;
    if ((fc ^ (tt >> 4)) & ~tt & 7)
        return 0;
    if (tt & 0x100)
        return 1;
    return ((tt & 0x200) != 0) == !write ? 2 : 0;
}

static int tt30_any(uae_u32 a, int fc, int write)
{
    int m0 = tt30_match(tt30[0], a, fc, write);
    return m0 == 1 ? 1 : tt30_match(tt30[1], a, fc, write) == 1 ? 1
         : m0 ? 2 : tt30_match(tt30[1], a, fc, write);
}

/* a long-format descriptor's limit against the index it is used with */
static inline int lim30_bad(uae_u32 d0, uae_u32 idx)
{
    uae_u32 lim = (d0 >> 16) & 0x7fff;
    return (d0 & 0x80000000) ? idx < lim : idx > lim;
}

#define E_SUP      8u                /* core30 only: supervisor-only page */

/* The table walk. peek: look only - no log, no U/M bits, E_WRITE = not
 * write-protected, a supervisor-only page is E_SUP for user mode too.
 * *span = log2 of the size of the area this descriptor maps. 0 = fault. */
static uae_u32 core30(uae_u32 a, int s, int write, int fc, int peek, int *span)
{
    /* index fields: IS bits are skipped, then TIA..TID up to the first 0 */
    int ps = (tc30 >> 20) & 15;
    int left = 32 - (int)((tc30 >> 16) & 15);   /* address bits not used yet */
    int n = 0, ti[4];
    for (int i = 0; i < 4; i++) {
        int b = (tc30 >> (12 - 4 * i)) & 15;
        if (!b) break;
        ti[n++] = b;
    }

    uae_u64 rp = ((tc30 & 0x02000000) && s) ? srp30 : crp30;
    uae_u32 d0 = (uae_u32)(rp >> 32) & ~0xfffcu, d1 = (uae_u32)rp;
    uae_u32 da = 0;                      /* address of the descriptor in d0/d1 */
    int lng = 1, wp = 0, sup = 0, lvl = 0;
    int fcl = (tc30 & 0x01000000) != 0;

    for (;;) {
        int dt = d0 & 3;
        if (!dt) {
            /* how much is unmapped: the descriptor's whole area */
            if (span) *span = left > 31 ? 31 : left;
            if (!peek)
                fault_log(a, s, write, !da ? "root pointer invalid" : "descriptor invalid");
            return 0;
        }
        if (da && !(lvl == n && dt != 1)) {  /* an indirect descriptor has neither */
            if (lng && (d0 & 0x100)) sup = 1;
            wp |= d0 & 4;
        }
        if (sup && !s && !peek) { fault_log(a, s, write, "supervisor page"); return 0; }
        uae_u32 next = lng ? d1 : d0;
        if (dt == 1)
            break;                          /* a page, early termination or not */
        if (!peek && da && lvl < n && !(d0 & 8))
            phys_lput(da, d0 |= 8);                            /* U */
        if (fcl) {                          /* the top table, by function code */
            fcl = 0;
            da = (next & 0xfffffff0) + fc * (dt == 3 ? 8 : 4);
        } else if (lvl < n) {
            uae_u32 idx = (a >> (left - ti[lvl])) & ((1u << ti[lvl]) - 1);
            if (lng && lim30_bad(d0, idx)) {
                if (span) *span = left - ti[lvl];
                if (!peek) fault_log(a, s, write, "limit");
                return 0;
            }
            left -= ti[lvl++];
            da = (next & 0xfffffff0) + idx * (dt == 3 ? 8 : 4);
        } else if (lvl == n) {              /* indirect to the page descriptor */
            lvl++;
            da = next & 0xfffffffc;
        } else {
            if (span) *span = ps;
            if (!peek) fault_log(a, s, write, "double indirect");
            return 0;
        }
        lng = dt == 3;
        d0 = phys_lget(da);
        d1 = lng ? phys_lget(da + 4) : 0;
    }
    if (lvl < n && lng && (da || !(tc30 & 0x01000000)) &&
        lim30_bad(d0, (a >> (left - ti[lvl])) & ((1u << ti[lvl]) - 1))) {
        if (span) *span = left - ti[lvl];
        if (!peek) fault_log(a, s, write, "limit");
        return 0;
    }
    if (span) *span = lvl < n ? (left > 31 ? 31 : left) : ps;
    if (write && wp && !peek) { fault_log(a, s, write, "write-protected"); return 0; }
    int mod = !da;                          /* a root pointer page has no M bit */
    if (peek)
        mod = 1;
    else if (da) {
        uae_u32 nd = d0 | 8 | (write ? 0x10 : 0);              /* U, M */
        if (nd != d0) phys_lput(da, nd);
        mod = (nd & 0x10) != 0;
    }
    /* what the tables did not use is the offset (PS bits, more after an
     * early termination) */
    uae_u32 pm = (1u << ps) - 1;
    uae_u32 off = lvl < n ? (left >= 32 ? 0xffffffffu : (1u << left) - 1) : pm;
    uae_u32 phys = (((lng ? d1 : d0) & 0xffffff00) + (a & off & ~pm)) & ~pm;
    phys |= a & pm & 0xfffff000;
    if (currprefs.address_space_24)
        phys &= 0x00ffffff;
    return phys | E_VALID | ((!wp && mod) ? E_WRITE : 0) | (sup ? E_SUP : 0);
}

/* A TT register makes all of a's 16 MB transparent for every kind of access */
static int tt30_all(uae_u32 a)
{
    for (int fc = 1; fc <= 6; fc++)
        if (fc != 3 && fc != 4 &&
            (tt30_any(a, fc, 0) != 1 || tt30_any(a, fc, 1) != 1))
            return 0;
    return 1;
}

static inline int one_root30(void)
{
    return !(tc30 & 0x01000000) && (!(tc30 & 0x02000000) || srp30 == crp30);
}

/* Do the guest's tables map every address to itself? TOS 4.04 turns
 * translation on at boot with such tables: nothing to translate, so the
 * layer can stay off and the JIT runs at full speed. Areas the tables leave
 * out do not count (an access there does not fault in this layer either).
 * $FFxxxxxx -> $00xxxxxx is the same place on a Falcon's 24-bit bus. */
static int identity30(void)
{
    if (!one_root30())
        return 0;
    for (uae_u32 b = 0; b < 256; b++) {
        uae_u32 a = b << 24, end = a + 0xffffff;
        if (tt30_all(a))
            continue;
        for (;;) {
            int span;
            uae_u32 e = core30(a, 1, 0, 5, 1, &span);
            uae_u32 want = a & 0xfffff000;
            if (currprefs.address_space_24 || b == 0xff)
                want &= 0x00ffffff;
            if (e && (e & 0xfffff000) != want && (e & 0xfffff000) != (a & 0xfffff000))
                return 0;
            uae_u32 last = a | (span > 31 ? 0xffffffffu : (1u << span) - 1);
            if (last >= end)
                break;
            a = last + 1;
        }
    }
    return 1;
}

/* PISTORM_MMU_JIT_DEBUG=1: what the tables map, as runs */
static void map_print30(void)
{
    uae_u32 from = 0, delta = 0, a = 0;
    int kind = -1, lines = 0;
    for (;;) {
        int span;
        uae_u32 e = core30(a, 1, 0, 5, 1, &span);
        int k = !e ? 0 : (e & E_WRITE) ? 2 : 1;
        uae_u32 d = e ? (e & 0xfffff000) - (a & 0xfffff000) : 0;
        if (k != kind || d != delta) {
            if (kind > 0 && lines++ < 64)
                printf("[MMUJIT]   %08X-%08X -> %08X%s\n", from, a - 1, from + delta,
                       kind == 1 ? " (write-protected)" : "");
            from = a; kind = k; delta = d;
        }
        uae_u32 last = a | (span > 31 ? 0x7fffffffu : (1u << span) - 1);
        if (last == 0xffffffffu) {
            if (kind > 0)
                printf("[MMUJIT]   %08X-FFFFFFFF -> %08X\n", from, from + delta);
            return;
        }
        a = last + 1;
    }
}

/* A 64 KB block that maps to itself for every kind of access needs no
 * translation at all: its jit_grd_tab byte gets its real value back and
 * compiled code goes straight to natmem, as without an MMU. The block
 * after it must do the same, for accesses that run over the end. */
static int self30(uae_u32 a, int *span, int *wr)
{
    if (tt30_all(a)) { *span = 16; return 1; }
    for (int fc = 1; fc <= 6; fc++)
        if (fc != 3 && fc != 4 && (tt30_any(a, fc, 0) || tt30_any(a, fc, 1)))
            return 0;
    uae_u32 e = core30(a, 1, 0, 5, 1, span);
    if (!e || (e & E_SUP) || (e & 0xfffff000) != (a & 0xfffff000))
        return 0;
    if (!(e & E_WRITE)) *wr = 0;
    return 1;
}

static void block_open(uae_u32 a, int write)
{
    uae_u32 b = a >> 16, base = b << 16;
    if (!fast_ok || !one_root30() || b == 0xffff ||
        !(jit_grd_tab[b] & ~grd_saved[b] & (write ? 2 : 1)))
        return;
    int span, wr = 1, x = 1;
    for (uae_u32 o = 0; o < 0x10000; o += span >= 16 ? 0x10000 : 1u << span)
        if (!self30(base + o, &span, &wr))
            return;
    if (write && !wr)
        return;
    if (!self30(base + 0x10000, &span, &x) || (write && !x))
        return;
    if (!tt30_all(base))                    /* used / modified */
        for (uae_u32 o = 0; o < 0x10000; o += span >= 16 ? 0x10000 : 1u << span)
            core30(base + o, 1, write, 5, 0, &span);
    jit_grd_tab[b] &= (uae_u8)~((write ? 3 : 1) & ~grd_saved[b]);
    grd_open++;
}

static uae_u32 walk30(uae_u32 a, int s, int write, int instr)
{
    uae_u32 page = a >> 12;
    int fc = (s ? 4 : 0) | (instr ? 2 : 1);

    int m = tt30_any(a, fc, write);
    if (m) {
        uae_u32 e = (page << 12) | E_VALID | E_TT | ((m == 1 || write) ? E_WRITE : 0);
        if (currprefs.address_space_24)
            e &= 0x00ffffff;
        if (!instr && m == 1) {             /* one direction only: not kept */
            tab_set(s, page, e);
            if (tt30_any(a, fc ^ 4, write) == 1) {
                fast_fill(page, e);
                block_open(a, write);
            }
        }
        return e;
    }

    uae_u32 e = core30(a, s, write, fc, 0, NULL);
    if (!e)
        return 0;
    int sup = (e & E_SUP) != 0;
    e &= ~E_SUP;
    if (instr && (tc30 & 0x01000000))
        return e;                           /* may not be the data mapping */
    tab_set(s, page, e);
    if (!instr && !sup && one_root30() &&
        !tt30_any(a, fc ^ 4, 0) && !tt30_any(a, fc ^ 4, 1) &&
        !tt30_any(a, fc, !write)) {
        fast_fill(page, e);
        block_open(a, write);
    }
    return e;
}

/* Fill and return the entry for logical a; 0 = fault (logged). instr:
 * an instruction fetch (ITT instead of DTT). */
static uae_u32 walk(uae_u32 a, int s, int write, int instr)
{
    nwalk++;
    uae_u32 page = a >> 12;
    if (m030)
        return walk30(a, s, write, instr);

    /* transparent translation: identity, write-protected by its W bit */
    uae_u32 t0 = instr ? regs.itt0 : regs.dtt0, t1 = instr ? regs.itt1 : regs.dtt1;
    uae_u32 tt = tt_match(t0, a, s) ? t0 : tt_match(t1, a, s) ? t1 : 0;
    if (tt) {
        if (write && (tt & 4)) {
            fault_log(a, s, write, "TT write-protected");
            return 0;
        }
        uae_u32 e = (page << 12) | E_VALID | E_TT | ((tt & 4) ? 0 : E_WRITE);
        if (!instr) {                    /* an ITT match is not a data mapping */
            tab_set(s, page, e);
            uae_u32 other = tt_match(t0, a, !s) ? t0 : tt_match(t1, a, !s) ? t1 : 0;
            if (other == tt)
                fast_fill(page, e);      /* the same TT in both modes */
        }
        return e;
    }

    int p8k = (regs.tcr & 0x4000) != 0;
    int wp = 0;

    /* root: 128 entries of 32 MB */
    uae_u32 ra = ((s ? regs.srp : regs.urp) & 0xfffffe00) + ((a >> 25) << 2);
    uae_u32 rd = phys_lget(ra);
    if (!(rd & 2)) { fault_log(a, s, write, "root descriptor invalid"); return 0; }
    wp |= rd & 4;
    if (!(rd & 8)) phys_lput(ra, rd | 8);                      /* U */

    /* pointer: 128 entries of 256 KB */
    uae_u32 pa = (rd & 0xfffffe00) + (((a >> 18) & 0x7f) << 2);
    uae_u32 pd = phys_lget(pa);
    if (!(pd & 2)) { fault_log(a, s, write, "pointer descriptor invalid"); return 0; }
    wp |= pd & 4;
    if (!(pd & 8)) phys_lput(pa, pd | 8);

    /* page: 64 x 4 KB or 32 x 8 KB */
    uae_u32 ga = p8k ? (pd & 0xffffff80) + (((a >> 13) & 0x1f) << 2)
                     : (pd & 0xffffff00) + (((a >> 12) & 0x3f) << 2);
    uae_u32 gd = phys_lget(ga);
    if ((gd & 3) == 2) {                                       /* indirect */
        ga = gd & 0xfffffffc;
        gd = phys_lget(ga);
        if ((gd & 3) == 2) { fault_log(a, s, write, "double indirect"); return 0; }
    }
    if (!(gd & 3)) { fault_log(a, s, write, "page invalid"); return 0; }
    wp |= gd & 4;
    if ((gd & 0x80) && !s) { fault_log(a, s, write, "supervisor page"); return 0; }
    if (write && wp) { fault_log(a, s, write, "write-protected"); return 0; }

    uae_u32 ngd = gd | 8 | ((write && !wp) ? 0x10 : 0);       /* U, M */
    if (ngd != gd) phys_lput(ga, ngd);

    uae_u32 phys = p8k ? (ngd & 0xffffe000) | (a & 0x1000) : (ngd & 0xfffff000);
    uae_u32 e = phys | E_VALID | ((!wp && (ngd & 0x10)) ? E_WRITE : 0);
    tab_set(s, page, e);
    /* both modes see this page alike: same root, no supervisor-only bit,
     * and no TT register that would catch it in the other mode */
    if (!instr && regs.urp == regs.srp && !(gd & 0x80) &&
        !tt_match(regs.dtt0, a, !s) && !tt_match(regs.dtt1, a, !s))
        fast_fill(page, e);
    return e;
}

/* The rate of translated accesses that took the slow path (handlers),
 * printed every 4M of them with a breakdown of why they were slow, with
 * PISTORM_MMU_JIT_DEBUG=1.
 *   hw     the physical page is behind a C handler (ST-RAM, I/O) - slow
 *          without the MMU too
 *   cross  a word/long split at a 4 KB page boundary
 *   nofill plain RAM but no inline entry (not shared by both modes, or
 *          a write before the page's M bit was set)
 *   filled plain RAM with an inline entry: the access came from code
 *          that does not use the inline path (interpreted instructions,
 *          exception stacking, the bank-call accessors)
 * plus the four 64 KB physical banks with the most hw accesses. */
#include <time.h>
static uae_u64 nslow;
static int in_cross;
static unsigned c_hw, c_cross, c_nofill, c_filled, c_fault;
static unsigned c_fsrc[3];           /* filled, by source */
static unsigned c_bank[65536];

static void slow_classify(uae_u32 a, uae_u32 p, int write)
{
    if (!dbg)
        return;
    if (in_cross) { c_cross++; return; }
    uae_u8 g = grd_saved[p >> 16];
    if (g & (write ? 2 : 1)) { c_hw++; c_bank[p >> 16]++; return; }
    uintptr f = (write ? ftab_w : ftab_r)[a >> 12];
    if (f == 1) c_nofill++; else { c_filled++; c_fsrc[mmujit_src]++; }
}

static void slow_count(void)
{
    if (!dbg || (++nslow & ((1u << 22) - 1)))
        return;
    static struct timespec t0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (t0.tv_sec) {
        double ms = (t.tv_sec - t0.tv_sec) * 1e3 + (t.tv_nsec - t0.tv_nsec) / 1e6;
        unsigned top[4] = {0, 0, 0, 0};
        for (unsigned b = 0; b < 65536; b++)
            for (int k = 0; k < 4; k++)
                if (c_bank[b] > c_bank[top[k]]) {
                    for (int j = 3; j > k; j--) top[j] = top[j - 1];
                    top[k] = b;
                    break;
                }
        printf("[MMUJIT] 4M slow accesses in %.0f ms (%.1f M/s), walks so far %llu: "
               "hw %u cross %u nofill %u filled %u (interp %u jitslow %u jitbank %u) "
               "fault %u; inline accessors compiled %u; hw banks",
               ms, 4194.304 / ms, nwalk, c_hw, c_cross, c_nofill, c_filled,
               c_fsrc[0], c_fsrc[1], c_fsrc[2], c_fault, mmujit_emitted);
        for (int k = 0; k < 4; k++)
            if (c_bank[top[k]])
                printf(" %04X0000:%u", top[k], c_bank[top[k]]);
        printf("\n");
        fflush(stdout);
    }
    c_hw = c_cross = c_nofill = c_filled = c_fault = 0;
    c_fsrc[0] = c_fsrc[1] = c_fsrc[2] = 0;
    memset(c_bank, 0, sizeof c_bank);
    t0 = t;
}

static inline uae_u32 xd(uae_u32 a, int write, int *ok)
{
    slow_count();
    int s = regs.s ? 1 : 0;
    uae_u32 e = tab[s][a >> 12];
    if (!(e & E_VALID) || (write && !(e & E_WRITE))) {
        e = walk(a, s, write, 0);
        if (!e) { *ok = 0; c_fault++; return 0; }
    }
    *ok = 1;
    uae_u32 p = (e & 0xfffff000) | (a & 0xfff);
    slow_classify(a, p, write);
    return p;
}

/* ------------------------------------------------------------------ */
/* CPU accesses                                                         */
/* ------------------------------------------------------------------ */

uae_u32 mmujit_bget(uae_u32 a)
{
    int ok; uae_u32 p = xd(a, 0, &ok);
    return ok ? mem_banks[p >> 16]->bget(p) : 0;
}

uae_u32 mmujit_wget(uae_u32 a)
{
    if ((a & 0xfff) == 0xfff) {                 /* crosses a page */
        in_cross++;
        uae_u32 v = (mmujit_bget(a) << 8) | mmujit_bget(a + 1);
        in_cross--;
        return v;
    }
    int ok; uae_u32 p = xd(a, 0, &ok);
    return ok ? mem_banks[p >> 16]->wget(p) : 0;
}

uae_u32 mmujit_lget(uae_u32 a)
{
    if ((a & 0xfff) > 0xffc) {
        in_cross++;
        uae_u32 v = (mmujit_wget(a) << 16) | mmujit_wget(a + 2);
        in_cross--;
        return v;
    }
    int ok; uae_u32 p = xd(a, 0, &ok);
    return ok ? mem_banks[p >> 16]->lget(p) : 0;
}

void mmujit_bput(uae_u32 a, uae_u32 v)
{
    int ok; uae_u32 p = xd(a, 1, &ok);
    if (ok) mem_banks[p >> 16]->bput(p, v);
}

void mmujit_wput(uae_u32 a, uae_u32 v)
{
    if ((a & 0xfff) == 0xfff) {
        in_cross++;
        mmujit_bput(a, (v >> 8) & 0xff);
        mmujit_bput(a + 1, v & 0xff);
        in_cross--;
        return;
    }
    int ok; uae_u32 p = xd(a, 1, &ok);
    if (ok) mem_banks[p >> 16]->wput(p, v);
}

void mmujit_lput(uae_u32 a, uae_u32 v)
{
    if ((a & 0xfff) > 0xffc) {
        in_cross++;
        mmujit_wput(a, v >> 16);
        mmujit_wput(a + 2, v & 0xffff);
        in_cross--;
        return;
    }
    int ok; uae_u32 p = xd(a, 1, &ok);
    if (ok) mem_banks[p >> 16]->lput(p, v);
}

/* Host pointer for logical a (instruction fetches, get_n_addr). An entry
 * made from a DTT match is redone with the ITT registers. */
uae_u8 *mmujit_xlate(uae_u32 a)
{
    int s = regs.s ? 1 : 0;
    uae_u32 e = tab[s][a >> 12];
    if (!(e & E_VALID) || (e & E_TT) || (m030 && (tc30 & 0x01000000))) {
        e = walk(a, s, 0, 1);
        if (!e)
            e = walk(a, s, 0, 0);               /* data mapping, if any */
        if (!e)
            return NULL;
    }
    uae_u32 p = (e & 0xfffff000) | (a & 0xfff);
    addrbank *b = mem_banks[p >> 16];
    if (b->xlateaddr)
        return b->xlateaddr(p);
    return b->baseaddr ? b->baseaddr + (p - b->start) : NULL;
}

/* PLPAR/PLPAW: the physical address of logical a for the DFC's function
 * code. A fault leaves the address alone (no exception yet, see phase 3). */
uae_u32 mmujit_plpa(uae_u32 a, int super, int data, int write)
{
    uae_u32 e = tab[super][a >> 12];
    if (!(e & E_VALID) || (write && !(e & E_WRITE)) || (!data && (e & E_TT)))
        e = walk(a, super, write, !data);
    return e ? (e & 0xfffff000) | (a & 0xfff) : a;
}

/* the bank every regs.mem_banks entry points at while translation is on
 * (the JIT's special-memory paths load the bank through regs.mem_banks) */
static uae_u32 REGPARAM2 b_lget(uaecptr a) { mmujit_src = 2; return mmujit_lget(a); }
static uae_u32 REGPARAM2 b_wget(uaecptr a) { mmujit_src = 2; return mmujit_wget(a); }
static uae_u32 REGPARAM2 b_bget(uaecptr a) { mmujit_src = 2; return mmujit_bget(a); }
static void REGPARAM2 b_lput(uaecptr a, uae_u32 v) { mmujit_src = 2; mmujit_lput(a, v); }
static void REGPARAM2 b_wput(uaecptr a, uae_u32 v) { mmujit_src = 2; mmujit_wput(a, v); }
static void REGPARAM2 b_bput(uaecptr a, uae_u32 v) { mmujit_src = 2; mmujit_bput(a, v); }
static uae_u8 *REGPARAM2 b_xlate(uaecptr a) { return mmujit_xlate(a); }
static int REGPARAM2 b_check(uaecptr a, uae_u32 n) { return mmujit_xlate(a) != NULL; }

static addrbank mmujit_bank = {
    b_lget, b_wget, b_bget,
    b_lput, b_wput, b_bput,
    b_xlate, b_check, NULL, _T("MMUJIT"), _T("MMU (JIT)"),
    b_lget, b_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};

static addrbank *banktab[MEMORY_BANKS];

/* ------------------------------------------------------------------ */
/* switching                                                            */
/* ------------------------------------------------------------------ */

static uae_u32 fast_len_saved;
static uintptr mem_banks_saved;

static void bank_flags_clear(void);
static void bank_flags_restore(void);

static void jit_flush(void)
{
    if (flush_icache)
        flush_icache(3);
}

static void layer_on(void)
{
    for (int i = 0; i < MEMORY_BANKS; i++)
        banktab[i] = &mmujit_bank;
    memcpy(grd_saved, jit_grd_tab, sizeof grd_saved);
    memset(jit_grd_tab, 0x03, sizeof grd_saved);   /* every guard: slow path */
    fast_len_saved = jit_fast_len;
    jit_fast_len = 0;
    mem_banks_saved = regs.mem_banks;
    regs.mem_banks = (uintptr)banktab;
    /* phase 2: compiled accesses take the translated inline path (E68
     * accessors). Any other accessor set: every access through the bank
     * calls (phase 1). */
    fast_ok = !nofast && pistorm_jit_e68_active();
    mmujit_fast = fast_ok;
    special_mem_default = fast_ok ? 0 : (S_READ | S_WRITE | S_N_ADDR);
    if (fast_ok)
        bank_flags_clear();
    mmujit_on = 1;
}

static void layer_off(void)
{
    grd_open = 0;
    mmujit_on = 0;
    bank_flags_restore();
    mmujit_fast = fast_ok = 0;
    special_mem_default = 0;
    regs.mem_banks = mem_banks_saved;
    memcpy(jit_grd_tab, grd_saved, sizeof grd_saved);
    jit_fast_len = fast_len_saved;
}

/* jit_grd_set (pistorm_natmem.cpp) while translation is on: the real
 * value goes into the copy that comes back when it goes off */
/* While the inline path is in use, the JIT's trace loop must not mark
 * instructions "special" from the bank behind the LOGICAL address
 * (get_*_jit/put_*_jit in memory.h OR in mem_banks[logical]->jit_*_flag):
 * a page mapped from ST-RAM's addresses onto FastRAM would compile to the
 * bank-call path for ever - Rayman's whole working set did. The inline
 * path tests the translated page at run time, so the flags are zeroed in
 * every bank while it is on and restored when it goes off. */
#define MAXB 256
static struct { addrbank *b; int rf, wf; } bsave[MAXB];
static int nbsave;

static void bank_flags_clear(void)
{
    nbsave = 0;
    for (int i = 0; i < MEMORY_BANKS; i++) {
        addrbank *b = mem_banks[i];
        if (!b || (!b->jit_read_flag && !b->jit_write_flag))
            continue;
        int k;
        for (k = 0; k < nbsave && bsave[k].b != b; k++) ;
        if (k < nbsave)
            continue;
        if (nbsave == MAXB) {
            fprintf(stderr, "[MMUJIT] more than %d special banks - left as they are\n", MAXB);
            break;
        }
        bsave[nbsave].b = b;
        bsave[nbsave].rf = b->jit_read_flag;
        bsave[nbsave].wf = b->jit_write_flag;
        nbsave++;
        b->jit_read_flag = b->jit_write_flag = 0;
    }
}

static void bank_flags_restore(void)
{
    for (int k = 0; k < nbsave; k++) {
        bsave[k].b->jit_read_flag = bsave[k].rf;
        bsave[k].b->jit_write_flag = bsave[k].wf;
    }
    nbsave = 0;
}

/* jit_grd_set (pistorm_natmem.cpp) while translation is on: the guard
 * value from the bank's real flags goes into the copy restored when
 * translation goes off */
int mmujit_grd_set(unsigned page, const addrbank *b)
{
    if (!mmujit_on)
        return 0;
    int rf = b->jit_read_flag, wf = b->jit_write_flag;
    for (int k = 0; k < nbsave; k++)
        if (bsave[k].b == b) { rf = bsave[k].rf; wf = bsave[k].wf; break; }
    uae_u8 v = (uae_u8)((rf ? 1 : 0) | (wf ? 2 : 0));
    if (grd_saved[page] != v) {
        grd_saved[page] = v;
        tables_flush();                 /* inline entries came from the old value */
    }
    return 1;
}

void mmujit_init(int enable, int cpu)
{
    m030 = cpu == 68030;
    mmujit_grd = m030;
    const char *e = getenv("PISTORM_MMU_JIT_DEBUG");
    dbg = e && *e == '1';
    e = getenv("PISTORM_MMU_JIT_FAST");          /* 0 = phase 1 only (A/B) */
    nofast = e && *e == '0';
    const char *tr = getenv("PISTORM_JIT_TTRANGE");
    if (enable && tr && tr[0] == '1') {
        fprintf(stderr, "[MMUJIT] not with PISTORM_JIT_TTRANGE=1 (its inline range "
                        "bypasses translation) - layer off\n");
        enable = 0;
    }
    mmujit_enabled = enable;
    if (enable)
        printf("[MMUJIT] %s MMU translation with the JIT on (cfg mmu jit)\n",
               m030 ? "68030" : "68040/060");
}

/* Translation state may have changed: TC, URP, SRP, ITTx/DTTx written,
 * PFLUSH, reset. Recompute on/off, drop every cached translation and the
 * compiled code (it holds host pointers from the old mapping). */
void mmujit_update(void)
{
    if (!mmujit_enabled)
        return;
    int want = (regs.tcr & 0x8000) != 0;
    if (m030) {
        want = (tc30 & 0x80000000) != 0;
        if (want && ((tc30 >> 20) & 15) < 12) {
            static int said;
            if (!said++)
                fprintf(stderr, "[MMUJIT] TC=%08X: pages under 4 KB are not supported - "
                                "translation stays off\n", tc30);
            want = 0;
        }
        int self = want && !nofast && identity30();
        static int was;
        if (self && !was)
            printf("[MMUJIT] guest MMU on, its tables map every address to itself: "
                   "nothing to translate, full speed (TC=%08X CRP=%08X%08X TT0=%08X TT1=%08X pc=%08X)\n",
                   tc30, (uae_u32)(crp30 >> 32), (uae_u32)crp30, tt30[0], tt30[1], m68k_getpc());
        was = self;
        if (self) {
            want = 0;
            if (!mmujit_on)
                return;                     /* still off: nothing has changed */
        }
    }
    if (want)
        tables_alloc();
    if (!mmujit_enabled)
        want = 0;
    tables_flush();
    int toggled = want != mmujit_on;
    if (dbg && want && m030)
        map_print30();
    if (want && !mmujit_on) {
        nslow = 0;
        layer_on();
        if (m030)
            printf("[MMUJIT] translation ON (%s): TC=%08X CRP=%08X%08X SRP=%08X%08X "
                   "TT0=%08X TT1=%08X pc=%08X\n", fast_ok ? "inline" : "handlers", tc30,
                   (uae_u32)(crp30 >> 32), (uae_u32)crp30, (uae_u32)(srp30 >> 32),
                   (uae_u32)srp30, tt30[0], tt30[1], m68k_getpc());
        else
        printf("[MMUJIT] translation ON (%s): TC=%04X URP=%08X SRP=%08X ITT0=%08X ITT1=%08X "
               "DTT0=%08X DTT1=%08X pc=%08X\n", fast_ok ? "inline" : "handlers", regs.tcr & 0xffff, regs.urp, regs.srp,
               regs.itt0, regs.itt1, regs.dtt0, regs.dtt1, m68k_getpc());
    } else if (!want && mmujit_on) {
        layer_off();
        if (dbg)
            printf("[MMUJIT] translation off pc=%08X\n", m68k_getpc());
    }
    /* the host pointer of the PC came from the old mapping */
    m68k_setpc(m68k_getpc());
    jit_flush();
    /* On/off: the lazy flush revalidates unchanged blocks by checksum, so
     * blocks compiled for the other state would come back - those still
     * work (every guard is the slow path) but never use the inline path.
     * A hard flush is not safe here (this can run inside a compiled
     * block): park it for the run loop's next block boundary. */
    if (toggled) {
        mmujit_flush_pending = 1;
        set_special(SPCFLAG_END_COMPILE);
    }
}

/* 68030: PMOVE wrote an MMU register, or a reset cleared them */
void mmujit_set030(uae_u32 tc, uae_u32 tt0, uae_u32 tt1, uae_u64 srp, uae_u64 crp)
{
    tc30 = tc;
    tt30[0] = tt0;
    tt30[1] = tt1;
    srp30 = srp;
    crp30 = crp;
}

/* the mode the tables are walked for is chosen per access (regs.s), so a
 * supervisor/user switch needs nothing; reset turns translation off */
void mmujit_reset(void)
{
    if (mmujit_on)
        layer_off();
    tables_flush();
    nfault = 0;
}

/* the run loop did the hard JIT flush parked by mmujit_update */
void mmujit_flushed(void)
{
    mmujit_emitted = 0;
    if (!dbg)
        return;
    printf("[MMUJIT] JIT cache flushed (hard), translation %s, pc=%08X\n",
           mmujit_on ? "on" : "off", m68k_getpc());
    fflush(stdout);
}
