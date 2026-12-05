/* ide_select_test.c - host test: command-block registers written while
 * the ABSENT slave is selected still reach the master (ATA: both devices
 * latch them). Replays HDDRIVER's own sequence from a field trace (30 Nov,
 * one IDE image, drive C empty): read LBA 65, then select the slave
 * (DEVHEAD B0, no drive), write SECNUM/CYLLO/CYLHI for LBA 329, select the
 * master (DEVHEAD E0), SECCNT 0 then 8, READ. The data must be sector 329,
 * not 65 again. Run from the repo root: sh platforms/atari/ide_test/run.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "platforms/atari/idedriver.h"

volatile int pst_dbg_ide = 0;
int emulator_falcon_tos(void) { return 0; }

#define NSECT 16384
static int fails;
static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}
static unsigned rd_sector_tag(struct ide_controller *c, int words)
{
    unsigned w0 = IDE_read16(c, IDE_data);
    for (int i = 1; i < words; i++) IDE_read16(c, IDE_data);
    return w0;
}

int main(void)
{
    const char *img = "/tmp/ide_select_test.img";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    unsigned char sec[512];
    for (int n = 0; n < NSECT; n++) {          /* each sector: its number */
        memset(sec, 0, sizeof sec);
        sec[0] = (unsigned char)(n >> 8); sec[1] = (unsigned char)n;
        if (write(fd, sec, 512) != 512) return 2;
    }
    struct ide_controller *c = IDE_allocate("test");
    if (ide_attach_hdf(c, 0, fd) != 0) { printf("attach failed\n"); return 2; }
    IDE_reset_begin(c);

    /* LBA 65, one sector - as HDDRIVER (DEVHEAD E0 after the address) */
    IDE_write8(c, IDE_lba_low, 0x41); IDE_write8(c, IDE_lba_mid, 0); IDE_write8(c, IDE_lba_hi, 0);
    IDE_write8(c, IDE_lba_top, 0xE0);
    IDE_write8(c, IDE_sec_count, 0); IDE_write8(c, IDE_sec_count, 1);
    IDE_write8(c, IDE_command_w, 0x20);
    check(rd_sector_tag(c, 256) == 65, "LBA 65 read gives sector 65");

    /* the slave probe: select the absent drive */
    IDE_write8(c, IDE_lba_top, 0xB0);
    IDE_write8(c, IDE_sec_count, 0); IDE_write8(c, IDE_sec_count, 6);
    IDE_write8(c, IDE_command_w, 0xA1);

    /* LBA 329 written with the slave still selected, then the master */
    IDE_write8(c, IDE_lba_low, 0x49); IDE_write8(c, IDE_lba_mid, 0x01); IDE_write8(c, IDE_lba_hi, 0);
    IDE_write8(c, IDE_lba_top, 0xE0);
    IDE_write8(c, IDE_sec_count, 0); IDE_write8(c, IDE_sec_count, 8);
    IDE_write8(c, IDE_command_w, 0x20);
    unsigned st = IDE_read8(c, IDE_status_r);
    check((st & 0x09) == 0x08, "8-sector read: DRQ, no ERR");
    int ok = 1;
    for (int s = 0; s < 8; s++) {
        unsigned tag = rd_sector_tag(c, 256);
        if (tag != 329u + (unsigned)s) { printf("  sector %d of the read is %u\n", s, tag); ok = 0; }
    }
    check(ok, "it reads sectors 329..336 (the root directory), not 65");

    close(fd); unlink(img);
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
