/* The IKBD time-of-day clock, answered from the Pi's clock.
 * See ikbd_clock.h for what and why.
 *
 * Threads: ikbd_clock_tx() runs on the CPU thread (ACIA data writes),
 * ikbd_clock_rx() on the CPU thread (ACIA data reads) and
 * ikbd_clock_packet() on the CPU thread too (kbd_usb.c's $1C answer runs
 * from the tx snoop). So plain statics. */

#include "ikbd_clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* the reply must follow the $1C within this, or it is not the reply */
#define ARM_US      500000
/* a gap longer than any packet's byte spacing (1.28 ms) resyncs framing */
#define RESYNC_US   4000

static time_t   wall_default(void) { return time(NULL); }
static uint64_t us_default(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static time_t   (*wall_now)(void) = wall_default;
static uint64_t (*mono_us)(void)  = us_default;

static int      enabled = -1;
static long     offset_s;           /* guest time minus Pi time          */
static int      announced;

/* guest -> IKBD command tracker */
static int      tx_cmd;
static int      tx_left;            /* parameter bytes still to come     */
static int      tx_memload;         /* $20 data bytes still to come      */
static uint8_t  tx_param[6];
static int      tx_n;

/* IKBD -> guest framing */
static int      rx_left;            /* data bytes owed to the packet     */
static int      rx_rewrite;         /* current packet is our clock reply */
static uint8_t  rx_pkt[7];
static uint64_t rx_last_us;
static int      armed;
static uint64_t armed_us;
static int      last_rewritten;     /* the byte last handed out was ours */
static uint8_t  last_out;

void ikbd_clock_test_hooks(time_t (*wall)(void), uint64_t (*us)(void))
{
    wall_now = wall ? wall : wall_default;
    mono_us  = us ? us : us_default;
    enabled = 1;
    offset_s = 0;
    announced = 1;
    tx_cmd = tx_left = tx_memload = tx_n = 0;
    rx_left = rx_rewrite = armed = last_rewritten = 0;
    rx_last_us = armed_us = 0;
}

int ikbd_clock_on(void)
{
    if (enabled < 0) {
        const char *e = getenv("PISTORM_IKBD_CLOCK");
        enabled = !(e && (*e == '0' || !strcasecmp(e, "off") ||
                          !strcasecmp(e, "false")));
        if (!enabled)
            printf("[IKBD] clock: off (PISTORM_IKBD_CLOCK=0) - the guest "
                   "gets the real IKBD's own clock\n");
    }
    return enabled;
}

static uint8_t bcd(int v)          { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
static int     unbcd(uint8_t b)
{
    if ((b >> 4) > 9 || (b & 15) > 9)
        return -1;                  /* not BCD: "leave this field alone" */
    return (b >> 4) * 10 + (b & 15);
}

void ikbd_clock_packet(uint8_t out[7])
{
    time_t t = wall_now() + offset_s;
    struct tm tm;
    localtime_r(&t, &tm);
    out[0] = 0xFC;
    out[1] = bcd(tm.tm_year % 100);
    out[2] = bcd(tm.tm_mon + 1);
    out[3] = bcd(tm.tm_mday);
    out[4] = bcd(tm.tm_hour);
    out[5] = bcd(tm.tm_min);
    out[6] = bcd(tm.tm_sec);
    if (!announced) {
        announced = 1;
        printf("[IKBD] clock: guest asked for the time - answered "
               "%04d-%02d-%02d %02d:%02d:%02d (Pi clock%s)\n",
               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
               tm.tm_hour, tm.tm_min, tm.tm_sec,
               offset_s ? " + guest offset" : "");
    }
}

/* $1B yy mm dd hh mm ss from the guest: remember it as an offset. A
 * field that is not valid BCD keeps its current value (IKBD rule). */
static void guest_set(const uint8_t p[6])
{
    time_t now = wall_now();
    time_t cur = now + offset_s;
    struct tm tm;
    localtime_r(&cur, &tm);

    int f[6];
    for (int i = 0; i < 6; i++)
        f[i] = unbcd(p[i]);
    if (f[0] >= 0) tm.tm_year = f[0] < 80 ? f[0] + 100 : f[0];
    if (f[1] >= 1 && f[1] <= 12) tm.tm_mon  = f[1] - 1;
    if (f[2] >= 1 && f[2] <= 31) tm.tm_mday = f[2];
    if (f[3] >= 0 && f[3] <= 23) tm.tm_hour = f[3];
    if (f[4] >= 0 && f[4] <= 59) tm.tm_min  = f[4];
    if (f[5] >= 0 && f[5] <= 59) tm.tm_sec  = f[5];
    tm.tm_isdst = -1;
    time_t want = mktime(&tm);
    if (want == (time_t)-1)
        return;
    offset_s = (long)(want - now);
    printf("[IKBD] clock: guest set %04d-%02d-%02d %02d:%02d:%02d - "
           "kept as %+ld s from the Pi clock\n",
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
           tm.tm_hour, tm.tm_min, tm.tm_sec, offset_s);
}

static int param_len(uint8_t cmd)
{
    switch (cmd) {
        case 0x80: case 0x07: case 0x17: return 1;
        case 0x0A: case 0x0B: case 0x0C: case 0x21: case 0x22: return 2;
        case 0x20: return 3;
        case 0x09: return 4;
        case 0x0E: return 5;
        case 0x19: case 0x1B: return 6;
        default:   return 0;
    }
}

void ikbd_clock_tx(uint8_t v)
{
    if (!ikbd_clock_on())
        return;
    if (tx_memload > 0) {           /* $20 data: not commands            */
        tx_memload--;
        return;
    }
    if (tx_left > 0) {
        if (tx_n < 6)
            tx_param[tx_n++] = v;
        if (--tx_left == 0) {
            if (tx_cmd == 0x1B)
                guest_set(tx_param);
            else if (tx_cmd == 0x20)
                tx_memload = v;
            else if (tx_cmd == 0x80 && v == 0x01)
                rx_left = rx_rewrite = armed = 0;   /* IKBD reset       */
        }
        return;
    }
    tx_left = param_len(v);
    if (tx_left) {
        tx_cmd = v;
        tx_n = 0;
    } else if (v == 0x1C) {
        armed = 1;
        armed_us = mono_us();
        const char *d = getenv("PISTORM_CLOCK_DIAG");
        if (d && *d == '1')
            fprintf(stderr, "[CLOCKDIAG] guest sent the IKBD $1C (time-of-day request)\n");
    }
}

static int rx_pkt_len(uint8_t h)
{
    switch (h) {
        case 0xF6: return 7;
        case 0xF7: return 5;
        case 0xF8: case 0xF9: case 0xFA: case 0xFB: return 2;
        case 0xFC: return 6;
        case 0xFD: return 2;
        case 0xFE: case 0xFF: return 1;
        default:   return 0;
    }
}

uint8_t ikbd_clock_rx(uint8_t v, int fresh)
{
    if (!ikbd_clock_on())
        return v;
    if (!fresh) {
        /* the guest re-read the last byte: show it the same as before */
        return last_rewritten ? last_out : v;
    }
    uint64_t t = mono_us();
    if (rx_left > 0 && t - rx_last_us > RESYNC_US)
        rx_left = rx_rewrite = 0;
    rx_last_us = t;

    if (rx_left > 0) {
        int i = 7 - rx_left;        /* 1..6 */
        rx_left--;
        last_rewritten = rx_rewrite;
        if (rx_rewrite) {
            v = last_out = rx_pkt[i];
            if (rx_left == 0)
                rx_rewrite = 0;
        }
        return v;
    }
    last_rewritten = 0;
    rx_left = rx_pkt_len(v);
    rx_rewrite = 0;
    if (v == 0xFC && armed && t - armed_us < ARM_US) {
        armed = 0;
        ikbd_clock_packet(rx_pkt);
        rx_rewrite = 1;
    }
    return v;
}
