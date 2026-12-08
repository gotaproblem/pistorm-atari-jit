// SPDX-License-Identifier: MIT
/* The harness's stand-in for config_file.c's box-disk accessors, so the
 * emulator's stbox_disks.c (the box's own IDE/ACSI copy) runs here too:
 * HARNESS_IDE0/1 and HARNESS_ACSI0/1 name the images. --box-disks in
 * harness.c calls stbox_disks_setup(). The main machine's disk code is
 * linked beside the box copy, as in the emulator, so a name clash fails
 * the link. */
#include <stdlib.h>
const char *emulator_config_stbox_disk(int kind, int n)
{
    static const char *const k[2][2] = { { "HARNESS_IDE0", "HARNESS_IDE1" },
                                         { "HARNESS_ACSI0", "HARNESS_ACSI1" } };
    const char *v = (kind >= 0 && kind < 2 && n >= 0 && n < 2) ? getenv(k[kind][n]) : NULL;
    return v ? v : "";
}
int emulator_config_image_in_use(const char *path) { (void)path; return 0; }
const char *psctrl_box_stbox_disk(int kind, int n) { (void)kind; (void)n; return NULL; }
int emulator_falcon_tos(void) { return 0; }
/* the main machine's DMA chip, which its acsi.c calls: never in a box run */
#include <stdint.h>
uint32_t fdd_dma_base(void) { return 0; }
void fdd_dma_base_advance(uint32_t n) { (void)n; }
int  fdd_dma_dir_is_write(void) { return 0; }
void fdd_dma_note_ok(int z) { (void)z; }
void fdd_dma_copy_to_ram(uint32_t a, const uint8_t *b, uint32_t n) { (void)a; (void)b; (void)n; }
void fdd_dma_copy_from_ram(uint32_t a, uint8_t *b, uint32_t n) { (void)a; (void)b; (void)n; }
