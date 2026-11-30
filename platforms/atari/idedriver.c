/*
 *	IDE Emulation Layer for retro-style PIO interfaces
 *
 *	(c) Copyright Alan Cox, 2015-2019
 *
 *	IDE-emu is free software: you can redistribute it and/or modify
 *	it under the terms of the GNU General Public License as published by
 *	the Free Software Foundation, either version 2 of the License, or
 *	(at your option) any later version.
 *
 *	IDE-emu is distributed in the hope that it will be useful,
 *	but WITHOUT ANY WARRANTY; without even the implied warranty of
 *	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *	GNU General Public License for more details.
 *
 *	You should have received a copy of the GNU General Public License
 *	along with IDE-emu.  If not, see <http://www.gnu.org/licenses/>.
 */

#define _LARGEFILE64_SOURCE 

#include <stdio.h>
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>

#include "config_file/config_file.h"
#include "idedriver.h"
#include "disk_order.h"

/* Data-port byte order (must be defined before any user below).
 * 0 (legacy): first sector byte in the LOW half of the word. EmuTOS
 *   detects the swapped MBR signature and software-swaps EVERY word of
 *   EVERY transfer on the 68k side ("enabling byteswap" boot message).
 * 1 (native ST/Falcon order): first byte in the HIGH half; EmuTOS's
 *   detection finds a normal signature and stops swapping entirely.
 * On-disk image bytes are IDENTICAL under both settings (the legacy
 * order + EmuTOS compensation nets out to native order on disk), so
 * existing images carry over unchanged. The synthesized IDENTIFY block
 * is pre-swapped at generation to stay consistent (see
 * cmd_identify_complete). Preserving the user's test setting: 1. */
#ifndef IDE_NATIVE_BYTEORDER
#define IDE_NATIVE_BYTEORDER 0   /* 0 = twisted-cable order: matches PPera-
                                    prepared images (byte-swapped boot code /
                                    driver in the MBR track). EmuTOS detects
                                    the swapped signature and adapts; the
                                    on-image PPera boot driver only checksums
                                    and executes correctly in this order. */
#endif


#include "platforms/atari/falcon/falcon_tos.h"

/* The order the guest sees, per drive and per access - automatic
 * (disk_order.c, at attach): native (first sector byte on D8-15, what TOS,
 * HDDRIVER and AHDI expect; EmuTOS copes with either) unless the image is
 * PP-prepared - partition table native, boot code stored word-swapped -
 * whose boot driver only runs in the twisted-cable (legacy) order. Falcon
 * TOS is always native. This replaces the old cfg `ide_byteorder`. */
static inline int ide_native_order(const struct ide_drive *d)
{
  return IDE_NATIVE_BYTEORDER || !d->twisted || emulator_falcon_tos();
}

/* kept for callers built against the old interface: the order is
 * per drive and automatic now, so this does nothing */
void ide_set_byteorder(int native)
{
  (void)native;
}

#define IDE_IDLE	0
#define IDE_CMD		1
#define IDE_DATA_IN	2
#define IDE_DATA_OUT	3

#define DCR_NIEN 	2
#define DCR_SRST 	4

#define DEVH_HEAD	15
#define DEVH_DEV	16
#define DEVH_LBA	64

#define ERR_AMNF	1
#define ERR_TKNONF	2
#define ERR_ABRT	4
#define ERR_MCR		8
#define ERR_IDNF	16
#define	ERR_MC		32
#define ERR_UNC		64

#define ST_ERR		1
#define ST_IDX		2
#define ST_CORR		4
#define ST_DRQ		8
#define ST_DSC		16
#define ST_DF		32
#define ST_DRDY		64
#define ST_BSY		128

#define DCL_SRST	4
#define DCL_NIEN	2

#define IDE_CMD_CALIB		0x10
#define IDE_CMD_READ		0x20
#define IDE_CMD_READ_NR		0x21
#define IDE_CMD_WRITE		0x30
#define IDE_CMD_WRITE_NR	0x31
#define IDE_CMD_VERIFY		0x40
#define IDE_CMD_VERIFY_NR	0x41
#define IDE_CMD_SEEK		0x70
#define IDE_CMD_EDD		0x90
#define IDE_CMD_INTPARAMS	0x91
#define IDE_CMD_IDENTIFY	0xEC
#define IDE_CMD_SETFEATURES	0xEF

const uint8_t ide_magic[9] = {
  '1','D','E','D','1','5','C','0',0x00
};
/*
static char *charmap(uint8_t v)
{
  static char cbuf[3];
  if (v < 32)
    sprintf(cbuf, "^%c", '@'+v);
  else if (v < 127)
    sprintf(cbuf, " %c", v);
  else if (v == 127)
    sprintf(cbuf, "DL");
  else if (v < 160)
    sprintf(cbuf, ":%c", '@' + v - 128);
  else if (v < 255)
    sprintf(cbuf, "~%c", v - 128);
  else
    sprintf(cbuf, "!D");
  return cbuf;
}

static void hexdump(uint8_t *bp)
{
  int i,j;
  for (i = 0; i < 512; i+= 16) {
    for(j = 0; j < 16; j++)
      fprintf(stderr, "%02X ", bp[i+j]);
    fprintf(stderr, "|");
    for(j = 0; j < 16; j++)
      fprintf(stderr, "%2s", charmap(bp[i+j]));
    fprintf(stderr, "\n");
  }
}
*/
/* FIXME: use proper endian convertors! */
static uint16_t le16(uint16_t v)
{
  uint8_t *p = (uint8_t *)&v;
  return p[0] | (p[1] << 8);
}

static void ide_xlate_errno(struct ide_taskfile *t, int len)
{
  t->status |= ST_ERR;
  if (len == -1) {
    if (errno == EIO)
      t->error = ERR_UNC;
    else
      t->error = ERR_AMNF;
  } else
    t->error = ERR_AMNF;
}

static void ide_fault ( struct ide_drive *d, const char *p )
{
  /* Diagnostic only - silent unless PISTORM_IDE_DEBUG is set.
   *
   * Boot-time hard-disk drivers probe BOTH drives on the port and poke
   * registers this model does not implement, entirely as a matter of
   * course - so every boot printed dozens of "ide: cf: 1: not present"
   * / "bogus register" lines while IDE worked perfectly. Faults that
   * matter when bringing up a NEW driver are one env var away. */
  if (pst_dbg_ide)
    printf ( "ide: %s: %d: %s\n", d->controller->name,
			(int)(d - d->controller->drive), p );
}

/* Disk translation - LBA only.
   Returns a byte offset into the image file, or -1 on error. */
static off_t xlate_block(struct ide_taskfile *t)
{
  struct ide_drive *d = t->drive;
  struct ide_controller *c = d->controller;

  off_t lba;

  if (c->lba4 & DEVH_LBA) {
    /* LBA mode (EmuTOS, modern drivers):
       lba4[3:0] = LBA[27:24], lba3 = LBA[23:16], lba2 = LBA[15:8], lba1 = LBA[7:0] */
    lba = ((off_t)(c->lba4 & DEVH_HEAD) << 24) |
          ((off_t)c->lba3 << 16) |
          ((off_t)c->lba2 << 8)  |
           (off_t)c->lba1;
  } else {
    /* CHS mode (TOS 2.06's ROM IDE routines, old drivers). Sector numbers
       are 1-based: CHS 0/0/1 is the very first sector of the disk.
       lba1 = sector, lba2/lba3 = cylinder low/high, lba4[3:0] = head. */
    uint32_t cyl  = ((uint32_t)c->lba3 << 8) | c->lba2;
    uint32_t head = c->lba4 & DEVH_HEAD;
    uint32_t sec  = c->lba1 ? c->lba1 : 1;
    lba = ((off_t)cyl * d->heads + head) * d->sectors + (sec - 1);
  }

  /* Skip the header sector if one is present (headerless HDF images have none) */
  lba += (d->header_present) ? 2 : 0;

  return lba * 512;   /* return byte offset so d->offset is always in bytes */
}

/* Is any of `count` sectors from byte `offset` past the end of the image?
 * lseek() past the end of a file succeeds, so without this a read there
 * offered DRQ and failed only when the data was fetched (status $58, then
 * a generic error), and a write there quietly made the image file bigger.
 * A real drive refuses at once: ERR, error ID-not-found, no DRQ.
 * (tools/regress ide_range, 1 Nov 2026 - the Pi read $58, Hatari $41). */
static int beyond_end(struct ide_drive *d, off_t offset, int count)
{
  struct stat st;
  if (offset < 0 || fstat(d->fd, &st) != 0)
    return 1;
  return offset + (off_t)count * 512 > st.st_size;
}

/* Indicate the drive is ready. Real idle drives report DRDY|DSC (0x50);
 * strict ROM probes (TOS 2.06's IDE boot detect in particular) spin waiting
 * for DSC after drive select and time out on DRDY alone. EmuTOS doesn't
 * check DSC, which is how the omission went unnoticed. */
static void put_le16(uint16_t *p, unsigned int v);

static void ready(struct ide_taskfile *tf)
{
  tf->status &= ~(ST_BSY|ST_DRQ);
  tf->status |= ST_DRDY | ST_DSC;
  tf->drive->state = IDE_IDLE;
  //usleep(1000);
}

/* Return to idle state, completing a command */
static void completed(struct ide_taskfile *tf)
{
  ready(tf);
  tf->drive->intrq = 1;
}

static void drive_failed(struct ide_taskfile *tf)
{
  tf->status |= ST_ERR;
  tf->error = ERR_IDNF;
  ready(tf);
}

static void data_in_state(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  d->state = IDE_DATA_IN;
  d->dptr = d->data + 512;
  /* We don't clear DRDY here, drives may well accept a command at this
     point and at least one firmware for RC2014 assumes this */
  tf->status &= ~ST_BSY;
  tf->status |= ST_DRQ;
  d->intrq = 1;			/* Double check */
}

static void data_out_state(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  d->state = IDE_DATA_OUT;
  d->dptr = d->data;
  tf->status &= ~ (ST_BSY|ST_DRDY);
  tf->status |= ST_DRQ;
  d->intrq = 1;			/* Double check */
}

static void edd_setup(struct ide_taskfile *tf)
{
  tf->error = 0x01;		/* All good */
  tf->drive->controller->lba1 = 0x01;		/* EDD always updates drive 0 */
  tf->drive->controller->lba2 = 0x00;
  tf->drive->controller->lba3 = 0x00;
  tf->drive->controller->lba4 = 0x00;
  tf->count = 0x01;
  ready(tf);
}

void ide_reset(struct ide_controller *c)
{
  if (c->drive[0].present) {
    edd_setup(&c->drive[0].taskfile);
    /* A drive could clear busy then set DRDY up to 2 minutes later if its
       mindnumbingly slow to start up ! We don't emulate any of that */
    c->drive[0].taskfile.status = ST_DRDY | ST_DSC;
    c->drive[0].eightbit = 0;
  }
  if (c->drive[1].present) {
    edd_setup(&c->drive[1].taskfile);
    c->drive[1].taskfile.status = ST_DRDY | ST_DSC;
    c->drive[1].eightbit = 0;
  }
  if (c->selected != 0) {
  }
  c->selected = 0;
}

void IDE_reset_begin(struct ide_controller *c)
{
  if (c->drive[0].present)
    c->drive[0].taskfile.status |= ST_BSY;
  if (c->drive[1].present)
    c->drive[1].taskfile.status |= ST_BSY;
  /* Ought to be a time delay relative to reset or power on */
  ide_reset(c);
}

static void ide_srst_begin(struct ide_controller *c)
{
  ide_reset(c);
  if (c->drive[0].present)
    c->drive[0].taskfile.status |= ST_BSY;
  if (c->drive[1].present)
    c->drive[1].taskfile.status |= ST_BSY;
}

static void ide_srst_end(struct ide_controller *c)
{
  /* Could be time delays here */
  ready(&c->drive[0].taskfile);
  ready(&c->drive[1].taskfile);
}

static void cmd_edd_complete(struct ide_taskfile *tf)
{
  struct ide_controller *c = tf->drive->controller;
  if (c->drive[0].present)
    edd_setup(&c->drive[0].taskfile);
  if (c->drive[1].present)
    edd_setup(&c->drive[1].taskfile);
  c->selected = 0;
}

static void cmd_identify_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  memcpy(d->data, d->identify, 512);
  if (ide_native_order(d))
  /* The identify block is synthesized HOST-side in the legacy per-word
   * layout. With the native data-port byte order the wire flips every
   * word, so pre-swap the copy once here: the guest then receives
   * byte-for-byte what the legacy order delivered (correct geometry,
   * capacity and strings). Sector data needs no such treatment - disk
   * image bytes are stored native. */
  {
    unsigned i;
    for (i = 0; i < 512; i += 2) {
      uint8_t t = d->data[i];
      d->data[i] = d->data[i + 1];
      d->data[i + 1] = t;
    }
  }
  data_in_state(tf);
  /* Arrange to copy just the identify buffer */
  d->dptr = d->data;
  d->length = 1;

  //hexdump(d->data);
}

static void cmd_initparam_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;

  /* We only support the current mapping */
  /*
  if (tf->count != d->sectors || (tf->drive->controller->lba4 & DEVH_HEAD) + 1 != d->heads) 
  {
    tf->status |= ST_ERR;
    tf->error |= ERR_ABRT;
    tf->drive->failed = 1;		// Report ID NF until fixed 

    printf( "geo is %d %d, asked for %d %d\n",
      d->sectors, d->heads, tf->count, (d->controller->lba4 & DEVH_HEAD) + 1); 
    ide_fault ( d, "invalid geometry" );
    printf ( "invalid geometry - tf->count = %d, sectors = %d, lba4 = %d, heads = %d\n", 
      tf->count, d->sectors, tf->drive->controller->lba4 & DEVH_HEAD, d->heads );
  } 
  
  else if (tf->drive->failed == 1)
    tf->drive->failed = 0;		// Valid translation 
  */

  if (tf->drive->failed == 1)
    tf->drive->failed = 0;		/* Valid translation */

  completed(tf);
}

static void cmd_readsectors_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  /* Move to data xfer */
  if (d->failed) {
    drive_failed(tf);
    return;
  }
  d->offset = xlate_block(tf);
#ifdef ATARI_IDE_DIAG
  fprintf(stderr,
      "[IDE] READ %s sel=%d sec=%u cyl=%u head=%u cnt=%u -> offset=%lld "
      "(geo %u/%u hdr=%d order=%s)\n",
      (d->controller->lba4 & DEVH_LBA) ? "LBA" : "CHS",
      d->controller->selected,
      d->controller->lba1,
      (unsigned)((d->controller->lba3 << 8) | d->controller->lba2),
      d->controller->lba4 & DEVH_HEAD,
      tf->count,
      (long long)d->offset,
      d->heads, d->sectors, d->header_present,
      ide_native_order(d) ? "native" : "legacy");
#endif
  /* DRDY is not guaranteed here but at least one buggy RC2014 firmware
     expects it */
  tf->status |= ST_DRQ | ST_DSC | ST_DRDY;
  tf->status &= ~ST_BSY;
  /* 0 = 256 sectors */
  d->length = tf->count ? tf->count : 256;
  /* fprintf(stderr, "READ %d SECTORS @ %ld\n", d->length, d->offset); */
  if (d->offset == -1 || beyond_end(d, d->offset, d->length) ||
      lseek(d->fd, d->offset, SEEK_SET) == -1) {
    tf->status |= ST_ERR;
    tf->status &= ~ST_DSC;
    tf->error |= ERR_IDNF;
    /* return null data */
    completed(tf);
    return;
  }
  /* do the xfer */
  data_in_state(tf);
}

static void cmd_verifysectors_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  /* Move to data xfer */
  if (d->failed) {
    drive_failed(tf);
    return;
  }
  d->offset = xlate_block(tf);
  /* 0 = 256 sectors */
  d->length = tf->count ? tf->count : 256;
  if (d->offset == -1 || beyond_end(d, d->offset, d->length) ||
      lseek(d->fd, d->offset + (d->length - 1) * 512, SEEK_SET) == -1) {
    tf->status &= ~ST_DSC;
    tf->status |= ST_ERR;
    tf->error |= ERR_IDNF;
  }
  tf->status |= ST_DSC;
  completed(tf);
}

static void cmd_recalibrate_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  if (d->failed)
    drive_failed(tf);
  if (d->offset == -1 || xlate_block(tf) != 0L) {
    tf->status &= ~ST_DSC;
    tf->status |= ST_ERR;
    tf->error |= ERR_ABRT;
  }
  tf->status |= ST_DSC;
  completed(tf);
}

static void cmd_seek_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  if (d->failed)
    drive_failed(tf);

  d->offset = xlate_block(tf);

  if (d->offset == -1 || beyond_end(d, d->offset, 1) ||
      lseek(d->fd, d->offset, SEEK_SET) == -1)
  {
    tf->status &= ~ST_DSC;
    tf->status |= ST_ERR;
    tf->error |= ERR_IDNF;
  }
  tf->status |= ST_DSC;
  completed(tf);
}

static void cmd_setfeatures_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  switch(tf->feature) {
    case 0x01:
      d->eightbit = 1;
      break;
    case 0x03:
      if ((tf->count & 0xF0) >= 0x20) {
        tf->status |= ST_ERR;
        tf->error |= ERR_ABRT;
      }
      /* Silently accept PIO mode settings */
      break;
    case 0x81:
      d->eightbit = 0;
      break;
    default:
      tf->status |= ST_ERR;
      tf->error |= ERR_ABRT;
  }
  completed(tf);
}

static void cmd_writesectors_complete(struct ide_taskfile *tf)
{
  struct ide_drive *d = tf->drive;
  /* Move to data xfer */
  if (d->failed) {
    drive_failed(tf);
    return;
  }
  d->offset = xlate_block(tf);
  tf->status |= ST_DRQ;
  /* 0 = 256 sectors */
  d->length = tf->count ? tf->count : 256;
/*  fprintf(stderr, "WRITE %d SECTORS @ %ld\n", d->length, d->offset); */

  if (d->offset == -1 || beyond_end(d, d->offset, d->length) ||
      lseek(d->fd, d->offset, SEEK_SET) == -1)
  {
    tf->status &= ~ST_DRQ;            /* refused: no data phase */
    tf->status |= ST_ERR;
    tf->error |= ERR_IDNF;
    tf->status &= ~ST_DSC;
    /* return null data */
    completed(tf);
    return;
  }
  /* do the xfer */
  data_out_state(tf);
}

static void ide_set_error(struct ide_drive *d)
{
  /* Report the failing LBA address back in the taskfile registers (LBA mode only) */
  off_t lba = d->offset / 512;   /* d->offset is a byte offset at this point */

  d->controller->lba1 =  lba        & 0xFF;
  d->controller->lba2 = (lba >>  8) & 0xFF;
  d->controller->lba3 = (lba >> 16) & 0xFF;
  /* Preserve DEV bit; top 4 bits carry LBA[27:24]; keep LBA flag set */
  d->controller->lba4 = (d->controller->lba4 & DEVH_DEV) |
                        DEVH_LBA |
                        ((lba >> 24) & DEVH_HEAD);

  d->taskfile.count = d->length;
  d->taskfile.status |= ST_ERR;
  d->state = IDE_IDLE;
  completed(&d->taskfile);
}

static int ide_read_sector(struct ide_drive *d)
{
  int len;

  ide_stats.sectors_read++;
  d->dptr = d->data;
  if ((len = read(d->fd, d->data, 512)) != 512) {
    //perror("ide_read_sector");
    //printf ("%s: read failed - cnt %d\n", __func__, len );
    d->taskfile.status |= ST_ERR;
    d->taskfile.status &= ~ST_DSC;
    ide_xlate_errno(&d->taskfile, len);
    return -1;
  }
  /* A byte-swapped image file (disk_order.c) is turned back into a normal
   * disk first; the port order (native, or twisted for a PP controller)
   * then applies to it like to any other image. */
  if (d->img_swapped)
    disk_swap512(d->data);
  //hexdump(d->data);
  d->offset += 512;
  return 0;
}

static int ide_write_sector(struct ide_drive *d)
{
  int len;
  uint8_t sw[512];
  const uint8_t *src = d->data;

  ide_stats.sectors_written++;
  d->dptr = d->data;
  if (d->img_swapped) {                          /* back to the file's order */
    memcpy(sw, d->data, 512);
    disk_swap512(sw);
    src = sw;
  }
  if ((len = write(d->fd, src, 512)) != 512) {
    d->taskfile.status |= ST_ERR;
    d->taskfile.status &= ~ST_DSC;
    ide_xlate_errno(&d->taskfile, len);
    return -1;
  }
//  hexdump(d->data);
  d->offset += 512;
  return 0;
}


/* transfer statistics (dumped by ide_dump_stats) */
struct ide_stats_s ide_stats;

static uint16_t ide_data_in(struct ide_drive *d, int len)
{
  uint16_t v;
  //printf ("%s: d->state = %d, d->data = 0x%x, d->dptr = 0x%x\n", __func__, d->state, d->data, d->dptr );
  if (d->state == IDE_DATA_IN) 
  {
    if (d->dptr == d->data + 512) 
    {
      //printf ("%s: 2\n", __func__ );
      if (ide_read_sector(d) < 0) 
      {
        ide_set_error(d);	/* Set the LBA or CHS etc */
        return 0xFFFF;		/* and error bits set by read_sector */
      }
    }

    //printf ("%s: 3\n", __func__ );

    v = *d->dptr;
    if (!d->eightbit) {
      if (len == 2) {
        if (ide_native_order(d))
          v = (uint16_t)((v << 8) | d->dptr[1]);   /* first byte on D8-15 */
        else
          v |= (d->dptr[1] << 8);
      }
      d->dptr+=2;
    } else
      d->dptr++;
    d->taskfile.data = v;
    if (d->dptr == d->data + 512) {
      d->length--;
      d->intrq = 1;		/* we don't yet emulate multimode */
      if (d->length == 0) {
        d->state = IDE_IDLE;
        completed(&d->taskfile);
        /* ATA PIO data-in: INTRQ comes as each sector is READY, not
         * after the host has taken the last one (Hatari's
         * ide_sector_read: no IRQ once nsector hits 0). Left asserted,
         * it holds MFP GPIP5 - the ACSI/SCSI completion line - low.
         * Falcon TOS boots an IDE disk's root sector and then never
         * reads the IDE status; the ACSI boot loader on that sector saw
         * GPIP5 low, took every command byte as acknowledged, and
         * jumped into a buffer nothing had filled (4 bombs at
         * $DDAC10). Was Falcon-TOS-only; TOS 2.06 does exactly the
         * same (18 Oct, PISTORM_IDE_TRACE: IDENTIFY, READ SECTORS of
         * sector 1, one status read, 256 data words, never again) and
         * its ACSI probe then read every status at GPIP5-low-already,
         * got $FF, and the real board's in-flight read crashed the
         * boot. The line is what the drive does, so every guest. */
        d->intrq = 0;
      }
    }
  } else
  {
    //ide_fault(d, "bad data read"); // don't show this - some tests (APT94.PRG) do a 0 byte io
  }

  if (len == 1)
    return d->taskfile.data & 0xFF;
  return d->taskfile.data;
}

static void ide_data_out(struct ide_drive *d, uint16_t v, int len)
{
  (void)len;
  if (d->state != IDE_DATA_OUT) {
    //ide_fault(d, "bad data write");
    d->taskfile.data = v;
  } else {
    if (d->eightbit)
      v &= 0xFF;
    if (ide_native_order(d)) {
      if (!d->eightbit) {
        *d->dptr++ = (uint8_t)(v >> 8);          /* symmetric with reads */
        *d->dptr++ = (uint8_t)v;
        d->taskfile.data = v;
      } else {
        *d->dptr++ = (uint8_t)v;
        d->taskfile.data = v;
      }
    } else {
      *d->dptr++ = v;
      d->taskfile.data = v;
      if (!d->eightbit) {
        *d->dptr++ = v >> 8;
        d->taskfile.data = v >> 8;
      }
    }
    if (d->dptr == d->data + 512) {
      if (ide_write_sector(d) < 0) {
        ide_set_error(d);
        return;
      }
      d->length--;
      d->intrq = 1;
      if (d->length == 0) {
        d->state = IDE_IDLE;
        d->taskfile.status |= ST_DSC;
        completed(&d->taskfile);
      }
    }
  }
}

static void ide_issue_command(struct ide_taskfile *t)
{
  /* PISTORM_IDE_DEBUG=1: every command, which drive it went to and what
   * it asked for - enough to follow a driver's probe and its partition
   * scan drive by drive. */
  if (pst_dbg_ide) {
    struct ide_controller *c = t->drive->controller;
    fprintf(stderr, "[IDE] cmd %02X -> %s drive %d (%s) cnt=%u lba=%02X:%02X%02X%02X\n",
            t->command, c->name ? c->name : "?",
            (int)(t->drive - c->drive), t->drive->present ? "present" : "ABSENT",
            t->count, c->lba4, c->lba3, c->lba2, c->lba1);
  }
  t->status &= ~(ST_ERR|ST_DRDY);
  t->status |= ST_BSY;
  t->error = 0;
  t->drive->state = IDE_CMD;

  /* We could complete with delays but don't do so yet */
  switch(t->command) {
    case IDE_CMD_EDD:	/* 0x90 */
      cmd_edd_complete(t);
      break;
    case IDE_CMD_IDENTIFY:	/* 0xEC */
      cmd_identify_complete(t);

      
      break;
    case IDE_CMD_INTPARAMS:	/* 0x91 */
      cmd_initparam_complete(t);
      break;
    case IDE_CMD_READ:		/* 0x20 */
    case IDE_CMD_READ_NR:	/* 0x21 */
      cmd_readsectors_complete(t);
      break;
    case IDE_CMD_SETFEATURES:	/* 0xEF */
      cmd_setfeatures_complete(t);
      break;
    case IDE_CMD_VERIFY:	/* 0x40 */
    case IDE_CMD_VERIFY_NR:	/* 0x41 */
      cmd_verifysectors_complete(t);
      break;
    case IDE_CMD_WRITE:		/* 0x30 */
    case IDE_CMD_WRITE_NR:	/* 0x31 */
      cmd_writesectors_complete(t);
      break;
    default:
      if ((t->command & 0xF0) == IDE_CMD_CALIB)	/* 1x */
        cmd_recalibrate_complete(t);
      else if ((t->command & 0xF0) == IDE_CMD_SEEK) /* 7x */
        cmd_seek_complete(t);
      else {
        /* Unknown */
        t->status |= ST_ERR;
        t->error |= ERR_ABRT;
        completed(t);
      }
  }
}


/*
 *	8bit IDE controller emulation
 */

uint8_t IDE_read8 ( struct ide_controller *c, uint8_t r) 
{
  struct ide_drive *d = &c->drive[c->selected];
  struct ide_taskfile *t = &d->taskfile;

  switch ( r ) 
  {
    case IDE_data:
        //printf ( "%s: IDE_data\n", __func__ );
      return ide_data_in ( d, 1 );
    case IDE_error_r:
      return t->error;
    case IDE_sec_count:
      return t->count;
    case IDE_lba_low:
      return c->lba1;
    case IDE_lba_mid:
      return c->lba2;
    case IDE_lba_hi:
      return c->lba3;
    case IDE_lba_top:
      return c->lba4 | ((c->selected) ? 0x10 : 0x00);
    case IDE_status_r:
      d->intrq = 0;		/* Acked */
      /* Fallthrough */
      /* no break */
    case IDE_altst_r:
      return t->status;
    default:
      ide_fault(d, "bogus register");
      return 0xFF;
  }
}


void IDE_write8(struct ide_controller *c, uint8_t r, uint8_t v)
{
  struct ide_drive *d = &c->drive[c->selected];
  struct ide_taskfile *t = &d->taskfile;

  if (r != IDE_devctrl_w) {
    if (t->status & ST_BSY) {
      ide_fault(d, "command written while busy");
      return;
    }
    /* ATA: the command block registers are written to BOTH devices,
     * whichever is selected - so a driver may load the address and count
     * and then select the drive (HDDRIVER does: SECNUM/CYL with the absent
     * slave selected, then DEVHEAD E0, then READ). Only the command and
     * data registers belong to the drive that is there. Dropping every
     * write while an absent drive was selected left the previous command's
     * address in place: with one IDE image, HDDRIVER read the partition's
     * boot sector where it asked for the root directory, and drive C
     * showed empty. */
    if (d->present == 0 && (r == IDE_data || r == IDE_command_w)) {
      ide_fault(d, "not present");
      return;
    }
  }

//  uint8_t ve;

  switch(r) {
    case IDE_data:
      ide_data_out(d, v, 1);
      break;
    case IDE_feature_w:                   /* both devices latch it -  */
      for (int i = 0; i < 2; i++)         /* not one mid-command      */
        if (!(c->drive[i].taskfile.status & ST_BSY)) c->drive[i].taskfile.feature = v;
      break;
    case IDE_sec_count:
      for (int i = 0; i < 2; i++)
        if (!(c->drive[i].taskfile.status & ST_BSY)) c->drive[i].taskfile.count = v;
      break;
    case IDE_lba_low:
      c->lba1 = v;
      break;
    case IDE_lba_mid:
      c->lba2 = v;
      break;
    case IDE_lba_hi:
      c->lba3 = v;
      break;
    case IDE_lba_top:
      c->selected = (v & DEVH_DEV) ? 1 : 0;
      /* Store the guest's mode bit as written: LBA set = LBA addressing,
       * clear = CHS (TOS 2.06's ROM routines, old drivers). Forcing LBA
       * here - the old behaviour - made the CHS path unreachable and sent
       * CHS 0/0/1 (the boot sector) to LBA 1 instead. */
      c->lba4 = v & (DEVH_HEAD | DEVH_DEV | DEVH_LBA);
      break;
    case IDE_command_w:
      t->command = v;
      ide_issue_command(t);
      break;
    case IDE_devctrl_w:
      /* ATA: "When the Device Control register is written, both devices
         respond to the write regardless of which device is selected" */
      if ((v ^ t->devctrl) & DCL_SRST) {
        if (v & DCL_SRST)
          ide_srst_begin(c);
        else
          ide_srst_end(c);
      }
      c->drive[0].taskfile.devctrl = v;	/* Check versus real h/w does this end up cleared */
      c->drive[1].taskfile.devctrl = v;
      break;
  }
}


/*
 *	16bit IDE controller emulation
 */

uint16_t IDE_read16 ( struct ide_controller *c, uint8_t r )
{
  struct ide_drive *d = &c->drive [c->selected];

  if ( r == IDE_data )
  {
    return ide_data_in ( d, 2 );
  }

  return IDE_read8 ( c, r );
}


void IDE_write16(struct ide_controller *c, uint8_t r, uint16_t v)
{
  struct ide_drive *d = &c->drive[c->selected];
  struct ide_taskfile *t = &d->taskfile;

  if (r != IDE_devctrl_w && (t->status & ST_BSY)) {
    ide_fault(d, "command written while busy");
    return;
  }
  if (r == IDE_data)
    ide_data_out(d, v, 2);
  else
    IDE_write8(c, r, v);
}


/*
 *	Allocate a new IDE controller emulation
 */
struct ide_controller *IDE_allocate(const char *name)
{
  struct ide_controller *c = calloc(1, sizeof(*c));
  if (c == NULL)
    return NULL;
  c->name = strdup(name);
  if (c->name == NULL) {
    free(c);
    return NULL;
  }
  c->drive[0].controller = c;
  c->drive[1].controller = c;
  c->drive[0].taskfile.drive = &c->drive[0];
  c->drive[1].taskfile.drive = &c->drive[1];
  return c;
}

#if (0)
/*
 *	Attach a file to a device on the controller
 */
int IDE_attach(struct ide_controller *c, int drive, int fd)
{
  struct ide_drive *d = &c->drive[drive];
  if (d->present) {
    ide_fault(d, "double attach");
    return -1;
  }
  d->fd = fd;
  
  if (read(d->fd, d->data, 512) != 512 ||
      read(d->fd, d->identify, 512) != 512) {
    ide_fault(d, "i/o error on attach");
    return -1;
  }
  //if (memcmp(d->data, ide_magic, 8)) {
  //  ide_fault(d, "bad magic");
  //  return -1;
  //}


  d->fd = fd;
  d->present = 1;
#ifdef ATARI_IDE_DIAG
  fprintf(stderr,
      "[IDE] identify: w0=%02X%02X cyls=%u heads=%u spt=%u lba=%u total=%u\n",
      d->identify[1], d->identify[0],
      (unsigned)(d->identify[2] | (d->identify[3] << 8)),
      (unsigned)(d->identify[6] | (d->identify[7] << 8)),
      (unsigned)(d->identify[12] | (d->identify[13] << 8)),
      (unsigned)(d->identify[99] >> 1 & 1),
      (unsigned)(d->identify[120] | (d->identify[121] << 8) |
                 ((uint32_t)(d->identify[122] | (d->identify[123] << 8)) << 16)));
#endif
  d->heads = d->identify[3];
  d->sectors = d->identify[6];
  d->cylinders = le16(d->identify[1]);
printf ( "[HDD%d] cyl: %d, hds: %d, sec: %d\n", drive, d->cylinders, d->heads, d->sectors );

  d->header_present = 1;
  if (d->identify[49] & le16(1 << 9))
    d->lba = 1;
  else
    d->lba = 0;
  return 0;
}
#endif

/* cryptodad */
/* attach a floppy disk image .ST */
int ide_attach_st (struct ide_controller *c, int drive, int fd)
{
  struct ide_drive *d = &c->drive [drive & 1];

  if (d->present) 
  {
    //DEBUG_PRINTF ("[IDE/FDD] Drive already attached.\n");
    return -1;
  }

  d->fd = fd;
  d->present = 1;
  d->lba = 1;           /* LBA addressing only */
  d->header_present = 0;

  d->heads = 2;
  d->sectors = 9;
  d->cylinders = 80;

  /* Initialise lba4 with LBA flag set */
  d->controller->lba4 = DEVH_LBA;

  uint64_t file_size = lseek(fd, 0, SEEK_END);
  lseek(fd, 0, SEEK_SET);

  if (file_size > 720 * 1024) {
    printf ( "[IDE/FDD] %s Floppy image is too big\n", __func__ );
    return -1;
  }

  ide_make_ident ( drive, d->cylinders, d->heads, d->sectors, "PISTORM IDE FD", d->identify );

  return 0;
}




// Attach a headerless HDD image to the controller
// ATA defines limitations for capacity to 8GB
int ide_attach_hdf ( struct ide_controller *c, int drive, int fd )
{
  struct ide_drive *d = &c->drive [drive & 1];

  if ( d->present ) 
  {
    //DEBUG_PRINTF ("[IDE/HDL] Drive already attached.\n");
    return -1;
  }

  /* Validate BEFORE claiming the slot: the old order set present/fd and
   * then returned -1 on a too-small image, leaving a half-attached drive
   * that IDENTIFY would answer for. */
  off64_t file_size = lseek64 ( fd, 0, SEEK_END );
  lseek64 ( fd, 0, SEEK_SET );

  if (file_size < 4 * 1000 * 1000) {
    printf ( "[IDE/HDD] File size is too small. Image must be > 4 MB\n" );
    return -1;
  }

  d->fd = fd;
  d->present = 1;
  d->lba = 1;           /* LBA addressing only */

  d->heads = 16;
  d->sectors = 63;
  d->header_present = 0;

  /* if drive < 528 MB word[1] (default cylinders) <= 1024 */
  /* word[3] <= 16 */
  /*
  if ( file_size < (528 * 1000 * 1000) ) 
  {
    d->cylinders = (file_size / (d->sectors * d->heads) / 512) + 1;
  }

  else if ( file_size < (1056 * 1000 * 1000) ) 
  {
    d->heads = 32;
  }

  else if ( file_size < (2112 * 1000 * 1000) ) 
  {
    d->heads = 64;
  }

  else if ( file_size < (4224 * 1000 * 1000) ) 
  {
    d->heads = 128;
  }
  */
  d->cylinders = (file_size / 512) / (d->sectors * d->heads);
  d->LBA = d->cylinders * 512;

  //printf ("[IDE/HDL] Cylinders: %d Heads: %d Sectors: %d - filesize = %llu, lba = 0x%X\n", 
  //  d->cylinders, d->heads, d->sectors, file_size, d->LBA );


  ide_make_ident ( drive, d->cylinders, d->heads, d->sectors, "PISTORM IDE DK", d->identify );

  /* Words 60-61 must give the WHOLE image, not cyl*16*63.
   * The cylinder count rounds down, so up to 1007 sectors at the end of
   * the file were not reported. Partitioners fill the file to its last
   * sector, and P. Putnik's IDE driver drops any partition whose end lies
   * past words 60-61: 1GBIDE.img lost its 3rd partition (ends 1933611,
   * reported 1933344) and the Satan image lost its only one (ends 475199,
   * reported 474768). */
  {
    uint64_t total = (uint64_t)file_size / 512;
    if (total > 0x0FFFFFFF) total = 0x0FFFFFFF;          /* LBA28 limit */
    put_le16(d->identify + 60, total & 0xffff);
    put_le16(d->identify + 61, total >> 16);
    printf("[IDE] DK%d: %llu sectors (CHS %u/%u/%u = %u)\n", drive,
           (unsigned long long)total, d->cylinders, d->heads, d->sectors,
           (unsigned)(d->cylinders * d->heads * d->sectors));
  }

  return 0;
}


/*
 *	Detach an IDE device from the interface (not hot pluggable)
 */
void ide_detach(struct ide_drive *d)
{
  close(d->fd);
  d->fd = -1;
  d->present = 0;
}


/*
 *	Free up and release and IDE controller
 */
void ide_free(struct ide_controller *c)
{
  if (c->drive[0].present)
    ide_detach(&c->drive[0]);
  if (c->drive[1].present)
    ide_detach(&c->drive[1]);
  free((void *)c->name);
  free(c);
}


/*
 *	Emulation interface for an 8bit controller using latches on the
 *	data register
 */
uint8_t ide_read_latched(struct ide_controller *c, uint8_t reg)
{
  uint16_t v;
  if (reg == IDE_data_latch)
    return c->data_latch;
  v = IDE_read16(c, reg);
  if (reg == IDE_data) {
    c->data_latch = v >> 8;
    v &= 0xFF;
  }
  return v;
}


void ide_write_latched ( struct ide_controller *c, uint8_t reg, uint8_t v )
{
  uint16_t d = v;

  if (reg == IDE_data_latch) {
    c->data_latch = v;
    return;
  }
  if (reg == IDE_data)
    d |=  (c->data_latch << 8);
  IDE_write16(c, reg, d);
}


static void make_ascii(uint16_t *p, const char *t, int len)
{
  int i;
  char *d = (char *)p;
//  strncpy(d, t, len);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-truncation"
  strncpy(d, t, len);
#pragma GCC diagnostic pop

  //for (i = 0; i < len; i += 2) {
  //  char c = *d;
    //*d = d[1];
    //d[1] = c;
    //d[0] = d[0];
    //d[1] = d[1];
  //  d += 2;
  //}
}


static void make_serial(uint16_t *p)
{
  char buf[21];
  srand(getpid()^time(NULL));
  snprintf(buf, 21, "%08d%08d%04d", rand(), rand(), rand());
  make_ascii(p, buf, 20);
}






#define FW_VERSION "1.0"

static void put_le16(uint16_t *p, unsigned int v)
{
    *p = v;
}

static void padstr(char *str, const char *src, int len)
{
	int i, v;
	for (i = 0; i < len; i++)
	{
		if (*src)
			v = *src++;
		else
			v = ' ';
		str[i^1] = v;
	}
}


int ide_make_ident ( int drive, uint16_t c, uint8_t h, uint8_t s, char *name, uint16_t *target )
{
	uint32_t oldsize;
	char buf[40];
  uint16_t *p = target;
  uint32_t sectors;

  memset ( p, 0, 512 );
  oldsize = c * h * s;
//printf ( "%s 1\n", __func__ );
	
	put_le16(p + 0, (1 << 15) | (1 << 6));//0x0040);
	put_le16(p + 1, c);
	put_le16(p + 3, h);
	
	put_le16(p + 6, s);
	snprintf(buf, sizeof(buf), "QM%05d", 12345 );
	
  strncpy((char*)(p + 10), buf, 20);

	put_le16(p + 21, 512); /* cache size in sectors */
	put_le16(p + 22, 4); /* ecc bytes */
	
  strncpy((char*)(p + 23), FW_VERSION, 8);
	/* Use the same convention for the name as SCSI disks are using: The
	 * first 8 characters should be the vendor, i.e. use 2 spaces here */
	snprintf(buf, sizeof(buf), "%s%d %liM", name, drive,
            (long)( oldsize / (1024 * 1024 / 512 )));
	
  strncpy((char*)(p + 27), buf, 40);

#if MAX_MULT_SECTORS > 1
	put_le16(p + 47, 0x8000 | 1);//MAX_MULT_SECTORS);
#endif

	put_le16(p + 48, 1); /* dword I/O */
	put_le16(p + 49, (1 << 9)); /* LBA supported (always) */
	put_le16(p + 51, (240 << 8)); //0x200); /* PIO transfer cycle */
	put_le16(p + 52, 0x200); /* DMA transfer cycle */
	put_le16(p + 53, (1 << 1) | (1 << 0)); /* words 54-58 and 64-70 are valid */

	put_le16(p + 54, c);
	put_le16(p + 55, h);
	put_le16(p + 56, s);

  sectors = c * h * s;

	put_le16(p + 57, sectors & 0xffff);
	put_le16(p + 58, sectors >> 16);

	/* Words 60-61: total user-addressable LBA sectors (mandatory for LBA drives) */
	put_le16(p + 60, sectors & 0xffff);
	put_le16(p + 61, sectors >> 16);

	/* ATA strings (serial 10-19, firmware 23-26, model 27-46) hold two
	 * characters per word, the FIRST in the high byte. They were copied
	 * in as plain bytes, so every pair came out swapped - HDDRUTIL showed
	 * "IPTSRO MDI EKD" for "PISTORM IDE DK". Swap each pair here; the
	 * word values then carry the text the way a real drive sends it. */
	{
		uint8_t *b = (uint8_t *)target;
		static const int rng[3][2] = { {10, 20}, {23, 27}, {27, 47} };
		for (int k = 0; k < 3; k++)
			for (int w = rng[k][0]; w < rng[k][1]; w++) {
				uint8_t t = b[w * 2];
				b[w * 2] = b[w * 2 + 1];
				b[w * 2 + 1] = t;
			}
	}


  return 0;
}


int IDE_make_drive(uint8_t type, int fd)
{
  uint8_t s, h;
  uint16_t c;
  uint32_t sectors;
  uint16_t ident[256];
printf ( "%s 1\n", __func__ );
  if (type < 1 || type > MAX_DRIVE_TYPE)
    return -2;
printf ( "%s 2\n", __func__ );
  memset(ident, 0, 512);
  memcpy(ident, ide_magic, 8);

  if (write(fd, ident, 512) != 512)
    return -1;
printf ( "%s 3\n", __func__ );
  memset(ident, 0, 8);
  ident[0] = le16((1 << 15) | (1 << 6));	/* Non removable */
  make_serial(ident + 10);
  ident[47] = 0; /* no read multi for now */
  ident[51] = le16(240 /* PIO2 */ << 8);	/* PIO cycle time */
  ident[53] = le16(1);		/* Geometry words are valid */

  switch(type) 
  {
    case ACME_ROADRUNNER:
      /* 504MB drive with LBA support */
      c = 1024;
      h = 16;
      s = 63;
      make_ascii(ident + 23, "A001.001", 8);
      make_ascii(ident + 27, "ACME ROADRUNNER v0.1", 40);
      ident[49] = le16(1 << 9); /* LBA */
      break;
    case ACME_ULTRASONICUS:
      /* 40MB drive with LBA support */
      c = 977;
      h = 5;
      s = 16;
      ident[49] = le16(1 << 9); /* LBA */
      make_ascii(ident + 23, "A001.001", 8);
      make_ascii(ident + 27, "ACME ULTRASONICUS AD INFINITUM v0.1", 40);
      break;
    case ACME_NEMESIS:
      /* 20MB drive with LBA support */
      c = 615;
      h = 4;
      s = 16;
      ident[49] = le16(1 << 9); /* LBA */
      make_ascii(ident + 23, "A001.001", 8);
      make_ascii(ident + 27, "ACME NEMESIS RIDICULII v0.1", 40);
      break;
    case ACME_COYOTE:
      /* 20MB drive - now with LBA support */
      c = 615;
      h = 4;
      s = 16;
      ident[49] = le16(1 << 9); /* LBA */
      make_ascii(ident + 23, "A001.001", 8);
      make_ascii(ident + 27, "ACME COYOTE v0.1", 40);
      break;
    case ACME_ACCELLERATTI:
      c = 1024;
      h = 16;
      s = 16;
      ident[49] = le16(1 << 9); /* LBA */
      make_ascii(ident + 23, "A001.001", 8);
      make_ascii(ident + 27, "ACME ACCELLERATTI INCREDIBILUS v0.1", 40);
      break;
    case ACME_ZIPPIBUS:
      c = 1024;
      h = 16;
      s = 32;
      ident[49] = le16(1 << 9); /* LBA */
      make_ascii(ident + 23, "A001.001", 8);
      make_ascii(ident + 27, "ACME ZIPPIBUS v0.1", 40);
      break;
  }

  ident[1] = le16(c);
  ident[3] = le16(h);
  ident[6] = le16(s);
  ident[54] = ident[1];
  ident[55] = ident[3];
  ident[56] = ident[6];
  sectors = c * h * s;
  ident[57] = le16(sectors & 0xFFFF);
  ident[58] = le16(sectors >> 16);
  ident[60] = ident[57];
  ident[61] = ident[58];

  if (write(fd, ident, 512) != 512)
    return -1;

  memset(ident, 0xE5, 512);

  while(sectors--)
    if (write(fd, ident, 512) != 512)
      return -1;

  return 0;
}