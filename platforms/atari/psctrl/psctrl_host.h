// SPDX-License-Identifier: MIT
/* psctrl_host.c - the Raspberry Pi figures behind PSCTRL's PS_HOST_* and
 * PS_PI_* indices (psctrl.h says what each one holds) */
#ifndef PSCTRL_HOST_H
#define PSCTRL_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* written by one sampling thread, read by the CPU thread: aligned 32-bit
 * fields cannot tear on AArch64 */
struct psctrl_host {
  volatile uint32_t soc_temp_mc;
  volatile uint32_t arm_freq_khz;
  volatile uint32_t loadavg_x100;
  volatile uint32_t uptime_s;
  volatile uint32_t throttled;
  volatile uint32_t pi_model;     /* static after the first sample */
  volatile uint32_t pi_ram_mb;    /* static after the first sample */
  volatile uint32_t net;
  volatile uint32_t ipv4;
};

/* board, clock, temperature, load, uptime, throttle state; one caller thread */
void psctrl_host_sample(struct psctrl_host *h);
/* the network word and address: dearer, so callers do it less often */
void psctrl_host_sample_net(struct psctrl_host *h);
/* one of the indices above, 0xFFFFFFFF for any other */
uint32_t psctrl_host_getint(const struct psctrl_host *h, uint32_t index);

#ifdef __cplusplus
}
#endif

#endif /* PSCTRL_HOST_H */
