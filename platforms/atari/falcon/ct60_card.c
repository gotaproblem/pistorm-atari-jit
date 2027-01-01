// SPDX-License-Identifier: MIT
/* The CT60 card, as its TOS sees it. See ct60_card.h.
 *
 * Register window (CTHG.pdf, sdram.S and xbios2.S of ct60tos). The address
 * is the data: a write's value does not matter.
 *   $F0000000 SCL=0   $F0400000 SCL=1   $F0800000 SDA=0   $F0C00000 SDA=1
 *             read: D0 = SDA, D1 = SCL
 *   $F1000000 TLV0831 CS=0  $F1400000 CS=1  $F1800000 CLK=0  $F1C00000 CLK=1
 *             read: D0 = data
 *   $F2xx0000 SDRAM controller   $F3x00000, $F8x00000 IDE port select
 *   $FA800000 power off
 */
#include "ct60_card.h"

#include <stdio.h>
#include <string.h>

static uint8_t *g_flash;
static char     g_file[512];
static int    (*g_temp)(void);

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int ct60_is_tos(const uint8_t *rom, uint32_t size)
{
    return rom && size > 0x80000u && size <= CT60_FLASH_SIZE && rom[2] == 4 &&
           rom[0x30] == 0x4E && rom[0x31] == 0xF9 &&          /* jmp init_060 */
           be32(rom + 0x32) >= CT60_FLASH_BASE + 0x80000u &&
           be32(rom + 0x32) < CT60_FLASH_BASE + size;
}

/* ---- the SDRAM module's SPD EEPROM (I2C address $50) -------------------- */
static uint8_t g_spd[128];

static int spd_make(uint32_t ram_bytes)
{
    int mb = 0;
    memset(g_spd, 0, sizeof g_spd);
    for (int m = 64; m <= 512; m *= 2)
        if ((ram_bytes >> 20) >= (uint32_t)m)
            mb = m;
    if (!mb)
        return 0;
    g_spd[0]  = 128;                     /* bytes used                      */
    g_spd[1]  = 8;                       /* 256-byte EEPROM                 */
    g_spd[2]  = 4;                       /* SDRAM                           */
    g_spd[3]  = mb >= 256 ? 13 : 12;     /* rows                            */
    g_spd[4]  = mb == 64 || mb == 256 ? 9 : 10;  /* columns                 */
    g_spd[5]  = 1;                       /* one bank                        */
    g_spd[6]  = 64;                      /* data width                      */
    g_spd[8]  = 1;                       /* LVTTL                           */
    g_spd[9]  = 0x75;                    /* 7.5 ns: PC133                   */
    g_spd[10] = 0x54;
    g_spd[12] = 0x80;                    /* 15.6 us, self refresh           */
    g_spd[13] = 8;
    g_spd[15] = 1;
    g_spd[16] = 0x8F;
    g_spd[17] = 4;                       /* banks per device                */
    g_spd[18] = 0x06;                    /* CAS latency 2 and 3             */
    g_spd[19] = g_spd[20] = 1;
    g_spd[22] = 0x0E;
    g_spd[23] = 0x75; g_spd[24] = 0x54;
    g_spd[27] = 15; g_spd[28] = 15; g_spd[29] = 15; g_spd[30] = 45;
    g_spd[31] = (uint8_t)(mb / 4);       /* bank density, 4 MB units        */
    g_spd[62] = 0x12;
    memcpy(g_spd + 65, "PISTORM", 7);
    snprintf((char *)g_spd + 73, 19, "PISTORM TTRAM %-4d", mb);
    g_spd[93] = 0x26; g_spd[94] = 0x52;  /* 2026, week 52 (BCD)             */
    unsigned s = 0;
    for (int i = 0; i < 63; i++) s += g_spd[i];
    g_spd[63] = (uint8_t)s;
    return mb;
}

/* A bit-level I2C slave. The two lines are open drain: SDA reads 1 only when
 * neither the master nor the slave pulls it down. */
enum { I2C_IDLE, I2C_ADDR, I2C_PTR, I2C_WRITE, I2C_READ };
static struct {
    int scl, sda, pull;                  /* master's lines; slave pulls SDA */
    int st, bits, rw;
    uint8_t sh, ptr;
    int mod;                             /* a module is fitted              */
} ic;

static void i2c_lines(int scl, int sda)
{
    const int oscl = ic.scl, osda = ic.sda;
    ic.scl = scl; ic.sda = sda;
    if (oscl && scl && osda && !sda) {                 /* start              */
        ic.st = I2C_ADDR; ic.bits = 0; ic.pull = 0;
        return;
    }
    if (oscl && scl && !osda && sda) {                 /* stop               */
        ic.st = I2C_IDLE; ic.pull = 0;
        return;
    }
    if (ic.st == I2C_IDLE)
        return;
    if (!oscl && scl) {                                /* rising: sample     */
        if (ic.bits < 8) {
            if (ic.st != I2C_READ) ic.sh = (uint8_t)(ic.sh << 1 | (sda & 1));
        } else if (ic.st == I2C_READ && sda)
            ic.st = I2C_IDLE;                          /* master's NAK: end  */
        ic.bits++;
        return;
    }
    if (oscl && !scl) {                                /* falling: drive     */
        ic.pull = 0;
        if (ic.st == I2C_READ) {
            if (ic.bits == 9) { ic.ptr++; ic.bits = 0; }
            if (ic.bits < 8)
                ic.pull = !(g_spd[ic.ptr & 127] >> (7 - ic.bits) & 1);
            return;
        }
        if (ic.bits == 8) {                            /* acknowledge?       */
            if (ic.st == I2C_ADDR) {
                if (!ic.mod || (ic.sh >> 1) != 0x50) { ic.st = I2C_IDLE; return; }
                ic.rw = ic.sh & 1;
            } else if (ic.st == I2C_PTR)
                ic.ptr = ic.sh;
            /* I2C_WRITE: taken and dropped, the SPD is write protected */
            ic.pull = 1;
        } else if (ic.bits == 9) {
            ic.bits = 0;
            if (ic.st == I2C_ADDR) ic.st = ic.rw ? I2C_READ : I2C_PTR;
            else if (ic.st == I2C_PTR) ic.st = I2C_WRITE;
            if (ic.st == I2C_READ)
                ic.pull = !(g_spd[ic.ptr & 127] >> 7);
        }
    }
}

/* ---- the 68060's temperature: a TLV0831 8-bit serial ADC ---------------- */
static struct { int cs, clk, rises; uint8_t val; } tl = { 1, 0, 0, 0 };

static uint8_t temp_code(int c)
{
    /* xbios2.S: 0 C = 197, 25 C = 208, 50 C = 218, 100 C = 236 */
    if (c < 0) c = 0;
    if (c > 100) c = 100;
    return (uint8_t)(c <= 25 ? 197 + c * 11 / 25 : c <= 50 ? 208 + (c - 25) * 10 / 25
                                                          : 218 + (c - 50) * 18 / 50);
}

static void tlv_cs(int cs)
{
    if (tl.cs && !cs) {
        tl.rises = 0;
        tl.val = temp_code(g_temp ? g_temp() : 40);
    }
    tl.cs = cs;
}

static void tlv_clk(int clk)
{
    if (!tl.clk && clk && !tl.cs) tl.rises++;
    tl.clk = clk;
}

static uint32_t tlv_data(void)
{
    const int bit = tl.rises - 3;        /* two clocks, then D7 first        */
    return !tl.cs && bit >= 0 && bit < 8 ? tl.val >> (7 - bit) & 1u : 1u;
}

/* ---- the window ----------------------------------------------------------- */
static uint32_t lanes(uint32_t a, uint32_t v, int size)   /* long on the bus */
{
    return size == 4 ? v : size == 2 ? (v >> (a & 2 ? 0 : 16)) & 0xFFFFu
                                     : (v >> (8 * (3 - (a & 3)))) & 0xFFu;
}

uint32_t ct60_reg_read(uint32_t a, int size)
{
    uint32_t v = 0;
    switch (a >> 24) {
    case 0xF0: v = (uint32_t)(ic.scl << 1 | (ic.sda && !ic.pull)); break;
    case 0xF1: v = tlv_data(); break;
    }
    return lanes(a, v, size);
}

void ct60_reg_write(uint32_t a, uint32_t v, int size)
{
    static int said_off;
    const int sel = a >> 22 & 3;
    (void)v; (void)size;
    switch (a >> 24) {
    case 0xF0:
        if (sel & 2) i2c_lines(ic.scl, sel & 1);
        else         i2c_lines(sel & 1, ic.sda);
        break;
    case 0xF1:
        if (sel & 2) tlv_clk(sel & 1);
        else         tlv_cs(sel & 1);
        break;
    case 0xFA:
        if (a & 0x00800000u && !said_off++)
            fprintf(stderr, "[CT60] power off requested (not acted on)\n");
        break;
    default: break;                      /* SDRAM timing, IDE port select    */
    }
}

/* ---- the flash --------------------------------------------------------------
 * A 29F800 behind a 16-bit bus; the TOS erases and programs its parameter
 * sector with the usual unlock cycles (data on D15-D0 of each word). Only
 * that last 64 KB can be changed here: the rest is the ROM image. */
static enum { FL_READ, FL_U1, FL_U2, FL_AUTO, FL_PROG, FL_E1, FL_E2, FL_E3 } fl;

static void param_save(void)
{
    FILE *f;
    if (!g_file[0]) return;
    if (!(f = fopen(g_file, "wb"))) {
        fprintf(stderr, "[CT60] cannot write %s - settings not kept\n", g_file);
        return;
    }
    fwrite(g_flash + CT60_PARAM_OFF, 1, CT60_FLASH_SIZE - CT60_PARAM_OFF, f);
    fclose(f);
}

static int g_dirty;                      /* programmed, not saved yet        */

static void flash_word(uint32_t off, uint16_t w)
{
    const uint8_t c = (uint8_t)w;
    const uint32_t lo = off & 0xFFF;
    switch (fl) {
    case FL_READ: case FL_AUTO:
        if (lo == 0xAAA && c == 0xAA) fl = FL_U1;
        else if (c == 0xF0) fl = FL_READ;
        break;
    case FL_U1: fl = lo == 0x554 && c == 0x55 ? FL_U2 : FL_READ; break;
    case FL_U2:
        fl = lo != 0xAAA ? FL_READ : c == 0x90 ? FL_AUTO : c == 0xA0 ? FL_PROG :
             c == 0x80 ? FL_E1 : FL_READ;
        if (fl == FL_READ && g_dirty) { g_dirty = 0; param_save(); }
        break;
    case FL_PROG:
        if (off >= CT60_PARAM_OFF) {
            g_flash[off] &= (uint8_t)(w >> 8);         /* bits only go 1 to 0 */
            g_flash[off + 1] &= (uint8_t)w;
            g_dirty = 1;
        }
        fl = FL_READ;
        break;
    case FL_E1: fl = lo == 0xAAA && c == 0xAA ? FL_E2 : FL_READ; break;
    case FL_E2: fl = lo == 0x554 && c == 0x55 ? FL_E3 : FL_READ; break;
    case FL_E3:
        if (c == 0x30 && off >= CT60_PARAM_OFF) {
            /* a real chip has one 64 KB sector here, or 32+8+8+16 KB ones;
             * the ROM asks for each: the whole block is one sector to us,
             * so the first command clears it and the others find it clear */
            memset(g_flash + CT60_PARAM_OFF, 0xFF, CT60_FLASH_SIZE - CT60_PARAM_OFF);
            g_dirty = 1;
        }
        fl = FL_READ;
        break;
    }
}

uint32_t ct60_flash_read(uint32_t off, int size)
{
    uint32_t v = 0;
    off &= CT60_FLASH_SIZE - 1;
    if (fl == FL_AUTO) {                 /* who are you: AMD 29F800BB        */
        const uint16_t id = off & 2 ? 0x2258 : 0x0001;
        return size == 4 ? 0x00012258u : size == 2 ? id : (off & 1 ? id & 0xFFu : id >> 8);
    }
    for (int i = 0; i < size; i++)
        v = v << 8 | g_flash[(off + (uint32_t)i) & (CT60_FLASH_SIZE - 1)];
    return v;
}

void ct60_flash_write(uint32_t off, uint32_t v, int size)
{
    off &= CT60_FLASH_SIZE - 1;
    if (size == 4) { flash_word(off, (uint16_t)(v >> 16)); flash_word(off + 2, (uint16_t)v); }
    else if (size == 2) flash_word(off & ~1u, (uint16_t)v);
}

/* ---- life cycle ------------------------------------------------------------ */
int ct60_card_present(void) { return g_flash != NULL; }
void ct60_card_set_temp(int (*celsius)(void)) { g_temp = celsius; }

void ct60_card_reset(void)
{
    const int mod = ic.mod;
    memset(&ic, 0, sizeof ic);
    ic.scl = ic.sda = 1; ic.mod = mod;
    tl.cs = 1; tl.clk = 0; tl.rises = 0;
    fl = FL_READ;
    if (g_dirty) { g_dirty = 0; param_save(); }
}

/* A card nobody has set up yet: as CT60CONF.CPX would leave it, with 32-bit
 * and 8-bit chunky allowed for the desktop (Set Video greys them out on an
 * erased sector). One block: long 0 clear = in use, then parameter n in
 * long n+1, -1 = never set. Parameter 6 is the SuperVidel's: boot mode
 * $401A (640x480, 16 colours, the ROM's own choice) and $105F = layout 1,
 * PMMU boost, Videl modes accelerated, video dialog, both outputs, 32-bit,
 * 8-bit chunky. */
static void param_default(void)
{
    static const uint8_t sv[4] = { 0x40, 0x1A, 0x10, 0x5F };
    memset(g_flash + CT60_PARAM_OFF, 0, 4);
    memcpy(g_flash + CT60_PARAM_OFF + 7 * 4, sv, 4);
}

int ct60_card_init(uint8_t *flash, const char *param_file, uint32_t ram_bytes)
{
    FILE *f;
    size_t n = 0;
    g_flash = flash;
    g_file[0] = 0;
    memset(flash + CT60_PARAM_OFF, 0xFF, CT60_FLASH_SIZE - CT60_PARAM_OFF);
    if (param_file && *param_file) {
        snprintf(g_file, sizeof g_file, "%s", param_file);
        if ((f = fopen(g_file, "rb"))) {
            n = fread(flash + CT60_PARAM_OFF, 1, CT60_FLASH_SIZE - CT60_PARAM_OFF, f);
            fclose(f);
            fprintf(stderr, "[CT60] settings from %s (%zu bytes)\n", g_file, n);
        }
    }
    if (!n) param_default();
    g_dirty = 0;
    const int mb = spd_make(ram_bytes);
    ic.mod = mb != 0;
    ct60_card_reset();
    return mb;
}
