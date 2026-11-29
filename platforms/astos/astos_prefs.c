/*
 * astos_prefs.c - ASTOS's own settings ([psctrl] astos_* keys):
 *
 *   Start-up     nothing / the last build used / a build   astos_autolaunch
 *   Countdown    seconds before it launches                astos_countdown
 *   Floppies on  the build a double-clicked .st plays on   astos_play_env
 *   Mouse speed  USB / Bluetooth mouse, percent            astos_mouse_speed
 *
 * Same shape as an environment's settings window: rows, each a drop-down
 * list (Enter, a click) or stepped with Left/Right; (S)ave, (ESC)Close.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "astos.h"
#include "astos_prefs.h"
#include "setup_cfg.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

#define WW      456
#define WX      ((AW - WW) / 2)
#define WY      34
#define NROW    4
#define RH      14
#define ROW_Y   (WY + 16)
#define WH      (16 + NROW * RH + 34)
#define VX      (WX + 140)               /* the value boxes             */
#define VW      (WW - 150)
#define FOOT_Y  (WY + WH - 16)
#define BTN_W   96
#define POP_MAX 12

static int open_, row, dirty, esc_once;
static char cfg_path_[600];
static const struct env *envs;
static int nenv;

/* each row's choices: shown text, the key's value ("" = no key) */
#define MAXC (MAX_ENV + 4)
struct choice { char text[44]; char val[24]; };
static struct choice ch[NROW][MAXC];
static int nch[NROW], cur[NROW];
static const char *const label[NROW] = { "Start-up", "Countdown", "Floppies play on", "Mouse speed" };
static const char *const key[NROW] = { "astos_autolaunch", "astos_countdown", "astos_play_env",
                                       "astos_mouse_speed" };
static int pop, pop_sel, pop_top;
static char msg[80];

static void add(int r, const char *text, const char *val)
{
    if (nch[r] >= MAXC) return;
    snprintf(ch[r][nch[r]].text, sizeof ch[r][0].text, "%s", text);
    snprintf(ch[r][nch[r]].val, sizeof ch[r][0].val, "%s", val);
    nch[r]++;
}

static void pick_current(int r, const char *v, int dflt)
{
    cur[r] = dflt;
    for (int i = 0; v && i < nch[r]; i++)
        if (!strcasecmp(ch[r][i].val, v))
            cur[r] = i;
}

int prefs_is_open(void) { return open_; }

void prefs_open(const char *cfg_path, const struct env *e, int n)
{
    snprintf(cfg_path_, sizeof cfg_path_, "%s", cfg_path);
    envs = e;
    nenv = n;
    static struct sc_cfg c;
    int ok = sc_load(&c, cfg_path) == 0;
    for (int r = 0; r < NROW; r++) nch[r] = 0;

    add(0, "nothing: stay on the desktop", "");
    add(0, "the last build used", "last");
    for (int i = 0; i < nenv; i++) {
        char t[44];
        snprintf(t, sizeof t, "%.30s", envs[i].title);
        add(0, t, envs[i].sec);
    }
    static const int secs[] = { 3, 5, 10, 15, 20, 30, 60 };
    for (unsigned i = 0; i < sizeof secs / sizeof secs[0]; i++) {
        char t[16], v[8];
        snprintf(t, sizeof t, "%d seconds", secs[i]);
        snprintf(v, sizeof v, "%d", secs[i]);
        add(1, t, v);
    }
    add(2, "the first metal build", "");
    for (int i = 0; i < nenv; i++) {
        char t[44];
        snprintf(t, sizeof t, "%.30s%s", envs[i].title, envs[i].metal ? " (metal)" : "");
        add(2, t, envs[i].sec);
    }
    static const int pc[] = { 50, 75, 100, 125, 150, 200, 300, 400 };
    for (unsigned i = 0; i < sizeof pc / sizeof pc[0]; i++) {
        char t[24], v[8];
        snprintf(t, sizeof t, "%d %%%s", pc[i], pc[i] == 100 ? " (normal)" : "");
        snprintf(v, sizeof v, "%d", pc[i]);
        add(3, t, v);
    }
    const char *al = ok ? sc_get(&c, "psctrl", "astos_autolaunch") : NULL;
    const char *cd = ok ? sc_get(&c, "psctrl", "astos_countdown") : NULL;
    /* no countdown, or 0: nothing starts */
    pick_current(0, al && cd && atoi(cd) > 0 ? al : "", 0);
    pick_current(1, cd, 1);
    pick_current(2, ok ? sc_get(&c, "psctrl", "astos_play_env") : NULL, 0);
    pick_current(3, ok ? sc_get(&c, "psctrl", "astos_mouse_speed") : NULL, 2);
    row = 0;
    dirty = 0;
    esc_once = 0;
    pop = 0;
    msg[0] = '\0';
    open_ = 1;
}

static int save(void)
{
    static struct sc_cfg c;
    if (sc_load(&c, cfg_path_) != 0) {
        snprintf(msg, sizeof msg, "cannot read psctrl.cfg");
        return -1;
    }
    for (int r = 0; r < NROW; r++) {
        const char *v = ch[r][cur[r]].val;
        if (r == 1 && !ch[0][cur[0]].val[0])
            v = "";                          /* nothing starts: no countdown */
        if (sc_set(&c, "psctrl", key[r], v[0] ? v : NULL) != 0) {
            snprintf(msg, sizeof msg, "psctrl.cfg is full");
            return -1;
        }
    }
    if (sc_save(&c, cfg_path_) != 0) {
        snprintf(msg, sizeof msg, "could not save: %.50s", sc_save_error(&c));
        return -1;
    }
    dirty = 0;
    esc_once = 0;
    snprintf(msg, sizeof msg, "saved");
    printf("[ASTOS] settings saved: start-up %s after %s s, floppies on %s, mouse %s %%\n",
           ch[0][cur[0]].val[0] ? ch[0][cur[0]].val : "-", ch[1][cur[1]].val,
           ch[2][cur[2]].val[0] ? ch[2][cur[2]].val : "metal", ch[3][cur[3]].val);
    return 0;
}

static void set_cur(int r, int i)
{
    if (i < 0 || i >= nch[r] || i == cur[r])
        return;
    cur[r] = i;
    dirty = 1;
    esc_once = 0;
    msg[0] = '\0';
}

static void button(int x, const char *label_, int hot)
{
    g_fill(x, FOOT_Y, BTN_W, 12, hot ? C_ACCENT : C_FACE);
    g_frame(x, FOOT_Y, BTN_W, 12, C_TEXT);
    g_text(x + (BTN_W - g_text_w(label_)) / 2, FOOT_Y + 2, label_, hot ? C_WHITE : C_TEXT);
}

void prefs_draw(void)
{
    g_fill(WX + 2, WY + 1, WW, WH, C_TEXT);
    g_fill(WX, WY, WW, WH, C_WHITE);
    g_fill(WX, WY, WW, 11, C_ACCENT);
    g_frame(WX, WY, WW, WH, C_TEXT);
    g_text(WX + 6, WY + 2, "ASTOS settings", C_WHITE);
    for (int r = 0; r < NROW; r++) {
        int y = ROW_Y + r * RH, on = r == row;
        int dim = r == 1 && !ch[0][cur[0]].val[0];     /* no start-up: no countdown */
        g_text(WX + 10, y + 2, label[r], dim ? C_DIM : C_TEXT);
        g_fill(VX, y, VW, 12, on ? C_ACCENT : C_WHITE);
        g_frame(VX, y, VW, 12, on ? C_ACCENT : C_DIM);
        g_textn(VX + 4, y + 2, ch[r][cur[r]].text, (VW - 20) / 8,
                on ? C_WHITE : dim ? C_DIM : C_TEXT);
        int ax = VX + VW - 12, c = on ? C_WHITE : C_TEXT;
        g_fill(ax, y + 4, 7, 1, c); g_fill(ax + 1, y + 5, 5, 1, c);
        g_fill(ax + 2, y + 6, 3, 1, c); g_fill(ax + 3, y + 7, 1, 1, c);
    }
    const char *hint = msg[0] ? msg :
        row == 0 ? "launched after the countdown; a key or the mouse stops it" :
        row == 1 ? "how long the desktop waits before launching" :
        row == 2 ? "for a double-clicked .st / .msa in Files" :
                   "USB and Bluetooth mice; the ST's own is 1:1";
    g_textn(WX + 10, FOOT_Y - 13, hint, (WW - 20) / 8, msg[0] ? C_ACCENT : C_DIM);
    button(WX + 10, dirty ? "(S)ave*" : "(S)ave", dirty);
    button(WX + 10 + BTN_W + 8, "(ESC)Close", 0);
    if (pop) {
        int r = row, x = VX, y = ROW_Y + r * RH + 13;
        int vis = nch[r] < POP_MAX ? nch[r] : POP_MAX, h = vis * 10 + 4;
        if (y + h > 186) y = 186 - h;
        g_fill(x + 2, y + 1, VW, h, C_TEXT);
        g_fill(x, y, VW, h, C_WHITE);
        g_frame(x, y, VW, h, C_TEXT);
        for (int k = pop_top; k < nch[r] && k < pop_top + POP_MAX; k++) {
            int iy = y + 2 + (k - pop_top) * 10, on = k == pop_sel;
            if (on) g_fill(x + 2, iy, VW - 4, 10, C_ACCENT);
            g_textn(x + 6, iy + 1, ch[r][k].text, (VW - 12) / 8, on ? C_WHITE : C_TEXT);
        }
    }
}

static void pop_open(void)
{
    pop = 1;
    pop_sel = cur[row];
    pop_top = pop_sel >= POP_MAX ? pop_sel - POP_MAX + 1 : 0;
}

/* 1 = closed */
int prefs_key(struct si_event k)
{
    if (pop) {
        switch (k.key) {
        case SI_UP:   if (pop_sel > 0) pop_sel--; break;
        case SI_DOWN: if (pop_sel < nch[row] - 1) pop_sel++; break;
        case SI_ENTER: case SI_SPACE: set_cur(row, pop_sel); pop = 0; break;
        case SI_ESC: pop = 0; break;
        default: break;
        }
        if (pop_sel < pop_top) pop_top = pop_sel;
        if (pop_sel >= pop_top + POP_MAX) pop_top = pop_sel - POP_MAX + 1;
        return 0;
    }
    switch (k.key) {
    case SI_UP:    if (row > 0) row--; msg[0] = '\0'; break;
    case SI_DOWN:  if (row < NROW - 1) row++; msg[0] = '\0'; break;
    case SI_LEFT:  set_cur(row, cur[row] - 1); break;
    case SI_RIGHT: set_cur(row, cur[row] + 1); break;
    case SI_ENTER: case SI_SPACE: pop_open(); break;
    case SI_F10:   save(); break;
    case SI_CHAR:  if ((k.ch | 0x20) == 's') save(); break;
    case SI_ESC:
        if (dirty && !esc_once) {
            esc_once = 1;
            snprintf(msg, sizeof msg, "not saved: Esc again leaves it unsaved");
            break;
        }
        open_ = 0;
        return 1;
    default: break;
    }
    return 0;
}

static int inside(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

static void pop_rect(int *y, int *h)
{
    int vis = nch[row] < POP_MAX ? nch[row] : POP_MAX;
    *h = vis * 10 + 4;
    *y = ROW_Y + row * RH + 13;
    if (*y + *h > 186) *y = 186 - *h;
}

int prefs_click(int x, int y)
{
    if (pop) {
        int py, ph;
        pop_rect(&py, &ph);
        if (inside(x, y, VX, py + 2, VW, ph - 4)) {
            int k = pop_top + (y - py - 2) / 10;
            if (k < nch[row]) set_cur(row, k);
        }
        pop = 0;
        return 0;
    }
    if (inside(x, y, WX + 10, FOOT_Y, BTN_W, 12)) { save(); return 0; }
    if (inside(x, y, WX + 18 + BTN_W, FOOT_Y, BTN_W, 12)) {
        struct si_event esc = { SI_ESC, SI_SRC_ST, 0 };
        return prefs_key(esc);
    }
    for (int r = 0; r < NROW; r++)
        if (inside(x, y, VX, ROW_Y + r * RH, VW, 12)) {
            row = r;
            msg[0] = '\0';
            pop_open();
        }
    return 0;
}

int prefs_hover(int x, int y)
{
    if (!pop) return 0;
    int py, ph;
    pop_rect(&py, &ph);
    if (!inside(x, y, VX, py + 2, VW, ph - 4)) return 0;
    int k = pop_top + (y - py - 2) / 10;
    if (k != pop_sel && k < nch[row]) { pop_sel = k; return 1; }
    return 0;
}

int prefs_wheel(int n)
{
    if (!pop) return 0;
    int max = nch[row] - POP_MAX;
    pop_top -= n;
    if (pop_top > max) pop_top = max;
    if (pop_top < 0) pop_top = 0;
    return 1;
}
