/*
 * astos_net.h - SMB network shares for ASTOS's file manager.
 *
 * Each share is a [psctrl] line
 *     smb <name> //server/share [user=<user>] [opts=<extra mount options>]
 * with its password, if it has a user, in /etc/astos/smb-<name>.cred
 * (root only, 0600) - never in psctrl.cfg. ASTOS mounts it at
 * /mnt/astos/<name> with `mount -t cifs` (cifs-utils), owned by the owner
 * of psctrl.cfg, so a build can use it as a hostfs drive too:
 *     hostfs N /mnt/astos/<name>
 *
 * Mounting runs in a thread, so a slow or dead server never holds up the
 * screen: a share is "connecting" until mount answers or 15 s pass. Mounts
 * stay up when ASTOS exits (builds may be using them); `soft` and a short
 * echo interval make a server that goes away fail calls rather than hang.
 */
#ifndef ASTOS_NET_H
#define ASTOS_NET_H

enum { NET_OFF, NET_CONNECTING, NET_UP, NET_FAILED };

struct net_share {
    char name[24];
    char unc[160];              /* //server/share                        */
    char user[64];
    char opts[96];
    char mnt[64];               /* /mnt/astos/<name>                     */
};

int  net_load(const char *cfg_path);         /* the shares; their count  */
int  net_count(void);
const struct net_share *net_get(int i);
int  net_state(int i);                       /* NET_*, from /proc/mounts */
const char *net_error(int i);                /* why it last failed       */

void net_mount(int i);                       /* in the background        */
void net_mount_all(void);
int  net_changed(void);                      /* 1 once after a mount ends */

/* add a share (writes psctrl.cfg and the password file) and mount it;
 * 0, or -1 and why */
int  net_add(const char *cfg_path, const char *name, const char *unc, const char *user,
             const char *pass, char *why, int why_len);
/* unmount it and take it out of psctrl.cfg */
int  net_remove(const char *cfg_path, int i, char *why, int why_len);

#endif
