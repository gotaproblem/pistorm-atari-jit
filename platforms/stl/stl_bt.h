/*
 * stl_bt.h - STL's Bluetooth window (F9, or *Bluetooth...* in the start
 * menu): find, pair, connect and forget Bluetooth game controllers.
 *
 * BlueZ does the work; STL runs two scripts beside it, in a thread, so
 * a scan or a pairing never holds up the screen:
 *   tools/stl-bt.sh      list / scan / connect / disconnect / remove
 *   tools/pair-gamepad.sh <mac>   pairing (agent, retries, stale keys)
 * A paired, trusted controller reconnects by itself when it is switched
 * on, and the emulator picks it up by hotplug - nothing is kept in
 * psctrl.cfg. STL_BT_TOOLS names another folder for the two scripts
 * (stl-host's test uses a fake one).
 *
 * The list shows game controllers, keyboards and mice (paired or found
 * by a scan); speakers, phones and computers are left out.
 */
#ifndef STL_BT_H
#define STL_BT_H

#include "setup_input.h"

void bt_open(void);
int  bt_is_open(void);
void bt_draw(void);
int  bt_key(struct si_event k);    /* 1 = closed                         */
int  bt_click(int x, int y);       /* 1 = closed                         */
int  bt_tick(void);                /* 1 = something changed: redraw      */
void bt_wait(void);                /* stl-host tests: until the job ends */

/* The pad mode button, (P)ad: Joystick / Jaguar - [psctrl] pad_mode,
 * which the emulator reads at every launch (joy_usb.h). STL hands in
 * how to read and save it. */
void bt_pad_mode_hooks(int (*get)(void), void (*set)(int jaguar));

#endif
