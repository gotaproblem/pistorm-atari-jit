/* FASTRAM.PRG host bench: Musashi runs the real PRG over a fake GEMDOS
 * with FASTRAM.INF = "128M" and no NatFeats (the case the metal engine is:
 * the emulator cannot be asked, so the INF size is all there is).
 *   st      68000, 24 address lines, 4 MB: $01000000 is $000000 again
 *   falcon  68030, nothing at $01000000: a bus error
 *   tt      68030, 16 MB of RAM at $01000000
 * Prints what the program printed and whether it called Maddalt; exit 0
 * when that is what the mode should do (st/falcon: no Maddalt, tt: one). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "m68k.h"

static uint8_t lo[0x01000000], tt[0x01000000];
static int mode;                                 /* 0 st, 1 falcon, 2 tt */
static int stop, maddalt;
static uint32_t framesz = 6;                    /* trap frame: 6 on 68000, 8 on 68030 */
static uint32_t madd_a, madd_n;
static char out[2048]; static int outn;

#define FAKEDOS 0x0A00u                          /* 7FFF: GEMDOS in C */
#define BASEP   0x10000u
#define PRGTXT  (BASEP + 0x100)

static int hi_ok(uint32_t a) { return mode == 2 && a >= 0x01000000u && a < 0x02000000u; }
static unsigned rd8(unsigned a)
{
    if (mode == 0) a &= 0xFFFFFF;
    if (a < 0x01000000u) return lo[a];
    if (hi_ok(a)) return tt[a - 0x01000000u];
    if (getenv("BENCH_V")) fprintf(stderr, "berr rd %08X\n", a);
    m68k_pulse_bus_error();
    return 0xFF;
}
static void wr8(unsigned a, unsigned v)
{
    if (mode == 0) a &= 0xFFFFFF;
    if (a < 0x01000000u) { lo[a] = (uint8_t)v; return; }
    if (hi_ok(a)) { tt[a - 0x01000000u] = (uint8_t)v; return; }
    if (getenv("BENCH_V")) fprintf(stderr, "berr wr %08X\n", a);
    m68k_pulse_bus_error();
}
static unsigned rd16(unsigned a) { return (rd8(a) << 8) | rd8(a + 1); }
static unsigned rd32(unsigned a) { return (rd16(a) << 16) | rd16(a + 2); }
static void wr16(unsigned a, unsigned v) { wr8(a, v >> 8); wr8(a + 1, v); }
static void wr32(unsigned a, unsigned v) { wr16(a, v >> 16); wr16(a + 2, v); }
unsigned int m68k_read_memory_8(unsigned int a) { return rd8(a); }
unsigned int m68k_read_memory_16(unsigned int a) { return rd16(a); }
unsigned int m68k_read_memory_32(unsigned int a) { return rd32(a); }
unsigned int m68k_read_disassembler_8(unsigned int a) { return lo[a & 0xFFFFFF]; }
unsigned int m68k_read_disassembler_16(unsigned int a) { return (lo[a & 0xFFFFFF] << 8) | lo[(a + 1) & 0xFFFFFF]; }
unsigned int m68k_read_disassembler_32(unsigned int a) { return (m68k_read_disassembler_16(a) << 16) | m68k_read_disassembler_16(a + 2); }
void m68k_write_memory_8(unsigned int a, unsigned int v) { wr8(a, v); }
void m68k_write_memory_16(unsigned int a, unsigned int v) { wr16(a, v); }
void m68k_write_memory_32(unsigned int a, unsigned int v) { wr32(a, v); }
void stbox_pc_hook(unsigned int pc) { (void)pc; }

/* the GEMDOS calls FASTRAM.PRG makes */
static void gemdos(void)
{
    uint32_t sp = m68k_get_reg(NULL, M68K_REG_A7);
    uint16_t sr = rd16(sp);
    uint32_t args = (sr & 0x2000) ? sp + framesz : m68k_get_reg(NULL, M68K_REG_USP);
    uint16_t fn = rd16(args);
    int32_t r = 0;
    switch (fn) {
    case 0x00: case 0x31: stop = 1; m68k_end_timeslice(); break;   /* Pterm0, Ptermres */
    case 0x09: { uint32_t s = rd32(args + 2);                  /* Cconws */
        for (unsigned c; (c = lo[s & 0xFFFFFF]) && outn < (int)sizeof out - 1; s++) out[outn++] = (char)c; break; }
    case 0x20: {                                               /* Super: really switch */
        uint32_t fs = framesz, caller = sp + fs;
        if (!(sr & 0x2000)) {          /* user -> supervisor on the caller's stack */
            uint32_t usp = m68k_get_reg(NULL, M68K_REG_USP), nsp = usp - fs;
            for (uint32_t i = 0; i < fs; i += 2) wr16(nsp + i, rd16(sp + i));
            wr16(nsp, sr | 0x2000);
            m68k_set_reg(M68K_REG_A7, nsp);
            r = (int32_t)caller;       /* old SSP */
        } else {                       /* Super(ssp): back to user */
            uint32_t ssp = rd32(caller + 2), nsp = ssp - fs;
            for (uint32_t i = 0; i < fs; i += 2) wr16(nsp + i, rd16(sp + i));
            wr16(nsp, sr & ~0x2000);
            m68k_set_reg(M68K_REG_USP, caller);
            m68k_set_reg(M68K_REG_A7, nsp);
            r = 0;
        }
        break; }
    case 0x3d: { char n[64]; int i = 0; uint32_t s = rd32(args + 2);
        while (i < 63 && lo[s & 0xFFFFFF]) n[i++] = (char)lo[(s++) & 0xFFFFFF]; n[i] = 0;
        r = strcmp(n, "\\AUTO\\FASTRAM.INF") ? -33 : 6; break; }
    case 0x3f: { uint32_t n = rd32(args + 4), b = rd32(args + 8);  /* Fread */
        const char *t = "128M\r\n"; uint32_t k = 0;
        for (; t[k] && k < n; k++) lo[(b + k) & 0xFFFFFF] = (uint8_t)t[k];
        r = (int32_t)k; break; }
    case 0x3e: r = 0; break;                                   /* Fclose */
    case 0x44: r = 0; break;                                   /* Mxalloc(-1,1): no alt RAM */
    case 0x14: maddalt++; madd_a = rd32(args + 2); madd_n = rd32(args + 6); r = 0; break;
    default: fprintf(stderr, "unexpected GEMDOS %#x\n", fn); stop = 2;
    }
    m68k_set_reg(M68K_REG_D0, (uint32_t)r);
}
int bench_illg(int op)
{
    if (op == 0x7FFF) { gemdos(); return 1; }       /* falls on to the rte */
    return 0;                                        /* 7300/7301: no NatFeats */
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "bench FASTRAM.PRG st|falcon|tt\n"); return 2; }
    mode = !strcmp(argv[2], "st") ? 0 : !strcmp(argv[2], "falcon") ? 1 : 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    static uint8_t prg[65536];
    size_t n = fread(prg, 1, sizeof prg, f); fclose(f);
    uint32_t tlen = (prg[2] << 24) | (prg[3] << 16) | (prg[4] << 8) | prg[5];
    uint32_t blen = (prg[10] << 24) | (prg[11] << 16) | (prg[12] << 8) | prg[13];
    memcpy(lo + PRGTXT, prg + 28, n - 28);
    /* basepage: text len, bss base/len, empty command line */
    uint32_t bss = PRGTXT + tlen;
    lo[BASEP + 0x0C] = tlen >> 24; lo[BASEP + 0x0D] = tlen >> 16; lo[BASEP + 0x0E] = tlen >> 8; lo[BASEP + 0x0F] = tlen;
    for (int i = 0; i < 4; i++) { lo[BASEP + 0x18 + i] = (uint8_t)(bss >> (24 - 8 * i)); lo[BASEP + 0x1C + i] = (uint8_t)(blen >> (24 - 8 * i)); }
    lo[BASEP + 0x80] = 0;
    /* vectors: trap #1 -> FAKEDOS (7FFF, rte); everything else -> a stop */
    /* every other vector -> its own bra . at $0C00 + vector offset, so a stray one names itself */
    for (uint32_t v = 8; v < 0x400; v += 4) { uint32_t h = 0x0C00 + v; lo[v] = 0; lo[v + 1] = 0; lo[v + 2] = h >> 8; lo[v + 3] = h; lo[h] = 0x60; lo[h + 1] = 0xFE; }
    lo[0x84] = 0; lo[0x85] = 0; lo[0x86] = 0x0A; lo[0x87] = 0x00;
    lo[FAKEDOS] = 0x7F; lo[FAKEDOS + 1] = 0xFF; lo[FAKEDOS + 2] = 0x4E; lo[FAKEDOS + 3] = 0x73;   /* rte */
    lo[0x0A10] = 0x60; lo[0x0A11] = 0xFE;                       /* unexpected vector: bra . */
    lo[0x1000] = 0x12; lo[0x1001] = 0x34; lo[0x1002] = 0x56; lo[0x1003] = 0x78;   /* low RAM the probe borrows */
    /* reset: SSP, PC */
    lo[0] = 0; lo[1] = 0; lo[2] = 0x80; lo[3] = 0;
    lo[4] = (PRGTXT >> 24) & 0xFF; lo[5] = (PRGTXT >> 16) & 0xFF; lo[6] = (PRGTXT >> 8) & 0xFF; lo[7] = PRGTXT & 0xFF;
    m68k_init();
    m68k_set_cpu_type(mode == 0 ? M68K_CPU_TYPE_68000 : M68K_CPU_TYPE_68030);
    m68k_pulse_reset();
    /* user mode with the basepage pointer on the stack, as a PRG starts */
    framesz = mode == 0 ? 6 : 8;
    m68k_set_reg(M68K_REG_SR, 0x0000);
    m68k_set_reg(M68K_REG_ISP, 0x8000);
    m68k_set_reg(M68K_REG_USP, 0x7000);
    m68k_set_reg(M68K_REG_A7, 0x7000 - 8);
    lo[0x7000 - 4] = BASEP >> 24; lo[0x7000 - 3] = BASEP >> 16; lo[0x7000 - 2] = BASEP >> 8; lo[0x7000 - 1] = BASEP;
    m68k_set_reg(M68K_REG_PC, PRGTXT);
    for (int i = 0; i < 20000 && !stop; i++) {
        m68k_execute(1000);
        uint32_t pc = m68k_get_reg(NULL, M68K_REG_PC);
        if (pc >= 0x0C08 && pc < 0x1000) {
            uint32_t sp = m68k_get_reg(NULL, M68K_REG_A7);
            printf("stray exception: vector $%03X, stacked SR %04X PC %08X\n", pc - 0x0C00, rd16(sp), rd32(sp + 2));
            stop = 3;
        }
    }
    out[outn] = 0;
    printf("[%s] printed: %s", argv[2], out);
    printf("[%s] Maddalt calls %d", argv[2], maddalt);
    if (maddalt) printf(" ($%08X, %u MB)", madd_a, madd_n >> 20);
    printf("; low RAM $1000 = %02X%02X%02X%02X\n", lo[0x1000], lo[0x1001], lo[0x1002], lo[0x1003]);
    int want = mode == 2;
    int ok = (stop == 1) && (maddalt == want) && lo[0x1000] == 0x12 && lo[0x1003] == 0x78;
    printf("[%s] %s\n", argv[2], ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}
