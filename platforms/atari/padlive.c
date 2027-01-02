/*
 * padlive.c - see padlive.h.
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "joy_usb.h"
#include "padlive.h"
#include "padmap_cfg.h"

void psctrl_guest_write(uint32_t addr, const void *src, uint32_t n);
void psctrl_guest_read(uint32_t addr, char *dst, uint32_t n);

static struct sc_cfg cfg;
static struct padmap_list maps;            /* mapping m is maps.name[m - 1] */
static char path[512], section[SC_SEC_LEN];
static char used[PADMAP_NAME + 1];         /* "" = Normal */
static int loaded;

static int load(void)
{
    loaded = path[0] && sc_load(&cfg, path) == 0;
    if (!loaded) {
        maps.n = 0;
        return PSPAD_E_BAD;
    }
    if (padmap_cfg_list(&cfg, &maps))
        sc_save(&cfg, path);
    return 0;
}

static int save(void)
{
    if (sc_save(&cfg, path) == 0)
        return 0;
    printf("[JOY] PSPAD: cannot save %s: %s\n", path, sc_save_error(&cfg));
    load();                                /* show what is really there */
    return PSPAD_E_SAVE;
}

static const char *name_of(unsigned m) { return m ? maps.name[m - 1] : "normal"; }
static int map_ok(unsigned m) { return m <= (unsigned)maps.n; }
static int index_of(const char *name)
{
    return name && *name ? padmap_list_find(&maps, name) + 1 : 0;
}

/* the profile's pad_key for button b: a target, 0 = none (Normal only) */
static uint16_t pad_key_of(int b)
{
    const char *v;
    uint16_t t = 0;
    for (int n = 0; (v = sc_get_n(&cfg, section, "pad_key", n)); n++) {
        char btn[16], key[24];
        if (sscanf(v, "%15s %23s", btn, key) != 2 || padmap_btn_index(btn) != b)
            continue;
        const int sc = padmap_key_sc(key);
        if (sc >= 0)
            t = PT(PT_KEY, sc);
    }
    return t;
}

/* the mapping in use, to the pads. Normal is the table in joy_usb.c and the
 * profile's pad_key lines, as at start */
static void apply(void)
{
    uint16_t act[PADMAP_NBTN][2];
    const int m = index_of(used);
    memset(act, 0, sizeof act);
    for (int b = 0; m && b < PADMAP_NBTN; b++)
        padmap_cfg_get(&cfg, used, b, act[b]);
    for (int b = 0; !m && b < PADMAP_NBTN; b++)
        act[b][0] = pad_key_of(b);
    joy_usb_map_live(act);
    printf("[JOY] pad mapping now: %s\n", m ? used : "normal");
}

void padlive_init(const char *cfg_path, const char *sec, const char *map)
{
    snprintf(path, sizeof path, "%s", cfg_path);
    snprintf(section, sizeof section, "%s", sec ? sec : "");
    snprintf(used, sizeof used, "%s",
             map && strcasecmp(map, "normal") && strcasecmp(map, "none") ? map : "");
}

/* what Normal is, in words (joy_usb.c's own table; order of padmap_btns) */
static const char *const normal_does[PADMAP_NBTN] = {
    "Fire, pad A", "Pad B", "Pad C", "Pad Option", "Nothing", "Nothing", "Nothing",
    "Nothing", "Nothing", "Space, pad Pause", "Nothing", "Nothing",
    "Up", "Down", "Left", "Right", "Joystick", "Nothing",
};

static void label(unsigned m, unsigned b, char *s, int n)
{
    uint16_t a[2] = { 0, 0 };
    char t[32];
    if (m)
        padmap_cfg_get(&cfg, name_of(m), (int)b, a);
    else if (!(a[0] = pad_key_of((int)b))) {
        snprintf(s, n, "%s", normal_does[b]);
        return;
    }
    padmap_label(a[0], t, sizeof t);
    if (a[1] == PT(PT_FIRE, 0))
        snprintf(s, n, "%s + fire", t);
    else if (a[1]) {
        char u[32];
        padmap_label(a[1], u, sizeof u);
        snprintf(s, n, "%s + %s", t, u);
    } else
        snprintf(s, n, "%s", t);
}

static int32_t info(uint32_t what)
{
    switch (what) {
    case PSI_ENABLED: return JOY_USB_enabled;
    case PSI_PADS:    return joy_usb_count();
    case PSI_MAPS:    return maps.n + 1;
    case PSI_USED:    return index_of(used);
    case PSI_KEPT:    return index_of(sc_get(&cfg, section, "pad_map"));
    case PSI_BUTTONS: return PADMAP_NBTN;
    case PSI_HELD: {
        const unsigned h = joy_usb_held();
        int32_t v = 0;
        for (int b = 0; b < PADMAP_NBTN; b++)
            if (h & padmap_btns[b].bit)
                v |= 1 << b;
        return v;
    }
    default: return PSPAD_E_BAD;
    }
}

static int32_t str(const uint32_t p[4])
{
    char s[80] = "";
    const uint32_t i = p[1], hi = i >> 8, lo = i & 255;
    switch (p[0]) {
    case PSS_MAP:
        if (!map_ok(i)) return PSPAD_E_BAD;
        snprintf(s, sizeof s, "%s", i ? name_of(i) : "Normal");
        break;
    case PSS_BUTTON:
        if (i >= PADMAP_NBTN) return PSPAD_E_BAD;
        snprintf(s, sizeof s, "%s", padmap_btns[i].label);
        break;
    case PSS_DOES:
        if (!map_ok(hi) || lo >= PADMAP_NBTN) return PSPAD_E_BAD;
        label(hi, lo, s, sizeof s);
        break;
    case PSS_TARGET: {
        const uint16_t *c;
        if (hi >= PADMAP_NBTN || lo >= (uint32_t)padmap_choices((int)hi, &c)) return PSPAD_E_BAD;
        padmap_label(c[lo], s, sizeof s);
        break;
    }
    case PSS_PAD:     snprintf(s, sizeof s, "%s", i < JOY_USB_MAX_PADS ? joy_usb_name((int)i) : ""); break;
    case PSS_PROFILE: snprintf(s, sizeof s, "%s", section); break;
    default: return PSPAD_E_BAD;
    }
    if (p[2] && p[3]) {
        if (strlen(s) >= p[3])
            s[p[3] < sizeof s ? p[3] - 1 : sizeof s - 1] = '\0';
        psctrl_guest_write(p[2], s, (uint32_t)strlen(s) + 1);
    }
    return (int32_t)strlen(s);
}

/* a change to mapping m's button b: on a fresh copy of the file, so nothing
 * another program saved meanwhile is undone. 0 or PSPAD_E_* */
static int32_t change(uint32_t m, uint32_t b, int fire, uint32_t k)
{
    char nm[PADMAP_NAME + 1];
    uint16_t a[2];
    if (!m || !map_ok(m) || b >= PADMAP_NBTN)
        return PSPAD_E_BAD;
    snprintf(nm, sizeof nm, "%s", name_of(m));
    if (load() != 0 || padmap_list_find(&maps, nm) < 0)
        return PSPAD_E_BAD;
    padmap_cfg_get(&cfg, nm, (int)b, a);
    if (fire) {
        const uint16_t f = PT(PT_FIRE, 0);
        if (a[1] == f)
            a[1] = 0;
        else if (b < PADMAP_STICK0 && a[0] && a[0] != f && PT_TYPE(a[0]) != PT_NONE)
            a[1] = f;
        else
            return PSPAD_E_BAD;
    } else {
        const uint16_t *c;
        if (k >= (uint32_t)padmap_choices((int)b, &c))
            return PSPAD_E_BAD;
        a[0] = c[k];
        if (!a[0] || a[1] == a[0] || PT_TYPE(a[0]) == PT_NONE)
            a[1] = 0;
    }
    padmap_cfg_set(&cfg, nm, (int)b, a);
    const int r = save();
    if (!strcmp(nm, used))
        apply();
    return r;
}

static int32_t make(uint32_t from, uint32_t ptr)
{
    char nm[32], src[PADMAP_NAME + 1];
    psctrl_guest_read(ptr, nm, sizeof nm);
    if (!map_ok(from))
        return PSPAD_E_BAD;
    snprintf(src, sizeof src, "%s", name_of(from));
    if (!padmap_name_ok(nm))
        return PSPAD_E_NAME;
    if (load() != 0)
        return PSPAD_E_BAD;
    if (padmap_list_find(&maps, nm) >= 0)
        return PSPAD_E_TAKEN;
    if (maps.n >= PADMAP_MAX)
        return PSPAD_E_FULL;
    for (int b = 0; b < PADMAP_NBTN; b++) {
        uint16_t a[2] = { 0, 0 };
        if (from)
            padmap_cfg_get(&cfg, src, b, a);
        padmap_cfg_set(&cfg, nm, b, a);
    }
    snprintf(maps.name[maps.n++], sizeof maps.name[0], "%.16s", nm);
    padmap_cfg_write_list(&cfg, &maps);
    const int r = save();
    return r ? r : maps.n;
}

int32_t padlive_call(uint32_t op, const uint32_t p[4])
{
    if (op == PSPAD_VERSION)
        return PSPAD_API_VERSION;
    if ((!loaded || op == PSPAD_RELOAD) && load() != 0)
        return op == PSPAD_INFO && p[0] == PSI_ENABLED ? JOY_USB_enabled : PSPAD_E_BAD;
    switch (op) {
    case PSPAD_INFO:    return info(p[0]);
    case PSPAD_STR:     return str(p);
    case PSPAD_USE:
        if (!map_ok(p[0]))
            return PSPAD_E_BAD;
        snprintf(used, sizeof used, "%s", p[0] ? name_of(p[0]) : "");
        apply();
        return 0;
    case PSPAD_KEEP:
        if (!section[0] || load() != 0)
            return PSPAD_E_BAD;
        if (sc_set(&cfg, section, "pad_map", index_of(used) ? used : NULL) != 0)
            return PSPAD_E_SAVE;
        return save();
    case PSPAD_TARGETS: {
        const uint16_t *c;
        return p[0] < PADMAP_NBTN ? padmap_choices((int)p[0], &c) : PSPAD_E_BAD;
    }
    case PSPAD_TARGET: {
        uint16_t a[2] = { 0, 0 };
        const uint16_t *c;
        if (!map_ok(p[0]) || p[1] >= PADMAP_NBTN)
            return PSPAD_E_BAD;
        if (p[0])
            padmap_cfg_get(&cfg, name_of(p[0]), (int)p[1], a);
        for (int i = padmap_choices((int)p[1], &c) - 1; i > 0; i--)
            if (c[i] == a[0])
                return i;
        return 0;
    }
    case PSPAD_SET:     return change(p[0], p[1], 0, p[2]);
    case PSPAD_FIRE:    return change(p[0], p[1], 1, 0);
    case PSPAD_NEW:     return make(p[0], p[1]);
    case PSPAD_RELOAD:  return 0;
    default:            return PSPAD_E_BAD;
    }
}
