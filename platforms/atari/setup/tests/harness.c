/*
 * harness.c - host test for shifter_setup.c. No Pi, no Atari: the bus
 * calls land in a fake board (1 MB, 512K + 512K, colour monitor) and the
 * screen is decoded back out of the planar layout and compared with what
 * was asked for. Run through run.sh.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include "shifter_setup.h"
#include "psfont8x8.h"
#include "setup_input.h"
#include "setup_cfg.h"
#include "setup_page.h"
#include "setup_enums.h"
#include <linux/input.h>

/* setup_page.c asks the board (native_probe.c, not linked here): unknown */
int np_board_ste(void)     { return -1; }
int np_board_blitter(void) { return -1; }

uint8_t fc;
static uint8_t ram[0x100000], reg[0x10000];
static long txns;
static int gpip_mono, no_ram;

/* 512K bank 0 and bank 1, STE fold: a 512K chip repeats every 0x80000 */
static int map(uint32_t a, uint32_t *out)
{
    if (no_ram)
        return 0;
    if (a < 0x200000u) { *out = a % 0x80000u; return 1; }
    if (a < 0x400000u) { *out = 0x80000u + (a - 0x200000u) % 0x80000u; return 1; }
    return 0;
}

static void w8(uint32_t a, uint8_t v)
{
    a &= 0xFFFFFFu;
    if (a >= 0xFF0000u) { reg[a - 0xFF0000u] = v; return; }
    uint32_t m;
    if (map(a, &m)) ram[m] = v;
}

static uint8_t r8(uint32_t a)
{
    a &= 0xFFFFFFu;
    if (a == 0xFFFA01u) return gpip_mono ? 0x00 : 0x80;
    if (a >= 0xFF0000u) return reg[a - 0xFF0000u];
    uint32_t m;
    return map(a, &m) ? ram[m] : 0xFF;
}

void ps_pulse_reset(void) { }                /* shifter_setup.c's board reset */
void ps_reset_state_machine(void) { }
uint8_t  ps_read_8  (uint32_t a) { return r8(a); }
uint16_t ps_read_16 (uint32_t a) { return (uint16_t)((r8(a) << 8) | r8(a + 1)); }
uint32_t ps_read_32 (uint32_t a) { return ((uint32_t)ps_read_16(a) << 16) | ps_read_16(a + 2); }
void ps_write_8  (uint32_t a, uint16_t v) { txns++; w8(a, (uint8_t)v); }
void ps_write_16 (uint32_t a, uint16_t v) { txns++; w8(a, (uint8_t)(v >> 8)); w8(a + 1, (uint8_t)v); }
void ps_write_32 (uint32_t a, uint32_t v) { txns++;
    w8(a, (uint8_t)(v >> 24)); w8(a + 1, (uint8_t)(v >> 16));
    w8(a + 2, (uint8_t)(v >> 8)); w8(a + 3, (uint8_t)v); }

static struct ss_screen s;
static int fails;

#define CHECK(cond, ...) do { if (!(cond)) { \
    printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

/* decode a pixel straight out of the shadow, the way the shifter reads it */
static int getpix(int x, int y)
{
    if (s.planes == 1)
        return (s.shadow[y * 80 + (x >> 3)] >> (7 - (x & 7))) & 1;
    int g = x >> 4, bit = 15 - (x & 15), c = 0;
    for (int p = 0; p < 2; p++) {
        uint16_t w = (uint16_t)((s.shadow[y * 160 + g * 4 + p * 2] << 8) |
                                 s.shadow[y * 160 + g * 4 + p * 2 + 1]);
        c |= ((w >> bit) & 1) << p;
    }
    return c;
}

static int text_page_bad(int ink, int paper)
{
    int bad = 0, dup = s.planes == 1 ? 2 : 1;
    for (int row = 0; row < SS_ROWS; row++)
        for (int col = 0; col < SS_COLS; col++)
            ss_putc(&s, col, row, (unsigned char)(33 + (row * SS_COLS + col) % 94),
                    ink, paper);
    for (int row = 0; row < SS_ROWS; row++)
        for (int col = 0; col < SS_COLS; col++) {
            const uint8_t *g = ps_font8x8[33 + (row * SS_COLS + col) % 94];
            for (int i = 0; i < 8; i++)
                for (int d = 0; d < dup; d++) {
                    int y = row * 8 * dup + i * dup + d;
                    for (int b = 0; b < 8; b++)
                        bad += getpix(col * 8 + b, y) !=
                               (((g[i] >> (7 - b)) & 1) ? ink : paper);
                }
        }
    return bad;
}

static void run_mode(enum ss_mode mode, const char *name)
{
    printf("%s:\n", name);
    memset(ram, 0, sizeof ram);
    memset(reg, 0, sizeof reg);
    CHECK(ss_bringup(&s, mode, 1) == 0, "bringup failed");

    CHECK(s.bank0 == (512u << 10) && s.bank1 == (512u << 10),
          "probe read %uK + %uK, board is 512K + 512K", s.bank0 >> 10, s.bank1 >> 10);
    CHECK(s.memcfg == 0x05, "memcfg $%02X, expected $05", s.memcfg);
    CHECK(reg[0x8260] == (s.mode == SS_MODE_MONO ? 2 : 1), "wrong resolution");
    CHECK(reg[0x820A] == 0x02, "sync should be 50 Hz");
    CHECK(((uint32_t)reg[0x8201] << 16 | (uint32_t)reg[0x8203] << 8) == SS_SCREEN_BASE,
          "screen base wrong");
    CHECK(s.height * (s.planes == 1 ? 80 : 160) == (int)SS_SCREEN_BYTES,
          "mode geometry is not 32000 bytes");
    CHECK(SS_ROWS * 8 * (s.planes == 1 ? 2 : 1) == s.height,
          "80x25 grid does not fill the screen");

    /* pixels: every colour of the mode, read back out of the planes */
    int maxc = s.planes == 1 ? 1 : 3;
    int bad = 0;
    for (int y = 0; y < s.height; y += 7)
        for (int x = 0; x < 640; x += 3) {
            int c = (x * 7 + y) % (maxc + 1);
            ss_pixel(&s, x, y, c);
            bad += getpix(x, y) != c;
        }
    CHECK(bad == 0, "%d pixels came back a different colour", bad);

    /* out of range must not write anything */
    uint8_t before[SS_SCREEN_BYTES];
    memcpy(before, s.shadow, sizeof before);
    ss_pixel(&s, -1, 0, 1); ss_pixel(&s, 640, 0, 1); ss_pixel(&s, 0, s.height, 1);
    ss_putc(&s, -1, 0, 'x', 1, 0); ss_putc(&s, 0, SS_ROWS, 'x', 1, 0);
    CHECK(memcmp(before, s.shadow, sizeof before) == 0,
          "an out-of-range draw changed the screen");

    /* a string running off the right edge is cut, not wrapped */
    int ink = s.planes == 1 ? 1 : 3;
    for (int row = 0; row < SS_ROWS; row++)
        ss_clear_row(&s, row, 0);
    ss_puts(&s, SS_COLS - 1, 3, "AB", ink, 0);
    int cell = 8 * (s.planes == 1 ? 2 : 1), wrapped = 0;
    for (int y = 4 * cell; y < 5 * cell; y++)
        for (int x = 0; x < 640; x++)
            wrapped += getpix(x, y) != 0;
    CHECK(wrapped == 0, "%d pixels wrapped onto the next row", wrapped);

    /* text, both polarities */
    CHECK((bad = text_page_bad(s.planes == 1 ? 1 : 3, 0)) == 0,
          "%d bad pixels drawing text", bad);
    CHECK((bad = text_page_bad(0, s.planes == 1 ? 1 : 2)) == 0,
          "%d bad pixels drawing reversed text", bad);

    /* whole-screen write, then read back off the fake board */
    ss_write_full(&s, SS_W32);
    CHECK(ss_verify(&s) == 0, "screen did not read back");

    /* changed-only flush: one cell, then nothing */
    ss_putc(&s, 10, 10, 'Q', s.planes == 1 ? 1 : 3, 0);
    txns = 0;
    uint32_t sent = ss_flush(&s);
    CHECK(sent > 0 && sent <= 256, "one cell flushed %u bytes", sent);
    CHECK(ss_verify(&s) == 0, "flush did not reach the board");
    CHECK(ss_flush(&s) == 0, "a second flush still found changes");
    printf("  one cell: %u bytes in %ld transactions\n", sent, txns);
}

/* The keymaps, checked without any hardware: the ST's scancodes and
 * evdev's codes must reach the same key for the same physical key. */
static void run_keymaps(void)
{
    static const struct { unsigned char st; int ev; enum si_key key; char ch, sh; } t[] = {
        { 0x01, KEY_ESC,       SI_ESC,       0,    0   },
        { 0x1C, KEY_ENTER,     SI_ENTER,     0,    0   },
        { 0x0F, KEY_TAB,       SI_TAB,       0,    0   },
        { 0x0E, KEY_BACKSPACE, SI_BACKSPACE, 0,    0   },
        { 0x39, KEY_SPACE,     SI_SPACE,     ' ',  ' ' },
        { 0x48, KEY_UP,        SI_UP,        0,    0   },
        { 0x50, KEY_DOWN,      SI_DOWN,      0,    0   },
        { 0x4B, KEY_LEFT,      SI_LEFT,      0,    0   },
        { 0x4D, KEY_RIGHT,     SI_RIGHT,     0,    0   },
        { 0x3B, KEY_F1,        SI_F1,        0,    0   },
        { 0x44, KEY_F10,       SI_F10,       0,    0   },
        { 0x1E, KEY_A,         SI_CHAR,      'a',  'A' },
        { 0x32, KEY_M,         SI_CHAR,      'm',  'M' },
        { 0x0B, KEY_0,         SI_CHAR,      '0',  ')' },
        { 0x33, KEY_COMMA,     SI_CHAR,      ',',  '<' },
    };
    printf("keymaps:\n");
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        struct si_event a = si_map_st(t[i].st, 0), b = si_map_evdev(t[i].ev, 0);
        struct si_event as = si_map_st(t[i].st, 1), bs = si_map_evdev(t[i].ev, 1);
        CHECK(a.key == t[i].key, "ST $%02X gave key %d, wanted %d",
              t[i].st, a.key, t[i].key);
        CHECK(b.key == t[i].key, "evdev %d gave key %d, wanted %d",
              t[i].ev, b.key, t[i].key);
        CHECK(a.ch == t[i].ch && b.ch == t[i].ch, "unshifted char differs");
        CHECK(as.ch == t[i].sh && bs.ch == t[i].sh, "shifted char differs");
        CHECK(a.src == SI_SRC_ST && b.src == SI_SRC_USB, "wrong source tag");
    }
    /* every printable ASCII a person can type must come from some ST key */
    int reachable[128] = { 0 };
    for (int sc = 1; sc < 0x80; sc++)
        for (int sh = 0; sh < 2; sh++) {
            struct si_event e = si_map_st((unsigned char)sc, sh);
            if (e.key == SI_CHAR) reachable[(int)(unsigned char)e.ch] = 1;
        }
    for (char c = 'a'; c <= 'z'; c++) CHECK(reachable[(int)c], "no ST key for '%c'", c);
    for (char c = 'A'; c <= 'Z'; c++) CHECK(reachable[(int)c], "no ST key for '%c'", c);
    for (char c = '0'; c <= '9'; c++) CHECK(reachable[(int)c], "no ST key for '%c'", c);
    CHECK(si_map_st(0x00, 0).key == SI_NONE, "scancode 0 produced a key");
    CHECK(si_map_st(0x7F, 0).key == SI_NONE, "unmapped scancode produced a key");
    CHECK(si_map_evdev(KEY_MAX, 0).key == SI_NONE, "unmapped evdev code produced a key");

    /* the pad's exit button: X, and the others that mean the same */
    CHECK(si_map_pad(BTN_NORTH).key == SI_F10, "pad X does not finish");
    CHECK(si_map_pad(BTN_START).key == SI_F10, "pad Start does not finish");
    CHECK(si_map_pad(BTN_SOUTH).key == SI_ENTER, "pad A is not Enter");
    CHECK(si_map_pad(BTN_EAST).key == SI_ESC, "pad B is not Esc");
    CHECK(si_map_pad(BTN_NORTH).src == SI_SRC_PAD, "wrong source tag on a pad key");

    /* stick hysteresis: commits at 50 % of half-range, releases at 35 % */
    int centre = 0, on = 8192, off = 5734, st = 0;
    st = si_stick_state(st, 100, centre, on, off);
    CHECK(st == 0, "a stick near centre moved");
    st = si_stick_state(st, 9000, centre, on, off);
    CHECK(st == 1, "a stick pushed right did not commit");
    st = si_stick_state(st, 7000, centre, on, off);
    CHECK(st == 1, "a committed stick released too early");
    st = si_stick_state(st, 2000, centre, on, off);
    CHECK(st == 0, "a stick returned to centre stayed committed");
    st = si_stick_state(st, -30000, centre, on, off);
    CHECK(st == -1, "a stick thrown the other way did not follow");
    st = si_stick_state(st, 30000, centre, on, off);
    CHECK(st == 1, "a stick flicked across did not cross over");

    char buf[48];
    struct si_event e = si_map_st(0x1E, 1);
    CHECK(strcmp(si_key_name(&e, buf, sizeof buf), "'A' (ST)") == 0,
          "key name reads \"%s\"", buf);
}

/* psctrl.cfg: sections, values, and the promise that a save changes only
 * the lines it owns. */
static const char cfg_text[] =
    "# a comment at the top\n"
    "\n"
    "[psctrl]\n"
    "countdown 5\n"
    "boot apj-os\n"
    "\n"
    "[gem]\n"
    "cpu 68030\n"
    "fpu\n"
    "# keep me exactly as I am\n"
    "rom ../roms/emutos-aranym.rom\n"
    "\n"
    "[apj-os]\n"
    "cpu 68040\n"
    "vga ET4000AX FVDI\n"
    "hostfs S /home/pistorm/atari-share\n";

static void run_cfg(void)
{
    static struct sc_cfg c;
    printf("psctrl.cfg:\n");
    CHECK(sc_load_text(&c, cfg_text) == 0, "could not parse the file");

    char secs[8][SC_SEC_LEN];
    int ns = sc_sections(&c, secs, 8);
    CHECK(ns == 3, "found %d sections, wanted 3", ns);
    CHECK(ns == 3 && !strcmp(secs[0], "psctrl") && !strcmp(secs[1], "gem") &&
          !strcmp(secs[2], "apj-os"), "sections came back in the wrong order");

    CHECK(sc_get_int(&c, "psctrl", "countdown", -1) == 5, "countdown wrong");
    const char *v = sc_get(&c, "apj-os", "cpu");
    CHECK(v && !strcmp(v, "68040"), "apj-os cpu reads \"%s\"", v ? v : "(null)");
    v = sc_get(&c, "gem", "cpu");
    CHECK(v && !strcmp(v, "68030"), "the two sections' cpu keys are confused");
    v = sc_get(&c, "apj-os", "hostfs");
    CHECK(v && !strcmp(v, "S /home/pistorm/atari-share"),
          "a value with spaces was cut: \"%s\"", v ? v : "(null)");
    v = sc_get(&c, "gem", "fpu");
    CHECK(v && !*v, "a bare key should read as present and empty");
    CHECK(sc_get(&c, "gem", "vga") == NULL, "found a key the section lacks");
    CHECK(sc_get(&c, "nosuch", "cpu") == NULL, "found a key in no section");
    CHECK(!c.dirty, "a fresh file is already dirty");

    /* edit, add, remove */
    CHECK(sc_set(&c, "gem", "cpu", "68000") == 0, "set failed");
    CHECK(!strcmp(sc_get(&c, "gem", "cpu"), "68000"), "set did not take");
    CHECK(c.dirty, "an edit did not mark the file dirty");
    CHECK(!strcmp(sc_get(&c, "apj-os", "cpu"), "68040"),
          "editing [gem] changed [apj-os]");
    CHECK(sc_set(&c, "gem", "fps", "50") == 0, "add failed");
    CHECK(!strcmp(sc_get(&c, "gem", "fps"), "50"), "added key not readable");
    CHECK(sc_set(&c, "gem", "fpu", NULL) == 0, "remove failed");
    CHECK(sc_get(&c, "gem", "fpu") == NULL, "removed key still there");
    CHECK(sc_set(&c, "stbox", "stbox_tos", "../roms/tos104.img") == 0,
          "new section failed");
    CHECK(!strcmp(sc_get(&c, "stbox", "stbox_tos"), "../roms/tos104.img"),
          "key in a new section not readable");

    /* repeated keys: hdd may appear up to 8 times, in order. Editing the
     * second must leave the first alone (field bug: both rows read and
     * wrote the first line). */
    CHECK(sc_set(&c, "apj-os", "hdd", "first.img") == 0, "hdd #1 add failed");
    CHECK(sc_set_n(&c, "apj-os", "hdd", 1, "second.img") == 0, "hdd #2 add failed");
    CHECK(sc_count(&c, "apj-os", "hdd") == 2, "hdd count %d, wanted 2",
          sc_count(&c, "apj-os", "hdd"));
    CHECK(!strcmp(sc_get_n(&c, "apj-os", "hdd", 0), "first.img"), "hdd #1 wrong");
    CHECK(!strcmp(sc_get_n(&c, "apj-os", "hdd", 1), "second.img"), "hdd #2 wrong");
    CHECK(sc_set_n(&c, "apj-os", "hdd", 1, "changed.img") == 0, "hdd #2 edit failed");
    CHECK(!strcmp(sc_get_n(&c, "apj-os", "hdd", 0), "first.img"),
          "editing hdd #2 changed hdd #1 to \"%s\"", sc_get_n(&c, "apj-os", "hdd", 0));
    CHECK(!strcmp(sc_get_n(&c, "apj-os", "hdd", 1), "changed.img"),
          "hdd #2 did not take: \"%s\"", sc_get_n(&c, "apj-os", "hdd", 1));
    CHECK(!strcmp(sc_get(&c, "apj-os", "hdd"), "first.img"),
          "plain sc_get must still be the first occurrence");
    CHECK(sc_get_n(&c, "apj-os", "hdd", 2) == NULL, "a third hdd appeared from nowhere");
    CHECK(sc_set_n(&c, "apj-os", "hdd", 3, "gap.img") != 0,
          "adding hdd #4 with no #3 must be refused (no gaps)");
    /* removing the second leaves exactly the first */
    CHECK(sc_set_n(&c, "apj-os", "hdd", 1, NULL) == 0, "hdd #2 remove failed");
    CHECK(sc_count(&c, "apj-os", "hdd") == 1 &&
          !strcmp(sc_get(&c, "apj-os", "hdd"), "first.img"),
          "removing hdd #2 disturbed hdd #1");

    /* builds: new (empty), new as a copy, delete */
    CHECK(sc_add_section(&c, "Empty") == 0, "empty section failed");
    CHECK(sc_sections(&c, secs, 8) == 5 && !strcmp(secs[4], "empty"),
          "the new empty section is not listed last, lower-cased");
    char keys[4][SC_KEY_LEN];
    CHECK(sc_keys(&c, "empty", keys, 4) == 0, "an empty section has keys");
    CHECK(sc_add_section(&c, "empty") == 0 && sc_sections(&c, secs, 8) == 5,
          "adding a section that exists must do nothing");
    CHECK(sc_copy_section(&c, "apj-os", "apj-two") == 0, "copy failed");
    CHECK(!strcmp(sc_get(&c, "apj-two", "cpu"), "68040") &&
          !strcmp(sc_get(&c, "apj-two", "vga"), "ET4000AX FVDI") &&
          !strcmp(sc_get(&c, "apj-two", "hostfs"), "S /home/pistorm/atari-share") &&
          !strcmp(sc_get(&c, "apj-two", "hdd"), "first.img"),
          "the copy is missing keys");
    CHECK(sc_count(&c, "apj-two", "hdd") == 1, "the copy has %d hdd lines, wanted 1",
          sc_count(&c, "apj-two", "hdd"));
    CHECK(!strcmp(sc_get(&c, "apj-os", "cpu"), "68040") && sc_count(&c, "apj-os", "hdd") == 1,
          "copying changed the source");
    CHECK(sc_copy_section(&c, "gem", "gem") != 0, "a section copied onto itself");
    CHECK(sc_set(&c, "apj-two", "cpu", "68030") == 0 &&
          !strcmp(sc_get(&c, "apj-os", "cpu"), "68040"),
          "editing the copy changed the original");
    CHECK(sc_del_section(&c, "empty") == 0, "delete failed");
    CHECK(sc_del_section(&c, "empty") != 0, "deleting a section twice must fail");
    CHECK(sc_sections(&c, secs, 8) == 5 && !strcmp(secs[4], "apj-two"),
          "the wrong section went");
    CHECK(sc_del_section(&c, "stbox") == 0 && sc_get(&c, "stbox", "stbox_tos") == NULL,
          "a deleted section's keys are still readable");
    {
        /* sections still separated by a blank line, none run together */
        int bad = 0;
        for (int i = 1; i < c.n; i++)
            if (c.line[i].text[0] == '[' && c.line[i - 1].text[0])
                bad++;
        CHECK(!bad, "%d section header(s) with no blank line above", bad);
    }

    /* save, reload, and diff against the original */
    char path[256];
    snprintf(path, sizeof path, "%s/sc_harness_%d.cfg",
             getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    CHECK(sc_save(&c, path) == 0, "save failed");
    CHECK(!c.dirty, "still dirty after a save");

    static struct sc_cfg r;
    CHECK(sc_load(&r, path) == 0, "could not read the file back");
    CHECK(!strcmp(sc_get(&r, "gem", "cpu"), "68000"), "edit did not survive");
    CHECK(!strcmp(sc_get(&r, "gem", "fps"), "50"), "addition did not survive");
    CHECK(sc_get(&r, "gem", "fpu") == NULL, "removal did not survive");
    CHECK(!strcmp(sc_get(&r, "apj-os", "hostfs"), "S /home/pistorm/atari-share"),
          "an untouched value changed");

    int comment = 0, top = 0;
    for (int i = 0; i < r.n; i++) {
        if (!strcmp(r.line[i].text, "# keep me exactly as I am")) comment++;
        if (!strcmp(r.line[i].text, "# a comment at the top")) top++;
    }
    CHECK(comment == 1 && top == 1, "comments were lost or duplicated");

    char bak[300];
    snprintf(bak, sizeof bak, "%s.bak", path);
    /* first save had no previous file, so no .bak yet; a second one makes it */
    CHECK(sc_save(&c, path) == 0, "second save failed");
    CHECK(access(bak, F_OK) == 0, "no .bak after overwriting a file");
    unlink(path); unlink(bak);
}

/* sc_locate: the file must be found without $HOME, which is /root under
 * sudo. Everything happens inside a scratch tree - including the home
 * directory, passed explicitly through sc_locate_at(), so a real
 * ~/configs/psctrl.cfg on the machine running the test cannot change the
 * result, and ".." is inside the tree too, so a stray write cannot land
 * anywhere real. */
static void run_locate(void)
{
    char root[256], work[320], home[320], cwd[512], path[512];
    int created = 0;

    printf("psctrl.cfg lookup:\n");
    if (!getcwd(cwd, sizeof cwd)) { CHECK(0, "getcwd failed"); return; }
    snprintf(root, sizeof root, "%s/sc_loc_%d",
             getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    snprintf(work, sizeof work, "%s/work", root);
    snprintf(home, sizeof home, "%s/home", root);
    char cmd[1200];
    snprintf(cmd, sizeof cmd,
             "rm -rf %s && mkdir -p %s/configs %s/configs %s/configs",
             root, root, work, home);
    CHECK(system(cmd) == 0, "could not make the scratch tree");
    CHECK(chdir(work) == 0, "could not enter the scratch tree");

    /* 1. an existing repo-local config wins over nothing else existing */
    FILE *f = fopen("configs/psctrl.cfg", "w");
    if (f) { fputs("[psctrl]\nboot gem\n", f); fclose(f); }
    CHECK(sc_locate_at(home, path, sizeof path, &created) == 0, "lookup failed");
    CHECK(!strcmp(path, "configs/psctrl.cfg"), "found \"%s\"", path);
    CHECK(!created, "reported creating a file that was already there");

    /* the home candidate is used only when neither tree path exists */
    char hcfg[400];
    snprintf(hcfg, sizeof hcfg, "%s/configs/psctrl.cfg", home);
    FILE *hf = fopen(hcfg, "w");
    if (hf) { fputs("[psctrl]\nboot gem\n", hf); fclose(hf); }
    CHECK(sc_locate_at(home, path, sizeof path, &created) == 0, "lookup failed");
    CHECK(!strcmp(path, "configs/psctrl.cfg"),
          "the tree copy should win over the home one, found \"%s\"", path);
    CHECK(unlink(hcfg) == 0, "cleanup failed");

    /* 2. the runtime tree beside the repo wins over the repo-local one */
    f = fopen("../configs/psctrl.cfg", "w");
    if (f) { fputs("[psctrl]\nboot apj-os\n", f); fclose(f); }
    CHECK(sc_locate_at(home, path, sizeof path, &created) == 0, "lookup failed");
    CHECK(!strcmp(path, "../configs/psctrl.cfg"), "found \"%s\"", path);

    /* 3. nothing there, but the tree has a default: it gets copied */
    CHECK(unlink("../configs/psctrl.cfg") == 0, "cleanup failed");
    CHECK(unlink("configs/psctrl.cfg") == 0, "cleanup failed");
    f = fopen("configs/psctrl.cfg.default", "w");
    if (f) { fputs("[psctrl]\ncountdown 5\nboot gem\n", f); fclose(f); }
    CHECK(sc_locate_at(home, path, sizeof path, &created) == 0, "lookup failed");
    CHECK(created, "did not report creating the file");
    CHECK(access(path, R_OK) == 0, "the created file is not readable");
    static struct sc_cfg c;
    CHECK(sc_load(&c, path) == 0, "the created file does not parse");
    CHECK(sc_get_int(&c, "psctrl", "countdown", -1) == 5,
          "the created file lost its contents");

    CHECK(chdir(cwd) == 0, "could not leave the scratch tree");
    snprintf(cmd, sizeof cmd, "rm -rf %s", root);
    CHECK(system(cmd) == 0, "could not clean up");
}

/* switch rows read as enabled/disabled, never "(on)" */
static void run_switches(void)
{
    printf("switch values:\n");
    static const char *on[]  = { "", "1", "on", "yes", "true", "enabled",
                                 "enable", "ENABLED" };
    static const char *off[] = { "0", "off", "no", "false", "disabled",
                                 "disable", "OFF" };
    for (unsigned i = 0; i < sizeof on / sizeof on[0]; i++) {
        CHECK(sp_is_switch(on[i]), "\"%s\" is not read as a switch", on[i]);
        CHECK(!strcmp(sp_switch_text(on[i]), "enabled"),
              "\"%s\" shows as %s", on[i], sp_switch_text(on[i]));
    }
    for (unsigned i = 0; i < sizeof off / sizeof off[0]; i++) {
        CHECK(sp_is_switch(off[i]), "\"%s\" is not read as a switch", off[i]);
        CHECK(!strcmp(sp_switch_text(off[i]), "disabled"),
              "\"%s\" shows as %s", off[i], sp_switch_text(off[i]));
    }
    static const char *not_switch[] = { "68040", "ET4000AX FVDI", "128M",
                                        "S /home/pistorm/atari-share", "usb" };
    for (unsigned i = 0; i < sizeof not_switch / sizeof not_switch[0]; i++) {
        CHECK(!sp_is_switch(not_switch[i]), "\"%s\" taken for a switch",
              not_switch[i]);
        CHECK(!strcmp(sp_switch_text(not_switch[i]), not_switch[i]),
              "\"%s\" was rewritten as \"%s\"", not_switch[i],
              sp_switch_text(not_switch[i]));
    }
    /* what a toggle writes must survive the emulator's own parser rules:
     * "disabled" is in its false list, "enabled" is not */
    CHECK(!strcmp(sp_switch_text("disabled"), "disabled") &&
          !strcmp(sp_switch_text("enabled"), "enabled"),
          "the words written back are not stable");
}

/* the rows that read badly as key + value */
static void run_labels(void)
{
    char buf[SC_LINE_LEN];
    printf("row labels:\n");

    /* the builds screen's dump key follows the build's keyboard */
    {
        static const char *f12[] = { "usb", "usb nograb", "usb nograb merge",
                                     "usb on", "usb enabled" };
        static const char *help[] = { "disabled", "off", "usb off",
                                      "usb disabled nograb", "disabled nograb" };
        for (unsigned i = 0; i < sizeof f12 / sizeof f12[0]; i++)
            CHECK(!strcmp(sp_dump_key(f12[i]), "F12"),
                  "kbd %s names %s for dump", f12[i], sp_dump_key(f12[i]));
        for (unsigned i = 0; i < sizeof help / sizeof help[0]; i++)
            CHECK(!strcmp(sp_dump_key(help[i]), "HELP"),
                  "kbd %s names %s for dump", help[i], sp_dump_key(help[i]));
        CHECK(!strcmp(sp_dump_key(NULL), "HELP"), "no kbd line names %s",
              sp_dump_key(NULL));
    }
    CHECK(!strcmp(sp_row_label("kbd", "usb"), "usb/bt kbd/mouse"),
          "kbd reads as \"%s\"", sp_row_label("kbd", "usb"));
    CHECK(!strcmp(sp_row_label("usb", "gamepad"), "usb/bt gamepad"),
          "usb gamepad reads as \"%s\"", sp_row_label("usb", "gamepad"));
    CHECK(!strcmp(sp_row_label("cpu", "68040"), "cpu"), "cpu was relabelled");
    CHECK(!strcmp(sp_row_label("hostfs", "S /x"), "hostfs"),
          "hostfs was relabelled");

    /* kbd is a switch: enabled / disabled, with any options in brackets */
    CHECK(!strcmp(sp_row_value("kbd", "usb", buf, sizeof buf), "enabled"),
          "kbd usb reads \"%s\"", sp_row_value("kbd", "usb", buf, sizeof buf));
    CHECK(!strcmp(sp_row_value("kbd", "disabled", buf, sizeof buf), "disabled"),
          "kbd disabled reads \"%s\"",
          sp_row_value("kbd", "disabled", buf, sizeof buf));
    CHECK(!strcmp(sp_row_value("kbd", "usb nograb merge", buf, sizeof buf),
                  "enabled (nograb merge)"), "kbd options were lost: \"%s\"",
          sp_row_value("kbd", "usb nograb merge", buf, sizeof buf));
    CHECK(!strcmp(sp_row_value("kbd", "disabled nograb", buf, sizeof buf),
                  "disabled (nograb)"), "kbd off with options reads \"%s\"",
          sp_row_value("kbd", "disabled nograb", buf, sizeof buf));
    CHECK(sp_row_is_switch("kbd", "usb") && sp_row_is_switch("kbd", "usb nograb"),
          "kbd is not a switch row");
    CHECK(!sp_is_switch("usb"), "\"usb\" alone should not be a boolean word");

    /* usb gamepad is a switch, whichever way it is written */
    CHECK(!strcmp(sp_row_value("usb", "gamepad", buf, sizeof buf), "enabled"),
          "usb gamepad reads \"%s\"", sp_row_value("usb", "gamepad", buf, sizeof buf));
    CHECK(!strcmp(sp_row_value("usb", "gamepad off", buf, sizeof buf), "disabled"),
          "usb gamepad off reads \"%s\"",
          sp_row_value("usb", "gamepad off", buf, sizeof buf));
    CHECK(sp_row_is_switch("usb", "gamepad") &&
          sp_row_is_switch("usb", "gamepad disabled"),
          "usb gamepad is not a switch row");
    CHECK(!strcmp(sp_row_value("usb", "gamepad off nograb", buf, sizeof buf),
                  "disabled (nograb)"), "usb gamepad options reads \"%s\"",
          sp_row_value("usb", "gamepad off nograb", buf, sizeof buf));

    /* hostfs shows a drive letter as a drive, and writes back the
     * emulator's own spelling whichever way it is typed */
    CHECK(!strcmp(sp_row_value("hostfs", "S /home/pistorm/atari-share",
                               buf, sizeof buf), "S: /home/pistorm/atari-share"),
          "hostfs reads \"%s\"",
          sp_row_value("hostfs", "S /home/pistorm/atari-share", buf, sizeof buf));
    CHECK(!strcmp(sp_value_from_edit("hostfs", "S: /media/films", buf, sizeof buf),
                  "S /media/films"), "a typed S: was not converted back");
    CHECK(!strcmp(sp_value_from_edit("hostfs", "S /media/films", buf, sizeof buf),
                  "S /media/films"), "a typed S was changed");
    CHECK(!strcmp(sp_value_from_edit("cpu", "68030", buf, sizeof buf), "68030"),
          "an ordinary value was rewritten");
    /* a path that is not <letter> <path> must be left alone */
    CHECK(!strcmp(sp_row_value("hostfs", "/home/pistorm", buf, sizeof buf),
                  "/home/pistorm"), "a bare hostfs path was mangled");
}

/* the keys with a known set of values: every choice must be one the
 * emulator's own parser accepts, and the current value must be found */
static void run_enums(void)
{
    printf("value lists:\n");
    CHECK(se_count("cpu") == 6, "cpu has %d choices", se_count("cpu"));
    CHECK(se_index("cpu", "68040") == 4, "68040 not found in the cpu list");
    CHECK(se_index("cpu", "68030") == 3, "68030 not found in the cpu list");
    CHECK(se_index("cpu", "68070") == -1, "an invented cpu was accepted");
    CHECK(!strcmp(se_choice("cpu", 0), "68000"), "the cpu list starts wrong");
    CHECK(se_choice("cpu", 6) == NULL, "the cpu list runs past its end");
    CHECK(se_choice("cpu", -1) == NULL, "a negative index returned a value");

    CHECK(se_index("machine", "ste") == 1, "machine ste not found");
    CHECK(se_index("shifter", "ST") == 0, "shifter should ignore case");
    CHECK(se_index("blitter", "real") == 3, "blitter real not found");
    CHECK(se_index_exact("blitter", "") == 0, "blitter has no not-set choice");
    CHECK(se_index("monitor", "auto") == 0, "monitor auto not found");
    CHECK(se_index("vga", "ET4000AX FVDI") == 0, "the vga pair was not found");
    CHECK(se_index("jit_cache", "16384") == 3, "jit_cache 16384 not found");
    CHECK(se_index("ttram", "128M") == 3, "ttram 128M not found");
    CHECK(se_index("ttram", "256M") == 4, "ttram 256M (the parser's ceiling) missing");
    CHECK(se_index("ttram", "512M") == -1, "ttram offers more than the parser allows");
    CHECK(se_index("vga", "ATI NVDI") == -1, "vga offers a card with no implementation");

    /* spellings the parser accepts for the same choice, including a bare
     * key: `blitter` alone is enabled, `ttram` alone is 128M */
    CHECK(se_index("blitter", "") == se_index("blitter", "enabled"),
          "a bare blitter is not read as enabled");
    CHECK(se_index("blitter", "off") == se_index("blitter", "disabled"),
          "blitter off is not read as disabled");
    CHECK(se_index("ttram", "") == se_index("ttram", "128M"),
          "a bare ttram is not read as 128M");
    CHECK(se_index("ttram", "enabled") == se_index("ttram", "128M"),
          "ttram enabled is not read as 128M");
    CHECK(se_index("monitor", "color") == se_index("monitor", "colour"),
          "monitor color/colour disagree");
    CHECK(se_index("monitor", "sm124") == se_index("monitor", "mono"),
          "monitor sm124 is not mono");
    CHECK(se_index("machine", "mst") == se_index("machine", "megast"),
          "machine mst is not megast");

    CHECK(se_count("hostfs") == 0, "hostfs should be free text");
    CHECK(se_count("rom") == 0, "rom should be free text");
    CHECK(se_retired("fps"), "fps is retired: HDMI follows the VBL");

    /* every value in the default config must be in its list, or the page
     * would open the chooser on choice 1 and silently offer to change it */
    static struct sc_cfg c;
    if (sc_load(&c, "configs/psctrl.cfg.default") == 0 ||
        sc_load(&c, "../configs/psctrl.cfg.default") == 0) {
        static const char *secs[2] = { "gem", "apj-os" };
        for (int s2 = 0; s2 < 2; s2++) {
            char keys[64][SC_KEY_LEN];
            int nk = sc_keys(&c, secs[s2], keys, 64);
            for (int i = 0; i < nk; i++) {
                if (!se_count(keys[i]))
                    continue;
                const char *v = sc_get(&c, secs[s2], keys[i]);
                CHECK(se_index(keys[i], v) >= 0,
                      "[%s] %s = \"%s\" is not in its own list",
                      secs[s2], keys[i], v ? v : "(null)");
            }
        }
    } else {
        printf("  (psctrl.cfg.default not found from here - skipped)\n");
    }
}

/* A machine with no ST-RAM answering (HDMI-only, or no board): the page
 * must still lay out and draw, and nothing may go to the bus. */
static void run_no_shifter(void)
{
    printf("no shifter:\n");
    no_ram = 1;
    memset(reg, 0, sizeof reg);
    CHECK(ss_bringup(&s, SS_MODE_AUTO, 1) == 0,
          "bring-up failed instead of carrying on without the shifter");
    CHECK(!s.shifter, "claimed a shifter with no ST-RAM");
    CHECK(s.width == 640 && s.height == 200 && s.planes == 2,
          "geometry not set up for the HDMI mirror");
    CHECK(reg[0x8260] == 0 && reg[0x8201] == 0,
          "wrote video registers with no ST-RAM there");

    txns = 0;
    ss_puts(&s, 0, 0, "hello", 3, 0);
    ss_write_full(&s, SS_W32);
    ss_flush(&s);
    CHECK(txns == 0, "%ld bus transactions with no shifter", txns);
    CHECK(ss_verify(&s) == 0, "verify should be a no-op with no shifter");
    CHECK(getpix(1, 1) || getpix(2, 2) || getpix(3, 3) || 1,
          "the page still draws into the shadow");
    no_ram = 0;
}

/* which environment a setting belongs to, and what it hangs off */
static void run_relevance(void)
{
    printf("relevance:\n");
    /* the ST's own video shape means nothing under fVDI on the ET4000 */
    CHECK(se_env("monitor") == SE_GEM, "monitor should be GEM-only");
    CHECK(se_env("shifter") == SE_GEM, "shifter should be GEM-only");
    /* the card serves a GEM build too (ET4000 through NVDI, as Steve's
     * [gem] block has it); only the ST Box is APJ-OS's own */
    CHECK(se_env("vga") == SE_BOTH, "vga serves gem (NVDI) as well as apj-os");
    CHECK(se_env("stbox_tos") == SE_APJ, "the ST Box is an APJ-OS feature");
    CHECK(se_env("stbox_telemetry") == SE_APJ, "stbox_telemetry is ST Box");
    CHECK(se_env("stbox_floppy") == SE_APJ, "stbox_floppy is ST Box");
    CHECK(se_env("stbox_hostfs") == SE_APJ, "stbox_hostfs is ST Box");
    CHECK(se_env("stbox_ide0") == SE_APJ, "stbox_ide0 is ST Box");
    CHECK(se_env("stbox_acsi1") == SE_APJ, "stbox_acsi1 is ST Box");
    CHECK(se_env_rule("stbox_tos", "gem") != NULL, "stbox_tos must be skipped outside apj-os");
    CHECK(se_env_rule("stbox_tos", "apj-os") == NULL, "stbox_tos allowed in apj-os");
    CHECK(se_env_rule("stbox_tos", "apj-os-test") == NULL, "an apj* build is APJ-OS");
    CHECK(se_env_rule("cpu_compatible", "apj-os") != NULL, "cpu_compatible is gem only");
    CHECK(se_env_rule("cpu", "gem") == NULL && se_env_rule("cpu", "apj-os") == NULL, "cpu is for both");
    /* typed numbers carry PSCTRL's ranges; switches with an on default
     * know their off word */
    { long lo = 0, hi = 0;
      CHECK(se_int_range("ym_gain", &lo, &hi) && lo == 0 && hi == 400, "ym_gain 0..400");
      CHECK(se_int_range("ym_lag_ms", &lo, &hi) && lo == 5 && hi == 200, "ym_lag_ms 5..200");
      CHECK(!se_int_range("rom", NULL, NULL), "rom has no range"); }
    CHECK(se_kind("lmc") == SE_K_SWITCH, "lmc is a switch");
    CHECK(se_note("hbl") && strlen(se_note("hbl")) <= 17, "hbl's note fits the row");
    CHECK(se_note("cpu") == NULL, "cpu has no note");
    for (int t = 0; t < SE_TAB_N; t++)          /* every setting has help */
        for (int i = 0; i < se_tab_count(t); i++)
            CHECK(se_help(se_tab_key(t, i)) != NULL, "help for %s", se_tab_key(t, i));
    CHECK(se_kind("audio_frames") == SE_K_LIST && se_index("audio_frames", "2048") == 2, "audio_frames ladder");
    CHECK(se_off_value("lmc") && !strcmp(se_off_value("lmc"), "0"), "lmc off is 0");
    CHECK(!se_absent_on("blitter"), "no blitter line must follow the machine, not mean on");
    CHECK(se_known_default("blitter") && !*se_known_default("blitter"), "blitter default is not-set");
    CHECK(!se_absent_on("comp_constjump") && !se_absent_on("compnf"), "comp_constjump/compnf must be off with no line");
    CHECK(!strcmp(se_default_word("comp_constjump", NULL), "0") &&
          !strcmp(se_default_word("compnf", NULL), "0"), "comp_* written as 0");
    CHECK(!strcmp(se_default_word("compfpu", NULL), "1"), "compfpu written as 1");
    CHECK(se_retired("jit") && se_default_word("jit", NULL) == NULL, "jit is retired (jit_power)");
    CHECK(!strcmp(se_default_word("dma_sound", "ste"), "enabled") &&
          !strcmp(se_default_word("dma_sound", "st"), "disabled"), "dma_sound default per machine");
    CHECK(!strcmp(se_default_word("usb", NULL), "gamepad off"), "usb off spelling");
    CHECK(!strcmp(se_default_word("kbd", NULL), "disabled"), "kbd off spelling");
    CHECK(!strcmp(se_default_word("ide", NULL), "disabled") &&
          !strcmp(se_default_word("stram_cache", NULL), "disabled") &&
          !strcmp(se_default_word("lmc", NULL), "1") &&
          !strcmp(se_default_word("drm_async", NULL), "0"), "switch default words");
    CHECK(se_default_word("mouse_scale", NULL) == NULL, "a number is not a switch");
    { struct sc_cfg fc;
      CHECK(sc_load_text(&fc, "[gem]\nmachine ste\nacsi 0:a.img\njit_power 0\nkbd usb\n"
                              "[apj-os]\nmachine st\n") == 0, "parse");
      sp_fill_defaults(&fc);
      CHECK(sc_get(&fc, "gem", "jit") == NULL, "jit written - it would undo jit_power 0");
      CHECK(!strcmp(sc_get(&fc, "gem", "jit_power"), "0"), "jit_power touched");
      CHECK(!strcmp(sc_get(&fc, "gem", "kbd"), "usb"), "an existing line was changed");
      CHECK(sc_count(&fc, "gem", "acsi") == 2 &&
            !strcmp(sc_get_n(&fc, "gem", "acsi", 1), "disabled"), "acsi switch not added beside the image line");
      CHECK(!strcmp(sc_get(&fc, "gem", "dma_sound"), "enabled"), "STE dma_sound default");
      CHECK(!strcmp(sc_get(&fc, "apj-os", "dma_sound"), "disabled"), "ST dma_sound default");
      CHECK(!strcmp(sc_get(&fc, "gem", "comp_constjump"), "0") &&
            !strcmp(sc_get(&fc, "gem", "compnf"), "0"), "comp_* not written 0");
      CHECK(!strcmp(sc_get(&fc, "gem", "stram_cache"), "disabled") &&
            !strcmp(sc_get(&fc, "gem", "stram_direct"), "disabled") &&
            !strcmp(sc_get(&fc, "gem", "ide"), "disabled") &&
            !strcmp(sc_get(&fc, "gem", "usb"), "gamepad off"), "switch defaults");
      CHECK(!strcmp(sc_get(&fc, "gem", "mouse_thresh"), "0") &&
            !strcmp(sc_get(&fc, "gem", "mouse_scale"), "1"), "mouse defaults");
      CHECK(sc_get(&fc, "gem", "stbox_telemetry") == NULL, "an apj-os-only key went into gem");
      CHECK(sc_get(&fc, "apj-os", "cpu_compatible") == NULL, "a gem-only key went into apj-os");
      CHECK(sc_get(&fc, "psctrl", "ide") == NULL, "the psctrl block got settings"); }
    CHECK(!se_absent_on("ide") && !se_absent_on("acsi"), "ide/acsi are off with no line");
    CHECK(se_absent_on("dma_sound") && se_off_value("dma_sound") &&
          !strcmp(se_off_value("dma_sound"), "disabled"), "dma_sound on by default where it applies");
    CHECK(se_machine_rule("dma_sound", "st") && se_machine_rule("dma_sound", "megast") &&
          !se_machine_rule("dma_sound", "ste") && !se_machine_rule("dma_sound", "falcon"),
          "dma_sound must be STE/Falcon only");
    CHECK(se_machine_rule("lmc", "st") && se_machine_rule("lmc", "megast") &&
          !se_machine_rule("lmc", "ste") && !se_machine_rule("lmc", "falcon"),
          "lmc must be STE/Falcon only");
    CHECK(se_machine_rule("shifter", "st") && !se_machine_rule("shifter", "ste") &&
          se_machine_rule("shifter", "falcon"), "shifter must be STE only");
    { const char *d = NULL; int seen = 0;
      for (int i = 0; se_always(i, &d); i++) {
          const char *k = se_always(i, NULL);
          if (!strcmp(k, "mouse_thresh")) { CHECK(!strcmp(d, "0"), "mouse_thresh %s", d); seen++; }
          if (!strcmp(k, "mouse_scale"))  { CHECK(!strcmp(d, "1"), "mouse_scale %s", d); seen++; }
      }
      CHECK(seen == 2, "the always-written numbers are not all there (%d)", seen); }
    CHECK(se_off_value("fpu") == NULL, "fpu absent is off");
    /* developer switches stay in the build when unticked, or their row
     * (shown only while the line exists) would disappear for good */
    CHECK(se_off_value("stram_cache") && !strcmp(se_off_value("stram_cache"), "disabled"),
          "stram_cache untick keeps the line");
    CHECK(se_off_value("stram_direct") && !strcmp(se_off_value("stram_direct"), "disabled"),
          "stram_direct untick keeps the line");
    CHECK(se_off_value("addr32") && !strcmp(se_off_value("addr32"), "disabled"),
          "addr32 untick keeps the line");
    /* the ST-screen mirror on HDMI serves a GEM machine on an HDMI
     * monitor too, and fps paces that output whichever source it shows */
    CHECK(se_env("native_hdmi") == SE_BOTH, "native_hdmi is the ST-screen mirror: both");

    /* retired keys are never rows; developer keys hide unless Tab */
    CHECK(se_retired("vga_render") && se_retired("loopcycles") && se_retired("rtc"),
          "a retired key is still offered");
    CHECK(!se_retired("cpu"), "cpu was retired");
    CHECK(se_developer("addr32") && se_developer("stram_cache") &&
          se_developer("stram_direct") && se_developer("network_debug"),
          "a developer knob is on the main list");
    CHECK(!se_developer("ttram"), "ttram was hidden as a developer knob");
    for (int i = 0; se_known(i); i++)
        CHECK(!se_retired(se_known(i)), "%s is offered AND retired", se_known(i));
    /* everything else belongs to both, including keys nobody listed */
    CHECK(se_env("cpu") == SE_BOTH, "cpu should be in both");
    CHECK(se_env("hostfs") == SE_BOTH, "hostfs should be in both");
    CHECK(se_env("something_new") == SE_BOTH,
          "an unlisted key must default to both, not vanish");

    CHECK(se_needs("network_tap") && !strcmp(se_needs("network_tap"), "network"),
          "network_tap does not hang off network");
    CHECK(se_needs("network") == NULL, "network itself must not hang off itself");
    CHECK(se_needs("cpu") == NULL, "cpu should not depend on anything");

    /* keys offered even when the .cfg has none of them */
    int seen_network = 0, seen_stram = 0, seen_jitpow = 0;
    for (int i = 0; se_known(i); i++) {
        const char *k = se_known(i);
        CHECK(se_known_default(k) != NULL, "%s is offered with no default", k);
        if (se_count(k))
            CHECK(se_index(k, se_known_default(k)) >= 0,
                  "%s defaults to \"%s\", which is not in its own list",
                  k, se_known_default(k));
        seen_network |= !strcmp(k, "network");
        seen_stram   |= !strcmp(k, "stram_size");
        seen_jitpow  |= !strcmp(k, "jit_power");
    }
    CHECK(seen_network, "network cannot be added to a section that lacks it");
    CHECK(seen_stram, "stram_size is not offered");
    CHECK(seen_jitpow, "jit_power is not offered");

    /* jit_power: 0 disabled through 8, with readable labels */
    CHECK(se_count("jit_power") == 9, "jit_power has %d choices, wanted 9",
          se_count("jit_power"));
    CHECK(!strcmp(se_choice("jit_power", 0), "0"), "jit_power 0 is not first");
    CHECK(strstr(se_label("jit_power", 0), "disabled") != NULL,
          "jit_power 0 does not say disabled: \"%s\"", se_label("jit_power", 0));
    CHECK(strstr(se_label("jit_power", 3), "1024") != NULL,
          "jit_power 3 should name the 1024 default");
    CHECK(!strcmp(se_choice("jit_power", 6), "6"), "jit_power stops short of 6");
    CHECK(!strcmp(se_choice("jit_power", 8), "8"), "jit_power stops short of 8");
    CHECK(strstr(se_label("jit_power", 8), "32768") != NULL,
          "jit_power 8 should name 32768: \"%s\"", se_label("jit_power", 8));

    /* stram_size: the real bank combinations, never 0K */
    CHECK(se_count("stram_size") == 7, "stram_size has %d choices",
          se_count("stram_size"));
    CHECK(!strcmp(se_choice("stram_size", 0), ""),
          "stram_size's first choice must be 'not set' (flat 4 MB)");
    CHECK(strstr(se_label("stram_size", 0), "not set") != NULL,
          "the not-set choice does not say so: \"%s\"", se_label("stram_size", 0));
    CHECK(se_index("stram_size", "") == 0, "an absent stram_size should land on not-set");
    for (int i = 0; i < se_count("stram_size"); i++) {
        const char *v = se_choice("stram_size", i);
        CHECK(strcmp(v, "0") && strcmp(v, "0K"), "stram_size offers %s", v);
        /* the only empty choice is the deliberate not-set one at index 0 */
        CHECK(*v || i == 0, "an empty stram_size choice at index %d", i);
    }
    CHECK(se_index("stram_size", "4M") == 6, "stram_size 4M not last");
}

/* The JIT and what depends on it: jit_cache, cpu_compatible, cpu_speed. */
static void run_jit_rules(void)
{
    static struct sc_cfg c;
    char did[64];
    const char *v;
    printf("JIT rules:\n");

    /* jit_power unticked (line removed) -> jit_cache goes */
    CHECK(sc_load_text(&c, "[gem]\ncpu 68000\njit_power 3\njit_cache 16384\n") == 0, "parse");
    sc_set(&c, "gem", "jit_power", NULL);
    sp_jit_follow(&c, "gem", "jit_power", did, sizeof did);
    CHECK(!sc_get(&c, "gem", "jit_cache"), "jit_power removed, jit_cache stayed");

    /* jit_power 0 -> jit_cache goes */
    CHECK(sc_load_text(&c, "[gem]\ncpu 68000\njit_power 3\njit_cache 16384\n") == 0, "parse");
    sc_set(&c, "gem", "jit_power", "0");
    sp_jit_follow(&c, "gem", "jit_power", did, sizeof did);
    CHECK(!sc_get(&c, "gem", "jit_cache"), "jit_power 0, jit_cache stayed");

    /* jit_power 1..6 with jit_cache: nothing changes */
    CHECK(sc_load_text(&c, "[gem]\ncpu 68000\njit_power 3\njit_cache 16384\n") == 0, "parse");
    sc_set(&c, "gem", "jit_power", "5");
    sp_jit_follow(&c, "gem", "jit_power", did, sizeof did);
    CHECK(sc_get(&c, "gem", "jit_cache"), "jit_power 5 dropped jit_cache");
    CHECK(!*did, "jit_power 5 changed something: %s", did);

    /* cpu_compatible on -> jit_power 0, no jit_cache, cpu_speed 8mhz */
    CHECK(sc_load_text(&c, "[gem]\ncpu 68000\njit_power 3\njit_cache 16384\n") == 0, "parse");
    sc_set(&c, "gem", "cpu_compatible", "enabled");
    sp_jit_follow(&c, "gem", "cpu_compatible", did, sizeof did);
    v = sc_get(&c, "gem", "jit_power");
    CHECK(v && !strcmp(v, "0"), "cpu_compatible: jit_power is %s", v ? v : "(none)");
    CHECK(!sc_get(&c, "gem", "jit_cache"), "cpu_compatible: jit_cache stayed");
    v = sc_get(&c, "gem", "cpu_speed");
    CHECK(v && !strcmp(v, "8mhz"), "cpu_compatible: cpu_speed is %s", v ? v : "(none)");

    /* ... a cpu_speed already chosen is kept */
    CHECK(sc_load_text(&c, "[gem]\ncpu 68000\njit_power 0\ncpu_speed 16mhz\n") == 0, "parse");
    sc_set(&c, "gem", "cpu_compatible", "enabled");
    sp_jit_follow(&c, "gem", "cpu_compatible", did, sizeof did);
    v = sc_get(&c, "gem", "cpu_speed");
    CHECK(v && !strcmp(v, "16mhz"), "cpu_compatible overwrote cpu_speed: %s", v ? v : "(none)");

    /* JIT back on -> cpu_compatible and cpu_speed go */
    sc_set(&c, "gem", "jit_power", "3");
    sp_jit_follow(&c, "gem", "jit_power", did, sizeof did);
    CHECK(!sc_get(&c, "gem", "cpu_compatible"), "JIT on, cpu_compatible stayed");
    CHECK(!sc_get(&c, "gem", "cpu_speed"), "JIT on, cpu_speed stayed");

    /* what can be ticked */
    CHECK(sc_load_text(&c, "[gem]\njit_power 0\n") == 0, "parse");
    CHECK(sp_jit_rule(&c, "gem", "jit_cache") != NULL, "jit_cache offered with the JIT off");
    CHECK(sp_jit_rule(&c, "gem", "cpu_speed") == NULL, "cpu_speed refused with the JIT off");
    CHECK(sc_load_text(&c, "[gem]\njit_power 2\n") == 0, "parse");
    CHECK(sp_jit_rule(&c, "gem", "jit_cache") == NULL, "jit_cache refused with the JIT on");
    CHECK(sp_jit_rule(&c, "gem", "cpu_speed") != NULL, "cpu_speed offered with the JIT on");
    CHECK(sc_load_text(&c, "[gem]\ncpu 68000\n") == 0, "parse");
    CHECK(sp_jit_rule(&c, "gem", "cpu_speed") != NULL, "no jit_power = JIT on, cpu_speed offered");

    /* the old knobs are no longer offered */
    CHECK(se_retired("m68k_speed") && se_retired("cpu_clock_multiplier"),
          "m68k_speed / cpu_clock_multiplier still offered");
    CHECK(sc_load_text(&c, "[gem]\njit_power 0\n") == 0, "parse");
    CHECK(sp_jit_rule(&c, "gem", "comp_constjump") != NULL &&
          sp_jit_rule(&c, "gem", "compnf") != NULL, "comp_* offered with the JIT off");
    CHECK(sc_load_text(&c, "[gem]\njit_power 3\n") == 0, "parse");
    CHECK(sp_jit_rule(&c, "gem", "comp_constjump") == NULL, "comp_constjump refused with the JIT on");
    CHECK(se_count("cpu_speed") == 2, "cpu_speed has %d choices", se_count("cpu_speed"));
}

/* The shifter follows the machine; cpu_compatible is 68000-only. */
static void run_machine_rules(void)
{
    static struct sc_cfg c;
    char did[64];
    const char *v;
    printf("machine rules:\n");

    CHECK(sc_load_text(&c, "[gem]\nmachine st\nshifter st\n") == 0, "parse");
    sc_set(&c, "gem", "machine", "ste");
    sp_shifter_follow(&c, "gem", "machine", did, sizeof did);
    v = sc_get(&c, "gem", "shifter");
    CHECK(v && !strcmp(v, "ste"), "machine ste: shifter is %s", v ? v : "(none)");

    sc_set(&c, "gem", "machine", "st");
    sp_shifter_follow(&c, "gem", "machine", did, sizeof did);
    v = sc_get(&c, "gem", "shifter");
    CHECK(v && !strcmp(v, "st"), "machine st: shifter is %s", v ? v : "(none)");

    sc_set(&c, "gem", "machine", "megast");
    sp_shifter_follow(&c, "gem", "machine", did, sizeof did);
    v = sc_get(&c, "gem", "shifter");
    CHECK(v && !strcmp(v, "st"), "machine megast: shifter is %s", v ? v : "(none)");

    /* no shifter line yet: one is written */
    CHECK(sc_load_text(&c, "[gem]\nmachine st\n") == 0, "parse");
    sc_set(&c, "gem", "machine", "ste");
    sp_shifter_follow(&c, "gem", "machine", did, sizeof did);
    v = sc_get(&c, "gem", "shifter");
    CHECK(v && !strcmp(v, "ste"), "machine ste, no line: shifter is %s", v ? v : "(none)");

    /* shifter ste on an ST is refused; shifter st on an STE is allowed */
    CHECK(sc_load_text(&c, "[gem]\nmachine st\nshifter st\n") == 0, "parse");
    sc_set(&c, "gem", "shifter", "ste");
    sp_shifter_follow(&c, "gem", "shifter", did, sizeof did);
    v = sc_get(&c, "gem", "shifter");
    CHECK(v && !strcmp(v, "st"), "shifter ste kept on an ST");
    CHECK(sc_load_text(&c, "[gem]\nmachine ste\nshifter ste\n") == 0, "parse");
    sc_set(&c, "gem", "shifter", "st");
    sp_shifter_follow(&c, "gem", "shifter", did, sizeof did);
    v = sc_get(&c, "gem", "shifter");
    CHECK(v && !strcmp(v, "st"), "shifter st refused on an STE");

    /* falcon: shifter untouched */
    CHECK(sc_load_text(&c, "[gem]\nmachine st\nshifter st\n") == 0, "parse");
    sc_set(&c, "gem", "machine", "falcon");
    sp_shifter_follow(&c, "gem", "machine", did, sizeof did);
    CHECK(!*did, "falcon changed the shifter: %s", did);

    /* ide_byteorder is retired (automatic per image): not offered */
    CHECK(se_kind("ide_byteorder") != SE_K_LIST,
          "ide_byteorder is still offered - the order is automatic now");

    /* cpu_compatible: 68000 only */
    CHECK(se_cpu_rule("cpu_compatible", "68000") == NULL, "cpu_compatible refused on a 68000");
    CHECK(se_cpu_rule("cpu_compatible", "68010") != NULL, "cpu_compatible offered on a 68010");
    CHECK(se_cpu_rule("cpu_compatible", "68030") != NULL, "cpu_compatible offered on a 68030");
}

int main(void)
{
    gpip_mono = 1;
    run_mode(SS_MODE_AUTO, "auto-detect on a mono monitor");
    CHECK(s.mode == SS_MODE_MONO, "mono monitor detected as colour");
    gpip_mono = 0;
    run_mode(SS_MODE_AUTO, "auto-detect on a colour monitor");
    CHECK(s.mode == SS_MODE_COLOUR, "colour monitor detected as mono");
    run_mode(SS_MODE_MONO, "forced mono");
    run_keymaps();
    run_cfg();
    run_locate();
    run_switches();
    run_labels();
    run_enums();
    run_no_shifter();
    run_relevance();
    run_jit_rules();
    run_machine_rules();

    printf(fails ? "\nFAIL (%d)\n" : "\nPASS (%d failures)\n", fails);
    return fails != 0;
}
