/*
 * astos_prefs.h - the "ASTOS settings" window (see astos_prefs.c).
 */
#ifndef ASTOS_PREFS_H
#define ASTOS_PREFS_H

#include "astos.h"
#include "setup_input.h"

void prefs_open(const char *cfg_path, const struct env *envs, int nenv);
int  prefs_is_open(void);
void prefs_draw(void);
int  prefs_key(struct si_event k);       /* 1 = closed */
int  prefs_click(int x, int y);          /* 1 = closed */
int  prefs_hover(int x, int y);
int  prefs_wheel(int n);

#endif
