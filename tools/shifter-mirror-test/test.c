/*
 * tools/shifter-mirror-test/test.c - host test for the exact HDMI mirror
 * (platforms/atari/video/shifter_mirror.c). No Pi, no ST: a simulated
 * 50 Hz beam drives the module through the same calls the emulator makes
 * (register writes after the bus write, screen RAM writes, VBL sightings,
 * video counter reads) on a fake clock, and the rebuilt frames are checked
 * pixel by pixel against what a Shifter would have shown.
 *
 *   make -C tools/shifter-mirror-test && tools/shifter-mirror-test/shm-test
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "platforms/atari/video/shifter_mirror.h"

/* ---- what the module links against ---------------------------------- */
static uint64_t fake_t;
uint64_t shm_ticks_host(void) { return fake_t; }
volatile uint16_t st_palette[16];
static uint8_t *mem;
uint32_t pistorm_stram_top(void) { return 0x400000u; }
/* the screen in the stram_direct window (frames 50-55): writes unlogged */
static int g_unhooked;
int pistorm_stram_unhooked(uint32_t a, uint32_t len) { (void)a; (void)len; return g_unhooked; }

/* ---- the simulated machine ------------------------------------------ */
/* SHM_TEST_PPM: the ST's crystal off nominal; SHM_TEST_LAG: worst VBL
 * sighting lag in us (one sighting in 8 gets up to that) */
static double NS_PER_CYC = 1e9 / 8021247.0;
static double LAG_US = 40;
#define LINE 512
#define FRAME (313 * 512)
static double P;
static const uint32_t BASE = 0x078000u;
static double T0 = 1e9;                   /* origin of frame 0 */
static int VBL_OFS_CYC = 64;              /* the VBL comes 64 cycles after origin */
static int frame_k;
static int bytes_of_line[313];
static int g_lc = 512, g_de0 = 63;          /* line cycles, first display line (60 Hz: 508, 34) */            /* truth for the counter model */
static uint32_t real_base = 0x078000u;    /* what the GLUE reloaded for frame_k */

static double origin(int k) { return T0 + k * P; }
static void at(int k, int L, double c) { fake_t = (uint64_t)llround(origin(k) + (L * LINE + c) * NS_PER_CYC); }

/* the real counter at fake_t (only for the frame being run) */
int pistorm_shm_read_counter(uint32_t *cnt, uint64_t *t)
{
    double cyc = ((double)fake_t - origin(frame_k)) / NS_PER_CYC;
    int L = (int)(cyc / g_lc);
    double c = cyc - L * g_lc;
    uint32_t a = real_base;
    const int c0 = g_lc == 508 ? 52 : 56;
    for (int i = g_de0; i < L && i < g_de0 + 200; i++)
        a += (uint32_t)bytes_of_line[i];
    if (L >= g_de0 && L < g_de0 + 200 && c >= c0) {
        int b = (int)((c - c0) / 2.0) & ~1;
        if (b > bytes_of_line[L]) b = bytes_of_line[L];
        a += (uint32_t)b;
    }
    *cnt = a;
    *t = fake_t;
    return 1;
}

static uint8_t glue_sync = 0x02;          /* what the GLUE reads back */
int pistorm_shm_read_sync(uint8_t *v) { *v = (uint8_t)(0xFCu | glue_sync); return 1; }

static void io8(uint32_t a, uint8_t v)  { shm_io_write(a, v, 1); }
static void io16(uint32_t a, uint16_t v) { shm_io_write(a, v, 2); }

static void wram16(uint32_t a, uint16_t v)
{
    uint16_t old = (uint16_t)((mem[a] << 8) | mem[a + 1]);
    if (shm_ram_hit(a))
        shm_log_ram(a, 2, old, v);
    mem[a] = (uint8_t)(v >> 8);
    mem[a + 1] = (uint8_t)v;
}

/* screen: plane 0 of 16-pixel group g on display line y is all ones when
 * (g + y) is even - colour 1 stripes on colour 0 */
static void fill_screen(void)
{
    for (int y = 0; y < 260; y++)
        for (int g = 0; g < 30; g++) {
            uint32_t a = BASE + (uint32_t)y * 160u + (uint32_t)g * 8u;
            uint16_t p0 = ((g + y) & 1) ? 0x0000 : 0xFFFF;
            mem[a] = (uint8_t)(p0 >> 8); mem[a + 1] = (uint8_t)p0;
            memset(mem + a + 2, 0, 6);
        }
}

/* ---- checks ----------------------------------------------------------- */
static uint32_t out[540 * 1024];      /* room for the mono canvas */
static int fails, checks;

static uint32_t px(int row, double cyc)   /* canvas pixel at a low-res cycle */
{
    int hx = (int)(2 * (cyc - 8));
    return out[row * 1024 + hx] & 0xFFFFFFu;
}

#define WHITE 0xFFFFFFu
#define BLACK 0x000000u
#define BLUE  0x000024u   /* $001 on an ST: 3-bit 1 -> 0x24 */
#define RED   0xFF0000u

static void expect(const char *what, uint32_t got, uint32_t want)
{
    checks++;
    if (got != want) {
        fails++;
        printf("  FAIL %s: got %06X want %06X\n", what, got, want);
    }
}

/* display line y, display pixel p: canvas row/cycle at a normal 50 Hz frame */
static uint32_t dpx(int y, int p) { return px(63 + y - 34, 56 + p); }

/* A 60 Hz SCREEN (Wrath of the Demon on a 60 Hz ST, 15 Nov 2026: the ST
 * monitor showed the raster splits, the HDMI mirror did not). The GLUE
 * runs 263 lines of 508 cycles, the display is lines 34-233, the VBL is
 * sighted once a frame. SHM_TEST_60=1 runs only this; SHM_TEST_60_CAL=0
 * leaves out the CPU's video counter reads. */
static int run60(void)
{
    g_lc = 508; g_de0 = 34;
    P = 263.0 * 508.0 * NS_PER_CYC;
    const int cal = !getenv("SHM_TEST_60_CAL") || atoi(getenv("SHM_TEST_60_CAL"));
    uint32_t w, h, sw, sh;
    fake_t = (uint64_t)(T0 - P);
    io8(0xFF8201, (uint8_t)(BASE >> 16));
    io8(0xFF8203, (uint8_t)(BASE >> 8));
    /* SHM_TEST_SYNC_UNKNOWN=1: a 60 Hz TOS never writes SYNC - the
     * mirror must read the GLUE (60 Hz out of reset) */
    glue_sync = 0x00;
    if (!(getenv("SHM_TEST_SYNC_UNKNOWN") && atoi(getenv("SHM_TEST_SYNC_UNKNOWN"))))
        io8(0xFF820A, 0x00);
    io8(0xFF8260, 0x00);
    io16(0xFF8240, 0x001);
    io16(0xFF8242, 0x777);
    unsigned seed = 2718281;
    int locked = 0, good = 0, drawn = 0, first_red = -1;
    for (frame_k = 0; frame_k < 200; frame_k++) {
        const int k = frame_k;
        fake_t = (uint64_t)(origin(k) + VBL_OFS_CYC * NS_PER_CYC);
        if (k == 0) shm_vbl_sighting();
        fake_t = (uint64_t)(origin(k) + (VBL_OFS_CYC + 200) * NS_PER_CYC);
        shm_cpu_vbl_taken();
        /* colour 1 red from display line 100 (frame line 134), cycle 200:
         * pixel 5 of line 134 is drawn before that, line 135 is a colour-0
         * stripe, so the first red at pixel 5 is frame line 136 */
        fake_t = (uint64_t)(origin(k) + (134.0 * 508 + 200) * NS_PER_CYC);
        io16(0xFF8242, 0x700);
        if (cal) {
            seed = seed * 1103515245u + 12345u;
            fake_t = (uint64_t)(origin(k) + (110.0 * 508 + 200 + (seed >> 16) % 100u) * NS_PER_CYC);
            shm_cal_poll();
        }
        fake_t = (uint64_t)(origin(k) + (250.0 * 508) * NS_PER_CYC);
        io16(0xFF8242, 0x777);
        shm_cal_poll();                    /* the governor's check (reads SYNC if unknown) */
        seed = seed * 1103515245u + 12345u;
        fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC + (double)((seed >> 16) % 40000u));
        shm_vbl_sighting();
        fake_t += 20000u + (uint64_t)((seed >> 4) % 500000u);
        const int r = shm_render(out, 1024, &w, &h, &sw, &sh);
        if (shm_locked_hz() == 60) locked++;
        if (r != 1 || k < 100) continue;
        drawn++;
        /* canvas row of frame line L is L - top60 (5); look for the first
         * red row in the stripes' colour-1 column */
        int fr = -1;
        for (int rr = 0; rr < 276 && fr < 0; rr++)
            if ((out[rr * 1024 + (int)(2 * (52 + 5 - 8))] & 0xFFFFFFu) == RED) fr = rr;
        if (fr + 5 == 136) good++;   /* line 134's pixel 5 is before cycle 200; 135 is a colour-0 stripe */
        first_red = fr;
    }
    printf("60 Hz screen%s: locked at 60 in %d of 200 frames; split on its line in %d of %d drawn "
           "(last: first red row %d = frame line %d, want 136)\n",
           cal ? "" : " (no counter reads)", locked, good, drawn, first_red, first_red + 5);
    expect("60 Hz screen locked", locked >= 150, 1);
    expect("60 Hz palette split on its line", good >= 90, 1);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}

int main(void)
{
    if (getenv("SHM_TEST_PPM"))
        NS_PER_CYC = 1e9 / (8021247.0 * (1.0 + atof(getenv("SHM_TEST_PPM")) * 1e-6));
    if (getenv("SHM_TEST_LAG"))
        LAG_US = atof(getenv("SHM_TEST_LAG"));
    P = FRAME * NS_PER_CYC;
    mem = calloc(1, 0x400000);
    fill_screen();
    for (int i = 0; i < 313; i++)
        bytes_of_line[i] = 160;
    st_palette[0] = 0x001;
    st_palette[1] = 0x777;
    setenv("PISTORM_SHM_DEBUG", "0", 0);
    setenv("PISTORM_SHM_ROWS", "276", 0);   /* the checks use the full frame */
    setenv("PISTORM_SHM_X0", "8", 0);       /* ... and Hatari's 416-wide window */
    setenv("PISTORM_SHM_W", "416", 0);
    setenv("PISTORM_SHM_PAR", "1/1", 0);
    const int ste = getenv("SHM_TEST_STE") && atoi(getenv("SHM_TEST_STE"));
    if (shm_init(mem, ste) != 0) {
        printf("init failed\n");
        return 1;
    }
    if (getenv("SHM_TEST_60") && atoi(getenv("SHM_TEST_60")))
        return run60();
    /* base and palette as the guest would set them */
    fake_t = (uint64_t)(T0 - P);
    io8(0xFF8201, (uint8_t)(BASE >> 16));
    io8(0xFF8203, (uint8_t)(BASE >> 8));
    io8(0xFF820A, 0x02);
    io8(0xFF8260, 0x00);
    io16(0xFF8240, 0x001);
    io16(0xFF8242, 0x777);

    /* before any VBL is seen: a plain frame from the registers, borders in
     * colour 0 (the boot screen) */
    {
        uint32_t w0, h0, sw0, sh0;
        fake_t = (uint64_t)(T0 - P / 2);
        int r = shm_render(out, 1024, &w0, &h0, &sw0, &sh0);
        printf("before the lock: render %d (%ux%u)\n", r, w0, h0);
        expect("pre-lock frame drawn", (uint32_t)r, 1);
        expect("pre-lock top border colour 0", px(5, 100), BLUE);
        expect("pre-lock line 0 px 5 colour 1", dpx(0, 5), WHITE);
        memset(out, 0, sizeof out);
    }

    unsigned seed = 314187;
    uint32_t w, h, sw, sh;
    int nframes = getenv("SHM_TEST_FRAMES") ? atoi(getenv("SHM_TEST_FRAMES")) : 70;
    for (frame_k = 0; frame_k < nframes; frame_k++) {
        const int k = frame_k;
        if (k == 0) {
            fake_t = (uint64_t)(origin(0) + VBL_OFS_CYC * NS_PER_CYC);
            shm_vbl_sighting();
        }
        at(k, 0, VBL_OFS_CYC + 200);
        if (k == 50) g_unhooked = 1;
        if (k == 56) g_unhooked = 0;
        shm_cpu_vbl_taken();
        for (int i = 0; i < 313; i++)
            bytes_of_line[i] = 160;

        /* scenario per frame */
        if (k == 41) {                         /* raster split mid-line */
            at(k, 63 + 100, 200); io16(0xFF8242, 0x700);
            at(k, 300, 0);        io16(0xFF8242, 0x777);
        }
        if (k == 42) {                         /* race the beam */
            at(k, 63 + 10, 0);   wram16(BASE + 60 * 160, 0x0000);   /* before line 60's fetch */
            at(k, 63 + 150, 300); wram16(BASE + 50 * 160, 0x0000);  /* after line 50's fetch */
        }
        if (k == 44) {                         /* top border off */
            at(k, 33, 492); io8(0xFF820A, 0x00);
            at(k, 34, 32);  io8(0xFF820A, 0x02);
        }
        if (k == 45) {                         /* right border off on display line 100 */
            at(k, 63 + 100, 376); io8(0xFF820A, 0x00);
            at(k, 63 + 100, 392); io8(0xFF820A, 0x02);
            bytes_of_line[63 + 100] = 204;
        }
        if (k == 46) {                         /* left border off on display line 120 */
            at(k, 63 + 119, 508); io8(0xFF8260, 0x02);
            at(k, 63 + 120, 8);   io8(0xFF8260, 0x00);
            bytes_of_line[63 + 120] = 186;
        }
        if (k == 48) {                         /* palette edge, to the cycle */
            at(k, 63 + 100, 220); io16(0xFF8242, 0x700);
            at(k, 300, 0);        io16(0xFF8242, 0x777);
        }
        if (k == 50) {                         /* unlogged writes into the screen on show */
            /* Frontier at JIT speed: draws its next frame into the buffer
             * being shown, through the stram_direct window (no log). The
             * frame must be the screen as it was at its VBL. */
            at(k, 63 + 10, 0);    mem[BASE + 80 * 160] = 0; mem[BASE + 80 * 160 + 1] = 0;
            at(k, 63 + 150, 300); mem[BASE + 70 * 160] = 0; mem[BASE + 70 * 160 + 1] = 0;
        }
        if (k == 53) {                         /* double buffering at JIT speed */
            /* BASE named at line 300 (finished); the counter reloads it at
             * line 310; at line 311 the program names its other buffer and
             * at 312 starts drawing on BASE again - all before the next VBL
             * is taken. Frame 54 is BASE as it was when the other buffer
             * was named. */
            at(k, 300, 0);   io8(0xFF8201, (uint8_t)(BASE >> 16)); io8(0xFF8203, (uint8_t)(BASE >> 8));
            at(k, 311, 100); io8(0xFF8201, 0x05); io8(0xFF8203, 0x00);
            at(k, 312, 0);   mem[BASE + 90 * 160] = 0; mem[BASE + 90 * 160 + 1] = 0;
        }
        if (k == 54) {                         /* BASE named again, shown in 55 */
            at(k, 300, 0);   io8(0xFF8201, (uint8_t)(BASE >> 16)); io8(0xFF8203, (uint8_t)(BASE >> 8));
        }
        if (k == 47) {                         /* bottom border off */
            at(k, 262, 492); io8(0xFF820A, 0x00);
            at(k, 263, 32);  io8(0xFF820A, 0x02);
        }

        /* the CPU's counter read, mid-display */
        seed = seed * 1103515245u + 12345u;
        at(k, 140, 200 + (double)((seed >> 16) % 1000u) / 100.0);   /* any phase */
        shm_cal_poll();

        /* the next VBL ends it, seen 0-40 us late (now and then much later) */
        seed = seed * 1103515245u + 12345u;
        double lag = (k < 2) ? 0 : (double)((seed >> 16) % 40000u);
        if (k >= 2 && ((seed >> 8) & 7) == 0)
            lag = (double)((seed >> 12) % 1000u) * LAG_US;
        fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC + lag);
        shm_vbl_sighting();
        /* the render loop wakes some time after */
        fake_t += 20000u + (uint64_t)((seed >> 4) % 500000u);
        int r = shm_render(out, 1024, &w, &h, &sw, &sh);
        if (k < 40)
            continue;
        if (r != 1) {
            printf("frame %d: render returned %d\n", k, r);
            fails++;
            continue;
        }
        if (k == 40) {
            printf("frame 40: plain screen (%ux%u shape %ux%u)\n", w, h, sw, sh);
            expect("size", w * 1000 + h, 832 * 1000 + 276);
            expect("line 0 px 5 colour 1", dpx(0, 5), WHITE);
            expect("line 0 px 20 colour 0", dpx(0, 20), BLUE);
            expect("line 1 px 5 colour 0", dpx(1, 5), BLUE);
            expect("top border", px(5, 100), BLUE);
            expect("left border", dpx(10, -20), BLUE);
            expect("bottom border", px(63 + 210 - 34, 100), BLUE);
            expect("above vblank-off: row 0 is line 34, visible", px(0, 100), BLUE);
        }
        if (k == 41) {
            printf("frame 41: palette split at line 100 cycle 200\n");
            expect("line 99 px 128 white", dpx(99, 128 + 0), (99 + 8) & 1 ? BLUE : WHITE);
            expect("line 100 px 96 still white", dpx(100, 96), WHITE);    /* cycle 152 */
            expect("line 100 px 128 red", dpx(100, 128), RED);           /* cycle 184 */
            expect("line 101 px 16 red", dpx(101, 16), RED);

        }
        if (k == 42) {
            printf("frame 42: screen writes before/after the fetch\n");
            expect("line 60 written before fetch: colour 0", dpx(60, 5), BLUE);
            expect("line 50 written after fetch: still 1", dpx(50, 5), WHITE);
        }
        if (k == 43) {
            printf("frame 43: the late write shows a frame later\n");
            expect("line 50 now colour 0", dpx(50, 5), BLUE);
            /* put it back for the later frames */
            at(k + 1, 0, 0);
            mem[BASE + 50 * 160] = 0xFF; mem[BASE + 50 * 160 + 1] = 0xFF;
            mem[BASE + 60 * 160] = 0xFF; mem[BASE + 60 * 160 + 1] = 0xFF;
        }
        if (k == 44) {
            printf("frame 44: top border removed\n");
            expect("row 0 = screen line 0 px 5", px(0, 56 + 5), WHITE);
            expect("row 1 = screen line 1 px 5", px(1, 56 + 5), BLUE);
        }
        if (k == 45) {
            printf("frame 45: right border removed on line 100\n");
            /* bytes 160.. of line 100 are line 101's first groups in memory:
             * group 0 (odd) colour 0, group 1 (even) colour 1 */
            expect("line 100 right border, cycle 380 (next line's group 0)", px(63 + 100 - 34, 380), BLUE);
            expect("line 100 right border, cycle 400 (next line's group 1)", px(63 + 100 - 34, 400), WHITE);
            expect("line 99 right border is border", px(63 + 99 - 34, 400), BLUE);
            /* line 101 now starts 44 bytes on: group 5.5 - plane 0 word is the
             * group-5 plane-2 word = 0, plane 1 = group 5 plane 3 = 0,
             * plane 2 = group 6 plane 0 = (6+101) odd -> 0 ... colour 0 */
            expect("line 101 shifted by 44 bytes", dpx(101, 5), BLUE);
        }
        if (k == 46) {
            printf("frame 46: left border removed on line 120\n");
            /* left-off line shows pixels from cycle 0: pixel 0 at cycle 0 is
             * the first group of line 120 = colour 1 */
            expect("line 120 starts in the left border", px(63 + 120 - 34, 10), WHITE);
            expect("line 119 border there", px(63 + 119 - 34, 10), BLUE);
        }
        if (k == 48) {
            printf("frame 48: a write at cycle 220 colours from cycle 192\n");
            expect("line 100 cycle 191 white", px(63 + 100 - 34, 191), WHITE);
            expect("line 100 cycle 192 red", px(63 + 100 - 34, 192), RED);
        }
        if (k == 50) {
            printf("frame 50: unlogged writes into the screen on show (stram_direct)\n");
            expect("line 70, written after its fetch: still 1", dpx(70, 5), WHITE);
            expect("line 80, written before its fetch: 1 (a frame late)", dpx(80, 5), WHITE);
        }
        if (k == 51) {
            printf("frame 51: the unlogged writes show a frame later\n");
            expect("line 70 now colour 0", dpx(70, 5), BLUE);
            expect("line 80 now colour 0", dpx(80, 5), BLUE);
            at(k + 1, 0, 0);
            mem[BASE + 70 * 160] = 0xFF; mem[BASE + 70 * 160 + 1] = 0xFF;
            mem[BASE + 80 * 160] = 0xFF; mem[BASE + 80 * 160 + 1] = 0xFF;
        }
        if (k == 54) {
            printf("frame 54: other buffer named and BASE drawn on, after its reload\n");
            expect("line 90 as when the other buffer was named: 1", dpx(90, 5), WHITE);
        }
        if (k == 55) {
            printf("frame 55: BASE again, the write shows\n");
            expect("line 90 now colour 0", dpx(90, 5), BLUE);
            at(k + 1, 0, 0);
            mem[BASE + 90 * 160] = 0xFF; mem[BASE + 90 * 160 + 1] = 0xFF;
        }
        if (k == 47) {
            printf("frame 47: bottom border removed\n");
            expect("line 210 shown (was border)", px(63 + 210 - 34, 56 + 5), ((210) & 1) ? BLUE : WHITE);
        }
    }
    /* Extra VBL sightings: a level-4 line held while the CPU is slow to
     * take it, pre-empted and re-latched, is sighted again 2-14 ms into
     * the frame (GEMBench, 3 Nov 2026: up to 28 short gaps a second on a
     * 50 Hz screen, and the lock moved to 60 Hz). The frame rate must
     * stay with the GLUE's registers. */
    {
        int seen60 = 0, last = 0;
        for (int i = 0; i < 300; i++, frame_k++) {
            const int k = frame_k;
            seed = seed * 1103515245u + 12345u;
            fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC +
                                (double)((seed >> 16) % 40000u));
            shm_vbl_sighting();
            if (i >= 50 && i < 250) {
                for (int e = 0; e < 2; e++) {
                    seed = seed * 1103515245u + 12345u;
                    fake_t += 2000000u + (uint64_t)((seed >> 12) % 6000000u);
                    shm_vbl_sighting();
                }
            }
            fake_t = (uint64_t)(origin(k + 1) + P * 0.9);
            (void)shm_render(out, 1024, &w, &h, &sw, &sh);
            last = shm_locked_hz();
            if (last == 60)
                seen60++;
        }
        printf("re-latched sightings: 60 Hz in %d of 300 frames, ends at %d Hz\n", seen60, last);
        expect("frames locked at 60 Hz with sync=50", (uint32_t)seen60, 0);
        expect("lock ends at 50 Hz", (uint32_t)last, 50);
    }

    /* Border-removal code holds $FF820A at 60 Hz for a few cycles on a
     * line (top/bottom border, every line for the right border). The
     * mirror must not take that transient for the frame rate, whenever
     * it happens to look: here the register reads 60 Hz at one sighting
     * in 7 and at the render in 1 frame in 9, and the left-border trick's
     * 71 Hz mode is set at the render in 1 frame in 11. */
    {
        int unlocked = 0;
        for (int i = 0; i < 300; i++, frame_k++) {
            const int k = frame_k;
            seed = seed * 1103515245u + 12345u;
            fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC +
                                (double)((seed >> 16) % 40000u));
            const int at60 = (i % 7) == 3;
            if (at60) io8(0xFF820A, 0x00);
            shm_vbl_sighting();
            if (at60) io8(0xFF820A, 0x02);
            fake_t = (uint64_t)(origin(k + 1) + P * 0.9);
            const int r60 = (i % 9) == 5, r71 = (i % 11) == 4;
            if (r60) io8(0xFF820A, 0x00);
            if (r71) io8(0xFF8260, 0x02);       /* left-border opening */
            const int rr = shm_render(out, 1024, &w, &h, &sw, &sh);
            if (r71) io8(0xFF8260, 0x00);
            if (r60) io8(0xFF820A, 0x02);
            if (rr != 1)
                unlocked++;
            if (shm_locked_hz() != 50)
                unlocked++;
        }
        printf("transient 60 Hz sync: lock not 50 Hz in %d of 300 frames\n", unlocked);
        expect("frames off 50 Hz with transient sync writes", (uint32_t)unlocked, 0);
    }

    /* DOUBLE BUFFERING (FastBobs, 5 Nov 2026). The GLUE reloads the video
     * counter from $FF8201/03 at line 310 cycle 56: a base written at line
     * 312 shows two frames on, one written at line 300 the next frame.
     * Then the VBL sightings slip 34 lines late for good (the case the
     * field log showed: the frame origin was 34 lines late, the base write
     * landed on the wrong side of the reload, every counter read sat in
     * the other buffer and was rejected) - the counter reads must pull
     * the origin back and the mirror must show the buffer the Shifter
     * shows. Buffer A = BASE (stripes), buffer B all colour 0. */
    {
        const uint32_t B = 0x0A0000u;
        memset(mem + B, 0, 32000);
        uint32_t written = BASE, pend_base = BASE;
        /* SHM_TEST_STE=1: an STE line width of 48 words (FastBobs). The
         * board is an ST: its counter still steps 160 bytes a line - the
         * model in pistorm_shm_read_counter above. */
        if (ste) {
            at(frame_k, 0, 0);
            io8(0xFF820F, 48);
            /* the checks above use ST colour values ($7 -> FF); an STE
             * scales 4 bits ($7 -> EE): in this run only this one counts */
            printf("(STE run: the pixel checks above use ST colours - not counted)\n");
            fails = checks = 0;
        }
        int wrong = 0, wrong_late = 0, n = 0;
        for (int i = 0; i < 400; i++, frame_k++) {
            const int k = frame_k;
            /* the reload at line 310 of the frame before took `written`
             * as it stood then: pend_* is a write after that line */
            real_base = pend_base;             /* latched at line 310 before */
            at(k, 0, VBL_OFS_CYC + 200);
            shm_cpu_vbl_taken();
            const uint32_t shown = real_base;   /* what frame k shows */
            /* counter read mid-display: the frame's real base */
            seed = seed * 1103515245u + 12345u;
            at(k, 140, 200 + (double)((seed >> 16) % 1000u) / 100.0);
            shm_cal_poll();
            /* flip each frame at line 312 (after the reload) - except a
             * few at line 300 early on, which must show next frame */
            const uint32_t nb = (written == BASE) ? B : BASE;
            const int line = (i >= 20 && i < 24) ? 300 : 312;
            at(k, line, 100);
            io8(0xFF8201, (uint8_t)(nb >> 16));
            io8(0xFF8203, (uint8_t)(nb >> 8));
            /* the reload at line 310 of this frame takes what is written
             * by then */
            pend_base = line < 310 ? nb : written;
            written = nb;
            /* the sighting: from i == 100 on, 34 lines late every frame */
            seed = seed * 1103515245u + 12345u;
            double lag = (double)((seed >> 16) % 20000u);
            if (i >= 100)
                lag += 34.0 * LINE * NS_PER_CYC;
            fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC + lag);
            shm_vbl_sighting();
            fake_t += 20000u + (uint64_t)((seed >> 4) % 500000u);
            if (shm_render(out, 1024, &w, &h, &sw, &sh) != 1)
                continue;
            if (i < 10)
                continue;
            n++;
            /* line 0 px 5: A shows colour 1 (stripes), B colour 0 */
            const int bright = (dpx(0, 5) & 0x808080u) != 0;
            if (bright != (shown == BASE)) {
                wrong++;
                if (i >= 200)
                    wrong_late++;
            }
        }
        printf("double buffering: wrong buffer in %d of %d frames, %d after the "
               "sightings had slipped 100 frames\n", wrong, n, wrong_late);
        expect("wrong buffer once settled (frames 200-399)", (uint32_t)wrong_late, 0);
    }

    /* STE COUNTER WRITTEN IN THE VBL (BTOS, 16 Dec 2026). The base stays
     * BASE ($078000, stripes); after the reload at line 310 the program
     * writes the counter itself - $FF8205 = $07, $FF8207 = $FF8209 = 0 -
     * so the Shifter fetches the next frame from $070000 (colour 0). On
     * other frames it does not, and the next frame is BASE. A counter write
     * BEFORE the reload is overwritten by it: the next frame is BASE too. */
    if (ste) {
        memset(mem + 0x070000u, 0, 32000);
        at(frame_k, 0, 0);
        io8(0xFF820F, 0);
        io8(0xFF8201, (uint8_t)(BASE >> 16));
        io8(0xFF8203, (uint8_t)(BASE >> 8));
        int wrong[3] = { 0, 0, 0 }, n[3] = { 0, 0, 0 };
        int prev_kind = 1;                     /* what decided the frame being drawn */
        for (int i = 0; i < 120; i++, frame_k++) {
            const int k = frame_k;
            real_base = prev_kind == 0 ? 0x070000u : BASE;
            at(k, 0, VBL_OFS_CYC + 200);
            shm_cpu_vbl_taken();
            at(k, 140, 200);                   /* the counter read mid-display, as above */
            shm_cal_poll();
            const int kind = i % 3;            /* 0 after the reload, 1 none, 2 before it */
            if (kind == 0) {
                at(k, 312, 100);
                io8(0xFF8205, 0x07); io8(0xFF8207, 0x00); io8(0xFF8209, 0x00);
            } else if (kind == 2) {
                at(k, 300, 100);
                io8(0xFF8205, 0x07); io8(0xFF8207, 0x00); io8(0xFF8209, 0x00);
            }
            fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC + 5000.0);
            shm_vbl_sighting();
            fake_t += 300000u;
            const int decided_by = prev_kind;
            prev_kind = kind;
            if (shm_render(out, 1024, &w, &h, &sw, &sh) != 1 || i < 6)
                continue;
            const int bright = (dpx(0, 5) & 0x808080u) != 0;
            /* the frame rendered is the one the previous frame's writes decided */
            const int want_dark = decided_by == 0;
            n[decided_by]++;
            if (bright == want_dark)
                wrong[decided_by]++;
        }
        printf("STE counter written in the VBL: wrong in %d of %d frames after one, "
               "%d of %d after none, %d of %d after one before the reload\n",
               wrong[0], n[0], wrong[1], n[1], wrong[2], n[2]);
        expect("STE counter write after the reload shows its address", (uint32_t)wrong[0], 0);
        expect("no counter write shows the base", (uint32_t)wrong[1], 0);
        expect("a counter write before the reload is overwritten", (uint32_t)wrong[2], 0);
    }

    /* STE COUNTER LOW BYTES ONLY, IN THE VBLANK (BTOS's own pattern, 16 Dec
     * 2026): at line 10 of a frame the program writes $FF8207 = $FF8209 =
     * 0 and never $FF8205. The counter's high byte is its own - the base's,
     * $07 - so THIS frame is fetched from $070000 (colour 0). Frames with no
     * write are BASE. Before the fix the mirror took $FF8205 as last written
     * (here $05 from an earlier write: stripes) and fetched from the wrong
     * bank. */
    if (ste) {
        at(frame_k, 0, 0);
        memcpy(mem + 0x050000u, mem + BASE, 32000); /* stripes in another bank */
        io8(0xFF8205, 0x05);                   /* a stale high byte in the register */
        io8(0xFF820F, 0);
        io8(0xFF8201, (uint8_t)(BASE >> 16));
        io8(0xFF8203, (uint8_t)(BASE >> 8));
        int wrong[2] = { 0, 0 }, n[2] = { 0, 0 };
        for (int i = 0; i < 80; i++, frame_k++) {
            const int k = frame_k;
            const int lowonly = i & 1;
            real_base = lowonly ? 0x070000u : BASE;
            at(k, 0, VBL_OFS_CYC + 200);
            shm_cpu_vbl_taken();
            if (lowonly) {
                at(k, 10, 100);
                io8(0xFF8207, 0x00); io8(0xFF8209, 0x00);
            }
            at(k, 140, 200);
            shm_cal_poll();
            fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC + 5000.0);
            shm_vbl_sighting();
            fake_t += 300000u;
            if (shm_render(out, 1024, &w, &h, &sw, &sh) != 1 || i < 6)
                continue;
            const int bright = (dpx(0, 5) & 0x808080u) != 0;
            n[lowonly]++;
            if (bright == lowonly)              /* dark wanted when lowonly */
                wrong[lowonly]++;
        }
        printf("STE counter low bytes written in the vblank: wrong in %d of %d frames "
               "with the write, %d of %d without\n", wrong[1], n[1], wrong[0], n[0]);
        expect("$FF8207/09 alone keep the counter's own high byte", (uint32_t)wrong[1], 0);
        expect("no write shows the base", (uint32_t)wrong[0], 0);
    }

    /* STE COUNTER SPLIT ACROSS A LINE START (BTOS's reflection when its
     * Timer B handler runs late, 16 Dec 2026): $FF8207 in the right
     * border of line 199, $FF8209 at cycle 10 of line 200 - before line
     * 200's fetch starts (56). Both bytes are line 200's address: here
     * $070000 (its first line colour 0). The mirror took the $FF8209 write as line 201's,
     * fetched line 200 from the counter with only $FF8207 replaced - a
     * line early - and every line after it 128 bytes out. A write at
     * cycle 100, once line 200's fetch has begun, is line 201's. */
    if (ste) {
        at(frame_k, 0, 0);
        memset(mem + 0x070000u, 0, 32000);            /* colour 1 everywhere ... */
        for (uint32_t a = 0x070000u + 160u; a < 0x070000u + 32000u; a += 8)
            mem[a] = mem[a + 1] = 0xFF;                /* ... but its first line, colour 0 */
        io8(0xFF820F, 0);
        io8(0xFF8201, (uint8_t)(BASE >> 16));
        io8(0xFF8203, (uint8_t)(BASE >> 8));
        int wrong[2] = { 0, 0 }, n = 0;
        for (int i = 0; i < 60; i++, frame_k++) {
            const int k = frame_k;
            const int late = i & 1;             /* 0: at cycle 10, 1: at cycle 100 */
            real_base = BASE;
            at(k, 0, VBL_OFS_CYC + 200);
            shm_cpu_vbl_taken();
            at(k, 140, 200);
            shm_cal_poll();
            at(k, 199, 450);
            io8(0xFF8207, 0x00);
            at(k, 200, late ? 100 : 10);
            io8(0xFF8209, 0x00);
            fake_t = (uint64_t)(origin(k + 1) + VBL_OFS_CYC * NS_PER_CYC + 5000.0);
            shm_vbl_sighting();
            fake_t += 300000u;
            if (shm_render(out, 1024, &w, &h, &sw, &sh) != 1 || i < 6)
                continue;
            /* line 200 is display row 137 */
            const int dark199 = (dpx(136, 5) & 0x808080u) == 0;
            const int dark200 = (dpx(137, 5) & 0x808080u) == 0;
            const int dark201 = (dpx(138, 5) & 0x808080u) == 0;
            n++;
            /* before the fetch: 200 from $070000 (dark), 201 from $0700A0;
             * during it: the counter was $0700A0 when 200's fetch began */
            (void)dark199;                      /* BASE's stripes */
            if (dark200 == late || dark201)
                wrong[late]++;
        }
        printf("STE counter split across a line start: wrong in %d of %d frames "
               "(second byte before the fetch), %d (after)\n", wrong[0], n / 2, wrong[1]);
        expect("counter bytes written before the fetch are this line's", (uint32_t)wrong[0], 0);
        expect("a counter byte written during the fetch is the next line's", (uint32_t)wrong[1], 0);
    }

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
