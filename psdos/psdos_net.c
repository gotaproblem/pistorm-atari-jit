/*
 * psdos_net.c - the DOS PC's network card on the Pi's network (libslirp)
 *
 * DOSBox Pure fits an NE2000 when it boots an installed OS (Windows 9x),
 * but sends its frames only through the libretro netpacket interface -
 * RetroArch's netplay, to another DOSBox Pure. psdos is that other end:
 * it starts a one-player "session" and hands the card's ethernet frames
 * to libslirp, the user-mode NAT QEMU uses. No root, no TAP, nothing on
 * the Pi's own network setup changes.
 *
 * The addresses follow DOSBox Pure, which answers the card's DHCP itself
 * (dbp_network.cpp): the PC gets 192.168.0.(client id + 1)/255.255.0.0,
 * router and DNS 192.168.254.254. So slirp's network is 192.168.0.0/16,
 * its DNS forwarder is 192.168.254.254 (and, being the address slirp
 * answers ARP for, the router: everything else is NATed out), slirp's own
 * DHCP is off, and the Pi itself is 192.168.254.253 - a connection there
 * goes to the Pi's 127.0.0.1 (Samba: \\192.168.254.253\share).
 *
 * Everything runs on psdos's main thread: net_tick() after each
 * retro_run lets the core flush its frames (netpacket poll) and polls
 * slirp's sockets without waiting.
 *
 * PSDOS_NET=0 in the environment leaves the card unplugged.
 */
#include "psdos_net.h"

#ifdef PSDOS_NET
#include <slirp/libslirp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>

enum { PKT_NE2K = 1 };                  /* DBP_Net packet types: IPX 0, NE2K 1, MODEM 2 */
enum { MY_ID = 1, SERVER_ID = 0 };      /* our client id (the PC's), the "host" we send as */

static struct retro_netpacket_callback g_cb;
static int g_have_cb, g_started, g_off = -1;
static Slirp *g_slirp;

static struct pollfd *g_pfd;
static int g_npfd, g_cappfd;

typedef struct { SlirpTimerId id; void *cb_opaque; int64_t expire_ms; int used; } ntimer;
static ntimer g_timers[8];

static int64_t clock_ns(void *o)
{
  (void)o;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* slirp -> the PC: a frame for the card, prefixed with its packet type */
static ssize_t send_packet(const void *buf, size_t len, void *o)
{
  (void)o;
  if (!g_started || len > 1514)
    return (ssize_t)len;
  uint8_t pkt[1 + 1514];
  pkt[0] = PKT_NE2K;
  memcpy(pkt + 1, buf, len);
  size_t n = len;
  if (n < 60) {                         /* a real NIC pads to the 60-byte minimum */
    memset(pkt + 1 + n, 0, 60 - n);
    n = 60;
  }
  g_cb.receive(pkt, n + 1, SERVER_ID);
  return (ssize_t)len;
}

static void guest_error(const char *msg, void *o)
{
  (void)o;
  fprintf(stderr, "[psdos] network: %s\n", msg);
}

static void *timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *o)
{
  (void)o;
  for (unsigned i = 0; i < sizeof g_timers / sizeof g_timers[0]; i++)
    if (!g_timers[i].used) {
      g_timers[i] = (ntimer){ id, cb_opaque, -1, 1 };
      return &g_timers[i];
    }
  return NULL;
}

static void timer_free(void *t, void *o) { (void)o; if (t) ((ntimer *)t)->used = 0; }
static void timer_mod(void *t, int64_t expire_ms, void *o) { (void)o; if (t) ((ntimer *)t)->expire_ms = expire_ms; }
static void no_fd(int fd, void *o) { (void)fd; (void)o; }
static void notify(void *o) { (void)o; }

static const SlirpCb g_slirp_cb = {
  .send_packet = send_packet,
  .guest_error = guest_error,
  .clock_get_ns = clock_ns,
  .timer_free = timer_free,
  .timer_mod = timer_mod,
  .register_poll_fd = no_fd,
  .unregister_poll_fd = no_fd,
  .notify = notify,
  .timer_new_opaque = timer_new_opaque,
};

static int add_poll(int fd, int events, void *o)
{
  (void)o;
  if (g_npfd == g_cappfd) {
    int cap = g_cappfd ? g_cappfd * 2 : 32;
    struct pollfd *p = realloc(g_pfd, (size_t)cap * sizeof *p);
    if (!p)
      return -1;
    g_pfd = p;
    g_cappfd = cap;
  }
  short ev = 0;
  if (events & SLIRP_POLL_IN)  ev |= POLLIN;
  if (events & SLIRP_POLL_OUT) ev |= POLLOUT;
  if (events & SLIRP_POLL_PRI) ev |= POLLPRI;
  g_pfd[g_npfd] = (struct pollfd){ fd, ev, 0 };
  return g_npfd++;
}

static int get_revents(int idx, void *o)
{
  (void)o;
  if (idx < 0 || idx >= g_npfd)
    return 0;
  short r = g_pfd[idx].revents;
  int ev = 0;
  if (r & POLLIN)  ev |= SLIRP_POLL_IN;
  if (r & POLLOUT) ev |= SLIRP_POLL_OUT;
  if (r & POLLPRI) ev |= SLIRP_POLL_PRI;
  if (r & POLLERR) ev |= SLIRP_POLL_ERR;
  if (r & POLLHUP) ev |= SLIRP_POLL_HUP;
  return ev;
}

/* sockets and timers, without waiting */
static void slirp_service(void)
{
  if (!g_slirp)
    return;
  uint32_t timeout = 0;
  g_npfd = 0;
  slirp_pollfds_fill(g_slirp, &timeout, add_poll, NULL);
  int r = g_npfd ? poll(g_pfd, (nfds_t)g_npfd, 0) : 0;
  slirp_pollfds_poll(g_slirp, r < 0, get_revents, NULL);
  const int64_t now = clock_ns(NULL) / 1000000;
  for (unsigned i = 0; i < sizeof g_timers / sizeof g_timers[0]; i++)
    if (g_timers[i].used && g_timers[i].expire_ms >= 0 && now >= g_timers[i].expire_ms) {
      g_timers[i].expire_ms = -1;
      slirp_handle_timer(g_slirp, g_timers[i].id, g_timers[i].cb_opaque);
    }
}

/* the PC -> slirp: what the card sent, by packet type */
static void RETRO_CALLCONV net_send(int flags, const void *buf, size_t len, uint16_t client_id)
{
  (void)flags; (void)client_id;
  const uint8_t *p = buf;
  if (g_slirp && len > 1 && p[0] == PKT_NE2K)
    slirp_input(g_slirp, p + 1, (int)(len - 1));
}

static void RETRO_CALLCONV net_poll_receive(void) { slirp_service(); }

static struct in_addr ip4(const char *s)
{
  struct in_addr a;
  inet_pton(AF_INET, s, &a);
  return a;
}

static int net_off(void)
{
  if (g_off < 0) {
    const char *e = getenv("PSDOS_NET");
    g_off = e && *e == '0';
  }
  return g_off;
}

void net_set_interface(const struct retro_netpacket_callback *cb)
{
  if (cb) {
    g_cb = *cb;
    g_have_cb = g_cb.start && g_cb.receive;
  } else
    g_have_cb = 0;
}

void net_start(void)
{
  if (g_started || !g_have_cb || net_off())
    return;
  if (!g_slirp) {
    SlirpConfig c;
    memset(&c, 0, sizeof c);
    c.version = 4;
    c.restricted = 0;
    c.in_enabled = true;
    c.vnetwork = ip4("192.168.0.0");
    c.vnetmask = ip4("255.255.0.0");
    c.vhost = ip4("192.168.254.253");
    c.vnameserver = ip4("192.168.254.254");
    c.vdhcp_start = ip4("192.168.200.1");
    c.vhostname = "psdos";
    c.disable_dhcp = true;              /* DOSBox Pure answers the PC's DHCP itself */
    g_slirp = slirp_new(&c, &g_slirp_cb, NULL);
    if (!g_slirp) {
      fprintf(stderr, "[psdos] network: libslirp would not start - the card stays unplugged\n");
      return;
    }
  }
  g_started = 1;
  g_cb.start(MY_ID, net_send, net_poll_receive);
  fprintf(stderr, "[psdos] network: NE2000 on the Pi's network (NAT): "
          "router/DNS 192.168.254.254, the Pi 192.168.254.253\n");
}

void net_stop(void)
{
  if (!g_started)
    return;
  g_started = 0;
  if (g_cb.stop)
    g_cb.stop();
}

void net_tick(void)
{
  if (!g_started)
    return;
  if (g_cb.poll)
    g_cb.poll();                        /* the core flushes its frames into net_send */
  slirp_service();
}

#else /* built without libslirp: no network card traffic */

void net_set_interface(const struct retro_netpacket_callback *cb) { (void)cb; }
void net_start(void) {}
void net_stop(void) {}
void net_tick(void) {}

#endif
