// SPDX-License-Identifier: MIT
/*
 * stbox_disks.c - the ST Box's own hard disks, in the emulator.
 *
 * stboxmetal gives its box IDE at $F00000 and ACSI on the DMA port with
 * the emulator's own IDE.c / idedriver.c / acsi.c (stbox_metal.c, "hard
 * disks"). Under APJ-OS those files are the MAIN machine's - its C: is on
 * them - and they keep their whole state in globals: one set of
 * controllers, one ACSI target table, one image list.
 *
 * So the box links a second copy. The Makefile builds stbox_diskcopy.o:
 * the emulator's IDE.o, idedriver.o, disk_order.o and acsi.o linked into
 * one relocatable object (ld -r), every global it defines renamed with a
 * stbox_ prefix (objcopy --redefine-syms), and so are the fdd_dma_*
 * calls acsi.c makes, so they come here - to the box's DMA chip - rather
 * than to the main machine's. Not one line of those files changes; the
 * main machine's disks are untouched.
 *
 * The names below are the box copy's: the #defines rename the headers'
 * declarations (and the fdd_dma_* definitions at the end) before they
 * are included.
 *
 * NO DISK WAITS IN ipl_task. The box's disk I/O runs inside a box slice,
 * i.e. on core 3 in ipl_task, which must not wait on the SD card (the
 * main machine's interrupts wait behind it). Each image is therefore
 * pinned in the page cache when the box starts (mmap + MAP_POPULATE +
 * mlock, on this thread): the sector reads and writes idedriver/acsi make
 * are then memory copies, and writeback to the card is the kernel's, on
 * the Linux cores. An image over STBOX_PIN_MAX is only read ahead
 * (posix_fadvise) and said so: a cold sector there can still wait.
 */
#define InitIDE                         stbox_InitIDE
#define readIDE                         stbox_readIDE
#define readIDEB                        stbox_readIDEB
#define readIDEL                        stbox_readIDEL
#define writeIDE                        stbox_writeIDE
#define writeIDEB                       stbox_writeIDEB
#define writeIDEL                       stbox_writeIDEL
#define IDE_intrq_pending               stbox_IDE_intrq_pending
#define get_ide                         stbox_get_ide
#define IDE_boot_hidden                 stbox_IDE_boot_hidden
#define ide_hide_next_boot              stbox_ide_hide_next_boot
#define ide_boot_hide_on_reset          stbox_ide_boot_hide_on_reset
#define acsi_attach                     stbox_acsi_attach
#define acsi_attach_at                  stbox_acsi_attach_at
#define acsi_enabled                    stbox_acsi_enabled
#define acsi_owns_dma                   stbox_acsi_owns_dma
#define acsi_cmd_byte                   stbox_acsi_cmd_byte
#define acsi_status_read                stbox_acsi_status_read
#define acsi_residual_count             stbox_acsi_residual_count
#define acsi_irq_active                 stbox_acsi_irq_active
#define acsi_release                    stbox_acsi_release
#define acsi_dma_fifo_reset             stbox_acsi_dma_fifo_reset
#define disk_order_detect               stbox_disk_order_detect
#define disk_order_set_hdd              stbox_disk_order_set_hdd
#define disk_order_set_acsi             stbox_disk_order_set_acsi
#define disk_order_get_hdd              stbox_disk_order_get_hdd
#define disk_order_get_acsi             stbox_disk_order_get_acsi
#define disk_order_parse_mode           stbox_disk_order_parse_mode
#define disk_order_mode_name            stbox_disk_order_mode_name
#define disk_order_resolve              stbox_disk_order_resolve
#define fdd_dma_base                    stbox_fdd_dma_base
#define fdd_dma_base_advance            stbox_fdd_dma_base_advance
#define fdd_dma_dir_is_write            stbox_fdd_dma_dir_is_write
#define fdd_dma_note_ok                 stbox_fdd_dma_note_ok
#define fdd_dma_copy_to_ram             stbox_fdd_dma_copy_to_ram
#define fdd_dma_copy_from_ram           stbox_fdd_dma_copy_from_ram

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "../IDE.h"
#include "../fdd/acsi.h"
#include "stbox.h"
#include "stbox_disks.h"

void stbox_set_hard_drive_image_file_atari(uint8_t index, char *filename);
extern bool stbox_IDE_enabled;
void stbox_IDE_reset_begin(struct ide_controller *c);

/* config_file.c (stbox_host.c's rule: this file cannot include it) */
extern const char *emulator_config_stbox_disk(int kind, int n);
extern int emulator_config_image_in_use(const char *path);

#define STBOX_PIN_MAX  (256u << 20)       /* per image                     */

/* ---- the box's DMA chip, for the box copy of acsi.c ---------------- */
uint32_t fdd_dma_base(void)                        { return stbox_dma_addr(); }
void     fdd_dma_base_advance(uint32_t n)          { stbox_dma_advance(n); }
int      fdd_dma_dir_is_write(void)                { return stbox_dma_write_dir(); }
void     fdd_dma_note_ok(int count_zero)           { stbox_dma_count_zero(count_zero); }
void     fdd_dma_copy_to_ram(uint32_t a, const uint8_t *b, uint32_t n) { stbox_dma_to_ram(a, b, n); }
void     fdd_dma_copy_from_ram(uint32_t a, uint8_t *b, uint32_t n)     { stbox_dma_from_ram(a, b, n); }

/* ---- the hooks stbox.c calls -------------------------------------- */
static int g_ide_on, g_acsi_on, g_attached;

static uint32_t d_ide_read(uint32_t a, int size)
{
    return size == 1 ? readIDEB(a) : readIDE(a);
}
static void d_ide_write(uint32_t a, uint32_t v, int size)
{
    if (size == 1) writeIDEB(a, v); else writeIDE(a, v);
}
static int d_disk_irq(void)
{
    return (g_ide_on && IDE_intrq_pending()) || (g_acsi_on && acsi_irq_active());
}
static const stbox_acsi_ops_t d_acsi_ops = {
    acsi_cmd_byte, acsi_status_read, acsi_owns_dma, acsi_residual_count,
    acsi_release, acsi_dma_fifo_reset,
};

/* ---- page-cache pinning -------------------------------------------- */
static struct { void *p; size_t n; } g_pin[4];

static void pin_image(int k, const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0) {
        if (fd >= 0) close(fd);
        return;
    }
    const size_t n = (size_t)st.st_size;
    if (n <= STBOX_PIN_MAX) {
        void *p = mmap(NULL, n, PROT_READ, MAP_SHARED | MAP_POPULATE, fd, 0);
        if (p != MAP_FAILED && mlock(p, n) == 0) {
            g_pin[k].p = p;
            g_pin[k].n = n;
            close(fd);
            return;
        }
        if (p != MAP_FAILED) munmap(p, n);
    }
    posix_fadvise(fd, 0, 0, POSIX_FADV_WILLNEED);
    fprintf(stderr, "[STBOX] %s: %zu MB - read ahead, not pinned; a cold "
                    "sector can still wait on the SD card\n", path, n >> 20);
    close(fd);
}

/* ---- setup --------------------------------------------------------- */
/* stbox_start() and every box reset (stbox_reapply), on a host thread,
 * with the box disarmed. The images come from PSCTRL's Box IDE/ACSI rows
 * this session, else the .cfg. A changed set is detached and attached
 * afresh (IDE_detach_all / acsi_detach_all, the box copy's) - no
 * emulator restart; an unchanged set only has its controllers reset. */
#define IDE_detach_all  stbox_IDE_detach_all
#define acsi_detach_all stbox_acsi_detach_all
void IDE_detach_all(void);
void acsi_detach_all(void);
extern const char *psctrl_box_stbox_disk(int kind, int n);   /* psctrl_settings.cpp */

static char g_cur[4][256];                 /* attached: ide0 ide1 acsi0 acsi1 */

static const char *wanted(int kind, int n)
{
    const char *p = psctrl_box_stbox_disk(kind, n);
    if (!p)
        p = emulator_config_stbox_disk(kind, n);
    return p ? p : "";
}

static void unpin_all(void)
{
    for (int k = 0; k < 4; k++)
        if (g_pin[k].p) {
            munlock(g_pin[k].p, g_pin[k].n);
            munmap(g_pin[k].p, g_pin[k].n);
            g_pin[k].p = NULL;
            g_pin[k].n = 0;
        }
}

void stbox_disks_setup(void)
{
    char want[4][256];
    int same = g_attached;

    for (int k = 0; k < 4; k++) {
        snprintf(want[k], sizeof want[k], "%s", wanted(k >> 1, k & 1));
        if (strcmp(want[k], g_cur[k]))
            same = 0;
    }

    if (same) {
        /* a fresh box on the same disks: controllers out of whatever the
         * last box left */
        for (int c = 0; c < 4; c++)
            if (g_ide_on && get_ide(c))
                stbox_IDE_reset_begin(get_ide(c));
        if (g_acsi_on)
            acsi_release();
    } else {
        if (g_attached) {
            IDE_detach_all();
            acsi_detach_all();
            unpin_all();
        }
        g_attached = 1;
        g_ide_on = g_acsi_on = 0;
        memcpy(g_cur, want, sizeof g_cur);

        for (int n = 0; n < 2; n++) {
            const char *p = want[n];
            if (!*p) continue;
            if (emulator_config_image_in_use(p)) {
                fprintf(stderr, "[STBOX] IDE %d: %s is the machine's own disk - "
                                "not attached to the box\n", n, p);
                continue;
            }
            stbox_set_hard_drive_image_file_atari((uint8_t)n, (char *)p);
            pin_image(n, p);
            g_ide_on = 1;
        }
        if (g_ide_on) {
            InitIDE();
            if (!stbox_IDE_enabled) {
                g_ide_on = 0;
                fprintf(stderr, "[STBOX] IDE: no image attached\n");
            }
        }
        for (int n = 0; n < 2; n++) {
            const char *p = want[2 + n];
            if (!*p) continue;
            if (emulator_config_image_in_use(p)) {
                fprintf(stderr, "[STBOX] ACSI %d: %s is the machine's own disk - "
                                "not attached to the box\n", n, p);
                continue;
            }
            if (acsi_attach_at(n, p) == 0) {
                pin_image(2 + n, p);
                fprintf(stderr, "[STBOX] ACSI %d: %s\n", n, p);
            } else
                fprintf(stderr, "[STBOX] ACSI %d: %s - NOT attached\n", n, p);
        }
        g_acsi_on = acsi_enabled();
    }

    stbox_ide_read  = g_ide_on ? d_ide_read : NULL;
    stbox_ide_write = g_ide_on ? d_ide_write : NULL;
    stbox_acsi      = g_acsi_on ? &d_acsi_ops : NULL;
    stbox_disk_irq  = (g_ide_on || g_acsi_on) ? d_disk_irq : NULL;
    if (g_ide_on || g_acsi_on)
        fprintf(stderr, "[STBOX] hard disks:%s%s\n", g_ide_on ? " IDE" : "",
                g_acsi_on ? " ACSI" : "");
}
