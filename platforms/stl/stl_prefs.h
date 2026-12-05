/*
 * stl_prefs.h - the "STL settings" window (see stl_prefs.c).
 */
#ifndef STL_PREFS_H
#define STL_PREFS_H

#include "stl.h"
#include "setup_input.h"

void prefs_open(const char *cfg_path, const struct env *envs, int nenv);
int  prefs_is_open(void);
void prefs_draw(void);
int  prefs_key(struct si_event k);       /* 1 = closed */
int  prefs_click(int x, int y);          /* 1 = closed */
int  prefs_hover(int x, int y);
int  prefs_wheel(int n);

#endif
