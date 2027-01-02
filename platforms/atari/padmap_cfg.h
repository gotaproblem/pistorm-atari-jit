/*
 * padmap_cfg.h - the pad mappings as psctrl.cfg keeps them (padmap.h has
 * the format): the one place that reads and writes them, for STL's Pad
 * mappings page (stl_map.c) and PSPAD's host side (padlive.c).
 */
#ifndef PADMAP_CFG_H
#define PADMAP_CFG_H

#include <stdint.h>
#include "padmap.h"
#include "setup/setup_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

struct padmap_list {
    char name[PADMAP_MAX][PADMAP_NAME + 1];
    int  n;
};
int  padmap_list_find(const struct padmap_list *l, const char *name);

/* the mappings in page order; writes the built-ins in the first time (each
 * once). 1 = c was changed by that and wants saving */
int  padmap_cfg_list(struct sc_cfg *c, struct padmap_list *l);
void padmap_cfg_write_list(struct sc_cfg *c, const struct padmap_list *l);

/* what button btn does in a mapping: two targets, 0 = normal / none */
void padmap_cfg_get(const struct sc_cfg *c, const char *map, int btn, uint16_t a[2]);
void padmap_cfg_set(struct sc_cfg *c, const char *map, int btn, const uint16_t a[2]);

#ifdef __cplusplus
}
#endif
#endif
