#ifndef _IKBD_CLOCK_H
#define _IKBD_CLOCK_H

#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The IKBD time-of-day clock, answered from the Pi's clock.
 *
 * A plain ST has no battery clock: TOS, EmuTOS and MiNT ask the IKBD
 * ($1C) and the 6301 answers $FC yy mm dd hh mm ss (BCD) from a clock
 * that started at zero when the machine was switched on. This module
 * watches the command stream and puts the Pi's local time into that
 * answer instead:
 *
 *   - real IKBD present: its $FC reply is rewritten byte for byte on the
 *     way to the guest (same length, same pacing - nothing injected);
 *   - no real IKBD (kbd usb quarantine / standalone): kbd_usb.c asks
 *     ikbd_clock_packet() for a whole reply and injects it.
 *
 * A time set from the Atari side ($1B: Control Panel, MiNT `date`) is
 * kept as an offset from the Pi's clock, so it sticks until the emulator
 * restarts. Off with PISTORM_IKBD_CLOCK=0.
 *
 * Machines with a real battery clock (Mega ST/STE $FFFC21, TT, Falcon)
 * read that instead and are not affected. */

int     ikbd_clock_on(void);
/* guest -> IKBD byte (every byte written to $FFFC02) */
void    ikbd_clock_tx(uint8_t v);
/* IKBD -> guest byte, real IKBD only. fresh = RDRF was set before the
 * read (a re-read of the same byte must not advance the framing).
 * Returns the byte the guest should see. */
uint8_t ikbd_clock_rx(uint8_t v, int fresh);
/* a complete reply: $FC + 6 BCD bytes */
void    ikbd_clock_packet(uint8_t out[7]);

/* tests: replace the wall clock and the microsecond clock */
void    ikbd_clock_test_hooks(time_t (*wall)(void), uint64_t (*us)(void));

#ifdef __cplusplus
}
#endif

#endif
