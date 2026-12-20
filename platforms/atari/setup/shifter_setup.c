/*
 * shifter_setup.c - see shifter_setup.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shifter_setup.h"
#include "gpio/ps_protocol.h"
#include "shifter_blank.h"
#include "psfont8x8.h"
#include <fcntl.h>
#include <unistd.h>

extern uint8_t fc;                        /* gpio/ps_protocol.c */

#define REG_MEMCFG   0x00FF8001u
#define REG_VBASE_HI 0x00FF8201u
#define REG_VBASE_MI 0x00FF8203u
#define REG_SYNC     0x00FF820Au
#define REG_PAL0     0x00FF8240u
#define REG_REZ      0x00FF8260u
#define REG_GPIP     0x00FFFA01u

/* --- RAM probe: EmuTOS's memconf (bios/memory.S, the ST MMU part), step
 * for step - the algorithm TOS 1.6 introduced, kept by TOS 2.06.
 *
 *  1. $FF8001 = $0A (2M|2M).
 *  2. One loop writes the same pattern into BOTH banks, word by word,
 *     alternately: 252 words from +8 (0, then +$FA54 each), bank 0 at
 *     $000008, bank 1 at $200008. A single word is no proof - a floating
 *     bus with no SIMM can echo one back (TOS 1.6 comment).
 *  3. Bank 1 is sized, then bank 0, each by looking for the whole pattern
 *     at a fold offset, in this order:
 *       +$40008 (STE) or +$208 (ST)  found -> 128K
 *       +$80008 (STE) or +$408 (ST)  found -> 512K
 *       +$8 (not moved)              found -> 2M, else no RAM
 *  4. $FF8001 = the sizes found (bank 0 in bits 3-2, bank 1 in 1-0:
 *     0 128K / none, 1 512K, 2 2M).
 *  5. Sanity: the last long below the total must keep a value written to
 *     it, else the total drops by 512K until one does ("some emulators do
 *     not emulate the behaviour of memory banks").
 * EmuTOS's extra ST-RAM above 4M (Magnum-style boards, read test at
 * 5M-1, 6M-1, ...) is not done: the emulator's ST-RAM model stops at 4M.
 * fc must be a supervisor function code (the GLUE ignores FC 0). */
static int pattern_at(uint32_t addr)
{
    uint16_t v = 0;
    for (uint32_t a = addr; a < addr + 0x1F8; a += 2) {
        if (ps_read_16(a) != v)
            return 0;
        v = (uint16_t)(v + 0xFA54);
    }
    return 1;
}

static uint32_t bank_size(uint32_t base)
{
    if (pattern_at(base + 0x40008) || pattern_at(base + 0x208)) return 128u << 10;
    if (pattern_at(base + 0x80008) || pattern_at(base + 0x408)) return 512u << 10;
    if (pattern_at(base + 0x008))                               return 2048u << 10;
    return 0;
}

static uint8_t bank_bits(uint32_t size);

uint8_t ss_memconf(uint32_t *bank0, uint32_t *bank1, uint32_t *total)
{
    ps_write_8(REG_MEMCFG, 0x0A);
    uint16_t v = 0;
    for (uint32_t o = 0x008; o < 0x200; o += 2) {
        ps_write_16(0x000000u + o, v);
        ps_write_16(0x200000u + o, v);
        v = (uint16_t)(v + 0xFA54);
    }
    const uint32_t b1 = bank_size(0x200000u);
    const uint32_t b0 = bank_size(0x000000u);
    const uint8_t cfg = (uint8_t)((bank_bits(b0) << 2) | bank_bits(b1));
    ps_write_8(REG_MEMCFG, cfg);

    uint32_t t = b0 + b1;
    while (t >= (512u << 10)) {
        const uint32_t a = t - 4;
        ps_write_16(a, 0xFF00);
        ps_write_16(a + 2, 0x55AA);
        if (ps_read_16(a) == 0xFF00 && ps_read_16(a + 2) == 0x55AA)
            break;
        t -= 512u << 10;
    }
    if (bank0) *bank0 = b0;
    if (bank1) *bank1 = b1;
    if (total) *total = t;
    return cfg;
}

/* $FF8001: bank 0 in bits 3-2, bank 1 in bits 1-0; 00 128K, 01 512K, 10 2M */
static uint8_t bank_bits(uint32_t size)
{
    if (size >= (2048u << 10)) return 2;
    if (size >= (512u << 10))  return 1;
    return 0;
}

void ss_palette(const uint16_t pal[4])
{
    for (int i = 0; i < 4; i++)
        ps_write_16(REG_PAL0 + 2u * (uint32_t)i, pal[i] & 0x0777);
}

int ss_bringup(struct ss_screen *ss, enum ss_mode force, int hz50)
{
    memset(ss, 0, sizeof *ss);
    fc = 0x5;                              /* supervisor data: GLUE ignores FC 0 */

    ss->memcfg = ss_memconf(&ss->bank0, &ss->bank1, NULL);
    ss->shifter = ss->bank0 != 0;

    ss->gpip7 = ss->shifter ? (ps_read_8(REG_GPIP) >> 7) & 1 : 1;
    if (force == SS_MODE_AUTO)
        ss->mode = ss->gpip7 ? SS_MODE_COLOUR : SS_MODE_MONO;
    else
        ss->mode = force;

    if (ss->mode == SS_MODE_MONO) {
        ss->width = 640; ss->height = 400; ss->planes = 1;
    } else {
        ss->width = 640; ss->height = 200; ss->planes = 2;
    }

    if (!ss->shifter) {
        /* no ST-RAM answered: the page is HDMI-only, so touch nothing
         * else on the bus and leave the chips as the reset left them */
        memset(ss->shown, 0xA5, sizeof ss->shown);
        return 0;
    }

    /* base: ST has high + mid bytes only; low byte is always 0 */
    ps_write_8(REG_VBASE_HI, (SS_SCREEN_BASE >> 16) & 0xFF);
    ps_write_8(REG_VBASE_MI, (SS_SCREEN_BASE >> 8) & 0xFF);
    ss->hz50 = hz50 ? 1 : 0;

    /* TOS convention: colour 0 = paper $777. Mono reads bit 0 of it. */
    static const uint16_t pal[4] = { 0x0777, 0x0700, 0x0070, 0x0000 };
    ss_palette(pal);
    /* sync and rez together in the vertical blank: a change mid-display
     * can leave the Shifter a word out of step (shifter_blank.h) */
    shifter_wait_blank(100);
    ps_write_8(REG_SYNC, hz50 ? 0x02 : 0x00);   /* bit 1: 1 = 50 Hz */
    ps_write_8(REG_REZ, ss->mode == SS_MODE_MONO ? 2 : 1);

    /* nothing on the board is known yet: force the first flush to write all */
    memset(ss->shown, 0xA5, sizeof ss->shown);
    return 0;
}

void ss_write_full(struct ss_screen *ss, enum ss_width w)
{
    if (!ss->shifter) {
        memcpy(ss->shown, ss->shadow, SS_SCREEN_BYTES);
        return;
    }
    uint32_t a = SS_SCREEN_BASE;
    const uint8_t *p = ss->shadow;
    const uint8_t *end = p + SS_SCREEN_BYTES;

    switch (w) {
    case SS_W8:
        for (; p < end; p++, a++)
            ps_write_8(a, *p);
        break;
    case SS_W16:
        for (; p < end; p += 2, a += 2)
            ps_write_16(a, (uint16_t)((p[0] << 8) | p[1]));
        break;
    case SS_W32:
        for (; p < end; p += 4, a += 4)
            ps_write_32(a, ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                           ((uint32_t)p[2] << 8) | p[3]);
        break;
    }
    memcpy(ss->shown, ss->shadow, SS_SCREEN_BYTES);
}

uint32_t ss_flush(struct ss_screen *ss)
{
    uint32_t sent = 0;
    if (!ss->shifter) {
        memcpy(ss->shown, ss->shadow, SS_SCREEN_BYTES);
        return 0;
    }
    for (uint32_t i = 0; i < SS_SCREEN_BYTES; i += 4) {
        if (memcmp(ss->shadow + i, ss->shown + i, 4) == 0)
            continue;
        const uint8_t *p = ss->shadow + i;
        ps_write_32(SS_SCREEN_BASE + i,
                    ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                    ((uint32_t)p[2] << 8) | p[3]);
        memcpy(ss->shown + i, p, 4);
        sent += 4;
    }
    return sent;
}

uint32_t ss_verify(const struct ss_screen *ss)
{
    uint32_t bad = 0;
    if (!ss->shifter)
        return 0;
    for (uint32_t i = 0; i < SS_SCREEN_BYTES; i += 4) {
        uint32_t v = ps_read_32(SS_SCREEN_BASE + i);
        const uint8_t *p = ss->shown + i;
        uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                         (uint8_t)(v >> 8), (uint8_t)v };
        for (int k = 0; k < 4; k++)
            bad += (b[k] != p[k]);
    }
    return bad;
}

void ss_clear(struct ss_screen *ss, int colour)
{
    ss_fill(ss, 0, 0, ss->width, ss->height, colour);
}

/* mono: 80 bytes a line, bit 7 = leftmost, 1 = ink.
 * colour: 160 bytes a line, 40 groups of (plane0 word, plane1 word). */
void ss_pixel(struct ss_screen *ss, int x, int y, int colour)
{
    if ((unsigned)x >= (unsigned)ss->width || (unsigned)y >= (unsigned)ss->height)
        return;
    if (ss->planes == 1) {
        uint8_t *b = ss->shadow + y * 80 + (x >> 3);
        uint8_t m = (uint8_t)(0x80 >> (x & 7));
        if (colour & 1) *b |= m; else *b &= (uint8_t)~m;
        return;
    }
    int group = x >> 4, bit = 15 - (x & 15);
    uint8_t *w = ss->shadow + y * 160 + group * 4;
    for (int pl = 0; pl < 2; pl++) {
        uint8_t *b = w + pl * 2 + (bit >= 8 ? 0 : 1);
        uint8_t m = (uint8_t)(1u << (bit >= 8 ? bit - 8 : bit));
        if ((colour >> pl) & 1) *b |= m; else *b &= (uint8_t)~m;
    }
}

/* One cell: 8 pixels wide, so every scanline of it is exactly one byte
 * per plane and no shifting or masking is needed.
 *   mono   byte = y * 80 + col
 *   colour byte = y * 160 + (col >> 1) * 4 + plane * 2 + (col & 1)
 * A plane's byte is all-ones, all-zeros or the glyph (or its inverse),
 * depending on whether ink and paper differ in that plane's bit. */
void ss_putc(struct ss_screen *ss, int col, int row, unsigned char c,
             int ink, int paper)
{
    if ((unsigned)col >= SS_COLS || (unsigned)row >= SS_ROWS)
        return;
    const uint8_t *glyph = ps_font8x8[c & 0x7F];
    int dup = ss->planes == 1 ? 2 : 1;          /* mono doubles each row */
    int cell_h = 8 * dup;

    for (int i = 0; i < 8; i++) {
        uint8_t g = glyph[i];
        for (int d = 0; d < dup; d++) {
            int y = row * cell_h + i * dup + d;
            for (int pl = 0; pl < ss->planes; pl++) {
                int ib = (ink >> pl) & 1, pb = (paper >> pl) & 1;
                uint8_t v = ib == pb ? (uint8_t)(ib ? 0xFF : 0x00)
                                     : (uint8_t)(ib ? g : ~g);
                if (ss->planes == 1)
                    ss->shadow[y * 80 + col] = v;
                else
                    ss->shadow[y * 160 + (col >> 1) * 4 + pl * 2 + (col & 1)] = v;
            }
        }
    }
}

void ss_puts(struct ss_screen *ss, int col, int row, const char *s,
             int ink, int paper)
{
    for (; *s && col < SS_COLS; s++, col++)
        ss_putc(ss, col, row, (unsigned char)*s, ink, paper);
}

void ss_clear_row(struct ss_screen *ss, int row, int paper)
{
    for (int col = 0; col < SS_COLS; col++)
        ss_putc(ss, col, row, ' ', paper, paper);
}

void ss_fill(struct ss_screen *ss, int x, int y, int w, int h, int colour)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            ss_pixel(ss, i, j, colour);
}

/* the page as 640x400 XRGB for the emulator's screendump writer: colour
 * rows doubled to keep the monitor's 2:1 pixels; mono as is */
void ss_export_xrgb(const struct ss_screen *ss, uint32_t *out)
{
    static const uint32_t rgb[4] = { 0xEEEEEEu, 0xCC0000u, 0x00AA00u, 0x000000u };
    const int dup = ss->planes == 1 ? 1 : 2;
    for (int yo = 0; yo < 400; yo++) {
        const int y = yo / dup;
        for (int x = 0; x < 640; x++) {
            int c;
            if (ss->planes == 1)
                c = ((ss->shadow[y * 80 + (x >> 3)] >> (7 - (x & 7))) & 1) ? 3 : 0;
            else {
                int g = x >> 4, bit = 15 - (x & 15); c = 0;
                for (int p = 0; p < 2; p++) {
                    uint16_t wd = (uint16_t)((ss->shadow[y * 160 + g * 4 + p * 2] << 8) |
                                              ss->shadow[y * 160 + g * 4 + p * 2 + 1]);
                    c |= ((wd >> bit) & 1) << p;
                }
            }
            out[(unsigned long)yo * 640 + x] = rgb[c];
        }
    }
}

void ss_goodbye(const char *line1, const char *line2)
{
    static struct ss_screen gs;           /* 64K: not on the stack */
    /* black paper, white ink, grey for the second line; mono: colour 0
     * bit 0 clear inverts the monitor, so 0 bits show black (as STL's
     * exit screen) */
    static const uint16_t pal[4] = { 0x0000, 0x0777, 0x0444, 0x0777 };
    const int n1 = line1 ? (int)strlen(line1) : 0, n2 = line2 ? (int)strlen(line2) : 0;

    ps_reset_state_machine();
    ps_pulse_reset();
    memset(&gs, 0, sizeof gs);
    ss_bringup(&gs, SS_MODE_AUTO, 1);
    if (gs.shifter) {
        ss_palette(pal);
        memset(gs.shadow, 0, sizeof gs.shadow);
        if (n1) ss_puts(&gs, (SS_COLS - n1) / 2, 11, line1, 1, 0);
        if (n2) ss_puts(&gs, (SS_COLS - n2) / 2, 13, line2, gs.mode == SS_MODE_MONO ? 1 : 2, 0);
        ss_write_full(&gs, SS_W32);
    }

    /* HDMI: the console comes back on it when the process lets go of
     * the display - cleared, the same two lines */
    int fd = open("/dev/tty1", O_WRONLY | O_NOCTTY);
    if (fd >= 0) {
        char buf[512];
        int k = snprintf(buf, sizeof buf, "\033[2J\033[H\n\n\n\n\n  %s\n\n  %s\n",
                         line1 ? line1 : "", line2 ? line2 : "");
        if (k > 0 && write(fd, buf, (size_t)k) < 0) { /* nothing to do */ }
        close(fd);
    }
}
