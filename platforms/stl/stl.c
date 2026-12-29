/*
 * stl.c - STL, the ST Launcher (phase 0).
 *
 * Started by run-pistorm.sh in place of the setup page. Halts the 68k,
 * brings the real Shifter up (medium resolution on a colour monitor, high
 * on a mono one), and shows the desktop: an icon for every psctrl.cfg
 * build, a details panel, the taskbar with its start menu, the clock and
 * the Pi's temperature. Launching a build writes its name to
 * /run/stl-launch and exits 44; run-pistorm.sh starts it and brings
 * STL back when it ends.
 *
 *   sudo ./stl [--config FILE] [--safe] [--mono|--colour] [--hdmi]
 *
 * Exit codes (run-pistorm.sh): 44 launch, 42 start STL again (also
 * after the ST's reset button or a power loss), 43 shut the Pi down,
 * 0 leave to the console.
 *
 * Host test (no board, any Linux):
 *   make stl-host && ./stl-host --config configs/psctrl.cfg.default \
 *        --shot out.ppm [--mono] [--keys "rrd"]
 * draws the desktop into out.ppm after the keys (r l u d = arrows,
 * e = Enter, m = start menu, s = shut down dialog, x = Esc) and exits.
 */
#include <ctype.h>
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "stl.h"
#include "stl_input.h"
#include "setup_cfg.h"
#include "setup_hdmi.h"
#include "stl_settings.h"
#include "stl_files.h"
#include "stl_view.h"
#include "stl_net.h"
#include "stl_prefs.h"
#include "stl_bt.h"
#include "stl_map.h"
#include "native_probe.h"
#include "gpio/ps_protocol.h"
#include "gpio/bus_lock.h"

extern uint8_t fc;

/* ---- state ---------------------------------------------------------- */

static struct ss_screen ss;
static struct sc_cfg cfg;
static char cfg_path[512];

static struct env envs[MAX_ENV];
static int nenv, sel;

static int safe_mode, no_board, hdmi_on, hdmi_only, h12, mdy;
static int menu_open, menu_sel;
enum { DLG_NONE, DLG_SHUTDOWN, DLG_MESSAGE, DLG_NAME, DLG_DELETE };
static int name_rename;                       /* DLG_NAME: rename name_from    */
static void name_slug(const char *in, char *out, size_t n);
static int dlg, dlg_sel;
static char dlg_text[2][64];
static char name_buf[24];                     /* DLG_NAME: what is typed - the
                                                 name as shown, case kept   */
static char name_sec[SC_SEC_LEN];             /* its section: name_buf slugged */
static char name_from[SC_SEC_LEN];            /* "" = new and empty, else copy */
static char name_err[64];

static int autolaunch = -1, countdown_s;      /* index, seconds left */

static int mx = 320, my = 100;                 /* pointer, physical px */
static int mrem_x, mrem_y;
static int usb_speed = 100;     /* [psctrl] stl_mouse_speed, percent */
static int buttons_prev;
#define BOUNCE_S 0.06                          /* a press this soon after a */
static double btn_up_t[2] = { -1.0, -1.0 };    /* release is switch bounce  */
static double last_click_t;
static int last_click_env = -1;

static char cpld_text[32] = "-";
static int temp_c10 = -1;
static char clock_s[16], date_s[16];
static int clock_x = AW, date_x = AW, temp_x = AW;  /* where the taskbar drew them */
static int fahr;                                /* [psctrl] temp f */
static int throttled = -1, thr_x = AW, thr_w;   /* get_throttled, its place */

/* HDMI-only colour (setup_hdmi.c tints): the Shifter has no pen to spare */
#define RGB_GOOD 0x16A34A                       /* green: OK                */
#define RGB_BAD  0xDC2626                       /* red:   UV, TEMP          */
static struct sh_tint tints[SH_MAX_TINT];
static int ntint;
static void add_tint(int x, int y, int w, int h, int c, uint32_t rgb)
{
    if (ntint >= SH_MAX_TINT)
        return;
    int m = g_mono() ? 2 : 1;                   /* mono rows are doubled     */
    tints[ntint++] = (struct sh_tint){ x, y * m, w, h * m, g_pen(c), rgb };
}

/* the four conditions, short as the taskbar shows them */
static const char *const thr_code[4] = { "UV", "CAP", "THR", "TEMP" };
static const char *const thr_name[4] = {
    "under-voltage", "ARM frequency capped", "throttled", "soft temperature limit",
};

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int phys_h(void) { return g_mono() ? 400 : 200; }
static int log_y(int py) { return g_mono() ? py / 2 : py; }

/* ---- layout --------------------------------------------------------- */

#define BAR_Y     188
#define BAR_H     12
#define START_W   72
#define CELL_W    80
#define CELL_H    40
#define GRID_X    0
#define GRID_Y    8
#define GRID_COLS 4                     /* new icons fill these columns first */
#define DESK_COLS 8                     /* where icons can be dragged to      */
#define DESK_ROWS 4
#define CELL_STEP 78                    /* 8 across: the last label stays on */
#define PANEL_W   280
#define MENU_W    208
#define ROW_H     10
#define STRIP_H   11                    /* the selected build, above the bar */
#define STRIP_Y   (BAR_Y - STRIP_H)

static void cell_xy(int col, int row, int *x, int *y)
{
    *x = GRID_X + 8 + col * CELL_STEP;
    *y = GRID_Y + row * CELL_H;
}

/* ---- icon places ---------------------------------------------------- */
/* Each icon has a cell on an 8 x 4 desktop grid. One dragged there keeps
 * it (`stl_icon col,row` in its own section, so a rename, a duplicate and
 * a delete carry it); the rest fill the free cells of the first four
 * columns in order, then any free cell - the old 4-across layout until
 * something is moved. A cell claimed twice (a duplicate) goes to the
 * first; the second is placed as a new one. */
static void place_icons(void)
{
    static char used[DESK_ROWS][DESK_COLS];
    memset(used, 0, sizeof used);
    for (int i = 0; i < nenv; i++) {
        struct env *e = &envs[i];
        if (e->col >= 0 && e->col < DESK_COLS && e->row >= 0 && e->row < DESK_ROWS &&
            !used[e->row][e->col])
            used[e->row][e->col] = 1;
        else
            e->col = e->row = -1;
    }
    for (int i = 0; i < nenv; i++) {
        struct env *e = &envs[i];
        for (int pass = 0; pass < 2 && e->col < 0; pass++)
            for (int k = 0; k < DESK_ROWS * DESK_COLS && e->col < 0; k++) {
                int ncol = pass ? DESK_COLS : GRID_COLS;
                if (!pass && k >= DESK_ROWS * GRID_COLS)
                    break;
                int c = k % ncol, r = k / ncol;
                if (r < DESK_ROWS && !used[r][c]) {
                    used[r][c] = 1;
                    e->col = c;
                    e->row = r;
                }
            }
    }
}

static void cell_rect(int i, int *x, int *y)
{
    cell_xy(envs[i].col, envs[i].row, x, y);
}

static int env_at(int col, int row)
{
    for (int i = 0; i < nenv; i++)
        if (envs[i].col == col && envs[i].row == row)
            return i;
    return -1;
}

/* the arrows: the nearest icon that way */
static int icon_toward(int from, int dc, int dr)
{
    int best = -1, bd = 1 << 30;
    for (int i = 0; i < nenv; i++) {
        if (i == from) continue;
        int c = envs[i].col - envs[from].col, r = envs[i].row - envs[from].row;
        int along = dc ? c * dc : r * dr, across = dc ? r : c;
        if (along <= 0) continue;
        int d = along * along * 4 + across * across * 16;   /* straight on first */
        if (d < bd) { bd = d; best = i; }
    }
    return best < 0 ? from : best;
}

/* start menu rows: New environment..., a separator, then Restart /
 * Console / Shut down */
enum { MI_FILES = 0, MI_NEW, MI_STATUS, MI_HDMI, MI_PREFS, MI_MACHINE, MI_BT, MI_MAP, MI_RESTART,
       MI_CONSOLE, MI_SHUTDOWN, MI_NSYS };
static const char *const sys_label[MI_NSYS] = {
    "Files...", "New environment...", "Pi status...", "HDMI display",
    "STL settings...", "My Machine...", "Bluetooth...", "Pad mappings...",
    "Restart STL",
    "Exit to console", "Shut down...",
};
static int menu_rows(void) { return MI_NSYS; }
static int menu_h(void)    { return 14 + menu_rows() * ROW_H + 10; }
static int menu_y(void)    { return BAR_Y - menu_h(); }
static int menu_row_y(int r)
{
    return menu_y() + 14 + r * ROW_H + (r >= MI_RESTART ? 4 : 0);
}

/* ---- drawing -------------------------------------------------------- */

static void draw_button(int x, int y, int w, const char *label, int hot)
{
    g_fill(x, y, w, 12, hot ? C_ACCENT : C_FACE);
    g_frame(x, y, w, 12, C_TEXT);
    g_text(x + (w - g_text_w(label)) / 2, y + 2, label, hot ? C_WHITE : C_TEXT);
}

/* a window: title bar in accent, white body, black frame */
static void draw_window(int x, int y, int w, int h, const char *title)
{
    g_fill(x + 2, y + 1, w, h, C_TEXT);                 /* shadow */
    g_fill(x, y, w, h, C_WHITE);
    g_fill(x, y, w, 11, C_ACCENT);
    g_frame(x, y, w, h, C_TEXT);
    g_textn(x + 6, y + 2, title, (w - 12) / 8, C_WHITE);
}

/* a drag in progress: the icon follows the pointer, a frame shows the
 * cell it will land in (drag_* below, set by the mouse code) */
static int drag_i = -1, drag_on, drag_px, drag_py, drag_ox, drag_oy, drag_sx, drag_sy;

static void drop_cell(int px, int py, int *col, int *row)
{
    int c = (px - drag_ox - GRID_X - 8 + CELL_STEP / 2) / CELL_STEP;
    int r = (py - drag_oy - GRID_Y + CELL_H / 2) / CELL_H;
    *col = c < 0 ? 0 : c >= DESK_COLS ? DESK_COLS - 1 : c;
    *row = r < 0 ? 0 : r >= DESK_ROWS ? DESK_ROWS - 1 : r;
}

/* the drop: the icon takes the cell (one there swaps to where it came
 * from), and every icon's place is written, so none moves by itself when
 * the others' order changes */
static void icon_drop(void)
{
    int c, r;
    drop_cell(drag_px, drag_py, &c, &r);
    struct env *e = &envs[drag_i];
    if (c == e->col && r == e->row)
        return;
    int other = env_at(c, r);
    if (other >= 0) {
        envs[other].col = e->col;
        envs[other].row = e->row;
    }
    e->col = c;
    e->row = r;
    for (int i = 0; i < nenv; i++) {
        char v[16];
        snprintf(v, sizeof v, "%d,%d", envs[i].col, envs[i].row);
        sc_set(&cfg, envs[i].sec, "stl_icon", v);
    }
    if (sc_save(&cfg, cfg_path) != 0)
        fprintf(stderr, "[STL] icon places: cannot save %s\n", cfg_path);
}

/* the pointer moved with the left button down: a drag starts 4 px from
 * the press. 1 = redraw */
static int drag_motion(int x, int y)
{
    if (drag_i < 0)
        return 0;
    drag_px = x;
    drag_py = y;
    if (!drag_on && (abs(x - drag_sx) > 3 || abs(y - drag_sy) > 3)) {
        drag_on = 1;
        last_click_env = -1;                /* a drop is not half a double-click */
    }
    return drag_on;
}

/* the left button released: a drag drops. 1 = redraw */
static int drag_release(int x, int y)
{
    int was = drag_on && drag_i >= 0 && drag_i < nenv;
    if (was) {
        drag_px = x;
        drag_py = y;
        icon_drop();
    }
    drag_on = 0;
    drag_i = -1;
    return was;
}

static void draw_one(int i, int x, int y, int on)
{
    if (on)
        g_fill(x + 18, y - 2, 44, 20, C_FACE);
    g_icon(x + 24, y, envs[i].kind);
    const char *t = envs[i].title;
    int chars = (int)strlen(t) > 10 ? 10 : (int)strlen(t);
    int tw = chars * 8, tx = x + (CELL_W - tw) / 2, ty = y + 22;
    if (tx < 0) tx = 0;
    if (tx + tw > AW) tx = AW - tw;
    if (g_mono()) {
        g_fill(tx - 2, ty - 1, tw + 4, 10, on ? C_TEXT : C_WHITE);
        g_textn(tx, ty, t, chars, on ? C_WHITE : C_TEXT);
    } else {
        if (on)
            g_fill(tx - 2, ty - 1, tw + 4, 10, C_WHITE);
        g_textn(tx, ty, t, chars, on ? C_TEXT : C_WHITE);
    }
}

static void draw_icons(void)
{
    for (int i = 0; i < nenv; i++) {
        int x, y;
        if (drag_on && i == drag_i)
            continue;                       /* drawn last, on the pointer */
        cell_rect(i, &x, &y);
        draw_one(i, x, y, i == sel && !menu_open);
    }
    if (drag_on && drag_i >= 0 && drag_i < nenv) {
        int c, r, x, y;
        drop_cell(drag_px, drag_py, &c, &r);
        cell_xy(c, r, &x, &y);
        g_frame(x + 8, y - 3, CELL_W - 16, CELL_H - 4, C_WHITE);   /* where it lands */
        g_frame(x + 9, y - 2, CELL_W - 18, CELL_H - 6, C_TEXT);
        draw_one(drag_i, drag_px - drag_ox, drag_py - drag_oy, 1);
    }
    if (nenv == 0) {
        g_fill(GRID_X, GRID_Y, 320, 22, C_WHITE);
        g_frame(GRID_X, GRID_Y, 320, 22, C_TEXT);
        g_text(GRID_X + 8, GRID_Y + 3, "No environments yet", C_TEXT);
        g_text(GRID_X + 8, GRID_Y + 12, "Start menu: New environment...", C_DIM);
    }
}

/* the selected build, one line along the bottom above the taskbar: its
 * name, then machine, memory, CPU, blitter, IDE, ACSI and screen, in that
 * order, as far as they fit whole (none is cut part-way) */
static const char *after_label(const char *l)       /* "Memory  4MB" -> "4MB" */
{
    while (*l && *l != ' ') l++;
    while (*l == ' ') l++;
    return l;
}

static void squeeze(char *d, size_t n, const char *l)  /* "IDE     on" -> "IDE on" */
{
    size_t k = 0;
    for (; *l && k + 1 < n; l++)
        if (*l != ' ' || (k && d[k - 1] != ' '))
            d[k++] = *l;
    d[k] = '\0';
}

static void draw_details(void)
{
    g_fill(0, STRIP_Y, AW, STRIP_H, C_WHITE);
    g_hline(0, STRIP_Y, AW, C_TEXT);
    if (nenv == 0)
        return;
    const struct env *e = &envs[sel];
    int x = 6, ty = STRIP_Y + 2, max = AW - 6;
    char t[48];
    snprintf(t, sizeof t, "%.24s:", e->title);
    g_text(x, ty, t, C_ACCENT);
    x += g_text_w(t) + 8;
    int first = x;
    for (int i = 0; i < 7; i++) {
        char item[64];
        if (i <= 2 || i == 6)                   /* machine, memory, CPU, screen */
            snprintf(item, sizeof item, "%s", after_label(e->line[i]));
        else                                    /* "Blitter none", "IDE on, x.img" */
            squeeze(item, sizeof item, e->line[i]);
        if (i == 0) {                           /* "emutos-aranym.rom": no .rom */
            char *dot = strrchr(item, '.');
            if (dot && !strcasecmp(dot, ".rom"))
                *dot = '\0';
        }
        if (!item[0])
            continue;
        int w = g_text_w(item), sep = x > first ? 3 * 8 : 0;
        if (x + sep + w > max)
            break;
        if (sep) {
            g_text(x + 8, ty, "|", C_DIM);
            x += sep;
        }
        g_text(x, ty, item, i == 2 && e->metal ? C_ACCENT : C_TEXT);
        x += w;
    }
}

static struct stl_hw hw;

/* The real machine, as the bus answered when STL started: what it is
 * and its TOS, ST-RAM, the blitter, IDE and ACSI, the monitor (the CPLD
 * firmware is in the taskbar) */
static int mach_open;                   /* My Machine, from the menu or F8 */

static void draw_machine(void)
{
    char l[6][48];
    int h = 11 + 6 * ROW_H + 6 + 16, x = (AW - PANEL_W) / 2, y = (STRIP_Y - h) / 2;
    const char *name = "-";
    if (hw.ok)
        name = !strcmp(hw.np.machine, "ste") ? "Atari STE" :
               !strcmp(hw.np.machine, "megast") ? "Atari Mega ST" : "Atari ST";
    if (hw.ok && hw.np.rom_base)
        snprintf(l[0], sizeof l[0], "Machine %s, TOS %X.%02X", name,
                 hw.np.tos_version >> 8, hw.np.tos_version & 0xFF);
    else
        snprintf(l[0], sizeof l[0], "Machine %s", name);
    if (ss.bank0)
        snprintf(l[1], sizeof l[1], "ST-RAM  %uK (%uK + %uK)",
                 (ss.bank0 + ss.bank1) >> 10, ss.bank0 >> 10, ss.bank1 >> 10);
    else
        snprintf(l[1], sizeof l[1], "ST-RAM  not answering");
    snprintf(l[2], sizeof l[2], "Blitter %s", !hw.ok ? "-" : hw.np.blitter ? "real chip" : "none");
    snprintf(l[5], sizeof l[5], "Monitor %s, %s",
             g_mono() ? "mono (640x400)" : "colour (640x200)",
             ss.hz50 ? "50 Hz" : "60 Hz");
    snprintf(l[3], sizeof l[3], "IDE     %s", !hw.ok ? "-" : hw.ide ? "interface present" : "none");
    if (!hw.ok || hw.acsi_unknown)
        snprintf(l[4], sizeof l[4], "ACSI    %s", hw.ok ? "not probed (IRQ held)" : "-");
    else if (!hw.acsi)
        snprintf(l[4], sizeof l[4], "ACSI    no devices");
    else {
        snprintf(l[4], sizeof l[4], "ACSI    ID");
        for (int id = 0; id < 8; id++)
            if (hw.acsi & (1u << id))
                snprintf(l[4] + strlen(l[4]), sizeof l[4] - strlen(l[4]), " %d", id);
    }
    draw_window(x, y, PANEL_W, h, "My Machine");
    for (int i = 0; i < 6; i++)
        g_textn(x + 8, y + 15 + i * ROW_H, l[i], (PANEL_W - 16) / 8, C_TEXT);
    draw_button(x + PANEL_W - 72, y + h - 16, 64, "OK", 1);
}

static void draw_taskbar(void)
{
    g_fill(0, BAR_Y, AW, BAR_H, C_FACE);
    g_hline(0, BAR_Y, AW, C_TEXT);
    /* start button */
    g_fill(0, BAR_Y + 1, START_W, BAR_H - 1, menu_open ? C_TEXT : C_ACCENT);
    g_fill(6, BAR_Y + 3, 4, 3, C_WHITE);                  /* the logo: 4 tiles */
    g_fill(12, BAR_Y + 3, 4, 3, C_WHITE);
    g_fill(6, BAR_Y + 7, 4, 3, C_WHITE);
    g_fill(12, BAR_Y + 7, 4, 3, C_WHITE);
    g_text(22, BAR_Y + 3, "STL", C_WHITE);

    int x = START_W + 10;
    if (safe_mode) {
        g_text(x, BAR_Y + 3, "SAFE MODE", C_ACCENT);
        x += 10 * 8;
    }
    /* the PiStorm's CPLD firmware, as it is named: FW 1.1b */
    char fw[40];
    snprintf(fw, sizeof fw, "FW %.30s", cpld_text);
    g_text(x, BAR_Y + 3, fw, C_TEXT);

    /* right to left: clock, date, temperature. The clock and the date
     * are buttons: a click flips 24/12 hour and day/month order */
    char t[16] = "";
    if (temp_c10 >= 0) {
        if (fahr) {                                 /* F = C * 9/5 + 32, 0.1 */
            int f10 = temp_c10 * 9 / 5 + 320;
            snprintf(t, sizeof t, "%d.%dF", f10 / 10, f10 % 10);
        } else
            snprintf(t, sizeof t, "%d.%dC", temp_c10 / 10, temp_c10 % 10);
    }
    clock_x = AW - 6 - g_text_w(clock_s);
    date_x = clock_x - 16 - g_text_w(date_s);
    temp_x = date_x - 16 - g_text_w(t);
    g_text(clock_x, BAR_Y + 3, clock_s, C_TEXT);
    g_text(date_x, BAR_Y + 3, date_s, C_TEXT);
    g_text(temp_x, BAR_Y + 3, t, C_TEXT);

    /* get_throttled, left of the temperature: "PI OK", or UV / TEMP when
     * the Pi is (or was, since boot) under-voltage or at the temperature
     * limit - a filled box while it is happening, plain text once it has
     * passed. Frequency capping and throttling alone are not shown here
     * (they follow from those two); a click lists everything. */
    thr_w = 0;
    ntint = 0;
    if (throttled < 0)
        return;
    int now = throttled & 0x9, past = (throttled >> 16) & 0x9;   /* UV, TEMP */
    int w = 0;
    if (!now && !past)
        w = g_text_w("PI OK");
    else
        for (int b = 0; b < 4; b++)
            if (((now | past) >> b) & 1)
                w += g_text_w(thr_code[b]) + 8;
    thr_x = temp_x - 16 - w;
    thr_w = w;
    if (!now && !past) {
        g_text(thr_x, BAR_Y + 3, "PI OK", C_DIM);
        add_tint(thr_x, BAR_Y + 2, w, 9, C_DIM, RGB_GOOD);          /* green */
        return;
    }
    int cx = thr_x;
    for (int b = 0; b < 4; b++) {
        if (!(((now | past) >> b) & 1))
            continue;
        int cw = g_text_w(thr_code[b]);
        /* red on HDMI (the Shifter's four pens have no red to spare) */
        if ((now >> b) & 1) {
            g_fill(cx - 3, BAR_Y + 2, cw + 6, BAR_H - 3, C_ACCENT);
            g_text(cx, BAR_Y + 3, thr_code[b], C_WHITE);
            add_tint(cx - 3, BAR_Y + 2, cw + 6, BAR_H - 3, C_ACCENT, RGB_BAD);
        } else {
            g_text(cx, BAR_Y + 3, thr_code[b], C_TEXT);
            add_tint(cx, BAR_Y + 2, cw, 9, C_TEXT, RGB_BAD);
        }
        cx += cw + 8;
    }
}

static void message(const char *a, const char *b);


/* [psctrl] clock 24|12 and date dmy|mdy, as the page writes them */
static void save_clock_keys(void)
{
    sc_set(&cfg, "psctrl", "clock", h12 ? "12" : "24");
    sc_set(&cfg, "psctrl", "date", mdy ? "mdy" : "dmy");
    sc_set(&cfg, "psctrl", "temp", fahr ? "f" : "c");
    if (!no_board && sc_save(&cfg, cfg_path) != 0)
        fprintf(stderr, "[STL] could not save %s\n", cfg_path);
    sys_clock(clock_s, sizeof clock_s, h12);
    sys_date(date_s, sizeof date_s, mdy);
}

/* the keys for the start menu's items, shown at the right of each */
static const char *const sys_key[MI_NSYS] = { "F3", "F4", "F5", "F6", "F7", "F8", "F9", "", "", "", "F10" };

static void draw_menu(void)
{
    int y = menu_y(), h = menu_h();
    g_fill(2, y + 1, MENU_W, h, C_TEXT);
    g_fill(0, y, MENU_W, h, C_WHITE);
    g_frame(0, y, MENU_W, h, C_TEXT);
    g_text(8, y + 3, "STL v" STL_VERSION, C_DIM);
    g_hline(4, y + 12, MENU_W - 8, C_DIM);
    for (int r = 0; r < menu_rows(); r++) {
        int ry = menu_row_y(r);
        int on = r == menu_sel;
        if (r == MI_RESTART)
            g_hline(4, ry - 3, MENU_W - 8, C_DIM);
        if (on)
            g_fill(4, ry - 1, MENU_W - 8, ROW_H, C_ACCENT);
        g_textn(12, ry, sys_label[r], (MENU_W - 24) / 8, on ? C_WHITE : C_TEXT);
        if (sys_key[r][0])                               /* its key, right */
            g_text(MENU_W - 12 - g_text_w(sys_key[r]), ry, sys_key[r], on ? C_WHITE : C_DIM);
        if (r == MI_HDMI)                                /* on / off / only */
            g_text(12 + g_text_w(sys_label[r]) + 8, ry,
                   hdmi_only ? "only" : hdmi_on ? "on" : "off", on ? C_WHITE : C_DIM);
    }
}

/* the right-click menu on an icon */
enum { CX_LAUNCH = 0, CX_SETTINGS, CX_RENAME, CX_DUP, CX_DELETE, CX_N };
static const char *const ctx_label[CX_N] = {
    "Launch", "Settings...", "Rename...", "Duplicate...", "Delete...",
};
static int ctx_open, ctx_x, ctx_y, ctx_sel;
#define CTX_W 128
static int ctx_h(void) { return CX_N * ROW_H + 6; }

static void draw_ctx(void)
{
    int h = ctx_h();
    g_fill(ctx_x + 2, ctx_y + 1, CTX_W, h, C_TEXT);
    g_fill(ctx_x, ctx_y, CTX_W, h, C_WHITE);
    g_frame(ctx_x, ctx_y, CTX_W, h, C_TEXT);
    for (int r = 0; r < CX_N; r++) {
        int ry = ctx_y + 3 + r * ROW_H;
        if (r == ctx_sel)
            g_fill(ctx_x + 4, ry - 1, CTX_W - 8, ROW_H, C_ACCENT);
        g_text(ctx_x + 12, ry, ctx_label[r], r == ctx_sel ? C_WHITE : C_TEXT);
    }
}

static void open_ctx(int x, int y)
{
    ctx_open = 1;
    ctx_sel = 0;
    ctx_x = x > AW - CTX_W - 4 ? AW - CTX_W - 4 : x;
    ctx_y = y > BAR_Y - ctx_h() - 2 ? BAR_Y - ctx_h() - 2 : y;
}

static void draw_dialog(void)
{
    if (dlg == DLG_NAME) {
        int w = 360, h = 62, x = (AW - w) / 2, y = (BAR_Y - h) / 2;
        char t[64], f[40];
        const char *shown = name_from;
        for (int i = 0; i < nenv; i++)
            if (!strcasecmp(envs[i].sec, name_from))
                shown = envs[i].title;
        snprintf(t, sizeof t, name_rename ? "Rename %.24s" :
                 name_from[0] ? "Duplicate %.24s" : "New environment", shown);
        draw_window(x, y, w, h, t);
        g_text(x + 10, y + 16, "Name:", C_TEXT);
        snprintf(f, sizeof f, "%.30s_", name_buf);
        g_fill(x + 60, y + 15, w - 70, 10, C_WHITE);
        g_frame(x + 60, y + 15, w - 70, 10, C_ACCENT);
        g_text(x + 64, y + 16, f, C_TEXT);
        /* what it is kept as - and My Machine is written afresh at the
         * next start when its section goes */
        char sl[SC_SEC_LEN], hint[64];
        name_slug(name_buf, sl, sizeof sl);
        if (name_rename && sl[0] && strcasecmp(sl, name_from) &&
            (!strcasecmp(name_from, NP_SECTION) || !strcasecmp(name_from, NP_SECTION_OLD)))
            snprintf(hint, sizeof hint, "a new My Machine is probed at the next start");
        else if (sl[0])
            snprintf(hint, sizeof hint, "shown as typed; its section: [%s]", sl);
        else
            snprintf(hint, sizeof hint, "the name as it is shown on the desktop");
        g_textn(x + 10, y + 28, name_err[0] ? name_err : hint,
                (w - 20) / 8, name_err[0] ? C_ACCENT : C_DIM);
        draw_button(x + w - 200, y + h - 16, 96, name_rename ? "Rename" : "Create", dlg_sel == 0);
        draw_button(x + w - 96, y + h - 16, 88, "Cancel", dlg_sel == 1);
        return;
    }
    int w = 320, h = (dlg == DLG_SHUTDOWN || dlg == DLG_DELETE) ? 58 : 44;
    if (dlg == DLG_MESSAGE) {               /* as wide as its longest line */
        int n0 = (int)strlen(dlg_text[0]), n1 = (int)strlen(dlg_text[1]);
        int need = 20 + 8 * (n0 > n1 ? n0 : n1);
        if (need > w) w = need > AW - 16 ? AW - 16 : need;
    }
    int x = (AW - w) / 2, y = (BAR_Y - h) / 2;
    draw_window(x, y, w, h, dlg == DLG_SHUTDOWN ? "Shut down" :
                            dlg == DLG_DELETE ? "Delete" : "STL");
    g_textn(x + 10, y + 16, dlg_text[0], (w - 20) / 8, C_TEXT);
    g_textn(x + 10, y + 26, dlg_text[1], (w - 20) / 8, C_DIM);
    if (dlg == DLG_SHUTDOWN || dlg == DLG_DELETE) {
        draw_button(x + w - 200, y + h - 16, 96, dlg == DLG_DELETE ? "Delete" : "Shut down",
                    dlg_sel == 0);
        draw_button(x + w - 96, y + h - 16, 88, "Cancel", dlg_sel == 1);
    }
}

static void draw_toast(void)
{
    if (autolaunch < 0)
        return;
    char t[64];
    snprintf(t, sizeof t, "Starting %s in %d s", envs[autolaunch].title, countdown_s);
    int w = 296, x = 8, y = STRIP_Y - 30;
    draw_window(x, y, w, 26, "Auto-launch");
    g_textn(x + 8, y + 14, t, 34, C_TEXT);
    (void)w;
}

/* a fresh warning from the events log, above the taskbar on the right */
static void draw_event_toast(void)
{
    const char *t = stat_toast();
    if (!t || menu_open || ctx_open || dlg)
        return;
    int w = 20 + 8 * (int)strlen(t);
    if (w < 200) w = 200;
    if (w > AW - 16) w = AW - 16;
    int x = AW - w - 8, y = STRIP_Y - 30;
    draw_window(x, y, w, 26, "Pi warning");
    g_textn(x + 8, y + 14, t, (w - 16) / 8, C_ACCENT);
}

/* a picture's own four colours while it is on the screen, STL's after */
static void picture_palette(const uint16_t *pal)
{
    static int on;
    static uint16_t cur[4];
    if (pal && !g_mono()) {
        if (on && !memcmp(cur, pal, sizeof cur))
            return;
        memcpy(cur, pal, sizeof cur);
        on = 1;
        static uint32_t rgb[4];
        for (int i = 0; i < 4; i++) {
            uint32_t r = (cur[i] >> 8) & 7, g = (cur[i] >> 4) & 7, b = cur[i] & 7;
            rgb[i] = (r * 255 / 7) << 16 | (g * 255 / 7) << 8 | (b * 255 / 7);
        }
        g_live_rgb(rgb);
        if (ss.shifter)
            ss_palette(cur);
        if (sh_active())
            sh_set_palette(rgb);
        return;
    }
    if (!on)
        return;
    on = 0;
    g_live_rgb(NULL);
    uint16_t p[4];
    uint32_t rgb[4];
    g_palette_st(p);
    g_palette_rgb(rgb);
    if (ss.shifter)
        ss_palette(p);
    if (sh_active())
        sh_set_palette(rgb);
}

static void render(void)
{
    if (files_is_open() && view_is_picture()) {          /* the whole screen */
        uint16_t pal[4];
        const uint8_t *scr = view_screen(g_mono(), pal);
        g_raw(scr);
        picture_palette(pal);
        ntint = 0;
        g_pack(&ss);
        return;
    }
    g_raw(NULL);
    picture_palette(NULL);
    g_clear(C_DESK);
    if (safe_mode) {
        g_fill(0, 0, AW, 10, C_WHITE);
        g_text(8, 1, "STL safe mode: no auto-launch, no HDMI.  Restart STL to leave.",
               C_TEXT);
    }
    if (stat_is_open()) {
        stat_draw();
        draw_taskbar();
        if (dlg)
            draw_dialog();
        g_pack(&ss);
        return;
    }
    if (map_is_open()) {
        map_draw();
        draw_taskbar();
        if (dlg)
            draw_dialog();
        g_pack(&ss);
        return;
    }
    if (bt_is_open()) {
        bt_draw();
        draw_taskbar();
        if (dlg)
            draw_dialog();
        g_pack(&ss);
        return;
    }
    if (files_is_open()) {
        files_draw();
        draw_taskbar();
        if (dlg)
            draw_dialog();
        g_pack(&ss);
        return;
    }
    if (set_is_open()) {
        set_draw();
        draw_taskbar();
        if (dlg)
            draw_dialog();
        g_pack(&ss);
        return;
    }
    draw_icons();
    draw_details();
    if (mach_open)
        draw_machine();
    draw_toast();
    draw_event_toast();
    if (prefs_is_open())
        prefs_draw();
    draw_taskbar();
    if (menu_open)
        draw_menu();
    if (ctx_open)
        draw_ctx();
    if (dlg)
        draw_dialog();
    g_pack(&ss);
}

static void show(void)
{
    g_compose(&ss, mx, my, 1);
    ss_flush(&ss);
    if (hdmi_on && sh_active())
        { sh_set_tints(tints, ntint); sh_present(&ss); }
}

/* ---- actions -------------------------------------------------------- */

static void message(const char *a, const char *b)
{
    dlg = DLG_MESSAGE;
    snprintf(dlg_text[0], sizeof dlg_text[0], "%.63s", a);
    snprintf(dlg_text[1], sizeof dlg_text[1], "%.63s", b ? b : "");
}

static int launch(int i)
{
    if (i < 0 || i >= nenv)
        return 0;
#ifdef PI5
    if (envs[i].metal) {
        message("Metal builds run on a Pi 4 only.",
                "The Pi 5's GPIO is too slow for metal's timing.");
        return 0;
    }
#endif
    if (envs[i].metal && access("./stboxmetal", X_OK) != 0 && !no_board) {
        message("stboxmetal is not built.", "Run make on the Pi first.");
        return 0;
    }
    char t[64];
    snprintf(t, sizeof t, "Starting %s ...", envs[i].title);
    message(t, envs[i].metal ? "Ctrl+Alt+Undo comes back here"
                             : "Ctrl+Alt+Undo or Restart comes back here");
    render();
    show();
    if (no_board) {
        printf("[STL] launch [%s] (no board: not starting it)\n", envs[i].sec);
        return 1;
    }
    if (env_launch(&cfg, cfg_path, envs[i].sec) != 0) {
        message("Could not start it:", "cannot write " STL_LAUNCH_FILE);
        return 0;
    }
    printf("[STL] launching [%s]\n", envs[i].sec);
    stat_event(EV_INFO, "launched [%s]", envs[i].sec);
    return 1;
}

static void reload_envs(const char *keep)
{
    char want[SC_SEC_LEN];
    snprintf(want, sizeof want, "%s", keep ? keep : "");
    if (sc_load(&cfg, cfg_path) != 0)
        fprintf(stderr, "[STL] cannot re-read %s\n", cfg_path);
    nenv = env_load(&cfg, envs, MAX_ENV);
    place_icons();
    sel = 0;
    for (int i = 0; i < nenv; i++)
        if (!strcasecmp(envs[i].sec, want))
            sel = i;
}

static void hdmi_start(void);

/* the start menu's HDMI display switch: [psctrl] hdmi on|off, live */
static void toggle_hdmi(void)
{
    if (hdmi_only) {
        message("HDMI stays on: the last environment, or STL,",
                "is set to HDMI only (hdmi_only)");
        return;
    }
    hdmi_on = !hdmi_on;
    sc_set(&cfg, "psctrl", "hdmi", hdmi_on ? "on" : "off");
    if (sc_save(&cfg, cfg_path) != 0)
        fprintf(stderr, "[STL] could not save %s\n", cfg_path);
    if (no_board)
        return;
    if (hdmi_on)
        hdmi_start();
    else {
        sh_close();
        printf("[STL] HDMI off\n");
    }
}

/* the settings window for one environment */
static void open_settings(int i)
{
    if (i < 0 || i >= nenv)
        return;
    if (set_open(cfg_path, envs[i].sec, envs[i].title) != 0)
    {
        fprintf(stderr, "[STL] cannot read %s\n", cfg_path);
        message("Could not read the settings file", "(see the console for its path)");
    }
    else
        printf("[STL] settings: [%s]\n", envs[i].sec);
}

/* Files wrote psctrl.cfg (Use in): the desktop's details from the file */
static void files_reload(void)
{
    if (files_cfg_changed())
        reload_envs(nenv ? envs[sel].sec : "");
}

/* Files set a floppy playing: say so and hand over to run-pistorm.sh */
static int files_played(int *exit_code)
{
    char what[64];
    if (!files_play_pending(what, sizeof what))
        return 0;
    message(what, "Ctrl+Alt+Undo comes back here");
    render();
    show();
    stat_event(EV_INFO, "%s", what);
    if (no_board) {
        printf("[STL] %s (no board: not starting it)\n", what);
        return 0;
    }
    *exit_code = STL_EXIT_LAUNCH;
    return 1;
}

/* STL settings closed: what applies now (the mouse speed) from the file */
static void prefs_closed(void)
{
    reload_envs(nenv ? envs[sel].sec : "");
    usb_speed = sc_get_int(&cfg, "psctrl", "stl_mouse_speed", 100);
    if (usb_speed < 25) usb_speed = 25;
    if (usb_speed > 400) usb_speed = 400;
}

static void settings_closed(void)
{
    char keep[SC_SEC_LEN];
    snprintf(keep, sizeof keep, "%s", set_section());
    reload_envs(keep);
}

/* New / Duplicate: ask for the name */
static void ask_name(const char *from)
{
    dlg = DLG_NAME;
    dlg_sel = 0;
    name_buf[0] = name_err[0] = '\0';
    name_rename = 0;
    snprintf(name_from, sizeof name_from, "%s", from ? from : "");
}

static void ask_rename(const char *from)
{
    ask_name(from);
    name_rename = 1;
    const char *shown = from;                   /* edit the name as shown */
    for (int i = 0; i < nenv; i++)
        if (!strcasecmp(envs[i].sec, from))
            shown = envs[i].title;
    snprintf(name_buf, sizeof name_buf, "%s", shown);
}

/* [psctrl] keys that name a build: a rename carries them over, a delete
 * clears them */
static const char *const build_refs[] = { "stl_last", "stl_autolaunch", "boot", "stl_play_env" };
#define N_BUILD_REFS (sizeof build_refs / sizeof *build_refs)


/* the same rule as the page: lower case, letters digits - _, unique */
/* The name is shown as typed ("STe", "Mega ST 4MB") and kept as
 * `stl_title` in the build's section; the section itself is the name in
 * lower case with spaces as '-' and anything but letters, digits, - and _
 * left out ("ste", "mega-st-4mb"), 15 characters at most. */
static void name_slug(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (; *in && k + 1 < n && k < 15; in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '-' || c == '_')
            out[k++] = (char)tolower(c);
        else if (c == ' ' && k && out[k - 1] != '-')
            out[k++] = '-';
    }
    while (k && out[k - 1] == '-')
        k--;
    out[k] = '\0';
}

static void name_trim(void)
{
    size_t n = strlen(name_buf);
    while (n && name_buf[n - 1] == ' ')
        name_buf[--n] = '\0';
    size_t s = 0;
    while (name_buf[s] == ' ')
        s++;
    memmove(name_buf, name_buf + s, strlen(name_buf + s) + 1);
}

static int name_ok(void)
{
    name_trim();
    if (!name_buf[0]) { snprintf(name_err, sizeof name_err, "a name is needed"); return 0; }
    for (char *p = name_buf; *p; p++)
        if (*p == '#' || *p == '[' || *p == ']' || (unsigned char)*p < ' ') {
            snprintf(name_err, sizeof name_err, "'%c' cannot be in a name", *p);
            return 0;
        }
    name_slug(name_buf, name_sec, sizeof name_sec);
    if (!name_sec[0]) {
        snprintf(name_err, sizeof name_err, "a name needs a letter or a digit");
        return 0;
    }
    if (!strcmp(name_sec, "psctrl") || !strcmp(name_sec, "stl") ||
        !strcmp(name_sec, STL_PLAY_SECTION)) {
        snprintf(name_err, sizeof name_err, "that name is reserved");
        return 0;
    }
    if (name_rename && !strcasecmp(name_sec, name_from))
        return 1;                                /* only its case or spacing */
    char secs[64][SC_SEC_LEN];
    int n = sc_sections(&cfg, secs, 64);
    for (int i = 0; i < n; i++)
        if (!strcasecmp(secs[i], name_sec)) {
            snprintf(name_err, sizeof name_err, "there is already a [%.20s]", name_sec);
            return 0;
        }
    return 1;
}

static void create_env(void)
{
    if (!name_ok())
        return;
    int r = name_from[0] ? sc_copy_section(&cfg, name_from, name_sec)
                         : sc_add_section(&cfg, name_sec);
    if (r == 0)
        r = sc_set(&cfg, name_sec, "stl_title", name_buf);
    if (r != 0 || sc_save(&cfg, cfg_path) != 0) {
        snprintf(name_err, sizeof name_err, "could not save %.40s", cfg_path);
        return;
    }
    printf("[STL] %s [%s] \"%s\"\n", name_from[0] ? "duplicated as" : "new environment",
           name_sec, name_buf);
    char made[SC_SEC_LEN];
    snprintf(made, sizeof made, "%s", name_sec);
    dlg = DLG_NONE;
    reload_envs(made);
    if (!strcasecmp(envs[sel].sec, made))
        open_settings(sel);                      /* straight to its settings */
}

static void rename_env(void)
{
    if (!name_ok())
        return;
    char old[SC_SEC_LEN];
    snprintf(old, sizeof old, "%s", name_from);
    /* a new section only when the slug changes: "STE" -> "STe" is the
     * same [ste], only its shown name */
    if (strcasecmp(old, name_sec)) {
        if (sc_rename_section(&cfg, old, name_sec) != 0) {
            snprintf(name_err, sizeof name_err, "could not rename [%.15s]", old);
            return;
        }
        for (unsigned k = 0; k < N_BUILD_REFS; k++) {
            const char *v = sc_get(&cfg, "psctrl", build_refs[k]);
            if (v && !strcasecmp(v, old))
                sc_set(&cfg, "psctrl", build_refs[k], name_sec);
        }
    } else
        snprintf(name_sec, sizeof name_sec, "%s", old);
    if (sc_set(&cfg, name_sec, "stl_title", name_buf) != 0 || sc_save(&cfg, cfg_path) != 0) {
        snprintf(name_err, sizeof name_err, "could not save %.40s", cfg_path);
        return;
    }
    printf("[STL] renamed [%s] to [%s] \"%s\"\n", old, name_sec, name_buf);
    char made[SC_SEC_LEN];
    snprintf(made, sizeof made, "%s", name_sec);
    dlg = DLG_NONE;
    reload_envs(made);
}

static void name_done(void)
{
    if (name_rename) rename_env(); else create_env();
}

static void ask_delete(int i)
{
    if (i < 0 || i >= nenv)
        return;
    dlg = DLG_DELETE;
    dlg_sel = 1;
    snprintf(dlg_text[0], sizeof dlg_text[0], "Delete %.40s?", envs[i].title);
    snprintf(dlg_text[1], sizeof dlg_text[1], "Its settings are removed for good.");
}

static void delete_env(void)
{
    char gone[SC_SEC_LEN];
    snprintf(gone, sizeof gone, "%s", envs[sel].sec);
    dlg = DLG_NONE;
    if (sc_del_section(&cfg, gone) != 0) {
        message("Could not delete it", gone);
        return;
    }
    for (unsigned k = 0; k < N_BUILD_REFS; k++) {
        const char *v = sc_get(&cfg, "psctrl", build_refs[k]);
        if (v && !strcasecmp(v, gone))
            sc_set(&cfg, "psctrl", build_refs[k], NULL);
    }
    if (sc_save(&cfg, cfg_path) != 0) {
        fprintf(stderr, "[STL] could not save %s: %s\n", cfg_path, sc_save_error(&cfg));
        message("Could not save the settings file", sc_save_error(&cfg));
        return;
    }
    printf("[STL] deleted [%s]\n", gone);
    reload_envs(NULL);
}

static int menu_activate(int r, int *exit_code)
{
    menu_open = 0;
    switch (r) {
    case MI_NEW:      ask_name(NULL); return 0;
    case MI_HDMI:     toggle_hdmi(); return 0;
    case MI_PREFS:    prefs_open(cfg_path, envs, nenv); return 0;
    case MI_FILES:    files_open(cfg_path); return 0;
    case MI_STATUS:   stat_open(0); return 0;
    case MI_MACHINE:  mach_open = 1; return 0;
    case MI_BT:       bt_open(); return 0;
    case MI_MAP:      map_open(cfg_path); return 0;
    case MI_RESTART:  *exit_code = STL_EXIT_RESTART; return 1;
    case MI_CONSOLE:  *exit_code = 0; return 1;
    case MI_SHUTDOWN:
        dlg = DLG_SHUTDOWN; dlg_sel = 1;
        snprintf(dlg_text[0], sizeof dlg_text[0], "Shut the Pi down?");
        snprintf(dlg_text[1], sizeof dlg_text[1], "Switch the Atari off when it is down.");
        return 0;
    }
    return 0;
}

/* where the emulator puts its screendumps, numbered on from its own:
 * $PISTORM_SCREENDUMP_DIR, else <STL's dir>/../screendumps (made if it
 * is not there), else the current directory - screendumpN.png */
static void screenshot(void)
{
    char dir[600], path[700];
    const char *env = getenv("PISTORM_SCREENDUMP_DIR");
    const struct passwd *pw = sc_invoking_user();
    if (env && *env)
        snprintf(dir, sizeof dir, "%s", env);
    else {
        char exe[512];
        ssize_t l = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (l > 0) {
            exe[l] = '\0';
            char *sl = strrchr(exe, '/');
            if (sl) *sl = '\0';
            snprintf(dir, sizeof dir, "%s/../screendumps", exe);
        } else
            snprintf(dir, sizeof dir, "../screendumps");
    }
    struct stat st;
    if (mkdir(dir, 0755) == 0 && pw)
        (void)!chown(dir, pw->pw_uid, pw->pw_gid);
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))
        snprintf(dir, sizeof dir, ".");
    for (int n = 0; n < 100000; n++) {
        snprintf(path, sizeof path, "%s/screendump%d.png", dir, n);
        if (access(path, F_OK) != 0)
            break;
    }
    if (g_screenshot(&ss, path) == 0) {
        if (pw)
            (void)!chown(path, pw->pw_uid, pw->pw_gid);
        printf("[STL] screendump %s\n", path);
    } else
        printf("[STL] screendump failed: %s\n", path);
}

static void cancel_autolaunch(void) { autolaunch = -1; }

static int ctx_do(int r, int *exit_code)
{
    switch (r) {
    case CX_LAUNCH:
        if (launch(sel)) { *exit_code = STL_EXIT_LAUNCH; return 1; }
        return 0;
    case CX_SETTINGS: open_settings(sel); return 0;
    case CX_RENAME:   ask_rename(envs[sel].sec); return 0;
    case CX_DUP:      ask_name(envs[sel].sec); return 0;
    case CX_DELETE:   ask_delete(sel); return 0;
    }
    return 0;
}

/* one key; returns 1 with *exit_code set when STL should exit */
static int on_key(struct si_event k, int *exit_code)
{
    cancel_autolaunch();
    /* Help is the screen dump everywhere but the settings window, where
     * it opens the settings' help page */
    if (k.key == SI_SNAP && !(set_is_open() && !dlg)) {
        screenshot();
        return 0;
    }
    if (dlg == DLG_MESSAGE) {
        if (k.key == SI_ENTER || k.key == SI_ESC || k.key == SI_SPACE)
            dlg = DLG_NONE;
        return 0;
    }
    if (mach_open) {
        if (k.key == SI_ENTER || k.key == SI_ESC || k.key == SI_SPACE || k.key == SI_F8)
            mach_open = 0;
        return 0;
    }
    if (dlg == DLG_NAME) {
        size_t n = strlen(name_buf);
        switch (k.key) {
        case SI_CHAR:
            if (n + 1 < sizeof name_buf) { name_buf[n] = k.ch; name_buf[n + 1] = '\0'; }
            name_err[0] = '\0';
            break;
        case SI_SPACE:
            if (n + 1 < sizeof name_buf) { name_buf[n] = ' '; name_buf[n + 1] = '\0'; }
            name_err[0] = '\0';
            break;
        case SI_BACKSPACE: if (n) name_buf[n - 1] = '\0'; name_err[0] = '\0'; break;
        case SI_TAB: dlg_sel ^= 1; break;
        case SI_ENTER: if (dlg_sel == 0) name_done(); else dlg = DLG_NONE; break;
        case SI_ESC: dlg = DLG_NONE; break;
        default: break;
        }
        return 0;
    }
    if (dlg == DLG_DELETE) {
        switch (k.key) {
        case SI_LEFT: case SI_RIGHT: case SI_TAB: dlg_sel ^= 1; break;
        case SI_ESC: dlg = DLG_NONE; break;
        case SI_ENTER: case SI_SPACE:
            if (dlg_sel == 0) delete_env(); else dlg = DLG_NONE;
            break;
        default: break;
        }
        return 0;
    }
    if (stat_is_open()) {
        int key = k.key;
        if (key == SI_CHAR && (k.ch | 0x20) == 'e')
            key = stat_is_events() ? SI_NONE : SI_TAB;   /* E: the events */
        else if (key == SI_CHAR && (k.ch | 0x20) == 's')
            key = stat_is_events() ? SI_TAB : SI_NONE;   /* S: the status */
        stat_key(key);
        return 0;
    }
    if (map_is_open()) {
        if (map_key(k))
            reload_envs(nenv ? envs[sel].sec : "");
        return 0;
    }
    if (bt_is_open()) {
        bt_key(k);
        return 0;
    }
    if (files_is_open()) {
        files_key(k);
        files_reload();
        return files_played(exit_code);
    }
    if (set_is_open()) {
        if (set_key(k))
            settings_closed();
        return 0;
    }
    if (prefs_is_open()) {
        if (prefs_key(k))
            prefs_closed();
        return 0;
    }
    if (ctx_open) {
        switch (k.key) {
        case SI_UP:   ctx_sel = (ctx_sel + CX_N - 1) % CX_N; break;
        case SI_DOWN: ctx_sel = (ctx_sel + 1) % CX_N; break;
        case SI_ESC: ctx_open = 0; break;
        case SI_ENTER: case SI_SPACE:
            ctx_open = 0;
            return ctx_do(ctx_sel, exit_code);
        default: break;
        }
        return 0;
    }
    if (dlg == DLG_SHUTDOWN) {
        switch (k.key) {
        case SI_LEFT: case SI_RIGHT: case SI_TAB: dlg_sel ^= 1; break;
        case SI_ESC: dlg = DLG_NONE; break;
        case SI_ENTER: case SI_SPACE:
            if (dlg_sel == 0) { *exit_code = STL_EXIT_HALT; return 1; }
            dlg = DLG_NONE;
            break;
        default: break;
        }
        return 0;
    }
    if (menu_open) {
        switch (k.key) {
        case SI_UP:   menu_sel = (menu_sel + menu_rows() - 1) % menu_rows(); break;
        case SI_DOWN: menu_sel = (menu_sel + 1) % menu_rows(); break;
        case SI_ESC: case SI_F1: case SI_TAB: menu_open = 0; break;
        case SI_ENTER: case SI_SPACE:
            return menu_activate(menu_sel, exit_code);
        default:
            /* an item's own key (F3 F4 F5 F6 F7 F8 F9 F10) works with the menu open */
            for (int r = 0; r < menu_rows(); r++) {
                static const int fk[MI_NSYS] = { SI_F3, SI_F4, SI_F5, SI_F6, SI_F7, SI_F8, SI_F9, 0, 0, 0, SI_F10 };
                if (fk[r] && (int)k.key == fk[r])
                    return menu_activate(r, exit_code);
            }
            break;
        }
        return 0;
    }
    switch (k.key) {
    case SI_LEFT:  if (nenv) sel = icon_toward(sel, -1, 0); break;
    case SI_RIGHT: if (nenv) sel = icon_toward(sel, 1, 0); break;
    case SI_UP:    if (nenv) sel = icon_toward(sel, 0, -1); break;
    case SI_DOWN:  if (nenv) sel = icon_toward(sel, 0, 1); break;
    case SI_HOME:  sel = 0; break;
    case SI_F1: case SI_TAB: case SI_ESC:
        menu_open = 1; menu_sel = 0; break;
    case SI_F2:                                         /* its settings */
        if (nenv) open_settings(sel);
        break;
    case SI_F3:                                         /* the files */
        files_open(cfg_path);
        break;
    case SI_F4:                                         /* a new environment */
        ask_name(NULL);
        break;
    case SI_F5:                                         /* the Pi's status */
        stat_open(0);
        break;
    case SI_F6:                                         /* HDMI on / off */
        toggle_hdmi();
        break;
    case SI_F7:                                         /* STL's own settings */
        prefs_open(cfg_path, envs, nenv);
        break;
    case SI_F8:                                         /* the real machine */
        mach_open = 1;
        break;
    case SI_F9:                                         /* Bluetooth controllers */
        bt_open();
        break;
    case SI_F10:                                        /* shut down, asked */
        dlg = DLG_SHUTDOWN; dlg_sel = 1;
        snprintf(dlg_text[0], sizeof dlg_text[0], "Shut the Pi down?");
        snprintf(dlg_text[1], sizeof dlg_text[1], "Switch the Atari off when it is down.");
        break;
    case SI_ENTER:
        if (launch(sel)) { *exit_code = STL_EXIT_LAUNCH; return 1; }
        break;
    case SI_CHAR:                                       /* jump by letter */
        for (int n = 1; n <= nenv; n++) {
            int i = (sel + n) % nenv;
            char c = envs[i].title[0];
            if ((c | 0x20) == (k.ch | 0x20)) { sel = i; break; }
        }
        break;
    default: break;
    }
    return 0;
}

static int inside(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

/* a left click at logical (x, y); dbl = second click on the same icon */
static int on_click(int x, int y, int *exit_code)
{
    cancel_autolaunch();
    if (dlg == DLG_MESSAGE) { dlg = DLG_NONE; return 0; }
    if (mach_open) { mach_open = 0; return 0; }         /* a click anywhere: OK */
    if (dlg == DLG_SHUTDOWN || dlg == DLG_DELETE) {
        int w = 320, h = 58, dx = (AW - w) / 2, dy = (BAR_Y - h) / 2;
        if (inside(x, y, dx + w - 200, dy + h - 16, 96, 12)) {
            if (dlg == DLG_DELETE) { delete_env(); return 0; }
            *exit_code = STL_EXIT_HALT;
            return 1;
        }
        if (inside(x, y, dx + w - 96, dy + h - 16, 88, 12))
            dlg = DLG_NONE;
        return 0;
    }
    if (dlg == DLG_NAME) {
        int w = 360, h = 62, dx = (AW - w) / 2, dy = (BAR_Y - h) / 2;
        if (inside(x, y, dx + w - 200, dy + h - 16, 96, 12)) name_done();
        else if (inside(x, y, dx + w - 96, dy + h - 16, 88, 12)) dlg = DLG_NONE;
        return 0;
    }
    if (stat_is_open()) {
        stat_click(x, y);
        return 0;
    }
    if (map_is_open()) {
        if (map_click(x, y))
            reload_envs(nenv ? envs[sel].sec : "");
        return 0;
    }
    if (bt_is_open()) {
        bt_click(x, y);
        return 0;
    }
    if (files_is_open()) {
        files_click(x, y);
        files_reload();
        return files_played(exit_code);
    }
    if (set_is_open()) {
        if (set_click(x, y))
            settings_closed();
        return 0;
    }
    if (prefs_is_open()) {
        if (prefs_click(x, y))
            prefs_closed();
        return 0;
    }
    if (ctx_open) {
        if (inside(x, y, ctx_x, ctx_y, CTX_W, ctx_h())) {
            int r = (y - ctx_y - 2) / ROW_H;
            ctx_open = 0;
            return r >= 0 && r < CX_N ? ctx_do(r, exit_code) : 0;
        }
        ctx_open = 0;
        return 0;
    }
    if (y >= BAR_Y && x >= clock_x - 4) {             /* the clock: 24 <-> 12 h */
        h12 = !h12;
        save_clock_keys();
        printf("[STL] clock %s hour\n", h12 ? "12" : "24");
        return 0;
    }
    if (y >= BAR_Y && thr_w && x >= thr_x - 4 && x < thr_x + thr_w) {
        stat_open(0);
        return 0;
    }
    if (y >= BAR_Y && x >= temp_x - 4 && x < date_x - 8 && temp_c10 >= 0) {
        fahr = !fahr;                                  /* the temperature: C <-> F */
        save_clock_keys();
        printf("[STL] temperature in %s\n", fahr ? "Fahrenheit" : "Celsius");
        return 0;
    }
    if (y >= BAR_Y && x >= date_x - 4 && x < clock_x - 8) {   /* the date */
        mdy = !mdy;
        save_clock_keys();
        printf("[STL] date %s\n", mdy ? "month/day/year" : "day/month/year");
        return 0;
    }
    if (inside(x, y, 0, BAR_Y, START_W, BAR_H)) {
        menu_open = !menu_open;
        menu_sel = 0;
        return 0;
    }
    if (menu_open) {
        if (inside(x, y, 0, menu_y(), MENU_W, menu_h())) {
            for (int r = 0; r < menu_rows(); r++)
                if (y >= menu_row_y(r) - 1 && y < menu_row_y(r) - 1 + ROW_H)
                    return menu_activate(r, exit_code);
            return 0;
        }
        menu_open = 0;
        return 0;
    }
    for (int i = 0; i < nenv; i++) {
        int cx, cy;
        cell_rect(i, &cx, &cy);
        if (inside(x, y, cx + 8, cy - 2, CELL_W - 16, CELL_H - 6)) {
            double t = now_s();
            int dbl = last_click_env == i && t - last_click_t < 0.45;
            sel = i;
            last_click_env = i;
            last_click_t = t;
            if (dbl) {
                last_click_env = -1;
                if (launch(i)) { *exit_code = STL_EXIT_LAUNCH; return 1; }
                return 0;
            }
            drag_i = i;                         /* a drag may start here */
            drag_on = 0;
            drag_sx = drag_px = x;
            drag_sy = drag_py = y;
            drag_ox = x - cx;
            drag_oy = y - cy;
            return 0;
        }
    }
    return 0;
}

/* hover in the open menu follows the pointer */
/* the wheel of a USB mouse: scrolls what is under the pointer */
static int on_wheel(int x, int y, int n)
{
    if (dlg)
        return 0;
    if (files_is_open())
        return files_wheel(x, y, n);
    if (set_is_open())
        return set_wheel(x, y, n);
    if (stat_is_open())
        return stat_wheel(n);
    if (prefs_is_open())
        return prefs_wheel(n);
    return 0;
}

static int on_hover(int x, int y)
{
    if (files_is_open() && !dlg)
        return files_hover(x, y);
    if (set_is_open() && !dlg)
        return set_hover(x, y);
    if (prefs_is_open() && !dlg)
        return prefs_hover(x, y);
    if (ctx_open && inside(x, y, ctx_x, ctx_y + 2, CTX_W, CX_N * ROW_H)) {
        int r = (y - ctx_y - 2) / ROW_H;
        if (r >= 0 && r < CX_N && r != ctx_sel) { ctx_sel = r; return 1; }
        return 0;
    }
    if (!menu_open || !inside(x, y, 0, menu_y(), MENU_W, menu_h()))
        return 0;
    for (int r = 0; r < menu_rows(); r++)
        if (y >= menu_row_y(r) - 1 && y < menu_row_y(r) - 1 + ROW_H && menu_sel != r) {
            menu_sel = r;
            return 1;
        }
    return 0;
}

static void tick_status(void)
{
    int th = sys_throttled();
    if (th != throttled && th >= 0) {         /* the journal gets every change */
        int now = th & 0xF;
        printf("[STL] get_throttled 0x%X", (unsigned)th);
        for (int b = 0; b < 4; b++)
            if ((now >> b) & 1)
                printf(" - %s now", thr_name[b]);
        printf("\n");
    }
    throttled = th;
    stat_tick(th);
    temp_c10 = no_board ? 512 : sys_temp_c10();
    sys_clock(clock_s, sizeof clock_s, h12);
    sys_date(date_s, sizeof date_s, mdy);
}

/* ---- start-up ------------------------------------------------------- */

static void splash(const char *line)
{
    g_clear(C_DESK);
    int w = 280, h = 40, x = (AW - w) / 2, y = 70;
    draw_window(x, y, w, h, "STL v" STL_VERSION);
    g_text(x + 10, y + 16, "ST Launcher", C_TEXT);
    g_textn(x + 10, y + 27, line, 32, C_DIM);
    g_pack(&ss);
    g_compose(&ss, 0, 0, 0);
    ss_flush(&ss);
    if (hdmi_on && sh_active())
        { sh_set_tints(tints, ntint); sh_present(&ss); }
}

/* the boolean words config_file.c accepts; a bare key is on */
static int cfg_on(const char *v)
{
    return v && (!*v || !strcasecmp(v, "on") || !strcasecmp(v, "1") ||
                 !strcasecmp(v, "yes") || !strcasecmp(v, "true") ||
                 !strcasecmp(v, "enabled") || !strcasecmp(v, "enable"));
}

/* STL on HDMI: the same picture as the ST monitor, scaled */
static void hdmi_start(void)
{
    if (sh_active())
        return;
    if (sh_open() == 0) {
        uint32_t rgb[4];
        g_palette_rgb(rgb);
        sh_set_palette(rgb);
        printf("[STL] HDMI on%s\n", hdmi_only ? " (hdmi_only)" : "");
    } else {
        printf("[STL] HDMI: no display to open\n");
        hdmi_on = 0;
    }
}

/* The CPLD's revision word as the firmware is named: bits 10-9 the kind
 * (01 alpha, 10 beta, else release), bit 8 the chip (not shown), and for an alpha
 * bits 7-0 the number (0.253a), otherwise bits 7-5 major and 4-0 minor
 * ($421 = 1.1b on an EPM240) - as ps_get_firmware_revision prints it. */
static void fw_text(unsigned fw, char *out, size_t n)
{
    if (!fw) {
        snprintf(out, n, "not answering");
        return;
    }
    if ((fw & 0x600) == 0x200)
        snprintf(out, n, "0.%ua", fw & 0xFFu);
    else
        snprintf(out, n, "%u.%u%c", (fw & 0xE0u) >> 5, fw & 0x1Fu,
                 (fw & 0x600) == 0x400 ? 'b' : 'r');
}

static int board_up(void)
{
    if (pistorm_bus_lock("stl") != 0) {
        fprintf(stderr, "[STL] the PiStorm bus is in use - stop the other process first\n");
        return -1;
    }
    ps_setup_protocol();
    ps_get_firmware_revision();
    if (!ps_fw_rev) {                       /* the ST is off: wait for it */
        ps_power_wait();
        ps_get_firmware_revision();
    }
    fw_text(ps_fw_rev, cpld_text, sizeof cpld_text);
    ps_pulse_halt();
    ps_reset_state_machine();
    ps_pulse_reset();
    usleep(250000);
    for (int i = 0; i < 1000 && ps_st_reset_pin() == 1; i++)   /* button held */
        usleep(10000);
    return 0;
}

/* This was ASTOS until 29 Nov 2026: carry its settings over once.
 * [psctrl] astos_* keys become stl_*, the events log and the network-share
 * password folder are renamed, and the old play copy goes. 1 = psctrl.cfg
 * was changed (read it again). */
static int from_astos(const char *cfg_path)
{
    static const char *const keys[] = { "last", "autolaunch", "countdown", "mouse_speed",
                                        "play_env" };
    int changed = 0;
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        char o[32], n[32];
        snprintf(o, sizeof o, "astos_%s", keys[i]);
        snprintf(n, sizeof n, "stl_%s", keys[i]);
        const char *v = sc_get(&cfg, "psctrl", o);
        if (!v)
            continue;
        char keep[256];
        snprintf(keep, sizeof keep, "%s", v);
        if (!sc_get(&cfg, "psctrl", n))
            sc_set(&cfg, "psctrl", n, keep);
        sc_set(&cfg, "psctrl", o, NULL);
        changed = 1;
    }
    if (changed) {
        if (sc_save(&cfg, cfg_path) == 0)
            printf("[STL] psctrl.cfg: astos_* settings are now stl_*\n");
        else
            fprintf(stderr, "[STL] could not save %s: %s\n", cfg_path, sc_save_error(&cfg));
    }
    char dir[600], a[700], b[700];
    snprintf(dir, sizeof dir, "%s", cfg_path);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = '\0'; else snprintf(dir, sizeof dir, ".");
    snprintf(a, sizeof a, "%s/astos-events.log", dir);
    snprintf(b, sizeof b, "%s/stl-events.log", dir);
    if (access(a, F_OK) == 0 && access(b, F_OK) != 0 && rename(a, b) == 0)
        printf("[STL] events log carried over from ASTOS\n");
    snprintf(a, sizeof a, "%s/astos-play.cfg", dir);
    unlink(a);
    if (access("/etc/astos", F_OK) == 0 && access("/etc/stl", F_OK) != 0 &&
        rename("/etc/astos", "/etc/stl") == 0)
        printf("[STL] network-share passwords carried over from ASTOS\n");
    return changed;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);        /* to the journal line by line */
    const char *cfg_arg = NULL, *shot = NULL, *keys = NULL;
    enum ss_mode force = SS_MODE_AUTO;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) cfg_arg = argv[++i];
        else if (!strcmp(argv[i], "--safe"))      safe_mode = 1;
        else if (!strcmp(argv[i], "--mono"))      force = SS_MODE_MONO;
        else if (!strcmp(argv[i], "--colour"))    force = SS_MODE_COLOUR;
        else if (!strcmp(argv[i], "--hdmi"))      hdmi_on = 1;
        else if (!strcmp(argv[i], "--no-board"))  no_board = 1;
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) { shot = argv[++i]; no_board = 1; }
        else if (!strcmp(argv[i], "--keys") && i + 1 < argc) keys = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--config FILE] [--safe] [--mono|--colour] [--hdmi]\n"
                            "       %s --no-board --shot OUT.ppm [--mono] [--keys KEYS]\n",
                    argv[0], argv[0]);
            return 2;
        }
    }

    /* the config: --config, else found as the emulator finds it */
    if (cfg_arg)
        snprintf(cfg_path, sizeof cfg_path, "%s", cfg_arg);
    else {
        int made = 0;
        if (sc_locate(cfg_path, sizeof cfg_path, &made) != 0) {
            fprintf(stderr, "[STL] no psctrl.cfg and no psctrl.cfg.default\n");
            return 1;
        }
    }

    if (no_board) {
        memset(&ss, 0, sizeof ss);
        ss.mode = force == SS_MODE_MONO ? SS_MODE_MONO : SS_MODE_COLOUR;
        ss.width = 640;
        ss.height = ss.mode == SS_MODE_MONO ? 400 : 200;
        ss.planes = ss.mode == SS_MODE_MONO ? 1 : 2;
        ss.hz50 = 1;
        ss.bank0 = ss.bank1 = 2048u << 10;
        ss.shifter = 0;
        fw_text(0x421, cpld_text, sizeof cpld_text);
        hw.ok = 1;                           /* a plausible machine to draw */
        strcpy(hw.np.machine, "st");
        env_board_machine = hw.np.machine;
        hw.np.rom_base = 0xE00000; hw.np.tos_version = 0x0206;
        hw.acsi = 0x01;
    } else {
        if (board_up() != 0)
            return 1;
        hw_probe(&hw);                        /* before the screen goes up */
        if (hw.ok)
            env_board_machine = hw.np.machine;  /* a metal build is this */
        /* first start on this board: write My Machine ([my-machine]) before listing */
        const char *np = getenv("PISTORM_NATIVE_PROBE");
        if (!(np && *np == '0'))
            np_ensure_native_section(cfg_path);
        ss_bringup(&ss, force, 1);
        if (!ss.shifter)
            printf("[STL] no ST-RAM answered: nothing on the ST monitor\n");
    }
    g_set_mode(ss.mode == SS_MODE_MONO);
    if (ss.shifter) {
        uint16_t pal[4];
        g_palette_st(pal);
        ss_palette(pal);
    }

    if (sc_load(&cfg, cfg_path) != 0) {
        fprintf(stderr, "[STL] cannot read %s\n", cfg_path);
        return 1;
    }
    if (from_astos(cfg_path) && sc_load(&cfg, cfg_path) != 0) {
        fprintf(stderr, "[STL] cannot read %s\n", cfg_path);
        return 1;
    }
    {
        const char *v = sc_get(&cfg, "psctrl", "clock");
        h12 = v && !strcmp(v, "12");
        v = sc_get(&cfg, "psctrl", "date");
        mdy = v && !strcasecmp(v, "mdy");
        v = sc_get(&cfg, "psctrl", "temp");
        fahr = v && (*v == 'f' || *v == 'F');
    }
    /* HDMI: [psctrl] hdmi (the start menu's switch), hdmi_only there, or
     * the environment launched last being an hdmi_only one - whoever
     * looks only at HDMI must find STL there when the build ends. No ST
     * memory answering at all: HDMI regardless. Safe mode drops only the
     * plain mirror, never an HDMI-only setup. */
    hdmi_only = cfg_on(sc_get(&cfg, "psctrl", "hdmi_only"));
    {
        const char *last = sc_get(&cfg, "psctrl", "stl_last");
        if (last && cfg_on(sc_get(&cfg, last, "hdmi_only")))
            hdmi_only = 1;
    }
    if (cfg_on(sc_get(&cfg, "psctrl", "hdmi")))
        hdmi_on = 1;
    if (!no_board && !ss.shifter)
        hdmi_only = 1;
    if (safe_mode && !hdmi_only)
        hdmi_on = 0;
    if (hdmi_only)
        hdmi_on = 1;
    if (hdmi_on && !no_board)
        hdmi_start();

    stat_init(cfg_path);                    /* the events log, the kernel log */
    nenv = env_load(&cfg, envs, MAX_ENV);
    place_icons();
    {
        const char *last = sc_get(&cfg, "psctrl", "stl_last");
        for (int i = 0; last && i < nenv; i++)
            if (!strcasecmp(envs[i].sec, last))
                sel = i;
    }
    tick_status();
    printf("[STL] %s, %d environment(s), %s%s\n",
           g_mono() ? "mono 640x400" : "colour 640x200 (medium)", nenv,
           cfg_path, safe_mode ? ", SAFE MODE" : "");

    if (!no_board) {
        splash("Starting...   (Help = safe mode)");
        ai_open(ss.shifter, 1);
        printf("[STL] input: ST %s, %d keyboard(s), %d mouse/mice, %d pad(s)\n",
               ai_have_st() ? "keyboard+mouse" : "none", ai_keyboards(),
               ai_mice(), ai_pads());
        /* Help (PgUp on a PC keyboard) during the splash: safe mode */
        double until = now_s() + 1.5;
        while (now_s() < until) {
            struct ai_event e = ai_poll(20);
            if (e.type == AI_KEY && e.key.key == SI_SNAP && !safe_mode) {
                safe_mode = 1;
                printf("[STL] Help held: safe mode\n");
                splash("Safe mode");
            }
        }
    }

    /* the network shares, mounted in the background (a build's hostfs
     * line may point at one) */
    net_load(cfg_path);
    if (!no_board)
        net_mount_all();
    usb_speed = sc_get_int(&cfg, "psctrl", "stl_mouse_speed", 100);
    if (usb_speed < 25) usb_speed = 25;
    if (usb_speed > 400) usb_speed = 400;

    /* auto-launch: [psctrl] stl_autolaunch <build> + stl_countdown N */
    if (!safe_mode) {
        const char *al = sc_get(&cfg, "psctrl", "stl_autolaunch");
        int n = sc_get_int(&cfg, "psctrl", "stl_countdown", 0);
        if (al && !strcasecmp(al, "last"))              /* the build used last */
            al = sc_get(&cfg, "psctrl", "stl_last");
        for (int i = 0; al && n > 0 && i < nenv; i++)
            if (!strcasecmp(envs[i].sec, al)) {
                autolaunch = i;
                countdown_s = n;
                sel = i;
            }
    }

    int exit_code = 0;

    if (no_board) {                          /* host test: keys, then a shot */
        int test_held = 0;
        mx = 300; my = g_mono() ? 260 : 130;   /* in the left pane / list */
        for (const char *k = keys; k && *k; k++) {
            struct si_event e = { SI_NONE, SI_SRC_USB, 0 };
            switch (*k) {
            case 'r': e.key = SI_RIGHT; break;
            case 'l': e.key = SI_LEFT; break;
            case 'u': e.key = SI_UP; break;
            case 'd': e.key = SI_DOWN; break;
            case 'e': e.key = SI_ENTER; break;
            case 'm': e.key = SI_F1; break;
            case 'x': e.key = SI_ESC; break;
            case 's': menu_open = 1; menu_sel = MI_SHUTDOWN; e.key = SI_ENTER; break;
            case 'c': open_ctx(100, 40); continue;
            case 'p': e.key = SI_F2; break;
            case 'k': render(); on_click(clock_x + 2, BAR_Y + 4, &exit_code); continue;
            case 'j': render(); on_click(date_x + 2, BAR_Y + 4, &exit_code); continue;
            case 'g': render(); on_click(temp_x + 2, BAR_Y + 4, &exit_code); continue;
            case 'h': render(); on_click(thr_x + 2, BAR_Y + 4, &exit_code); continue;
            case 'q': stat_open(0); continue;
            case 'f': files_open(cfg_path); continue;
            case '\'':                         /* 'text' typed as characters */
                for (k++; *k && *k != '\''; k++) {
                    struct si_event c = { SI_CHAR, SI_SRC_USB, *k };
                    on_key(c, &exit_code);
                }
                if (!*k) k--;
                continue;
            case '1': files_test_place(1, 1); continue;
            case '2': files_test_place(1, 2); continue;
            case 'D': e.key = SI_F8; break;
            case 'C': e.key = SI_F5; break;
            case 'N': e.key = SI_F7; break;
            case 'R': e.key = SI_F2; break;
            case 'P': e.key = SI_F1; break;
            case 'I': e.key = SI_F9; break;
            case 'H': e.key = SI_SNAP; break;
            case 'U': e.key = SI_F4; break;
            case 'Y': e.key = SI_F7; break;
            case 'b': e.key = SI_BACKSPACE; break;
            case 'w': stat_open(1); continue;
            case '[': on_wheel(mx, log_y(my), 1); continue;
            case '~': usleep(500000); files_tick(); continue;   /* half a second */
            case '%': bt_wait(); continue;          /* the Bluetooth job's end */
            case 'M': map_open(cfg_path); continue;  /* the Pad mappings page */
            case 'B': e.key = SI_DELETE; break;
            case '@': {                         /* @x,y; the pointer to logical x,y */
                int px, py, used = 0;
                if (sscanf(k + 1, "%d,%d;%n", &px, &py, &used) == 2 && used) {
                    mx = px; my = g_mono() ? py * 2 : py;
                    k += used;
                    if (test_held)
                        drag_motion(mx, log_y(my));
                    if (files_is_open())
                        files_motion(mx, log_y(my), test_held);
                }
                continue;
            }
            case '(': test_held = 1; on_click(mx, log_y(my), &exit_code); continue;
            case ')': test_held = 0;
                drag_release(mx, log_y(my));
                if (files_is_open()) files_release(mx, log_y(my));
                if (set_is_open()) set_release(mx, log_y(my));
                continue;
            case ']': on_wheel(mx, log_y(my), -1); continue;
            case 'n': menu_open = 1; menu_sel = MI_NEW; e.key = SI_ENTER; break;
            case ' ': e.key = SI_SPACE; break;
            case 't': e.key = SI_TAB; break;
            default: continue;
            }
            if (on_key(e, &exit_code))
                break;
        }
        render();
        g_compose(&ss, mx, my, 1);
        if (shot && g_screenshot(&ss, shot) != 0) {
            perror(shot);
            return 1;
        }
        printf("[STL] exit %d\n", exit_code);
        return 0;
    }

    render();
    show();
    double next_tick = now_s() + 1.0;
    int power_checks = 0;

    for (;;) {
        struct ai_event e = ai_poll(20);
        int redraw = 0, moved = 0;
        if (files_tick())
            redraw = 1;
        if (bt_tick())
            redraw = 1;

        if (e.type == AI_KEY) {
            if (on_key(e.key, &exit_code))
                break;
            redraw = 1;
        } else if (e.type == AI_MOUSE) {
            /* a USB / Bluetooth mouse: counts x speed x acceleration, in
             * 1/256 pixel with the remainder kept, so slow moves are not
             * lost; medium's rows are 2 px tall, so half as many vertically.
             * The ST's own mouse goes 1:1, as GEM has it. */
            int dx = e.dx, dy = e.dy;
            if (e.usb) {
                int raw = abs(e.dx) + abs(e.dy);
                int acc = 256 + (raw > 32 ? 32 : raw) * 16;         /* x1 .. x3 */
                long gx = (long)usb_speed * acc / 200;          /* 100: x0.5 slow */
                long gy = g_mono() ? gx : gx / 2;
                long fx = e.dx * gx + mrem_x, fy = e.dy * gy + mrem_y;
                dx = (int)(fx / 256); mrem_x = (int)(fx % 256);
                dy = (int)(fy / 256); mrem_y = (int)(fy % 256);
            }
            int ox = mx, oy = my;
            mx += dx; my += dy;
            if (mx < 0) mx = 0;
            if (mx > 639) mx = 639;
            if (my < 0) my = 0;
            if (my > phys_h() - 1) my = phys_h() - 1;
            moved = mx != ox || my != oy;
            if ((e.dx || e.dy) && autolaunch >= 0) {      /* a move stops the countdown */
                cancel_autolaunch();
                redraw = 1;
            }
            if (moved && on_hover(mx, log_y(my)))
                redraw = 1;
            if (e.wheel && on_wheel(mx, log_y(my), e.wheel))
                redraw = 1;
            if (files_is_open() && !dlg && files_motion(mx, log_y(my), e.buttons & 1))
                redraw = 1;
            if ((e.buttons & 1) && moved && drag_motion(mx, log_y(my)))
                redraw = 1;
            /* Mouse-button bounce: the ST mouse's microswitches chatter, and
             * the IKBD reports every edge, so a release could arrive as
             * release-press-release - a second click that closed the list
             * the first one opened. A press within BOUNCE_S of that button's
             * last release is taken as the same click, not a new one. */
            double tb = now_s();
            int left_down = (e.buttons & 1) && !(buttons_prev & 1);
            int right_down = (e.buttons & 2) && !(buttons_prev & 2);
            if (!(e.buttons & 1) && (buttons_prev & 1)) {
                btn_up_t[0] = tb;
                if (drag_release(mx, log_y(my)))
                    redraw = 1;
                if (set_is_open() && !dlg && set_release(mx, log_y(my)))
                    redraw = 1;
                if (files_is_open() && !dlg && files_release(mx, log_y(my)))
                    redraw = 1;
            }
            if (!(e.buttons & 2) && (buttons_prev & 2))
                btn_up_t[1] = tb;
            if (left_down && tb - btn_up_t[0] < BOUNCE_S)
                left_down = 0;
            if (right_down && tb - btn_up_t[1] < BOUNCE_S)
                right_down = 0;
            if (left_down) {
                if (on_click(mx, log_y(my), &exit_code))
                    break;
                redraw = 1;
            }
            if (right_down) {
                /* right: on an icon its menu (Launch, Settings), else
                 * the start menu */
                cancel_autolaunch();
                if (stat_is_open() && !dlg) {        /* right = close it */
                    stat_key(SI_ESC);
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                if (map_is_open() && !dlg) {         /* right = Esc there */
                    struct si_event esc = { SI_ESC, SI_SRC_ST, 0 };
                    if (map_key(esc))
                        reload_envs(nenv ? envs[sel].sec : "");
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                if (bt_is_open() && !dlg) {          /* right = close it */
                    struct si_event esc = { SI_ESC, SI_SRC_ST, 0 };
                    bt_key(esc);
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                if (mach_open) {                     /* right = OK there */
                    mach_open = 0;
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                if (files_is_open() && !dlg) {       /* right = Esc there */
                    struct si_event esc = { SI_ESC, SI_SRC_ST, 0 };
                    files_key(esc);
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                if (prefs_is_open() && !dlg) {       /* right = Esc there */
                    struct si_event esc = { SI_ESC, SI_SRC_ST, 0 };
                    if (prefs_key(esc))
                        prefs_closed();
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                if (set_is_open() && !dlg) {         /* right = Esc there */
                    struct si_event esc = { SI_ESC, SI_SRC_ST, 0 };
                    if (set_key(esc))
                        settings_closed();
                    buttons_prev = e.buttons;
                    render();
                    show();
                    continue;
                }
                int lx = mx, ly = log_y(my), hit = -1;
                for (int i = 0; i < nenv && !menu_open && !dlg; i++) {
                    int cx, cy;
                    cell_rect(i, &cx, &cy);
                    if (inside(lx, ly, cx + 8, cy - 2, CELL_W - 16, CELL_H - 6))
                        hit = i;
                }
                if (hit >= 0) {
                    sel = hit;
                    open_ctx(lx, ly);
                } else if (!dlg) {
                    ctx_open = 0;
                    menu_open = !menu_open;
                    menu_sel = 0;
                }
                redraw = 1;
            }
            buttons_prev = e.buttons;
        }

        double t = now_s();
        if (t >= next_tick) {
            next_tick += 1.0;
            tick_status();
            redraw = 1;
            if (autolaunch >= 0 && --countdown_s <= 0) {
                sel = autolaunch;
                if (launch(sel)) { exit_code = STL_EXIT_LAUNCH; break; }
                autolaunch = -1;
            }
            /* the ST's reset button: start STL afresh */
            if (ps_st_reset_pin() == 1) {
                printf("[STL] Atari reset - restarting\n");
                stat_event(EV_INFO, "the Atari's reset button");
                for (int i = 0; i < 1000 && ps_st_reset_pin() == 1; i++)
                    usleep(10000);
                exit_code = STL_EXIT_RESTART;
                break;
            }
            /* the ST lost power: the relaunch waits for it */
            if (++power_checks >= 2) {
                power_checks = 0;
                if (ps_power_poll() == 1) {
                    printf("[STL] Atari power lost - waiting for it\n");
                    stat_event(EV_WARN, "Atari power lost");
                    exit_code = STL_EXIT_RESTART;
                    break;
                }
            }
        }

        if (redraw)
            render();
        if (redraw || moved)
            show();
    }

    stat_save();
    ai_close();
    if (hdmi_on)
        sh_close();
    if (exit_code != STL_EXIT_LAUNCH && exit_code != STL_EXIT_RESTART)
        printf("[STL] exit %d\n", exit_code);
    if (exit_code == 0 || exit_code == STL_EXIT_HALT) {
        /* Exit to console / Shut down: nothing starts after us, and a reset
         * would point the Shifter at low memory - random patterns for as
         * long as the Atari stays on. Leave a black screen saying what
         * happened instead, and no reset. Black paper: medium pen 0 black;
         * mono pen 0 bit 0 clear = inverted, so 0 bits show black and the
         * ink bits white. */
        if (ss.shifter) {
            static const uint16_t pal[4] = { 0x0000, 0x0777, 0x0444, 0x0777 };
            const char *l1, *l2;
            if (exit_code == STL_EXIT_HALT) {
                l1 = "The Pi is shutting down";
                l2 = "Switch the Atari off when the Pi's activity light stops";
            } else {
                l1 = "STL has exited to the Linux console";
                l2 = "To start it again:  sudo systemctl restart pistorm";
            }
            int dim = g_mono() ? 1 : 2;
            ss_palette(pal);
            memset(ss.shadow, 0, sizeof ss.shadow);
            ss_puts(&ss, (SS_COLS - (int)strlen(l1)) / 2, 11, l1, 1, 0);
            ss_puts(&ss, (SS_COLS - (int)strlen(l2)) / 2, 13, l2, dim, 0);
            ss_flush(&ss);
        }
        return exit_code;
    }
    /* a build or STL starts next: leave the chips as a fresh reset would,
     * it initialises everything itself */
    ps_reset_state_machine();
    ps_pulse_reset();
    return exit_code;
}
