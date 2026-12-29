/*
 * padmap.c - see padmap.h.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "padmap.h"
#include "joy_usb.h"

const struct padmap_btn padmap_btns[PADMAP_NBTN] = {
    { "a",      "A",                  JOYB_A },
    { "b",      "B",                  JOYB_B },
    { "x",      "X",                  JOYB_X },
    { "y",      "Y",                  JOYB_Y },
    { "lb",     "LB  left bumper",    JOYB_LB },
    { "rb",     "RB  right bumper",   JOYB_RB },
    { "lt",     "LT  left trigger",   JOYB_LT },
    { "rt",     "RT  right trigger",  JOYB_RT },
    { "back",   "View  (back)",       JOYB_SELECT },
    { "start",  "Menu  (start)",      JOYB_START },
    { "l3",     "L3  left stick in",  JOYB_L3 },
    { "r3",     "R3  right stick in", JOYB_R3 },
    { "dup",    "D-pad up",           JOYB_DUP },
    { "ddown",  "D-pad down",         JOYB_DDOWN },
    { "dleft",  "D-pad left",         JOYB_DLEFT },
    { "dright", "D-pad right",        JOYB_DRIGHT },
    { "ls",     "Left stick",         JOYB_LS },
    { "rs",     "Right stick",        JOYB_RS },
};

int padmap_btn_index(const char *name)
{
    if (!strcasecmp(name, "select")) name = "back";
    for (int i = 0; i < PADMAP_NBTN; i++)
        if (!strcasecmp(name, padmap_btns[i].name))
            return i;
    return -1;
}

/* ---- ST keys -------------------------------------------------------- */

/* the names the page offers, in its order; the first name of a scancode
 * is the one written */
static const struct { const char *name, *label; uint8_t sc; } keys[] = {
    { "space", "Space", 0x39 }, { "return", "Return", 0x1C }, { "esc", "Esc", 0x01 },
    { "tab", "Tab", 0x0F }, { "backspace", "Backspace", 0x0E },
    { "up", "Cursor up", 0x48 }, { "down", "Cursor down", 0x50 },
    { "left", "Cursor left", 0x4B }, { "right", "Cursor right", 0x4D },
    { "lshift", "Left Shift", 0x2A }, { "rshift", "Right Shift", 0x36 },
    { "control", "Control", 0x1D }, { "alternate", "Alternate", 0x38 },
    { "capslock", "Caps Lock", 0x3A }, { "help", "Help", 0x62 }, { "undo", "Undo", 0x61 },
    { "insert", "Insert", 0x52 }, { "home", "Clr Home", 0x47 }, { "delete", "Delete", 0x53 },
    { "f1", "F1", 0x3B }, { "f2", "F2", 0x3C }, { "f3", "F3", 0x3D }, { "f4", "F4", 0x3E },
    { "f5", "F5", 0x3F }, { "f6", "F6", 0x40 }, { "f7", "F7", 0x41 }, { "f8", "F8", 0x42 },
    { "f9", "F9", 0x43 }, { "f10", "F10", 0x44 },
    { "a", "A", 0x1E }, { "b", "B", 0x30 }, { "c", "C", 0x2E }, { "d", "D", 0x20 },
    { "e", "E", 0x12 }, { "f", "F", 0x21 }, { "g", "G", 0x22 }, { "h", "H", 0x23 },
    { "i", "I", 0x17 }, { "j", "J", 0x24 }, { "k", "K", 0x25 }, { "l", "L", 0x26 },
    { "m", "M", 0x32 }, { "n", "N", 0x31 }, { "o", "O", 0x18 }, { "p", "P", 0x19 },
    { "q", "Q", 0x10 }, { "r", "R", 0x13 }, { "s", "S", 0x1F }, { "t", "T", 0x14 },
    { "u", "U", 0x16 }, { "v", "V", 0x2F }, { "w", "W", 0x11 }, { "x", "X", 0x2D },
    { "y", "Y", 0x15 }, { "z", "Z", 0x2C },
    { "1", "1", 0x02 }, { "2", "2", 0x03 }, { "3", "3", 0x04 }, { "4", "4", 0x05 },
    { "5", "5", 0x06 }, { "6", "6", 0x07 }, { "7", "7", 0x08 }, { "8", "8", 0x09 },
    { "9", "9", 0x0A }, { "0", "0", 0x0B },
    { "minus", "-", 0x0C }, { "equals", "=", 0x0D }, { "lbracket", "[", 0x1A },
    { "rbracket", "]", 0x1B }, { "semicolon", ";", 0x27 }, { "quote", "'", 0x28 },
    { "backquote", "`", 0x29 }, { "backslash", "\\", 0x2B }, { "comma", ",", 0x33 },
    { "dot", ".", 0x34 }, { "slash", "/", 0x35 },
    /* other spellings, read but not offered */
    { "enter", NULL, 0x1C }, { "ctrl", NULL, 0x1D }, { "alt", NULL, 0x38 },
    { "shift", NULL, 0x2A }, { "period", NULL, 0x34 }, { "clrhome", NULL, 0x47 },
    { "/", NULL, 0x35 }, { ".", NULL, 0x34 }, { ",", NULL, 0x33 }, { "-", NULL, 0x0C },
    { "=", NULL, 0x0D }, { ";", NULL, 0x27 },
};
#define NKEYS ((int)(sizeof keys / sizeof keys[0]))

int padmap_key_sc(const char *k)
{
    if (k[0] == '$' || (k[0] == '0' && (k[1] == 'x' || k[1] == 'X'))) {
        char *end;
        long v = strtol(k + (k[0] == '$' ? 1 : 2), &end, 16);
        return (*end == '\0' && v > 0 && v < 128) ? (int)v : -1;
    }
    for (int i = 0; i < NKEYS; i++)
        if (!strcasecmp(k, keys[i].name))
            return keys[i].sc;
    return -1;
}

static int key_of(int sc)
{
    for (int i = 0; i < NKEYS; i++)
        if (keys[i].sc == sc)
            return i;
    return -1;
}

/* ---- targets -------------------------------------------------------- */

static const char *const joy_tok[] = { "joy_up", "joy_down", "joy_left", "joy_right" };
static const char *const joy_lab[] = { "Joystick up", "Joystick down", "Joystick left", "Joystick right" };
static const char *const jag_tok[] = { "jag_a", "jag_b", "jag_c", "jag_option", "jag_pause" };
static const char *const jag_lab[] = { "Jaguar A", "Jaguar B", "Jaguar C", "Jaguar Option", "Jaguar Pause" };
static const char *const mouse_tok[] = { "mouse_left", "mouse_right" };
static const char *const mouse_lab[] = { "Mouse left button", "Mouse right button" };
static const char *const stick_tok[] = { "stick_wasd", "stick_arrows", "stick_mouse" };
static const char *const stick_lab[] = { "Keys W A S D", "Cursor keys", "Mouse" };

int padmap_parse(const char *t)
{
    if (!strcasecmp(t, "normal")) return PT_NORMAL;
    if (!strcasecmp(t, "none"))   return PT(PT_NONE, 0);
    if (!strcasecmp(t, "fire"))   return PT(PT_FIRE, 0);
    for (int i = 0; i < 4; i++)
        if (!strcasecmp(t, joy_tok[i])) return PT(PT_JOY, i);
    for (int i = 0; i < 5; i++)
        if (!strcasecmp(t, jag_tok[i])) return PT(PT_JAG, i);
    for (int i = 0; i < 2; i++)
        if (!strcasecmp(t, mouse_tok[i])) return PT(PT_MOUSE, i);
    for (int i = 0; i < 3; i++)
        if (!strcasecmp(t, stick_tok[i])) return PT(PT_STICK, i);
    if (!strncasecmp(t, "kp_", 3)) {
        const char *v = t + 3;
        if (!strcasecmp(v, "star")) return PT(PT_KP, PK_STAR);
        if (!strcasecmp(v, "hash")) return PT(PT_KP, PK_HASH);
        if (v[0] >= '0' && v[0] <= '9' && !v[1]) return PT(PT_KP, v[0] - '0');
        return -1;
    }
    if (!strncasecmp(t, "key_", 4)) {
        const int sc = padmap_key_sc(t + 4);
        return sc < 0 ? -1 : PT(PT_KEY, sc);
    }
    return -1;
}

void padmap_token(uint16_t x, char *out, int n)
{
    const int v = PT_VAL(x);
    switch (PT_TYPE(x)) {
    case PT_NONE: snprintf(out, n, "none"); break;
    case PT_FIRE: snprintf(out, n, "fire"); break;
    case PT_JOY:  snprintf(out, n, "%s", joy_tok[v & 3]); break;
    case PT_JAG:  snprintf(out, n, "%s", jag_tok[v % 5]); break;
    case PT_MOUSE: snprintf(out, n, "%s", mouse_tok[v & 1]); break;
    case PT_STICK: snprintf(out, n, "%s", stick_tok[v % 3]); break;
    case PT_KP:
        if (v == PK_STAR) snprintf(out, n, "kp_star");
        else if (v == PK_HASH) snprintf(out, n, "kp_hash");
        else snprintf(out, n, "kp_%d", v);
        break;
    case PT_KEY: {
        const int k = key_of(v);
        if (k >= 0) snprintf(out, n, "key_%s", keys[k].name);
        else snprintf(out, n, "key_$%02X", v);
        break;
    }
    default: snprintf(out, n, "normal"); break;
    }
}

void padmap_label(uint16_t x, char *out, int n)
{
    const int v = PT_VAL(x);
    switch (PT_TYPE(x)) {
    case PT_NONE: snprintf(out, n, "Nothing"); break;
    case PT_FIRE: snprintf(out, n, "Joystick fire"); break;
    case PT_JOY:  snprintf(out, n, "%s", joy_lab[v & 3]); break;
    case PT_JAG:  snprintf(out, n, "%s", jag_lab[v % 5]); break;
    case PT_MOUSE: snprintf(out, n, "%s", mouse_lab[v & 1]); break;
    case PT_STICK: snprintf(out, n, "%s", stick_lab[v % 3]); break;
    case PT_KP:
        if (v == PK_STAR) snprintf(out, n, "Keypad *");
        else if (v == PK_HASH) snprintf(out, n, "Keypad #");
        else snprintf(out, n, "Keypad %d", v);
        break;
    case PT_KEY: {
        const int k = key_of(v);
        if (k >= 0 && keys[k].label) snprintf(out, n, "Key %s", keys[k].label);
        else snprintf(out, n, "Key $%02X", v);
        break;
    }
    default: snprintf(out, n, "Normal"); break;
    }
}

int padmap_fits(int btn, uint16_t t)
{
    const int stick = btn >= PADMAP_STICK0;
    switch (PT_TYPE(t)) {
    case PT_NORMAL: case PT_NONE: return 1;
    case PT_STICK:  return stick;
    default:        return !stick;
    }
}

int padmap_choices(int btn, const uint16_t **list)
{
    static uint16_t c[128], s[8];
    static int nc, ns;
    if (btn >= PADMAP_STICK0) {
        if (!ns) {
            s[ns++] = PT_NORMAL;
            s[ns++] = PT(PT_NONE, 0);
            for (int i = 0; i < 3; i++) s[ns++] = PT(PT_STICK, i);
        }
        *list = s;
        return ns;
    }
    if (!nc) {
        c[nc++] = PT_NORMAL;
        c[nc++] = PT(PT_NONE, 0);
        c[nc++] = PT(PT_FIRE, 0);
        for (int i = 0; i < 4; i++) c[nc++] = PT(PT_JOY, i);
        for (int i = 0; i < 5; i++) c[nc++] = PT(PT_JAG, i);
        for (int i = 0; i < 2; i++) c[nc++] = PT(PT_MOUSE, i);
        for (int i = 1; i <= 9; i++) c[nc++] = PT(PT_KP, i);
        c[nc++] = PT(PT_KP, 0);
        c[nc++] = PT(PT_KP, PK_STAR);
        c[nc++] = PT(PT_KP, PK_HASH);
        for (int i = 0; i < NKEYS && keys[i].label; i++) c[nc++] = PT(PT_KEY, keys[i].sc);
    }
    *list = c;
    return nc;
}

/* ---- built-ins ------------------------------------------------------ */

/* the Jaguar's three buttons run C B A from left to right, the Xbox row
 * X A B: by position. View/Menu are Option/Pause; the shoulders, triggers,
 * Y and the stick clicks are the keypad keys games use most (* # with
 * Option resets; 1-5 weapons). A is the ST joystick's fire as well. */
static const char *const jaguar[] = {
    "x jag_c", "a jag_b fire", "b jag_a", "back jag_option", "start jag_pause",
    "lb kp_star", "rb kp_hash", "lt kp_1", "rt kp_2", "y kp_3", "l3 kp_4", "r3 kp_5",
    NULL
};
/* 3D Pinball Space Cadet (Falcon): flippers on the shoulders and triggers */
static const char *const spacecadet[] = {
    "lb key_z", "lt key_z", "rb key_slash", "rt key_slash", "a key_down",
    "x key_x", "b key_dot", "y key_up", "start key_p", "back key_f2",
    NULL
};
/* Basilisk II (Mac): the Atari port does nothing with joystick packets and
 * Mac games play from the keyboard, so the pad is keys. D-pad = cursor
 * keys; the face buttons are the keys games use most. Basilisk maps the
 * ST's Alternate to the Mac's Command (apple) key; the Mac's Option has
 * no ST key. The left stick stays the joystick (nothing in Basilisk). */
static const char *const basilisk[] = {
    "dup key_up", "ddown key_down", "dleft key_left", "dright key_right",
    "a key_space", "b key_return", "x key_control", "y key_alternate",
    "lb key_lshift", "rb key_rshift", "start key_esc", "back key_tab",
    NULL
};
/* Dread (KK/Altair, Atari ST): read from the game's own IKBD handler
 * and key tests - W S forward/back, A D strafe, Q E turn, 1-9 weapons,
 * Space opens and uses, Esc the menu (whose cursor keys, W S A D, Return
 * and Space work too), mouse X turns, a mouse button fires. The left
 * stick walks and strafes, the right one turns like the mouse. */
static const char *const dread[] = {
    "ls stick_wasd", "rs stick_mouse",
    "rt mouse_left", "lt mouse_right",
    "lb key_q", "rb key_e", "a key_space", "b key_return",
    "dup key_1", "dright key_2", "ddown key_3", "dleft key_4",
    "x key_5", "y key_6", "start key_esc",
    NULL
};
const struct padmap_builtin padmap_builtins[] = {
    { "jaguar", jaguar }, { "spacecadet", spacecadet }, { "basilisk", basilisk },
    { "dread", dread },
};
const int padmap_nbuiltins = 4;

int padmap_name_ok(const char *s)
{
    int n = 0;
    for (; s[n]; n++)
        if (!(islower((unsigned char)s[n]) || isdigit((unsigned char)s[n]) || s[n] == '-'))
            return 0;
    return n > 0 && n <= PADMAP_NAME && strcmp(s, "normal") && strcmp(s, "none");
}
