/* Host test for platforms/atari/ikbd_clock.c - make && ./test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../platforms/atari/ikbd_clock.h"

static time_t   fake_wall;
static uint64_t fake_us;
static time_t   wall(void) { return fake_wall; }
static uint64_t us(void)   { return fake_us; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static void reset(void)
{
    ikbd_clock_test_hooks(wall, us);
    fake_wall = 1797321600;          /* 2026-12-15 08:00:00 UTC */
    fake_us = 1000000;
}

/* feed a real IKBD packet byte by byte, 1.28 ms apart, return what the guest saw */
static void rx(const uint8_t *in, int n, uint8_t *out)
{
    for (int i = 0; i < n; i++) {
        fake_us += 1280;
        out[i] = ikbd_clock_rx(in[i], 1);
    }
}

static const uint8_t junk[7] = { 0xFC, 0x00, 0x01, 0x01, 0x00, 0x00, 0x07 };
static const uint8_t want_0800[7] = { 0xFC, 0x26, 0x12, 0x15, 0x08, 0x00, 0x00 };

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    uint8_t o[16];

    /* 1: $1C then the real reply -> Pi time */
    reset();
    ikbd_clock_tx(0x1C);
    rx(junk, 7, o);
    CHECK(!memcmp(o, want_0800, 7), "reply not rewritten: %02X %02X %02X %02X %02X %02X",
          o[1], o[2], o[3], o[4], o[5], o[6]);

    /* 2: a $FC nobody asked for passes untouched */
    reset();
    rx(junk, 7, o);
    CHECK(!memcmp(o, junk, 7), "unsolicited $FC was rewritten");

    /* 3: $FC as a mouse delta is data, not a header */
    reset();
    ikbd_clock_tx(0x1C);
    { const uint8_t m[3] = { 0xF8, 0xFC, 0x01 }; rx(m, 3, o);
      CHECK(o[1] == 0xFC && o[2] == 0x01, "mouse packet touched"); }
    rx(junk, 7, o);
    CHECK(!memcmp(o, want_0800, 7), "reply after mouse packet not rewritten");

    /* 4: a re-read (RDRF clear) repeats the rewritten byte */
    reset();
    ikbd_clock_tx(0x1C);
    rx(junk, 4, o);
    CHECK(ikbd_clock_rx(junk[3], 0) == want_0800[3], "re-read mid packet");
    rx(junk + 4, 3, o);
    CHECK(ikbd_clock_rx(junk[6], 0) == want_0800[6], "re-read of last byte");
    CHECK(!memcmp(o, want_0800 + 4, 3), "tail after re-read");

    /* 5: guest sets the time -> kept as an offset, and it ticks */
    reset();
    { const uint8_t s[7] = { 0x1B, 0x99, 0x01, 0x02, 0x03, 0x04, 0x05 };
      for (int i = 0; i < 7; i++) ikbd_clock_tx(s[i]); }
    fake_wall += 10;
    ikbd_clock_tx(0x1C);
    rx(junk, 7, o);
    { const uint8_t w[7] = { 0xFC, 0x99, 0x01, 0x02, 0x03, 0x04, 0x15 };
      CHECK(!memcmp(o, w, 7), "guest set: %02X %02X %02X %02X %02X %02X",
            o[1], o[2], o[3], o[4], o[5], o[6]); }

    /* 6: non-BCD fields leave those fields alone (only the hour set) */
    reset();
    { const uint8_t s[7] = { 0x1B, 0xFF, 0xFF, 0xFF, 0x10, 0xFF, 0xFF };
      for (int i = 0; i < 7; i++) ikbd_clock_tx(s[i]); }
    ikbd_clock_tx(0x1C);
    rx(junk, 7, o);
    { const uint8_t w[7] = { 0xFC, 0x26, 0x12, 0x15, 0x10, 0x00, 0x00 };
      CHECK(!memcmp(o, w, 7), "don't-care fields: %02X %02X %02X %02X %02X %02X",
            o[1], o[2], o[3], o[4], o[5], o[6]); }

    /* 7: the reply must come soon after the request */
    reset();
    ikbd_clock_tx(0x1C);
    fake_us += 2000000;
    rx(junk, 7, o);
    CHECK(!memcmp(o, junk, 7), "stale request still rewrote");

    /* 8: $1C inside a $20 memory load is data */
    reset();
    { const uint8_t s[6] = { 0x20, 0x00, 0x80, 0x02, 0x1C, 0x1C };
      for (int i = 0; i < 6; i++) ikbd_clock_tx(s[i]); }
    rx(junk, 7, o);
    CHECK(!memcmp(o, junk, 7), "memload byte armed the clock");

    /* 9: a lost byte (long gap) re-syncs the framing */
    reset();
    { const uint8_t m[2] = { 0xF8, 0x05 }; rx(m, 2, o); }   /* one dy short */
    fake_us += 10000;
    ikbd_clock_tx(0x1C);
    rx(junk, 7, o);
    CHECK(!memcmp(o, want_0800, 7), "no resync after gap");

    /* 10: whole packet for the injected (no real IKBD) answer */
    reset();
    ikbd_clock_packet(o);
    CHECK(!memcmp(o, want_0800, 7), "packet");

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
