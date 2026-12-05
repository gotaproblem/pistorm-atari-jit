// SPDX-License-Identifier: MIT
/* See tt_hw.h and doc/TT-DESIGN.md. */
#include "tt_hw.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "platforms/atari/psvidel/psvidel.h"

/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */
static uint64_t clock_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t (*g_now)(void) = clock_ns;

void tt_hw_set_clock(uint64_t (*now_ns)(void))
{
    g_now = now_ns ? now_ns : clock_ns;
}

/* ------------------------------------------------------------------ */
/* TT MFP: an MC68901 at $FFFA81-$FFFAAF (odd bytes)                   */
/* ------------------------------------------------------------------ */
/* register index = (addr - $FFFA81) / 2, as on the ST's MFP */
enum { M_GPIP, M_AER, M_DDR, M_IERA, M_IERB, M_IPRA, M_IPRB, M_ISRA, M_ISRB,
       M_IMRA, M_IMRB, M_VR, M_TACR, M_TBCR, M_TCDCR, M_TADR, M_TBDR, M_TCDR,
       M_TDDR, M_SCR, M_UCR, M_RSR, M_TSR, M_UDR, M_NREG };

#define MFP_HZ 2457600u                       /* the TT MFP's timer clock */

/* interrupt channels (bit N of IERA:IERB = channel N) */
#define CH_TIMER_D  4
#define CH_TIMER_C  5
#define CH_TIMER_B  8
#define CH_TIMER_A 13

static const uint16_t g_presc[8] = { 0, 4, 10, 16, 50, 64, 100, 200 };

typedef struct {
    uint8_t  reload;          /* data register as written (0 = 256)       */
    uint8_t  counter;         /* the main counter (0 = 256)               */
    uint16_t presc;           /* input clocks per count; 0 = stopped      */
    uint32_t pre_left;        /* input clocks until the next count        */
    int      ch;              /* its interrupt channel                    */
} mfp_timer_t;

static struct {
    uint8_t     r[M_NREG];
    mfp_timer_t t[4];         /* A B C D                                  */
    uint64_t    last_ns;
    uint64_t    rem;          /* ns * MFP_HZ not yet a whole clock        */
} M;

static void mfp_raise(int ch)
{
    /* 68901: pending is set only while the channel is enabled */
    if (ch >= 8) {
        uint8_t b = (uint8_t)(1u << (ch - 8));
        if (M.r[M_IERA] & b) M.r[M_IPRA] |= b;
    } else {
        uint8_t b = (uint8_t)(1u << ch);
        if (M.r[M_IERB] & b) M.r[M_IPRB] |= b;
    }
}

/* n input clocks for one delay-mode timer */
static void timer_run(mfp_timer_t *t, uint64_t n)
{
    if (!t->presc || !n)
        return;
    if (n < t->pre_left) {
        t->pre_left -= (uint32_t)n;
        return;
    }
    n -= t->pre_left;
    uint64_t counts = 1 + n / t->presc;
    t->pre_left = t->presc - (uint32_t)(n % t->presc);
    uint32_t c = t->counter ? t->counter : 256u;
    uint32_t r = t->reload ? t->reload : 256u;
    if (counts < c) {
        t->counter = (uint8_t)(c - counts);
        return;
    }
    counts -= c;                              /* reached 0: reload, raise  */
    t->counter = (uint8_t)(r - (uint32_t)(counts % r));
    mfp_raise(t->ch);
}

/* bring every timer up to now */
static void mfp_advance(void)
{
    uint64_t now = g_now();
    uint64_t dt = now - M.last_ns;
    M.last_ns = now;
    if (dt > 10000000000ull)                  /* 10 s idle: enough of it   */
        dt = 10000000000ull;
    uint64_t x = dt * MFP_HZ + M.rem;
    uint64_t clocks = x / 1000000000ull;
    M.rem = x % 1000000000ull;
    for (int i = 0; i < 4; i++)
        timer_run(&M.t[i], clocks);
}

/* a timer's mode nibble/triple: delay modes count, everything else stops
 * it here (event count and pulse width need inputs the TT has nowhere) */
static void timer_mode(mfp_timer_t *t, unsigned mode)
{
    uint16_t p = (mode >= 1 && mode <= 7) ? g_presc[mode] : 0;
    if (p && !t->presc)
        t->pre_left = p;                      /* the prescaler starts fresh */
    t->presc = p;
}

static uint8_t mfp_read(int reg)
{
    mfp_advance();
    switch (reg) {
    case M_GPIP:                              /* nothing drives an input    */
        return (uint8_t)((M.r[M_GPIP] & M.r[M_DDR]) | (0xFFu & ~M.r[M_DDR]));
    case M_TADR: return M.t[0].counter;
    case M_TBDR: return M.t[1].counter;
    case M_TCDR: return M.t[2].counter;
    case M_TDDR: return M.t[3].counter;
    case M_RSR:  return (uint8_t)(M.r[M_RSR] & 0x7Fu);   /* nothing received */
    case M_TSR:  return (uint8_t)(M.r[M_TSR] | 0x80u);   /* buffer empty      */
    case M_UDR:  return 0;
    default:     return M.r[reg];
    }
}

static void mfp_write(int reg, uint8_t v)
{
    mfp_advance();
    switch (reg) {
    case M_IERA: M.r[M_IERA] = v; M.r[M_IPRA] &= v; break;   /* disable: */
    case M_IERB: M.r[M_IERB] = v; M.r[M_IPRB] &= v; break;   /* not pending */
    case M_IPRA: case M_IPRB: case M_ISRA: case M_ISRB:
        M.r[reg] &= v;                        /* only 0 bits do anything    */
        break;
    case M_TACR: M.r[reg] = v & 0x1Fu; timer_mode(&M.t[0], v & 0x0Fu); break;
    case M_TBCR: M.r[reg] = v & 0x1Fu; timer_mode(&M.t[1], v & 0x0Fu); break;
    case M_TCDCR:
        M.r[reg] = v & 0x77u;
        timer_mode(&M.t[2], (v >> 4) & 7u);
        timer_mode(&M.t[3], v & 7u);
        break;
    case M_TADR: case M_TBDR: case M_TCDR: case M_TDDR: {
        mfp_timer_t *t = &M.t[reg - M_TADR];
        t->reload = v;
        if (!t->presc)                        /* stopped: the counter too   */
            t->counter = v;
        break;
    }
    default:
        M.r[reg] = v;
        break;
    }
}

static void mfp_reset(void)
{
    memset(&M, 0, sizeof M);
    M.t[0].ch = CH_TIMER_A;
    M.t[1].ch = CH_TIMER_B;
    M.t[2].ch = CH_TIMER_C;
    M.t[3].ch = CH_TIMER_D;
    M.r[M_TSR] = 0x80;
    M.last_ns = g_now();
}

/* ------------------------------------------------------------------ */
/* TT Shifter and palette                                               */
/* ------------------------------------------------------------------ */
static struct {
    uint8_t  mode;            /* $FF8262: bits 0-2 mode, 4 hyper mono, 7 S/H */
    uint8_t  bank;            /* $FF8263: bits 0-3                         */
    uint16_t pal[256];        /* $0RGB                                     */
} V;

static uint32_t tt_xrgb(uint16_t c)
{
    uint32_t r = (c >> 8) & 15u, g = (c >> 4) & 15u, b = c & 15u;
    return 0xFF000000u | (r * 17u) << 16 | (g * 17u) << 8 | (b * 17u);
}

/* what the renderer indexes: per mode, from the bank and the specials */
static void video_push(void)
{
    uint32_t x[256];
    unsigned m = V.mode & 7u;
    int hyper = (V.mode & 0x10u) != 0;
    memset(x, 0, sizeof x);
    for (int i = 0; i < 256; i++)
        x[i] = 0xFF000000u;
    if (m == 6) {                             /* TT high: black on white   */
        x[0] = 0xFFFFFFFFu;
        x[1] = 0xFF000000u;
    } else if (m == 2) {                      /* ST high: the last two TT   */
        int base = (V.pal[0] >> 1) & 1;       /* entries, bit 1 of entry 0  */
        x[base] = tt_xrgb(V.pal[254]);        /* swaps them                 */
        x[base ^ 1] = tt_xrgb(V.pal[255]);
    } else {
        int n = (m == 7) ? 256 : 16;          /* TT low: all 256            */
        int first = (n == 256) ? 0 : (V.bank & 15) * 16;
        for (int i = 0; i < n; i++) {
            uint16_t c = V.pal[first + i];
            if (hyper) {
                uint32_t g = c & 0xFFu;
                x[i] = 0xFF000000u | g << 16 | g << 8 | g;
            } else
                x[i] = tt_xrgb(c);
        }
    }
    psvidel_tt_set(V.mode, x);
}

static uint16_t st_to_tt(uint16_t st)
{
    st &= 0x0FFFu;
    return (uint16_t)(((st & 0x777u) << 1) | ((st & 0x888u) >> 3));
}

static uint16_t tt_to_st(uint16_t tt)
{
    return (uint16_t)(((tt >> 1) & 0x777u) | ((tt & 0x111u) << 3));
}

/* ------------------------------------------------------------------ */
/* SCU, SCC DMA, SCSI DMA, DIP switches                                 */
/* ------------------------------------------------------------------ */
static uint8_t g_scu[16];                     /* $FF8E00-$FF8E0F           */
static uint8_t g_sccdma[32];                  /* $FF8C00-$FF8C1F           */
static uint8_t g_scsidma[32];                 /* $FF8700-$FF871F           */
static int     g_logged;

/* ------------------------------------------------------------------ */
int tt_hw_owns(uint32_t a, int write)
{
    if (!emulator_tt())
        return 0;
    a &= 0x00FFFFFFu;
    if (a >= 0xFF8240u && a < 0xFF8260u)
        return !write;                        /* reads: the TT's palette    */
    return (a >= 0xFF8262u && a < 0xFF8264u) ||
           (a >= 0xFF8400u && a < 0xFF8600u) ||
           (a >= 0xFF8700u && a < 0xFF8720u) ||
           (a >= 0xFF8C00u && a < 0xFF8C20u) ||
           (a >= 0xFF8E00u && a < 0xFF8E10u) ||
           (a >= 0xFF9200u && a < 0xFF9202u) ||
           (a >= 0xFFFA80u && a < 0xFFFAB0u);
}

static uint8_t read8(uint32_t a)
{
    if (a >= 0xFFFA80u && a < 0xFFFAB0u)
        return (a & 1u) ? mfp_read((int)((a - 0xFFFA81u) >> 1)) : 0xFFu;
    if (a >= 0xFF8240u && a < 0xFF8260u) {
        uint16_t st = tt_to_st(V.pal[(V.bank & 15) * 16 + ((a - 0xFF8240u) >> 1)]);
        return (a & 1u) ? (uint8_t)st : (uint8_t)(st >> 8);
    }
    if (a == 0xFF8262u) return V.mode;
    if (a == 0xFF8263u) return (uint8_t)(V.bank & 15u);
    if (a >= 0xFF8400u && a < 0xFF8600u) {
        uint16_t c = V.pal[(a - 0xFF8400u) >> 1];
        return (a & 1u) ? (uint8_t)c : (uint8_t)(c >> 8);
    }
    if (a >= 0xFF8E00u && a < 0xFF8E10u) {
        unsigned r = a - 0xFF8E00u;
        if (r == 0x03u || r == 0x0Fu)         /* nothing pending (phase 2)  */
            return 0;
        return g_scu[r];
    }
    if (a >= 0xFF8C00u && a < 0xFF8C20u) {
        unsigned r = a - 0xFF8C00u;
        if ((r < 0x10u && !(r & 1u)) || r >= 0x14u)
            return 0;                         /* no register, no bus error  */
        return g_sccdma[r];
    }
    if (a >= 0xFF8700u && a < 0xFF8720u)
        return g_scsidma[a - 0xFF8700u];
    if (a == 0xFF9200u)                       /* DIP switches (1 = off):    */
        return 0xFFu;                         /* DMA sound fitted, DD drive */
    return 0;
}

static int write8(uint32_t a, uint8_t v)
{
    if (a >= 0xFFFA80u && a < 0xFFFAB0u) {
        if (a & 1u)
            mfp_write((int)((a - 0xFFFA81u) >> 1), v);
        return -1;
    }
    if (a == 0xFF8262u) {
        V.mode = (uint8_t)(v & 0x97u);
        video_push();
        if (!g_logged) {
            g_logged = 1;
            fprintf(stderr, "[TT] TT Shifter: first mode write $%02X\n", v);
        }
        return (v & 7u) <= 2u ? (int)(v & 7u) : -1;     /* ST mode: the ST  */
    }                                                   /* Shifter shows it */
    if (a == 0xFF8263u) {
        V.bank = (uint8_t)(v & 15u);
        video_push();
        return -1;
    }
    if (a >= 0xFF8400u && a < 0xFF8600u) {
        uint16_t *c = &V.pal[(a - 0xFF8400u) >> 1];
        if (a & 1u) *c = (uint16_t)((*c & 0x0F00u) | v);
        else        *c = (uint16_t)((*c & 0x00FFu) | ((v & 0x0Fu) << 8));
        video_push();
        return -1;
    }
    if (a >= 0xFF8E00u && a < 0xFF8E10u) {
        g_scu[a - 0xFF8E00u] = v;
        return -1;
    }
    if (a >= 0xFF8C00u && a < 0xFF8C20u) {
        g_sccdma[a - 0xFF8C00u] = v;
        return -1;
    }
    if (a >= 0xFF8700u && a < 0xFF8720u) {
        g_scsidma[a - 0xFF8700u] = v;
        return -1;
    }
    return -1;                                /* DIP switches: read only    */
}

uint32_t tt_hw_read(uint32_t a, int size)
{
    uint32_t v = 0;
    a &= 0x00FFFFFFu;
    for (int i = 0; i < size; i++)
        v = (v << 8) | read8(a + (uint32_t)i);
    return v;
}

int tt_hw_write(uint32_t a, uint32_t v, int size)
{
    int st = -1;
    a &= 0x00FFFFFFu;
    for (int i = 0; i < size; i++) {
        int r = write8(a + (uint32_t)i, (uint8_t)(v >> (8 * (size - 1 - i))));
        if (r >= 0)
            st = r;
    }
    return st;
}

/* ST palette words written to the real Shifter: on a TT they are the
 * current bank's 16 TT entries (STE colour order: bit 3 is the low one).
 * A byte write changes nothing on a TT. */
uint32_t tt_hw_bus_value(uint32_t a, uint32_t v, int size)
{
    static int told;
    uint32_t m;
    if (!emulator_tt())
        return v;
    /* the $FF820A sync bit within this access, as a mask */
    if (size == 1 && a == 0xFF820Au)       m = 0x01u;
    else if (size == 2 && a == 0xFF820Au)  m = 0x0100u;
    else if (size == 4 && a == 0xFF8208u)  m = 0x0100u;
    else if (size == 4 && a == 0xFF820Au)  m = 0x01000000u;
    else return v;
    if ((v & m) && !told) {
        told = 1;
        fprintf(stderr, "[TT] $FF820A: TOS sets the sync bit - kept off the "
                        "board (on the ST GLUE it is external sync: no VBL)\n");
    }
    return v & ~m;
}

void tt_hw_snoop(uint32_t a, uint32_t v, int size)
{
    if (!emulator_tt() || size < 2)
        return;
    a &= 0x00FFFFFFu;
    int any = 0;
    for (int i = 0; i < size; i += 2, a += 2) {
        if (a < 0xFF8240u || a >= 0xFF8260u)
            continue;
        uint16_t st = (uint16_t)(v >> (8 * (size - 2 - i)));
        V.pal[(V.bank & 15) * 16 + ((a - 0xFF8240u) >> 1)] = st_to_tt(st);
        any = 1;
    }
    if (any)
        video_push();
}

void tt_hw_reset(int cold)
{
    mfp_reset();
    uint8_t gp2 = g_scu[11];
    memset(g_scu, 0, sizeof g_scu);
    if (!cold)                                /* GPR2 lives through a warm  */
        g_scu[11] = gp2;                      /* reset                      */
    /* GPR1 bit 0 is set after every reset, cold too: Hatari does the same
     * ("TOS v2 / v3 crash on MegaSTE / TT unless gen reg 1 has this
     * value") and its TOS 3.06 TT run - the one doc/TT-DESIGN.md is
     * measured from - read 1 at $E00086. */
    g_scu[9] = 0x01;
    memset(g_sccdma, 0, sizeof g_sccdma);
    memset(g_scsidma, 0, sizeof g_scsidma);
    if (cold)
        memset(&V, 0, sizeof V);
    V.mode = 0;                               /* a reset puts the TT Shifter */
    V.bank = 0;                               /* in ST low, bank 0           */
    video_push();
}
