// SPDX-License-Identifier: MIT
/*
 * tt_hw host test (no Pi, no board): the TT MFP's timers against the
 * MC68901's rules and what TOS 3.06 does with them, the SCU across warm
 * and cold resets, the TT palette and its ST alias, the DIP switches, and
 * a TT mid frame drawn by the PSVIDEL renderer from a known pattern.
 *   sh platforms/atari/tt/tests/run.sh
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "platforms/atari/tt/tt_hw.h"
#include "platforms/atari/psvidel/psvidel.h"

/* what tt_hw.c and psvidel.c need from the emulator */
int emulator_tt(void) { return 1; }
int emulator_config_shifter_ste(void) { return 0; }
volatile uint16_t st_palette[16];

static uint64_t g_t;                         /* the fake clock, ns         */
static uint64_t fake_now(void) { return g_t; }

static int fails;
static void check(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

static uint8_t rb(uint32_t a) { return (uint8_t)tt_hw_read(a, 1); }
static uint16_t rw(uint32_t a) { return (uint16_t)tt_hw_read(a, 2); }
static void wb(uint32_t a, uint8_t v) { tt_hw_write(a, v, 1); }
static void ww(uint32_t a, uint16_t v) { tt_hw_write(a, v, 2); }

#define TT_IERB  0xFFFA89u
#define TT_IPRB  0xFFFA8Du
#define TT_IMRB  0xFFFA95u
#define TT_TCDCR 0xFFFA9Du
#define TT_TCDR  0xFFFAA3u
#define TT_TDDR  0xFFFAA5u
#define TT_TACR  0xFFFA99u
#define TT_TADR  0xFFFA9Fu
#define TT_IERA  0xFFFA87u
#define TT_IPRA  0xFFFA8Bu

static uint8_t g_ram[0x00400000];

int main(void)
{
    tt_hw_set_clock(fake_now);
    g_t = 1000000000ull;
    psvidel_init_tt(g_ram, sizeof g_ram);
    tt_hw_reset(1);

    /* ---- ownership ---------------------------------------------------- */
    check(tt_hw_owns(0xFF8262u, 0) && tt_hw_owns(0xFF8262u, 1), "$FF8262 owned");
    check(tt_hw_owns(0xFF8240u, 0) && !tt_hw_owns(0xFF8240u, 1),
          "$FF8240 owned for reads only (writes go to the real Shifter)");
    check(tt_hw_owns(0xFFFA81u, 0) && tt_hw_owns(0xFFFAAFu, 1) && !tt_hw_owns(0xFFFAB0u, 0),
          "TT MFP $FFFA80-$FFFAAF owned, not past it");
    check(!tt_hw_owns(0xFFFA01u, 0) && !tt_hw_owns(0xFF8260u, 1) && !tt_hw_owns(0xFF8201u, 1),
          "the ST's MFP, $FF8260 and the video base stay real");

    /* ---- TT MFP Timer C as TOS 3.06's delay loop uses it ------------- */
    /* TOS: IERB bit 5 on, IMRB off, TCDR $19, TCDCR $11 (C and D /4), poll
     * IPRB bit 5, write $DF to clear. 25 x 4 clocks at 2.4576 MHz = 40.69 us */
    wb(TT_IERB, 0x20);
    wb(TT_IMRB, 0x00);
    wb(TT_TCDR, 0x19);
    check(rb(TT_TCDR) == 0x19, "a stopped timer's data write loads its counter");
    wb(TT_TCDCR, 0x11);
    g_t += 40000;                                   /* 40.0 us             */
    check(!(rb(TT_IPRB) & 0x20), "Timer C: not pending at 40.0 us");
    uint8_t c = rb(TT_TCDR);
    check(c >= 1 && c <= 2, "Timer C counter near the end at 40.0 us");
    g_t += 1000;                                    /* 41.0 us             */
    check((rb(TT_IPRB) & 0x20) != 0, "Timer C: pending at 41.0 us");
    wb(TT_IPRB, 0xDF);
    check(!(rb(TT_IPRB) & 0x20), "writing $DF to IPRB clears it, as TOS does");
    g_t += 40690;                                   /* one more period     */
    check((rb(TT_IPRB) & 0x20) != 0, "Timer C reloads and is pending again a period later");
    wb(TT_IPRB, 0xDF);

    /* the delay loop run 1773 times, as in the trace: ~72 ms of TT time */
    {
        uint64_t t0 = g_t;
        int n = 0;
        for (int i = 0; i < 1773; i++) {
            while (!(rb(TT_IPRB) & 0x20))
                g_t += 500;                         /* a poll every 0.5 us */
            wb(TT_IPRB, 0xDF);
            n++;
        }
        double ms = (double)(g_t - t0) / 1e6;
        char m[96];
        snprintf(m, sizeof m, "1773 Timer C periods took %.2f ms (expect 72.1 +- 1)", ms);
        check(n == 1773 && ms > 71.1 && ms < 73.1, m);
    }

    /* data written while running: the reload only */
    {
        uint8_t c0 = rb(TT_TCDR);
        wb(TT_TCDR, 0x80);
        check(rb(TT_TCDR) == c0, "a running timer's data write leaves its counter");
        g_t += 50000;                               /* past this period    */
        check(rb(TT_TCDR) > 0x19, "...and the new reload is taken at the next underflow");
    }
    /* pending needs the channel enabled; disabling clears it */
    wb(TT_IERB, 0x00);
    g_t += 200000;
    check(!(rb(TT_IPRB) & 0x20), "a disabled channel never goes pending");
    wb(TT_IERB, 0x20);
    g_t += 250000;                                  /* reload $80: 208 us  */
    check((rb(TT_IPRB) & 0x20) != 0, "re-enabled: pending again");
    wb(TT_IERB, 0x00);
    check(!(rb(TT_IPRB) & 0x20), "disabling a pending channel clears it");
    wb(TT_TCDCR, 0x00);

    /* Timer A in delay mode /200: 256 counts (data 0) = 20.83 ms */
    wb(TT_IERA, 0x20);
    wb(TT_TADR, 0x00);
    wb(TT_TACR, 0x07);
    g_t += 20800000;
    check(!(rb(TT_IPRA) & 0x20), "Timer A /200, data 0: not pending at 20.80 ms");
    g_t += 100000;
    check((rb(TT_IPRA) & 0x20) != 0, "Timer A /200, data 0 (=256): pending at 20.90 ms");
    wb(TT_TACR, 0x08);                              /* event count: stops  */
    wb(TT_IPRA, 0x00);
    g_t += 50000000;
    check(!(rb(TT_IPRA) & 0x20), "event-count mode: no input, no count");

    /* even bytes and the USART */
    check(rb(0xFFFA80u) == 0xFF, "even TT MFP bytes float high");
    wb(0xFFFAADu, 0x05);
    check((rb(0xFFFAADu) & 0x80) != 0, "USART TSR: buffer empty");
    wb(0xFFFA97u, 0x58);
    check(rb(0xFFFA97u) == 0x58, "VR reads back ($58: vectors $50-$5F, software EOI)");

    /* ---- SCU ----------------------------------------------------------- */
    check(rb(0xFF8E09u) == 0x01, "SCU GPR1 = 1 at power-on (as Hatari's TT, which TOS 3.06 needs)");
    wb(0xFF8E0Bu, 0x5A);
    wb(0xFF8E01u, 0x14);
    wb(0xFF8E0Du, 0x60);
    check(rb(0xFF8E01u) == 0x14 && rb(0xFF8E0Du) == 0x60, "SCU masks read back");
    tt_hw_reset(0);
    check(rb(0xFF8E0Bu) == 0x5A && rb(0xFF8E09u) == 0x01, "GPR2 lives through a warm reset, GPR1 = 1");
    check(rb(0xFF8E01u) == 0x00, "the masks clear on a reset");
    tt_hw_reset(1);
    check(rb(0xFF8E0Bu) == 0x00 && rb(0xFF8E09u) == 0x01, "a cold start clears GPR2, GPR1 = 1");

    /* ---- DIP switches, SCC DMA ---------------------------------------- */
    check(rw(0xFF9200u) == 0xFF00, "DIP switches $FF00: DMA sound fitted, no HD floppy");
    ww(0xFF8C14u, 0x0000);
    check(rw(0xFF8C14u) == 0x0000, "SCC DMA control: written without a bus error");

    /* ---- TT palette and the ST alias ---------------------------------- */
    tt_hw_snoop(0xFF8240u, 0x0FFF, 2);              /* an ST palette word */
    check(rw(0xFF8400u) == 0x0FFF, "ST $FF8240 = $FFF lands in TT entry 0 as $FFF");
    tt_hw_snoop(0xFF8242u, 0x0800, 2);              /* STE: bit 3 = low bit */
    check(rw(0xFF8402u) == 0x0100, "STE red $800 (its low bit) is TT red $1");
    ww(0xFF8404u, 0x0F00);
    check(rw(0xFF8244u) == 0x0F00, "TT $F00 reads back through $FF8244 as $F00");
    tt_hw_snoop(0xFF8246u, 0x12, 1);
    check(rw(0xFF8406u) == 0, "a byte write to the ST palette does nothing on a TT");
    wb(0xFF8263u, 0x01);
    ww(0xFF8240u, 0x0000);                          /* (owned for reads only) */
    tt_hw_snoop(0xFF8240u, 0x0777, 2);
    check(rw(0xFF8420u) == 0x0EEE, "bank 1: $FF8240 is TT entry 16");
    wb(0xFF8263u, 0x00);

    /* ---- mode writes ---------------------------------------------------- */
    check(tt_hw_write(0xFF8262u, 0x01, 1) == 1, "ST mid in $FF8262 asks for the real $FF8260 = 1");
    check(tt_hw_write(0xFF8262u, 0x04, 1) < 0, "TT mid leaves the real Shifter alone");
    check(rb(0xFF8262u) == 0x04, "$FF8262 reads back");

    /* ---- a TT mid frame on the renderer ------------------------------- */
    {
        /* colours: entry 0 black, 1 white, 15 blue */
        ww(0xFF8400u, 0x0000);
        ww(0xFF8402u, 0x0FFF);
        ww(0xFF841Eu, 0x000F);
        /* screen at $1F8000 (as TOS puts it in 4MB): base hi $1F, mid $80 */
        psvidel_video_snoop(0xFF8201u, 0x1F, 1);
        psvidel_video_snoop(0xFF8203u, 0x80, 1);
        uint8_t *scr = g_ram + 0x1F8000u;
        memset(scr, 0, 640 * 480 / 2);
        /* line 0: first 16 pixels colour 1 (plane 0 word = $FFFF),
         * line 479: first 16 pixels colour 15 (all four planes) */
        scr[0] = scr[1] = 0xFF;
        uint8_t *l = scr + 479 * 320;
        for (int i = 0; i < 8; i++) l[i] = 0xFF;
        psvidel_frame_t f;
        int act = psvidel_frame_begin(&f);
        check(act && f.w == 640 && f.h == 480 && f.bpp == 4 && f.pitch == 320 &&
              f.base == 0x1F8000u, "TT mid frame: 640x480, 4 planes, 320 bytes a line, at $1F8000");
        static uint32_t out[640 * 480];
        uint32_t y0, y1;
        int full;
        int drawn = psvidel_frame_draw(&f, out, 640, 1, &y0, &y1, &full);
        check(drawn && y0 == 0 && y1 == 479, "the whole frame drawn");
        check((out[0] & 0xFFFFFFu) == 0xFFFFFFu && (out[15] & 0xFFFFFFu) == 0xFFFFFFu &&
              (out[16] & 0xFFFFFFu) == 0, "line 0: 16 white pixels, then black");
        check((out[479 * 640] & 0xFFFFFFu) == 0x0000FFu, "line 479: colour 15, blue");
    }
    /* ST mid on HDMI keeps its shape: 640x400 from 200 lines */
    {
        tt_hw_write(0xFF8262u, 0x01, 1);
        psvidel_frame_t f;
        psvidel_frame_begin(&f);
        check(f.w == 640 && f.h == 400 && f.ydbl == 1 && f.pitch == 160,
              "ST mid on a TT: 640x400, each of its 200 lines twice");
    }

    /* $FF820A: TOS 3.06's $01 must not reach the ST GLUE as external sync */
    check(tt_hw_bus_value(0xFF820Au, 0x01, 1) == 0x00, "sync write $01 reaches the board as $00");
    check(tt_hw_bus_value(0xFF820Au, 0x03, 1) == 0x02, "the 50 Hz bit passes");
    check(tt_hw_bus_value(0xFF820Au, 0x0301, 2) == 0x0201, "word at $FF820A: high byte filtered");
    check(tt_hw_bus_value(0xFF8208u, 0x12340100, 4) == 0x12340000, "long at $FF8208 covers $FF820A");
    check(tt_hw_bus_value(0xFF8260u, 0x01, 1) == 0x01, "other registers untouched");
    printf(fails ? "FAILED: %d\n" : "ALL PASS\n", fails);
    return fails ? 1 : 0;
}
