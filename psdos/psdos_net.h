/* psdos_net.h - the DOS PC's NE2000 on the Pi's network (psdos_net.c) */
#ifndef PSDOS_NET_H
#define PSDOS_NET_H

#include "libretro.h"

/* RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE: the core's callbacks */
void net_set_interface(const struct retro_netpacket_callback *cb);
/* after a game loads: plug the card in (start a one-player session) */
void net_start(void);
/* before the game unloads */
void net_stop(void);
/* after each retro_run: the core's outgoing frames, then slirp's sockets */
void net_tick(void);

#endif
