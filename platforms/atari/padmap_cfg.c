/*
 * padmap_cfg.c - see padmap_cfg.h.
 */
#include <stdio.h>
#include <string.h>

#include "padmap_cfg.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

void padmap_cfg_write_list(struct sc_cfg *c, const struct padmap_list *l)
{
    char b[SC_LINE_LEN] = "";
    for (int i = 0; i < l->n; i++) {
        if (i) strncat(b, " ", sizeof b - strlen(b) - 1);
        strncat(b, l->name[i], sizeof b - strlen(b) - 1);
    }
    sc_set(c, "psctrl", "pad_maps", b);
}

static void act_key(const char *map, int btn, char *out, int n)
{
    snprintf(out, n, "map_%s_%s", map, padmap_btns[btn].name);
}

void padmap_cfg_get(const struct sc_cfg *c, const char *map, int btn, uint16_t a[2])
{
    char k[SC_KEY_LEN], t[2][32] = { "", "" };
    a[0] = a[1] = 0;
    act_key(map, btn, k, sizeof k);
    const char *v = sc_get(c, "psctrl", k);
    if (!v)
        return;
    const int n = sscanf(v, "%31s %31s", t[0], t[1]);
    for (int i = 0; i < n && i < 2; i++) {
        const int x = padmap_parse(t[i]);
        a[i] = x < 0 ? 0 : (uint16_t)x;
    }
}

void padmap_cfg_set(struct sc_cfg *c, const char *map, int btn, const uint16_t a[2])
{
    char k[SC_KEY_LEN], v[80] = "", t[32];
    act_key(map, btn, k, sizeof k);
    for (int i = 0; i < 2; i++)
        if (a[i]) {
            padmap_token(a[i], t, sizeof t);
            if (*v) strncat(v, " ", sizeof v - strlen(v) - 1);
            strncat(v, t, sizeof v - strlen(v) - 1);
        }
    sc_set(c, "psctrl", k, *v ? v : NULL);
}

int padmap_list_find(const struct padmap_list *l, const char *name)
{
    for (int i = 0; i < l->n; i++)
        if (!strcmp(l->name[i], name))
            return i;
    return -1;
}

int padmap_cfg_list(struct sc_cfg *c, struct padmap_list *l)
{
    l->n = 0;
    const char *v0 = sc_get(c, "psctrl", "pad_maps");
    if (v0) {
        char buf[SC_LINE_LEN], *save_p = NULL;
        snprintf(buf, sizeof buf, "%s", v0);
        for (char *w = strtok_r(buf, " ,", &save_p); w && l->n < PADMAP_MAX;
             w = strtok_r(NULL, " ,", &save_p))
            if (padmap_name_ok(w) && padmap_list_find(l, w) < 0)
                snprintf(l->name[l->n++], sizeof l->name[0], "%s", w);
    }
    /* the built-ins, each once: after that they are the user's to change or
     * delete. pad_maps_seeded lists the ones already written ("1" = the
     * first two, jaguar and spacecadet, from before it was a list), so a
     * built-in added later still arrives on an existing install. */
    const char *seeded_v = sc_get(c, "psctrl", "pad_maps_seeded");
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
        for (int i = 0; i < padmap_nbuiltins && l->n < PADMAP_MAX; i++) {
            const struct padmap_builtin *bi = &padmap_builtins[i];
            char pad[SC_LINE_LEN], want[PADMAP_NAME + 3];
            snprintf(pad, sizeof pad, " %s ", seeded);
            snprintf(want, sizeof want, " %s ", bi->name);
            if (strstr(pad, want))
                continue;                /* written before: deleted or kept */
            size_t sl = strlen(seeded);
            snprintf(seeded + sl, sizeof seeded - sl, "%s%s", sl ? " " : "", bi->name);
            if (padmap_list_find(l, bi->name) >= 0)
                continue;
            snprintf(l->name[l->n++], sizeof l->name[0], "%s", bi->name);
            for (int j = 0; bi->lines[j]; j++) {
                char b[16], t[64];
                if (sscanf(bi->lines[j], "%15s %63[^\n]", b, t) != 2)
                    continue;
                char k[SC_KEY_LEN];
                const int bx = padmap_btn_index(b);
                if (bx < 0) continue;
                act_key(bi->name, bx, k, sizeof k);
                sc_set(c, "psctrl", k, t);
            }
        }
        padmap_cfg_write_list(c, l);
        sc_set(c, "psctrl", "pad_maps_seeded", seeded);
    }
    return fresh;
}

