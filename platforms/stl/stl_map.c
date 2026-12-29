/*
 * stl_map.c - see stl_map.h.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "stl.h"
#include "stl_map.h"
#include "setup_cfg.h"
#include "../atari/padmap.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

/* the window: the Bluetooth window's frame */
#define WX 4
#define WY 1
#define WW 632
#define WH 186
#define RH 10
#define BTN_W 94
#define BTN_GAP 8
#define FOOT_Y (WY + WH - 18)
#define LIST_Y (WY + 28)
#define NV 11                          /* rows on screen                 */
#define MSG_Y (LIST_Y + NV * RH + 4)
#define ECOL 2                         /* the editor's button columns    */
#define EROWS (PADMAP_NBTN / ECOL)
#define ECOL_W 308
#define PCOLS 3                        /* the target picker's columns    */
#define PCOL_W 204

enum { V_LIST, V_EDIT, V_PICK };
enum { NAME_OFF, NAME_NEW, NAME_RENAME };

static struct sc_cfg cfg;
static char path[512];
static int open_, view, sel, top, ebtn, psel, ptop, del_armed;
static char names[PADMAP_MAX][PADMAP_NAME + 1];
static int nmaps;
static int naming;                    /* NAME_*: the name line is up    */
static char name_buf[PADMAP_NAME + 1];
static char msg[2][96];

static void say(const char *a, const char *b)
{
    snprintf(msg[0], sizeof msg[0], "%s", a ? a : "");
    snprintf(msg[1], sizeof msg[1], "%s", b ? b : "");
}

/* ---- psctrl.cfg ----------------------------------------------------- */

static void save(void)
{
    if (sc_save(&cfg, path) != 0)
        say("Could not save psctrl.cfg:", sc_save_error(&cfg));
}

static void write_list(void)
{
    char b[SC_LINE_LEN] = "";
    for (int i = 0; i < nmaps; i++) {
        if (i) strncat(b, " ", sizeof b - strlen(b) - 1);
        strncat(b, names[i], sizeof b - strlen(b) - 1);
    }
    sc_set(&cfg, "psctrl", "pad_maps", b);
}

static void act_key(const char *map, int btn, char *out, int n)
{
    snprintf(out, n, "map_%s_%s", map, padmap_btns[btn].name);
}

static void get_act(const char *map, int btn, uint16_t a[2])
{
    char k[SC_KEY_LEN], t[2][32] = { "", "" };
    a[0] = a[1] = 0;
    act_key(map, btn, k, sizeof k);
    const char *v = sc_get(&cfg, "psctrl", k);
    if (!v)
        return;
    const int n = sscanf(v, "%31s %31s", t[0], t[1]);
    for (int i = 0; i < n && i < 2; i++) {
        const int x = padmap_parse(t[i]);
        a[i] = x < 0 ? 0 : (uint16_t)x;
    }
}

static void set_act(const char *map, int btn, const uint16_t a[2])
{
    char k[SC_KEY_LEN], v[80] = "", t[32];
    act_key(map, btn, k, sizeof k);
    for (int i = 0; i < 2; i++)
        if (a[i]) {
            padmap_token(a[i], t, sizeof t);
            if (*v) strncat(v, " ", sizeof v - strlen(v) - 1);
            strncat(v, t, sizeof v - strlen(v) - 1);
        }
    sc_set(&cfg, "psctrl", k, *v ? v : NULL);
}

static int mapped_count(const char *map)
{
    int n = 0;
    for (int b = 0; b < PADMAP_NBTN; b++) {
        uint16_t a[2];
        get_act(map, b, a);
        n += (a[0] || a[1]);
    }
    return n;
}

static int find(const char *name)
{
    for (int i = 0; i < nmaps; i++)
        if (!strcmp(names[i], name))
            return i;
    return -1;
}

/* the profiles ([sections] other than psctrl/stl) whose pad_map is `map`
 * ("normal": no line, or normal), listed into out; the count */
static int used_by(const char *map, char *out, int n)
{
    static char secs[128][SC_SEC_LEN];
    const int ns = sc_sections(&cfg, secs, 128);
    int c = 0;
    if (out && n) out[0] = '\0';
    for (int i = 0; i < ns; i++) {
        if (!strcasecmp(secs[i], "psctrl") || !strcasecmp(secs[i], "stl"))
            continue;
        const char *v = sc_get(&cfg, secs[i], "pad_map");
        const char *m = (v && *v) ? v : "normal";
        if (strcasecmp(m, map))
            continue;
        if (out && n) {
            if (c) strncat(out, " ", (size_t)n - strlen(out) - 1);
            strncat(out, secs[i], (size_t)n - strlen(out) - 1);
        }
        c++;
    }
    return c;
}

/* every profile on `from` moves to `to` (NULL: the line goes) */
static void retarget(const char *from, const char *to)
{
    static char secs[128][SC_SEC_LEN];
    const int ns = sc_sections(&cfg, secs, 128);
    for (int i = 0; i < ns; i++) {
        const char *v = sc_get(&cfg, secs[i], "pad_map");
        if (v && !strcasecmp(v, from))
            sc_set(&cfg, secs[i], "pad_map", to);
    }
}

static void load(void)
{
    nmaps = 0;
    if (sc_load(&cfg, path) != 0) {
        say("Cannot read psctrl.cfg.", path);
        return;
    }
    const char *l = sc_get(&cfg, "psctrl", "pad_maps");
    if (l) {
        char buf[SC_LINE_LEN], *save_p = NULL;
        snprintf(buf, sizeof buf, "%s", l);
        for (char *w = strtok_r(buf, " ,", &save_p); w && nmaps < PADMAP_MAX;
             w = strtok_r(NULL, " ,", &save_p))
            if (padmap_name_ok(w) && find(w) < 0)
                snprintf(names[nmaps++], sizeof names[0], "%s", w);
    }
    /* a mapping is a profile's choice now (its Input tab), not [psctrl]'s */
    if (sc_get(&cfg, "psctrl", "pad_map")) {
        sc_set(&cfg, "psctrl", "pad_map", NULL);
        save();
    }
    /* the built-ins, each once: after that they are the user's to change or
     * delete. pad_maps_seeded lists the ones already written ("1" = the
     * first two, jaguar and spacecadet, from before it was a list), so a
     * built-in added later still arrives on an existing install. */
    const char *seeded_v = sc_get(&cfg, "psctrl", "pad_maps_seeded");
    char seeded[SC_LINE_LEN];
    snprintf(seeded, sizeof seeded, "%s",
             !seeded_v ? "" : strcmp(seeded_v, "1") == 0 ? "jaguar spacecadet" : seeded_v);
    int fresh = 0;
    for (int i = 0; i < padmap_nbuiltins; i++) {
        char pad[SC_LINE_LEN];
        snprintf(pad, sizeof pad, " %s ", seeded);
        char want[PADMAP_NAME + 3];
        snprintf(want, sizeof want, " %s ", padmap_builtins[i].name);
        if (!strstr(pad, want))
            fresh = 1;
    }
    if (fresh) {
        for (int i = 0; i < padmap_nbuiltins && nmaps < PADMAP_MAX; i++) {
            const struct padmap_builtin *bi = &padmap_builtins[i];
            char pad[SC_LINE_LEN], want[PADMAP_NAME + 3];
            snprintf(pad, sizeof pad, " %s ", seeded);
            snprintf(want, sizeof want, " %s ", bi->name);
            if (strstr(pad, want))
                continue;                /* written before: deleted or kept */
            size_t sl = strlen(seeded);
            snprintf(seeded + sl, sizeof seeded - sl, "%s%s", sl ? " " : "", bi->name);
            if (find(bi->name) >= 0)
                continue;
            snprintf(names[nmaps++], sizeof names[0], "%s", bi->name);
            for (int j = 0; bi->lines[j]; j++) {
                char b[16], t[64];
                if (sscanf(bi->lines[j], "%15s %63[^\n]", b, t) != 2)
                    continue;
                char k[SC_KEY_LEN];
                const int bx = padmap_btn_index(b);
                if (bx < 0) continue;
                act_key(bi->name, bx, k, sizeof k);
                sc_set(&cfg, "psctrl", k, t);
            }
        }
        write_list();
        sc_set(&cfg, "psctrl", "pad_maps_seeded", seeded);
        save();
    }
}

/* ---- the page's jobs ------------------------------------------------ */

static const char *row_name(int r) { return r == 0 ? "normal" : names[r - 1]; }

static void name_begin(int how)
{
    if (how == NAME_RENAME && sel == 0)
        return;
    if (how == NAME_NEW && nmaps >= PADMAP_MAX) {
        say("No room for another mapping.", NULL);
        return;
    }
    naming = how;
    if (how == NAME_RENAME)
        snprintf(name_buf, sizeof name_buf, "%s", names[sel - 1]);
    else
        name_buf[0] = '\0';
    say(how == NAME_NEW ? (sel ? "New mapping, a copy of the selected one." :
                                 "New mapping, every button normal to start with.")
                        : "Rename the mapping.",
        NULL);
}

static void name_done(void)
{
    const int how = naming;
    if (!padmap_name_ok(name_buf)) {
        say("A name is 1-16 letters, digits or -.", NULL);
        return;
    }
    if (find(name_buf) >= 0 && !(how == NAME_RENAME && !strcmp(names[sel - 1], name_buf))) {
        say("There is already a mapping with that name.", NULL);
        return;
    }
    naming = NAME_OFF;
    const char *from = sel ? names[sel - 1] : NULL;
    for (int b = 0; b < PADMAP_NBTN; b++) {
        uint16_t a[2] = { 0, 0 };
        if (from)
            get_act(from, b, a);
        if (how == NAME_RENAME) {
            const uint16_t z[2] = { 0, 0 };
            set_act(from, b, z);
        }
        set_act(name_buf, b, a);
    }
    if (how == NAME_RENAME) {
        retarget(names[sel - 1], name_buf);
        snprintf(names[sel - 1], sizeof names[0], "%s", name_buf);
    } else {
        snprintf(names[nmaps++], sizeof names[0], "%s", name_buf);
        sel = nmaps;
        if (sel >= top + NV) top = sel - NV + 1;
    }
    write_list();
    save();
    say(how == NAME_NEW ? "Made. Return edits it; a profile's Input tab picks it (pad_map)."
                        : "Renamed, and the profiles using it follow.", NULL);
}

static void delete_selected(void)
{
    if (sel == 0)
        return;
    if (!del_armed) {
        del_armed = 1;
        return;
    }
    del_armed = 0;
    const int i = sel - 1;
    const uint16_t z[2] = { 0, 0 };
    for (int b = 0; b < PADMAP_NBTN; b++)
        set_act(names[i], b, z);
    retarget(names[i], NULL);
    memmove(names[i], names[i + 1], (size_t)(nmaps - i - 1) * sizeof names[0]);
    nmaps--;
    if (sel > nmaps) sel = nmaps;
    if (sel < top) top = sel;
    write_list();
    save();
    say("Deleted; any profile that used it is back to Normal.", NULL);
}

static void edit_selected(void)
{
    if (sel == 0) {
        say("Normal is the pad as it always was, and stays that way.",
            "N makes a new mapping to change.");
        return;
    }
    view = V_EDIT;
    ebtn = 0;
    say(NULL, NULL);
}

static const char *emap(void) { return names[sel - 1]; }

static void pick_scroll(int n)
{
    if (psel < 0) psel = 0;
    if (psel >= n) psel = n - 1;
    while (psel < ptop) ptop -= NV;
    while (psel >= ptop + PCOLS * NV) ptop += NV;
    if (ptop < 0) ptop = 0;
}

static void pick_begin(void)
{
    uint16_t a[2];
    get_act(emap(), ebtn, a);
    const uint16_t *c;
    const int n = padmap_choices(ebtn, &c);
    psel = ptop = 0;
    for (int i = 0; i < n; i++)
        if (c[i] == a[0])
            psel = i;
    pick_scroll(n);
    view = V_PICK;
}

static void pick_done(void)
{
    const uint16_t *c;
    const int n = padmap_choices(ebtn, &c);
    if (psel < 0 || psel >= n)
        return;
    uint16_t a[2];
    get_act(emap(), ebtn, a);
    a[0] = c[psel];
    if (!a[0] || a[1] == a[0] || PT_TYPE(a[0]) == PT_NONE)
        a[1] = 0;
    set_act(emap(), ebtn, a);
    save();
    view = V_EDIT;
}

/* F: the button is the joystick's fire as well as its target */
static void toggle_fire(void)
{
    uint16_t a[2];
    get_act(emap(), ebtn, a);
    const uint16_t f = PT(PT_FIRE, 0);
    if (ebtn >= PADMAP_STICK0) {
        say("A stick has no fire to add.", NULL);
        return;
    }
    if (a[1] == f)
        a[1] = 0;
    else if (a[0] && a[0] != f && PT_TYPE(a[0]) != PT_NONE)
        a[1] = f;
    else {
        say("Give the button a target first; F then adds the joystick's fire.", NULL);
        return;
    }
    set_act(emap(), ebtn, a);
    save();
}

static void set_normal(void)
{
    const uint16_t z[2] = { 0, 0 };
    set_act(emap(), ebtn, z);
    save();
}

/* ---- drawing -------------------------------------------------------- */

static void frame(const char *title)
{
    g_fill(WX + 2, WY + 1, WW, WH, C_TEXT);
    g_fill(WX, WY, WW, WH, C_WHITE);
    g_fill(WX, WY, WW, 11, C_ACCENT);
    g_frame(WX, WY, WW, WH, C_TEXT);
    g_text(WX + 6, WY + 2, title, C_WHITE);
}

static int btn_x(int i) { return 16 + i * (BTN_W + BTN_GAP); }

static void button(int i, const char *label, int live)
{
    const int x = btn_x(i);
    g_fill(x, FOOT_Y, BTN_W, 12, C_FACE);
    g_frame(x, FOOT_Y, BTN_W, 12, C_TEXT);
    g_text(x + (BTN_W - g_text_w(label)) / 2, FOOT_Y + 2, label, live ? C_TEXT : C_DIM);
}

static void act_text(const uint16_t a[2], char *out, int n)
{
    char t0[32], t1[32];
    padmap_label(a[0], t0, sizeof t0);
    if (a[1] && a[1] == PT(PT_FIRE, 0))
        snprintf(out, n, "%s + fire", t0);
    else if (a[1]) {
        padmap_label(a[1], t1, sizeof t1);
        snprintf(out, n, "%s + %s", t0, t1);
    } else
        snprintf(out, n, "%s", t0);
}

static void draw_list(void)
{
    frame("Pad mappings");
    g_text(16, WY + 15, "Mapping            Buttons  Used by (profile pad_map)", C_ACCENT);
    for (int r = 0; r < NV && top + r <= nmaps; r++) {
        const int i = top + r, y = LIST_Y + r * RH, on = i == sel;
        if (on)
            g_fill(12, y - 1, WW - 20, RH, C_ACCENT);
        const int c = on ? C_WHITE : C_TEXT;
        const char *nm = row_name(i);
        g_textn(16, y, i == 0 ? "Normal" : nm, PADMAP_NAME + 2, c);
        char b[32];
        if (i == 0) snprintf(b, sizeof b, "-");
        else snprintf(b, sizeof b, "%d", mapped_count(nm));
        g_text(16 + 19 * 8, y, b, on ? C_WHITE : C_DIM);
        char ub[256];
        used_by(nm, ub, sizeof ub);
        g_textn(16 + 28 * 8, y, ub[0] ? ub : "-", 46, on ? C_WHITE : C_DIM);
    }
    if (top > 0)
        g_text(WX + WW - 20, LIST_Y, "^", C_ACCENT);
    if (top + NV <= nmaps)
        g_text(WX + WW - 20, LIST_Y + (NV - 1) * RH, "v", C_ACCENT);
    g_hline(12, MSG_Y - 3, WW - 20, C_DIM);
    if (naming) {
        char b[64];
        snprintf(b, sizeof b, "Name: %s_", name_buf);
        g_textn(16, MSG_Y, msg[0], 76, C_DIM);
        g_text(16, MSG_Y + RH, b, C_TEXT);
        button(0, "(Ret)OK", 1);
        button(5, "(Esc)Cancel", 1);
        return;
    }
    if (del_armed && sel) {
        char b[96];
        snprintf(b, sizeof b, "Delete %s? Press Delete again to delete it.", names[sel - 1]);
        g_textn(16, MSG_Y, b, 76, C_TEXT);
    } else if (msg[0][0] || msg[1][0]) {
        g_textn(16, MSG_Y, msg[0], 76, C_TEXT);
        g_textn(16, MSG_Y + RH, msg[1], 76, C_DIM);
    } else if (sel == 0) {
        g_textn(16, MSG_Y, "Normal: A fire, B X Y the STE pad's B C Option, Menu Space + Pause,", 76, C_DIM);
        g_textn(16, MSG_Y + RH, "the d-pad and stick the joystick; a profile's pad_key lines apply.", 76, C_DIM);
    } else {
        g_textn(16, MSG_Y, "Return changes its buttons. A profile uses it when its Input tab's", 76, C_DIM);
        g_textn(16, MSG_Y + RH, "pad_map names it (STL: the profile's settings, Input).", 76, C_DIM);
    }
    button(0, "(Ret)Edit", sel != 0);
    button(1, "(N)ew", nmaps < PADMAP_MAX);
    button(2, "(R)ename", sel != 0);
    button(3, "(Del)Delete", sel != 0);
    button(5, "(Esc)Close", 1);
}

static void draw_edit(void)
{
    char t[64];
    snprintf(t, sizeof t, "Pad mapping: %s", emap());
    frame(t);
    for (int c = 0; c < ECOL; c++)
        g_text(16 + c * ECOL_W, WY + 15, "Button             Does", C_ACCENT);
    for (int b = 0; b < PADMAP_NBTN; b++) {
        const int c = b / EROWS, r = b % EROWS;
        const int x = 16 + c * ECOL_W, y = LIST_Y + r * RH, on = b == ebtn;
        if (on)
            g_fill(x - 4, y - 1, ECOL_W - 4, RH, C_ACCENT);
        uint16_t a[2];
        get_act(emap(), b, a);
        act_text(a, t, sizeof t);
        g_textn(x, y, padmap_btns[b].label, 18, on ? C_WHITE : C_TEXT);
        g_textn(x + 19 * 8, y, t, 18, on ? C_WHITE : (a[0] || a[1]) ? C_TEXT : C_DIM);
    }
    g_text(16, LIST_Y + EROWS * RH + 4, "Sticks at Normal: the left is the joystick, the right does nothing.", C_DIM);
    g_hline(12, MSG_Y - 3, WW - 20, C_DIM);
    if (msg[0][0]) {
        g_textn(16, MSG_Y, msg[0], 76, C_TEXT);
        g_textn(16, MSG_Y + RH, msg[1], 76, C_DIM);
    } else {
        g_textn(16, MSG_Y, "Return chooses what the button does; F adds the joystick's fire;", 76, C_DIM);
        g_textn(16, MSG_Y + RH, "Delete puts it back to normal. Saved as you go.", 76, C_DIM);
    }
    button(0, "(Ret)Change", 1);
    button(1, "(F)ire too", 1);
    button(2, "(Del)Normal", 1);
    button(5, "(Esc)Back", 1);
}

static void draw_pick(void)
{
    char t[64];
    snprintf(t, sizeof t, "Pad mapping: %s - %s does", emap(), padmap_btns[ebtn].label);
    frame(t);
    const uint16_t *c;
    const int n = padmap_choices(ebtn, &c);
    for (int k = 0; k < PCOLS * NV && ptop + k < n; k++) {
        const int i = ptop + k, x = 16 + (k / NV) * PCOL_W, y = LIST_Y + (k % NV) * RH;
        if (i == psel)
            g_fill(x - 4, y - 1, PCOL_W - 4, RH, C_ACCENT);
        padmap_label(c[i], t, sizeof t);
        g_textn(x, y, t, 24, i == psel ? C_WHITE : C_TEXT);
    }
    if (ptop > 0)
        g_text(WX + WW - 20, LIST_Y, "^", C_ACCENT);
    if (ptop + PCOLS * NV < n)
        g_text(WX + WW - 20, LIST_Y + (NV - 1) * RH, "v", C_ACCENT);
    g_hline(12, MSG_Y - 3, WW - 20, C_DIM);
    g_textn(16, MSG_Y, "Arrows move; a letter or digit jumps to that key. Jaguar and Keypad", 76, C_DIM);
    g_textn(16, MSG_Y + RH, "are the STE/Falcon enhanced joypad port (a Jaguar pad and its keys).", 76, C_DIM);
    button(0, "(Ret)Choose", 1);
    button(5, "(Esc)Cancel", 1);
}

void map_draw(void)
{
    if (view == V_EDIT) draw_edit();
    else if (view == V_PICK) draw_pick();
    else draw_list();
}

/* ---- keys and the mouse --------------------------------------------- */

void map_open(const char *cfg_path)
{
    snprintf(path, sizeof path, "%s", cfg_path);
    open_ = 1;
    view = V_LIST;
    naming = NAME_OFF;
    del_armed = 0;
    say(NULL, NULL);
    load();
    sel = nmaps ? 1 : 0;
    top = 0;
}

int map_is_open(void) { return open_; }

static int name_key(struct si_event k)
{
    const size_t l = strlen(name_buf);
    switch (k.key) {
    case SI_ESC: naming = NAME_OFF; say(NULL, NULL); break;
    case SI_ENTER: name_done(); break;
    case SI_BACKSPACE: case SI_DELETE:
        if (l) name_buf[l - 1] = '\0';
        break;
    case SI_CHAR: {
        const char ch = (char)tolower((unsigned char)k.ch);
        if ((islower((unsigned char)ch) || isdigit((unsigned char)ch) || ch == '-') && l < PADMAP_NAME) {
            name_buf[l] = ch;
            name_buf[l + 1] = '\0';
        }
        break;
    }
    default: break;
    }
    return 0;
}

static int pick_key(struct si_event k)
{
    const uint16_t *c;
    const int n = padmap_choices(ebtn, &c);
    switch (k.key) {
    case SI_ESC:   view = V_EDIT; return 0;
    case SI_ENTER: case SI_SPACE: pick_done(); return 0;
    case SI_UP:    psel--; break;
    case SI_DOWN:  psel++; break;
    case SI_LEFT:  psel -= NV; break;
    case SI_RIGHT: psel += NV; break;
    case SI_HOME:  psel = 0; break;
    case SI_CHAR: {
        char want[8];
        snprintf(want, sizeof want, "Key %c", (char)toupper((unsigned char)k.ch));
        for (int s = 1; s <= n; s++) {
            const int i = (psel + s) % n;
            char t[32];
            padmap_label(c[i], t, sizeof t);
            if (!strcmp(t, want)) { psel = i; break; }
        }
        break;
    }
    default: break;
    }
    pick_scroll(n);
    return 0;
}

static int edit_key(struct si_event k)
{
    msg[0][0] = msg[1][0] = '\0';
    switch (k.key) {
    case SI_ESC:   view = V_LIST; return 0;
    case SI_ENTER: case SI_SPACE: pick_begin(); break;
    case SI_UP:    if (ebtn % EROWS) ebtn--; break;
    case SI_DOWN:  if (ebtn % EROWS < EROWS - 1) ebtn++; break;
    case SI_LEFT:  if (ebtn >= EROWS) ebtn -= EROWS; break;
    case SI_RIGHT: if (ebtn + EROWS < PADMAP_NBTN) ebtn += EROWS; break;
    case SI_HOME:  ebtn = 0; break;
    case SI_DELETE: case SI_BACKSPACE: set_normal(); break;
    case SI_CHAR:  if ((k.ch | 0x20) == 'f') toggle_fire(); break;
    default: break;
    }
    return 0;
}

int map_key(struct si_event k)
{
    if (!open_)
        return 1;
    if (view == V_PICK)
        return pick_key(k);
    if (view == V_EDIT)
        return edit_key(k);
    if (naming)
        return name_key(k);
    const int was_armed = del_armed;
    del_armed = 0;
    switch (k.key) {
    case SI_ESC:
        open_ = 0;
        return 1;
    case SI_UP:
        if (sel > 0) sel--;
        if (sel < top) top = sel;
        say(NULL, NULL);
        break;
    case SI_DOWN:
        if (sel < nmaps) sel++;
        if (sel >= top + NV) top = sel - NV + 1;
        say(NULL, NULL);
        break;
    case SI_HOME:
        sel = top = 0;
        break;
    case SI_ENTER: case SI_SPACE:
        edit_selected();
        break;
    case SI_DELETE: case SI_BACKSPACE:
        del_armed = was_armed;
        delete_selected();
        break;
    case SI_CHAR:
        switch (k.ch | 0x20) {
        case 'e': edit_selected(); break;
        case 'n': name_begin(NAME_NEW); break;
        case 'r': name_begin(NAME_RENAME); break;
        default: break;
        }
        break;
    default:
        break;
    }
    return 0;
}

static int which_button(int x, int y)
{
    if (y < FOOT_Y || y >= FOOT_Y + 12 || x < 16 || (x - 16) % (BTN_W + BTN_GAP) >= BTN_W)
        return -1;
    const int b = (x - 16) / (BTN_W + BTN_GAP);
    return b < 6 ? b : -1;
}

static int press(enum si_key key, char ch)
{
    struct si_event e = { key, SI_SRC_ST, ch };
    return map_key(e);
}

int map_click(int x, int y)
{
    if (!open_)
        return 1;
    const int b = which_button(x, y);
    if (view == V_PICK) {
        if (b == 0) return press(SI_ENTER, 0);
        if (b == 5) return press(SI_ESC, 0);
        if (y >= LIST_Y - 1 && y < LIST_Y - 1 + NV * RH && x >= 12) {
            const int col = (x - 12) / PCOL_W, row = (y - LIST_Y + 1) / RH;
            const uint16_t *c;
            const int n = padmap_choices(ebtn, &c);
            const int i = ptop + col * NV + row;
            if (col < PCOLS && i < n) {
                if (i == psel) pick_done();
                else psel = i;
            }
        }
        return 0;
    }
    if (view == V_EDIT) {
        if (b == 0) return press(SI_ENTER, 0);
        if (b == 1) return press(SI_CHAR, 'f');
        if (b == 2) return press(SI_DELETE, 0);
        if (b == 5) return press(SI_ESC, 0);
        if (y >= LIST_Y - 1 && y < LIST_Y - 1 + EROWS * RH && x >= 12) {
            const int col = (x - 12) / ECOL_W, row = (y - LIST_Y + 1) / RH;
            const int i = col * EROWS + row;
            if (col < ECOL && i < PADMAP_NBTN) {
                msg[0][0] = msg[1][0] = '\0';
                if (i == ebtn) pick_begin();
                else ebtn = i;
            }
        }
        return 0;
    }
    if (naming) {
        if (b == 0) return press(SI_ENTER, 0);
        if (b == 5) return press(SI_ESC, 0);
        return 0;
    }
    switch (b) {
    case 0: return press(SI_ENTER, 0);
    case 1: return press(SI_CHAR, 'n');
    case 2: return press(SI_CHAR, 'r');
    case 3: return press(SI_DELETE, 0);
    case 5: return press(SI_ESC, 0);
    default: break;
    }
    if (y >= LIST_Y - 1 && y < LIST_Y - 1 + NV * RH) {
        const int r = top + (y - LIST_Y + 1) / RH;
        if (r <= nmaps) {
            if (r == sel) edit_selected();
            else { sel = r; say(NULL, NULL); }
            del_armed = 0;
        }
    }
    return 0;
}
