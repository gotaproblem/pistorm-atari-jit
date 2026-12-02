/*
 * stl_gfx.c - the logical canvas, its icons, and packing it onto the
 * real Shifter's screen (see stl.h).
 *
 * Medium (colour monitor): 640x200, 4 pens. Mono: 640x400, 1 plane; each
 * logical row is drawn twice and the desktop is the classic GEM 50 %
 * dither. Packing writes ss->shadow; ss_flush() then sends only the
 * longwords that differ from what the board already shows, so a menu
 * opening or the pointer moving costs a few hundred bytes on the bus.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include <zlib.h>
#include "stl.h"
#include "psfont8x8.h"

uint8_t g_px[AW * AH];

static int mono;

/* medium: logical colour -> pen. Pens: 0 face grey, 1 black, 2 accent
 * blue, 3 white. TOS keeps pen 0 as the border colour, which is why the
 * face grey is pen 0: the border then matches the taskbar. */
static const uint8_t pen_med[C_NCOL] = {
    [C_FACE] = 0, [C_TEXT] = 1, [C_ACCENT] = 2, [C_WHITE] = 3,
    [C_DESK] = 2, [C_DIM] = 2,
};
/* mono: 0 white, 1 black, 2 = 50 % dither */
static const uint8_t pen_mono[C_NCOL] = {
    [C_FACE] = 0, [C_TEXT] = 1, [C_ACCENT] = 1, [C_WHITE] = 0,
    [C_DESK] = 2, [C_DIM] = 1,
};

/* Fluent-ish on 3 bits a gun: #DBDBDB face, black, #006DB6 accent, white */
static const uint16_t st_pal[4]  = { 0x0666, 0x0000, 0x0035, 0x0777 };
static const uint32_t rgb_pal[4] = { 0xDBDBDB, 0x000000, 0x006DB6, 0xFFFFFF };

void g_set_mode(int m) { mono = m; }

/* the palette index a logical colour ends up as on the screen, as
 * setup_hdmi.c's sh_present reads it (mono: ink 3, paper 0) */
int g_pen(int c)
{
    if (mono)
        return pen_mono[c] == 1 ? 3 : 0;
    return pen_med[c];
}
int  g_mono(void)      { return mono; }

void g_palette_st(uint16_t pal[4])
{
    if (mono) {                             /* bit 0 of pen 0 = paper white */
        pal[0] = 0x0777; pal[1] = pal[2] = pal[3] = 0x0000;
        return;
    }
    memcpy(pal, st_pal, sizeof st_pal);
}

void g_palette_rgb(uint32_t rgb[4])
{
    if (mono) {
        rgb[0] = 0xFFFFFF; rgb[1] = rgb[2] = rgb[3] = 0x000000;
        return;
    }
    memcpy(rgb, rgb_pal, sizeof rgb_pal);
}

/* ---- drawing ------------------------------------------------------- */

void g_fill(int x, int y, int w, int h, int c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > AW) w = AW - x;
    if (y + h > AH) h = AH - y;
    if (w <= 0 || h <= 0)
        return;
    for (int j = y; j < y + h; j++)
        memset(g_px + j * AW + x, c, (size_t)w);
}

void g_clear(int c)                      { g_fill(0, 0, AW, AH, c); }
void g_hline(int x, int y, int w, int c) { g_fill(x, y, w, 1, c); }
/* Medium pixels are twice as tall as wide, so a vertical line is 2 px
 * wide to weigh the same as a 1 px horizontal one. */
void g_vline(int x, int y, int h, int c) { g_fill(x, y, 2, h, c); }

void g_frame(int x, int y, int w, int h, int c)
{
    g_hline(x, y, w, c);
    g_hline(x, y + h - 1, w, c);
    g_vline(x, y, h, c);
    g_vline(x + w - 2, y, h, c);
}

void g_textn(int x, int y, const char *s, int max_chars, int c)
{
    for (int n = 0; *s && n < max_chars; s++, n++, x += 8) {
        const uint8_t *gl = ps_font8x8[(unsigned char)*s & 0x7F];
        for (int r = 0; r < 8; r++) {
            int yy = y + r;
            if ((unsigned)yy >= AH)
                continue;
            for (int b = 0; b < 8; b++)
                if ((gl[r] << b) & 0x80) {
                    int xx = x + b;
                    if ((unsigned)xx < AW)
                        g_px[yy * AW + xx] = (uint8_t)c;
                }
        }
    }
}

void g_text(int x, int y, const char *s, int c) { g_textn(x, y, s, 1 << 20, c); }
int  g_text_w(const char *s)                    { return 8 * (int)strlen(s); }

/* ---- icons: 32x16 logical (32x32 on a mono screen, square there;
 * on medium the 2:1 pixels make them look 32x32 too) ---------------- */

/* the one-piece ST case seen from the front-top: a wedge keyboard with
 * the function keys along its top edge */
static void icon_wedge(int x, int y, int body, int keys, int fkeys)
{
    g_fill(x + 2, y + 4, 28, 11, body);           /* the case                 */
    g_frame(x + 2, y + 4, 28, 11, C_TEXT);
    for (int k = 0; k < 5; k++)                   /* the function keys        */
        g_fill(x + 5 + k * 4, y + 6, 3, 1, fkeys);
    for (int r = 0; r < 3; r++)                   /* the key rows             */
        for (int k = 0; k < 6; k++)
            g_fill(x + 5 + k * 3 + (r & 1), y + 8 + r * 2, 2, 1, keys);
    g_fill(x + 8, y + 13, 10, 1, keys);           /* space bar                */
    g_fill(x + 24, y + 8, 4, 5, keys);            /* keypad                   */
}

void g_icon(int x, int y, int kind)
{
    switch (kind) {
    case K_ST:                                    /* 520/1040 ST: grey wedge   */
        icon_wedge(x, y, C_FACE, C_TEXT, C_TEXT);
        break;
    case K_STE:                                   /* STE: the wedge, its        */
        icon_wedge(x, y, C_WHITE, C_ACCENT, C_ACCENT);  /* keys coloured, and */
        g_fill(x + 2, y + 1, 28, 2, C_TEXT);      /* a dark stripe on top        */
        break;
    case K_MEGAST:                                /* Mega ST: a box on a slim   */
        g_fill(x + 4, y + 0, 24, 7, C_FACE);      /* keyboard                   */
        g_frame(x + 4, y + 0, 24, 7, C_TEXT);
        g_fill(x + 18, y + 3, 7, 1, C_TEXT);      /* floppy slot                */
        g_fill(x + 7, y + 3, 2, 1, C_ACCENT);     /* power light                */
        g_fill(x + 1, y + 10, 30, 6, C_FACE);
        g_frame(x + 1, y + 10, 30, 6, C_TEXT);
        for (int k = 0; k < 8; k++)
            g_fill(x + 4 + k * 3, y + 12, 2, 1, C_TEXT);
        g_fill(x + 8, y + 14, 12, 1, C_TEXT);
        break;
    case K_FALCON:                                /* Falcon030: the dark wedge  */
        icon_wedge(x, y, C_TEXT, C_FACE, C_ACCENT);
        g_fill(x + 22, y + 5, 6, 1, C_ACCENT);    /* the badge                  */
        break;
    case K_TT:                                    /* TT030: the tall case on   */
        g_fill(x + 3, y + 0, 26, 9, C_FACE);      /* its keyboard, the vents  */
        g_frame(x + 3, y + 0, 26, 9, C_TEXT);     /* down its side            */
        for (int v = 0; v < 3; v++)
            g_fill(x + 6, y + 2 + v * 2, 8, 1, C_TEXT);
        g_fill(x + 18, y + 3, 8, 1, C_TEXT);      /* floppy slot              */
        g_fill(x + 23, y + 6, 3, 1, C_ACCENT);    /* power light              */
        g_fill(x + 1, y + 11, 30, 5, C_FACE);
        g_frame(x + 1, y + 11, 30, 5, C_TEXT);
        for (int k = 0; k < 8; k++)
            g_fill(x + 4 + k * 3, y + 13, 2, 1, C_TEXT);
        break;
    case K_REAL:                                  /* the real machine (metal):  */
    default:                                      /* a 68000, pins and all      */
        for (int p = 0; p < 8; p++) {
            g_fill(x + 4 + p * 3, y + 1, 2, 3, C_WHITE);
            g_frame(x + 4 + p * 3, y + 1, 2, 3, C_TEXT);
            g_fill(x + 4 + p * 3, y + 12, 2, 3, C_WHITE);
            g_frame(x + 4 + p * 3, y + 12, 2, 3, C_TEXT);
        }
        g_fill(x + 3, y + 3, 26, 10, C_TEXT);     /* the chip                   */
        g_fill(x + 3, y + 7, 2, 2, C_FACE);       /* its notch                  */
        g_fill(x + 9, y + 6, 14, 1, C_FACE);      /* "MC68000"                  */
        g_fill(x + 9, y + 9, 9, 1, C_FACE);
        g_fill(x + 25, y + 5, 2, 2, C_ACCENT);    /* pin 1                      */
        break;
    }
}

/* ---- packing onto the Shifter ------------------------------------- */

static uint8_t base[SS_SCREEN_BYTES];    /* the packed canvas, no pointer */

static const uint8_t *raw_screen;
static const uint32_t *live_rgb;

void g_live_rgb(const uint32_t *rgb) { live_rgb = rgb; }

void g_raw(const uint8_t *screen) { raw_screen = screen; }
int  g_raw_active(void) { return raw_screen != NULL; }

void g_pack(struct ss_screen *ss)
{
    (void)ss;
    if (raw_screen) {
        memcpy(base, raw_screen, SS_SCREEN_BYTES);
        return;
    }
    if (mono) {
        for (int yy = 0; yy < 400; yy++) {
            const uint8_t *src = g_px + (yy >> 1) * AW;
            uint8_t *dst = base + yy * 80;
            for (int bx = 0; bx < 80; bx++) {
                uint8_t v = 0;
                for (int b = 0; b < 8; b++) {
                    int x = bx * 8 + b;
                    int p = pen_mono[src[x]];
                    int ink = p == 2 ? ((x ^ yy) & 1) : p;
                    v = (uint8_t)((v << 1) | ink);
                }
                dst[bx] = v;
            }
        }
        return;
    }
    for (int y = 0; y < AH; y++) {
        const uint8_t *src = g_px + y * AW;
        uint8_t *dst = base + y * 160;
        for (int g = 0; g < 40; g++) {
            uint16_t p0 = 0, p1 = 0;
            for (int b = 0; b < 16; b++) {
                int pen = pen_med[src[g * 16 + b]];
                p0 = (uint16_t)((p0 << 1) | (pen & 1));
                p1 = (uint16_t)((p1 << 1) | ((pen >> 1) & 1));
            }
            dst[g * 4 + 0] = (uint8_t)(p0 >> 8);
            dst[g * 4 + 1] = (uint8_t)p0;
            dst[g * 4 + 2] = (uint8_t)(p1 >> 8);
            dst[g * 4 + 3] = (uint8_t)p1;
        }
    }
}

/* The pointer, drawn in PHYSICAL pixels after packing so it keeps its
 * shape on both monitors. '#' = black, 'o' = white. */
static const char *const ptr_mono[] = {
    "#.........", "##........", "#o#.......", "#oo#......", "#ooo#.....",
    "#oooo#....", "#ooooo#...", "#oooooo#..", "#ooooooo#.", "#oooo####.",
    "#o#oo#....", "##.#oo#...", "#...#oo#..", "....#oo#..", ".....##...",
};
static const char *const ptr_med[] = {
    "#.........", "#o#.......", "#ooo#.....", "#ooooo#...", "#ooooooo#.",
    "#o#oo#....", "#...#oo#..", ".....##...",
};

static void phys_pixel(struct ss_screen *ss, int x, int y, int black)
{
    if (mono) {
        if ((unsigned)x >= 640 || (unsigned)y >= 400) return;
        uint8_t *b = ss->shadow + y * 80 + (x >> 3);
        uint8_t m = (uint8_t)(0x80 >> (x & 7));
        if (black) *b |= m; else *b &= (uint8_t)~m;
    } else {
        if ((unsigned)x >= 640 || (unsigned)y >= 200) return;
        int pen = black ? pen_med[C_TEXT] : pen_med[C_WHITE];
        int g = x >> 4, bit = 15 - (x & 15);
        uint8_t *w = ss->shadow + y * 160 + g * 4;
        for (int pl = 0; pl < 2; pl++) {
            uint8_t *b = w + pl * 2 + (bit >= 8 ? 0 : 1);
            uint8_t m = (uint8_t)(1u << (bit >= 8 ? bit - 8 : bit));
            if ((pen >> pl) & 1) *b |= m; else *b &= (uint8_t)~m;
        }
    }
}

void g_compose(struct ss_screen *ss, int mx, int my, int show_ptr)
{
    memcpy(ss->shadow, base, SS_SCREEN_BYTES);
    if (!show_ptr || raw_screen)
        return;
    const char *const *p = mono ? ptr_mono : ptr_med;
    int rows = mono ? (int)(sizeof ptr_mono / sizeof *ptr_mono)
                    : (int)(sizeof ptr_med / sizeof *ptr_med);
    for (int r = 0; r < rows; r++)
        for (int c = 0; p[r][c]; c++)
            if (p[r][c] != '.')
                phys_pixel(ss, mx + c, my + r, p[r][c] == '#');
}

/* the screen as it is on the monitor, 640x400 (medium rows doubled) */
/* a PNG chunk: length, type, data, CRC */
static void png_chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n)
{
    uint8_t b[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
    fwrite(b, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (n)
        fwrite(d, 1, n, f);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, (const Bytef *)type, 4);
    if (n)
        crc = crc32(crc, d, n);
    uint8_t c[4] = { (uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc };
    fwrite(c, 1, 4, f);
}

/* the screen as the ST monitor shows it, 640x400: a .png (4-colour
 * palette, zlib) or, for any other name, a .ppm */
int g_screenshot(const struct ss_screen *ss, const char *path)
{
    uint32_t rgb[4];
    g_palette_rgb(rgb);
    if (live_rgb && !mono)
        memcpy(rgb, live_rgb, sizeof rgb);
    static uint8_t idx[400][641];                    /* filter byte + pixels */
    for (int yo = 0; yo < 400; yo++) {
        idx[yo][0] = 0;
        for (int x = 0; x < 640; x++) {
            int c;
            if (mono) {
                c = (ss->shadow[yo * 80 + (x >> 3)] >> (7 - (x & 7))) & 1;
            } else {
                int y = yo >> 1, g = x >> 4, bit = 15 - (x & 15);
                c = 0;
                for (int pl = 0; pl < 2; pl++) {
                    uint16_t wd = (uint16_t)((ss->shadow[y * 160 + g * 4 + pl * 2] << 8) |
                                              ss->shadow[y * 160 + g * 4 + pl * 2 + 1]);
                    c |= ((wd >> bit) & 1) << pl;
                }
            }
            idx[yo][1 + x] = (uint8_t)c;
        }
    }
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t pl = strlen(path);
    if (pl > 4 && !strcasecmp(path + pl - 4, ".png")) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
        fwrite(sig, 1, 8, f);
        uint8_t ihdr[13] = { 0, 0, 640 >> 8, 640 & 255, 0, 0, 400 >> 8, 400 & 255,
                             8, 3, 0, 0, 0 };            /* 8-bit, palette */
        png_chunk(f, "IHDR", ihdr, 13);
        uint8_t plte[12];
        for (int i = 0; i < 4; i++) {
            plte[i * 3] = (uint8_t)(rgb[i] >> 16);
            plte[i * 3 + 1] = (uint8_t)(rgb[i] >> 8);
            plte[i * 3 + 2] = (uint8_t)rgb[i];
        }
        png_chunk(f, "PLTE", plte, 12);
        uLongf zn = compressBound(sizeof idx);
        uint8_t *z = malloc(zn);
        if (!z || compress2(z, &zn, &idx[0][0], sizeof idx, 9) != Z_OK) {
            free(z);
            fclose(f);
            remove(path);
            return -1;
        }
        png_chunk(f, "IDAT", z, (uint32_t)zn);
        free(z);
        png_chunk(f, "IEND", NULL, 0);
        return fclose(f);
    }
    fprintf(f, "P6\n640 400\n255\n");
    for (int yo = 0; yo < 400; yo++)
        for (int x = 0; x < 640; x++) {
            uint32_t c = rgb[idx[yo][1 + x]];
            uint8_t px[3] = { (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c };
            fwrite(px, 1, 3, f);
        }
    return fclose(f);
}
