// SPDX-License-Identifier: MIT
//
// PSCTRL: the Raspberry Pi's own figures - board, clock, temperature, load,
// throttle history, network. Read by the emulator's sampler (psctrl.cpp) and
// by stboxmetal (stbox_metal.c), so both give the guest the same answers.

#include "platforms/atari/psctrl/psctrl_host.h"
#include "platforms/atari/psctrl/psctrl.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Read a small sysfs file holding a hex value (e.g. get_throttled).
 * Returns 0 and leaves *out untouched on any failure. */
static int read_file_hex(const char *path, unsigned long *out)
{
  FILE *f = fopen(path, "r");
  char buf[64];

  if (!f)
    return 0;

  if (!fgets(buf, sizeof(buf), f)) {
    fclose(f);
    return 0;
  }
  fclose(f);

  char *end = NULL;
  unsigned long v = strtoul(buf, &end, 16);

  if (end == buf)
    return 0;

  *out = v;
  return 1;
}

/* Read the firmware throttle state directly over the VideoCore mailbox
 * (property tag GET_THROTTLED), exactly as vcgencmd does. This is kernel-
 * version-proof - the sysfs get_throttled node moves/vanishes between
 * kernel releases (field finding on 6.18: the sampler silently read
 * nothing and the guest saw a permanently clean history while vcgencmd
 * showed 0xe0000). The request value is a clear-mask for the sticky
 * bits: we pass 0, so reading NEVER erases the since-boot history. */
static int vcio_fd = -2;            /* -2 = not tried, -1 = unavailable */

static int vcio_open(void)
{
  if (vcio_fd == -2) {
    vcio_fd = open("/dev/vcio", O_RDONLY | O_CLOEXEC);
    if (vcio_fd < 0)
      fprintf(stderr, "[PSCTRL] /dev/vcio unavailable - throttle state and "
                      "measured ARM clock fall back to sysfs (if present)\n");
  }
  return vcio_fd;
}

static int read_throttled_mailbox(uint32_t *out)
{
  uint32_t msg[8];

  if (vcio_open() < 0)
    return 0;

  msg[0] = 8 * sizeof(uint32_t);    /* total buffer size */
  msg[1] = 0;                       /* this is a request */
  msg[2] = 0x00030046;              /* GET_THROTTLED */
  msg[3] = 4;                       /* value buffer size */
  msg[4] = 4;                       /* request: 4 bytes follow */
  msg[5] = 0;                       /* sticky clear-mask: clear NOTHING */
  msg[6] = 0;                       /* end tag */
  msg[7] = 0;

  if (ioctl(vcio_fd, _IOWR(100, 0, char *), msg) < 0)
    return 0;
  if (msg[1] != 0x80000000u)        /* firmware says: request failed */
    return 0;

  *out = msg[5];
  return 1;
}

/* The ACTUAL ARM clock, measured by the firmware (what vcgencmd
 * measure_clock arm shows). The kernel's cpufreq sysfs reports the
 * REQUESTED clock, which with force_turbo=1 is pinned at 1500 MHz no
 * matter what the firmware's thermal scaling is really doing - the
 * guest's tooltip showed a rock-steady 1500 while the real clock sat
 * at 1238. Only the firmware knows the truth. */
static int read_arm_clock_mailbox(uint32_t *out_khz)
{
  uint32_t msg[9];

  if (vcio_open() < 0)
    return 0;

  msg[0] = 9 * sizeof(uint32_t);    /* total buffer size */
  msg[1] = 0;                       /* this is a request */
  msg[2] = 0x00030047;              /* GET_CLOCK_RATE_MEASURED */
  msg[3] = 8;                       /* value buffer size */
  msg[4] = 8;                       /* request: 8 bytes follow */
  msg[5] = 3;                       /* clock id: ARM */
  msg[6] = 0;                       /* response: rate lands here (Hz) */
  msg[7] = 0;                       /* end tag */
  msg[8] = 0;

  if (ioctl(vcio_fd, _IOWR(100, 0, char *), msg) < 0)
    return 0;
  if (msg[1] != 0x80000000u || msg[6] == 0)
    return 0;

  *out_khz = msg[6] / 1000u;
  return 1;
}

static int read_file_number(const char *path, double *out)
{
  FILE *f = fopen(path, "r");
  char buf[64];

  if (!f)
    return 0;

  if (!fgets(buf, sizeof(buf), f)) {
    fclose(f);
    return 0;
  }
  fclose(f);

  char *end = NULL;
  double v = strtod(buf, &end);

  if (end == buf)
    return 0;

  *out = v;
  return 1;
}

/* The network word for the taskbar: the first interface that is up and
 * has an IPv4 address (loopback excluded), and whether it is wireless -
 * /sys/class/net/<if>/wireless exists - with the link quality from
 * /proc/net/wireless (0-70 on a Pi's brcmfmac, scaled to 0-100). */
void psctrl_host_sample_net(struct psctrl_host *h)
{
  uint32_t word = 0, ip = 0;
  struct ifaddrs *ifa0 = NULL;

  if (getifaddrs(&ifa0) == 0) {
    for (struct ifaddrs *ifa = ifa0; ifa; ifa = ifa->ifa_next) {
      if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
        continue;
      if (!(ifa->ifa_flags & IFF_UP) || !(ifa->ifa_flags & IFF_RUNNING) ||
          (ifa->ifa_flags & IFF_LOOPBACK))
        continue;
      struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
      ip = ntohl(sin->sin_addr.s_addr);
      word = 1;

      char path[128];
      snprintf(path, sizeof path, "/sys/class/net/%s/wireless", ifa->ifa_name);
      if (access(path, F_OK) == 0) {
        word |= 2;
        FILE *f = fopen("/proc/net/wireless", "r");
        if (f) {
          char line[256];
          while (fgets(line, sizeof line, f)) {
            char *p = line;
            while (*p == ' ')
              p++;
            size_t n = strlen(ifa->ifa_name);
            if (strncmp(p, ifa->ifa_name, n) == 0 && p[n] == ':') {
              double status, link = 0;
              if (sscanf(p + n + 1, "%lf %lf", &status, &link) == 2) {
                long q = (long)(link * 100.0 / 70.0 + 0.5);
                if (q < 0) q = 0;
                if (q > 100) q = 100;
                word |= (uint32_t)q << 8;
              }
              break;
            }
          }
          fclose(f);
        }
      }
      break;                        /* the first usable interface wins */
    }
    freeifaddrs(ifa0);
  }
  h->net = word;
  h->ipv4 = ip;
}

void psctrl_host_sample(struct psctrl_host *h)
{
  double v;

  /* Board identity: parse the new-style revision word once. Type in
   * bits 4-11, RAM size code in bits 20-22 (256 MB << code); bit 23
   * distinguishes new-style codes - old boards report 0/0. */
  if (h->pi_model == 0) {
    static int tried = 0;

    if (!tried) {
      FILE *f = fopen("/proc/cpuinfo", "r");

      tried = 1;
      if (f) {
        char line[256];

        while (fgets(line, sizeof line, f)) {
          unsigned long rev;

          if (sscanf(line, "Revision : %lx", &rev) == 1 ||
              sscanf(line, "Revision\t: %lx", &rev) == 1) {
            if (rev & 0x800000ul) {         /* new-style code */
              h->pi_model = (uint32_t)((rev >> 4) & 0xFF);
              h->pi_ram_mb = 256u << ((rev >> 20) & 0x7);
            }
            break;
          }
        }
        fclose(f);
      }
    }
  }

  /* host sensors; on failure the previous value is retained */
  if (read_file_number("/sys/class/thermal/thermal_zone0/temp", &v))
    h->soc_temp_mc = (uint32_t)v;

  {
    /* Prefer the firmware's MEASURED clock (thermal scaling shows up
     * there); cpufreq sysfs is the fallback, but with force_turbo=1 it
     * reports a pinned 1500 MHz regardless of reality. */
    uint32_t khz;

    if (read_arm_clock_mailbox(&khz))
      h->arm_freq_khz = khz;
    else if (read_file_number(
               "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &v))
      h->arm_freq_khz = (uint32_t)v;
  }

  if (read_file_number("/proc/loadavg", &v))
    h->loadavg_x100 = (uint32_t)(v * 100.0);

  if (read_file_number("/proc/uptime", &v))
    h->uptime_s = (uint32_t)v;

  {
    /* Primary source: the VideoCore mailbox with a zero clear-mask -
     * kernel-proof and history-preserving. Fallback: the sysfs node
     * (path varies by kernel; on some it does not exist at all).
     * Either way, keep our own latch of every event ever observed, so
     * the guest's since-boot history survives anything that clears the
     * firmware's sticky bits behind our back. */
    static uint32_t thr_seen = 0;
    uint32_t t;
    unsigned long thr;
    int got = read_throttled_mailbox(&t);

    if (!got && read_file_hex(
            "/sys/devices/platform/soc/soc:firmware/get_throttled", &thr)) {
      t = (uint32_t)thr;
      got = 1;
    }

    if (got) {
      thr_seen |= (t & 0xFu) << 16;    /* active now -> seen since boot */
      thr_seen |= t & 0xF0000u;        /* firmware-reported sticky bits */
      h->throttled = (t & 0xFFFFu) | thr_seen;
    }
  }
}

uint32_t psctrl_host_getint(const struct psctrl_host *h, uint32_t index)
{
  switch (index) {
    case PS_HOST_SOC_TEMP_MC:  return h->soc_temp_mc;
    case PS_HOST_ARM_FREQ_KHZ: return h->arm_freq_khz;
    case PS_HOST_LOADAVG_X100: return h->loadavg_x100;
    case PS_HOST_UPTIME_S:     return h->uptime_s;
    case PS_HOST_THROTTLED:    return h->throttled;
    case PS_PI_MODEL:          return h->pi_model;
    case PS_PI_RAM_MB:         return h->pi_ram_mb;
    case PS_HOST_NET:          return h->net;
    case PS_HOST_IPV4:         return h->ipv4;
  }
  return (uint32_t)-1;
}
