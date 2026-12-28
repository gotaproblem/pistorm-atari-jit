/*
 * stl_map.h - STL's Pad mappings page (start menu *Pad mappings...*):
 * named mappings of the Xbox pad's buttons, kept in psctrl.cfg [psctrl]
 * (pad_maps, map_<name>_<button>; padmap.h). A profile picks one with
 * its own pad_map line, on its settings' Input tab; the emulator loads
 * it at launch.
 *
 * The first time the page opens it writes the built-in mappings (Jaguar,
 * Space Cadet) into psctrl.cfg, where they can be edited like any other.
 * Normal is the pad as it always was and is not edited.
 */
#ifndef STL_MAP_H
#define STL_MAP_H

#include "setup_input.h"

void map_open(const char *cfg_path);
int  map_is_open(void);
void map_draw(void);
int  map_key(struct si_event k);   /* 1 = closed: re-read psctrl.cfg      */
int  map_click(int x, int y);      /* 1 = closed                          */

#endif
