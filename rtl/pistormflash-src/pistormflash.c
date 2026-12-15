/*
 *  Lib(X)SVF  -  A library for implementing SVF and XSVF JTAG players
 *
 *  Copyright (C) 2009  RIEGL Research ForschungsGmbH
 *  Copyright (C) 2009  Clifford Wolf <clifford@clifford.at>
 *  
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *  
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

#include "libxsvf.h"

#include <sys/time.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>


/** BEGIN: Low-Level I/O Implementation **/

/*
 * PiStorm: the CPLD's JTAG port on the Pi's header -
 *
 *     TMS = GPIO 24   TDO = GPIO 25 (in)   TCK = GPIO 26   TDI = GPIO 27
 *
 * (the pins of the original 32-bit pistormflash, read from its code).
 * GPIO 0-23 are the PiStorm bus and are never touched here.
 *
 * Two GPIO blocks, chosen at run time from the device tree:
 *   - BCM2835/2837/2711 (Pi 3, Pi 4): /dev/gpiomem - GPFSEL2, GPSET0,
 *     GPCLR0, GPLEV0, as the original;
 *   - RP1 (Pi 5, bcm2712): /dev/gpiomem0 - io_bank0 (function select),
 *     sys_rio0 (SET/CLR aliases of OUT and OE, SYNC_IN), pads_bank0.
 *     Writes to RP1 cross PCIe and are POSTED, so each pin change is read
 *     back once before the half-period starts: the edge is on the wire
 *     when the delay begins, not some time later.
 *
 * TCK runs at about 250 kHz (2 us half-period, timed by the clock, not a
 * loop count - the same on a 1.4 GHz Pi 3 and a 2.4 GHz Pi 5). The MAX II
 * takes far faster; this is for margin on long PiStorm wiring.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <time.h>
#include <stdint.h>

#define PIN_TMS 24
#define PIN_TDO 25
#define PIN_TCK 26
#define PIN_TDI 27
/* TCK half period: 2 us (about 250 kHz) unless the SVF asks for slower */
#define HALF_NS_MIN 2000L
static long half_ns = HALF_NS_MIN;

static int is_rp1;

/* BCM283x / BCM2711 */
static volatile uint32_t *bcm;		/* GPIO block via /dev/gpiomem */

/* RP1 */
static volatile uint32_t *rp1_io, *rp1_rio, *rp1_pads;
#define RIO_SET		(0x2000 / 4)
#define RIO_CLR		(0x3000 / 4)
#define RIO_OUT		(0x00 / 4)
#define RIO_OE		(0x04 / 4)
#define RIO_SYNC_IN	(0x0C / 4)

static int board_is_pi5(void)
{
	char buf[256];
	int fd = open("/proc/device-tree/compatible", O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return 0;
	for (ssize_t i = 0; i < n; i++)
		if (!buf[i])
			buf[i] = ' ';
	buf[n] = 0;
	return strstr(buf, "bcm2712") != NULL;
}

static void wait_ns(long ns)
{
	struct timespec t0, t;

	clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
	do
		clock_gettime(CLOCK_MONOTONIC_RAW, &t);
	while ((t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) < ns);
}

static void *map_dev(const char *dev, size_t len)
{
	int fd = open(dev, O_RDWR | O_SYNC);
	void *p;

	if (fd < 0) {
		fprintf(stderr, "pistormflash: cannot open %s: %s\n", dev, strerror(errno));
		exit(1);
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		fprintf(stderr, "pistormflash: cannot map %s: %s\n", dev, strerror(errno));
		exit(1);
	}
	return p;
}

static void pin_fsel_bcm(int pin, int fsel)	/* 0 = input, 1 = output */
{
	volatile uint32_t *r = bcm + pin / 10;
	int sh = (pin % 10) * 3;

	*r = (*r & ~(7u << sh)) | ((uint32_t)fsel << sh);
}

static void io_setup(void)
{
	is_rp1 = board_is_pi5();
	if (is_rp1) {
		/* io_bank0 at 0, sys_rio0 at +0x10000, pads_bank0 at +0x20000 */
		volatile uint8_t *m = map_dev("/dev/gpiomem0", 0x30000);
		const uint32_t outs = (1u << PIN_TMS) | (1u << PIN_TCK) | (1u << PIN_TDI);

		rp1_io = (volatile uint32_t *)m;
		rp1_rio = (volatile uint32_t *)(m + 0x10000);
		rp1_pads = (volatile uint32_t *)(m + 0x20000);
		rp1_rio[RIO_CLR + RIO_OUT] = outs;		/* low before driven */
		for (int n = PIN_TMS; n <= PIN_TDI; n++) {
			/* input enabled, 8 mA, Schmitt, fast slew; no pulls */
			rp1_pads[1 + n] = 0x63;
			rp1_io[2 * n + 1] = 5;			/* FUNCSEL 5 = SYS_RIO */
		}
		rp1_rio[RIO_CLR + RIO_OE] = 1u << PIN_TDO;	/* TDO an input */
		rp1_rio[RIO_SET + RIO_OE] = outs;
		(void)rp1_rio[RIO_SYNC_IN];
		fprintf(stderr, "pistormflash: Raspberry Pi 5 (RP1), JTAG on GPIO 24-27\n");
	} else {
		bcm = map_dev("/dev/gpiomem", 4096);
		pin_fsel_bcm(PIN_TDO, 0);
		pin_fsel_bcm(PIN_TMS, 1);
		pin_fsel_bcm(PIN_TCK, 1);
		pin_fsel_bcm(PIN_TDI, 1);
	}
	wait_ns(half_ns);
}

static void io_shutdown(void)
{
	/* leave the pins as they are, as the original did */
}

static void set_pin(int pin, int val)
{
	if (is_rp1) {
		rp1_rio[(val ? RIO_SET : RIO_CLR) + RIO_OUT] = 1u << pin;
		(void)rp1_rio[RIO_SYNC_IN];		/* flush the posted write */
	} else {
		bcm[val ? 7 : 10] = 1u << pin;		/* GPSET0 / GPCLR0 */
	}
}

static void io_tms(int val)
{
	set_pin(PIN_TMS, val);
}

static void io_tdi(int val)
{
	set_pin(PIN_TDI, val);
}

static void io_tck(int val)
{
	wait_ns(half_ns);
	set_pin(PIN_TCK, val);
	wait_ns(half_ns);
}

static void io_sck(int val)
{
	(void)val;				/* no SCK on a PiStorm */
}

static void io_trst(int val)
{
	(void)val;				/* no TRST on a PiStorm */
}

static int io_tdo(void)
{
	uint32_t lev = is_rp1 ? rp1_rio[RIO_SYNC_IN] : bcm[13];	/* GPLEV0 */

	return (lev >> PIN_TDO) & 1;
}

/** END: Low-Level I/O Implementation **/


struct udata_s {
	FILE *f;
	int verbose;
	int clockcount;
	int bitcount_tdi;
	int bitcount_tdo;
	int retval_i;
	int retval[256];
};

static int h_setup(struct libxsvf_host *h)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 2) {
		fprintf(stderr, "[SETUP]\n");
		fflush(stderr);
	}
	io_setup();
	return 0;
}

static int h_shutdown(struct libxsvf_host *h)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 2) {
		fprintf(stderr, "[SHUTDOWN]\n");
		fflush(stderr);
	}
	io_shutdown();
	return 0;
}

static void h_udelay(struct libxsvf_host *h, long usecs, int tms, long num_tck)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 3) {
		fprintf(stderr, "[DELAY:%ld, TMS:%d, NUM_TCK:%ld]\n", usecs, tms, num_tck);
		fflush(stderr);
	}
	if (num_tck > 0) {
		struct timeval tv1, tv2;
		gettimeofday(&tv1, NULL);
		io_tms(tms);
		while (num_tck > 0) {
			io_tck(0);
			io_tck(1);
			num_tck--;
		}
		gettimeofday(&tv2, NULL);
		if (tv2.tv_sec > tv1.tv_sec) {
			usecs -= (1000000 - tv1.tv_usec) + (tv2.tv_sec - tv1.tv_sec - 1) * 1000000;
			tv1.tv_usec = 0;
		}
		usecs -= tv2.tv_usec - tv1.tv_usec;
		if (u->verbose >= 3) {
			fprintf(stderr, "[DELAY_AFTER_TCK:%ld]\n", usecs > 0 ? usecs : 0);
			fflush(stderr);
		}
	}
	if (usecs > 0) {
		usleep(usecs);
	}
}

static int h_getbyte(struct libxsvf_host *h)
{
	struct udata_s *u = h->user_data;
	return fgetc(u->f);
}

static int h_pulse_tck(struct libxsvf_host *h, int tms, int tdi, int tdo, int rmask, int sync)
{
	struct udata_s *u = h->user_data;

	io_tms(tms);

	if (tdi >= 0) {
		u->bitcount_tdi++;
		io_tdi(tdi);
	}

	io_tck(0);
	io_tck(1);

	int line_tdo = io_tdo();
	int rc = line_tdo >= 0 ? line_tdo : 0;

	if (rmask == 1 && u->retval_i < 256)
		u->retval[u->retval_i++] = line_tdo;

	if (tdo >= 0 && line_tdo >= 0) {
		u->bitcount_tdo++;
		if (tdo != line_tdo)
			rc = -1;
	}

	if (u->verbose >= 4) {
		fprintf(stderr, "[TMS:%d, TDI:%d, TDO_ARG:%d, TDO_LINE:%d, RMASK:%d, RC:%d]\n", tms, tdi, tdo, line_tdo, rmask, rc);
	}

	u->clockcount++;
	return rc;
}

static void h_pulse_sck(struct libxsvf_host *h)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 4) {
		fprintf(stderr, "[SCK]\n");
	}
	io_sck(0);
	io_sck(1);
}

static void h_set_trst(struct libxsvf_host *h, int v)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 4) {
		fprintf(stderr, "[TRST:%d]\n", v);
	}
	io_trst(v);
}

static int h_set_frequency(struct libxsvf_host *h, int v)
{
	/* FREQUENCY is the fastest TCK the file allows */
	long ns = v > 0 ? 500000000L / v : HALF_NS_MIN;
	half_ns = ns > HALF_NS_MIN ? ns : HALF_NS_MIN;
	fprintf(stderr, "JTAG clock %ld kHz (SVF FREQUENCY %d Hz)\n", 500000L / half_ns, v);
	return 0;
}

static void h_report_tapstate(struct libxsvf_host *h)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 3) {
		fprintf(stderr, "[%s]\n", libxsvf_state2str(h->tap_state));
	}
}

static void h_report_device(struct libxsvf_host *h, unsigned long idcode)
{
	// struct udata_s *u = h->user_data;
	printf("idcode=0x%08lx, revision=0x%01lx, part=0x%04lx, manufactor=0x%03lx\n", idcode,
			(idcode >> 28) & 0xf, (idcode >> 12) & 0xffff, (idcode >> 1) & 0x7ff);
}

static void h_report_status(struct libxsvf_host *h, const char *message)
{
	struct udata_s *u = h->user_data;
	if (u->verbose >= 2) {
		fprintf(stderr, "[STATUS] %s\n", message);
	}
}

static void h_report_error(struct libxsvf_host *h, const char *file, int line, const char *message)
{
	fprintf(stderr, "[%s:%d] %s\n", file, line, message);
}

static int realloc_maxsize[LIBXSVF_MEM_NUM];

static void *h_realloc(struct libxsvf_host *h, void *ptr, int size, enum libxsvf_mem which)
{
	struct udata_s *u = h->user_data;
	if (size > realloc_maxsize[which])
		realloc_maxsize[which] = size;
	if (u->verbose >= 3) {
		fprintf(stderr, "[REALLOC:%s:%d]\n", libxsvf_mem2str(which), size);
	}
	return realloc(ptr, size);
}

static struct udata_s u;

static struct libxsvf_host h = {
	.udelay = h_udelay,
	.setup = h_setup,
	.shutdown = h_shutdown,
	.getbyte = h_getbyte,
	.pulse_tck = h_pulse_tck,
	.pulse_sck = h_pulse_sck,
	.set_trst = h_set_trst,
	.set_frequency = h_set_frequency,
	.report_tapstate = h_report_tapstate,
	.report_device = h_report_device,
	.report_status = h_report_status,
	.report_error = h_report_error,
	.realloc = h_realloc,
	.user_data = &u
};

const char *progname;

static void copyleft()
{
	static int already_printed = 0;
	if (already_printed)
		return;
	fprintf(stderr, "pistormflash (xsvftool-gpio for the PiStorm: Pi 3/4 and Pi 5), part of Lib(X)SVF (http://www.clifford.at/libxsvf/).\n");
	fprintf(stderr, "Copyright (C) 2009  RIEGL Research ForschungsGmbH\n");
	fprintf(stderr, "Copyright (C) 2009  Clifford Wolf <clifford@clifford.at>\n");
	fprintf(stderr, "Lib(X)SVF is free software licensed under the ISC license.\n");
	already_printed = 1;
}

static void help()
{
	copyleft();
	fprintf(stderr, "\n");
	fprintf(stderr, "Usage: %s [ -r funcname ] [ -v ... ] [ -L | -B ] { -s svf-file | -x xsvf-file | -c } ...\n", progname);
	fprintf(stderr, "\n");
	fprintf(stderr, "   -r funcname\n");
	fprintf(stderr, "          Dump C-code for pseudo-allocator based on example files\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "   -v, -vv, -vvv, -vvvv\n");
	fprintf(stderr, "          Verbose, more verbose and even more verbose\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "   -L, -B\n");
	fprintf(stderr, "          Print RMASK bits as hex value (little or big endian)\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "   -s svf-file\n");
	fprintf(stderr, "          Play the specified SVF file\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "   -x xsvf-file\n");
	fprintf(stderr, "          Play the specified XSVF file\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "   -c\n");
	fprintf(stderr, "          List devices in JTAG chain\n");
	fprintf(stderr, "\n");
	exit(1);
}

int main(int argc, char **argv)
{
	int rc = 0;
	int gotaction = 0;
	int hex_mode = 0;
	const char *realloc_name = NULL;
	int opt, i, j;

	progname = argc >= 1 ? argv[0] : "xvsftool";
	while ((opt = getopt(argc, argv, "r:vLBx:s:c")) != -1)
	{
		switch (opt)
		{
		case 'r':
			realloc_name = optarg;
			break;
		case 'v':
			copyleft();
			u.verbose++;
			break;
		case 'x':
		case 's':
			gotaction = 1;
			if (u.verbose)
				fprintf(stderr, "Playing %s file `%s'.\n", opt == 's' ? "SVF" : "XSVF", optarg);
			if (!strcmp(optarg, "-"))
				u.f = stdin;
			else
				u.f = fopen(optarg, "rb");
			if (u.f == NULL) {
				fprintf(stderr, "Can't open %s file `%s': %s\n", opt == 's' ? "SVF" : "XSVF", optarg, strerror(errno));
				rc = 1;
				break;
			}
			if (libxsvf_play(&h, opt == 's' ? LIBXSVF_MODE_SVF : LIBXSVF_MODE_XSVF) < 0) {
				fprintf(stderr, "Error while playing %s file `%s'.\n", opt == 's' ? "SVF" : "XSVF", optarg);
				rc = 1;
			}
			if (strcmp(optarg, "-"))
				fclose(u.f);
			break;
		case 'c':
			gotaction = 1;
			if (libxsvf_play(&h, LIBXSVF_MODE_SCAN) < 0) {
				fprintf(stderr, "Error while scanning JTAG chain.\n");
				rc = 1;
			}
			break;
		case 'L':
			hex_mode = 1;
			break;
		case 'B':
			hex_mode = 2;
			break;
		default:
			help();
			break;
		}
	}

	if (!gotaction)
		help();

	if (u.verbose) {
		fprintf(stderr, "Total number of clock cycles: %d\n", u.clockcount);
		fprintf(stderr, "Number of significant TDI bits: %d\n", u.bitcount_tdi);
		fprintf(stderr, "Number of significant TDO bits: %d\n", u.bitcount_tdo);
		if (rc == 0) {
			fprintf(stderr, "Finished without errors.\n");
		} else {
			fprintf(stderr, "Finished with errors!\n");
		}
	}

	if (u.retval_i) {
		if (hex_mode) {
			printf("0x");
			for (i=0; i < u.retval_i; i+=4) {
				int val = 0;
				for (j=i; j<i+4; j++)
					val = val << 1 | u.retval[hex_mode > 1 ? j : u.retval_i - j - 1];
				printf("%x", val);
			}
		} else {
			printf("%d rmask bits:", u.retval_i);
			for (i=0; i < u.retval_i; i++)
				printf(" %d", u.retval[i]);
		}
		printf("\n");
	}

	if (realloc_name) {
		int num = 0;
		for (i = 0; i < LIBXSVF_MEM_NUM; i++) {
			if (realloc_maxsize[i] > 0)
				num = i+1;
		}
		printf("void *%s(void *h, void *ptr, int size, int which) {\n", realloc_name);
		for (i = 0; i < num; i++) {
			if (realloc_maxsize[i] > 0)
				printf("\tstatic unsigned char buf_%s[%d];\n", libxsvf_mem2str(i), realloc_maxsize[i]);
		}
		printf("\tstatic unsigned char *buflist[%d] = {", num);
		for (i = 0; i < num; i++) {
			if (realloc_maxsize[i] > 0)
				printf("%sbuf_%s", i ? ", " : " ", libxsvf_mem2str(i));
			else
				printf("%s(void*)0", i ? ", " : " ");
		}
		printf(" };\n\tstatic int sizelist[%d] = {", num);
		for (i = 0; i < num; i++) {
			if (realloc_maxsize[i] > 0)
				printf("%ssizeof(buf_%s)", i ? ", " : " ", libxsvf_mem2str(i));
			else
				printf("%s0", i ? ", " : " ");
		}
		printf(" };\n");
		printf("\treturn which < %d && size <= sizelist[which] ? buflist[which] : (void*)0;\n", num);
		printf("};\n");
	}

	return rc;
}

