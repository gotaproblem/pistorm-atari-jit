// SPDX-License-Identifier: MIT
/* ct60_card.c - what a CT60/CT63 card adds to a Falcon, as far as its own TOS
 * (github.com/mikrosk/ct60tos) looks at it: the 1 MB flash with its parameter
 * sector, the SDRAM module's SPD EEPROM, the temperature sensor and the
 * write-only control addresses. No emulator dependencies: the Hatari build
 * used to trace the ROM links this same file. */
#ifndef CT60_CARD_H
#define CT60_CARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CT60_FLASH_BASE  0x00E00000u
#define CT60_FLASH_ALIAS 0xFFE00000u
#define CT60_FLASH_SIZE  0x00100000u
#define CT60_PARAM_OFF   0x000F0000u     /* the parameters: the last 64 KB  */
#define CT60_REG_BASE    0xF0000000u
#define CT60_REG_SIZE    0x0C000000u     /* $F0000000-$FBFFFFFF             */

/* is this image a CT60 TOS? (TOS 4.0x, over 512 KB, its reset entry jumping
 * into the second half of the flash) */
int      ct60_is_tos(const uint8_t *rom, uint32_t size);

/* flash: 1 MB of host memory holding the ROM, which the CPU may read directly.
 * param_file: where the parameter sector is kept (NULL: not kept).
 * ram_bytes: the TT-RAM. Returns the SDRAM module size the ROM will be told,
 * in MB, 0 when the TT-RAM is smaller than the smallest module (64 MB). */
int      ct60_card_init(uint8_t *flash, const char *param_file, uint32_t ram_bytes);
int      ct60_card_present(void);
void     ct60_card_reset(void);          /* the RESET line                  */
/* temperature of the "68060" in degrees C; NULL: a constant 40 */
void     ct60_card_set_temp(int (*celsius)(void));

/* off: 0..$FFFFF from the start of the flash; size 1, 2, 4 */
uint32_t ct60_flash_read(uint32_t off, int size);
void     ct60_flash_write(uint32_t off, uint32_t v, int size);

/* a: the full address in the register window */
uint32_t ct60_reg_read(uint32_t a, int size);
void     ct60_reg_write(uint32_t a, uint32_t v, int size);

#ifdef __cplusplus
}
#endif

#endif /* CT60_CARD_H */
