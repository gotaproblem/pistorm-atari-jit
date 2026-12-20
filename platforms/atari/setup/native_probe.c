/*
 * native_probe.c - see native_probe.h.
 *
 * Every register test is one byte read with a supervisor function code
 * through the quiet accessor, which reports the bus error to us and
 * nowhere else. A chip that is fitted answers; an address nothing
 * decodes gets BERR from the GLUE, exactly the test TOS itself makes at
 * boot. Everything probed is printed, so a machine that comes out wrong
 * can be read off the log rather than guessed at.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pwd.h>
#include <time.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "native_probe.h"
#include "shifter_setup.h"
#include "setup_cfg.h"
#include "gpio/ps_protocol.h"

extern uint8_t fc;                        /* gpio/ps_protocol.c */
extern volatile uint8_t g_buserr;         /* the CPU thread's sticky flag */
uint8_t ps_read_8_quiet(uint32_t addr, uint8_t fc_value, uint8_t *berr_out);

#define REG_MEMCFG   0x00FF8001u
#define REG_DMASND   0x00FF8901u   /* STE DMA sound control             */
#define REG_BLITTER  0x00FF8A00u   /* BLiTTER halftone RAM              */
#define REG_MSTE     0x00FF8E21u   /* Mega STE cache/speed control      */
#define REG_MEGARTC  0x00FFFC21u   /* RP5C15 clock (Mega ST, add-ons)   */
#define REG_TTSHIFT  0x00FF8400u   /* TT palette                        */

#define FC_SUPER_DATA 0x5

/* 1 if a byte read at `a` completes without a bus error */
static int answers(uint32_t a)
{
    uint8_t berr = 0;
    (void)ps_read_8_quiet(a, FC_SUPER_DATA, &berr);
    return !berr;
}

static uint8_t bank_bits(uint32_t size)
{
    if (size >= (2048u << 10)) return 2;
    if (size >= (512u << 10))  return 1;
    return 0;
}

/* A TOS header: bra.s at +0, version at +2, os_beg (its own base) at +8. */
static int tos_header_at(uint32_t base, uint16_t *ver)
{
    uint8_t berr = 0;
    uint16_t w0 = ps_read_16_fc(base, FC_SUPER_DATA, &berr);
    if (berr || (w0 & 0xFF00) != 0x6000)
        return 0;
    uint16_t v  = ps_read_16_fc(base + 2, FC_SUPER_DATA, &berr);
    uint32_t os_beg = ((uint32_t)ps_read_16_fc(base + 8, FC_SUPER_DATA, &berr) << 16) |
                       ps_read_16_fc(base + 10, FC_SUPER_DATA, &berr);
    if (berr || os_beg != base)
        return 0;
    *ver = v;
    return 1;
}

int np_board_ste(void)
{
    static int known = -1;
    if (known < 0) {
        uint8_t old_fc = fc;
        fc = FC_SUPER_DATA;
        known = answers(REG_DMASND);
        fc = old_fc;
        g_buserr = 0;
        fprintf(stderr, "[NATIVE] board: %s ($FF8901 DMA sound %s)\n",
               known ? "STE" : "ST", known ? "answers" : "does not answer");
    }
    return known;
}


/* THE BOARD'S CLOCK CHIP, SET FROM THE PI. A Mega ST (or an ST with a
 * clock fitted at $FFFC20) has an RP5C15: TOS and EmuTOS find it and take
 * the date and time from it, never asking the IKBD (so ikbd_clock.c's
 * answer is not used). Unset, or with a flat battery, it holds nonsense -
 * 19 Dec 2026, a Pi 5 board answering $FFFC21: EmuTOS showed the wrong
 * date. The Pi's clock is the network's, so it is written into the chip
 * here, before the ST runs; a time the Atari sets afterwards (Control
 * Panel, MiNT date) goes into the chip as usual.
 *
 * RP5C15, register n at $FFFC21 + 2n, 4 bits each (Hatari's rtc.c and the
 * datasheet): bank 0 - 0/1 seconds, 2/3 minutes, 4/5 hours, 6 day of week,
 * 7/8 day, 9/10 month, 11/12 year since 1980; bank 1 - 10 (A) 12/24-hour
 * select (1 = 24), 11 (B) leap-year counter (year % 4); 13 (D) mode:
 * bit 0 bank, bit 3 timer enable. Stopped while written, started at the
 * Pi's second boundary. Off with PISTORM_RTC_SET=0. */
#define RTC_REG(n) (0x00FFFC21u + 2u * (n))
static void rtc_w(int n, int v) { ps_write_8(RTC_REG(n), (uint8_t)(v & 0x0F)); }
static int  rtc_r(int n)        { return ps_read_8(RTC_REG(n)) & 0x0F; }

/* a real RP5C15 keeps what is written to it; a plain ST's GLUE answers
 * $FFFC20-$FFFC3F with no chip there and every register reads $F. So
 * "answers" is no test: this is. Bank 1 register 10 (12/24-hour) set to 1
 * and the bank select read back. */
static int rtc_holds(void)
{
    if (!answers(REG_MEGARTC)) { g_buserr = 0; return 0; }
    const int mode = rtc_r(13);
    rtc_w(13, 0x1);                 /* bank 1 */
    rtc_w(10, 1);                   /* 24-hour select (what TOS sets) */
    const int h = rtc_r(10) == 1 && rtc_r(13) == 1;
    if (h)
        rtc_w(13, mode);            /* its bank and timer as they were */
    g_buserr = 0;
    return h;
}

int np_rtc_set_pi_time(void)
{
    const char *e = getenv("PISTORM_RTC_SET");
    if (e && (*e == '0' || !strcasecmp(e, "off") || !strcasecmp(e, "false")))
        return 0;
    uint8_t old_fc = fc;
    fc = FC_SUPER_DATA;
    if (!rtc_holds()) {             /* 19 Dec 2026, a Pi 5 board: reads $F */
        fc = old_fc;
        fprintf(stderr, "[RTC] no clock chip on this board ($FFFC21 holds nothing)\n");
        return 0;
    }

    /* wait for the Pi's next second: the chip then starts on it */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    usleep((useconds_t)((1000000000L - ts.tv_nsec) / 1000L));
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const int yr = tm.tm_year + 1900 - 1980;          /* the chip's year */
    if (yr < 0 || yr > 99) { fc = old_fc; return 0; }

    rtc_w(13, 0x1);                 /* bank 1, timer stopped */
    rtc_w(10, 1);                   /* 24-hour */
    rtc_w(11, (tm.tm_year + 1900) % 4);
    rtc_w(13, 0x0);                 /* bank 0, timer stopped */
    const int v[13] = { tm.tm_sec % 10, tm.tm_sec / 10, tm.tm_min % 10, tm.tm_min / 10,
                        tm.tm_hour % 10, tm.tm_hour / 10, tm.tm_wday,
                        tm.tm_mday % 10, tm.tm_mday / 10,
                        (tm.tm_mon + 1) % 10, (tm.tm_mon + 1) / 10, yr % 10, yr / 10 };
    for (int n = 0; n < 13; n++)
        rtc_w(n, v[n]);
    rtc_w(13, 0x8);                 /* bank 0, timer running */

    /* read it back: date and hours:minutes (seconds may have moved on) */
    const int d  = rtc_r(8) * 10 + rtc_r(7), mo = rtc_r(10) * 10 + rtc_r(9);
    const int y  = rtc_r(12) * 10 + rtc_r(11) + 1980;
    const int h  = rtc_r(5) * 10 + rtc_r(4), mi = rtc_r(3) * 10 + rtc_r(2);
    const int ok = d == tm.tm_mday && mo == tm.tm_mon + 1 && y == tm.tm_year + 1900 &&
                   h == tm.tm_hour && mi == tm.tm_min;
    g_buserr = 0;
    fc = old_fc;
    fprintf(stderr, "[RTC] board clock chip ($FFFC21) set from the Pi: %04d-%02d-%02d %02d:%02d:%02d"
            " - reads back %04d-%02d-%02d %02d:%02d%s (PISTORM_RTC_SET=0: leave it alone)\n",
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
            y, mo, d, h, mi, ok ? "" : " - DIFFERENT: the chip did not take it");
    return ok ? 1 : -1;
}

int np_board_blitter(void)
{
    static int known = -1;
    if (known < 0) {
        uint8_t old_fc = fc;
        fc = FC_SUPER_DATA;
        known = answers(REG_BLITTER);
        fc = old_fc;
        g_buserr = 0;
        fprintf(stderr, "[NATIVE] board: blitter %s ($FF8A00)\n",
               known ? "answers" : "does not answer");
    }
    return known;
}

int np_probe(struct np_result *r)
{
    memset(r, 0, sizeof *r);
    uint8_t old_fc = fc;
    fc = FC_SUPER_DATA;                    /* the GLUE ignores FC 0 */

    ps_write_8(REG_MEMCFG, 0x0A);          /* 2M|2M while probing */
    r->bank0 = ss_probe_bank(0x000000u);
    r->bank1 = ss_probe_bank(0x200000u);
    if (r->bank0)
        ps_write_8(REG_MEMCFG, (uint8_t)((bank_bits(r->bank0) << 2) |
                                         bank_bits(r->bank1)));
    printf("[NATIVE] ST-RAM: bank0 %uK bank1 %uK\n",
           r->bank0 >> 10, r->bank1 >> 10);
    if (!r->bank0) {
        fc = old_fc;
        g_buserr = 0;
        printf("[NATIVE] bank 0 did not answer - no machine to describe\n");
        return -1;
    }

    /* only tests that tell machines apart: a plain ST's GLUE answers the
     * whole shifter page ($FF8265 included, TOS 2.06 ST, 2026) and
     * $FFFC20-3F, so "answers" there says nothing - the STE is told by
     * its DMA sound chip, the clock by whether it keeps a value */
    r->dma_sound   = answers(REG_DMASND);
    r->blitter     = answers(REG_BLITTER);
    r->mste_ctrl   = answers(REG_MSTE);
    r->tt_shifter  = answers(REG_TTSHIFT);
    g_buserr = 0;
    r->mega_rtc    = rtc_holds();
    printf("[NATIVE] chips: $FF8901 DMA sound (STE) %s, $FF8A00 blitter %s, "
           "$FF8E21 MSTE-ctrl %s, $FF8400 TT-shifter %s, $FFFC21 clock chip %s\n",
           r->dma_sound ? "yes" : "no",
           r->blitter ? "yes" : "no", r->mste_ctrl ? "yes" : "no",
           r->tt_shifter ? "yes" : "no", r->mega_rtc ? "yes" : "no");

    /* `machine` takes st / ste / megast (falcon is an experiment, never a
     * probe result). STE = the DMA sound chip answers ($FF8901), the test
     * TOS makes: a plain ST with TOS 2.06 answered $FF8265 (the GLUE
     * decodes the whole shifter page), so the scroll register says
     * nothing and is only logged. A Mega STE is an STE to the emulator; a
     * TT would be too, and is logged so it is not mistaken for one. */
    r->ste_shifter = r->dma_sound;     /* STE shifter = an STE */
    if (r->dma_sound)
        strcpy(r->machine, "ste");
    else if (r->blitter)           /* Mega ST: a blitter in an ST (a
                                    * clock chip can be fitted to any ST,
                                    * so it is not a test) */
        strcpy(r->machine, "megast");
    else
        strcpy(r->machine, "st");

    /* the ROM: TOS 2/3 at $E00000 first (a TOS 1.x machine bus-errors
     * there), then TOS 1.x at $FC0000 */
    uint16_t ver = 0;
    if (tos_header_at(0x00E00000u, &ver)) {
        r->rom_base = 0x00E00000u;
        r->rom_size = (ver >= 0x0300) ? (512u << 10) : (256u << 10);
    } else if (tos_header_at(0x00FC0000u, &ver)) {
        r->rom_base = 0x00FC0000u;
        r->rom_size = 192u << 10;
    }
    r->tos_version = ver;
    if (r->rom_base)
        printf("[NATIVE] ROM: TOS %X.%02X at $%06X, %uK\n",
               ver >> 8, ver & 0xFF, r->rom_base, r->rom_size >> 10);
    else
        printf("[NATIVE] ROM: no TOS header at $E00000 or $FC0000\n");

    fc = old_fc;
    g_buserr = 0;                          /* nothing latched for the guest */
    return 0;
}

int np_copy_rom(const struct np_result *r, const char *path)
{
    if (!r->rom_base || !r->rom_size)
        return -1;
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "[NATIVE] cannot write %s: %s\n", tmp, strerror(errno));
        return -1;
    }
    uint8_t old_fc = fc;
    fc = FC_SUPER_DATA;
    static uint8_t buf[512u << 10];
    for (uint32_t off = 0; off < r->rom_size; off += 2) {
        uint16_t w = ps_read_16(r->rom_base + off);
        buf[off]     = (uint8_t)(w >> 8);
        buf[off + 1] = (uint8_t)w;
    }
    /* read it twice: a word that differs between passes is a bus that
     * is not giving us the ROM reliably, and a bad image is worse than
     * none */
    uint32_t bad = 0;
    for (uint32_t off = 0; off < r->rom_size; off += 2) {
        uint16_t w = ps_read_16(r->rom_base + off);
        if (buf[off] != (uint8_t)(w >> 8) || buf[off + 1] != (uint8_t)w)
            bad++;
    }
    fc = old_fc;
    g_buserr = 0;
    if (bad) {
        fprintf(stderr, "[NATIVE] ROM read unstable: %u words differed "
                "between two passes - not saving\n", bad);
        fclose(f);
        unlink(tmp);
        return -1;
    }
    int ok = fwrite(buf, 1, r->rom_size, f) == r->rom_size;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) {
        fprintf(stderr, "[NATIVE] cannot save %s: %s\n", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    /* like sc_save: owned by whoever owns the directory, not root */
    char dir[600];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        struct stat st;
        if (stat(dir, &st) == 0)
            (void)chown(path, st.st_uid, st.st_gid);
    }
    printf("[NATIVE] ROM saved to %s (%uK)\n", path, r->rom_size >> 10);
    return 0;
}

/* ~ or ~/ to the invoking user's home, as config_file.c and sc_locate do */
static void expand_home(const char *in, char *out, size_t n)
{
    if (in[0] == '~' && (in[1] == 0 || in[1] == '/')) {
        const struct passwd *pw = sc_invoking_user();
        snprintf(out, n, "%s%s", pw && pw->pw_dir ? pw->pw_dir : "", in + 1);
    } else {
        snprintf(out, n, "%s", in);
    }
}

static void size_text(uint32_t bytes, char *out, size_t n)
{
    if (bytes >= (1024u << 10) && (bytes & ((1024u << 10) - 1)) == 0)
        snprintf(out, n, "%uM", bytes >> 20);
    else
        snprintf(out, n, "%uK", bytes >> 10);
}

int np_ensure_native_section(const char *cfg_path)
{
    static struct sc_cfg c;
    if (sc_load(&c, cfg_path) != 0)
        return 0;
    char secs[64][SC_SEC_LEN];
    int n = sc_sections(&c, secs, 64), builds = 0;
    if (n <= 0)
        return 0;                          /* a flat .cfg: no builds */
    for (int i = 0; i < n; i++) {
        if (!strcasecmp(secs[i], NP_SECTION) || !strcasecmp(secs[i], NP_SECTION_OLD))
            return 0;                      /* already there: leave it */
        if (strcasecmp(secs[i], "psctrl"))
            builds++;
    }
    if (builds >= 16) {                    /* STL and the page show 16 */
        printf("[NATIVE] psctrl.cfg already has 16 builds - not adding [" NP_SECTION "]\n");
        return 0;
    }

    struct np_result r;
    if (np_probe(&r) != 0)
        return 0;

    /* the ROM goes under rom_path, as `rom native-tos.rom` */
    char rom_file[600] = "";
    if (r.rom_base) {
        const char *rp = sc_get(&c, "psctrl", "rom_path");
        char dir[560];
        expand_home(rp && *rp ? rp : "../roms", dir, sizeof dir);
        snprintf(rom_file, sizeof rom_file, "%s/native-tos.rom", dir);
        if (np_copy_rom(&r, rom_file) != 0)
            rom_file[0] = 0;
    }

    char stram[16];
    size_text(r.bank0 + r.bank1, stram, sizeof stram);

    /* a metal build: the real machine as it is - stboxmetal takes the
     * machine, its RAM and its chips from the board, so only the engine
     * and the ROM are written (cpu / jit_power as the settings page sets
     * them for metal) */
    if (sc_add_section(&c, NP_SECTION) != 0 ||
        sc_set(&c, NP_SECTION, "engine", "metal") != 0 ||
        sc_set(&c, NP_SECTION, "cpu", "68000") != 0 ||
        sc_set(&c, NP_SECTION, "jit_power", "0") != 0 ||
        (rom_file[0] && sc_set(&c, NP_SECTION, "rom", "native-tos.rom") != 0)) {
        fprintf(stderr, "[NATIVE] psctrl.cfg is full - [" NP_SECTION "] not added\n");
        return -1;
    }
    /* the first boot is the real machine: [psctrl] boot my-machine, so the
     * page's countdown (and --no-setup) boots it until something else is
     * picked */
    if (sc_set(&c, "psctrl", "boot", NP_SECTION) != 0) {
        fprintf(stderr, "[NATIVE] psctrl.cfg is full - boot not set\n");
        return -1;
    }
    if (sc_save(&c, cfg_path) != 0) {
        fprintf(stderr, "[NATIVE] cannot save %s: %s\n", cfg_path, sc_save_error(&c));
        return -1;
    }
    printf("[NATIVE] boot " NP_SECTION " (first start)\n");
    printf("[NATIVE] added [" NP_SECTION "] (\"" NP_TITLE "\"): engine metal (the board: %s, %s ST-RAM, blitter %s), rom %s\n",
           r.machine, stram, r.blitter ? "yes" : "no",
           rom_file[0] ? "native-tos.rom" : "(none - no ROM found)");
    return 1;
}
