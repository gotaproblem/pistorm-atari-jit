/*
 * native_probe.h - the "My Machine" build ([my-machine]): the real
 * machine, configured automatically.
 *
 * On a psctrl.cfg with sections but no [my-machine] block, STL (and the
 * emulator) asks the board what it is - over the PiSTorm bus, with the
 * 68k halted and before any build is loaded - and writes a [my-machine]
 * build - shown as "My Machine" - that runs the real machine on the
 * metal engine:
 *
 *   engine metal                     stboxmetal: the real chips
 *   cpu 68000 / jit_power 0          as the settings page sets metal
 *   rom native-tos.rom               the real TOS, copied into rom_path
 *
 * No machine / stram_size / blitter lines: stboxmetal takes the machine,
 * its RAM and its chips from the board every time it starts. The copy of
 * the ROM is byte-exact (ps_read_16 over the whole image), so the build
 * boots the TOS the machine has, from the Pi, with no .img to find. The
 * block is written once: an existing [my-machine] is never touched, so edits
 * to it stick. Delete (or rename) the block and it is written again at
 * the next start. Not when the file already has 16 builds. A [native]
 * block (what earlier versions wrote) counts as one: nothing is added
 * beside it, and it shows as "My Machine" too.
 */
#ifndef NATIVE_PROBE_H
#define NATIVE_PROBE_H

#include <stdint.h>

/* the section np_ensure_native_section writes, and the one earlier
 * versions wrote; both are "My Machine" on the desktop */
#define NP_SECTION        "my-machine"
#define NP_SECTION_OLD    "native"
#define NP_TITLE          "My Machine"

#ifdef __cplusplus
extern "C" {
#endif

struct np_result {
    uint32_t bank0, bank1;      /* bytes; 0 = absent                      */
    int ste_shifter;            /* = dma_sound: an STE                      */
    int dma_sound;              /* $FF8901 answered (STE/MSTE)             */
    int blitter;                /* $FF8A00 answered                        */
    int mste_ctrl;              /* $FF8E21 answered (Mega STE)             */
    int mega_rtc;               /* $FFFC21 keeps a value: a clock chip     */
    int tt_shifter;             /* $FF8400 answered (TT)                   */
    uint32_t rom_base;          /* 0 = no TOS header found                 */
    uint32_t rom_size;          /* 192K / 256K / 512K                      */
    uint16_t tos_version;       /* header +2, e.g. 0x0104                  */
    char machine[8];            /* "st" "ste" "megast"                     */
};

/* Probe the board. Board must be reset with the protocol up and the 68k
 * halted (as it is before the setup page). Leaves $FF8001 programmed
 * for the banks found. Always fills r; returns 0, or -1 when bank 0 did
 * not answer (no board, or no ST-RAM: nothing to describe). */
int np_probe(struct np_result *r);

/* Is the board an STE? 1 = yes, 0 = a plain ST (or Mega ST), asked once
 * and remembered. The test TOS uses and np_probe uses: the STE DMA sound
 * chip ($FF8901) answers. $FF8265 is no test - a plain ST's GLUE decodes
 * the whole shifter page. Needs the bus with the 68k not running (before
 * the setup page or before the CPU thread starts). */
int np_board_ste(void);

/* Has the board a BLiTTER? (an STE, a Mega ST): $FF8A00 answers. Asked
 * once and remembered, as np_board_ste. */
int np_board_blitter(void);

/* The board's clock chip (Mega ST RP5C15 at $FFFC21), if it answers: set
 * from the Pi's local time, so TOS/EmuTOS read the right date. 1 set,
 * 0 no chip (or PISTORM_RTC_SET=0), -1 it did not read back. Bus needed,
 * 68k not running. */
int np_rtc_set_pi_time(void);

/* Copy the real ROM (r->rom_base, r->rom_size) to `path`. 0 or -1. */
int np_copy_rom(const struct np_result *r, const char *path);

/* The whole thing: if cfg_path has no [my-machine] (or [native]) section, probe, copy the
 * ROM to <rom_path>/native-tos.rom (rom_path from [psctrl], ~ expanded
 * to the invoking user's home, relative to the emulator's directory) and
 * add the section, and set [psctrl] boot to my-machine so it boots first.
 * Returns 1 when the file was changed, 0 when there was
 * nothing to do, -1 on failure (logged). */
int np_ensure_native_section(const char *cfg_path);

#ifdef __cplusplus
}
#endif

#endif
