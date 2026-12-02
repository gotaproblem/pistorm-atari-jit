// SPDX-License-Identifier: MIT
/*
 * tt_hw.h - the TT030's own registers, answered on the Pi while TOS 3.06
 * runs as a TT on an ST board (`machine tt`, emulator_tt()). Which ones,
 * and why these: doc/TT-DESIGN.md (TOS 3.06 booted to its desktop in
 * Hatari's TT with the I/O trace on; everything else it touches is the
 * ST's own chips or what the STE tier already emulates).
 *
 *   $FF8262/$FF8263  TT Shifter: mode (bits 0-2, hyper mono 4, sample/
 *                    hold 7) and the palette bank (bits 0-3)
 *   $FF8400-$FF85FF  TT palette, 256 x 12 bit ($0RGB, 4 bits each)
 *   $FF8240-$FF825F  read only here: the ST palette as the TT shows it,
 *                    the current bank's 16 entries; writes go to the
 *                    real Shifter and are snooped (tt_hw_snoop)
 *   $FF8700-$FF871F  TT SCSI DMA: address, count, residue, control -
 *                    kept (a SCSI drive is phase 3)
 *   $FF8C00-$FF8C1F  SCC DMA: address, count, residue, control - kept
 *   $FF8E00-$FF8E0F  SCU: system / VME interrupt masks and states, the
 *                    two general-purpose registers
 *   $FF9200/1        the TT's DIP switches
 *   $FFFA80-$FFFABF  the TT MFP (a second MC68901): registers, the four
 *                    timers on its 2.4576 MHz clock, USART registers
 *
 * The RTC/NVRAM, the SCC and the 5380 are falcon_tos.c's, opened to the
 * TT there. Video is drawn on HDMI by PSVIDEL's renderer (psvidel_tt_*).
 * Interrupts from the TT MFP and the SCU are phase 2: TOS polls Timer C
 * on the way to the desktop and takes no TT interrupt.
 *
 * CPU thread only.
 */
#ifndef TT_HW_H
#define TT_HW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int      emulator_tt(void);                 /* emulator.c: TOS 3 on machine tt */

/* this access goes to tt_hw_read/_write instead of the bus (write = 1
 * for a write: $FF8240-$FF825F is owned for reads only) */
int      tt_hw_owns(uint32_t a, int write);
uint32_t tt_hw_read(uint32_t a, int size);
/* returns a value >= 0 when the write asks for the real $FF8260 to be
 * set (an ST mode put in $FF8262: the ST's own Shifter shows it too) */
int      tt_hw_write(uint32_t a, uint32_t v, int size);
/* every guest write to $FF8240-$FF825F (it also goes to the real chip) */
void     tt_hw_snoop(uint32_t a, uint32_t v, int size);
/* A write on its way to the real chips, as the board must see it: TOS 3.06
 * writes $01 to $FF820A (startup.S "set video sync"), which on the ST's
 * GLUE is EXTERNAL sync - no VBL/HBL from then on and TOS hangs in its
 * first Vsync. Bit 0 is dropped there; everything else passes as is. */
uint32_t tt_hw_bus_value(uint32_t a, uint32_t v, int size);
void     tt_hw_reset(int cold);             /* RESET line / power on         */

/* for host tests: the MFP clock in ns, and a hook to replace it */
void     tt_hw_set_clock(uint64_t (*now_ns)(void));

#ifdef __cplusplus
}
#endif

#endif /* TT_HW_H */
