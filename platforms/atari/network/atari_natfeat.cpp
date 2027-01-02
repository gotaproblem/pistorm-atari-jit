// SPDX-License-Identifier: MIT

#include "sysconfig.h"
#include "sysdeps.h"

#include "platforms/atari/network/atari_natfeat.h"
#include "platforms/atari/network/pistorm_net.h"
#include "platforms/atari/network/hostdos.h"
#include "platforms/atari/padlive.h"
#include "platforms/atari/psctrl/psctrl.h"
#include "platforms/atari/psctrl/psctrl_settings.h"
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "platforms/atari/psimg/psimg.h"
#include "platforms/atari/pdf/pspdf.h"
#include "platforms/atari/web/psweb_proto.h"
#include "platforms/atari/web/psweb_client.h"
#include "platforms/atari/ps3d/ps3d_client.h"
#include "platforms/atari/dos/psdos_proto.h"
#include "platforms/atari/dos/psdos_client.h"
#include "platforms/atari/psvidel/psvidel.h"
#include "platforms/atari/falcon/falcon.h"
#include "platforms/atari/falcon/falcon_tos.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#define NF_ID_OPCODE   0x7300u
#define NF_CALL_OPCODE 0x7301u

#define NF_ID_SHIFT 20
#define NF_ID(index) (((index) + 1u) << NF_ID_SHIFT)
#define NF_INDEX(id) (((id) >> NF_ID_SHIFT) - 1u)
#define NF_SUBID(id) ((id) & ((1u << NF_ID_SHIFT) - 1u))

#define NF_VERSION_VALUE 0x00010000u
#define NFETH_NFAPI_VERSION 0x00000005u
#define NFETH_DEFAULT_INTERRUPT_LEVEL 4u
#define HOSTFS_NFAPI_VERSION 0x00000004u
#define FVDIDRV_NFAPI_VERSION 0x14000960u
#define HOSTFS_MINT_DEV_BASE 50u
#define HOSTFS_COOKIE_SIZE 12u
/* Path nodes are never freed (see hostfs_alloc_path_node), so their number is
 * the number of DISTINCT paths the guest has touched this run - and listing a
 * folder touches every name in it. A fixed table of 1024, then 8192, ran out:
 * after that every new path on any hostfs drive failed with EINVFN (TOS ERROR
 * #32) until a restart. games-share alone holds 9511 entries, and one PSGAMES
 * scan of it filled 8192. The table now grows: each node is allocated on its
 * own with its path at its own length (~100 bytes typical, not 528), and two
 * hash maps find a node by cookie and by path, so a lookup no longer walks
 * the table. This is a runaway guard only - with dedup on it is the number
 * of distinct host paths, which no real share comes near. */
#define HOSTFS_MAX_NODES (1u << 20)
#define HOSTFS_MAX_DIRS 64u
#define HOSTFS_MAX_FILES 64u
#define HOSTFS_HOST_PATH_MAX 512u
#define HOSTFS_PATHCONF_MAX 9
#define FVDI_MAX_ACCEL_PIXELS (4096 * 4096)
#define FVDI_MAX_ACCEL_SPAN 8192
/* Vertex / move-index / crossing cap for FILL_POLYGON. Was an inline 4096
 * with malloc'd scratch; now also sizes the static scratch arrays. */
#define FVDI_POLY_MAX 4096
#define NF_ST_RAM_SIZE 0x00400000u
extern "C" uint32_t pistorm_stram_top(void);   /* pistorm_natmem.cpp: 4MB, or 14MB Falcon */
#define NF_TT_RAM_BASE 0x01000000u
#define TOS_E_OK ((uae_u32)0)
#define TOS_EROFS ((uae_u32)-13)
#define TOS_EINVAL ((uae_u32)-25)
#define TOS_ENOENT ((uae_u32)-33)
#define TOS_ENHNDL ((uae_u32)-35)
#define TOS_EACCDN ((uae_u32)-36)
#define TOS_EIHNDL ((uae_u32)-37)
#define TOS_EDRIVE ((uae_u32)-46)
#define TOS_ENMFIL ((uae_u32)-49)
#define TOS_ERANGE ((uae_u32)-64)
#define TOS_EIO ((uae_u32)-90)
#define TOS_ENOSYS ((uae_u32)-32)
#define TOS_EFILNF ((uae_u32)-33)
#define TOS_EPTHNF ((uae_u32)-34)
#define TOS_EISDIR ((uae_u32)-24)
#define TOS_ENSAME ((uae_u32)-48)
#define TOS_EEXIST ((uae_u32)-85)
#define TOS_ENOSPC ((uae_u32)-91)
#define TOS_ENSMEM ((uae_u32)-39)

#define MINT_FIONREAD ((uae_u16)(('F' << 8) | 1))
#define MINT_FIONWRITE ((uae_u16)(('F' << 8) | 2))
#define MINT_FIOEXCEPT ((uae_u16)(('F' << 8) | 5))
#define MINT_FSTAT64 ((uae_u16)(('F' << 8) | 6))
#define MINT_FTRUNCATE ((uae_u16)(('F' << 8) | 4))
#define MINT_MX_KER_XFSNAME ((uae_u16)(('m' << 8) | 5))

#define MINT_O_WRONLY 0x0001u
#define MINT_O_RDWR 0x0002u
#define MINT_O_EXEC 0x0003u
#define MINT_O_ACCMODE 0x0003u
#define MINT_O_APPEND 0x0008u
#define MINT_O_CREAT 0x0200u
#define MINT_O_TRUNC 0x0400u
#define MINT_O_EXCL 0x0800u

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

enum nf_feature_index {
  NF_FEATURE_NAME = 0,
  NF_FEATURE_VERSION,
  NF_FEATURE_STDERR,
  NF_FEATURE_ETHERNET,
  NF_FEATURE_HOSTFS,
  NF_FEATURE_FVDI,
  NF_FEATURE_MP3,
  NF_FEATURE_VIDEO,
  NF_FEATURE_PSCTRL,
  NF_FEATURE_PSIMG,
  NF_FEATURE_STBOX,
  NF_FEATURE_PSPDF,
  NF_FEATURE_PSWEB,
  NF_FEATURE_FVDICON,
  NF_FEATURE_PSVIDEL,
  NF_FEATURE_PSDOS,
  NF_FEATURE_HOSTDOS,
  NF_FEATURE_PS3D,
  NF_FEATURE_PSPAD,
  NF_FEATURE_COUNT
};

/* STBOX subids: the sandboxed Musashi ST (platforms/atari/stbox/).
 * All handlers below are NatFeat-invariant safe: plain function calls into
 * stbox_host.c setters / lock-free input pushes, no 68k control flow. The
 * heavyweight ones (START does file I/O + DRM setup, STOP joins a thread)
 * stall the guest for their duration, same trade VIDPLAY.PLAY accepted. */
enum nf_stbox_ops {
  NF_STBOX_START = 0,  /* p0 = ptr TOS path (GEMDOS or /host), p1 = ram_kb,
                          p2 = flags (bit0 = STE, bit1 = bit0 is explicit;
                          bit1 clear = cfg stbox_machine) -> 0 ok         */
  NF_STBOX_STOP,       /* park the box, release the plane                  */
  NF_STBOX_RESET,      /* guest cold reset                                 */
  NF_STBOX_STATUS,     /* -> 1 running, 0 stopped                          */
  NF_STBOX_RECT,       /* p0..p3 = x y w h, display pixels                 */
  NF_STBOX_CLIP,       /* p0..p3 = x y w h visible part (w<0 = no clip)    */
  NF_STBOX_FOCUS,      /* p0 = 1 window topped / 0 lost focus              */
  NF_STBOX_STATS,      /* p0 = ptr to 4 longwords: cps, frames, overruns,
                          running                                          */
  NF_STBOX_KEY,        /* p0 = ST scancode, p1 = 1 down / 0 up             */
  NF_STBOX_MOUSE,      /* p0 = dx (s32), p1 = dy (s32), p2 = buttons       */
  NF_STBOX_JOY,        /* p0 = joy 0/1, p1 = ST joystick state byte        */
  NF_STBOX_DISKA,      /* p0 = ptr to .ST/.MSA path (GEMDOS or /host);
                          insert as drive A. Follow with RESET to boot it. */
  NF_STBOX_DMABUF,     /* p0 = guest ST-RAM phys addr (Mxalloc'd by the
                          front-end), p1 = length. Donated DMA buffer for
                          the real-FDC bridge; 0,0 withdraws it.          */
  NF_STBOX_REALFDC     /* p0 = 1: drive A is the REAL WD1772/Gotek,
                          0: back to image mode. Needs a DMABUF first.   */
};

/* MP3PLAY subids (NF_SUBID of the id) */
enum nf_mp3_ops {
  NF_MP3_PLAY = 0,   /* param0 = ptr to GEMDOS path string (e.g. "U:\\dir\\x.mp3") */
  NF_MP3_STOP,       /* stop playback / unload */
  NF_MP3_STATUS,     /* -> 1 if playing/buffered, else 0 */
  NF_MP3_PAUSE,      /* param0: 1 = pause, 0 = resume */
  NF_MP3_SEEK,       /* param0: signed seconds relative to current position */
  NF_MP3_POS,        /* -> current position in seconds (-1 if n/a) */
  NF_MP3_LEN,        /* -> track length in seconds (0 if unknown) */
  NF_MP3_META,       /* param0: 0=title 1=artist 2=album; param1: buf; param2: len */
  NF_MP3_INFO,       /* param0: 0=bitrate kbps 1=channels 2=layer 3=VBR -> value,
                        -1 if the track did not say. No sample rate: the
                        front-end does not show one.                          */
  NF_MP3_ART,        /* param0 = guest buffer, param1 = its size, param2 = edge.
                        Decodes the ID3 cover host-side and writes an
                        edge x edge image in the fVDI 32bpp format (00 RR GG BB),
                        letterboxed. -> bytes written, 0 = no cover, -1 error.
                        Put the buffer in TT-RAM: a write below 4 MB goes
                        through the JIT's self-modifying-code check.          */
  NF_MP3_VOLUME,     /* param0: -1 queries, else 0..200 percent -> the volume  */
  NF_MP3_FILELEN     /* param0 = GEMDOS path -> that file's length in seconds,
                        -2 = not known yet, ask again next tick; 0 = could not
                        be determined; -1 = error. NEVER stalls the guest: the
                        reading happens on a host thread. Does not touch the
                        track that is playing.                                */
};

/* VIDPLAY subids. 0..7 are deliberately identical to MP3PLAY so a front-end
 * can drive either feature through the same code path. */
enum nf_vid_ops {
  NF_VID_PLAY = 0,   /* param0 = ptr to GEMDOS path string ("S:\\FILM\\X.MP4") */
  NF_VID_STOP,       /* stop playback, hide the overlay, free everything       */
  NF_VID_STATUS,     /* -> 1 while playing/paused, 0 when stopped or finished  */
  NF_VID_PAUSE,      /* param0: 1 = pause, 0 = resume                          */
  NF_VID_SEEK,       /* param0: signed seconds relative to current position    */
  NF_VID_POS,        /* -> current position in seconds (-1 if n/a)             */
  NF_VID_LEN,        /* -> duration in seconds (0 if unknown)                  */
  NF_VID_META,       /* param0: 0=title 1=author 2=codecs; param1: buf; p2: len*/
  NF_VID_RECT,       /* param0..3 = x,y,w,h in display pixels; all 0 = auto    */
  NF_VID_VOLUME,     /* param0: 0..200 percent                                 */
  NF_VID_INFO,       /* param0: 0=w 1=h 2=fps*100 3=audio 4=hwdec 5=volume     */
  NF_VID_CLIP        /* param0..3 = visible part of the rect, display pixels   */
};

enum nfeth_ops {
  NFETH_GET_VERSION = 0,
  NFETH_XIF_INTLEVEL,
  NFETH_XIF_IRQ,
  NFETH_XIF_START,
  NFETH_XIF_STOP,
  NFETH_XIF_READLENGTH,
  NFETH_XIF_READBLOCK,
  NFETH_XIF_WRITEBLOCK,
  NFETH_XIF_GET_MAC,
  NFETH_XIF_GET_IPHOST,
  NFETH_XIF_GET_IPATARI,
  NFETH_XIF_GET_NETMASK
};

enum hostfs_ops {
  HOSTFS_GET_VERSION = 0,
  HOSTFS_GET_DRIVE_BITS,
  HOSTFS_XFS_INIT,
  HOSTFS_XFS_ROOT,
  HOSTFS_XFS_LOOKUP,
  HOSTFS_XFS_CREATE,
  HOSTFS_XFS_GETDEV,
  HOSTFS_XFS_GETXATTR,
  HOSTFS_XFS_CHATTR,
  HOSTFS_XFS_CHOWN,
  HOSTFS_XFS_CHMOD,
  HOSTFS_XFS_MKDIR,
  HOSTFS_XFS_RMDIR,
  HOSTFS_XFS_REMOVE,
  HOSTFS_XFS_GETNAME,
  HOSTFS_XFS_RENAME,
  HOSTFS_XFS_OPENDIR,
  HOSTFS_XFS_READDIR,
  HOSTFS_XFS_REWINDDIR,
  HOSTFS_XFS_CLOSEDIR,
  HOSTFS_XFS_PATHCONF,
  HOSTFS_XFS_DFREE,
  HOSTFS_XFS_WRITELABEL,
  HOSTFS_XFS_READLABEL,
  HOSTFS_XFS_SYMLINK,
  HOSTFS_XFS_READLINK,
  HOSTFS_XFS_HARDLINK,
  HOSTFS_XFS_FSCNTL,
  HOSTFS_XFS_DSKCHNG,
  HOSTFS_XFS_RELEASE,
  HOSTFS_XFS_DUPCOOKIE,
  HOSTFS_XFS_SYNC,
  HOSTFS_XFS_MKNOD,
  HOSTFS_XFS_UNMOUNT,
  HOSTFS_DEV_OPEN,
  HOSTFS_DEV_WRITE,
  HOSTFS_DEV_READ,
  HOSTFS_DEV_LSEEK,
  HOSTFS_DEV_IOCTL,
  HOSTFS_DEV_DATIME,
  HOSTFS_DEV_CLOSE,
  HOSTFS_DEV_SELECT,
  HOSTFS_DEV_UNSELECT,
  HOSTFS_XFS_STAT64
};

enum fvdi_ops {
  FVDI_GET_VERSION = 0,
  FVDI_GET_PIXEL,
  FVDI_PUT_PIXEL,
  FVDI_MOUSE,
  FVDI_EXPAND_AREA,
  FVDI_FILL_AREA,
  FVDI_BLIT_AREA,
  FVDI_LINE,
  FVDI_FILL_POLYGON,
  FVDI_GET_HWCOLOR,
  FVDI_SET_COLOR,
  FVDI_GET_FBADDR,
  FVDI_SET_RESOLUTION,
  FVDI_GET_WIDTH,
  FVDI_GET_HEIGHT,
  FVDI_OPENWK,
  FVDI_CLOSEWK,
  FVDI_GETBPP,
  FVDI_EVENT,
  FVDI_TEXT_AREA,
  FVDI_GETCOMPONENT,
  FVDI_SCALE2_TO_SCREEN		/* a program's picture, doubled, to the screen */
};

static const char *nf_feature_names[NF_FEATURE_COUNT] = {
  "NF_NAME",
  "NF_VERSION",
  "NF_STDERR",
  "ETHERNET",
  "HOSTFS",
  "fVDI",
  "MP3PLAY",
  "VIDPLAY",
  "PSCTRL",
  "PSIMG",
  "STBOX",
  "PSPDF",
  "PSWEB",
  "FVDICON",
  "PSVIDEL",
  "PSDOS",
  "HOSTDOS",
  "PS3D",
  "PSPAD"
};

extern "C" uint32_t pistorm_fvdi_fb_base(void);
extern "C" uint8_t *pistorm_fvdi_fb_ptr(void);
extern "C" uint32_t pistorm_fvdi_width(void);
extern "C" uint32_t pistorm_fvdi_height(void);
extern "C" uint32_t pistorm_fvdi_bpp(void);
extern "C" int pistorm_fvdi_set_mode(uint32_t width, uint32_t height, uint32_t bpp);
extern "C" void pistorm_fvdi_set_palette(uint32_t idx, uint32_t r, uint32_t g, uint32_t b);

extern "C" uint64_t pistorm_fvdi_write_count(void);
extern "C" void pistorm_fvdi_note_host_write(uint32_t o, uint32_t bytes);
extern "C" void pistorm_fvdi_peek_dirty(uint32_t *r0, uint32_t *r1, uint32_t *px0, uint32_t *px1);
extern "C" void pistorm_dma_to_stram(uaecptr addr, const uint8_t *src, uint32_t n);
extern "C" int  dmasnd_mp3_play(const char *host_path);
extern "C" void dmasnd_mp3_stop(void);
extern "C" int  dmasnd_mp3_active(void);
extern "C" void dmasnd_mp3_pause(int on);
extern "C" long dmasnd_mp3_pos_s(void);
extern "C" long dmasnd_mp3_len_s(void);
extern "C" void dmasnd_mp3_seek_rel(long delta_s);
extern "C" const char *dmasnd_mp3_meta(int which);
extern "C" long dmasnd_mp3_info(int which);
extern "C" const void *dmasnd_mp3_art(long *len);
extern "C" int  dmasnd_mp3_volume(int percent);
extern "C" long dmasnd_mp3_filelen(const char *host_path);

/* Host video player - platforms/atari/video/vidplay.c */
extern "C" int  vidplay_play(const char *host_path);
extern "C" void vidplay_stop(void);
extern "C" int  vidplay_active(void);
extern "C" void vidplay_pause(int on);
extern "C" long vidplay_pos_s(void);
extern "C" long vidplay_len_s(void);
extern "C" void vidplay_seek_rel(long delta_s);
extern "C" const char *vidplay_meta(int which);
extern "C" long vidplay_info(int what);
extern "C" void vidplay_set_rect(int x, int y, int w, int h);
extern "C" void et4000_fx_slide(int dir);
extern "C" void vidplay_set_volume(int percent);
extern "C" void vidplay_set_clip(int x, int y, int w, int h);
extern uae_u8 *natmem_offset;
extern bool tt_ram_available;
extern uint32_t tt_ram_size;

static atari_natfeat_config_t g_nf_config;

typedef struct hostfs_mount {
  bool mounted;
  uint16_t dev;
  uint32_t fs_ptr;
  uint32_t fs_devdrv_ptr;
  uint32_t root_cookie;
  char mountpoint[8];
  const atari_natfeat_hostfs_drive_t *drive;
} hostfs_mount_t;

static hostfs_mount_t g_hostfs_mounts[ATARI_NATFEAT_HOSTFS_MAX_DRIVES];
static uint32_t g_hostfs_next_cookie = 1;

typedef struct hostfs_node {
  bool used;
  uint32_t cookie;
  uint32_t path_hash;   /* FNV-1a of path */
  uint16_t dev;
  int mount_index;
  char *path;           /* malloc'd, its own length; never freed until reset */
} hostfs_node_t;

/* Every node, in allocation order (each one its own allocation, so a pointer
 * to a node stays valid however far the vector grows), and the two indexes:
 * cookie -> node, and (mount, dev, path) -> node for dedup. Nodes are only
 * ever added, and only removed all at once by hostfs_nodes_reset(). */
static std::vector<hostfs_node_t *> g_hostfs_nodes;
static std::unordered_map<uint32_t, hostfs_node_t *> g_hostfs_node_by_cookie;
static std::unordered_map<std::string, hostfs_node_t *> g_hostfs_node_by_path;
static unsigned g_hostfs_nodes_used;    /* == g_hostfs_nodes.size() */

static std::string hostfs_node_key(int mount_index, uint16_t dev, const char *path)
{
  char pre[24];

  snprintf(pre, sizeof pre, "%d:%u:", mount_index, (unsigned)dev);
  return std::string(pre) + path;
}

static void hostfs_nodes_reset(void)
{
  for (hostfs_node_t *n : g_hostfs_nodes) {
    free(n->path);
    delete n;
  }
  g_hostfs_nodes.clear();
  g_hostfs_node_by_cookie.clear();
  g_hostfs_node_by_path.clear();
  g_hostfs_nodes_used = 0;
}

static uint32_t hostfs_path_hash(const char *s)
{
  uint32_t h = 2166136261u;
  for (; *s; s++) {
    h ^= (unsigned char)*s;
    h *= 16777619u;
  }
  return h;
}

typedef struct hostfs_dir {
  bool used;
  uint32_t id;
  DIR *dir;
  uint16_t dev;
  int mount_index;
  char path[HOSTFS_HOST_PATH_MAX];
} hostfs_dir_t;

static hostfs_dir_t g_hostfs_dirs[HOSTFS_MAX_DIRS];
static uint32_t g_hostfs_next_dir_id = 1;

typedef struct hostfs_file {
  bool used;
  uint32_t id;
  int fd;
  uint16_t dev;
  int mount_index;
  char path[HOSTFS_HOST_PATH_MAX];
} hostfs_file_t;

static hostfs_file_t g_hostfs_files[HOSTFS_MAX_FILES];
static uint32_t g_hostfs_next_file_id = 1;

static bool nf_host_ram_ptr(uaecptr addr, uint32_t size, uae_u8 **ptr)
{
  if (!natmem_offset || size == 0)
    return false;

  if (addr < NF_ST_RAM_SIZE && size <= NF_ST_RAM_SIZE - addr) {
    *ptr = natmem_offset + addr;
    return true;
  }

  /* Falcon 14MB ST-RAM above the board's 4MB: Pi memory, like TT-RAM */
  {
    uint32_t top = pistorm_stram_top();
    if (addr >= NF_ST_RAM_SIZE && addr < top && size <= top - addr) {
      *ptr = natmem_offset + addr;
      return true;
    }
  }

  if (tt_ram_available &&
      addr >= NF_TT_RAM_BASE &&
      addr - NF_TT_RAM_BASE <= tt_ram_size &&
      size <= tt_ram_size - (addr - NF_TT_RAM_BASE)) {
    *ptr = natmem_offset + addr;
    return true;
  }

  return false;
}

static uae_u32 nf_read_long(uaecptr addr)
{
  uae_u8 *p;
  if (nf_host_ram_ptr(addr, 4, &p))
    return ((uae_u32)p[0] << 24) |
           ((uae_u32)p[1] << 16) |
           ((uae_u32)p[2] << 8) |
           (uae_u32)p[3];
  return x_get_long(addr);
}

static uae_u8 nf_read_byte(uaecptr addr)
{
  uae_u8 *p;
  if (nf_host_ram_ptr(addr, 1, &p))
    return p[0];
  return (uae_u8)x_get_byte(addr);
}

static uae_u16 nf_read_word(uaecptr addr)
{
  uae_u8 *p;
  if (nf_host_ram_ptr(addr, 2, &p))
    return ((uae_u16)p[0] << 8) | (uae_u16)p[1];
  return (uae_u16)x_get_word(addr);
}

static void nf_write_byte(uaecptr addr, uae_u8 value)
{
  uae_u8 *p;
  if (addr < NF_ST_RAM_SIZE) {
    pistorm_dma_to_stram(addr, &value, 1);
    return;
  }
  if (nf_host_ram_ptr(addr, 1, &p)) {
    p[0] = value;
    return;
  }
  x_put_byte(addr, value);
}

static void nf_write_word(uaecptr addr, uae_u16 value)
{
  uae_u8 *p;
  uae_u8 bytes[2] = {
    (uae_u8)(value >> 8),
    (uae_u8)value
  };
  if (addr < NF_ST_RAM_SIZE && sizeof(bytes) <= NF_ST_RAM_SIZE - addr) {
    pistorm_dma_to_stram(addr, bytes, sizeof(bytes));
    return;
  }
  if (nf_host_ram_ptr(addr, sizeof(bytes), &p)) {
    p[0] = bytes[0];
    p[1] = bytes[1];
    return;
  }
  x_put_word(addr, value);
}

static void nf_write_long(uaecptr addr, uae_u32 value)
{
  uae_u8 *p;
  uae_u8 bytes[4] = {
    (uae_u8)(value >> 24),
    (uae_u8)(value >> 16),
    (uae_u8)(value >> 8),
    (uae_u8)value
  };
  if (addr < NF_ST_RAM_SIZE && sizeof(bytes) <= NF_ST_RAM_SIZE - addr) {
    pistorm_dma_to_stram(addr, bytes, sizeof(bytes));
    return;
  }
  if (nf_host_ram_ptr(addr, sizeof(bytes), &p)) {
    p[0] = bytes[0];
    p[1] = bytes[1];
    p[2] = bytes[2];
    p[3] = bytes[3];
    return;
  }
  x_put_long(addr, value);
}

static void nf_write_quad(uaecptr addr, uint64_t value)
{
  nf_write_long(addr, (uae_u32)(value >> 32));
  nf_write_long(addr + 4, (uae_u32)value);
}

static void nf_write_buffer(uaecptr addr, const uae_u8 *src, uae_u32 len)
{
  for (uae_u32 i = 0; i < len; i++)
    nf_write_byte(addr + i, src[i]);
}

static void nf_read_buffer(uaecptr addr, uae_u8 *dst, uae_u32 len)
{
  for (uae_u32 i = 0; i < len; i++)
    dst[i] = nf_read_byte(addr + i);
}

static void nf_write_string(uaecptr addr, uae_u32 max_len, const char *text)
{
  if (!addr || max_len == 0)
    return;

  uae_u32 i = 0;
  for (; i + 1 < max_len && text[i]; i++)
    nf_write_byte(addr + i, (uae_u8)text[i]);
  nf_write_byte(addr + i, 0);
}

static void nf_read_string(uaecptr addr, char *dst, size_t dst_len)
{
  if (!dst || dst_len == 0)
    return;

  size_t i = 0;
  if (addr) {
    for (; i + 1 < dst_len; i++) {
      dst[i] = (char)nf_read_byte(addr + (uaecptr)i);
      if (dst[i] == '\0')
        return;
    }
  }
  dst[i] = '\0';
}

static uae_u32 nf_get_param(uaecptr params, unsigned index)
{
  return nf_read_long(params + (uaecptr)index * 4u);
}

static bool hostfs_is_enabled(void)
{
  for (unsigned i = 0; i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES; i++) {
    if (g_nf_config.hostfs[i].enabled && g_nf_config.hostfs[i].path[0])
      return true;
  }
  return false;
}

static uae_u32 hostfs_drive_bits(void)
{
  uae_u32 bits = 0;
  for (unsigned i = 0; i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES && i < 32; i++) {
    if (g_nf_config.hostfs[i].enabled && g_nf_config.hostfs[i].path[0])
      bits |= 1u << i;
  }
  return bits;
}

static int hostfs_drive_index_from_dev(uae_u32 dev)
{
  if (dev < HOSTFS_MINT_DEV_BASE)
    return -1;
  dev -= HOSTFS_MINT_DEV_BASE;
  return dev < ATARI_NATFEAT_HOSTFS_MAX_DRIVES ? (int)dev : -1;
}

static int hostfs_mounted_index_from_dev(uae_u32 dev)
{
  for (unsigned i = 0; i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES; i++) {
    if (g_hostfs_mounts[i].mounted && g_hostfs_mounts[i].dev == dev)
      return (int)i;
  }
  return -1;
}

static int hostfs_drive_index_from_mountpoint(uaecptr mountpoint)
{
  char text[16];
  nf_read_string(mountpoint, text, sizeof(text));

  if (!text[0])
    return -1;

  char drive = 0;
  if ((text[0] == 'u' || text[0] == 'U') && text[1] == ':' &&
      (text[2] == '\\' || text[2] == '/') && text[3])
    drive = text[3];
  else if (text[1] == ':' || text[1] == 0)
    drive = text[0];

  if (drive >= 'a' && drive <= 'z')
    drive = (char)(drive - 'a' + 'A');
  if (drive >= 'A' && drive <= 'Z')
    return drive - 'A';
  if (drive >= '1' && drive <= '6')
    return 26 + drive - '1';
  return -1;
}

static void hostfs_write_cookie(uaecptr cookie_addr, uae_u32 fs_ptr,
                                uae_u16 dev, uae_u16 aux, uae_u32 index)
{
  nf_write_long(cookie_addr + 0, fs_ptr);
  nf_write_word(cookie_addr + 4, dev);
  nf_write_word(cookie_addr + 6, aux);
  nf_write_long(cookie_addr + 8, index);
}

static void hostfs_copy_cookie(uaecptr dst, uaecptr src)
{
  hostfs_write_cookie(dst,
                      nf_read_long(src + 0),
                      nf_read_word(src + 4),
                      nf_read_word(src + 6),
                      nf_read_long(src + 8));
}

static uae_u16 hostfs_dir_index(uaecptr dirh)
{
  return nf_read_word(dirh + 12);
}

static void hostfs_write_dir_index(uaecptr dirh, uae_u16 index)
{
  nf_write_word(dirh + 12, index);
}

static void hostfs_write_dir_flags(uaecptr dirh, uae_u16 flags)
{
  nf_write_word(dirh + 14, flags);
}

static uae_u16 hostfs_dir_flags(uaecptr dirh)
{
  return nf_read_word(dirh + 14);
}

static uae_u32 hostfs_dir_id(uaecptr dirh)
{
  return nf_read_long(dirh + 16);
}

static void hostfs_write_dir_id(uaecptr dirh, uae_u32 id)
{
  nf_write_long(dirh + 16, id);
}

static uae_u32 hostfs_file_id(uaecptr filep)
{
  return nf_read_long(filep + 8);
}

static void hostfs_write_file_id(uaecptr filep, uae_u32 id)
{
  nf_write_long(filep + 8, id);
}

static uae_u16 hostfs_file_flags(uaecptr filep)
{
  return nf_read_word(filep + 2);
}

static bool hostfs_open_flags_are_readonly(uae_u16 flags)
{
  uae_u16 accmode = flags & MINT_O_ACCMODE;

  if (accmode == MINT_O_WRONLY || accmode == MINT_O_RDWR)
    return false;
  if (flags & (MINT_O_APPEND | MINT_O_CREAT | MINT_O_TRUNC))
    return false;
  return accmode == 0 || accmode == MINT_O_EXEC;
}

static int16_t hostfs_file_links(uaecptr filep)
{
  return (int16_t)nf_read_word(filep + 0);
}

static int hostfs_mounted_index_from_cookie(uaecptr cookie)
{
  if (!cookie)
    return -1;

  uae_u32 index = nf_read_long(cookie + 8);
  for (unsigned i = 0; i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES; i++) {
    if (g_hostfs_mounts[i].mounted && g_hostfs_mounts[i].root_cookie == index)
      return (int)i;
  }
  auto it = g_hostfs_node_by_cookie.find(index);
  if (it != g_hostfs_node_by_cookie.end() && it->second->used)
    return it->second->mount_index;
  return -1;
}

static hostfs_node_t *hostfs_node_from_cookie_index(uae_u32 index)
{
  auto it = g_hostfs_node_by_cookie.find(index);
  if (it != g_hostfs_node_by_cookie.end() && it->second->used)
    return it->second;
  return NULL;
}

static hostfs_dir_t *hostfs_dir_from_id(uae_u32 id)
{
  if (!id)
    return NULL;
  for (unsigned i = 0; i < HOSTFS_MAX_DIRS; i++) {
    if (g_hostfs_dirs[i].used && g_hostfs_dirs[i].id == id)
      return &g_hostfs_dirs[i];
  }
  return NULL;
}

static hostfs_dir_t *hostfs_alloc_dir(void)
{
  for (unsigned i = 0; i < HOSTFS_MAX_DIRS; i++) {
    if (!g_hostfs_dirs[i].used) {
      memset(&g_hostfs_dirs[i], 0, sizeof(g_hostfs_dirs[i]));
      g_hostfs_dirs[i].used = true;
      g_hostfs_dirs[i].id = g_hostfs_next_dir_id++;
      return &g_hostfs_dirs[i];
    }
  }
  return NULL;
}

static void hostfs_close_dir(hostfs_dir_t *dir)
{
  if (!dir || !dir->used)
    return;
  if (dir->dir)
    closedir(dir->dir);
  memset(dir, 0, sizeof(*dir));
}

static void hostfs_close_all_dirs(void)
{
  for (unsigned i = 0; i < HOSTFS_MAX_DIRS; i++)
    hostfs_close_dir(&g_hostfs_dirs[i]);
}

static void hostfs_close_dirs_for_mount(int mount_index)
{
  for (unsigned i = 0; i < HOSTFS_MAX_DIRS; i++) {
    if (g_hostfs_dirs[i].used && g_hostfs_dirs[i].mount_index == mount_index)
      hostfs_close_dir(&g_hostfs_dirs[i]);
  }
}

static hostfs_file_t *hostfs_file_from_id(uae_u32 id)
{
  if (!id)
    return NULL;
  for (unsigned i = 0; i < HOSTFS_MAX_FILES; i++) {
    if (g_hostfs_files[i].used && g_hostfs_files[i].id == id)
      return &g_hostfs_files[i];
  }
  return NULL;
}

static hostfs_file_t *hostfs_alloc_file(void)
{
  for (unsigned i = 0; i < HOSTFS_MAX_FILES; i++) {
    if (!g_hostfs_files[i].used) {
      memset(&g_hostfs_files[i], 0, sizeof(g_hostfs_files[i]));
      g_hostfs_files[i].used = true;
      g_hostfs_files[i].id = g_hostfs_next_file_id++;
      g_hostfs_files[i].fd = -1;
      return &g_hostfs_files[i];
    }
  }
  return NULL;
}

static void hostfs_close_file(hostfs_file_t *file)
{
  if (!file || !file->used)
    return;
  if (file->fd >= 0)
    close(file->fd);
  memset(file, 0, sizeof(*file));
  file->fd = -1;
}

static void hostfs_close_all_files(void)
{
  for (unsigned i = 0; i < HOSTFS_MAX_FILES; i++)
    hostfs_close_file(&g_hostfs_files[i]);
}

static void hostfs_close_files_for_mount(int mount_index)
{
  for (unsigned i = 0; i < HOSTFS_MAX_FILES; i++) {
    if (g_hostfs_files[i].used && g_hostfs_files[i].mount_index == mount_index)
      hostfs_close_file(&g_hostfs_files[i]);
  }
}

static const char *hostfs_path_from_cookie(uaecptr cookie)
{
  if (!cookie)
    return NULL;

  uae_u32 index = nf_read_long(cookie + 8);
  for (unsigned i = 0; i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES; i++) {
    if (g_hostfs_mounts[i].mounted &&
        g_hostfs_mounts[i].root_cookie == index &&
        g_hostfs_mounts[i].drive)
      return g_hostfs_mounts[i].drive->path;
  }

  hostfs_node_t *node = hostfs_node_from_cookie_index(index);
  return node ? node->path : NULL;
}

/* A new node holding a copy of path, indexed by its cookie. NULL only past
 * the runaway guard or when the host is out of memory. */
static hostfs_node_t *hostfs_alloc_node(const char *path)
{
  if (g_hostfs_nodes.size() >= HOSTFS_MAX_NODES)
    return NULL;
  hostfs_node_t *n = new (std::nothrow) hostfs_node_t();
  if (!n)
    return NULL;
  n->path = strdup(path ? path : "");
  if (!n->path) {
    delete n;
    return NULL;
  }
  n->used = true;
  n->cookie = g_hostfs_next_cookie++;
  g_hostfs_nodes.push_back(n);
  g_hostfs_node_by_cookie[n->cookie] = n;
  g_hostfs_nodes_used = (unsigned)g_hostfs_nodes.size();
  return n;
}

static bool hostfs_same_path(const char *a, const char *b)
{
  size_t alen;
  size_t blen;

  if (!a || !b)
    return false;
  alen = strlen(a);
  blen = strlen(b);
  while (alen > 1 && a[alen - 1] == '/')
    alen--;
  while (blen > 1 && b[blen - 1] == '/')
    blen--;
  return alen == blen && strncmp(a, b, alen) == 0;
}

static bool hostfs_path_under(const char *base, const char *path, const char **relative)
{
  size_t base_len;

  if (!base || !path)
    return false;
  base_len = strlen(base);
  while (base_len > 1 && base[base_len - 1] == '/')
    base_len--;
  if (strncmp(base, path, base_len) != 0)
    return false;
  if (path[base_len] != '\0' && path[base_len] != '/')
    return false;
  if (relative)
    *relative = path + base_len;
  return true;
}

static bool hostfs_parent_path(char *dst, size_t dst_len, const char *path)
{
  size_t len;

  if (!path || !path[0])
    return false;
  if (snprintf(dst, dst_len, "%s", path) >= (int)dst_len)
    return false;
  len = strlen(dst);
  while (len > 1 && dst[len - 1] == '/')
    dst[--len] = '\0';
  char *slash = strrchr(dst, '/');
  if (!slash || slash == dst)
    return false;
  *slash = '\0';
  return true;
}

/* Return the existing node for (mount_index, dev, path) if we already have one,
 * otherwise allocate a fresh one. Deduping here is what keeps the node table
 * bounded: the MiNT kernel re-looks-up the same paths constantly (see the
 * HOSTFS_DEBUG trace - 'ico24' and each icon get looked up over and over), and
 * without dedup every lookup burned a new slot until the 1024-entry table
 * filled and returned EINVFN (TOS ERROR #32). We deliberately never free nodes
 * (a live fcookie the kernel still holds could otherwise be reused underneath
 * it - that corruption is what broke exec and showed ---w- permissions); dedup
 * bounds the table by the number of DISTINCT paths touched instead of by the
 * number of operations, which is the Hatari-style "bounded, recycled state"
 * principle adapted to the XFS cookie model. */
/* Path-dedup keeps the node table bounded by distinct paths instead of by op
 * count (see hostfs_alloc_path_node). Default ON - confirmed stable on hardware
 * with programs running off the share. PISTORM_HOSTFS_DEDUP=0 restores the old
 * fresh-node-per-lookup behaviour as an escape hatch. */
static bool hostfs_dedup_enabled(void)
{
  static int cached = -1;
  if (cached < 0) {
    const char *e = getenv("PISTORM_HOSTFS_DEDUP");
    cached = (e && atoi(e) == 0) ? 0 : 1;
  }
  return cached != 0;
}

static hostfs_node_t *hostfs_find_path_node(int mount_index, uae_u16 dev, const char *path)
{
  if (!hostfs_dedup_enabled())
    return NULL;
  auto it = g_hostfs_node_by_path.find(hostfs_node_key(mount_index, dev, path));
  if (it != g_hostfs_node_by_path.end() && it->second->used)
    return it->second;
  return NULL;
}

static hostfs_node_t *hostfs_alloc_path_node(int mount_index, uae_u16 dev, const char *path)
{
  hostfs_node_t *node = hostfs_find_path_node(mount_index, dev, path);
  if (node)
    return node;
  node = hostfs_alloc_node(path);
  if (!node) {
    /* Unconditional and once only: a new path on a HOSTFS drive then fails
     * with TOS ERROR #32 (EINVFN), so say why. Only a restart clears it. */
    static bool warned;
    if (!warned) {
      warned = true;
      fprintf(stderr,
              "[NF] HOSTFS: %zu path nodes (guard %u) or out of memory - new "
              "paths will fail with EINVFN (TOS ERROR #32) until restart. "
              "First failure: '%s'\n",
              g_hostfs_nodes.size(), HOSTFS_MAX_NODES, path);
    }
    return NULL;
  }
  node->dev = dev;
  node->mount_index = mount_index;
  node->path_hash = hostfs_path_hash(node->path);
  if (hostfs_dedup_enabled())
    g_hostfs_node_by_path[hostfs_node_key(mount_index, dev, node->path)] = node;
  return node;
}

static bool hostfs_name_is_safe(const char *name)
{
  if (!name)
    return false;
  if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    return true;
  for (const char *p = name; *p; p++) {
    if (*p == '/' || *p == '\\' || *p == ':')
      return false;
  }
  return strstr(name, "..") == NULL;
}

static const char *hostfs_basename(const char *path)
{
  const char *end;
  const char *base;

  if (!path || !path[0])
    return "HOSTFS";

  end = path + strlen(path);
  while (end > path && end[-1] == '/')
    end--;
  base = end;
  while (base > path && base[-1] != '/')
    base--;
  return base < end ? base : path;
}

static bool hostfs_resolve_child(char *dst, size_t dst_len,
                                 const char *base, const char *name)
{
  if (snprintf(dst, dst_len, "%s/%s", base, name) >= (int)dst_len)
    return false;
  if (access(dst, F_OK) == 0)
    return true;

  DIR *dir = opendir(base);
  if (!dir)
    return false;

  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (strcasecmp(entry->d_name, name) != 0)
      continue;
    if (snprintf(dst, dst_len, "%s/%s", base, entry->d_name) < (int)dst_len)
      found = true;
    break;
  }

  closedir(dir);
  return found;
}

static void hostfs_make_tos_name(char *dst, size_t dst_len, const char *src)
{
  char name[9];
  char ext[4];
  size_t ni = 0;
  size_t ei = 0;
  const char *dot = strrchr(src, '.');

  memset(name, 0, sizeof(name));
  memset(ext, 0, sizeof(ext));

  for (const char *p = src; *p && (!dot || p < dot); p++) {
    if (ni >= sizeof(name) - 1)
      break;
    name[ni++] = (char)toupper((unsigned char)*p);
  }

  if (dot && dot[1]) {
    for (const char *p = dot + 1; *p && ei < sizeof(ext) - 1; p++)
      ext[ei++] = (char)toupper((unsigned char)*p);
  }

  if (ext[0])
    snprintf(dst, dst_len, "%s.%s", name[0] ? name : "_", ext);
  else
    snprintf(dst, dst_len, "%s", name[0] ? name : "_");
}

static uae_u16 hostfs_mode_to_mint(mode_t mode)
{
  uae_u16 result = 0;

  if (mode & S_IXOTH) result |= 00001;
  if (mode & S_IWOTH) result |= 00002;
  if (mode & S_IROTH) result |= 00004;
  if (mode & S_IXGRP) result |= 00010;
  if (mode & S_IWGRP) result |= 00020;
  if (mode & S_IRGRP) result |= 00040;
  if (mode & S_IXUSR) result |= 00100;
  if (mode & S_IWUSR) result |= 00200;
  if (mode & S_IRUSR) result |= 00400;
  if (mode & S_ISVTX) result |= 01000;
  if (mode & S_ISGID) result |= 02000;
  if (mode & S_ISUID) result |= 04000;

  if (S_ISCHR(mode))  result |= 0020000;
  if (S_ISDIR(mode))  result |= 0040000;
  if (S_ISBLK(mode))  result |= 0060000;
  if (S_ISREG(mode))  result |= 0100000;
  if (S_ISFIFO(mode)) result |= 0120000;
  if (S_ISLNK(mode))  result |= 0160000;

  return result;
}

static uae_u16 hostfs_mode_to_tos(mode_t mode)
{
  return S_ISDIR(mode) ? 0x10 : 0;
}

static uae_u16 hostfs_time_to_dos(time_t value)
{
  struct tm tmv;
  localtime_r(&value, &tmv);
  return (uae_u16)(((tmv.tm_hour & 0x1f) << 11) |
                   ((tmv.tm_min & 0x3f) << 5) |
                   ((tmv.tm_sec / 2) & 0x1f));
}

static uae_u16 hostfs_date_to_dos(time_t value)
{
  struct tm tmv;
  localtime_r(&value, &tmv);
  int year = tmv.tm_year - 80;
  if (year < 0)
    year = 0;
  if (year > 127)
    year = 127;
  return (uae_u16)(((year & 0x7f) << 9) |
                   (((tmv.tm_mon + 1) & 0x0f) << 5) |
                   (tmv.tm_mday & 0x1f));
}

static void hostfs_write_xattr(uaecptr xattr, const struct stat *st)
{
  uint64_t blksize = st->st_blksize ? (uint64_t)st->st_blksize : 512u;
  uint64_t blocks = ((uint64_t)st->st_blocks * 512u + blksize - 1u) / blksize;
  uint64_t size = (uint64_t)st->st_size;

  nf_write_word(xattr + 0, hostfs_mode_to_mint(st->st_mode));
  nf_write_long(xattr + 2, (uae_u32)st->st_ino);
  nf_write_word(xattr + 6, (uae_u16)st->st_dev);
  nf_write_word(xattr + 8, 0);
  nf_write_word(xattr + 10, (uae_u16)st->st_nlink);
  nf_write_word(xattr + 12, (uae_u16)st->st_uid);
  nf_write_word(xattr + 14, (uae_u16)st->st_gid);
  nf_write_long(xattr + 16, size > 0xffffffffULL ? 0xffffffffu : (uae_u32)size);
  nf_write_long(xattr + 20, blksize > 0xffffffffULL ? 0xffffffffu : (uae_u32)blksize);
  nf_write_long(xattr + 24, blocks > 0xffffffffULL ? 0xffffffffu : (uae_u32)blocks);
  nf_write_word(xattr + 28, hostfs_time_to_dos(st->st_mtime));
  nf_write_word(xattr + 30, hostfs_date_to_dos(st->st_mtime));
  nf_write_word(xattr + 32, hostfs_time_to_dos(st->st_atime));
  nf_write_word(xattr + 34, hostfs_date_to_dos(st->st_atime));
  nf_write_word(xattr + 36, hostfs_time_to_dos(st->st_ctime));
  nf_write_word(xattr + 38, hostfs_date_to_dos(st->st_ctime));
  nf_write_word(xattr + 40, hostfs_mode_to_tos(st->st_mode));
  nf_write_word(xattr + 42, 0);
  nf_write_long(xattr + 44, 0);
  nf_write_long(xattr + 48, 0);
}

static void hostfs_write_stat64(uaecptr statp, const struct stat *st)
{
  uint64_t blksize = st->st_blksize ? (uint64_t)st->st_blksize : 512u;
  uint64_t blocks = (uint64_t)st->st_blocks;

  if (blksize < 512)
    blksize = 512;

  nf_write_quad(statp + 0, (uint64_t)st->st_dev);
  nf_write_long(statp + 8, (uae_u32)st->st_ino);
  nf_write_long(statp + 12, hostfs_mode_to_mint(st->st_mode));
  nf_write_long(statp + 16, (uae_u32)st->st_nlink);
  nf_write_long(statp + 20, (uae_u32)st->st_uid);
  nf_write_long(statp + 24, (uae_u32)st->st_gid);
  nf_write_quad(statp + 28, (uint64_t)st->st_rdev);
  nf_write_quad(statp + 36, (uint64_t)st->st_atime);
  nf_write_long(statp + 44, 0);
  nf_write_quad(statp + 48, (uint64_t)st->st_mtime);
  nf_write_long(statp + 56, 0);
  nf_write_quad(statp + 60, (uint64_t)st->st_ctime);
  nf_write_long(statp + 68, 0);
  nf_write_quad(statp + 72, (uint64_t)st->st_size);
  nf_write_quad(statp + 80, blocks);
  nf_write_long(statp + 88, (uae_u32)blksize);
  nf_write_long(statp + 92, 0);
  nf_write_long(statp + 96, 0);
  for (unsigned i = 0; i < 7; i++)
    nf_write_long(statp + 100 + i * 4, 0);
}

/* ---- writes (MiNT hostfs.xfs) -----------------------------------------
 * The emulator runs as root, so everything it creates is handed to the
 * owner of the directory it lands in - the Pi user who shares the folder
 * over Samba can still change or delete it. A drive configured
 * `hostfs X path ro` refuses every write with EROFS. */
static uae_u32 hostfs_errno_to_tos(int e, uae_u32 dflt)
{
  switch (e) {
    case EACCES: case EPERM: case ENFILE: return TOS_EACCDN;
    case EBADF:   return TOS_EIHNDL;
    case ENOTDIR: return TOS_EPTHNF;
    case EROFS:   return TOS_EROFS;
    case ENOENT:  return TOS_EFILNF;
    case EIO:     return TOS_EIO;
    case ENOMEM:  return TOS_ENSMEM;
    case EEXIST:  return TOS_EEXIST;
    case ENOTEMPTY: return TOS_EACCDN;
    case EXDEV:   return TOS_ENSAME;
    case EMFILE:  return TOS_ENHNDL;
    case ENOSPC:  return TOS_ENOSPC;
    case EISDIR:  return TOS_EISDIR;
    case ENAMETOOLONG: return TOS_ERANGE;
  }
  return dflt;
}

static bool hostfs_mount_readonly(int idx)
{
  return idx >= 0 && g_hostfs_mounts[idx].drive && g_hostfs_mounts[idx].drive->readonly;
}

/* the host path a new or existing entry `name` in directory `base` is at:
 * an existing entry of any letter case, else base/name as spelled */
static bool hostfs_child_path(char *dst, size_t dst_len, const char *base,
                              const char *name)
{
  if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    return false;
  if (hostfs_resolve_child(dst, dst_len, base, name))
    return true;
  return snprintf(dst, dst_len, "%s/%s", base, name) < (int)dst_len;
}

static void hostfs_give_to_parent_owner(const char *path)
{
  char parent[HOSTFS_HOST_PATH_MAX];
  struct stat pst;
  if (!hostfs_parent_path(parent, sizeof(parent), path) || stat(parent, &pst) != 0)
    return;
  if (chown(path, pst.st_uid, pst.st_gid) != 0)
    (void)0;   /* not fatal: the file stays root-owned */
}

static time_t hostfs_dos_to_time(uae_u32 datetime)
{
  struct tm tmv;
  uae_u16 t = (uae_u16)(datetime >> 16), d = (uae_u16)datetime;
  memset(&tmv, 0, sizeof tmv);
  tmv.tm_sec = (t & 0x1f) * 2;
  tmv.tm_min = (t >> 5) & 0x3f;
  tmv.tm_hour = (t >> 11) & 0x1f;
  tmv.tm_mday = d & 0x1f;
  tmv.tm_mon = ((d >> 5) & 0x0f) - 1;
  tmv.tm_year = ((d >> 9) & 0x7f) + 80;
  tmv.tm_isdst = -1;
  return mktime(&tmv);
}

static bool hostfs_debug_enabled(void)
{
  /* Three-valued, as it always was: -1 means "whatever the cfg's hostfs
   * debug flag says", which is why this is not a plain bool. */
  if (pst_dbg_hostfs >= 0)
    return pst_dbg_hostfs != 0;
  return g_nf_config.debug;
}

#define HOSTFS_LOG(...) \
  do { \
    if (hostfs_debug_enabled()) \
      fprintf(stderr, __VA_ARGS__); \
  } while (0)

/* the ETHERNET NatFeat's call trace: on with `debug net` (or the cfg's
 * own network debug flag), silent otherwise - the boot-time GET_ID /
 * GET_VERSION / GET_MAC exchange is eight lines nobody needs twice */
static bool nfeth_debug_enabled(void);
#define NFETH_LOG(...) \
  do { \
    if (nfeth_debug_enabled()) \
      fprintf(stderr, __VA_ARGS__); \
  } while (0)

static uae_u32 nf_get_id(uaecptr stack)
{
  char name[80];
  uaecptr name_ptr = nf_read_long(stack + 4);

  nf_read_string(name_ptr, name, sizeof(name));

  for (uae_u32 i = 0; i < NF_FEATURE_COUNT; i++) {
    if (strcasecmp(name, nf_feature_names[i]) == 0) {
      if (i == NF_FEATURE_ETHERNET && !pistorm_net_is_enabled()) {
        fprintf(stderr, "[NF] GET_ID(\"%s\") -> 0 (network disabled)\n", name);
        return 0;
      }
      if (i == NF_FEATURE_PSVIDEL && !psvidel_configured() &&
          !falcon_configured())
        return 0;                  /* neither psvidel nor falcon_dsp */
      if (i == NF_FEATURE_HOSTDOS && !hostfs_is_enabled())
        return 0;                  /* no hostfs lines: PSHOSTFS.PRG says so */
      if (i == NF_FEATURE_HOSTFS && !hostfs_is_enabled()) {
        HOSTFS_LOG("[NF] GET_ID(\"%s\") -> 0 (hostfs disabled)\n", name);
        return 0;
      }
      if (i == NF_FEATURE_ETHERNET)
        NFETH_LOG("[NF] GET_ID(\"%s\") -> 0x%08X\n", name, NF_ID(i));
      if (i == NF_FEATURE_HOSTFS)
        HOSTFS_LOG("[NF] GET_ID(\"%s\") -> 0x%08X drive_bits=0x%08X\n",
                   name, NF_ID(i), hostfs_drive_bits());
      return NF_ID(i);
    }
  }

  if (strcasecmp(name, "ETHERNET") == 0)
    fprintf(stderr, "[NF] GET_ID(\"%s\") -> 0 (not found)\n", name);
  if (strcasecmp(name, "HOSTFS") == 0)
    HOSTFS_LOG("[NF] GET_ID(\"%s\") -> 0 (not found)\n", name);
  return 0;
}

static uae_u32 nf_call_name(uaecptr params)
{
  static const char name[] = "PiStorm Atari JIT";
  uaecptr buffer = nf_get_param(params, 0);
  uae_u32 len = nf_get_param(params, 1);

  nf_write_string(buffer, len, name);
  return (uae_u32)strlen(name);
}

static uae_u32 nf_call_stderr(uaecptr params)
{
  char text[256];
  uaecptr text_ptr = nf_get_param(params, 0);
  static bool at_line_start = true;

  nf_read_string(text_ptr, text, sizeof(text));

  for (const char *p = text; *p; p++) {
    if (at_line_start) {
      fputs("[NF_STDERR] ", stderr);
      at_line_start = false;
    }

    fputc(*p, stderr);
    if (*p == '\n' || *p == '\r')
      at_line_start = true;
  }

  fflush(stderr);
  return 0;
}

static uae_u32 nfeth_get_text_param(uaecptr params, const char *text)
{
  uaecptr buffer = nf_get_param(params, 1);
  uae_u32 len = nf_get_param(params, 2);

  nf_write_string(buffer, len, text);
  return (uae_u32)strlen(text);
}

static void hostdos_attach(void);  /* HOSTDOS glue, further down */

extern "C" void atari_natfeat_set_config(const atari_natfeat_config_t *config)
{
  hostfs_close_all_files();
  hostfs_close_all_dirs();
  memset(&g_nf_config, 0, sizeof(g_nf_config));
  memset(g_hostfs_mounts, 0, sizeof(g_hostfs_mounts));
  hostfs_nodes_reset();
  memset(g_hostfs_dirs, 0, sizeof(g_hostfs_dirs));
  memset(g_hostfs_files, 0, sizeof(g_hostfs_files));
  g_hostfs_next_cookie = 1;
  g_hostfs_next_dir_id = 1;
  g_hostfs_next_file_id = 1;
  if (config)
    g_nf_config = *config;
  hostdos_attach();
}

static const char *nfeth_config_text(const char *name, const char *configured, const char *fallback)
{
  const char *value = getenv(name);
  if (value && value[0])
    return value;
  return configured && configured[0] ? configured : fallback;
}

static bool nfeth_debug_enabled(void)
{
  if (pst_dbg_net)
    return true;
  return g_nf_config.debug;
}

static uae_u32 nfeth_interrupt_level(void)
{
  const char *value = getenv("PISTORM_NET_IRQ_LEVEL");
  char *end = NULL;
  unsigned long level;

  if (!value || !value[0]) {
    if (g_nf_config.irq_level == 2 || g_nf_config.irq_level == 4 || g_nf_config.irq_level == 6)
      return g_nf_config.irq_level;
    return NFETH_DEFAULT_INTERRUPT_LEVEL;
  }

  level = strtoul(value, &end, 0);
  if (*end || (level != 2 && level != 4 && level != 6)) {
    fprintf(stderr, "[NF] ignoring invalid PISTORM_NET_IRQ_LEVEL '%s'\n", value);
    return NFETH_DEFAULT_INTERRUPT_LEVEL;
  }

  return (uae_u32)level;
}

static uae_u32 nf_call_ethernet(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case NFETH_GET_VERSION:
      NFETH_LOG("[NF] ETHERNET.GET_VERSION -> %u\n", NFETH_NFAPI_VERSION);
      return NFETH_NFAPI_VERSION;

    case NFETH_XIF_INTLEVEL:
    {
      uae_u32 level = nfeth_interrupt_level();
      NFETH_LOG("[NF] ETHERNET.XIF_INTLEVEL -> %u\n", level);
      return level;
    }

    case NFETH_XIF_IRQ:
    {
      uae_u32 mask = nf_get_param(params, 0);
      uae_u32 pending;
      if (mask)
        pistorm_net_ack_rx(mask);
      pending = pistorm_net_rx_pending_mask();
      if (nfeth_debug_enabled() && (mask || pending))
        fprintf(stderr, "[NF] ETHERNET.XIF_IRQ ack=0x%02X -> pending=0x%02X\n",
                mask, pending);
      return pending;
    }

    case NFETH_XIF_START:
      NFETH_LOG("[NF] ETHERNET.XIF_START eth%u -> %d\n",
              nf_get_param(params, 0), pistorm_net_link_up() ? 0 : -15);
      return pistorm_net_link_up() ? 0 : (uae_u32)-15; /* TOS_EUNDEV */

    case NFETH_XIF_STOP:
      NFETH_LOG("[NF] ETHERNET.XIF_STOP eth%u -> 0\n", nf_get_param(params, 0));
      return 0;

    case NFETH_XIF_READLENGTH:
    {
      uae_u32 len = pistorm_net_rx_length();
      if (nfeth_debug_enabled() && len)
        NFETH_LOG("[NF] ETHERNET.XIF_READLENGTH eth%u -> %u\n",
                nf_get_param(params, 0), len);
      return len;
    }

    case NFETH_XIF_READBLOCK:
    {
      uae_u32 len = nf_get_param(params, 2);
      uae_u8 frame[PISTORM_NET_FRAME_MAX];
      uae_u32 copied = pistorm_net_read_frame(frame, len);
      nf_write_buffer(nf_get_param(params, 1), frame, copied);
      if (nfeth_debug_enabled())
        fprintf(stderr, "[NF] ETHERNET.XIF_READBLOCK eth%u len=%u -> %u\n",
                nf_get_param(params, 0), len, copied);
      return copied;
    }

    case NFETH_XIF_WRITEBLOCK:
    {
      uae_u32 len = nf_get_param(params, 2);
      uae_u8 frame[PISTORM_NET_FRAME_MAX];
      if (len > PISTORM_NET_FRAME_MAX)
        return (uae_u32)-1;
      for (uae_u32 i = 0; i < len; i++)
        frame[i] = nf_read_byte(nf_get_param(params, 1) + i);
      int rc = pistorm_net_write_frame(frame, len);
      if (nfeth_debug_enabled() || rc != 0)
        NFETH_LOG("[NF] ETHERNET.XIF_WRITEBLOCK eth%u len=%u -> %d\n",
                nf_get_param(params, 0), len, rc);
      return rc == 0 ? 0 : (uae_u32)-1;
    }

    case NFETH_XIF_GET_MAC:
    {
      uae_u8 mac[6];
      uae_u32 len = nf_get_param(params, 2);
      if (!pistorm_net_is_enabled() || nf_get_param(params, 0) != 0 || len == 0) {
        NFETH_LOG("[NF] ETHERNET.GET_MAC eth%u len=%u -> 0\n",
                nf_get_param(params, 0), len);
        return 0;
      }
      pistorm_net_get_mac(mac);
      nf_write_buffer(nf_get_param(params, 1), mac, len < sizeof(mac) ? len : sizeof(mac));
      NFETH_LOG("[NF] ETHERNET.GET_MAC eth%u len=%u -> %02X:%02X:%02X:%02X:%02X:%02X\n",
              nf_get_param(params, 0), len, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      return 1;
    }

    case NFETH_XIF_GET_IPHOST:
      return nfeth_get_text_param(params,
                                  nfeth_config_text("PISTORM_NET_IP_HOST",
                                                    g_nf_config.ip_host,
                                                    "10.0.2.2"));

    case NFETH_XIF_GET_IPATARI:
      return nfeth_get_text_param(params,
                                  nfeth_config_text("PISTORM_NET_IP_ATARI",
                                                    g_nf_config.ip_atari,
                                                    "10.0.2.15"));

    case NFETH_XIF_GET_NETMASK:
      return nfeth_get_text_param(params,
                                  nfeth_config_text("PISTORM_NET_NETMASK",
                                                    g_nf_config.netmask,
                                                    "255.255.255.0"));
  }

  return (uae_u32)-32; /* TOS_ENOSYS */
}

static bool fvdi_offscreen_pixels_enabled(void)
{
  static int enabled = -1;
  if (enabled < 0) {
    const char *value = getenv("PISTORM_FVDI_OFFSCREEN_PIXELS");
    enabled = value && value[0] && strcmp(value, "0") != 0;
  }
  return enabled != 0;
}

static uae_u32 fvdi_rgb_to_pixel(uae_u32 red, uae_u32 green, uae_u32 blue)
{
  red = (red * 255u + 500u) / 1000u;
  green = (green * 255u + 500u) / 1000u;
  blue = (blue * 255u + 500u) / 1000u;
  if (red > 255u)
    red = 255u;
  if (green > 255u)
    green = 255u;
  if (blue > 255u)
    blue = 255u;

  if (pistorm_fvdi_bpp() == 16)
    return ((red & 0xf8u) << 8) | ((green & 0xfcu) << 3) | (blue >> 3);

  return (red << 16) | (green << 8) | blue;
}

static uint32_t fvdi_bytes_per_pixel(void)
{
  uint32_t bpp = pistorm_fvdi_bpp();
  if (bpp == 8)
    return 1;
  if (bpp == 16)
    return 2;
  if (bpp == 24)
    return 3;
  if (bpp == 32)
    return 4;
  return 0;
}

/* --- MFDB header cache ---------------------------------------------------
 * Every leaf accessor below used to re-read the guest MFDB header: bpp is a
 * word, pixel_bytes calls bpp again, addressable_direct is a long + three
 * words + two bpp reads (~7 guest reads), supported_direct ~9, pixel_addr
 * ~13 - so resolving a single pixel address cost over twenty guest memory
 * accesses, each one a bank-indexed indirect call. In the row fast paths
 * that is ~26 header reads per row, and the two-pass ROP blitter resolves
 * every row twice, so a 1080-row blit re-read the same six fields ~100k
 * times for values that cannot change while it runs.
 *
 * A NatFeat call is a single guest instruction executed on the CPU thread,
 * so nothing can mutate an MFDB header underneath us for its duration. The
 * cache is therefore keyed only on the MFDB address and reset at the top of
 * every fVDI call. Three distinct MFDBs per call (source, destination, the
 * workstation's screen MFDB) is the practical maximum; a fourth falls back
 * to an uncached parse rather than evicting.
 *
 * Values are byte-identical to what the old accessors computed. */
typedef struct fvdi_mfdb_info {
  uaecptr mfdb;
  uae_u32 base;
  uint32_t width;
  uint32_t height;
  uint32_t wdwidth;
  uint32_t standard;
  uint32_t bpp;
  uint32_t pixel_bytes;
  uint32_t row_bytes;
  bool screen;
  bool addressable;
  bool planar;        /* 8bpp screen mode: interleaved 8-plane memory MFDB */
  bool stdfmt;        /* VDI standard format (fd_stand != 0): one plane after
                       * another, each wdwidth words wide, leftmost pixel in
                       * bit 15; 1-8 planes on an 8bpp screen */
  uint32_t plane_bytes;   /* stdfmt: bytes from one plane to the next */
} fvdi_mfdb_info_t;

#define FVDI_MFDB_CACHE_SLOTS 4
static fvdi_mfdb_info_t g_fvdi_mfdb_cache[FVDI_MFDB_CACHE_SLOTS];
static unsigned g_fvdi_mfdb_cache_used;

static void fvdi_mfdb_cache_reset(void)
{
  g_fvdi_mfdb_cache_used = 0;
}

static void fvdi_mfdb_parse(uaecptr mfdb, fvdi_mfdb_info_t *out)
{
  out->mfdb = mfdb;
  out->base = nf_read_long(mfdb + 0);
  out->width = nf_read_word(mfdb + 4);
  out->height = nf_read_word(mfdb + 6);
  out->wdwidth = nf_read_word(mfdb + 8);
  out->standard = nf_read_word(mfdb + 10);

  uint32_t bpp = nf_read_word(mfdb + 12);
  if (bpp == 15)
    bpp = 16;
  if (!bpp)
    bpp = pistorm_fvdi_bpp();
  out->bpp = bpp;

  out->pixel_bytes = (bpp == 16) ? 2u : (bpp == 24) ? 3u : (bpp == 32) ? 4u : 0u;
  out->row_bytes = out->wdwidth * 2u * bpp;
  out->screen = (out->base == 0 || out->base == pistorm_fvdi_fb_base());

  /* 8bpp: the SCREEN is host chunky (one index byte per pixel), but a
   * device-format memory MFDB is Atari interleaved bitplanes - aranym.sys
   * declares its 8-bit mode "interleaved" (format 0), and ARAnyM converts
   * bitplane<->chunky on every screen<->memory transfer. Such an MFDB has no
   * pixel_bytes (every byte-row fast path declines) and is served per pixel
   * by the planar accessors in fvdi_mfdb_get/put_pixel. */
  out->planar = false;
  if (bpp == 8) {
    if (out->screen)
      out->pixel_bytes = 1u;
    else if (pistorm_fvdi_bpp() == 8 && out->standard == 0) {
      /* The device format follows the guest driver's 8-bit mode entry:
       * stock aranym.sys says interleaved, the patched one (flags CHUNKY,
       * format 2 - so vq_scrninfo reports 8-bit packed) says chunky.
       * Chunky is the default; PISTORM_FVDI8_PLANAR=1 for a stock driver. */
      static int planar_env = -1;
      if (planar_env < 0) {
        const char *e = getenv("PISTORM_FVDI8_PLANAR");
        planar_env = (e && *e == '1');
      }
      if (planar_env)
        out->planar = true;
      else
        out->pixel_bytes = 1u;
    }
  }

  /* VDI standard format (fd_stand != 0). The EmuTOS AES saves the screen
   * under a drop-down menu into one of these (8 planes, one after another)
   * and restores it when the menu closes. Served plane-row-wise by
   * fvdi_std_rows() and per pixel by fvdi_std_get/put. Only meaningful on
   * a palette (8bpp) screen, where a pixel is its index. */
  out->stdfmt = false;
  out->plane_bytes = 0;
  if (!out->screen && out->standard != 0 && pistorm_fvdi_bpp() == 8 &&
      bpp >= 1 && bpp <= 8) {
    out->stdfmt = true;
    out->planar = false;
    out->pixel_bytes = 0;
    out->row_bytes = out->wdwidth * 2u;              /* one plane's row */
    out->plane_bytes = out->row_bytes * out->height;
  }

  /* On a true-colour screen fd_stand means nothing to a raster copy: the
   * VDI's vro_cpyfm treats every memory MFDB as device format, and only
   * vr_trnfm (fVDI's own 68k code here) reads the flag. XaAES saves the
   * screen under a drop-down menu into a 16-plane MFDB with fd_stand = 1
   * and restores it from there; declining it as "standard format" left
   * both copies undone and the menu closed onto black. Same depth as the
   * screen: device format, chunky like the screen. */
  if (!out->screen && out->standard != 0 && !out->stdfmt &&
      pistorm_fvdi_bpp() != 8 && bpp == pistorm_fvdi_bpp() && out->pixel_bytes)
    out->standard = 0;

  out->addressable =
      out->screen ||
      (out->stdfmt && out->base && out->width && out->height &&
       out->wdwidth * 16u >= out->width) ||
      (out->base && out->width && out->height && out->wdwidth &&
       out->pixel_bytes && (bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32) &&
       out->row_bytes >= out->width * out->pixel_bytes) ||
      (out->planar && out->base && out->width && out->height &&
       out->wdwidth * 16u >= out->width);
}

/* NULL for the screen (mfdb == 0); never NULL otherwise. */
static const fvdi_mfdb_info_t *fvdi_mfdb_info(uaecptr mfdb)
{
  static fvdi_mfdb_info_t scratch;

  if (!mfdb)
    return NULL;

  for (unsigned i = 0; i < g_fvdi_mfdb_cache_used; i++) {
    if (g_fvdi_mfdb_cache[i].mfdb == mfdb)
      return &g_fvdi_mfdb_cache[i];
  }

  if (g_fvdi_mfdb_cache_used < FVDI_MFDB_CACHE_SLOTS) {
    fvdi_mfdb_info_t *slot = &g_fvdi_mfdb_cache[g_fvdi_mfdb_cache_used++];
    fvdi_mfdb_parse(mfdb, slot);
    return slot;
  }

  fvdi_mfdb_parse(mfdb, &scratch);
  return &scratch;
}

static bool fvdi_mfdb_is_screen(uaecptr mfdb)
{
  const fvdi_mfdb_info_t *info = fvdi_mfdb_info(mfdb);
  return !info || info->screen;
}

/* --- Destination redirection for fill / line / polygon -------------------
 * fVDI passes the destination for these operations inside the workstation
 * (vwk->real_address->screen.mfdb, offsets from ARAnyM src/natfeat/nfvdi.h)
 * rather than as an argument. The renderers below were written against the
 * visible framebuffer only, so drawing aimed at an off-screen bitmap
 * (v_opnbm - e.g. the GEM port of Elite renders its 3D view that way) was
 * painted onto the screen at 0,0, detached from the window, and the window
 * itself was blitted from a buffer nothing had drawn into.
 *
 * g_fvdi_dest_mfdb is 0 for the screen, in which case every path below is
 * bit-identical to before. When set, the leaf pixel accessors redirect into
 * the MFDB and dirty-rect marking is suppressed (an off-screen bitmap has
 * nothing to present). */
#define FVDI_VWK_REAL_ADDRESS 0
#define FVDI_WK_SCREEN_MFDB   24

static uaecptr g_fvdi_dest_mfdb = 0;
static int32_t g_fvdi_dest_w = 0;
static int32_t g_fvdi_dest_h = 0;

static int32_t fvdi_dest_width(void)
{
  return g_fvdi_dest_mfdb ? g_fvdi_dest_w : (int32_t)pistorm_fvdi_width();
}

static int32_t fvdi_dest_height(void)
{
  return g_fvdi_dest_mfdb ? g_fvdi_dest_h : (int32_t)pistorm_fvdi_height();
}


/* (fvdi_mfdb_bpp() / fvdi_mfdb_addressable_direct() are gone: every caller
 * now reads ->bpp / ->addressable straight off the cached header.) */

static uint32_t fvdi_mfdb_pixel_bytes(uaecptr mfdb)
{
  const fvdi_mfdb_info_t *info = fvdi_mfdb_info(mfdb);
  if (info)
    return info->pixel_bytes;
  return fvdi_bytes_per_pixel();
}

static bool fvdi_mfdb_supported_direct(uaecptr mfdb)
{
  const fvdi_mfdb_info_t *info = fvdi_mfdb_info(mfdb);
  if (!info)
    return true;
  if (!info->addressable)
    return false;
  if (info->screen)
    return true;
  return info->standard == 0 || info->stdfmt;
}

/* Row base address for a directly addressable MFDB, or 0. Callers that walk
 * a row want this once instead of per pixel. */
static uaecptr fvdi_mfdb_row_addr(const fvdi_mfdb_info_t *info, int32_t y)
{
  if (!info || y < 0 || !info->addressable ||
      !info->base || !info->width || !info->height || !info->wdwidth ||
      !info->pixel_bytes || (uint32_t)y >= info->height)
    return 0;
  return info->base + (uaecptr)y * info->row_bytes;
}

static uaecptr fvdi_mfdb_pixel_addr(uaecptr mfdb, int32_t x, int32_t y)
{
  const fvdi_mfdb_info_t *info = fvdi_mfdb_info(mfdb);
  if (!info || x < 0 || (uint32_t)x >= info->width)
    return 0;

  uaecptr row = fvdi_mfdb_row_addr(info, y);
  if (!row)
    return 0;

  return row + (uaecptr)x * info->pixel_bytes;
}

/* Interleaved 8-plane MFDB pixel (8bpp mode only - see fvdi_mfdb_parse):
 * each 16-pixel group of a row is 8 consecutive words, plane 0 first, the
 * leftmost pixel in bit 15. Same layout ARAnyM's bitplaneToChunky reads. */
static uaecptr fvdi_planar_group(const fvdi_mfdb_info_t *info,
                                 int32_t x, int32_t y)
{
  if (x < 0 || y < 0 || (uint32_t)x >= info->width ||
      (uint32_t)y >= info->height)
    return 0;
  return info->base + (uaecptr)y * info->row_bytes +
         (uaecptr)((uint32_t)x >> 4) * 16u;
}

static uint32_t fvdi_planar_get(const fvdi_mfdb_info_t *info,
                                int32_t x, int32_t y)
{
  const uaecptr g = fvdi_planar_group(info, x, y);
  if (!g)
    return 0;
  const unsigned bit = 15u - ((unsigned)x & 15u);
  uint32_t v = 0;
  for (unsigned p = 0; p < 8; p++)
    v |= (uint32_t)((nf_read_word(g + p * 2u) >> bit) & 1u) << p;
  return v;
}

static bool fvdi_planar_put(const fvdi_mfdb_info_t *info,
                            int32_t x, int32_t y, uint32_t colour)
{
  const uaecptr g = fvdi_planar_group(info, x, y);
  if (!g)
    return false;
  const uint16_t m = (uint16_t)(0x8000u >> ((unsigned)x & 15u));
  for (unsigned p = 0; p < 8; p++) {
    const uint16_t w = (uint16_t)nf_read_word(g + p * 2u);
    const uint16_t n = ((colour >> p) & 1u) ? (uint16_t)(w | m)
                                            : (uint16_t)(w & ~m);
    if (n != w)
      nf_write_word(g + p * 2u, n);
  }
  return true;
}

/* Standard-format MFDB pixel: plane p of pixel (x, y) is bit (15 - x%16)
 * of word x/16 in row y of plane p. */
static uaecptr fvdi_std_word(const fvdi_mfdb_info_t *info, unsigned p,
                             int32_t x, int32_t y)
{
  if (x < 0 || y < 0 || (uint32_t)x >= info->width ||
      (uint32_t)y >= info->height)
    return 0;
  return info->base + (uaecptr)p * info->plane_bytes +
         (uaecptr)y * info->row_bytes + (uaecptr)((uint32_t)x >> 4) * 2u;
}

static uint32_t fvdi_std_get(const fvdi_mfdb_info_t *info, int32_t x, int32_t y)
{
  const unsigned bit = 15u - ((unsigned)x & 15u);
  uint32_t v = 0;
  for (unsigned p = 0; p < info->bpp; p++) {
    const uaecptr a = fvdi_std_word(info, p, x, y);
    if (!a)
      return 0;
    v |= (uint32_t)((nf_read_word(a) >> bit) & 1u) << p;
  }
  return v;
}

static bool fvdi_std_put(const fvdi_mfdb_info_t *info, int32_t x, int32_t y,
                         uint32_t colour)
{
  const uint16_t m = (uint16_t)(0x8000u >> ((unsigned)x & 15u));
  for (unsigned p = 0; p < info->bpp; p++) {
    const uaecptr a = fvdi_std_word(info, p, x, y);
    if (!a)
      return false;
    const uint16_t w = (uint16_t)nf_read_word(a);
    const uint16_t n = ((colour >> p) & 1u) ? (uint16_t)(w | m)
                                            : (uint16_t)(w & ~m);
    if (n != w)
      nf_write_word(a, n);
  }
  return true;
}

static uint32_t fvdi_mfdb_get_pixel(uaecptr mfdb, int32_t x, int32_t y)
{
  if (!fvdi_mfdb_supported_direct(mfdb))
    return 0;
  {
    const fvdi_mfdb_info_t *pi = fvdi_mfdb_info(mfdb);
    if (pi && pi->planar)
      return fvdi_planar_get(pi, x, y);
    if (pi && pi->stdfmt)
      return fvdi_std_get(pi, x, y);
  }

  uaecptr addr = fvdi_mfdb_pixel_addr(mfdb, x, y);
  uint32_t bytes = fvdi_mfdb_pixel_bytes(mfdb);

  if (!addr)
    return 0;
  if (bytes == 1)
    return nf_read_byte(addr);
  if (bytes == 2)
    return nf_read_word(addr);
  if (bytes == 3)
    return ((uint32_t)nf_read_byte(addr + 2) << 16) |
           ((uint32_t)nf_read_byte(addr + 1) << 8) |
           (uint32_t)nf_read_byte(addr);
  if (bytes == 4)
    return nf_read_long(addr);
  return 0;
}

static uint32_t fvdi_mfdb_get_pixel_nf(uaecptr mfdb, int32_t x, int32_t y)
{
  if (!fvdi_offscreen_pixels_enabled())
    return 0;
  return fvdi_mfdb_get_pixel(mfdb, x, y);
}

static bool fvdi_mfdb_put_pixel(uaecptr mfdb, int32_t x, int32_t y, uint32_t colour)
{
  if (!fvdi_mfdb_supported_direct(mfdb))
    return false;
  {
    const fvdi_mfdb_info_t *pi = fvdi_mfdb_info(mfdb);
    if (pi && pi->planar)
      return fvdi_planar_put(pi, x, y, colour);
    if (pi && pi->stdfmt)
      return fvdi_std_put(pi, x, y, colour);
  }
  uaecptr addr = fvdi_mfdb_pixel_addr(mfdb, x, y);
  uint32_t bytes = fvdi_mfdb_pixel_bytes(mfdb);

  if (!addr)
    return false;
  if (bytes == 1) {
    nf_write_byte(addr, (uae_u8)colour);
    return true;
  }
  if (bytes == 2) {
    nf_write_word(addr, (uae_u16)colour);
    return true;
  }
  if (bytes == 3) {
    nf_write_byte(addr, (uae_u8)colour);
    nf_write_byte(addr + 1, (uae_u8)(colour >> 8));
    nf_write_byte(addr + 2, (uae_u8)(colour >> 16));
    return true;
  }
  if (bytes == 4) {
    nf_write_long(addr, colour);
    return true;
  }
  return false;
}

static bool fvdi_mfdb_put_pixel_nf(uaecptr mfdb, int32_t x, int32_t y, uint32_t colour)
{
  if (!fvdi_offscreen_pixels_enabled())
    return false;
  return fvdi_mfdb_put_pixel(mfdb, x, y, colour);
}

static bool fvdi_xy_in_bounds(int32_t x, int32_t y);
static uint32_t fvdi_get_raw_pixel(int32_t x, int32_t y);
static void fvdi_put_raw_pixel_marked(int32_t x, int32_t y, uint32_t colour, bool mark);
static void fvdi_note_screen_span(int32_t x, int32_t y, int32_t w);

static uint32_t fvdi_target_get_pixel(uaecptr mfdb, int32_t x, int32_t y)
{
  return fvdi_mfdb_is_screen(mfdb) ? fvdi_get_raw_pixel(x, y)
                                  : fvdi_mfdb_get_pixel(mfdb, x, y);
}

static bool fvdi_target_put_pixel(uaecptr mfdb, int32_t x, int32_t y,
                                  uint32_t colour, bool mark)
{
  if (!fvdi_mfdb_is_screen(mfdb))
    return fvdi_mfdb_put_pixel(mfdb, x, y, colour);

  if (!fvdi_xy_in_bounds(x, y))
    return false;
  fvdi_put_raw_pixel_marked(x, y, colour, mark);
  return true;
}

static bool fvdi_target_bounds(uaecptr mfdb, int32_t *w, int32_t *h)
{
  if (fvdi_mfdb_is_screen(mfdb)) {
    *w = (int32_t)pistorm_fvdi_width();
    *h = (int32_t)pistorm_fvdi_height();
    return *w > 0 && *h > 0;
  }

  if (!fvdi_mfdb_supported_direct(mfdb))
    return false;

  *w = (int32_t)nf_read_word(mfdb + 4);
  *h = (int32_t)nf_read_word(mfdb + 6);
  return *w > 0 && *h > 0;
}

static uint8_t *fvdi_screen_span_ptr(int32_t x, int32_t y, int32_t w)
{
  uint32_t bytes = fvdi_bytes_per_pixel();
  if (bytes == 0 || w <= 0 || x < 0 || y < 0 ||
      (uint32_t)(x + w) > pistorm_fvdi_width() ||
      (uint32_t)y >= pistorm_fvdi_height())
    return NULL;
  return pistorm_fvdi_fb_ptr() +
         ((size_t)(uint32_t)y * pistorm_fvdi_width() + (uint32_t)x) * bytes;
}

/* Host pointer to a horizontal run of the *current fill/line/polygon
 * destination* - the framebuffer normally, the redirected off-screen MFDB
 * when g_fvdi_dest_mfdb is armed. NULL when the run is not directly
 * addressable (ST-RAM MFDB, 24bpp, out of bounds), in which case callers
 * must use the per-pixel path.
 *
 * This exists because the fill fast paths used fvdi_screen_span_ptr(), which
 * has no g_fvdi_dest_mfdb check. With the redirection armed (v_opnbm - the
 * GEM Elite case the redirection was added for) a solid fill wrote row 0
 * into the bitmap via fvdi_fill_solid_span() and then memcpy'd *screen*
 * content over rows 1..h-1 of the visible framebuffer; the patterned row
 * path painted the whole rect onto the screen instead of the bitmap. Dirty
 * marking is suppressed while redirected, so the damage was not even
 * presented until something else touched those rows. */
static uint8_t *fvdi_dest_span_ptr(int32_t x, int32_t y, int32_t w,
                                   uint32_t *bytes_out)
{
  if (w <= 0)
    return NULL;

  if (!g_fvdi_dest_mfdb) {
    uint32_t bytes = fvdi_bytes_per_pixel();
    uint8_t *p = fvdi_screen_span_ptr(x, y, w);
    if (!p || (bytes != 1 && bytes != 2 && bytes != 4))
      return NULL;
    if (bytes_out)
      *bytes_out = bytes;
    return p;
  }

  const uint32_t mb = fvdi_mfdb_pixel_bytes(g_fvdi_dest_mfdb);
  if ((mb != 1 && mb != 2 && mb != 4) ||
      !fvdi_mfdb_supported_direct(g_fvdi_dest_mfdb))
    return NULL;

  const uaecptr a0 = fvdi_mfdb_pixel_addr(g_fvdi_dest_mfdb, x, y);
  const uaecptr a1 = fvdi_mfdb_pixel_addr(g_fvdi_dest_mfdb, x + w - 1, y);
  uae_u8 *rp;
  if (!a0 || !a1 || a1 != a0 + (uaecptr)(w - 1) * mb || a0 < NF_ST_RAM_SIZE ||
      !nf_host_ram_ptr(a0, (uint32_t)((size_t)w * mb), &rp))
    return NULL;

  if (bytes_out)
    *bytes_out = mb;
  return rp;
}

static bool fvdi_screen_copy_rows(int32_t src_x, int32_t src_y,
                                  int32_t dst_x, int32_t dst_y,
                                  int32_t w, int32_t h)
{
  uint32_t bytes = fvdi_bytes_per_pixel();
  if (bytes == 0 || w <= 0 || h <= 0)
    return false;

  if (dst_y > src_y) {
    for (int32_t yy = h - 1; yy >= 0; yy--) {
      uint8_t *src = fvdi_screen_span_ptr(src_x, src_y + yy, w);
      uint8_t *dst = fvdi_screen_span_ptr(dst_x, dst_y + yy, w);
      if (!src || !dst)
        return false;
      memmove(dst, src, (size_t)w * bytes);
      fvdi_note_screen_span(dst_x, dst_y + yy, w);
    }
  } else {
    for (int32_t yy = 0; yy < h; yy++) {
      uint8_t *src = fvdi_screen_span_ptr(src_x, src_y + yy, w);
      uint8_t *dst = fvdi_screen_span_ptr(dst_x, dst_y + yy, w);
      if (!src || !dst)
        return false;
      memmove(dst, src, (size_t)w * bytes);
      fvdi_note_screen_span(dst_x, dst_y + yy, w);
    }
  }

  return true;
}

static bool fvdi_xy_in_bounds(int32_t x, int32_t y)
{
  if (g_fvdi_dest_mfdb)
    return x >= 0 && y >= 0 && x < g_fvdi_dest_w && y < g_fvdi_dest_h;
  return x >= 0 && y >= 0 &&
         (uint32_t)x < pistorm_fvdi_width() &&
         (uint32_t)y < pistorm_fvdi_height();
}

static uint8_t *fvdi_pixel_ptr(int32_t x, int32_t y)
{
  uint32_t w = pistorm_fvdi_width();
  uint32_t h = pistorm_fvdi_height();
  uint32_t bytes = fvdi_bytes_per_pixel();
  uint8_t *fb = pistorm_fvdi_fb_ptr();

  if (!fb || bytes == 0 || x < 0 || y < 0 || (uint32_t)x >= w || (uint32_t)y >= h)
    return NULL;

  return fb + ((size_t)(uint32_t)y * w + (uint32_t)x) * bytes;
}

static void fvdi_put_raw_pixel_marked(int32_t x, int32_t y, uint32_t colour, bool mark)
{
  if (g_fvdi_dest_mfdb) {
    fvdi_mfdb_put_pixel(g_fvdi_dest_mfdb, x, y, colour);
    return;
  }

  uint8_t *p = fvdi_pixel_ptr(x, y);
  uint32_t bytes = fvdi_bytes_per_pixel();
  if (!p)
    return;

  if (bytes == 1) {
    p[0] = (uint8_t)colour;
  } else if (bytes == 2) {
    p[0] = (uint8_t)(colour >> 8);
    p[1] = (uint8_t)colour;
  } else {
    p[0] = (uint8_t)(colour >> 24);
    p[1] = (uint8_t)(colour >> 16);
    p[2] = (uint8_t)(colour >> 8);
    p[3] = (uint8_t)colour;
  }
  if (mark)
    pistorm_fvdi_note_host_write(((uint32_t)y * pistorm_fvdi_width() + (uint32_t)x) * bytes,
                                 bytes);
}

static void fvdi_put_raw_pixel(int32_t x, int32_t y, uint32_t colour)
{
  fvdi_put_raw_pixel_marked(x, y, colour, true);
}

static void fvdi_note_screen_span(int32_t x, int32_t y, int32_t w)
{
  if (g_fvdi_dest_mfdb)
    return;
  uint32_t bytes = fvdi_bytes_per_pixel();
  if (bytes == 0 || w <= 0 || x < 0 || y < 0)
    return;
  pistorm_fvdi_note_host_write(((uint32_t)y * pistorm_fvdi_width() + (uint32_t)x) * bytes,
                               (uint32_t)w * bytes);
}

/* Guest pixels are stored big-endian in host memory, so a whole pixel can be
 * written with one store of the byte-swapped value. Alignment is not
 * guaranteed (an MFDB base only has to be word aligned, and 24bpp rows make
 * odd strides possible), hence the aligned(1) typedefs - AArch64 handles
 * unaligned stores to normal memory natively and the compiler still
 * auto-vectorises these loops. */
typedef uint16_t fvdi_u16_una __attribute__((aligned(1), may_alias));
typedef uint32_t fvdi_u32_una __attribute__((aligned(1), may_alias));

static inline void fvdi_store_px(uint8_t *p, uint32_t bytes, uint32_t colour)
{
  if (bytes == 1)
    *p = (uint8_t)colour;
  else if (bytes == 2)
    *(fvdi_u16_una *)p = (uint16_t)__builtin_bswap16((uint16_t)colour);
  else
    *(fvdi_u32_una *)p = __builtin_bswap32(colour);
}

static inline uint32_t fvdi_load_px(const uint8_t *p, uint32_t bytes)
{
  if (bytes == 1)
    return *p;
  if (bytes == 2)
    return __builtin_bswap16(*(const fvdi_u16_una *)p);
  return __builtin_bswap32(*(const fvdi_u32_una *)p);
}

/* Fill a run of one row with a constant colour, through a host pointer when
 * the run is directly addressable. The stores are whole-pixel and uniform,
 * so -O3 turns both loops into NEON stores; the old byte-at-a-time version
 * defeated vectorisation entirely. */
static void fvdi_fill_solid_span_ptr(uint8_t *p, uint32_t bytes, int32_t w,
                                     uint32_t colour)
{
  if (bytes == 1) {
    memset(p, (int)(colour & 0xffu), (size_t)w);
  } else if (bytes == 2) {
    fvdi_u16_una *q = (fvdi_u16_una *)p;
    const uint16_t v = (uint16_t)__builtin_bswap16((uint16_t)colour);
    for (int32_t i = 0; i < w; i++)
      q[i] = v;
  } else {
    fvdi_u32_una *q = (fvdi_u32_una *)p;
    const uint32_t v = __builtin_bswap32(colour);
    for (int32_t i = 0; i < w; i++)
      q[i] = v;
  }
}

static void fvdi_fill_solid_span(int32_t x, int32_t y, int32_t w, uint32_t colour)
{
  if (w <= 0)
    return;

  uint32_t bytes = 0;
  uint8_t *p = fvdi_dest_span_ptr(x, y, w, &bytes);
  if (p) {
    fvdi_fill_solid_span_ptr(p, bytes, w, colour);
    fvdi_note_screen_span(x, y, w);
    return;
  }

  if (g_fvdi_dest_mfdb) {
    for (int32_t i = 0; i < w; i++)
      fvdi_mfdb_put_pixel(g_fvdi_dest_mfdb, x + i, y, colour);
    return;
  }

  /* Screen, but not a directly addressable run (24bpp / clipped away). */
  for (int32_t i = 0; i < w; i++)
    fvdi_put_raw_pixel_marked(x + i, y, colour, false);
  fvdi_note_screen_span(x, y, w);
}

static uint32_t fvdi_get_raw_pixel(int32_t x, int32_t y)
{
  if (g_fvdi_dest_mfdb)
    return fvdi_mfdb_get_pixel(g_fvdi_dest_mfdb, x, y);

  uint8_t *p = fvdi_pixel_ptr(x, y);
  if (!p)
    return 0;

  if (pistorm_fvdi_bpp() == 8)
    return p[0];
  if (pistorm_fvdi_bpp() == 16)
    return ((uint32_t)p[0] << 8) | p[1];

  return ((uint32_t)p[0] << 24) |
         ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) |
         p[3];
}

static uint32_t fvdi_apply_logic(uint32_t dst, uint32_t fg, uint32_t bg,
                                 uint16_t pattern, int x, unsigned mode)
{
  bool bit = (pattern & (1u << (x & 0x0f))) != 0;

  switch (mode) {
    case 1: /* MD_REPLACE */
      return bit ? fg : bg;
    case 2: /* MD_TRANS */
      return bit ? fg : dst;
    case 3: /* MD_XOR */
      return bit ? ~dst : dst;
    case 4: /* MD_ERASE */
      return bit ? dst : fg;
  }

  return bit ? fg : bg;
}

static uint32_t fvdi_apply_mono_logic(uint32_t dst, uint32_t fg, uint32_t bg,
                                      uint16_t pattern, unsigned mode)
{
  bool bit = pattern != 0;

  switch (mode) {
    case 1: /* MD_REPLACE */
      return bit ? fg : bg;
    case 2: /* MD_TRANS */
      return bit ? fg : dst;
    case 3: /* MD_XOR */
      return bit ? ~dst : dst;
    case 4: /* MD_ERASE */
      return bit ? dst : bg;
  }

  return bit ? fg : bg;
}

static uint16_t fvdi_pattern_word(uaecptr pattern, unsigned y)
{
  return pattern ? nf_read_word(pattern + (uaecptr)((y & 0x0f) * 2u)) : 0xffffu;
}

static uae_u32 fvdi_fill_rect(int32_t x, int32_t y, int32_t w, int32_t h,
                              uaecptr pattern, uint32_t fg, uint32_t bg,
                              unsigned mode)
{
  if (w <= 0 || h <= 0)
    return 1;

  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > fvdi_dest_width())
    w = fvdi_dest_width() - x;
  if (y + h > fvdi_dest_height())
    h = fvdi_dest_height() - y;
  if (w <= 0 || h <= 0)
    return 1;

  if (!pattern && (mode == 1 || mode == 2)) {
    /* Solid fill via row replication: build the first row once, memcpy the
     * rest (a full-screen 1080p32 fill through the span loop was 7-11ms).
     * fvdi_dest_span_ptr() rather than fvdi_screen_span_ptr() so an armed
     * off-screen redirection stays inside the bitmap - see the comment on
     * fvdi_dest_span_ptr(). */
    uint32_t fbytes = 0;
    fvdi_fill_solid_span(x, y, w, fg);
    const uint8_t *first = fvdi_dest_span_ptr(x, y, w, &fbytes);
    if (first && fbytes) {
      const size_t frow = (size_t)w * fbytes;
      for (int32_t yy = 1; yy < h; yy++) {
        uint8_t *dst = fvdi_dest_span_ptr(x, y + yy, w, NULL);
        if (dst) {
          memcpy(dst, first, frow);
          fvdi_note_screen_span(x, y + yy, w);
        } else {
          fvdi_fill_solid_span(x, y + yy, w, fg);
        }
      }
    } else {
      for (int32_t yy = 1; yy < h; yy++)
        fvdi_fill_solid_span(x, y + yy, w, fg);
    }
    return 1;
  }

  for (int32_t yy = 0; yy < h; yy++) {
    uint16_t pat = fvdi_pattern_word(pattern, (unsigned)(y + yy));
    if (pat == 0xffffu && (mode == 1 || mode == 2)) {
      fvdi_fill_solid_span(x, y + yy, w, fg);
      continue;
    }
    if (pat == 0x0000u && mode == 1) {
      fvdi_fill_solid_span(x, y + yy, w, bg);
      continue;
    }
    /* Row fast path (latency work, phase 2): patterned fills used to run
     * per-pixel through fvdi_get/put_raw_pixel, each call re-deriving
     * fb_ptr/width/bounds -> ~80ns/px, so a ~300x300 dithered fill was a
     * 4-14ms uninterruptible natfeat op (the Boing saturation signature).
     * Same logic on a hoisted row pointer is ~20x faster; per-pixel loop
     * kept below as the fallback. */
    uint32_t rbytes = 0;
    uint8_t *rp = fvdi_dest_span_ptr(x, y + yy, w, &rbytes);
    if (rp) {
      if (mode == 1) {
        /* MD_REPLACE: the destination is never read, and fvdi_apply_logic()
         * indexes the pattern with (x & 0x0f) - so the row is exactly a
         * 16-pixel tile repeated. Build one tile, then replicate it with
         * memcpy (doubling, so the copies grow geometrically). The old loop
         * recomputed the pattern bit and issued a separate store for every
         * pixel of a 1920-pixel row. */
        const int32_t tile = w < 16 ? w : 16;
        for (int32_t xx = 0; xx < tile; xx++) {
          const bool bit = (pat & (1u << ((x + xx) & 0x0f))) != 0;
          fvdi_store_px(rp + (size_t)xx * rbytes, rbytes, bit ? fg : bg);
        }
        int32_t done = tile;
        while (done < w) {
          int32_t n = done;
          if (n > w - done)
            n = w - done;
          memcpy(rp + (size_t)done * rbytes, rp, (size_t)n * rbytes);
          done += n;
        }
      } else {
        for (int32_t xx = 0; xx < w; xx++) {
          uint8_t *pp = rp + (size_t)xx * rbytes;
          uint32_t dst = fvdi_load_px(pp, rbytes);
          fvdi_store_px(pp, rbytes,
                        fvdi_apply_logic(dst, fg, bg, pat, x + xx, mode));
        }
      }
    } else {
      for (int32_t xx = 0; xx < w; xx++) {
        int32_t px = x + xx;
        int32_t py = y + yy;
        uint32_t dst = fvdi_get_raw_pixel(px, py);
        fvdi_put_raw_pixel_marked(px, py,
                                  fvdi_apply_logic(dst, fg, bg, pat, px, mode),
                                  false);
      }
    }
    fvdi_note_screen_span(x, y + yy, w);
  }

  return 1;
}

uint64_t get_time_us(void);
static void fvdi_dump_mfdb_miss(const char *tag, unsigned op,
                                uaecptr src_mfdb, uaecptr dst_mfdb,
                                int32_t w, int32_t h);

/* --- 8-bit chunky (antialiased) expand -----------------------------------
 * fVDI's FreeType module renders every antialiased glyph into an MFDB with
 * standard = 0x0100 (chunky) and bitplanes = 8, where each source byte is a
 * coverage/alpha value, and pushes it through vrt_cpyfm -> EXPAND_AREA
 * (modules/ft2/ft2.c: "This MFDB is only supported by the aranym driver").
 *
 * This backend used to reject that shape by returning 1 - i.e. claiming the
 * operation was done - so with `antialias` enabled in fvdi.sys every
 * antialiased glyph was silently dropped and the text simply did not appear.
 * Returning 0 instead would be no better: fVDI's fallback is _default_expand,
 * a *mono* expander, which would read the coverage bytes as bitmap bits and
 * draw noise.
 *
 * Semantics follow ARAnyM's SoftVdiDriver::expandArea, which builds an
 * alpha surface and lets SDL blend it (out = src*a + dst*(255-a)):
 *
 *   MD_REPLACE  blend(bg,  fg,     a)      - destination not read
 *   MD_TRANS    blend(dst, fg,     a)
 *   MD_XOR      blend(dst, ~dst,   a)
 *   MD_ERASE    blend(dst, bg,     255-a)
 *
 * ARAnyM restricts this to 32bpp screen surfaces; 16bpp is handled here too,
 * blended in the native RGB565 field widths. */
static inline uint32_t fvdi_blend_ch(uint32_t d, uint32_t s, uint32_t a)
{
  const uint32_t t = s * a + d * (255u - a) + 128u;
  return (t + (t >> 8)) >> 8;   /* rounded /255 */
}

static inline uint32_t fvdi_blend_px(uint32_t dst, uint32_t src, uint32_t a,
                                     uint32_t bytes)
{
  if (a == 0)
    return dst;
  if (a >= 255)
    return src;

  /* 8bpp: a palette index cannot be mixed - coverage picks a side */
  if (bytes == 1)
    return (a >= 128u) ? src : dst;

  if (bytes == 2) {
    return (fvdi_blend_ch((dst >> 11) & 0x1fu, (src >> 11) & 0x1fu, a) << 11) |
           (fvdi_blend_ch((dst >> 5) & 0x3fu, (src >> 5) & 0x3fu, a) << 5) |
            fvdi_blend_ch(dst & 0x1fu, src & 0x1fu, a);
  }
  return (fvdi_blend_ch((dst >> 16) & 0xffu, (src >> 16) & 0xffu, a) << 16) |
         (fvdi_blend_ch((dst >> 8) & 0xffu, (src >> 8) & 0xffu, a) << 8) |
          fvdi_blend_ch(dst & 0xffu, src & 0xffu, a);
}

/* Host pointer to one destination row of an expand, or NULL for the
 * per-pixel fallback. Screen rows come straight out of the shadow
 * framebuffer; off-screen MFDBs are host-direct in TT-RAM, while ST-RAM
 * destinations decline because writes there have to go through DMA. */
static uint8_t *fvdi_expand_dst_row(uaecptr dst_mfdb, bool dst_screen,
                                    int32_t dst_x, int32_t row_y, int32_t w,
                                    uint32_t *bytes_io)
{
  if (dst_screen)
    return fvdi_screen_span_ptr(dst_x, row_y, w);

  const uint32_t mb = fvdi_mfdb_pixel_bytes(dst_mfdb);
  if ((mb != 1 && mb != 2 && mb != 4) || !fvdi_mfdb_supported_direct(dst_mfdb))
    return NULL;

  const uaecptr da = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x, row_y);
  const uaecptr de = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x + w - 1, row_y);
  uae_u8 *p;
  if (!da || !de || de != da + (uaecptr)(w - 1) * mb || da < NF_ST_RAM_SIZE ||
      !nf_host_ram_ptr(da, (uint32_t)((size_t)w * mb), &p))
    return NULL;

  *bytes_io = mb;
  return p;
}

static uae_u32 fvdi_expand_chunky_rows(uaecptr dst_mfdb, bool dst_screen,
                                       uint32_t dst_bytes, uaecptr data,
                                       uint32_t pitch, int32_t src_x,
                                       int32_t dst_x, int32_t dst_y,
                                       int32_t w, int32_t h, unsigned mode,
                                       uint32_t fg, uint32_t bg)
{
  for (int32_t yy = 0; yy < h; yy++) {
    uint32_t rb = dst_bytes;
    uint8_t *rp = fvdi_expand_dst_row(dst_mfdb, dst_screen, dst_x, dst_y + yy,
                                      w, &rb);
    const uaecptr srow = data + (uaecptr)yy * pitch + (uaecptr)src_x;

    /* Coverage bytes come from the FreeType glyph buffer in guest RAM; take
     * a host pointer for the row when we can, so the inner loop is not one
     * bank-dispatched guest read per pixel. Reads from ST-RAM through the
     * mirror are fine - only writes have to go via DMA. */
    const uae_u8 *sp = NULL;
    uae_u8 *sq;
    if (nf_host_ram_ptr(srow, (uint32_t)w, &sq))
      sp = sq;

    if (rp && (rb == 1 || rb == 2 || rb == 4)) {
      for (int32_t xx = 0; xx < w; xx++) {
        const uint32_t a = sp ? sp[xx] : nf_read_byte(srow + (uaecptr)xx);
        uint8_t *pp = rp + (size_t)xx * rb;
        uint32_t out;

        switch (mode) {
          case 1: /* MD_REPLACE */
            out = fvdi_blend_px(bg, fg, a, rb);
            break;
          case 3: /* MD_XOR */
            if (!a)
              continue;
            {
              const uint32_t d = fvdi_load_px(pp, rb);
              const uint32_t inv = (rb == 1) ? (~d & 0xffu)
                                 : (rb == 2) ? (~d & 0xffffu) : (~d & 0xffffffu);
              out = fvdi_blend_px(d, inv, a, rb);
            }
            break;
          case 4: /* MD_ERASE */
            if (a >= 255)
              continue;
            out = fvdi_blend_px(fvdi_load_px(pp, rb), bg, 255u - a, rb);
            break;
          case 2: /* MD_TRANS */
          default:
            if (!a)
              continue;
            out = (a >= 255) ? fg : fvdi_blend_px(fvdi_load_px(pp, rb), fg, a, rb);
            break;
        }
        fvdi_store_px(pp, rb, out);
      }
    } else {
      for (int32_t xx = 0; xx < w; xx++) {
        const uint32_t a = sp ? sp[xx] : nf_read_byte(srow + (uaecptr)xx);
        const int32_t px = dst_x + xx;
        const int32_t py = dst_y + yy;
        uint32_t out;

        switch (mode) {
          case 1:
            out = fvdi_blend_px(bg, fg, a, dst_bytes);
            break;
          case 3:
            if (!a)
              continue;
            {
              const uint32_t d = fvdi_target_get_pixel(dst_mfdb, px, py);
              const uint32_t inv =
                  (dst_bytes == 1) ? (~d & 0xffu)
                  : (dst_bytes == 2) ? (~d & 0xffffu) : (~d & 0xffffffu);
              out = fvdi_blend_px(d, inv, a, dst_bytes);
            }
            break;
          case 4:
            if (a >= 255)
              continue;
            out = fvdi_blend_px(fvdi_target_get_pixel(dst_mfdb, px, py), bg,
                                255u - a, dst_bytes);
            break;
          case 2:
          default:
            if (!a)
              continue;
            out = (a >= 255)
                      ? fg
                      : fvdi_blend_px(fvdi_target_get_pixel(dst_mfdb, px, py),
                                      fg, a, dst_bytes);
            break;
        }
        fvdi_target_put_pixel(dst_mfdb, px, py, out, false);
      }
    }

    if (dst_screen)
      fvdi_note_screen_span(dst_x, dst_y + yy, w);
  }

  return 1;
}

static uae_u32 fvdi_expand_mono(uaecptr src, uaecptr dst_mfdb,
                                int32_t src_x, int32_t src_y,
                                int32_t dst_x, int32_t dst_y, int32_t w, int32_t h,
                                unsigned mode, uint32_t fg, uint32_t bg)
{
  if (!src || w <= 0 || h <= 0)
    return 1;

  uaecptr data_base = nf_read_long(src + 0);
  int32_t src_w = (int32_t)nf_read_word(src + 4);
  int32_t src_h = (int32_t)nf_read_word(src + 6);
  uint32_t pitch = (uint32_t)nf_read_word(src + 8) * 2u;
  uint32_t src_planes = (uint32_t)nf_read_word(src + 12);
  uint32_t src_standard = (uint32_t)nf_read_word(src + 10);
  if (!data_base || pitch == 0)
    return 1;

  /* MFDB_STAND bit 0x1000 = "does not wrap on words" (ARAnyM applies the
   * same halving in expandArea). Without it a source that sets the bit is
   * read a row out of step. */
  if ((src_standard & 0x1000u) != 0)
    pitch >>= 1;
  if (pitch == 0)
    return 1;

  /* 0x100 = chunky. Combined with 8 planes that is fVDI's antialiased-glyph
   * shape and is handled below; anything else chunky, or a plane count that
   * is not mono, we still decline. */
  const bool chunky = (src_standard & 0x100u) != 0;
  if (chunky) {
    if (src_planes != 8)
      return 1;
  } else if (src_planes != 0 && src_planes != 1) {
    return 1;
  }

  int32_t dst_w;
  int32_t dst_h;
  if (!fvdi_target_bounds(dst_mfdb, &dst_w, &dst_h))
    return 1;

  if ((int64_t)w * (int64_t)h > FVDI_MAX_ACCEL_PIXELS)
    return 1;
  if (w > FVDI_MAX_ACCEL_SPAN || h > FVDI_MAX_ACCEL_SPAN)
    return 1;

  if (src_x < 0) {
    dst_x -= src_x;
    w += src_x;
    src_x = 0;
  }
  if (src_y < 0) {
    dst_y -= src_y;
    h += src_y;
    src_y = 0;
  }
  if (src_w > 0 && src_x + w > src_w)
    w = src_w - src_x;
  if (src_h > 0 && src_y + h > src_h)
    h = src_h - src_y;

  if (dst_x < 0) {
    src_x -= dst_x;
    w += dst_x;
    dst_x = 0;
  }
  if (dst_y < 0) {
    src_y -= dst_y;
    h += dst_y;
    dst_y = 0;
  }
  if (dst_x + w > dst_w)
    w = dst_w - dst_x;
  if (dst_y + h > dst_h)
    h = dst_h - dst_y;
  if (src_w > 0 && src_x + w > src_w)
    w = src_w - src_x;
  if (src_h > 0 && src_y + h > src_h)
    h = src_h - src_y;
  if (w <= 0 || h <= 0)
    return 1;

  uaecptr data = data_base + (uaecptr)src_y * pitch;

  /* Row fast path (latency work, phase 3): mono expand is the ball/text op
   * (vrt_cpyfm). Per-pixel get/put through the target dispatchers cost
   * 4-14ms per ~256x256 expand -- the Boing saturation residue after the
   * fill fix. Screen-destination rows run on a hoisted pointer instead;
   * per-pixel loop kept as fallback for offscreen destinations. */
  const bool exp_dst_screen = fvdi_mfdb_is_screen(dst_mfdb);
  const uint32_t exp_bytes = fvdi_bytes_per_pixel();

  if (chunky)
    return fvdi_expand_chunky_rows(dst_mfdb, exp_dst_screen, exp_bytes,
                                   data, pitch, src_x, dst_x, dst_y, w, h,
                                   mode, fg, bg);

  /* (diagnostic moved into the per-row fallback below so it only fires
   * when the row fast path genuinely declined) */

  for (int32_t yy = 0; yy < h; yy++) {
    uint16_t word = 0;
    int32_t word_base = -1;
    uint32_t rb = exp_bytes;
    uint8_t *rp = fvdi_expand_dst_row(dst_mfdb, exp_dst_screen, dst_x,
                                      dst_y + yy, w, &rb);
    if (rp && (rb == 1 || rb == 2 || rb == 4)) {
      /* Walk the row a source word at a time instead of a pixel at a time.
       * Two things fall out of that:
       *
       *  - MD_REPLACE never reads the destination, so the read-modify-write
       *    collapses to a pure store. The old loop loaded the destination
       *    pixel even in mode 1, where the value is discarded.
       *  - A uniform source word (0xffff / 0x0000) makes the whole 16-pixel
       *    run one action: a solid span, or nothing at all. Glyph and icon
       *    bitmaps - the traffic this op actually carries, since fVDI turns
       *    every string into vrt_cpyfm - are mostly uniform words, and in
       *    MD_TRANS an all-zero word means the run can be skipped outright.
       */
      const uaecptr srow = data + (uaecptr)yy * pitch;
      int32_t xx = 0;
      while (xx < w) {
        const int32_t sx = src_x + xx;
        const int32_t bit = sx & 0x0f;
        if ((sx & ~15) != word_base) {
          word_base = sx & ~15;
          word = nf_read_word(srow + (uaecptr)((sx >> 3) & ~1));
        }

        int32_t run = 16 - bit;
        if (run > w - xx)
          run = w - xx;
        uint8_t *rowp = rp + (size_t)xx * rb;

        if (word == 0xffffu || word == 0x0000u) {
          const bool set = (word != 0);
          switch (mode) {
            case 1: /* MD_REPLACE */
              fvdi_fill_solid_span_ptr(rowp, rb, run, set ? fg : bg);
              xx += run;
              continue;
            case 2: /* MD_TRANS: clear bits leave the destination alone */
              if (set)
                fvdi_fill_solid_span_ptr(rowp, rb, run, fg);
              xx += run;
              continue;
            case 3: /* MD_XOR: clear bits leave the destination alone */
              if (!set) {
                xx += run;
                continue;
              }
              break;
            case 4: /* MD_ERASE: set bits leave the destination alone */
              if (set) {
                xx += run;
                continue;
              }
              fvdi_fill_solid_span_ptr(rowp, rb, run, bg);
              xx += run;
              continue;
            default:
              break;
          }
        }

        if (mode == 1) {
          for (int32_t i = 0; i < run; i++) {
            const bool set = ((word >> (15 - (bit + i))) & 1u) != 0;
            fvdi_store_px(rowp + (size_t)i * rb, rb, set ? fg : bg);
          }
        } else {
          for (int32_t i = 0; i < run; i++) {
            const uint16_t bit_pattern =
                ((word >> (15 - (bit + i))) & 1u) ? 0xffffu : 0x0000u;
            uint8_t *pp = rowp + (size_t)i * rb;
            fvdi_store_px(pp, rb,
                          fvdi_apply_mono_logic(fvdi_load_px(pp, rb), fg, bg,
                                                bit_pattern, mode));
          }
        }
        xx += run;
      }
    } else {
      if (yy == 0 && (int64_t)w * (int64_t)h >= 4096)
        fvdi_dump_mfdb_miss("expand", mode, src, dst_mfdb, w, h);
      for (int32_t xx = 0; xx < w; xx++) {
        int32_t sx = src_x + xx;
        int32_t base = sx & ~15;
        if (base != word_base) {
          word_base = base;
          word = nf_read_word(data + (uaecptr)yy * pitch + (uaecptr)((sx >> 3) & ~1));
        }
        uint16_t bit_pattern = ((word >> (15 - (sx & 0x0f))) & 1u) ? 0xffffu : 0x0000u;
        int32_t px = dst_x + xx;
        int32_t py = dst_y + yy;
        uint32_t dst = fvdi_target_get_pixel(dst_mfdb, px, py);
        fvdi_target_put_pixel(dst_mfdb, px, py,
                              fvdi_apply_mono_logic(dst, fg, bg, bit_pattern, mode),
                              false);
      }
    }
    if (exp_dst_screen)
      fvdi_note_screen_span(dst_x, dst_y + yy, w);
  }

  return 1;
}

/* Crossing lists are a handful of entries per scanline, so an insertion sort
 * beats qsort's function-pointer comparator by a wide margin - and qsort was
 * being called once per scanline of every polygon. The engine synthesises
 * circles, ellipses, arcs, thick lines and bezier fills as polygons, so this
 * runs far more often than "fill polygon" suggests. */
static void fvdi_sort_int16(int16_t *v, int32_t n)
{
  for (int32_t i = 1; i < n; i++) {
    const int16_t key = v[i];
    int32_t j = i - 1;
    while (j >= 0 && v[j] > key) {
      v[j + 1] = v[j];
      j--;
    }
    v[j + 1] = key;
  }
}

static uae_u32 fvdi_fill_polygon(uaecptr points, int32_t count,
                                 uaecptr index_addr, int32_t moves,
                                 uaecptr pattern, uint32_t fg, uint32_t bg,
                                 unsigned mode, uaecptr clip)
{
  if (!points || count <= 0)
    return 1;
  if (count > FVDI_POLY_MAX || moves > FVDI_POLY_MAX)
    return (uae_u32)-1;

  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t max_x = fvdi_dest_width() - 1;
  int32_t max_y = fvdi_dest_height() - 1;

  if (clip) {
    min_x = (int32_t)nf_read_long(clip + 0);
    min_y = (int32_t)nf_read_long(clip + 4);
    max_x = (int32_t)nf_read_long(clip + 8);
    max_y = (int32_t)nf_read_long(clip + 12);
  }

  if (min_x < 0)
    min_x = 0;
  if (min_y < 0)
    min_y = 0;
  if (max_x >= fvdi_dest_width())
    max_x = fvdi_dest_width() - 1;
  if (max_y >= fvdi_dest_height())
    max_y = fvdi_dest_height() - 1;
  if (min_x > max_x || min_y > max_y)
    return 1;

  /* Scratch is static rather than malloc'd: count and moves are already
   * capped at FVDI_POLY_MAX above, this runs only on the CPU thread inside a
   * single guest instruction, and the old code did three or four
   * malloc/free pairs per polygon call. Same precedent as the ROP blitter's
   * static row buffers. */
  static int16_t px[FVDI_POLY_MAX];
  static int16_t py[FVDI_POLY_MAX];
  static int16_t indices_buf[FVDI_POLY_MAX];
  static int16_t crossings[FVDI_POLY_MAX];
  int16_t *indices = NULL;

  for (int32_t i = 0; i < count; i++) {
    px[i] = (int16_t)nf_read_word(points + (uaecptr)i * 4u);
    py[i] = (int16_t)nf_read_word(points + (uaecptr)i * 4u + 2u);
  }

  bool use_indices = moves > 0 && index_addr != 0;
  if (use_indices) {
    indices = indices_buf;
    for (int32_t i = 0; i < moves; i++)
      indices[i] = (int16_t)nf_read_word(index_addr + (uaecptr)i * 2u);
    while (moves > 0 && indices[moves - 1] == -4)
      moves--;
    while (moves > 0 && indices[moves - 1] == -2)
      moves--;
    use_indices = moves > 0;
  }

  if (!use_indices && count > 1 && px[0] == px[count - 1] && py[0] == py[count - 1])
    count--;
  if (count <= 0)
    return 1;

  int32_t poly_min_y = py[0];
  int32_t poly_max_y = py[0];
  for (int32_t i = 1; i < count; i++) {
    if (py[i] < poly_min_y)
      poly_min_y = py[i];
    if (py[i] > poly_max_y)
      poly_max_y = py[i];
  }
  if (poly_min_y < min_y)
    poly_min_y = min_y;
  if (poly_max_y > max_y)
    poly_max_y = max_y;

  for (int32_t y = poly_min_y; y <= poly_max_y; y++) {
    int32_t ints = 0;
    int32_t x1 = 0;
    int32_t y1 = 0;
    int32_t x2 = 0;
    int32_t y2 = 0;
    int32_t move_n = 0;
    int32_t movepnt = -1;

    if (use_indices) {
      move_n = moves - 1;
      movepnt = (indices[move_n] + 4) / 2;
      x2 = px[0];
      y2 = py[0];
    } else {
      x1 = px[count - 1];
      y1 = py[count - 1];
    }

    for (int32_t i = use_indices ? 1 : 0; i < count && ints < count; i++) {
      if (use_indices) {
        x1 = x2;
        y1 = y2;
      }
      x2 = px[i];
      y2 = py[i];
      if (use_indices && i == movepnt) {
        if (--move_n >= 0)
          movepnt = (indices[move_n] + 4) / 2;
        else
          movepnt = -1;
        continue;
      }

      if (y1 < y2) {
        if (y >= y1 && y < y2)
          crossings[ints++] = (int16_t)(x1 + ((int64_t)(y - y1) * (x2 - x1)) / (y2 - y1));
      } else if (y1 > y2) {
        if (y >= y2 && y < y1)
          crossings[ints++] = (int16_t)(x2 + ((int64_t)(y - y2) * (x1 - x2)) / (y1 - y2));
      }

      if (!use_indices) {
        x1 = x2;
        y1 = y2;
      }
    }

    fvdi_sort_int16(crossings, ints);
    for (int32_t i = 0; i < ints - 1; i += 2) {
      int32_t span_x1 = crossings[i];
      int32_t span_x2 = crossings[i + 1];
      if (span_x1 < min_x)
        span_x1 = min_x;
      if (span_x2 > max_x)
        span_x2 = max_x;
      if (span_x1 <= span_x2)
        fvdi_fill_rect(span_x1, y, span_x2 - span_x1 + 1, 1, pattern, fg, bg, mode);
    }
  }

  return 1;
}

static uae_u32 fvdi_draw_line(int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                              uint32_t fg, uint32_t bg, uint16_t pattern,
                              unsigned mode, uaecptr clip)
{
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t max_x = fvdi_dest_width() - 1;
  int32_t max_y = fvdi_dest_height() - 1;
  int32_t dx = abs(x2 - x1);
  int32_t sx = x1 < x2 ? 1 : -1;
  int32_t dy = -abs(y2 - y1);
  int32_t sy = y1 < y2 ? 1 : -1;
  int32_t err = dx + dy;
  unsigned step = 0;

  if (dx > FVDI_MAX_ACCEL_SPAN || -dy > FVDI_MAX_ACCEL_SPAN)
    return 1;

  if (clip) {
    min_x = (int32_t)nf_read_long(clip + 0);
    min_y = (int32_t)nf_read_long(clip + 4);
    max_x = (int32_t)nf_read_long(clip + 8);
    max_y = (int32_t)nf_read_long(clip + 12);
  }

  /* Horizontal solid run. fVDI emits a lot of these - window frames, widget
   * separators, and everything the engine decomposes into single-row spans -
   * and they are exactly a solid span fill, which is a vectorised store loop
   * instead of a Bresenham walk. */
  if (y1 == y2 && pattern == 0xffffu && (mode == 1 || mode == 2) &&
      y1 >= min_y && y1 <= max_y) {
    int32_t lx = x1 < x2 ? x1 : x2;
    int32_t rx = x1 < x2 ? x2 : x1;
    if (lx < min_x)
      lx = min_x;
    if (rx > max_x)
      rx = max_x;
    if (lx <= rx)
      fvdi_fill_solid_span(lx, y1, rx - lx + 1, fg);
    return 1;
  }

  /* General case. The old loop went through fvdi_get_raw_pixel /
   * fvdi_put_raw_pixel per pixel: each call re-derived the framebuffer base,
   * width and depth, and put_raw_pixel marked the dirty rect once *per
   * pixel*. Hoisting the destination row pointer and accumulating one dirty
   * span per row removes both. */
  const int32_t dest_w = fvdi_dest_width();
  uint8_t *rowp = NULL;
  uint32_t rbytes = 0;
  int32_t row_y = -1;
  int32_t run_x0 = 0;
  int32_t run_x1 = -1;

  for (;;) {
    if (x1 >= min_x && x1 <= max_x && y1 >= min_y && y1 <= max_y &&
        fvdi_xy_in_bounds(x1, y1)) {
      if (y1 != row_y) {
        if (run_x1 >= run_x0)
          fvdi_note_screen_span(run_x0, row_y, run_x1 - run_x0 + 1);
        row_y = y1;
        run_x0 = x1;
        run_x1 = x1 - 1;
        rowp = fvdi_dest_span_ptr(0, y1, dest_w, &rbytes);
      }

      const uint16_t pat = (pattern & (1u << (15 - (step & 0x0f)))) ? 0xffffu : 0u;
      if (rowp) {
        uint8_t *pp = rowp + (size_t)x1 * rbytes;
        fvdi_store_px(pp, rbytes,
                      fvdi_apply_logic(fvdi_load_px(pp, rbytes), fg, bg, pat, 0,
                                       mode));
      } else {
        uint32_t dst = fvdi_get_raw_pixel(x1, y1);
        fvdi_put_raw_pixel_marked(x1, y1,
                                  fvdi_apply_logic(dst, fg, bg, pat, 0, mode),
                                  false);
      }

      if (x1 < run_x0)
        run_x0 = x1;
      if (x1 > run_x1)
        run_x1 = x1;
    }
    if (x1 == x2 && y1 == y2)
      break;
    int32_t e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x1 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y1 += sy;
    }
    step++;
  }

  if (run_x1 >= run_x0)
    fvdi_note_screen_span(run_x0, row_y, run_x1 - run_x0 + 1);

  return 1;
}

static bool fvdi_line_coord_plausible(int32_t value)
{
  return value >= -FVDI_MAX_ACCEL_SPAN && value <= FVDI_MAX_ACCEL_SPAN;
}

static bool fvdi_line_coords_plausible(int32_t x1, int32_t y1,
                                       int32_t x2, int32_t y2)
{
  return fvdi_line_coord_plausible(x1) && fvdi_line_coord_plausible(y1) &&
         fvdi_line_coord_plausible(x2) && fvdi_line_coord_plausible(y2);
}

static uae_u32 fvdi_draw_line_table(uaecptr table, uint32_t table_spec,
                                    uaecptr index, uint32_t moves,
                                    uint32_t fg, uint32_t bg,
                                    uint16_t pattern, unsigned mode,
                                    uaecptr clip)
{
  uint32_t type = table_spec & 0xffffu;
  uint32_t length = table_spec >> 16;
  int32_t movepnt = -1;

  if (!table || length > 4096 || type > 1)
    return (uae_u32)-1;
  if (length == 0)
    return 1;

  if (type == 1) {
    if (!index)
      return (uae_u32)-1;
    if (moves > 4096)
      return (uae_u32)-1;
    while (moves > 0 && (int16_t)nf_read_word(index + (uaecptr)(moves - 1) * 2u) == -4)
      moves--;
    while (moves > 0 && (int16_t)nf_read_word(index + (uaecptr)(moves - 1) * 2u) == -2)
      moves--;
    if (moves > 0)
      movepnt = ((int16_t)nf_read_word(index + (uaecptr)(moves - 1) * 2u) + 4) / 2;
  }

  int32_t init_x = (int16_t)nf_read_word(table + 0);
  int32_t init_y = (int16_t)nf_read_word(table + 2);
  int32_t x1 = init_x;
  int32_t y1 = init_y;

  if (length == 1) {
    int32_t x2 = (int16_t)nf_read_word(table + 4);
    int32_t y2 = (int16_t)nf_read_word(table + 6);
    if (fvdi_line_coords_plausible(x1, y1, x2, y2))
      fvdi_draw_line(x1, y1, x2, y2, fg, bg, pattern, mode, clip);
    return 1;
  }

  for (uint32_t n = 1; n < length; n++) {
    int32_t x2 = (int16_t)nf_read_word(table + (uaecptr)n * 4u);
    int32_t y2 = (int16_t)nf_read_word(table + (uaecptr)n * 4u + 2u);

    if ((int32_t)n == movepnt) {
      if (moves > 0)
        moves--;
      if (moves > 0)
        movepnt = ((int16_t)nf_read_word(index + (uaecptr)(moves - 1) * 2u) + 4) / 2;
      else
        movepnt = -1;
      init_x = x1 = x2;
      init_y = y1 = y2;
      continue;
    }

    (void)init_x;
    (void)init_y;
    if (fvdi_line_coords_plausible(x1, y1, x2, y2))
      fvdi_draw_line(x1, y1, x2, y2, fg, bg, pattern, mode, clip);

    x1 = x2;
    y1 = y2;
  }

  return 1;
}

static uae_u32 fvdi_text_area(uaecptr text, int32_t length,
                              int32_t dst_x, int32_t dst_y,
                              uaecptr font, int32_t cell_w, int32_t h,
                              uint32_t fg, uint32_t bg, unsigned mode,
                              uaecptr clip)
{
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t max_x = (int32_t)pistorm_fvdi_width() - 1;
  int32_t max_y = (int32_t)pistorm_fvdi_height() - 1;

  if (!text || !font || length <= 0 || cell_w != 8 || h <= 0 || h > 16)
    return 0;

  if (clip) {
    min_x = (int32_t)nf_read_long(clip + 0);
    min_y = (int32_t)nf_read_long(clip + 4);
    max_x = (int32_t)nf_read_long(clip + 8);
    max_y = (int32_t)nf_read_long(clip + 12);
  }

  if (max_x < 0 || max_y < 0 ||
      min_x >= (int32_t)pistorm_fvdi_width() ||
      min_y >= (int32_t)pistorm_fvdi_height())
    return 1;

  if (min_x < 0)
    min_x = 0;
  if (min_y < 0)
    min_y = 0;
  if (max_x >= fvdi_dest_width())
    max_x = fvdi_dest_width() - 1;
  if (max_y >= fvdi_dest_height())
    max_y = fvdi_dest_height() - 1;

  for (int32_t row = 0; row < h; row++) {
    int32_t y = dst_y + row;
    if (y < min_y || y > max_y)
      continue;

    int32_t span_start = 0;
    int32_t span_end = 0;
    bool have_span = false;

    for (int32_t i = 0; i < length; i++) {
      uint16_t ch = nf_read_word(text + (uaecptr)i * 2u);
      uint8_t bits = nf_read_byte(font + (uaecptr)(ch & 0xffu) * 16u + (uaecptr)row);
      int32_t x = dst_x + i * 8;

      for (int32_t col = 0; col < 8; col++, x++) {
        if (x < min_x || x > max_x)
          continue;

        uint16_t pat = (bits & (0x80u >> col)) ? 0xffffu : 0x0000u;
        uint32_t dst = fvdi_get_raw_pixel(x, y);
        fvdi_put_raw_pixel_marked(x, y,
                                  fvdi_apply_logic(dst, fg, bg, pat, 0, mode),
                                  false);
        if (!have_span) {
          span_start = span_end = x;
          have_span = true;
        } else {
          if (x < span_start)
            span_start = x;
          if (x > span_end)
            span_end = x;
        }
      }
    }

    if (have_span)
      fvdi_note_screen_span(span_start, y, span_end - span_start + 1);
  }

  return 1;
}

static uint32_t fvdi_apply_raster_op(uint32_t src, uint32_t dst, unsigned op)
{
  switch (op & 15u) {
    case 0:  return 0;
    case 1:  return src & dst;
    case 2:  return src & ~dst;
    case 3:  return src;
    case 4:  return ~src & dst;
    case 5:  return dst;
    case 6:  return src ^ dst;
    case 7:  return src | dst;
    case 8:  return ~(src | dst);
    case 9:  return ~(src ^ dst);
    case 10: return ~dst;
    case 11: return src | ~dst;
    case 12: return ~src;
    case 13: return ~src | dst;
    case 14: return ~(src & dst);
    case 15: return 0xffffffffu;
  }
  return src;
}

/* ------------------------------------------------------------------
 * Generic row-copy fast path for op==3 (S_ONLY copy), any combination
 * of screen and directly-addressable offscreen MFDBs.
 *
 * WHY (root cause of the level-6 latency stalls): the per-pixel loop
 * below costs ~40ns/pixel; a large offscreen->screen blit (the standard
 * AES redraw) is ~1M pixels = 30-160ms executed synchronously on the
 * CPU thread as ONE guest instruction, during which no interrupt can
 * be delivered. The ACIA tolerates ~2.56ms -> IKBD bytes lost ->
 * keyboard beeping / erratic mouse under load. Row memcpy brings a
 * full-screen blit under ~1ms, meeting the <1ms level-6 requirement
 * without touching any interrupt machinery.
 *
 * Correctness notes:
 *  - op 3 is a raw copy; both surfaces store big-endian byte streams,
 *    so a byte copy is exact for 16/24/32bpp when depths match.
 *  - offscreen dst in ST-RAM goes through pistorm_dma_to_stram per row
 *    (same primitive the per-pixel path used per pixel).
 *  - a row buffer makes same-surface horizontal overlap safe; vertical
 *    overlap is handled by row order (bottom-up when dst_y > src_y).
 *  - any precondition failure returns false and the caller falls back
 *    to the existing per-pixel loop (copy is idempotent, so a partial
 *    fast-path pass followed by the slow path is still correct).
 */
/* Diagnostic (measurement only): when a big op falls back to the per-pixel
 * path, print the parameters once per second so we can see exactly which
 * fast-path precondition declined. */
static void fvdi_dump_mfdb_miss(const char *tag, unsigned op,
                                uaecptr src_mfdb, uaecptr dst_mfdb,
                                int32_t w, int32_t h)
{
#ifndef ATARI_LAT_DIAG
  (void)tag; (void)op; (void)src_mfdb; (void)dst_mfdb; (void)w; (void)h;
  return;
#else
  static uint64_t last;
  const uint64_t now = get_time_us();
  if (now - last < 1000000)
    return;
  last = now;
  char buf[320];
  int len = snprintf(buf, sizeof buf, "[FVDI-MISS] %s op=%u w=%d h=%d", tag, op, w, h);
  const uaecptr m[2] = { src_mfdb, dst_mfdb };
  const char *nm[2] = { "src", "dst" };
  for (int i = 0; i < 2; i++) {
    if (fvdi_mfdb_is_screen(m[i])) {
      len += snprintf(buf + len, sizeof buf - (size_t)len, " %s=SCREEN", nm[i]);
    } else {
      len += snprintf(buf + len, sizeof buf - (size_t)len,
                      " %s=%08X(base=%08X w=%u h=%u wdw=%u stand=%u bpp=%u)",
                      nm[i], (unsigned)m[i],
                      (unsigned)nf_read_long(m[i] + 0),
                      (unsigned)nf_read_word(m[i] + 4),
                      (unsigned)nf_read_word(m[i] + 6),
                      (unsigned)nf_read_word(m[i] + 8),
                      (unsigned)nf_read_word(m[i] + 10),
                      (unsigned)nf_read_word(m[i] + 12));
    }
    if (len > (int)sizeof buf - 8) break;
  }
  fprintf(stderr, "%s\n", buf);
#endif /* ATARI_LAT_DIAG */
}

static bool fvdi_copy_rows_generic(uaecptr src_mfdb, uaecptr dst_mfdb,
                                   int32_t src_x, int32_t src_y,
                                   int32_t dst_x, int32_t dst_y,
                                   int32_t w, int32_t h)
{
  const bool src_scr = fvdi_mfdb_is_screen(src_mfdb);
  const bool dst_scr = fvdi_mfdb_is_screen(dst_mfdb);

  if (src_scr && dst_scr)
    return fvdi_screen_copy_rows(src_x, src_y, dst_x, dst_y, w, h);

  const uint32_t sbytes = src_scr ? fvdi_bytes_per_pixel()
                                  : fvdi_mfdb_pixel_bytes(src_mfdb);
  const uint32_t dbytes = dst_scr ? fvdi_bytes_per_pixel()
                                  : fvdi_mfdb_pixel_bytes(dst_mfdb);
  if (!sbytes || sbytes != dbytes)
    return false;
  if (!src_scr && !fvdi_mfdb_supported_direct(src_mfdb))
    return false;
  if (!dst_scr && !fvdi_mfdb_supported_direct(dst_mfdb))
    return false;

  static uae_u8 rowbuf[FVDI_MAX_ACCEL_SPAN * 4];
  const size_t row_bytes = (size_t)w * sbytes;
  if (row_bytes == 0 || row_bytes > sizeof rowbuf)
    return false;

  const bool cp_no_overlap = (src_scr != dst_scr) ||
                             (!src_scr && !dst_scr && src_mfdb != dst_mfdb);

  int32_t yy = 0, yy_end = h, step = 1;
  if (dst_y > src_y) { yy = h - 1; yy_end = -1; step = -1; }

  for (; yy != yy_end; yy += step) {
    if (cp_no_overlap) {
      /* different surfaces: one direct pass, no staging (lever 1) */
      const uae_u8 *sp;
      if (src_scr) {
        sp = fvdi_screen_span_ptr(src_x, src_y + yy, w);
        if (!sp) return false;
      } else {
        const uaecptr sa = fvdi_mfdb_pixel_addr(src_mfdb, src_x, src_y + yy);
        const uaecptr se = fvdi_mfdb_pixel_addr(src_mfdb, src_x + w - 1, src_y + yy);
        uae_u8 *q;
        if (!sa || !se || se != sa + (uaecptr)(w - 1) * sbytes ||
            !nf_host_ram_ptr(sa, (uint32_t)row_bytes, &q))
          return false;
        sp = q;
      }
      if (dst_scr) {
        uae_u8 *dp = fvdi_screen_span_ptr(dst_x, dst_y + yy, w);
        if (!dp) return false;
        memcpy(dp, sp, row_bytes);
        fvdi_note_screen_span(dst_x, dst_y + yy, w);
      } else {
        const uaecptr da = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x, dst_y + yy);
        const uaecptr de = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x + w - 1, dst_y + yy);
        uae_u8 *dp;
        if (!da || !de || de != da + (uaecptr)(w - 1) * sbytes)
          return false;
        if (da < NF_ST_RAM_SIZE) {
          if (row_bytes > NF_ST_RAM_SIZE - da)
            return false;
          pistorm_dma_to_stram(da, sp, (uint32_t)row_bytes);
        } else if (nf_host_ram_ptr(da, (uint32_t)row_bytes, &dp)) {
          memcpy(dp, sp, row_bytes);
        } else {
          return false;
        }
      }
      continue;
    }
    /* source row -> rowbuf */
    if (src_scr) {
      const uint8_t *sp = fvdi_screen_span_ptr(src_x, src_y + yy, w);
      if (!sp)
        return false;
      memcpy(rowbuf, sp, row_bytes);
    } else {
      const uaecptr sa = fvdi_mfdb_pixel_addr(src_mfdb, src_x, src_y + yy);
      const uaecptr se = fvdi_mfdb_pixel_addr(src_mfdb, src_x + w - 1, src_y + yy);
      uae_u8 *sp;
      if (!sa || !se || se != sa + (uaecptr)(w - 1) * sbytes)
        return false;                      /* non-contiguous or out of bounds */
      if (!nf_host_ram_ptr(sa, (uint32_t)row_bytes, &sp))
        return false;
      memcpy(rowbuf, sp, row_bytes);
    }

    /* rowbuf -> destination row */
    if (dst_scr) {
      uint8_t *dp = fvdi_screen_span_ptr(dst_x, dst_y + yy, w);
      if (!dp)
        return false;
      memcpy(dp, rowbuf, row_bytes);
      fvdi_note_screen_span(dst_x, dst_y + yy, w);
    } else {
      const uaecptr da = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x, dst_y + yy);
      const uaecptr de = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x + w - 1, dst_y + yy);
      uae_u8 *dp;
      if (!da || !de || de != da + (uaecptr)(w - 1) * dbytes)
        return false;
      if (da < NF_ST_RAM_SIZE && row_bytes <= NF_ST_RAM_SIZE - da) {
        pistorm_dma_to_stram(da, rowbuf, (uint32_t)row_bytes);
      } else if (nf_host_ram_ptr(da, (uint32_t)row_bytes, &dp)) {
        memcpy(dp, rowbuf, row_bytes);
      } else {
        return false;
      }
    }
  }

  return true;
}

/* Plain copy (op 3) between the 8bpp screen and a standard-format MFDB,
 * a plane row at a time on host pointers: the AES menu save/restore.
 * Rows outside either surface were clipped away by the caller. */
static bool fvdi_std_rows(uaecptr src_mfdb, uaecptr dst_mfdb,
                          int32_t src_x, int32_t src_y,
                          int32_t dst_x, int32_t dst_y,
                          int32_t w, int32_t h)
{
  const bool src_scr = fvdi_mfdb_is_screen(src_mfdb);
  const bool dst_scr = fvdi_mfdb_is_screen(dst_mfdb);
  if (src_scr == dst_scr || fvdi_bytes_per_pixel() != 1)
    return false;
  const fvdi_mfdb_info_t *mi = fvdi_mfdb_info(src_scr ? dst_mfdb : src_mfdb);
  if (!mi || !mi->stdfmt || !mi->addressable)
    return false;
  const int32_t mx = src_scr ? dst_x : src_x;       /* rect in the MFDB */
  const int32_t my = src_scr ? dst_y : src_y;
  const int32_t sx = src_scr ? src_x : dst_x;       /* rect on the screen */
  const int32_t sy = src_scr ? src_y : dst_y;
  if (mx < 0 || my < 0 || (uint32_t)(mx + w) > mi->width ||
      (uint32_t)(my + h) > mi->height)
    return false;
  const uint32_t x0w = (uint32_t)mx >> 4;                 /* first word */
  const uint32_t x1w = (uint32_t)(mx + w - 1) >> 4;       /* last word */
  const uint32_t nwords = x1w - x0w + 1;
  const uint32_t nbytes = nwords * 2u;
  if (nbytes > FVDI_MAX_ACCEL_SPAN * 2)
    return false;

  /* every plane row of the rect must be host-addressable */
  for (unsigned p = 0; p < mi->bpp; p++) {
    for (int32_t yy = 0; yy < h; yy++) {
      uae_u8 *q;
      const uaecptr a = mi->base + (uaecptr)p * mi->plane_bytes +
                        (uaecptr)(my + yy) * mi->row_bytes + x0w * 2u;
      if (!nf_host_ram_ptr(a, nbytes, &q))
        return false;
    }
  }
  for (int32_t yy = 0; yy < h; yy++)
    if (!fvdi_screen_span_ptr(sx, sy + yy, w))
      return false;

  static uae_u8 planebuf[8][FVDI_MAX_ACCEL_SPAN * 2];
  for (int32_t yy = 0; yy < h; yy++) {
    uae_u8 *srow = fvdi_screen_span_ptr(sx, sy + yy, w);
    uaecptr pa[8];
    uae_u8 *pp[8];
    for (unsigned p = 0; p < mi->bpp; p++) {
      pa[p] = mi->base + (uaecptr)p * mi->plane_bytes +
              (uaecptr)(my + yy) * mi->row_bytes + x0w * 2u;
      nf_host_ram_ptr(pa[p], nbytes, &pp[p]);
    }
    const unsigned bit0 = (unsigned)mx & 15u;     /* rect's first pixel in word 0 */

    if (src_scr) {
      /* screen -> planes: pixel i of the row -> bit (15 - (bit0+i)%16) of
       * word (bit0+i)/16 in every plane */
      for (unsigned p = 0; p < mi->bpp; p++)
        memcpy(planebuf[p], pp[p], nbytes);         /* keep the bits outside */
      for (int32_t i = 0; i < w; i++) {
        const unsigned b = bit0 + (unsigned)i;
        const unsigned wi = (b >> 4) * 2u, sh = 15u - (b & 15u);
        const uint32_t v = srow[i];
        for (unsigned p = 0; p < mi->bpp; p++) {
          uint16_t wv = (uint16_t)((planebuf[p][wi] << 8) | planebuf[p][wi + 1]);
          if ((v >> p) & 1u) wv |= (uint16_t)(1u << sh);
          else               wv &= (uint16_t)~(1u << sh);
          planebuf[p][wi] = (uae_u8)(wv >> 8);
          planebuf[p][wi + 1] = (uae_u8)wv;
        }
      }
      for (unsigned p = 0; p < mi->bpp; p++) {
        if (pa[p] < NF_ST_RAM_SIZE)
          pistorm_dma_to_stram(pa[p], planebuf[p], nbytes);
        else
          memcpy(pp[p], planebuf[p], nbytes);
      }
    } else {
      /* planes -> screen */
      for (int32_t i = 0; i < w; i++) {
        const unsigned b = bit0 + (unsigned)i;
        const unsigned wi = (b >> 4) * 2u, sh = 15u - (b & 15u);
        uint32_t v = 0;
        for (unsigned p = 0; p < mi->bpp; p++)
          v |= (uint32_t)(((pp[p][wi] << 8 | pp[p][wi + 1]) >> sh) & 1u) << p;
        srow[i] = (uae_u8)v;
      }
      fvdi_note_screen_span(sx, sy + yy, w);
    }
  }
  return true;
}

/* Row fast path for ALL raster ops (latency work, phase 4).
 * [FVDI-MISS] showed Boing compositing with op 7 (S OR D) into an offscreen
 * 32bpp TT-RAM buffer; the per-pixel fallback made each blit a 5-15ms
 * uninterruptible natfeat op. Every VDI rop is a pure bitwise function of
 * S and D, and bitwise ops are byte-order agnostic, so they apply bytewise
 * on host row pointers for any depth as long as src/dst depths match.
 * Two passes: rows are validated (addresses resolvable, contiguous) BEFORE
 * any write, so a decline can never leave a partially-combined surface. */
static bool fvdi_blit_rows_rop(uaecptr src_mfdb, uaecptr dst_mfdb,
                               int32_t src_x, int32_t src_y,
                               int32_t dst_x, int32_t dst_y,
                               int32_t w, int32_t h, unsigned op)
{
  op &= 15u;
  if (op == 5)                    /* D only: destination unchanged */
    return true;

  const bool src_scr = fvdi_mfdb_is_screen(src_mfdb);
  const bool dst_scr = fvdi_mfdb_is_screen(dst_mfdb);
  const bool src_needed = !(op == 0 || op == 10 || op == 15);
  const uint32_t sbytes = src_scr ? fvdi_bytes_per_pixel()
                                  : fvdi_mfdb_pixel_bytes(src_mfdb);
  const uint32_t dbytes = dst_scr ? fvdi_bytes_per_pixel()
                                  : fvdi_mfdb_pixel_bytes(dst_mfdb);
  if (!dbytes)
    return false;
  if (src_needed && (!sbytes || sbytes != dbytes))
    return false;
  if (src_needed && !src_scr && !fvdi_mfdb_supported_direct(src_mfdb))
    return false;
  if (!dst_scr && !fvdi_mfdb_supported_direct(dst_mfdb))
    return false;

  static uae_u8 ropsrc[FVDI_MAX_ACCEL_SPAN * 4];
  static uae_u8 ropdst[FVDI_MAX_ACCEL_SPAN * 4];
  const size_t row_bytes = (size_t)w * dbytes;
  if (row_bytes == 0 || row_bytes > sizeof ropdst)
    return false;

  /* pass 1: validate every row before touching anything */
  for (int32_t yy = 0; yy < h; yy++) {
    if (src_needed) {
      if (src_scr) {
        if (!fvdi_screen_span_ptr(src_x, src_y + yy, w))
          return false;
      } else {
        const uaecptr sa = fvdi_mfdb_pixel_addr(src_mfdb, src_x, src_y + yy);
        const uaecptr se = fvdi_mfdb_pixel_addr(src_mfdb, src_x + w - 1, src_y + yy);
        uae_u8 *sp;
        if (!sa || !se || se != sa + (uaecptr)(w - 1) * sbytes ||
            !nf_host_ram_ptr(sa, (uint32_t)row_bytes, &sp))
          return false;
      }
    }
    if (dst_scr) {
      if (!fvdi_screen_span_ptr(dst_x, dst_y + yy, w))
        return false;
    } else {
      const uaecptr da = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x, dst_y + yy);
      const uaecptr de = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x + w - 1, dst_y + yy);
      uae_u8 *dp;
      if (!da || !de || de != da + (uaecptr)(w - 1) * dbytes ||
          !nf_host_ram_ptr(da, (uint32_t)row_bytes, &dp))
        return false;
      if (da < NF_ST_RAM_SIZE && row_bytes > NF_ST_RAM_SIZE - da)
        return false;
    }
  }

  /* Different surfaces cannot overlap, so skip the staging copies and do a
   * single read + read-modify-write pass on host pointers (lever 1: halves
   * memory traffic; matters at 1920x1080x32 where a full frame is 8.3MB). */
  const bool no_overlap = (src_scr != dst_scr) ||
                          (!src_scr && !dst_scr && src_mfdb != dst_mfdb);

  /* pass 2: execute */
  int32_t yy = 0, yy_end = h, step = 1;
  if (dst_y > src_y) { yy = h - 1; yy_end = -1; step = -1; }

  for (; yy != yy_end; yy += step) {
    if (no_overlap) {
      /* resolve host pointers directly */
      const uae_u8 *sp = NULL;
      if (src_needed) {
        if (src_scr) {
          sp = fvdi_screen_span_ptr(src_x, src_y + yy, w);
        } else {
          uae_u8 *q;
          nf_host_ram_ptr(fvdi_mfdb_pixel_addr(src_mfdb, src_x, src_y + yy),
                          (uint32_t)row_bytes, &q);
          sp = q;
        }
      }
      uae_u8 *dp2 = NULL;
      uaecptr da2 = 0;
      if (dst_scr) {
        dp2 = fvdi_screen_span_ptr(dst_x, dst_y + yy, w);
      } else {
        da2 = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x, dst_y + yy);
        uae_u8 *q;
        nf_host_ram_ptr(da2, (uint32_t)row_bytes, &q);
        dp2 = (da2 < NF_ST_RAM_SIZE) ? NULL : q;
      }
      if (dp2) {
        switch (op) {
          case 0:  memset(dp2, 0x00, row_bytes); break;
          case 1:  for (size_t i = 0; i < row_bytes; i++) dp2[i] &= sp[i]; break;
          case 2:  for (size_t i = 0; i < row_bytes; i++) dp2[i] = sp[i] & (uae_u8)~dp2[i]; break;
          case 3:  memcpy(dp2, sp, row_bytes); break;
          case 4:  for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~sp[i] & dp2[i]; break;
          case 6:  for (size_t i = 0; i < row_bytes; i++) dp2[i] ^= sp[i]; break;
          case 7:  for (size_t i = 0; i < row_bytes; i++) dp2[i] |= sp[i]; break;
          case 8:  for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~(sp[i] | dp2[i]); break;
          case 9:  for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~(sp[i] ^ dp2[i]); break;
          case 10: for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~dp2[i]; break;
          case 11: for (size_t i = 0; i < row_bytes; i++) dp2[i] = sp[i] | (uae_u8)~dp2[i]; break;
          case 12: for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~sp[i]; break;
          case 13: for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~sp[i] | dp2[i]; break;
          case 14: for (size_t i = 0; i < row_bytes; i++) dp2[i] = (uae_u8)~(sp[i] & dp2[i]); break;
          case 15: memset(dp2, 0xFF, row_bytes); break;
        }
        if (dst_scr)
          fvdi_note_screen_span(dst_x, dst_y + yy, w);
        continue;
      }
      /* ST-RAM destination: fall through to the staged path below */
    }
    if (src_needed) {
      if (src_scr) {
        memcpy(ropsrc, fvdi_screen_span_ptr(src_x, src_y + yy, w), row_bytes);
      } else {
        uae_u8 *sp;
        const uaecptr sa = fvdi_mfdb_pixel_addr(src_mfdb, src_x, src_y + yy);
        nf_host_ram_ptr(sa, (uint32_t)row_bytes, &sp);
        memcpy(ropsrc, sp, row_bytes);
      }
    }

    uae_u8 *dp = NULL;
    uaecptr da = 0;
    if (dst_scr) {
      dp = fvdi_screen_span_ptr(dst_x, dst_y + yy, w);
    } else {
      da = fvdi_mfdb_pixel_addr(dst_mfdb, dst_x, dst_y + yy);
      uae_u8 *p;
      nf_host_ram_ptr(da, (uint32_t)row_bytes, &p);
      dp = (da < NF_ST_RAM_SIZE) ? NULL : p;   /* ST-RAM writes go via DMA */
      if (!dp)
        memcpy(ropdst, p, row_bytes);          /* mirror read is valid */
    }
    if (dp)
      memcpy(ropdst, dp, row_bytes);

    switch (op) {
      case 0:  memset(ropdst, 0x00, row_bytes); break;
      case 1:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] = ropsrc[i] & ropdst[i]; break;
      case 2:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] = ropsrc[i] & (uae_u8)~ropdst[i]; break;
      case 3:  memcpy(ropdst, ropsrc, row_bytes); break;
      case 4:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~ropsrc[i] & ropdst[i]; break;
      case 6:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] ^= ropsrc[i]; break;
      case 7:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] |= ropsrc[i]; break;
      case 8:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~(ropsrc[i] | ropdst[i]); break;
      case 9:  for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~(ropsrc[i] ^ ropdst[i]); break;
      case 10: for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~ropdst[i]; break;
      case 11: for (size_t i = 0; i < row_bytes; i++) ropdst[i] = ropsrc[i] | (uae_u8)~ropdst[i]; break;
      case 12: for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~ropsrc[i]; break;
      case 13: for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~ropsrc[i] | ropdst[i]; break;
      case 14: for (size_t i = 0; i < row_bytes; i++) ropdst[i] = (uae_u8)~(ropsrc[i] & ropdst[i]); break;
      case 15: memset(ropdst, 0xFF, row_bytes); break;
    }

    if (dp) {
      memcpy(dp, ropdst, row_bytes);
      if (dst_scr)
        fvdi_note_screen_span(dst_x, dst_y + yy, w);
    } else {
      pistorm_dma_to_stram(da, ropdst, (uint32_t)row_bytes);
    }
  }

  return true;
}

/* Which path the last fvdi_blit_area took (PISTORM_FVDI_BLIT_TRACE). */
static const char *g_fvdi_blit_path = "-";
/* blits of 64K+ pixels: count, time, pixels, the last path (PSDOS stats) */
static uint64_t g_big_blit_n, g_big_blit_us, g_big_blit_px;
static const char *g_big_blit_path = "-";

static uae_u32 fvdi_blit_area(uaecptr src_mfdb, uaecptr dst_mfdb,
                              int32_t src_x, int32_t src_y,
                              int32_t dst_x, int32_t dst_y,
                              int32_t w, int32_t h, unsigned op)
{
  g_fvdi_blit_path = "empty";
  if (w <= 0 || h <= 0)
    return 1;

  g_fvdi_blit_path = "too-big";
  if ((int64_t)w * (int64_t)h > FVDI_MAX_ACCEL_PIXELS)
    return 1;
  if (w > FVDI_MAX_ACCEL_SPAN || h > FVDI_MAX_ACCEL_SPAN)
    return 1;

  int32_t src_w;
  int32_t src_h;
  int32_t dst_w;
  int32_t dst_h;
  /* An MFDB this backend cannot address (odd format, planar, bad header)
   * is fVDI's to blit through the bus: DECLINE it. Claiming it done left
   * the destination untouched - a GEM menu whose saved background lived
   * in such an MFDB never came back. */
  g_fvdi_blit_path = "declined-mfdb";
  if (!fvdi_target_bounds(src_mfdb, &src_w, &src_h) ||
      !fvdi_target_bounds(dst_mfdb, &dst_w, &dst_h))
    return 0;
  g_fvdi_blit_path = "clipped-away";

  if (src_x < 0) {
    dst_x -= src_x;
    w += src_x;
    src_x = 0;
  }
  if (src_y < 0) {
    dst_y -= src_y;
    h += src_y;
    src_y = 0;
  }
  if (dst_x < 0) {
    src_x -= dst_x;
    w += dst_x;
    dst_x = 0;
  }
  if (dst_y < 0) {
    src_y -= dst_y;
    h += dst_y;
    dst_y = 0;
  }
  if (src_x + w > src_w)
    w = src_w - src_x;
  if (src_y + h > src_h)
    h = src_h - src_y;
  if (dst_x + w > dst_w)
    w = dst_w - dst_x;
  if (dst_y + h > dst_h)
    h = dst_h - dst_y;
  if (src_x + w > src_w)
    w = src_w - src_x;
  if (src_y + h > src_h)
    h = src_h - src_y;
  if (w <= 0 || h <= 0)
    return 1;

  g_fvdi_blit_path = "screen-rows";
  if (op == 3 && fvdi_mfdb_is_screen(src_mfdb) && fvdi_mfdb_is_screen(dst_mfdb) &&
      fvdi_screen_copy_rows(src_x, src_y, dst_x, dst_y, w, h))
    return 1;

  g_fvdi_blit_path = "std-rows";
  if (op == 3 &&
      fvdi_std_rows(src_mfdb, dst_mfdb, src_x, src_y, dst_x, dst_y, w, h))
    return 1;

  /* Fast path for plain copies between any direct surfaces (see above). */
  g_fvdi_blit_path = "copy-rows";
  if (op == 3 &&
      fvdi_copy_rows_generic(src_mfdb, dst_mfdb, src_x, src_y,
                             dst_x, dst_y, w, h))
    return 1;

  g_fvdi_blit_path = "rop-rows";
  if (fvdi_blit_rows_rop(src_mfdb, dst_mfdb, src_x, src_y,
                         dst_x, dst_y, w, h, op))
    return 1;

  g_fvdi_blit_path = "per-pixel";
  if ((int64_t)w * (int64_t)h >= 4096)
    fvdi_dump_mfdb_miss("blit", op, src_mfdb, dst_mfdb, w, h);

  int y_start = 0;
  int y_end = h;
  int y_step = 1;
  if (fvdi_mfdb_is_screen(src_mfdb) == fvdi_mfdb_is_screen(dst_mfdb) &&
      dst_y > src_y) {
    y_start = h - 1;
    y_end = -1;
    y_step = -1;
  }

  for (int yy = y_start; yy != y_end; yy += y_step) {
    if (src_mfdb == dst_mfdb && dst_y + yy == src_y + yy && dst_x > src_x) {
      for (int32_t xx = w - 1; xx >= 0; xx--) {
        uint32_t src = fvdi_target_get_pixel(src_mfdb, src_x + xx, src_y + yy);
        uint32_t dst = fvdi_target_get_pixel(dst_mfdb, dst_x + xx, dst_y + yy);
        fvdi_target_put_pixel(dst_mfdb, dst_x + xx, dst_y + yy,
                              fvdi_apply_raster_op(src, dst, op), false);
      }
    } else {
      for (int32_t xx = 0; xx < w; xx++) {
        uint32_t src = fvdi_target_get_pixel(src_mfdb, src_x + xx, src_y + yy);
        uint32_t dst = fvdi_target_get_pixel(dst_mfdb, dst_x + xx, dst_y + yy);
        fvdi_target_put_pixel(dst_mfdb, dst_x + xx, dst_y + yy,
                              fvdi_apply_raster_op(src, dst, op), false);
      }
    }
    if (fvdi_mfdb_is_screen(dst_mfdb))
      fvdi_note_screen_span(dst_x, dst_y + yy, w);
  }

  return 1;
}

typedef struct fvdi_mouse_state {
  bool shape_set;
  bool visible;
  uint16_t mask[16];
  uint16_t data[16];
  uint32_t fg;
  uint32_t bg;
  int16_t hot_x;
  int16_t hot_y;
  int32_t backup_x;
  int32_t backup_y;
  int32_t backup_w;
  int32_t backup_h;
  int32_t last_x;             /* last show() position (pre-hotspot) */
  int32_t last_y;
  uint32_t backup[16 * 16];
} fvdi_mouse_state_t;

static fvdi_mouse_state_t g_fvdi_mouse;

static void fvdi_mouse_hide(void)
{
  if (!g_fvdi_mouse.visible)
    return;

  /* Row-hoisted: hide/show run on every cursor move *and* around every
   * drawing op whose rectangle intersects the cursor, so 256 dispatcher
   * round-trips with a dirty-rect mark per pixel was a fixed tax on the
   * whole fVDI path. One span mark per row now. */
  const int32_t bx = g_fvdi_mouse.backup_x;
  const int32_t by = g_fvdi_mouse.backup_y;
  const int32_t bw = g_fvdi_mouse.backup_w;
  const uint32_t bytes = fvdi_bytes_per_pixel();

  for (int32_t yy = 0; yy < g_fvdi_mouse.backup_h; yy++) {
    uint8_t *rp = g_fvdi_dest_mfdb ? NULL : fvdi_screen_span_ptr(bx, by + yy, bw);
    if (rp && (bytes == 1 || bytes == 2 || bytes == 4)) {
      for (int32_t xx = 0; xx < bw; xx++)
        fvdi_store_px(rp + (size_t)xx * bytes, bytes,
                      g_fvdi_mouse.backup[yy * 16 + xx]);
      fvdi_note_screen_span(bx, by + yy, bw);
    } else {
      for (int32_t xx = 0; xx < bw; xx++)
        fvdi_put_raw_pixel(bx + xx, by + yy, g_fvdi_mouse.backup[yy * 16 + xx]);
    }
  }

  g_fvdi_mouse.visible = false;
}

static void fvdi_mouse_show(int32_t x, int32_t y)
{
  if (!g_fvdi_mouse.shape_set)
    return;

  g_fvdi_mouse.last_x = x;
  g_fvdi_mouse.last_y = y;

  if (g_fvdi_mouse.visible)
    fvdi_mouse_hide();

  x -= g_fvdi_mouse.hot_x;
  y -= g_fvdi_mouse.hot_y;

  int32_t sx = x < 0 ? -x : 0;
  int32_t sy = y < 0 ? -y : 0;
  int32_t dx = x + sx;
  int32_t dy = y + sy;
  int32_t w = 16 - sx;
  int32_t h = 16 - sy;

  if (dx + w > (int32_t)pistorm_fvdi_width())
    w = (int32_t)pistorm_fvdi_width() - dx;
  if (dy + h > (int32_t)pistorm_fvdi_height())
    h = (int32_t)pistorm_fvdi_height() - dy;
  if (w <= 0 || h <= 0)
    return;

  g_fvdi_mouse.backup_x = dx;
  g_fvdi_mouse.backup_y = dy;
  g_fvdi_mouse.backup_w = w;
  g_fvdi_mouse.backup_h = h;

  const uint32_t bytes = fvdi_bytes_per_pixel();

  for (int32_t yy = 0; yy < h; yy++) {
    uint16_t mask = g_fvdi_mouse.mask[sy + yy] << sx;
    uint16_t data = g_fvdi_mouse.data[sy + yy] << sx;
    uint8_t *rp = g_fvdi_dest_mfdb ? NULL : fvdi_screen_span_ptr(dx, dy + yy, w);

    if (rp && (bytes == 1 || bytes == 2 || bytes == 4)) {
      bool touched = false;
      for (int32_t xx = 0; xx < w; xx++) {
        uint8_t *pp = rp + (size_t)xx * bytes;
        g_fvdi_mouse.backup[yy * 16 + xx] = fvdi_load_px(pp, bytes);
        if (data & 0x8000u) {
          fvdi_store_px(pp, bytes, g_fvdi_mouse.fg);
          touched = true;
        } else if (mask & 0x8000u) {
          fvdi_store_px(pp, bytes, g_fvdi_mouse.bg);
          touched = true;
        }
        mask <<= 1;
        data <<= 1;
      }
      if (touched)
        fvdi_note_screen_span(dx, dy + yy, w);
    } else {
      for (int32_t xx = 0; xx < w; xx++) {
        uint32_t dst = fvdi_get_raw_pixel(dx + xx, dy + yy);
        g_fvdi_mouse.backup[yy * 16 + xx] = dst;
        if (data & 0x8000u)
          fvdi_put_raw_pixel(dx + xx, dy + yy, g_fvdi_mouse.fg);
        else if (mask & 0x8000u)
          fvdi_put_raw_pixel(dx + xx, dy + yy, g_fvdi_mouse.bg);
        mask <<= 1;
        data <<= 1;
      }
    }
  }

  g_fvdi_mouse.visible = true;
}

/* -----------------------------------------------------------------------
 * Cursor guard. The host-drawn cursor keeps a 16x16 backup of the screen
 * under it and stamps that backup back when hidden or moved. Drawing ops
 * used to ignore it, so an op painting under the cursor was overwritten by
 * the STALE backup on the next cursor move (mouse droppings), and blits
 * could read the drawn cursor image into a copy. Every host-side op that
 * touches the screen now hides the cursor first when its rectangle
 * intersects it, and re-shows it afterwards. All serialized on the CPU
 * thread via natfeat. */
static bool fvdi_mouse_obscure_rect(int32_t x, int32_t y, int32_t w, int32_t h)
{
  if (!g_fvdi_mouse.visible || w <= 0 || h <= 0)
    return false;
  if (x + w <= g_fvdi_mouse.backup_x ||
      g_fvdi_mouse.backup_x + g_fvdi_mouse.backup_w <= x ||
      y + h <= g_fvdi_mouse.backup_y ||
      g_fvdi_mouse.backup_y + g_fvdi_mouse.backup_h <= y)
    return false;
  fvdi_mouse_hide();
  return true;
}

static bool fvdi_mouse_obscure_all(void)
{
  if (!g_fvdi_mouse.visible)
    return false;
  fvdi_mouse_hide();
  return true;
}

static void fvdi_mouse_unobscure(bool was_visible)
{
  if (was_visible)
    fvdi_mouse_show(g_fvdi_mouse.last_x, g_fvdi_mouse.last_y);
}

/* fVDI clips the pointer to the line-A screen size (V_REZ_HZ/V_REZ_VT,
 * engine/mouse.s clip_mouse), which it writes once, at v_opnwk
 * (workstn.c linea_setup). A program that asks for an ST rez -
 * Setscreen(log, phys, 0, 0) - goes past PSVIDEL (no Videl mode is up:
 * fVDI owns the HDMI) to EmuTOS, whose setscreen() re-runs linea_init()
 * from the ST shifter: 320x200, 4 planes. That is what the program asked
 * for, so it keeps it while it runs. But nothing puts fVDI's size back
 * when it ends, and the desktop is left with the pointer in a 320x200 box.
 *
 * Writing the size back while the program runs is NOT safe (GEMBENCH
 * sized its buffers from the 320x200 line-A, a repair grew the screen
 * under it and it wrote through a null pointer over the vectors). So:
 * snapshot fVDI's line-A tables while they are fVDI's, and put them back
 * when the process that changed the rez terminates (newcpu.cpp's TRAP #1
 * hook calls pistorm_fvdi_linea_restore on its Pterm0/Pterm).
 * Workstation offsets (fVDI include/fvdi.h, 2-byte aligned): +28
 * screen.mfdb.width, +30 .height, +46 screen.linea. */
#define LA_TAB_LO  0x30Eu      /* INQ_TAB[0] .. DEV_TAB[44]: -0x30E..-0x25C */
#define LA_TAB_N   ((0x30Eu - 0x25Au) / 2u)
static struct {
  uaecptr la;
  uae_u16 w, h;
  uae_u16 tab[LA_TAB_N];
  bool valid;
} g_la_snap;

static void fvdi_linea_guard(uaecptr wk)
{
  static uae_u32 last_hz, last_vt;
  if (!wk || (wk & 1u))
    return;
  uae_u32 w = nf_read_word(wk + 28u), h = nf_read_word(wk + 30u);
  uaecptr la = nf_read_long(wk + 46u);
  if (w < 320u || h < 200u || w > 4096u || h > 4096u ||
      w != pistorm_fvdi_width() || h != pistorm_fvdi_height())
    return;                       /* not the HDMI screen workstation */
  if (la < 0x1000u || (la & 1u) || la >= 0x00E00000u)
    return;
  uae_u32 hz = nf_read_word(la - 0x00Cu), vt = nf_read_word(la - 0x004u);
  if (hz == w && vt == h) {
    if (!g_la_snap.valid || g_la_snap.la != la ||   /* fVDI's own state */
        g_la_snap.w != w || g_la_snap.h != h) {
      g_la_snap.la = la;
      g_la_snap.w = (uae_u16)w;
      g_la_snap.h = (uae_u16)h;
      for (unsigned i = 0; i < LA_TAB_N; i++)
        g_la_snap.tab[i] = nf_read_word(la - LA_TAB_LO + 2u * i);
      g_la_snap.valid = true;
    }
  }
  if (hz == last_hz && vt == last_vt)
    return;
  last_hz = hz;
  last_vt = vt;
  if (hz != w || vt != h)
    fprintf(stderr, "[FVDI] line-A screen is now %ux%u, %u planes, %u bytes/line "
            "(fVDI's screen is %ux%u) - pointer boxed until that program ends\n",
            (unsigned)hz, (unsigned)vt, (unsigned)nf_read_word(la),
            (unsigned)nf_read_word(la - 2u), (unsigned)w, (unsigned)h);
}

/* An ST program took the screen: Setscreen(log, phys, 0..2) with its own
 * screen address. It draws into ST-RAM for the Shifter, not through fVDI,
 * so while it runs the HDMI shows the Shifter (et4000.c's native path)
 * instead of fVDI's framebuffer, and fVDI's picture comes back when the
 * program ends. A GEM program that only re-asserts the rez -
 * Setscreen(-1, -1, rez) - keeps drawing through fVDI and is not this. */
extern "C" int pistorm_fvdi_is_active(void);
static volatile int g_fvdi_st_yield;
extern "C" int pistorm_fvdi_st_yield(void) { return g_fvdi_st_yield; }
extern "C" void pistorm_fvdi_set_st_yield(int on)
{
  if (on && !pistorm_fvdi_is_active())
    return;
  if (on == g_fvdi_st_yield)
    return;
  g_fvdi_st_yield = on;
  fprintf(stderr, on ? "[FVDI] ST program set an ST rez: HDMI shows the Shifter until it ends\n"
                     : "[FVDI] ST program ended: HDMI back to fVDI\n");
}

/* The process that changed the ST rez is terminating: give the desktop
 * fVDI's line-A screen back. CPU thread (TRAP #1 entry). */
extern "C" void pistorm_fvdi_linea_restore(void)
{
  if (!g_la_snap.valid)
    return;
  uaecptr la = g_la_snap.la;
  uae_u32 hz = nf_read_word(la - 0x00Cu), vt = nf_read_word(la - 0x004u);
  if (hz == g_la_snap.w && vt == g_la_snap.h)
    return;
  for (unsigned i = 0; i < LA_TAB_N; i++)
    nf_write_word(la - LA_TAB_LO + 2u * i, g_la_snap.tab[i]);
  nf_write_word(la - 0x00Cu, g_la_snap.w);          /* V_REZ_HZ */
  nf_write_word(la - 0x004u, g_la_snap.h);          /* V_REZ_VT */
  fprintf(stderr, "[FVDI] program ended with line-A at %ux%u: fVDI's %ux%u restored\n",
          (unsigned)hz, (unsigned)vt, (unsigned)g_la_snap.w, (unsigned)g_la_snap.h);
}

static uae_u32 fvdi_mouse_call(uaecptr params)
{
  fvdi_linea_guard(nf_get_param(params, 0));
  int32_t x = (int32_t)nf_get_param(params, 1);
  int32_t y = (int32_t)nf_get_param(params, 2);
  uae_u32 mouse = nf_get_param(params, 3);

  if (mouse > 7u) {
    fvdi_mouse_hide();
    uaecptr mask = nf_get_param(params, 3);
    uaecptr data = nf_get_param(params, 4);
    for (unsigned i = 0; i < 16; i++) {
      g_fvdi_mouse.mask[i] = nf_read_word(mask + (uaecptr)i * 2u);
      g_fvdi_mouse.data[i] = nf_read_word(data + (uaecptr)i * 2u);
    }
    g_fvdi_mouse.hot_x = (int16_t)nf_get_param(params, 5);
    g_fvdi_mouse.hot_y = (int16_t)nf_get_param(params, 6);
    g_fvdi_mouse.fg = nf_get_param(params, 7);
    g_fvdi_mouse.bg = nf_get_param(params, 8);
    g_fvdi_mouse.shape_set = true;
    return 1;
  }

  switch (mouse) {
    case 0: /* Move visible */
    case 4: /* Move visible forced */
      fvdi_mouse_show(x, y);
      return 1;
    case 1: /* Move hidden */
    case 5: /* Move hidden forced */
      return 1;
    case 2: /* Hide */
      fvdi_mouse_hide();
      return 1;
    case 3: /* Show */
      fvdi_mouse_show(x, y);
      return 1;
  }

  return 0;
}

static uae_u32 fvdi_fill_table(uaecptr table, int32_t n, uaecptr pattern,
                               uint32_t fg, uint32_t bg, unsigned mode)
{
  if (!table || n <= 0)
    return 0;

  for (int32_t i = 0; i < n; i++) {
    int32_t y = (int16_t)nf_read_word(table + (uaecptr)i * 6u + 0);
    int32_t x1 = (int16_t)nf_read_word(table + (uaecptr)i * 6u + 2);
    int32_t x2 = (int16_t)nf_read_word(table + (uaecptr)i * 6u + 4);
    if (x2 < x1)
      continue;
    fvdi_fill_rect(x1, y, x2 - x1 + 1, 1, pattern, fg, bg, mode);
  }

  return 1;
}

/* Per-op timing (measurement only): names the op that stalls level-6
 * delivery, instead of inferring it from stripped symbol offsets. Printed
 * once per second as an [FVDI] line for ops that consumed time. */
static struct { uint32_t n; uint32_t us; uint32_t maxus; } g_fvdi_prof[32];

static void fvdi_prof_flush(uint64_t now)
{
  static uint64_t win;
  if (now - win < 1000000)
    return;
  win = now;
  char line[256];
  int len = 0;
  for (unsigned i = 0; i < 32; i++) {
    if (!g_fvdi_prof[i].n)
      continue;
    len += snprintf(line + len, sizeof line - (size_t)len,
                    " op%u:n=%u,us=%u,max=%u", i,
                    g_fvdi_prof[i].n, g_fvdi_prof[i].us, g_fvdi_prof[i].maxus);
    g_fvdi_prof[i].n = g_fvdi_prof[i].us = g_fvdi_prof[i].maxus = 0;
    if (len > (int)sizeof line - 40)
      break;
  }
  if (len)
    fprintf(stderr, "[FVDI]%s\n", line);
}

static uae_u32 nf_call_fvdi_inner(uae_u32 subid, uaecptr params);

static uae_u32 nf_call_fvdi(uae_u32 subid, uaecptr params)
{
  /* MFDB headers cannot change while a NatFeat call runs (one guest
   * instruction, CPU thread), so the header cache is valid for exactly the
   * span of this call and is dropped on entry to the next one. */
  fvdi_mfdb_cache_reset();

#ifndef ATARI_LAT_DIAG
  return nf_call_fvdi_inner(subid, params);
#else
  const uint64_t t0 = get_time_us();
  uae_u32 r = nf_call_fvdi_inner(subid, params);
  const uint64_t t1 = get_time_us();
  if (subid < 32) {
    const uint32_t d = (uint32_t)(t1 - t0);
    g_fvdi_prof[subid].n++;
    g_fvdi_prof[subid].us += d;
    if (d > g_fvdi_prof[subid].maxus)
      g_fvdi_prof[subid].maxus = d;
  }
  fvdi_prof_flush(t1);
  return r;
#endif /* ATARI_LAT_DIAG */
}

/* Resolve the fill/line/polygon destination out of the workstation and arm
 * the redirection. Stays disarmed (screen) whenever the destination is the
 * screen or cannot be resolved, so screen drawing is untouched. */
static void fvdi_dest_begin(uae_u32 vwk)
{
  g_fvdi_dest_mfdb = 0;
  g_fvdi_dest_w = 0;
  g_fvdi_dest_h = 0;

  uaecptr real = (uaecptr)(vwk & ~1u);
  if (!real)
    return;
  uaecptr wk = nf_read_long(real + FVDI_VWK_REAL_ADDRESS);
  if (!wk)
    return;

  uaecptr mfdb = wk + FVDI_WK_SCREEN_MFDB;
  uae_u32 addr = nf_read_long(mfdb + 0);
  if (addr == 0 || addr == pistorm_fvdi_fb_base())
    return;                       /* the screen - behave exactly as before */

  int32_t w = (int32_t)nf_read_word(mfdb + 4);
  int32_t h = (int32_t)nf_read_word(mfdb + 6);
  if (w <= 0 || h <= 0)
    return;

  g_fvdi_dest_mfdb = mfdb;
  g_fvdi_dest_w = w;
  g_fvdi_dest_h = h;
}

static void fvdi_dest_end(void)
{
  g_fvdi_dest_mfdb = 0;
  g_fvdi_dest_w = 0;
  g_fvdi_dest_h = 0;
}

/*
 * FVDI_SCALE2_TO_SCREEN: a program that draws its picture at half size in
 * its own memory (TT-RAM or Pi-side RAM) hands it here, and each of its
 * pixels lands on the screen as a 2x2 block - the doubling done at host
 * speed instead of by the 68k, and in the same pass as the copy that a
 * vro_cpyfm() would have made (Crowd Runner, PSCROWD: about 5 ms a frame
 * of 68k doubling at 1920x1080 saved).
 *
 *   0 src     guest address of the picture's top-left pixel
 *   1 stride  bytes from one of its rows to the next
 *   2 w, 3 h  its size in pixels
 *   4 x, 5 y  where its top-left lands on the screen (doubled from there)
 *   6..9      the clip rectangle on the screen, x y w h (one rectangle of
 *             the window's list: the caller walks the list)
 *  10 bpp     the picture's depth: must be the screen's (16 or 32)
 *
 * Returns 1 when done (an empty clip included: a program can probe for
 * the call with clip w 0), 0 when it cannot (depth, memory) - the program
 * then doubles and blits itself. An emulator without the call answers
 * TOS_ENOSYS.
 */
static uae_u32 fvdi_scale2_to_screen(uaecptr params)
{
  const uaecptr src = nf_get_param(params, 0);
  const int32_t stride = (int32_t)nf_get_param(params, 1);
  const int32_t sw = (int32_t)nf_get_param(params, 2);
  const int32_t sh = (int32_t)nf_get_param(params, 3);
  const int32_t ox = (int32_t)nf_get_param(params, 4);
  const int32_t oy = (int32_t)nf_get_param(params, 5);
  int32_t cx0 = (int32_t)nf_get_param(params, 6);
  int32_t cy0 = (int32_t)nf_get_param(params, 7);
  int32_t cx1 = cx0 + (int32_t)nf_get_param(params, 8);
  int32_t cy1 = cy0 + (int32_t)nf_get_param(params, 9);
  const uint32_t bpp = nf_get_param(params, 10);
  const uint32_t bytes = fvdi_bytes_per_pixel();

  if (cx1 <= cx0 || cy1 <= cy0)
    return 1;                           /* nothing to do: a probe */
  if ((bpp != 16 && bpp != 32) || bytes != bpp / 8 || sw <= 0 || sh <= 0 ||
      stride < sw * (int32_t)bytes)
    return 0;
  if (src < NF_ST_RAM_SIZE)
    return 0;                           /* the board's RAM: not ours to read */

  /* the doubled picture, the clip and the screen, intersected */
  if (cx0 < ox) cx0 = ox;
  if (cy0 < oy) cy0 = oy;
  if (cx1 > ox + 2 * sw) cx1 = ox + 2 * sw;
  if (cy1 > oy + 2 * sh) cy1 = oy + 2 * sh;
  if (cx0 < 0) cx0 = 0;
  if (cy0 < 0) cy0 = 0;
  if (cx1 > (int32_t)pistorm_fvdi_width()) cx1 = (int32_t)pistorm_fvdi_width();
  if (cy1 > (int32_t)pistorm_fvdi_height()) cy1 = (int32_t)pistorm_fvdi_height();
  if (cx1 <= cx0 || cy1 <= cy0)
    return 1;

  /* the source rows this needs must all be Pi memory */
  const int32_t sy0 = (cy0 - oy) >> 1, sy1 = (cy1 - 1 - oy) >> 1;
  uae_u8 *sbase;
  if (!nf_host_ram_ptr(src + (uaecptr)(sy0 * stride),
                       (uint32_t)((sy1 - sy0) * stride + sw * (int32_t)bytes), &sbase))
    return 0;

  const int32_t w = cx1 - cx0;
  const bool m = fvdi_mouse_obscure_rect(cx0, cy0, w, cy1 - cy0);

  for (int32_t y = cy0; y < cy1; y++) {
    uint8_t *dp = fvdi_screen_span_ptr(cx0, y, w);
    if (!dp)
      continue;
    const int32_t sy = (y - oy) >> 1;
    /* the odd line of a pair is the even one again */
    if (y > cy0 && ((y - oy) & 1)) {
      memcpy(dp, dp - (size_t)pistorm_fvdi_width() * bytes, (size_t)w * bytes);
      fvdi_note_screen_span(cx0, y, w);
      continue;
    }
    const uae_u8 *sp = sbase + (size_t)(sy - sy0) * (size_t)stride;
    int32_t dx = cx0 - ox;              /* in doubled pixels */
    int32_t n = w;
    if (bytes == 4) {
      const uint32_t *s4 = (const uint32_t *)sp + (dx >> 1);
      uint32_t *d4 = (uint32_t *)dp;
      if (dx & 1) {                     /* starts on a block's right half */
        *d4++ = *s4++;
        n--;
      }
      for (; n >= 2; n -= 2) {
        const uint32_t p = *s4++;
        d4[0] = p;
        d4[1] = p;
        d4 += 2;
      }
      if (n)
        *d4 = *s4;
    } else {
      const uint16_t *s2 = (const uint16_t *)sp + (dx >> 1);
      uint16_t *d2 = (uint16_t *)dp;
      if (dx & 1) {
        *d2++ = *s2++;
        n--;
      }
      for (; n >= 2; n -= 2) {
        const uint16_t p = *s2++;
        d2[0] = p;
        d2[1] = p;
        d2 += 2;
      }
      if (n)
        *d2 = *s2;
    }
    fvdi_note_screen_span(cx0, y, w);
  }
  fvdi_mouse_unobscure(m);
  return 1;
}

/*
 * PS3D: a program's frames drawn on the Pi's GPU by the ps3d renderer
 * (platforms/atari/ps3d/ps3d_client.c, ps3d/ps3d.c, doc/PS3D.md). FRAME
 * puts the last finished picture into the program's window - its work
 * area at (x, y), through each of its visible rectangles, as
 * FVDI_SCALE2_TO_SCREEN does - then hands ps3d the new list. The picture
 * on the screen is one frame behind the list: the GPU draws while the 68k
 * works out the next one.
 */
static bool mp3_gemdos_to_host(const char *gem_in, char *out, size_t outsz);

static uae_u32 ps3d_frame(uaecptr params)
{
  const uaecptr list = nf_get_param(params, 0);
  const uint32_t bytes = nf_get_param(params, 1);
  const int32_t ox = (int32_t)nf_get_param(params, 2);
  const int32_t oy = (int32_t)nf_get_param(params, 3);
  const uaecptr clips = nf_get_param(params, 4);
  int32_t nclip = (int32_t)nf_get_param(params, 5);
  uae_u32 res = 0;
  int fw, fh;
  const uint8_t *pic = ps3d_take(&fw, &fh);

  if (!pic && (nf_get_param(params, 6) & 1))
    pic = ps3d_last(&fw, &fh);

  if (nclip > 64)
    nclip = 64;
  if (pic && fvdi_bytes_per_pixel() == 4 && nclip > 0) {
    uae_u8 *cp;
    if (nf_host_ram_ptr(clips, (uint32_t)nclip * 16, &cp)) {
      for (int32_t k = 0; k < nclip; k++) {
        const uae_u8 *c = cp + k * 16;
        int32_t cx0 = (int32_t)((uint32_t)c[0] << 24 | c[1] << 16 | c[2] << 8 | c[3]);
        int32_t cy0 = (int32_t)((uint32_t)c[4] << 24 | c[5] << 16 | c[6] << 8 | c[7]);
        int32_t cx1 = cx0 + (int32_t)((uint32_t)c[8] << 24 | c[9] << 16 | c[10] << 8 | c[11]);
        int32_t cy1 = cy0 + (int32_t)((uint32_t)c[12] << 24 | c[13] << 16 | c[14] << 8 | c[15]);
        /* the picture, the clip and the screen, intersected */
        if (cx0 < ox) cx0 = ox;
        if (cy0 < oy) cy0 = oy;
        if (cx1 > ox + fw) cx1 = ox + fw;
        if (cy1 > oy + fh) cy1 = oy + fh;
        if (cx0 < 0) cx0 = 0;
        if (cy0 < 0) cy0 = 0;
        if (cx1 > (int32_t)pistorm_fvdi_width()) cx1 = (int32_t)pistorm_fvdi_width();
        if (cy1 > (int32_t)pistorm_fvdi_height()) cy1 = (int32_t)pistorm_fvdi_height();
        if (cx1 <= cx0 || cy1 <= cy0)
          continue;
        const int32_t w = cx1 - cx0;
        const bool m = fvdi_mouse_obscure_rect(cx0, cy0, w, cy1 - cy0);
        for (int32_t y = cy0; y < cy1; y++) {
          uint8_t *dp = fvdi_screen_span_ptr(cx0, y, w);
          if (!dp)
            continue;
          memcpy(dp, pic + ((size_t)(y - oy) * (size_t)fw + (size_t)(cx0 - ox)) * 4, (size_t)w * 4);
          fvdi_note_screen_span(cx0, y, w);
        }
        fvdi_mouse_unobscure(m);
      }
      res |= 2;
    }
  }
  uae_u8 *lp;
  if (bytes >= 12 && bytes <= 512u * 1024u && nf_host_ram_ptr(list, bytes, &lp) &&
      ps3d_submit(lp, bytes) == 1)
    res |= 1;
  return res;
}

static uae_u32 nf_call_ps3d(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case PS3D_NF_VERSION:
      return PS3D_API_VERSION;
    case PS3D_NF_OPEN: {
      char gem[512], host[512];
      nf_read_string(nf_get_param(params, 0), gem, sizeof gem);
      if (!mp3_gemdos_to_host(gem, host, sizeof host)) {
        printf("[PS3D] %s is not on a HOSTFS drive\n", gem);
        return 0;
      }
      return (uae_u32)ps3d_open(host);
    }
    case PS3D_NF_STATUS:
      return (uae_u32)ps3d_state();
    case PS3D_NF_FRAME:
      return ps3d_frame(params);
    case PS3D_NF_CLOSE:
      ps3d_close();
      return 0;
    case PS3D_NF_STATS: {
      uint32_t d, r, f;
      uae_u8 *p;
      ps3d_stats(&d, &r, &f);
      if (!nf_host_ram_ptr(nf_get_param(params, 0), 16, &p))
        return 0;
      const uint32_t v[4] = { d, r, f, (uint32_t)ps3d_state() };
      for (int i = 0; i < 4; i++) {
        p[i * 4] = (uae_u8)(v[i] >> 24);
        p[i * 4 + 1] = (uae_u8)(v[i] >> 16);
        p[i * 4 + 2] = (uae_u8)(v[i] >> 8);
        p[i * 4 + 3] = (uae_u8)v[i];
      }
      return 1;
    }
  }
  return 0;
}

static uae_u32 nf_call_fvdi_inner(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case FVDI_GET_VERSION:
      return FVDIDRV_NFAPI_VERSION;

    case FVDI_GET_FBADDR:
      return pistorm_fvdi_fb_base();

    case FVDI_SET_RESOLUTION:
    {
      uae_u32 width = nf_get_param(params, 0);
      uae_u32 height = nf_get_param(params, 1);
      uae_u32 depth = nf_get_param(params, 2);
      int ok = pistorm_fvdi_set_mode(width, height, depth);
      return ok ? 0 : TOS_ENOSYS;
    }

    case FVDI_GET_WIDTH:
      return pistorm_fvdi_width();

    case FVDI_GET_HEIGHT:
      return pistorm_fvdi_height();

    case FVDI_GETBPP:
      return pistorm_fvdi_bpp();

    case FVDI_OPENWK:
      return 1;

    case FVDI_CLOSEWK:
      return 1;

    case FVDI_GET_HWCOLOR:
    {
      uae_u32 red = nf_get_param(params, 1);
      uae_u32 green = nf_get_param(params, 2);
      uae_u32 blue = nf_get_param(params, 3);
      /* 8bpp: the hardware value IS the palette index (ARAnyM
       * SoftVdiDriver::getHwColor) */
      uae_u32 pixel = (pistorm_fvdi_bpp() == 8)
                          ? (nf_get_param(params, 0) & 0xffu)
                          : fvdi_rgb_to_pixel(red, green, blue);
      uaecptr out = nf_get_param(params, 4);
      if (out)
        nf_write_long(out, pixel);
      return pixel;
    }

    case FVDI_SET_COLOR:
    {
      /* index, red, green, blue (VDI 0..1000), vwk. Only the 8bpp mode has
       * a palette; the index is a VDI pen, stored at its hardware slot -
       * the same VDI->TOS mapping aranym.sys's c_get_colour_8 applies when
       * it draws (ARAnyM SoftVdiDriver::setColor / toTosColors). */
      static const uint8_t tos_colours[16] =
          { 0, 255, 1, 2, 4, 6, 3, 5, 7, 8, 9, 10, 12, 14, 11, 13 };
      if (pistorm_fvdi_bpp() != 8)
        return 1;
      uint32_t idx = nf_get_param(params, 0);
      uint32_t c[3];
      for (int i = 0; i < 3; i++) {
        c[i] = (nf_get_param(params, 1 + i) * 255u + 500u) / 1000u;
        if (c[i] > 255u)
          c[i] = 255u;
      }
      idx = (idx < 16u) ? tos_colours[idx] : (idx == 255u ? 15u : idx);
      pistorm_fvdi_set_palette(idx, c[0], c[1], c[2]);
      return 1;
    }

    case FVDI_EVENT:
    {
      uae_u32 mode = nf_get_param(params, 0);
      if (mode == 0)
        return 0;
      if (mode == 1)
        return 1;

      uaecptr events = nf_get_param(params, 1);
      if (events)
        nf_write_long(events, 0);
      return 1;
    }

    case FVDI_MOUSE:
      return fvdi_mouse_call(params);

    case FVDI_GET_PIXEL:
    {
      uaecptr mfdb = nf_get_param(params, 1);
      int32_t x = (int32_t)nf_get_param(params, 2);
      int32_t y = (int32_t)nf_get_param(params, 3);
      if (!fvdi_mfdb_is_screen(mfdb))
        return fvdi_mfdb_get_pixel_nf(mfdb, x, y);
      bool gp_m = fvdi_mouse_obscure_rect(x, y, 1, 1);
      uae_u32 gp_v = fvdi_get_raw_pixel(x, y);
      fvdi_mouse_unobscure(gp_m);
      return gp_v;
    }

    case FVDI_PUT_PIXEL:
    {
      uaecptr vwk = nf_get_param(params, 0);
      uaecptr mfdb = nf_get_param(params, 1);
      int32_t x = (int32_t)nf_get_param(params, 2);
      int32_t y = (int32_t)nf_get_param(params, 3);
      uint32_t colour = nf_get_param(params, 4);
      if (vwk & 1u)
        return 0;
      bool screen = fvdi_mfdb_is_screen(mfdb);
      bool in_bounds = fvdi_xy_in_bounds(x, y);
      if (!screen) {
        bool direct = fvdi_mfdb_supported_direct(mfdb);
        if (direct)
          fvdi_mfdb_put_pixel_nf(mfdb, x, y, colour);
        return 1;
      }
      if (!in_bounds)
        return 1;
      bool pp_m = fvdi_mouse_obscure_rect(x, y, 1, 1);
      fvdi_put_raw_pixel(x, y, colour);
      fvdi_mouse_unobscure(pp_m);
      return 1;
    }

    case FVDI_EXPAND_AREA:
    {
      uaecptr src = nf_get_param(params, 1);
      int32_t src_x = (int32_t)nf_get_param(params, 2);
      int32_t src_y = (int32_t)nf_get_param(params, 3);
      uaecptr dst = nf_get_param(params, 4);
      int32_t dst_x = (int32_t)nf_get_param(params, 5);
      int32_t dst_y = (int32_t)nf_get_param(params, 6);
      int32_t w = (int32_t)nf_get_param(params, 7);
      int32_t h = (int32_t)nf_get_param(params, 8);
      unsigned mode = nf_get_param(params, 9);
      uint32_t fg = nf_get_param(params, 10);
      uint32_t bg = nf_get_param(params, 11);
      bool exp_m = fvdi_mfdb_is_screen(dst) &&
                   fvdi_mouse_obscure_rect(dst_x, dst_y, w, h);
      uae_u32 exp_r = fvdi_expand_mono(src, dst, src_x, src_y, dst_x, dst_y,
                                       w, h, mode, fg, bg);
      fvdi_mouse_unobscure(exp_m);
      return exp_r;
    }

    case FVDI_FILL_AREA:
    {
      uae_u32 vwk = nf_get_param(params, 0);
      int32_t x = (int32_t)nf_get_param(params, 1);
      int32_t y = (int32_t)nf_get_param(params, 2);
      int32_t w = (int32_t)nf_get_param(params, 3);
      int32_t h = (int32_t)nf_get_param(params, 4);
      uaecptr pattern = nf_get_param(params, 5);
      uint32_t fg = nf_get_param(params, 6);
      uint32_t bg = nf_get_param(params, 7);
      unsigned mode = nf_get_param(params, 8);
      fvdi_dest_begin(vwk);
      bool fill_m = false;
      uae_u32 fill_r;
      if (vwk & 1u) {
        if (((uint32_t)y & 0xffffu) != 0)
          fill_r = (uae_u32)-1;
        else {
          if (!g_fvdi_dest_mfdb)
            fill_m = fvdi_mouse_obscure_all();    /* span table: extent unknown */
          fill_r = fvdi_fill_table((uaecptr)(uint32_t)x,
                                   (int32_t)((uint32_t)y >> 16),
                                   pattern, fg, bg, mode);
        }
      } else {
        if (!g_fvdi_dest_mfdb)
          fill_m = fvdi_mouse_obscure_rect(x, y, w, h);
        fill_r = fvdi_fill_rect(x, y, w, h, pattern, fg, bg, mode);
      }
      fvdi_mouse_unobscure(fill_m);
      fvdi_dest_end();
      return fill_r;
    }

    case FVDI_BLIT_AREA:
    {
      uaecptr src = nf_get_param(params, 1);
      int32_t src_x = (int32_t)nf_get_param(params, 2);
      int32_t src_y = (int32_t)nf_get_param(params, 3);
      uaecptr dst = nf_get_param(params, 4);
      int32_t dst_x = (int32_t)nf_get_param(params, 5);
      int32_t dst_y = (int32_t)nf_get_param(params, 6);
      int32_t w = (int32_t)nf_get_param(params, 7);
      int32_t h = (int32_t)nf_get_param(params, 8);
      unsigned op = nf_get_param(params, 9);
      bool blit_m = false;
      static int trace = -1, shown;
      if (trace < 0) {
        const char *e = getenv("PISTORM_FVDI_BLIT_TRACE");
        trace = (e && *e == '1');
      }
      const uint64_t wc0 = trace ? pistorm_fvdi_write_count() : 0;
      if (fvdi_mfdb_is_screen(src))
        blit_m |= fvdi_mouse_obscure_rect(src_x, src_y, w, h);
      if (fvdi_mfdb_is_screen(dst))
        blit_m |= fvdi_mouse_obscure_rect(dst_x, dst_y, w, h);
      const uint64_t wc1 = trace ? pistorm_fvdi_write_count() : 0;
      const uint64_t bt0 = (int64_t)w * h >= 65536 ? get_time_us() : 0;
      uae_u32 blit_r = fvdi_blit_area(src, dst, src_x, src_y, dst_x, dst_y,
                                      w, h, op);
      if (bt0) {                        /* big ones, for the PSDOS stats */
        g_big_blit_n++;
        g_big_blit_us += get_time_us() - bt0;
        g_big_blit_px += (uint64_t)w * (uint64_t)h;
        g_big_blit_path = g_fvdi_blit_path;
      }
      const uint64_t wc2 = trace ? pistorm_fvdi_write_count() : 0;
      fvdi_mouse_unobscure(blit_m);
      /* PISTORM_FVDI_BLIT_TRACE=1: every raster copy, with what each side
       * was taken for, the path that did it, how many screen notes it
       * made (mouse hide / blit / mouse show) and the dirty rect as it
       * stands for the render afterwards - for a GEM menu whose
       * background never comes back. Only copies between the screen and
       * memory of 2000+ pixels (a menu's save-under and its restore), so
       * the desktop's icon and text blits at boot do not use up the 400. */
      if (trace && shown < 400 && (int64_t)w * h >= 2000 &&
          (!fvdi_mfdb_is_screen(src) || !fvdi_mfdb_is_screen(dst))) {
        shown++;
        const fvdi_mfdb_info_t *si = fvdi_mfdb_info(src);
        const fvdi_mfdb_info_t *di = fvdi_mfdb_info(dst);
        uint32_t r0, r1, px0, px1;
        pistorm_fvdi_peek_dirty(&r0, &r1, &px0, &px1);
        fprintf(stderr, "[FVDI] blit op %u %dx%d: src %s @%08X (%d,%d) -> dst %s @%08X (%d,%d)%s"
                        " via %s, notes +%llu/+%llu/+%llu, dirty rows %u-%u cols %u-%u (writes %llu)\n",
                op, w, h,
                !si ? "screen" : si->screen ? "screen*" : si->planar ? "mem-planar" : si->stdfmt ? "mem-std" : "mem",
                si ? si->base : 0u, src_x, src_y,
                !di ? "screen" : di->screen ? "screen*" : di->planar ? "mem-planar" : di->stdfmt ? "mem-std" : "mem",
                di ? di->base : 0u, dst_x, dst_y,
                blit_r ? "" : "  NOT DONE",
                g_fvdi_blit_path,
                (unsigned long long)(wc1 - wc0), (unsigned long long)(wc2 - wc1),
                (unsigned long long)(pistorm_fvdi_write_count() - wc2),
                r0, r1, px0, px1 ? px1 - 1 : 0,
                (unsigned long long)pistorm_fvdi_write_count());
        const fvdi_mfdb_info_t *mi = si && !si->screen ? si : di && !di->screen ? di : NULL;
        if (mi)
          fprintf(stderr, "[FVDI]   mem MFDB @%08X: %ux%u wdwidth %u standard %u planes %u -> %s, %u byte/px, row %u bytes\n",
                  mi->base, mi->width, mi->height, mi->wdwidth, mi->standard, mi->bpp,
                  !mi->addressable ? "NOT addressable" :
                  mi->stdfmt ? "standard format" :
                  mi->standard ? "standard format (declined)" : "direct",
                  mi->pixel_bytes, mi->row_bytes);
      }
      return blit_r;
    }

    case FVDI_LINE:
    {
      uaecptr vwk = nf_get_param(params, 0);
      int32_t x1 = (int32_t)nf_get_param(params, 1);
      int32_t y1 = (int32_t)nf_get_param(params, 2);
      int32_t x2 = (int32_t)nf_get_param(params, 3);
      int32_t y2 = (int32_t)nf_get_param(params, 4);
      uint16_t pattern = (uint16_t)nf_get_param(params, 5);
      uint32_t fg = nf_get_param(params, 6);
      uint32_t bg = nf_get_param(params, 7);
      unsigned mode = nf_get_param(params, 8);
      uaecptr clip = nf_get_param(params, 9);

      fvdi_dest_begin((uae_u32)vwk);
      bool line_m = false;
      uae_u32 line_r;
      if (vwk & 1u) {
        if (!g_fvdi_dest_mfdb)
          line_m = fvdi_mouse_obscure_all();      /* line table: extent unknown */
        line_r = fvdi_draw_line_table((uaecptr)(uint32_t)x1, (uint32_t)y1,
                                      (uaecptr)(uint32_t)y2, (uint32_t)x2 & 0xffffu,
                                      fg, bg, pattern, mode, clip);
      } else if (!fvdi_line_coords_plausible(x1, y1, x2, y2))
        line_r = 1;
      else {
        if (!g_fvdi_dest_mfdb) {
          int32_t bx0 = x1 < x2 ? x1 : x2, bx1 = x1 < x2 ? x2 : x1;
          int32_t by0 = y1 < y2 ? y1 : y2, by1 = y1 < y2 ? y2 : y1;
          line_m = fvdi_mouse_obscure_rect(bx0, by0, bx1 - bx0 + 1, by1 - by0 + 1);
        }
        line_r = fvdi_draw_line(x1, y1, x2, y2, fg, bg, pattern, mode, clip);
      }
      fvdi_mouse_unobscure(line_m);
      fvdi_dest_end();
      return line_r;
    }

    case FVDI_FILL_POLYGON:
    {
      uae_u32 vwk = nf_get_param(params, 0);
      uaecptr points = nf_get_param(params, 1);
      int32_t count = (int32_t)nf_get_param(params, 2);
      uaecptr index = nf_get_param(params, 3);
      int32_t moves = (int32_t)nf_get_param(params, 4);
      uaecptr pattern = nf_get_param(params, 5);
      uint32_t fg = nf_get_param(params, 6);
      uint32_t bg = nf_get_param(params, 7);
      unsigned mode = nf_get_param(params, 8);
      uaecptr clip = nf_get_param(params, 10);
      if (vwk & 1u)
        return (uae_u32)-1;
      fvdi_dest_begin(vwk);
      bool poly_m = false;
      if (!g_fvdi_dest_mfdb)
        poly_m = fvdi_mouse_obscure_all();
      uae_u32 poly_r = fvdi_fill_polygon(points, count, index, moves,
                                         pattern, fg, bg, mode, clip);
      fvdi_mouse_unobscure(poly_m);
      fvdi_dest_end();
      return poly_r;
    }

    case FVDI_TEXT_AREA:
    {
      /* Deliberately declined (fvdi_text_area() below is kept but unused).
       *
       * Returning 0 makes the fVDI engine render the whole string into a
       * temporary mono buffer and issue ONE vrt_cpyfm, i.e. one
       * FVDI_EXPAND_AREA per string - which after the run-oriented expand
       * loop above is faster than the per-pixel text_area() renderer would
       * be. aranym.sys also pre-filters this call hard (drivers/aranym/
       * dispatch.c: no text effects, no offset table, unpacked bitmap font,
       * cell width exactly 8), so implementing it host-side would only ever
       * capture the GEM system font and never the antialiased FreeType text
       * that XaAES actually draws. ARAnyM declines it for the same reason.
       *
       * Two caveats worth knowing if this is ever revisited:
       *  - the engine falls back to one vrt_cpyfm *per character* when
       *    asm_allocate_block() fails, so `blocks` / `blocksize` in fvdi.sys
       *    matter for text throughput;
       *  - antialiased FT2 text is always one EXPAND_AREA per glyph with
       *    standard=0x0100 / nplanes=8 (chunky alpha), which fvdi_expand_mono
       *    rejects - collapsing that would need a guest-driver change, not a
       *    host one. */
      return 0;
    }

    case FVDI_GETCOMPONENT:
      return 0;

    case FVDI_SCALE2_TO_SCREEN:
      return fvdi_scale2_to_screen(params);
  }

  return TOS_ENOSYS;
}

static uae_u32 nf_call_hostfs(uae_u32 subid, uaecptr params)
{
  if (!hostfs_is_enabled())
    return 0;

  switch (subid) {
    case HOSTFS_GET_VERSION:
      HOSTFS_LOG("[NF] HOSTFS.GET_VERSION -> %u\n", HOSTFS_NFAPI_VERSION);
      return HOSTFS_NFAPI_VERSION;

    case HOSTFS_GET_DRIVE_BITS:
    {
      uae_u32 bits = hostfs_drive_bits();
      HOSTFS_LOG("[NF] HOSTFS.GET_DRIVE_BITS -> 0x%08X\n", bits);
      return bits;
    }

    case HOSTFS_XFS_INIT:
    {
      uae_u32 dev = nf_get_param(params, 0);
      uaecptr mountpoint = nf_get_param(params, 1);
      uae_u32 half_sensitive = nf_get_param(params, 3);
      uaecptr filesys = nf_get_param(params, 4);
      uaecptr filesys_devdrv = nf_get_param(params, 5);
      int idx = hostfs_drive_index_from_dev(dev);
      if (idx < 0)
        idx = hostfs_drive_index_from_mountpoint(mountpoint);
      if (idx < 0 ||
          !g_nf_config.hostfs[idx].enabled ||
          !g_nf_config.hostfs[idx].path[0]) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_INIT dev=%u -> EDRIVE\n", dev);
        return TOS_EDRIVE;
      }

      hostdos_note_mint();           /* MiNT owns trap #1 from here on */
      g_hostfs_mounts[idx].mounted = true;
      g_hostfs_mounts[idx].dev = dev ? (uint16_t)dev : (uint16_t)(HOSTFS_MINT_DEV_BASE + idx);
      g_hostfs_mounts[idx].fs_ptr = filesys;
      g_hostfs_mounts[idx].fs_devdrv_ptr = filesys_devdrv;
      g_hostfs_mounts[idx].root_cookie = g_hostfs_next_cookie++;
      g_hostfs_mounts[idx].drive = &g_nf_config.hostfs[idx];
      nf_read_string(mountpoint, g_hostfs_mounts[idx].mountpoint,
                     sizeof(g_hostfs_mounts[idx].mountpoint));

      HOSTFS_LOG("[NF] HOSTFS.XFS_INIT dev=%u idx=%d mount='%s' path='%s' half=%u fs=0x%08X devdrv=0x%08X -> 0\n",
                 dev, idx, g_hostfs_mounts[idx].mountpoint,
                 g_nf_config.hostfs[idx].path, half_sensitive,
                 filesys, filesys_devdrv);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_ROOT:
    {
      uae_u32 dev = nf_get_param(params, 0);
      uaecptr cookie = nf_get_param(params, 1);
      int idx = hostfs_mounted_index_from_dev(dev);
      if (idx < 0 && dev < ATARI_NATFEAT_HOSTFS_MAX_DRIVES &&
          g_hostfs_mounts[dev].mounted)
        idx = (int)dev;
      if (idx < 0 || !g_hostfs_mounts[idx].mounted || !cookie) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_ROOT dev=%u cookie=0x%08X -> EDRIVE\n",
                dev, cookie);
        return TOS_EDRIVE;
      }

      g_hostfs_mounts[idx].dev = (uint16_t)dev;
      hostfs_write_cookie(cookie,
                          g_hostfs_mounts[idx].fs_ptr,
                          g_hostfs_mounts[idx].dev,
                          0,
                          g_hostfs_mounts[idx].root_cookie);
      HOSTFS_LOG("[NF] HOSTFS.XFS_ROOT dev=%u cookie=0x%08X index=%u -> 0\n",
              dev, cookie, g_hostfs_mounts[idx].root_cookie);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_LOOKUP:
    {
      uaecptr dir_cookie = nf_get_param(params, 0);
      uaecptr name_ptr = nf_get_param(params, 1);
      uaecptr out_cookie = nf_get_param(params, 2);
      char name[256];
      char resolved[HOSTFS_HOST_PATH_MAX];
      struct stat st;
      int idx = hostfs_mounted_index_from_cookie(dir_cookie);
      const char *base = hostfs_path_from_cookie(dir_cookie);

      nf_read_string(name_ptr, name, sizeof(name));
      if (idx < 0 || !base || !out_cookie || !hostfs_name_is_safe(name)) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_LOOKUP dir=0x%08X name='%s' out=0x%08X -> ENOENT\n",
                dir_cookie, name, out_cookie);
        return TOS_ENOENT;
      }

      if (name[0] == '\0' || strcmp(name, ".") == 0) {
        hostfs_copy_cookie(out_cookie, dir_cookie);
        HOSTFS_LOG("[NF] HOSTFS.XFS_LOOKUP dir=0x%08X name='%s' -> same index=%u\n",
                dir_cookie, name, nf_read_long(out_cookie + 8));
        return TOS_E_OK;
      }

      if (strcmp(name, "..") == 0) {
        const char *root = g_hostfs_mounts[idx].drive ? g_hostfs_mounts[idx].drive->path : NULL;
        char parent[HOSTFS_HOST_PATH_MAX];
        if (!root || hostfs_same_path(base, root) ||
            !hostfs_parent_path(parent, sizeof(parent), base) ||
            hostfs_same_path(parent, root)) {
          hostfs_write_cookie(out_cookie,
                              g_hostfs_mounts[idx].fs_ptr,
                              (uae_u16)nf_read_word(dir_cookie + 4),
                              0,
                              g_hostfs_mounts[idx].root_cookie);
          HOSTFS_LOG("[NF] HOSTFS.XFS_LOOKUP name='..' path='%s' -> root index=%u\n",
                  base, g_hostfs_mounts[idx].root_cookie);
          return TOS_E_OK;
        }

        hostfs_node_t *parent_node = hostfs_alloc_path_node(idx,
                                                           (uae_u16)nf_read_word(dir_cookie + 4),
                                                           parent);
        if (!parent_node)
          return TOS_ENOSYS;
        hostfs_write_cookie(out_cookie,
                            g_hostfs_mounts[idx].fs_ptr,
                            parent_node->dev,
                            0,
                            parent_node->cookie);
        HOSTFS_LOG("[NF] HOSTFS.XFS_LOOKUP name='..' path='%s' out=0x%08X index=%u -> 0\n",
                parent_node->path, out_cookie, parent_node->cookie);
        return TOS_E_OK;
      }

      if (!hostfs_resolve_child(resolved, sizeof(resolved), base, name) ||
          stat(resolved, &st) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_LOOKUP base='%s' name='%s' path='%s' errno=%d -> ENOENT\n",
                base, name, resolved, errno);
        return TOS_ENOENT;
      }

      hostfs_node_t *node = hostfs_alloc_path_node(idx,
                                                   (uae_u16)nf_read_word(dir_cookie + 4),
                                                   resolved);
      if (!node)
        return TOS_ENOSYS;

      hostfs_write_cookie(out_cookie,
                          g_hostfs_mounts[idx].fs_ptr,
                          node->dev,
                          0,
                          node->cookie);
      HOSTFS_LOG("[NF] HOSTFS.XFS_LOOKUP name='%s' path='%s' out=0x%08X index=%u -> 0\n",
              name, node->path, out_cookie, node->cookie);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_GETNAME:
    {
      uaecptr rel_cookie = nf_get_param(params, 0);
      uaecptr dir_cookie = nf_get_param(params, 1);
      uaecptr path_ptr = nf_get_param(params, 2);
      uae_u32 size = nf_get_param(params, 3);
      const char *rel_path = hostfs_path_from_cookie(rel_cookie);
      const char *dir_path = hostfs_path_from_cookie(dir_cookie);
      const char *relative = NULL;
      char atari_path[HOSTFS_HOST_PATH_MAX];
      uae_u32 out = 0;

      if (!rel_path || !dir_path || !path_ptr || size == 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_GETNAME rel=0x%08X dir=0x%08X path=0x%08X size=%u -> ENOENT\n",
                rel_cookie, dir_cookie, path_ptr, size);
        return TOS_ENOENT;
      }

      if (!hostfs_path_under(rel_path, dir_path, &relative)) {
        int idx = hostfs_mounted_index_from_cookie(dir_cookie);
        if (idx >= 0 && g_hostfs_mounts[idx].drive)
          hostfs_path_under(g_hostfs_mounts[idx].drive->path, dir_path, &relative);
      }
      if (!relative)
        relative = dir_path;

      if (relative[0] == '\0')
        atari_path[out++] = '\\';
      else {
        if (relative[0] != '/')
          atari_path[out++] = '\\';
        for (const char *p = relative; *p && out + 1 < sizeof(atari_path); p++)
          atari_path[out++] = (*p == '/') ? '\\' : *p;
      }
      atari_path[out] = '\0';

      if (strlen(atari_path) + 1 > size) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_GETNAME rel='%s' dir='%s' -> ERANGE '%s'\n",
                rel_path, dir_path, atari_path);
        return TOS_ERANGE;
      }

      nf_write_string(path_ptr, size, atari_path);
      HOSTFS_LOG("[NF] HOSTFS.XFS_GETNAME rel='%s' dir='%s' -> '%s'\n",
              rel_path, dir_path, atari_path);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_GETXATTR:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uaecptr xattr = nf_get_param(params, 1);
      int idx = hostfs_mounted_index_from_cookie(cookie);
      const char *path = hostfs_path_from_cookie(cookie);
      struct stat st;

      if (idx < 0 || !xattr || !path) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_GETXATTR cookie=0x%08X xattr=0x%08X -> ENOENT\n",
                cookie, xattr);
        return TOS_ENOENT;
      }

      if (stat(path, &st) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_GETXATTR path='%s' -> ENOENT\n",
                path);
        return TOS_ENOENT;
      }

      hostfs_write_xattr(xattr, &st);
      HOSTFS_LOG("[NF] HOSTFS.XFS_GETXATTR path='%s' xattr=0x%08X mode=0%o size=%llu -> 0\n",
              path, xattr,
              (unsigned)hostfs_mode_to_mint(st.st_mode),
              (unsigned long long)st.st_size);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_GETDEV:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uaecptr devspecial = nf_get_param(params, 1);
      int idx = hostfs_mounted_index_from_cookie(cookie);

      if (idx < 0 || !g_hostfs_mounts[idx].fs_devdrv_ptr) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_GETDEV cookie=0x%08X devspecial=0x%08X -> EDRIVE\n",
                cookie, devspecial);
        return TOS_EDRIVE;
      }

      if (devspecial)
        nf_write_long(devspecial, 0);
      HOSTFS_LOG("[NF] HOSTFS.XFS_GETDEV cookie=0x%08X devspecial=0x%08X -> 0x%08X\n",
              cookie, devspecial, g_hostfs_mounts[idx].fs_devdrv_ptr);
      return g_hostfs_mounts[idx].fs_devdrv_ptr;
    }

    case HOSTFS_XFS_OPENDIR:
    {
      uaecptr dirh = nf_get_param(params, 0);
      uae_u16 flags = (uae_u16)nf_get_param(params, 1);
      int idx = hostfs_mounted_index_from_cookie(dirh);
      const char *path = hostfs_path_from_cookie(dirh);
      struct stat st;

      if (idx < 0 || !dirh || !path || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_OPENDIR dir=0x%08X path='%s' -> ENOENT\n",
                dirh, path ? path : "(null)");
        return TOS_ENOENT;
      }

      hostfs_dir_t *host_dir = hostfs_alloc_dir();
      if (!host_dir)
        return TOS_ENHNDL;

      host_dir->dir = opendir(path);
      if (!host_dir->dir) {
        hostfs_close_dir(host_dir);
        HOSTFS_LOG("[NF] HOSTFS.XFS_OPENDIR path='%s' errno=%d -> ENOENT\n",
                path, errno);
        return TOS_ENOENT;
      }

      host_dir->dev = nf_read_word(dirh + 4);
      host_dir->mount_index = idx;
      strncpy(host_dir->path, path, sizeof(host_dir->path) - 1);
      host_dir->path[sizeof(host_dir->path) - 1] = '\0';
      hostfs_write_dir_index(dirh, 0);
      hostfs_write_dir_flags(dirh, flags);
      hostfs_write_dir_id(dirh, host_dir->id);

      HOSTFS_LOG("[NF] HOSTFS.XFS_OPENDIR path='%s' dir=0x%08X id=%u flags=0x%04X -> 0\n",
              host_dir->path, dirh, host_dir->id, flags);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_READDIR:
    {
      uaecptr dirh = nf_get_param(params, 0);
      uaecptr name_ptr = nf_get_param(params, 1);
      uae_u32 name_len = nf_get_param(params, 2);
      uaecptr out_cookie = nf_get_param(params, 3);
      hostfs_dir_t *host_dir = dirh ? hostfs_dir_from_id(hostfs_dir_id(dirh)) : NULL;
      struct dirent *entry;
      char child_path[HOSTFS_HOST_PATH_MAX];
      char tos_name[14];
      const char *guest_name = NULL;
      uae_u32 guest_name_offset = 0;

      if (!host_dir || !host_dir->dir || !name_ptr || name_len == 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_READDIR dir=0x%08X id=%u -> ENOENT\n",
                dirh, dirh ? hostfs_dir_id(dirh) : 0);
        return TOS_ENOENT;
      }

      do {
        entry = readdir(host_dir->dir);
        if (!entry) {
          HOSTFS_LOG("[NF] HOSTFS.XFS_READDIR dir=0x%08X id=%u -> ENMFIL\n",
                  dirh, host_dir->id);
          return TOS_ENMFIL;
        }
      } while (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0);

      if (snprintf(child_path, sizeof(child_path), "%s/%s",
                   host_dir->path, entry->d_name) >= (int)sizeof(child_path))
        return TOS_ERANGE;

      if (hostfs_dir_flags(dirh) == 0) {
        guest_name = entry->d_name;
        guest_name_offset = 4;
        if (name_len < strlen(guest_name) + 5)
          return TOS_ERANGE;
      } else {
        hostfs_make_tos_name(tos_name, sizeof(tos_name), entry->d_name);
        guest_name = tos_name;
        guest_name_offset = 0;
        if (name_len < strlen(guest_name) + 1)
          return TOS_ERANGE;
      }

      hostfs_node_t *node = hostfs_alloc_path_node(host_dir->mount_index,
                                                   host_dir->dev, child_path);
      if (!node)
        return TOS_ENOSYS;

      if (out_cookie) {
        hostfs_write_cookie(out_cookie,
                            g_hostfs_mounts[host_dir->mount_index].fs_ptr,
                            node->dev,
                            0,
                            node->cookie);
      }

      if (hostfs_dir_flags(dirh) == 0) {
        nf_write_long(name_ptr, (uae_u32)entry->d_ino);
      }
      nf_write_string(name_ptr + guest_name_offset, name_len - guest_name_offset, guest_name);

      hostfs_write_dir_index(dirh, (uae_u16)(hostfs_dir_index(dirh) + 1));
      HOSTFS_LOG("[NF] HOSTFS.XFS_READDIR path='%s' name='%s' dir=0x%08X index=%u cookie=%u -> 0\n",
              host_dir->path, entry->d_name, dirh, hostfs_dir_index(dirh), node->cookie);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_REWINDDIR:
    {
      uaecptr dirh = nf_get_param(params, 0);
      hostfs_dir_t *host_dir = dirh ? hostfs_dir_from_id(hostfs_dir_id(dirh)) : NULL;
      if (!host_dir || !host_dir->dir)
        return TOS_ENOENT;
      rewinddir(host_dir->dir);
      hostfs_write_dir_index(dirh, 0);
      HOSTFS_LOG("[NF] HOSTFS.XFS_REWINDDIR dir=0x%08X id=%u -> 0\n",
              dirh, host_dir->id);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_CLOSEDIR:
    {
      uaecptr dirh = nf_get_param(params, 0);
      hostfs_dir_t *host_dir = dirh ? hostfs_dir_from_id(hostfs_dir_id(dirh)) : NULL;
      uae_u32 id = dirh ? hostfs_dir_id(dirh) : 0;
      if (!host_dir)
        return TOS_ENOENT;
      hostfs_close_dir(host_dir);
      if (dirh)
        hostfs_write_dir_id(dirh, 0);
      HOSTFS_LOG("[NF] HOSTFS.XFS_CLOSEDIR dir=0x%08X id=%u -> 0\n",
              dirh, id);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_PATHCONF:
    {
      uaecptr cookie = nf_get_param(params, 0);
      int which = (int)(int32_t)nf_get_param(params, 1);
      const char *path = hostfs_path_from_cookie(cookie);
      long value = -1;

      if (!path) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_PATHCONF cookie=0x%08X which=%d -> ENOENT\n",
                cookie, which);
        return TOS_ENOENT;
      }

      switch (which) {
        case -1: /* DP_INQUIRE */
          value = HOSTFS_PATHCONF_MAX;
          break;
        case 0: /* DP_IOPEN */
          value = 0x7fffffffL;
          break;
        case 1: /* DP_MAXLINKS */
          errno = 0;
          value = pathconf(path, _PC_LINK_MAX);
          if (value < 0 && errno)
            value = 1;
          break;
        case 2: /* DP_PATHMAX */
          value = HOSTFS_HOST_PATH_MAX - 1;
          break;
        case 3: /* DP_NAMEMAX */
          errno = 0;
          value = pathconf(path, _PC_NAME_MAX);
          if (value < 0 && errno)
            value = NAME_MAX;
          break;
        case 4: /* DP_ATOMIC */
#ifdef _PC_PIPE_BUF
          errno = 0;
          value = pathconf(path, _PC_PIPE_BUF);
          if (value < 0 && errno)
            value = 512;
#else
          value = 512;
#endif
          break;
        case 5: /* DP_TRUNC */
          value = 0; /* DP_NOTRUNC */
          break;
        case 6: /* DP_CASE */
          value = 2; /* DP_CASEINSENS: lookup preserves case but accepts case-insensitive names */
          break;
        case 7: /* DP_MODEATTR */
          value = 0x0fffffdfL;
          break;
        case 8: /* DP_XATTRFIELDS */
          value = 0x00000ffbL;
          break;
        case 9: /* DP_VOLNAMEMAX */
          value = 0;
          break;
        default:
          HOSTFS_LOG("[NF] HOSTFS.XFS_PATHCONF path='%s' which=%d -> ENOSYS\n",
                  path, which);
          return TOS_ENOSYS;
      }

      HOSTFS_LOG("[NF] HOSTFS.XFS_PATHCONF path='%s' which=%d -> %ld\n",
              path, which, value);
      return (uae_u32)value;
    }

    case HOSTFS_XFS_DFREE:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uaecptr diskinfo = nf_get_param(params, 1);
      const char *path = hostfs_path_from_cookie(cookie);
      struct statvfs svfs;

      if (!path || !diskinfo || statvfs(path, &svfs) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_DFREE cookie=0x%08X diskinfo=0x%08X -> ENOENT\n",
                cookie, diskinfo);
        return TOS_ENOENT;
      }

      nf_write_long(diskinfo + 0, svfs.f_bavail > 0xffffffffULL ? 0xffffffffu : (uae_u32)svfs.f_bavail);
      nf_write_long(diskinfo + 4, svfs.f_blocks > 0xffffffffULL ? 0xffffffffu : (uae_u32)svfs.f_blocks);
      nf_write_long(diskinfo + 8, svfs.f_bsize ? (uae_u32)svfs.f_bsize : 512u);
      nf_write_long(diskinfo + 12, 1);
      HOSTFS_LOG("[NF] HOSTFS.XFS_DFREE path='%s' diskinfo=0x%08X -> 0\n",
              path, diskinfo);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_STAT64:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uaecptr statp = nf_get_param(params, 1);
      const char *path = hostfs_path_from_cookie(cookie);
      struct stat st;

      if (!path || !statp || stat(path, &st) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_STAT64 cookie=0x%08X stat=0x%08X -> ENOENT\n",
                cookie, statp);
        return TOS_ENOENT;
      }

      hostfs_write_stat64(statp, &st);
      HOSTFS_LOG("[NF] HOSTFS.XFS_STAT64 path='%s' stat=0x%08X size=%llu -> 0\n",
              path, statp, (unsigned long long)st.st_size);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_READLABEL:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uaecptr buffer = nf_get_param(params, 1);
      uae_u32 len = nf_get_param(params, 2);
      const char *path = hostfs_path_from_cookie(cookie);
      if (!path || !buffer || len == 0)
        return TOS_ENOENT;
      nf_write_string(buffer, len, hostfs_basename(path));
      HOSTFS_LOG("[NF] HOSTFS.XFS_READLABEL path='%s' -> '%s'\n",
              path, hostfs_basename(path));
      return TOS_E_OK;
    }

    case HOSTFS_XFS_FSCNTL:
    {
      uaecptr dir_cookie = nf_get_param(params, 0);
      uaecptr name_ptr = nf_get_param(params, 1);
      uae_u16 cmd = (uae_u16)nf_get_param(params, 2);
      uaecptr arg = nf_get_param(params, 3);
      int idx = hostfs_mounted_index_from_cookie(dir_cookie);

      (void)name_ptr;
      if (idx < 0)
        return TOS_EDRIVE;
      if (cmd == MINT_MX_KER_XFSNAME && arg) {
        nf_write_string(arg, 16, "hostfs");
        HOSTFS_LOG("[NF] HOSTFS.XFS_FSCNTL XFSNAME -> hostfs\n");
        return TOS_E_OK;
      }
      HOSTFS_LOG("[NF] HOSTFS.XFS_FSCNTL cmd=0x%04X -> ENOSYS\n", cmd);
      return TOS_ENOSYS;
    }

    case HOSTFS_XFS_CREATE:
    {
      /* (dir cookie, name, mode, attrib, out cookie): make the empty file;
       * DEV_OPEN then opens it (ARAnyM's order) */
      uaecptr dir_cookie = nf_get_param(params, 0);
      uaecptr name_ptr = nf_get_param(params, 1);
      uae_u16 mode = (uae_u16)nf_get_param(params, 2);
      uae_u16 attrib = (uae_u16)nf_get_param(params, 3);
      uaecptr out_cookie = nf_get_param(params, 4);
      char name[256], path[HOSTFS_HOST_PATH_MAX];
      int idx = hostfs_mounted_index_from_cookie(dir_cookie);
      const char *base = hostfs_path_from_cookie(dir_cookie);

      nf_read_string(name_ptr, name, sizeof(name));
      if (idx < 0 || !base || !out_cookie)
        return TOS_EPTHNF;
      if (hostfs_mount_readonly(idx))
        return TOS_EROFS;
      if (!hostfs_name_is_safe(name) ||
          !hostfs_child_path(path, sizeof(path), base, name))
        return TOS_EACCDN;
      mode_t perm = mode & 0777;
      if (!perm)
        perm = 0644;
      if (attrib & 0x01)              /* FA_RDONLY */
        perm &= ~0222u;
      int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, perm);
      if (fd < 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_CREATE '%s' errno=%d\n", path, errno);
        return hostfs_errno_to_tos(errno, TOS_EACCDN);
      }
      close(fd);
      hostfs_give_to_parent_owner(path);
      hostfs_node_t *node = hostfs_alloc_path_node(idx,
                                                   (uae_u16)nf_read_word(dir_cookie + 4),
                                                   path);
      if (!node)
        return TOS_ENSMEM;
      hostfs_write_cookie(out_cookie, g_hostfs_mounts[idx].fs_ptr,
                          node->dev, 0, node->cookie);
      HOSTFS_LOG("[NF] HOSTFS.XFS_CREATE '%s' mode=%o -> 0\n", path, (unsigned)perm);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_MKDIR:
    {
      uaecptr dir_cookie = nf_get_param(params, 0);
      uaecptr name_ptr = nf_get_param(params, 1);
      uae_u16 mode = (uae_u16)nf_get_param(params, 2);
      char name[256], path[HOSTFS_HOST_PATH_MAX];
      int idx = hostfs_mounted_index_from_cookie(dir_cookie);
      const char *base = hostfs_path_from_cookie(dir_cookie);

      nf_read_string(name_ptr, name, sizeof(name));
      if (idx < 0 || !base)
        return TOS_EPTHNF;
      if (hostfs_mount_readonly(idx))
        return TOS_EROFS;
      if (!hostfs_name_is_safe(name) ||
          !hostfs_child_path(path, sizeof(path), base, name))
        return TOS_EACCDN;
      mode_t perm = mode & 0777;
      if (!perm)
        perm = 0755;
      if (mkdir(path, perm) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_MKDIR '%s' errno=%d\n", path, errno);
        return hostfs_errno_to_tos(errno, TOS_EACCDN);
      }
      hostfs_give_to_parent_owner(path);
      HOSTFS_LOG("[NF] HOSTFS.XFS_MKDIR '%s' -> 0\n", path);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_RMDIR:
    case HOSTFS_XFS_REMOVE:
    {
      uaecptr dir_cookie = nf_get_param(params, 0);
      uaecptr name_ptr = nf_get_param(params, 1);
      char name[256], path[HOSTFS_HOST_PATH_MAX];
      int idx = hostfs_mounted_index_from_cookie(dir_cookie);
      const char *base = hostfs_path_from_cookie(dir_cookie);
      bool dir = subid == HOSTFS_XFS_RMDIR;

      nf_read_string(name_ptr, name, sizeof(name));
      if (idx < 0 || !base)
        return TOS_EPTHNF;
      if (hostfs_mount_readonly(idx))
        return TOS_EROFS;
      if (!hostfs_name_is_safe(name) ||
          !hostfs_resolve_child(path, sizeof(path), base, name))
        return dir ? TOS_EPTHNF : TOS_EFILNF;
      if ((dir ? rmdir(path) : unlink(path)) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_%s '%s' errno=%d\n", dir ? "RMDIR" : "REMOVE",
                   path, errno);
        return hostfs_errno_to_tos(errno, TOS_EACCDN);
      }
      HOSTFS_LOG("[NF] HOSTFS.XFS_%s '%s' -> 0\n", dir ? "RMDIR" : "REMOVE", path);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_RENAME:
    {
      /* (old dir cookie, old name, new dir cookie, new name) */
      uaecptr odir = nf_get_param(params, 0);
      uaecptr oname_ptr = nf_get_param(params, 1);
      uaecptr ndir = nf_get_param(params, 2);
      uaecptr nname_ptr = nf_get_param(params, 3);
      char oname[256], nname[256];
      char opath[HOSTFS_HOST_PATH_MAX], npath[HOSTFS_HOST_PATH_MAX];
      int oidx = hostfs_mounted_index_from_cookie(odir);
      int nidx = hostfs_mounted_index_from_cookie(ndir);
      const char *obase = hostfs_path_from_cookie(odir);
      const char *nbase = hostfs_path_from_cookie(ndir);

      nf_read_string(oname_ptr, oname, sizeof(oname));
      nf_read_string(nname_ptr, nname, sizeof(nname));
      if (oidx < 0 || nidx < 0 || !obase || !nbase)
        return TOS_EPTHNF;
      if (oidx != nidx)
        return TOS_ENSAME;
      if (hostfs_mount_readonly(oidx))
        return TOS_EROFS;
      if (!hostfs_name_is_safe(oname) || !hostfs_name_is_safe(nname) ||
          !hostfs_resolve_child(opath, sizeof(opath), obase, oname) ||
          !hostfs_child_path(npath, sizeof(npath), nbase, nname))
        return TOS_EFILNF;
      /* a change of letter case only: the new name as spelled */
      if (strcmp(opath, npath) == 0 &&
          snprintf(npath, sizeof(npath), "%s/%s", nbase, nname) >= (int)sizeof(npath))
        return TOS_ERANGE;
      if (rename(opath, npath) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.XFS_RENAME '%s' -> '%s' errno=%d\n", opath, npath, errno);
        return hostfs_errno_to_tos(errno, TOS_EACCDN);
      }
      HOSTFS_LOG("[NF] HOSTFS.XFS_RENAME '%s' -> '%s' -> 0\n", opath, npath);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_CHATTR:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uae_u16 attr = (uae_u16)nf_get_param(params, 1);
      int idx = hostfs_mounted_index_from_cookie(cookie);
      const char *path = hostfs_path_from_cookie(cookie);
      struct stat st;

      if (idx < 0 || !path || lstat(path, &st) != 0)
        return TOS_EFILNF;
      if (hostfs_mount_readonly(idx))
        return TOS_EROFS;
      mode_t m = (attr & 0x01) ? (st.st_mode & ~0222u) : (st.st_mode | 0200u);
      if (m != st.st_mode && chmod(path, m & 07777) != 0)
        return hostfs_errno_to_tos(errno, TOS_EACCDN);
      HOSTFS_LOG("[NF] HOSTFS.XFS_CHATTR '%s' attr=0x%02X -> 0\n", path, attr);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_CHMOD:
    {
      uaecptr cookie = nf_get_param(params, 0);
      uae_u16 mode = (uae_u16)nf_get_param(params, 1);
      int idx = hostfs_mounted_index_from_cookie(cookie);
      const char *path = hostfs_path_from_cookie(cookie);

      if (idx < 0 || !path)
        return TOS_EFILNF;
      if (hostfs_mount_readonly(idx))
        return TOS_EROFS;
      if (chmod(path, mode & 07777) != 0)
        return hostfs_errno_to_tos(errno, TOS_EACCDN);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_CHOWN:
      return TOS_E_OK;                /* the Pi's owners stay (see above) */

    case HOSTFS_XFS_WRITELABEL:
    case HOSTFS_XFS_SYMLINK:
    case HOSTFS_XFS_HARDLINK:
    case HOSTFS_XFS_MKNOD:
      HOSTFS_LOG("[NF] HOSTFS op %u -> EROFS\n", subid);
      return TOS_EROFS;

    case HOSTFS_XFS_DSKCHNG:
    {
      uae_u32 dev = nf_get_param(params, 0);
      uae_u32 mode = nf_get_param(params, 1);
      HOSTFS_LOG("[NF] HOSTFS.XFS_DSKCHNG dev=%u mode=%u -> 0\n", dev, mode);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_RELEASE:
    {
      uaecptr cookie = nf_get_param(params, 0);
      HOSTFS_LOG("[NF] HOSTFS.XFS_RELEASE cookie=0x%08X -> 0\n", cookie);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_DUPCOOKIE:
    {
      uaecptr dst = nf_get_param(params, 0);
      uaecptr src = nf_get_param(params, 1);
      if (!dst || !src)
        return TOS_EDRIVE;
      hostfs_copy_cookie(dst, src);
      HOSTFS_LOG("[NF] HOSTFS.XFS_DUPCOOKIE src=0x%08X dst=0x%08X -> 0\n",
              src, dst);
      return TOS_E_OK;
    }

    case HOSTFS_XFS_SYNC:
      HOSTFS_LOG("[NF] HOSTFS.XFS_SYNC -> 0\n");
      return TOS_E_OK;

    case HOSTFS_DEV_OPEN:
    {
      uaecptr filep = nf_get_param(params, 0);
      uae_u16 flags;
      int idx;
      const char *path;
      struct stat st;

      if (!filep)
        return TOS_EIHNDL;
      flags = hostfs_file_flags(filep);
      idx = hostfs_mounted_index_from_cookie(filep + 12);
      path = hostfs_path_from_cookie(filep + 12);

      if (idx < 0 || !path || stat(path, &st) != 0) {
        HOSTFS_LOG("[NF] HOSTFS.DEV_OPEN file=0x%08X path='%s' -> ENOENT\n",
                filep, path ? path : "(null)");
        return TOS_ENOENT;
      }
      if (S_ISDIR(st.st_mode))
        return TOS_EACCDN;
      bool ro = hostfs_open_flags_are_readonly(flags);
      if (!ro && hostfs_mount_readonly(idx)) {
        HOSTFS_LOG("[NF] HOSTFS.DEV_OPEN path='%s' flags=0x%04X -> EROFS (ro drive)\n",
                path, flags);
        return TOS_EROFS;
      }
      int oflags = O_RDONLY;
      if (!ro) {
        uae_u16 acc = flags & MINT_O_ACCMODE;
        oflags = acc == MINT_O_WRONLY ? O_WRONLY : acc == MINT_O_RDWR ? O_RDWR : O_RDONLY;
        if ((flags & (MINT_O_APPEND | MINT_O_TRUNC)) && oflags == O_RDONLY)
          oflags = O_WRONLY;
        if (flags & MINT_O_APPEND)
          oflags |= O_APPEND;
        if (flags & MINT_O_TRUNC)
          oflags |= O_TRUNC;
        /* O_CREAT/O_EXCL: XFS_CREATE has already made the file */
      }

      hostfs_file_t *file = hostfs_alloc_file();
      if (!file)
        return TOS_ENHNDL;

      file->fd = open(path, oflags);
      if (file->fd < 0) {
        int e = errno;
        hostfs_close_file(file);
        HOSTFS_LOG("[NF] HOSTFS.DEV_OPEN path='%s' flags=0x%04X errno=%d\n",
                path, flags, e);
        return ro ? TOS_ENOENT : hostfs_errno_to_tos(e, TOS_EACCDN);
      }

      file->dev = nf_read_word(filep + 16);
      file->mount_index = idx;
      strncpy(file->path, path, sizeof(file->path) - 1);
      file->path[sizeof(file->path) - 1] = '\0';
      hostfs_write_file_id(filep, file->id);
      HOSTFS_LOG("[NF] HOSTFS.DEV_OPEN path='%s' file=0x%08X id=%u flags=0x%04X -> 0\n",
              file->path, filep, file->id, flags);
      return TOS_E_OK;
    }

    case HOSTFS_DEV_READ:
    {
      uaecptr filep = nf_get_param(params, 0);
      uaecptr buffer = nf_get_param(params, 1);
      uae_u32 count = nf_get_param(params, 2);
      hostfs_file_t *file = filep ? hostfs_file_from_id(hostfs_file_id(filep)) : NULL;
      uae_u8 chunk[8192];
      uae_u32 total = 0;

      if (!file || file->fd < 0 || !buffer)
        return TOS_EIHNDL;

      while (total < count) {
        uae_u32 want = count - total;
        if (want > sizeof(chunk))
          want = sizeof(chunk);
        ssize_t got = read(file->fd, chunk, want);
        if (got < 0) {
          HOSTFS_LOG("[NF] HOSTFS.DEV_READ id=%u count=%u -> EIO\n",
                  file->id, count);
          return TOS_EIO;
        }
        if (got == 0)
          break;
        nf_write_buffer(buffer + total, chunk, (uae_u32)got);
        total += (uae_u32)got;
      }

      HOSTFS_LOG("[NF] HOSTFS.DEV_READ path='%s' id=%u count=%u -> %u\n",
              file->path, file->id, count, total);
      return total;
    }

    case HOSTFS_DEV_LSEEK:
    {
      uaecptr filep = nf_get_param(params, 0);
      int32_t offset = (int32_t)nf_get_param(params, 1);
      uae_u32 seekmode = nf_get_param(params, 2);
      hostfs_file_t *file = filep ? hostfs_file_from_id(hostfs_file_id(filep)) : NULL;
      int whence;

      if (!file || file->fd < 0)
        return TOS_EIHNDL;
      if (seekmode == 0)
        whence = SEEK_SET;
      else if (seekmode == 1)
        whence = SEEK_CUR;
      else if (seekmode == 2)
        whence = SEEK_END;
      else
        return TOS_EINVAL;

      off_t result = lseek(file->fd, offset, whence);
      if (result < 0)
        return TOS_EIO;
      HOSTFS_LOG("[NF] HOSTFS.DEV_LSEEK path='%s' id=%u offset=%d mode=%u -> %lld\n",
              file->path, file->id, offset, seekmode, (long long)result);
      return (uae_u32)result;
    }

    case HOSTFS_DEV_IOCTL:
    {
      uaecptr filep = nf_get_param(params, 0);
      uae_u16 mode = (uae_u16)nf_get_param(params, 1);
      uaecptr buffer = nf_get_param(params, 2);
      hostfs_file_t *file = filep ? hostfs_file_from_id(hostfs_file_id(filep)) : NULL;

      if (!file || file->fd < 0)
        return TOS_EIHNDL;

      switch (mode) {
        case MINT_FIONWRITE:
          if (buffer)
            nf_write_long(buffer, 1);
          return TOS_E_OK;
        case MINT_FIONREAD:
        {
          off_t pos = lseek(file->fd, 0, SEEK_CUR);
          off_t end = lseek(file->fd, 0, SEEK_END);
          if (pos >= 0)
            lseek(file->fd, pos, SEEK_SET);
          if (buffer)
            nf_write_long(buffer, (pos >= 0 && end >= pos) ? (uae_u32)(end - pos) : 0);
          return TOS_E_OK;
        }
        case MINT_FIOEXCEPT:
          if (buffer)
            nf_write_long(buffer, 0);
          return TOS_E_OK;
        case MINT_FSTAT64:
        {
          struct stat st;
          if (!buffer || fstat(file->fd, &st) != 0)
            return TOS_ENOENT;
          hostfs_write_stat64(buffer, &st);
          return TOS_E_OK;
        }
        case MINT_FTRUNCATE:
          if (!buffer)
            return TOS_EINVAL;
          if (hostfs_mount_readonly(file->mount_index))
            return TOS_EROFS;
          if (ftruncate(file->fd, (off_t)nf_read_long(buffer)) != 0)
            return hostfs_errno_to_tos(errno, TOS_EACCDN);
          return TOS_E_OK;
      }

      HOSTFS_LOG("[NF] HOSTFS.DEV_IOCTL path='%s' id=%u mode=0x%04X -> ENOSYS\n",
              file->path, file->id, mode);
      return TOS_ENOSYS;
    }

    case HOSTFS_DEV_DATIME:
    {
      uaecptr filep = nf_get_param(params, 0);
      uaecptr datetimep = nf_get_param(params, 1);
      uae_u32 wflag = nf_get_param(params, 2);
      hostfs_file_t *file = filep ? hostfs_file_from_id(hostfs_file_id(filep)) : NULL;
      struct stat st;

      if (!file || file->fd < 0 || !datetimep)
        return TOS_EIHNDL;
      if (wflag) {
        if (hostfs_mount_readonly(file->mount_index))
          return TOS_EROFS;
        struct timeval tv[2];
        tv[0].tv_sec = tv[1].tv_sec = hostfs_dos_to_time(nf_read_long(datetimep));
        tv[0].tv_usec = tv[1].tv_usec = 0;
        if (futimes(file->fd, tv) != 0)
          return hostfs_errno_to_tos(errno, TOS_EACCDN);
        HOSTFS_LOG("[NF] HOSTFS.DEV_DATIME set '%s' -> 0\n", file->path);
        return TOS_E_OK;
      }
      if (fstat(file->fd, &st) != 0)
        return TOS_EIO;
      nf_write_long(datetimep,
                    ((uae_u32)hostfs_time_to_dos(st.st_mtime) << 16) |
                    hostfs_date_to_dos(st.st_mtime));
      HOSTFS_LOG("[NF] HOSTFS.DEV_DATIME path='%s' id=%u -> 0\n",
              file->path, file->id);
      return TOS_E_OK;
    }

    case HOSTFS_DEV_CLOSE:
    {
      uaecptr filep = nf_get_param(params, 0);
      hostfs_file_t *file = filep ? hostfs_file_from_id(hostfs_file_id(filep)) : NULL;
      uae_u32 id = filep ? hostfs_file_id(filep) : 0;
      int16_t links = filep ? hostfs_file_links(filep) : 0;

      if (!file)
        return TOS_EIHNDL;
      if (links <= 0) {
        hostfs_close_file(file);
        if (filep)
          hostfs_write_file_id(filep, 0);
      }
      HOSTFS_LOG("[NF] HOSTFS.DEV_CLOSE file=0x%08X id=%u links=%d -> 0\n",
              filep, id, links);
      return TOS_E_OK;
    }

    case HOSTFS_DEV_WRITE:
    {
      uaecptr filep = nf_get_param(params, 0);
      uaecptr buffer = nf_get_param(params, 1);
      uae_u32 count = nf_get_param(params, 2);
      hostfs_file_t *file = filep ? hostfs_file_from_id(hostfs_file_id(filep)) : NULL;
      uae_u8 chunk[8192];
      uae_u32 total = 0;

      if (!file || file->fd < 0 || !buffer)
        return TOS_EIHNDL;
      while (total < count) {
        uae_u32 want = count - total;
        if (want > sizeof(chunk))
          want = sizeof(chunk);
        nf_read_buffer(buffer + total, chunk, want);
        ssize_t put = write(file->fd, chunk, want);
        if (put < 0) {
          if (errno == EINTR)
            continue;
          HOSTFS_LOG("[NF] HOSTFS.DEV_WRITE '%s' count=%u errno=%d\n",
                     file->path, count, errno);
          return total ? total : hostfs_errno_to_tos(errno, TOS_EIO);
        }
        if (put == 0)
          break;
        total += (uae_u32)put;
      }
      HOSTFS_LOG("[NF] HOSTFS.DEV_WRITE path='%s' id=%u count=%u -> %u\n",
                 file->path, file->id, count, total);
      return total;
    }

    case HOSTFS_DEV_SELECT:
    case HOSTFS_DEV_UNSELECT:
      return TOS_E_OK;

    case HOSTFS_XFS_UNMOUNT:
    {
      uae_u32 dev = nf_get_param(params, 0);
      int idx = hostfs_mounted_index_from_dev(dev);
      if (idx >= 0) {
        hostfs_close_files_for_mount(idx);
        hostfs_close_dirs_for_mount(idx);
        g_hostfs_mounts[idx].mounted = false;
      }
      HOSTFS_LOG("[NF] HOSTFS.XFS_UNMOUNT dev=%u -> 0\n", dev);
      return TOS_E_OK;
    }
  }

  HOSTFS_LOG("[NF] HOSTFS op %u not implemented yet\n", subid);
  return TOS_ENOSYS;
}

extern "C" void atari_natfeat_raise_network_irq(void)
{
  atari_request_irq_level(nfeth_interrupt_level());
}

/* A GEMDOS path is case-insensitive and HOSTFS.XFS resolves it that way,
 * so the guest can open S:\APJ-OS\BG\FLTD.PNG when the Pi's directory is
 * really apj-os/bg - and TeraDesk upper-cases every path on a drive that
 * does not report case sensitivity. The host-side decoders (psimg,
 * mpg123) get the literal spelling and fail on a case-sensitive
 * filesystem. So after the drive mapping, resolve each component below
 * the mount root against the directory as it is: an exact name wins,
 * otherwise the first case-insensitive match. A component that matches
 * nothing is left as spelled. */
static void host_path_fold_case(char *path, size_t root_len)
{
  char *p = path + root_len;

  while (*p) {
    while (*p == '/') p++;
    if (!*p)
      break;
    char *e = p;
    while (*e && *e != '/') e++;
    char saved = *e;
    *e = 0;

    struct stat st;
    if (stat(path, &st) != 0) {
      char dirpath[PATH_MAX];
      size_t dl = (size_t)(p - path);
      if (dl == 0 || dl >= sizeof(dirpath)) { *e = saved; break; }
      memcpy(dirpath, path, dl);
      dirpath[dl] = 0;
      DIR *d = opendir(dirpath);
      if (!d) { *e = saved; break; }
      struct dirent *de;
      while ((de = readdir(d)) != NULL) {
        if (strlen(de->d_name) == (size_t)(e - p) && strcasecmp(de->d_name, p) == 0) {
          memcpy(p, de->d_name, (size_t)(e - p));
          break;
        }
      }
      closedir(d);
    }
    *e = saved;
    p = e;
  }
}

/* Translate a GEMDOS path ("S:\dir\file.mp3") to a host path via the mounted
 * HOSTFS drive whose letter matches. Requires an explicit drive letter.
 * fsel under MiNT often hands back UNIFIED-drive paths ("U:\S\dir\file") -
 * no HOSTFS mount is lettered U, so peel that prefix to the real drive
 * first. This rewrite used to live only in stbox_map_path, which is why
 * MP3.PLAY worked from an S:\ path but not from the selector's U:\S\ one. */
static bool mp3_gemdos_to_host(const char *gem_in, char *out, size_t outsz)
{
  if (!gem_in || !gem_in[0])
    return false;

  char gem[512];
  snprintf(gem, sizeof gem, "%s", gem_in);
  if ((gem[0] == 'u' || gem[0] == 'U') && gem[1] == ':' &&
      (gem[2] == '\\' || gem[2] == '/')) {
    char d = gem[3];
    if (((d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z')) &&
        (gem[4] == '\\' || gem[4] == '/')) {
      char tmp[512];
      snprintf(tmp, sizeof tmp, "%c:%s", d, gem + 4);
      snprintf(gem, sizeof gem, "%s", tmp);
    }
  }

  char letter = 0;
  const char *rest = NULL;
  if (gem[1] == ':') {
    /* GEMDOS drive form:  X:\dir\file  or  X:/dir/file */
    letter = gem[0];
    rest = gem + 2;
  } else if (gem[0] == '/' && gem[1] && gem[2] == '/') {
    /* MiNT unix form:  /x/dir/file */
    letter = gem[1];
    rest = gem + 2;                 /* keep the '/' after the letter */
  } else {
    return false;
  }
  if (letter >= 'a' && letter <= 'z') letter = (char)(letter - 'a' + 'A');

  const char *root = NULL;
  for (unsigned i = 0; i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES; i++) {
    if (g_hostfs_mounts[i].mounted && g_hostfs_mounts[i].drive) {
      char dl = g_hostfs_mounts[i].drive->drive;
      if (dl >= 'a' && dl <= 'z') dl = (char)(dl - 'a' + 'A');
      if (dl == letter) { root = g_hostfs_mounts[i].drive->path; break; }
    }
  }
  if (!root) {
    /* plain TOS: no hostfs.xfs mount, PSHOSTFS.PRG serves the drive and
     * the name the guest has is its 8.3 view of the folder */
    char tos[512];
    snprintf(tos, sizeof tos, "%c:%s", letter, rest);
    for (char *p = tos + 2; *p; p++)
      if (*p == '/') *p = '\\';
    return hostdos_gemdos_to_host(tos, out, outsz) != 0;
  }

  while (*rest == '\\' || *rest == '/') rest++;
  int n = snprintf(out, outsz, "%s/%s", root, rest);
  if (n < 0 || (size_t)n >= outsz)
    return false;
  for (char *p = out; *p; p++)
    if (*p == '\\') *p = '/';
  host_path_fold_case(out, strlen(root));
  return true;
}

/* Public wrapper so the settings dialog can turn a file-selector path
 * (S:\dir\rom, U:\S\dir\rom, /s/dir/rom) into a real host path, the
 * same translation STBOX.PRG's TOS argument and MP3PLAY already use.
 * Returns 0 and leaves out[] untouched when the string is not a GEMDOS
 * path (a bare filename or an already-absolute one), so the caller keeps
 * its existing handling for those. */
extern "C" int emulator_gemdos_to_host(const char *gem, char *out, size_t n)
{
  return mp3_gemdos_to_host(gem, out, n) ? 1 : 0;
}

static uae_u32 nf_call_mp3(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case NF_MP3_PLAY: {
      uaecptr pathp = nf_get_param(params, 0);
      char gem[512];
      char host[HOSTFS_HOST_PATH_MAX + 16];
      if (!pathp)
        return (uae_u32)-1;
      nf_read_string(pathp, gem, sizeof(gem));
      if (!mp3_gemdos_to_host(gem, host, sizeof(host))) {
        fprintf(stderr, "[NF] MP3.PLAY '%s' -> could not map to a host path "
                "(need a mounted HOSTFS drive letter; accepts X:\\.. or /x/..)\n", gem);
        return (uae_u32)-1;
      }
      int rc = dmasnd_mp3_play(host);
      HOSTFS_LOG("[NF] MP3.PLAY '%s' -> host '%s' rc=%d\n", gem, host, rc);
      return rc == 0 ? 0u : (uae_u32)-1;
    }
    case NF_MP3_STOP:
      dmasnd_mp3_stop();
      HOSTFS_LOG("[NF] MP3.STOP\n");
      return 0;
    case NF_MP3_STATUS:
      return (uae_u32)dmasnd_mp3_active();
    case NF_MP3_PAUSE:
      dmasnd_mp3_pause((int)nf_get_param(params, 0));
      return 0;
    case NF_MP3_SEEK:
      dmasnd_mp3_seek_rel((long)(int32_t)nf_get_param(params, 0));
      return 0;
    case NF_MP3_POS:
      return (uae_u32)dmasnd_mp3_pos_s();
    case NF_MP3_LEN:
      return (uae_u32)dmasnd_mp3_len_s();
    case NF_MP3_META: {
      uae_u32 which = nf_get_param(params, 0);
      uaecptr buf = nf_get_param(params, 1);
      uae_u32 len = nf_get_param(params, 2);
      if (!buf || len == 0)
        return (uae_u32)-1;
      nf_write_string(buf, len, dmasnd_mp3_meta((int)which));
      return 0;
    }
    case NF_MP3_INFO:
      return (uae_u32)dmasnd_mp3_info((int)nf_get_param(params, 0));
    case NF_MP3_VOLUME:
      return (uae_u32)dmasnd_mp3_volume((int)(int32_t)nf_get_param(params, 0));
    case NF_MP3_FILELEN: {
      uaecptr pathp = nf_get_param(params, 0);
      char gem[512];
      char host[HOSTFS_HOST_PATH_MAX + 16];

      if (!pathp)
        return (uae_u32)-1;
      nf_read_string(pathp, gem, sizeof(gem));
      if (!mp3_gemdos_to_host(gem, host, sizeof(host)))
        return (uae_u32)-1;
      return (uae_u32)dmasnd_mp3_filelen(host);
    }
    case NF_MP3_ART: {
      uaecptr dstp = nf_get_param(params, 0);
      uae_u32 cap  = nf_get_param(params, 1);
      int     edge = (int)nf_get_param(params, 2);
      long    alen = 0;
      const void *art = dmasnd_mp3_art(&alen);
      uint8_t *pix = NULL;
      size_t   plen = 0;
      uae_u8  *host = NULL;

      if (!art || alen <= 0)
        return 0;                       /* no cover - draw the placeholder */
      if (!dstp || edge <= 0 || edge > 512)
        return (uae_u32)-1;
      if ((uae_u32)(edge * edge * 4) > cap)
        return (uae_u32)-1;
      if (!nf_host_ram_ptr(dstp, (uint32_t)(edge * edge * 4), &host))
        return (uae_u32)-1;
      if (psimg_load_scaled_mem((const uint8_t *)art, (size_t)alen,
                                edge, edge, 32, PSIMG_MODE_FIT,
                                &pix, &plen) != 0)
        return (uae_u32)-1;
      memcpy(host, pix, plen);
      psimg_free(pix);
      HOSTFS_LOG("[NF] MP3.ART %dx%d -> %zu bytes\n", edge, edge, plen);
      return (uae_u32)plen;
    }
  }
  return (uae_u32)-1;
}

#include "../stbox/stbox.h"
extern "C" int emulator_config_stbox_ste(void);   /* cfg 'stbox_machine ste' */
extern "C" int psctrl_box_stbox_ste(int *ste);     /* PSCTRL's Box machine */
extern "C" int psctrl_box_stbox_16mhz(int *on);    /* PSCTRL's Box CPU speed */
extern "C" int emulator_config_stbox_16mhz(void);  /* cfg 'stbox_cpu_speed' */

/* STBOX's mapper: the shared GEMDOS->host translation (which handles the
 * U:\ unified-drive rewrite), plus a literal-host-path passthrough, and a
 * LOUD failure - a silent -1 here cost an afternoon behind an invisible
 * alert. */
static bool stbox_map_path(const char *gem_in, char *host, size_t hostsz)
{
  if (mp3_gemdos_to_host(gem_in, host, hostsz))
    return true;
  if (gem_in[0] == '/' && !(gem_in[1] && gem_in[2] == '/')) {
    /* literal host path (not the /x/dir MiNT drive form, which the
     * mapper above already rejected because no such drive is mounted) */
    snprintf(host, hostsz, "%s", gem_in);
    return true;
  }
  fprintf(stderr, "[NF] STBOX: cannot map guest path '%s' to a host path "
          "(need a HOSTFS drive letter or /host/path)\n", gem_in);
  return false;
}

static uae_u32 nf_call_stbox(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case NF_STBOX_START: {
      uaecptr pathp = nf_get_param(params, 0);
      char gem[512], host[HOSTFS_HOST_PATH_MAX + 16];
      stbox_cfg_t cfg;
      memset(&cfg, 0, sizeof cfg);
      cfg.ram_kb = nf_get_param(params, 1);
      /* flags: bit1 set = STBOX.PRG said 'st'/'ste' explicitly (bit0),
       * else the cfg's stbox_machine line decides */
      {
        uae_u32 fl = nf_get_param(params, 2);
        int ste = 0;
        const char *from;
        if (fl & 2) {
          ste = (int)(fl & 1);
          cfg.machine_explicit = 1;
          from = "STBOX.PRG's command line";
        } else if (psctrl_box_stbox_ste(&ste))     /* this session's choice */
          from = "PSCTRL Box machine";
        else {
          ste = emulator_config_stbox_ste();
          from = "cfg stbox_machine";
        }
        cfg.machine_ste = ste ? 1 : 0;
        fprintf(stderr, "[STBOX] machine %s - from %s\n", ste ? "STE" : "ST", from);
        int mhz16 = 0;
        if (!psctrl_box_stbox_16mhz(&mhz16))       /* this session's choice */
          mhz16 = emulator_config_stbox_16mhz();
        cfg.cpu_16mhz = mhz16 ? 1 : 0;
      }
      if (pathp) {
        nf_read_string(pathp, gem, sizeof(gem));
        if (gem[0] && stbox_map_path(gem, host, sizeof(host)))
          snprintf(cfg.tos_path, sizeof cfg.tos_path, "%s", host);
        /* else: empty - stbox_start falls back to PISTORM_STBOX_TOS */
      }
      int rc = stbox_start(&cfg);
      fprintf(stderr, "[NF] STBOX.START '%s' ram=%uK -> %d\n",
              cfg.tos_path[0] ? cfg.tos_path : "(env)", cfg.ram_kb, rc);
      return rc == 0 ? 0u : (uae_u32)-1;
    }
    case NF_STBOX_STOP:   stbox_stop();  return 0;
    case NF_STBOX_RESET:  stbox_reset(); return 0;
    case NF_STBOX_STATUS: return (uae_u32)stbox_running();
    case NF_STBOX_RECT:
      stbox_set_rect((int)(int32_t)nf_get_param(params, 0),
                     (int)(int32_t)nf_get_param(params, 1),
                     (int)(int32_t)nf_get_param(params, 2),
                     (int)(int32_t)nf_get_param(params, 3));
      return 0;
    case NF_STBOX_CLIP:
      stbox_set_clip((int)(int32_t)nf_get_param(params, 0),
                     (int)(int32_t)nf_get_param(params, 1),
                     (int)(int32_t)nf_get_param(params, 2),
                     (int)(int32_t)nf_get_param(params, 3));
      return 0;
    case NF_STBOX_FOCUS:
      stbox_set_focus((int)nf_get_param(params, 0));
      return 0;
    case NF_STBOX_STATS: {
      uaecptr buf = nf_get_param(params, 0);
      if (!buf) return (uae_u32)-1;
      uint32_t st[4];
      stbox_get_stats(st);
      uae_u8 be[16];
      for (int i = 0; i < 4; i++) {
        be[i * 4 + 0] = (uae_u8)(st[i] >> 24);
        be[i * 4 + 1] = (uae_u8)(st[i] >> 16);
        be[i * 4 + 2] = (uae_u8)(st[i] >> 8);
        be[i * 4 + 3] = (uae_u8)(st[i]);
      }
      nf_write_buffer(buf, be, 16);
      return 0;
    }
    case NF_STBOX_KEY:
      stbox_key_event((uint8_t)nf_get_param(params, 0),
                      (int)nf_get_param(params, 1));
      return 0;
    case NF_STBOX_MOUSE:
      stbox_mouse_rel((int)(int32_t)nf_get_param(params, 0),
                      (int)(int32_t)nf_get_param(params, 1),
                      (int)nf_get_param(params, 2));
      return 0;
    case NF_STBOX_JOY:
      stbox_joy_event((int)nf_get_param(params, 0),
                      (uint8_t)nf_get_param(params, 1));
      return 0;
    case NF_STBOX_DMABUF:
      stbox_rfdc_set_buffer(nf_get_param(params, 0), nf_get_param(params, 1));
      return 0;
    case NF_STBOX_REALFDC:
      stbox_rfdc_enable((int)nf_get_param(params, 0));
      fprintf(stderr, "[NF] STBOX.REALFDC %u (dmabuf ok: %s)\n",
              nf_get_param(params, 0), stbox_rfdc.enabled ? "yes" : "NO");
      return stbox_rfdc.enabled == (int)(nf_get_param(params, 0) != 0)
             ? 0u : (uae_u32)-1;
    case NF_STBOX_DISKA: {
      uaecptr pathp = nf_get_param(params, 0);
      char gem[512], host[HOSTFS_HOST_PATH_MAX + 16];
      if (!pathp) {
        fprintf(stderr, "[NF] STBOX.DISKA: null path pointer\n");
        return (uae_u32)-1;
      }
      nf_read_string(pathp, gem, sizeof(gem));
      fprintf(stderr, "[NF] STBOX.DISKA '%s'\n", gem);
      if (!stbox_map_path(gem, host, sizeof(host)))
        return (uae_u32)-1;
      fprintf(stderr, "[NF] STBOX.DISKA -> host '%s'\n", host);
      return stbox_disk_insert_path(host) == 0 ? 0u : (uae_u32)-1;
    }
  }
  return (uae_u32)-1;
}

static uae_u32 nf_call_video(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case NF_VID_PLAY: {
      uaecptr pathp = nf_get_param(params, 0);
      char gem[512];
      char host[HOSTFS_HOST_PATH_MAX + 16];
      if (!pathp)
        return (uae_u32)-1;
      nf_read_string(pathp, gem, sizeof(gem));
      if (!mp3_gemdos_to_host(gem, host, sizeof(host))) {
        fprintf(stderr, "[NF] VID.PLAY '%s' -> could not map to a host path "
                "(need a mounted HOSTFS drive letter; accepts X:\\.. or /x/..)\n", gem);
        return (uae_u32)-1;
      }
      int rc = vidplay_play(host);
      HOSTFS_LOG("[NF] VID.PLAY '%s' -> host '%s' rc=%d\n", gem, host, rc);
      return rc == 0 ? 0u : (uae_u32)-1;
    }
    case NF_VID_STOP:
      vidplay_stop();
      HOSTFS_LOG("[NF] VID.STOP\n");
      return 0;
    case NF_VID_STATUS:
      return (uae_u32)vidplay_active();
    case NF_VID_PAUSE:
      vidplay_pause((int)nf_get_param(params, 0));
      return 0;
    case NF_VID_SEEK:
      vidplay_seek_rel((long)(int32_t)nf_get_param(params, 0));
      return 0;
    case NF_VID_POS:
      return (uae_u32)vidplay_pos_s();
    case NF_VID_LEN:
      return (uae_u32)vidplay_len_s();
    case NF_VID_META: {
      uae_u32 which = nf_get_param(params, 0);
      uaecptr buf = nf_get_param(params, 1);
      uae_u32 len = nf_get_param(params, 2);
      if (!buf || len == 0)
        return (uae_u32)-1;
      nf_write_string(buf, len, vidplay_meta((int)which));
      return 0;
    }
    case NF_VID_RECT:
      vidplay_set_rect((int)(int32_t)nf_get_param(params, 0),
                       (int)(int32_t)nf_get_param(params, 1),
                       (int)(int32_t)nf_get_param(params, 2),
                       (int)(int32_t)nf_get_param(params, 3));
      return 0;
    case NF_VID_VOLUME:
      vidplay_set_volume((int)(int32_t)nf_get_param(params, 0));
      return 0;
    case NF_VID_INFO:
      return (uae_u32)vidplay_info((int)nf_get_param(params, 0));
    case NF_VID_CLIP:
      vidplay_set_clip((int)(int32_t)nf_get_param(params, 0),
                       (int)(int32_t)nf_get_param(params, 1),
                       (int)(int32_t)nf_get_param(params, 2),
                       (int)(int32_t)nf_get_param(params, 3));
      return 0;
  }
  return (uae_u32)-1;
}

/* PSCTRL — read-only PiStorm status (see platforms/atari/psctrl/psctrl.h).
 * Strictly straight-line and side-effect free towards the guest, so it is
 * safe under the JIT invariant documented above atari_natfeat_handle_opcode.
 * The sampler thread is started lazily on first use. */
/*
 * The settings half of PSCTRL needs to write records into guest memory
 * (PS_DESCRIBE, PS_GETSTR) and read a path back (PS_SETSTR). Rather than
 * teach psctrl_settings.cpp about the memory banks - which would also
 * stop it compiling on the host for tests - it calls these two.
 */
extern "C" void psctrl_guest_write(uae_u32 addr, const void *src, uae_u32 n)
{
  const uae_u8 *p = (const uae_u8 *)src;
  uae_u32 i;

  if (!addr || !src)
    return;
  for (i = 0; i < n; i++)
    nf_write_byte(addr + i, p[i]);
}

extern "C" void psctrl_guest_read(uae_u32 addr, char *dst, uae_u32 n)
{
  nf_read_string(addr, dst, (size_t)n);
}

static uae_u32 nf_call_psctrl(uae_u32 subid, uaecptr params)
{
  psctrl_sampler_start();

  /*
   * Sub-ops 3 and up are the settings surface (psctrl_settings.h). They
   * are still straight-line as far as the JIT is concerned: the ones that
   * would not be - anything that touches the translation cache - park the
   * request and return PS_R_DEFER instead of doing it here.
   */
  if (subid >= PSCTRL_GETSTR)
    return psctrl_settings_call(subid,
                                nf_get_param(params, 0),
                                nf_get_param(params, 1),
                                nf_get_param(params, 2),
                                nf_get_param(params, 3));

  switch (subid) {
    case PSCTRL_VERSION:
      return PSCTRL_API_VERSION;
    case PSCTRL_GETINT:
      return psctrl_getint(nf_get_param(params, 0));
    case PSCTRL_FX:
      /* Desk-slide transition. Snapshots the frame synchronously (a
       * plain memcpy - straight-line, no guest exceptions, so the JIT
       * invariant holds) and arms the render-thread animation. */
      et4000_fx_slide((int)nf_get_param(params, 0));
      return 0;
  }

  return (uae_u32)-1;
}

/* PSIMG — host-side image decoding (see platforms/atari/psimg/psimg.h).
 * The path may be in GEMDOS (S:\PIX\WALL.JPG) or MiNT (/s/pix/wall.jpg)
 * form on a HOSTFS drive, like MP3PLAY/VIDPLAY paths, or a plain host
 * (Pi) path such as /home/pistorm/wall.png. The decoded, scaled and
 * format-converted image is written into the guest buffer. The call is
 * straight-line and raises no guest exceptions, so the JIT invariant
 * below holds; it merely takes some tens of milliseconds. */
static uae_u32 nf_call_psimg(uae_u32 subid, uaecptr params)
{
  char gpath[512];
  char host[PATH_MAX];

  switch (subid) {
    case PSIMG_VERSION:
      return PSIMG_API_VERSION;

    case PSIMG_LOAD: {
      uaecptr pathp = nf_get_param(params, 0);
      uaecptr dest = nf_get_param(params, 1);
      int w = (int)nf_get_param(params, 2);
      int h = (int)nf_get_param(params, 3);
      int bpp = (int)nf_get_param(params, 4);
      int mode = (int)nf_get_param(params, 5);
      uint8_t *buf = NULL;
      size_t len = 0;

      if (!pathp || !dest)
        return (uae_u32)-1;

      nf_read_string(pathp, gpath, sizeof(gpath));
      PS_INFO("[PSIMG] load '%s' at %dx%d, %d bpp, %s\n", gpath, w, h, bpp,
              mode == PSIMG_MODE_FIT ? "fit" : "stretch");

      if (!mp3_gemdos_to_host(gpath, host, sizeof(host))) {
        if (gpath[0] == '/')
          snprintf(host, sizeof(host), "%s", gpath);   /* raw host path */
        else {
          PS_INFO("[PSIMG] '%s' is on no HOSTFS drive - no Pi path for it\n", gpath);
          return (uae_u32)-1;
        }
      }

      if (psimg_load_scaled(host, w, h, bpp, mode, &buf, &len) != 0) {
        PS_INFO("[PSIMG] %s: not decoded (missing, or not PNG/JPEG/GEM IMG)\n", host);
        return (uae_u32)-1;
      }

      nf_write_buffer(dest, buf, (uae_u32)len);
      psimg_free(buf);

      PS_INFO("[PSIMG] loaded %s as %dx%d@%dbpp\n", host, w, h, bpp);
      return 0;
    }

    case PSIMG_INFO: {
      uaecptr pathp = nf_get_param(params, 0);
      uae_u32 which = nf_get_param(params, 1);
      int w, h;

      if (!pathp)
        return (uae_u32)-1;

      nf_read_string(pathp, gpath, sizeof(gpath));

      if (!mp3_gemdos_to_host(gpath, host, sizeof(host))) {
        if (gpath[0] == '/')
          snprintf(host, sizeof(host), "%s", gpath);
        else
          return (uae_u32)-1;
      }

      if (psimg_probe(host, &w, &h) != 0)
        return (uae_u32)-1;

      return (which == 0) ? (uae_u32)w : (uae_u32)h;
    }
  }

  return (uae_u32)-1;
}


/* PSPDF: host-side PDF rendering (platforms/atari/pdf/pspdf.cpp).
 * Every call here is a plain function call into pspdf.c++ - the drawing
 * itself happens on pspdf's worker thread, so nothing below stalls the
 * guest for more than a mutex trylock. Safe under the JIT invariant. */
static uae_u32 nf_call_pspdf(uae_u32 subid, uaecptr params)
{
  char gpath[512];
  char host[PATH_MAX];

  switch (subid) {
    case PSPDF_VERSION:
      return PSPDF_API_VERSION;

    case PSPDF_OPEN: {
      uaecptr pathp = nf_get_param(params, 0);
      if (!pathp)
        return (uae_u32)PSPDF_ERR;
      nf_read_string(pathp, gpath, sizeof(gpath));
      if (!mp3_gemdos_to_host(gpath, host, sizeof(host))) {
        if (gpath[0] == '/')
          snprintf(host, sizeof(host), "%s", gpath);   /* raw host path */
        else
          return (uae_u32)PSPDF_ERR;
      }
      return (uae_u32)pspdf_open(host);
    }

    case PSPDF_OPENMEM: {
      uaecptr src = nf_get_param(params, 0);
      uae_u32 len = nf_get_param(params, 1);
      uae_u8 *p;
      if (!src || !len || !nf_host_ram_ptr(src, len, &p))
        return (uae_u32)PSPDF_ERR;
      return (uae_u32)pspdf_open_mem(p, len);
    }

    case PSPDF_CLOSE:
      pspdf_close((int)nf_get_param(params, 0));
      return 0;

    case PSPDF_INFO:
      return (uae_u32)pspdf_info((int)nf_get_param(params, 0),
                                 (int)nf_get_param(params, 1));

    case PSPDF_PAGESIZE:
      return (uae_u32)pspdf_page_size((int)nf_get_param(params, 0),
                                      (int)nf_get_param(params, 1),
                                      (int)nf_get_param(params, 2));

    case PSPDF_RENDER:
      return (uae_u32)pspdf_render((int)nf_get_param(params, 0),
                                   (int)nf_get_param(params, 1),
                                   (int)nf_get_param(params, 2),
                                   (int)nf_get_param(params, 3));

    case PSPDF_STATUS:
      return (uae_u32)pspdf_status((int)nf_get_param(params, 0));

    case PSPDF_FETCH: {
      int handle = (int)nf_get_param(params, 0);
      uaecptr dest = nf_get_param(params, 1);
      int x   = (int)nf_get_param(params, 2);
      int y   = (int)nf_get_param(params, 3);
      int w   = (int)nf_get_param(params, 4);
      int h   = (int)nf_get_param(params, 5);
      int bpp = (int)nf_get_param(params, 6);
      uae_u32 stride = nf_get_param(params, 7);
      uae_u32 bg = nf_get_param(params, 8);
      uae_u8 *p;

      if (!dest || w <= 0 || h <= 0 || (bpp != 16 && bpp != 32))
        return (uae_u32)PSPDF_ERR;
      if (!stride)
        stride = (uae_u32)w * (uae_u32)(bpp / 8);
      if (stride < (uae_u32)w * (uae_u32)(bpp / 8))
        return (uae_u32)PSPDF_ERR;

      /* The buffer has to be somewhere the host can write directly - in
       * practice TT-RAM, since a write below 4 MB goes through the DMA
       * mirror and the JIT's self-modifying-code check, byte by byte. */
      if (!nf_host_ram_ptr(dest, stride * (uae_u32)h, &p)) {
        printf("[PSPDF] fetch buffer at %08x is not host RAM "
               "(use Mxalloc(size, 1) for TT-RAM)\n", (unsigned)dest);
        return (uae_u32)PSPDF_ERR;
      }

      return (uae_u32)pspdf_fetch(handle, x, y, w, h, bpp, p, stride, bg);
    }

    case PSPDF_FIND: {
      int handle = (int)nf_get_param(params, 0);
      uaecptr needle = nf_get_param(params, 1);
      int page  = (int)nf_get_param(params, 2);
      int flags = (int)nf_get_param(params, 3);
      int zoom  = (int)nf_get_param(params, 4);
      uaecptr out = nf_get_param(params, 5);
      int max     = (int)nf_get_param(params, 6);
      char atari[256], utf8[768];
      int32_t rects[64 * 4];

      if (!needle || max <= 0)
        return (uae_u32)PSPDF_ERR;
      if (max > 64) max = 64;

      nf_read_string(needle, atari, sizeof(atari));
      pspdf_atari_to_utf8(atari, utf8, sizeof(utf8));

      int n = pspdf_find(handle, utf8, page, flags, zoom, rects, max);
      if (n > 0 && out)
        for (int i = 0; i < n * 4; i++)
          nf_write_long(out + (uaecptr)i * 4, (uae_u32)rects[i]);
      return (uae_u32)n;
    }

    case PSPDF_TEXT: {
      int handle = (int)nf_get_param(params, 0);
      int page   = (int)nf_get_param(params, 1);
      int zoom   = (int)nf_get_param(params, 2);
      uaecptr rp = nf_get_param(params, 3);
      uaecptr buf = nf_get_param(params, 4);
      int len     = (int)nf_get_param(params, 5);
      int32_t rect[4];
      char *tmp;
      int n;

      if (!buf || len <= 0)
        return (uae_u32)PSPDF_ERR;
      if (len > 32768) len = 32768;

      if (rp)
        for (int i = 0; i < 4; i++)
          rect[i] = (int32_t)nf_read_long(rp + (uaecptr)i * 4);

      tmp = (char *)malloc((size_t)len);
      if (!tmp)
        return (uae_u32)PSPDF_ERR;

      n = pspdf_text(handle, page, zoom, rp ? rect : NULL, tmp, len);
      if (n >= 0)
        nf_write_string(buf, (uae_u32)len, tmp);
      free(tmp);
      return (uae_u32)n;
    }

    case PSPDF_LINKS: {
      int handle = (int)nf_get_param(params, 0);
      int page   = (int)nf_get_param(params, 1);
      int zoom   = (int)nf_get_param(params, 2);
      uaecptr out = nf_get_param(params, 3);
      int max     = (int)nf_get_param(params, 4);
      int32_t links[32 * 6];

      if (max <= 0) return (uae_u32)PSPDF_ERR;
      if (max > 32) max = 32;

      int n = pspdf_links(handle, page, zoom, links, max);
      if (n > 0 && out)
        for (int i = 0; i < n * 6; i++)
          nf_write_long(out + (uaecptr)i * 4, (uae_u32)links[i]);
      return (uae_u32)n;
    }

    case PSPDF_LINKURI: {
      int handle = (int)nf_get_param(params, 0);
      int page   = (int)nf_get_param(params, 1);
      int index  = (int)nf_get_param(params, 2);
      uaecptr buf = nf_get_param(params, 3);
      int len     = (int)nf_get_param(params, 4);
      char uri[1024];

      if (!buf || len <= 0) return (uae_u32)PSPDF_ERR;
      if (len > (int)sizeof(uri)) len = (int)sizeof(uri);

      int n = pspdf_link_uri(handle, page, index, uri, len);
      if (n >= 0)
        nf_write_string(buf, (uae_u32)len, uri);
      return (uae_u32)n;
    }

    case PSPDF_OUTLINE: {
      int handle = (int)nf_get_param(params, 0);
      int index  = (int)nf_get_param(params, 1);
      uaecptr buf = nf_get_param(params, 2);
      int32_t depth = 0, page = 0;
      char title[PSPDF_TITLE_MAX];

      if (!buf) return (uae_u32)PSPDF_ERR;

      if (pspdf_outline(handle, index, &depth, &page,
                        title, sizeof(title)) != PSPDF_OK)
        return (uae_u32)PSPDF_ERR;

      nf_write_long(buf, (uae_u32)depth);
      nf_write_long(buf + 4, (uae_u32)page);
      nf_write_string(buf + 8, sizeof(title), title);
      return 0;
    }

    case PSPDF_META: {
      int handle = (int)nf_get_param(params, 0);
      int which  = (int)nf_get_param(params, 1);
      uaecptr buf = nf_get_param(params, 2);
      int len     = (int)nf_get_param(params, 3);
      char meta[512];

      if (!buf || len <= 0) return (uae_u32)PSPDF_ERR;
      if (len > (int)sizeof(meta)) len = (int)sizeof(meta);

      int n = pspdf_meta(handle, which, meta, len);
      if (n >= 0)
        nf_write_string(buf, (uae_u32)len, meta);
      return (uae_u32)n;
    }

    case PSPDF_HILITE: {
      int handle = (int)nf_get_param(params, 0);
      int page   = (int)nf_get_param(params, 1);
      uaecptr rp = nf_get_param(params, 2);
      int n      = (int)nf_get_param(params, 3);
      uae_u32 rgb = nf_get_param(params, 4);
      int32_t rects[PSPDF_HILITE_MAX * 4];

      if (n < 0) n = 0;
      if (n > PSPDF_HILITE_MAX) n = PSPDF_HILITE_MAX;
      if (n && !rp) return (uae_u32)PSPDF_ERR;
      for (int i = 0; i < n * 4; i++)
        rects[i] = (int32_t)nf_read_long(rp + (uaecptr)i * 4);
      return (uae_u32)pspdf_hilite(handle, page, rects, n, rgb);
    }

    case PSPDF_PREFETCH:
      return (uae_u32)pspdf_prefetch((int)nf_get_param(params, 0),
                                     (int)nf_get_param(params, 1),
                                     (int)nf_get_param(params, 2),
                                     (int)nf_get_param(params, 3));

    case PSPDF_CONTINUOUS:
      return (uae_u32)pspdf_continuous((int)nf_get_param(params, 0),
                                       (int)nf_get_param(params, 1),
                                       (int)nf_get_param(params, 2));
  }

  return (uae_u32)PSPDF_ERR;
}

/* PSWEB: the web browser's engine link (platforms/atari/web/psweb_client.c).
 * The engine is a separate process; every call here pushes a record into a
 * ring, reads a few words the connector thread keeps current, or copies
 * pixels out of shared memory. Nothing waits. Safe under the JIT invariant. */
/* A GEMDOS path handed to LOAD (TeraDesk opening an .HTM with WEBGEM, or
 * one typed into the address field) can only be read by the Pi when it is
 * on a HOSTFS drive: map it with the shared GEMDOS->host translation and
 * hand WebKit a file:// URL. Anything else answers PSWEB_ERR and WEBGEM
 * says so. */
static bool psweb_gemdos_to_file_url(const char *gem, char *out, size_t outsz)
{
  char host[512];
  static const char hex[] = "0123456789ABCDEF";
  size_t n = 0;

  if (!mp3_gemdos_to_host(gem, host, sizeof host))
    return false;
  if (outsz < 8)
    return false;
  memcpy(out, "file://", 7);
  n = 7;
  for (const unsigned char *p = (const unsigned char *)host; *p && n + 4 < outsz; p++) {
    if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
        (*p >= '0' && *p <= '9') || strchr("/-._~", *p)) {
      out[n++] = (char)*p;
    } else {
      out[n++] = '%';
      out[n++] = hex[*p >> 4];
      out[n++] = hex[*p & 15];
    }
  }
  out[n] = 0;
  return true;
}

static uae_u32 nf_call_psweb(uae_u32 subid, uaecptr params)
{
  char str[PSWEB_STR_MAX];

  switch (subid) {
    case PSWEB_VERSION:
      return PSWEB_API_VERSION;

    case PSWEB_STATUS:
      return (uae_u32)psweb_status();

    case PSWEB_VIEW_NEW:
      return (uae_u32)(psweb_cmd(PSWEB_CMD_VIEW_NEW,
                                 (int32_t)nf_get_param(params, 0),
                                 (int32_t)nf_get_param(params, 1),
                                 (int32_t)nf_get_param(params, 2),
                                 (int32_t)nf_get_param(params, 3), 0, 0, NULL) == PSWEB_OK ? 1 : PSWEB_NOTCONN);

    case PSWEB_VIEW_FREE:
      return (uae_u32)psweb_cmd(PSWEB_CMD_VIEW_FREE, 0, 0, 0, 0, 0, 0, NULL);

    case PSWEB_VIEW_SIZE:
      return (uae_u32)psweb_cmd(PSWEB_CMD_VIEW_SIZE,
                                (int32_t)nf_get_param(params, 1),
                                (int32_t)nf_get_param(params, 2), 0, 0, 0, 0, NULL);

    case PSWEB_VIEW_STATE:
      return (uae_u32)psweb_cmd(PSWEB_CMD_VIEW_STATE,
                                (int32_t)nf_get_param(params, 1), 0, 0, 0, 0, 0, NULL);

    case PSWEB_LOAD:
      nf_read_string(nf_get_param(params, 1), str, sizeof(str));
      if (((str[0] >= 'A' && str[0] <= 'Z') || (str[0] >= 'a' && str[0] <= 'z')) &&
          str[1] == ':' && (str[2] == '\\' || str[2] == '/')) {
        char url[PSWEB_STR_MAX];
        if (!psweb_gemdos_to_file_url(str, url, sizeof url))
          return (uae_u32)PSWEB_ERR;          /* not on a HOSTFS drive */
        return (uae_u32)psweb_cmd(PSWEB_CMD_LOAD, 0, 0, 0, 0, 0, 0, url);
      }
      return (uae_u32)psweb_cmd(PSWEB_CMD_LOAD, 0, 0, 0, 0, 0, 0, str);

    case PSWEB_NAV:
      return (uae_u32)psweb_cmd(PSWEB_CMD_NAV,
                                (int32_t)nf_get_param(params, 1), 0, 0, 0, 0, 0, NULL);

    case PSWEB_POLL: {
      uaecptr out = nf_get_param(params, 1);
      struct psweb_pollstate st;
      int rc = psweb_poll(&st);
      if (out) {
        nf_write_long(out + 0,  st.frame_serial);
        nf_write_long(out + 4,  st.n_damage);
        nf_write_long(out + 8,  st.progress);
        nf_write_long(out + 12, st.flags);
        nf_write_long(out + 16, st.cursor);
        nf_write_long(out + 20, st.title_serial);
        nf_write_long(out + 24, st.uri_serial);
        nf_write_long(out + 28, st.dialog);
      }
      return (uae_u32)rc;
    }

    case PSWEB_FETCH: {
      uaecptr dest = nf_get_param(params, 1);
      uae_u32 stride = nf_get_param(params, 2);
      uae_u32 rows = nf_get_param(params, 3);
      uaecptr rectp = nf_get_param(params, 4);
      int max = (int)nf_get_param(params, 5);
      uae_u8 *p;
      int32_t rects[PSWEB_DAMAGE_MAX * 4];

      if (!dest || !stride || !rows)
        return (uae_u32)PSWEB_ERR;
      if (!nf_host_ram_ptr(dest, stride * rows, &p)) {
        printf("[PSWEB] fetch buffer at %08x is not host RAM "
               "(use Mxalloc(size, 1) for TT-RAM)\n", (unsigned)dest);
        return (uae_u32)PSWEB_ERR;
      }
      if (max > PSWEB_DAMAGE_MAX) max = PSWEB_DAMAGE_MAX;
      int n = psweb_fetch(p, stride, rows, rects, max);
      if (n > 0 && rectp) {
        int lim = n < max ? n : max;
        for (int i = 0; i < lim * 4; i++)
          nf_write_long(rectp + (uaecptr)i * 4, (uae_u32)rects[i]);
      }
      return (uae_u32)n;
    }

    case PSWEB_POINTER:
      return (uae_u32)psweb_cmd(PSWEB_CMD_POINTER,
                                (int32_t)nf_get_param(params, 1),
                                (int32_t)nf_get_param(params, 2),
                                (int32_t)nf_get_param(params, 3),
                                (int32_t)nf_get_param(params, 4),
                                (int32_t)nf_get_param(params, 5), 0, NULL);

    case PSWEB_SCROLL:
      return (uae_u32)psweb_cmd(PSWEB_CMD_SCROLL,
                                (int32_t)nf_get_param(params, 1),
                                (int32_t)nf_get_param(params, 2),
                                (int32_t)nf_get_param(params, 3),
                                (int32_t)nf_get_param(params, 4),
                                (int32_t)nf_get_param(params, 5), 0, NULL);

    case PSWEB_KEY:
      return (uae_u32)psweb_cmd(PSWEB_CMD_KEY,
                                (int32_t)nf_get_param(params, 1),
                                (int32_t)nf_get_param(params, 2),
                                (int32_t)nf_get_param(params, 3), 0, 0, 0, NULL);

    case PSWEB_TEXT:
      nf_read_string(nf_get_param(params, 1), str, sizeof(str));
      return (uae_u32)psweb_cmd(PSWEB_CMD_TEXT, 0, 0, 0, 0, 0, 0, str);

    case PSWEB_GETSTR: {
      int which = (int)nf_get_param(params, 1);
      uaecptr buf = nf_get_param(params, 2);
      int len = (int)nf_get_param(params, 3);
      if (!buf || len <= 0)
        return (uae_u32)PSWEB_ERR;
      if (len > (int)sizeof(str)) len = (int)sizeof(str);
      int n = psweb_getstr(which, str, len);
      if (n < 0)
        return (uae_u32)n;
      nf_write_string(buf, (uae_u32)len, str);
      return (uae_u32)n;
    }

    case PSWEB_ZOOM:
      return (uae_u32)psweb_cmd(PSWEB_CMD_ZOOM,
                                (int32_t)nf_get_param(params, 1), 0, 0, 0, 0, 0, NULL);

    case PSWEB_SETTING: {
      uaecptr sp = nf_get_param(params, 3);
      str[0] = 0;
      if (sp)
        nf_read_string(sp, str, sizeof(str));
      return (uae_u32)psweb_cmd(PSWEB_CMD_SETTING,
                                (int32_t)nf_get_param(params, 1),
                                (int32_t)nf_get_param(params, 2), 0, 0, 0, 0,
                                str[0] ? str : NULL);
    }

    default:
      return (uae_u32)PSWEB_ERR;
  }
}

/* PSDOS: DOS games (platforms/atari/dos/psdos_client.c, psdos-design.md).
 * psdos runs DOSBox Pure on the Pi; every call here pushes a record into a
 * ring, reads a few words the connector thread keeps current, or copies
 * one damage band of pixels out of shared memory. Nothing waits. Safe
 * under the JIT invariant. */
/*
 * Every 5 s while the DOS window is open: how DOSGEM's loop is doing.
 * ticks = its POLLs, taken = FETCHes that got a frame, fetch = the host
 * copy into its buffer, after = from a taken FETCH to the next POLL (the
 * blit and GEM's redraw bookkeeping), big blits = fVDI copies of 64K+
 * pixels (the frame going to the screen) and the path they took.
 */
static void psdos_dosgem_stats(int what, uint64_t us)
{
  static uint64_t since, polls, takes, fetch_us, after_sum, after_max, t_take;
  static uint64_t blit_n0, blit_us0, blit_px0;
  /* Off unless asked for (PISTORM_PSDOS_STATS=1): a line every 5 s for as
   * long as the window is open filled the console and the journal. */
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("PISTORM_PSDOS_STATS");
    on = e && *e && *e != '0';
  }
  if (!on)
    return;
  const uint64_t now = get_time_us();
  if (what == 0) {                         /* POLL */
    polls++;
    if (t_take) {
      uint64_t d = now - t_take;
      after_sum += d;
      if (d > after_max) after_max = d;
      t_take = 0;
    }
  } else {                                 /* a FETCH that took a frame */
    takes++;
    fetch_us += us;
    t_take = now;
  }
  if (!since) {
    since = now;
    blit_n0 = g_big_blit_n; blit_us0 = g_big_blit_us; blit_px0 = g_big_blit_px;
    return;
  }
  if (now - since < 5000000)
    return;
  const double el = (now - since) / 1e6;
  const uint64_t bn = g_big_blit_n - blit_n0;
  fprintf(stderr, "[PSDOS] dosgem: ticks %.1f/s, taken %.1f/s, fetch %.2f ms, "
          "after %.1f ms avg %.1f max, big blits %.1f/s %.2f ms avg %.0f Kpx (%s)\n",
          polls / el, takes / el, takes ? fetch_us / 1e3 / takes : 0.0,
          takes ? after_sum / 1e3 / takes : 0.0, after_max / 1e3,
          bn / el, bn ? (g_big_blit_us - blit_us0) / 1e3 / bn : 0.0,
          bn ? (g_big_blit_px - blit_px0) / 1e3 / bn : 0.0, g_big_blit_path);
  since = now; polls = takes = fetch_us = after_sum = after_max = 0;
  blit_n0 = g_big_blit_n; blit_us0 = g_big_blit_us; blit_px0 = g_big_blit_px;
}

static uae_u32 nf_call_psdos(uae_u32 subid, uaecptr params)
{
  char str[PSDOS_STR_MAX];

  switch (subid) {
    case PSDOS_VERSION:
      return PSDOS_API_VERSION;

    case PSDOS_STATUS:
      return (uae_u32)psdos_status();

    case PSDOS_VIEW_NEW: {
      int r = psdos_cmd(PSDOS_CMD_VIEW_NEW, (int32_t)nf_get_param(params, 0),
                        (int32_t)nf_get_param(params, 1),
                        (int32_t)nf_get_param(params, 2), NULL);
      return (uae_u32)(r == PSDOS_OK ? 1 : r);
    }

    case PSDOS_VIEW_FREE:
      return (uae_u32)psdos_cmd(PSDOS_CMD_VIEW_FREE, 0, 0, 0, NULL);

    case PSDOS_VIEW_SIZE:
      return (uae_u32)psdos_cmd(PSDOS_CMD_VIEW_SIZE, (int32_t)nf_get_param(params, 0),
                                (int32_t)nf_get_param(params, 1), 0, NULL);

    case PSDOS_STATE: {
      int bits = (int)nf_get_param(params, 0);
      psdos_set_focus((bits & 2) != 0);
      return (uae_u32)psdos_cmd(PSDOS_CMD_STATE, bits, 0, 0, NULL);
    }

    case PSDOS_LOAD: {
      /* a GEMDOS path the Pi can read (HOSTFS) -> host path; none or "" =
       * the bare DOS prompt. A trailing backslash (a folder) is kept. */
      uaecptr sp = nf_get_param(params, 0);
      char host[PSDOS_STR_MAX];
      str[0] = 0;
      if (sp)
        nf_read_string(sp, str, sizeof(str));
      if (!str[0])
        return (uae_u32)psdos_cmd(PSDOS_CMD_LOAD, 0, 0, 0, NULL);
      if (!mp3_gemdos_to_host(str, host, sizeof host)) {
        printf("[PSDOS] %s is not on a HOSTFS drive - the Pi cannot read it\n", str);
        return (uae_u32)PSDOS_ERR;
      }
      return (uae_u32)psdos_cmd(PSDOS_CMD_LOAD, 0, 0, 0, host);
    }

    case PSDOS_POLL: {
      uaecptr out = nf_get_param(params, 0);
      struct psdos_pollstate st;
      int rc = psdos_poll(&st);
      if (psdos_view_open())
        psdos_dosgem_stats(0, 0);
      if (out) {
        nf_write_long(out + 0,  st.frame_serial);
        nf_write_long(out + 4,  st.flags);
        nf_write_long(out + 8,  st.fps_x100);
        nf_write_long(out + 12, st.src_w);
        nf_write_long(out + 16, st.src_h);
        nf_write_long(out + 20, st.capture);
        nf_write_long(out + 24, st.title_serial);
        nf_write_long(out + 28, st.capture_serial);
      }
      return (uae_u32)rc;
    }

    case PSDOS_FETCH: {
      uaecptr dest = nf_get_param(params, 0);
      uae_u32 stride = nf_get_param(params, 1);
      uae_u32 rows = nf_get_param(params, 2);
      uaecptr rectp = nf_get_param(params, 3);
      uae_u8 *p;
      int32_t rect[4] = { 0, 0, 0, 0 };

      /* a view is at most 1920x1080x4: refuse anything that is not a
       * plausible screen buffer before multiplying */
      if (!dest || !stride || !rows || stride > PSDOS_MAX_W * 4u + 64u ||
          rows > PSDOS_MAX_H)
        return (uae_u32)PSDOS_ERR;
      if (!nf_host_ram_ptr(dest, stride * rows, &p)) {
        printf("[PSDOS] fetch buffer at %08x is not host RAM "
               "(use Mxalloc(size, 1) for TT-RAM)\n", (unsigned)dest);
        return (uae_u32)PSDOS_ERR;
      }
      const uint64_t ft0 = get_time_us();
      int n = psdos_fetch(p, stride, rows, rect);
      if (n > 0)
        psdos_dosgem_stats(1, get_time_us() - ft0);
      if (n > 0 && rectp)
        for (int i = 0; i < 4; i++)
          nf_write_long(rectp + (uaecptr)i * 4, (uae_u32)rect[i]);
      return (uae_u32)n;
    }

    case PSDOS_KEY:
      psdos_key_gem((uint8_t)nf_get_param(params, 1), (int)nf_get_param(params, 0));
      return PSDOS_OK;

    case PSDOS_CAPTURE:
      psdos_set_capture((int)nf_get_param(params, 0));
      return (uae_u32)((psdos_status() & PSDOS_ST_CAPTURE) ? 1 : 0);

    case PSDOS_GETSTR: {
      int which = (int)nf_get_param(params, 0);
      uaecptr buf = nf_get_param(params, 1);
      int len = (int)nf_get_param(params, 2);
      if (!buf || len <= 0)
        return (uae_u32)PSDOS_ERR;
      if (len > (int)sizeof(str)) len = (int)sizeof(str);
      int n = psdos_getstr(which, str, len);
      if (n < 0)
        return (uae_u32)n;
      nf_write_string(buf, (uae_u32)len, str);
      return (uae_u32)n;
    }

    case PSDOS_RESET:
      return (uae_u32)psdos_cmd(PSDOS_CMD_RESET, 0, 0, 0, NULL);

    case PSDOS_OPTION: {
      uaecptr sp = nf_get_param(params, 0);
      str[0] = 0;
      if (sp)
        nf_read_string(sp, str, sizeof(str));
      if (!str[0])
        return (uae_u32)PSDOS_ERR;
      return (uae_u32)psdos_cmd(PSDOS_CMD_OPTION, 0, 0, 0, str);
    }

    default:
      return (uae_u32)PSDOS_ERR;
  }
}

/* -----------------------------------------------------------------------
 * FVDICON: the TOS text console on the fVDI screen.
 *
 * With fVDI the screen is a host framebuffer the ROM knows nothing about,
 * so EmuTOS's VT52 console (Bconout CON, the text of every TOS program,
 * EmuCON included) keeps drawing into the native ST screen. FVDICON.PRG
 * (atari-tools/fvdicon) hooks the BIOS console vectors (xconout CON at
 * $586, RAWCON at $592) and hands each character here; this is the VT52
 * terminal that draws it into the fVDI framebuffer, in whatever depth the
 * mode is. When fVDI has not set a mode yet (boot, AUTO folder) or no font
 * was given, a call answers 0 and the hook passes the character on to the
 * ROM console as before.
 *
 * Glyphs come from the guest's own 8x16 system font (Line-A font ring,
 * handed over once with FVDICON_FONT), so the console looks like the ROM's.
 * Colours are VT52 colour registers 0..15 (ESC b / ESC c): at 8 bpp the
 * register is the hardware palette index, as on a real ST; at 16/32 bpp
 * they map to fVDI's default VDI colours for the pen that owns that
 * register. The text cursor (ESC e / ESC f) is an inverted cell.
 * ----------------------------------------------------------------------- */
extern "C" int pistorm_fvdi_is_active(void);

enum fvdicon_ops {
  FVDICON_VERSION = 0,   /* -> 1                                           */
  FVDICON_PUTC,          /* p0 = char, VT52 console -> 1 drawn, 0 pass on  */
  FVDICON_RAWC,          /* p0 = char, raw console (no controls/escapes)   */
  FVDICON_FONT           /* p0 = Line-A font header (8 wide) -> 1 ok       */
};

static struct {
  bool     have_font;
  int      ch;                 /* cell height (font height, <= 16) */
  uint8_t  glyph[256][16];
  uint32_t mode_key;
  int      cols, rows;
  int      col, row, save_col, save_row;
  int      fg, bg;
  bool     reverse, wrap, cursor_on;
  int      esc, esc_row;
} g_con = { false, 16, {{0}}, 0, 0, 0, 0, 0, 0, 0, 15, 0,
            false, true, false, 0, 0 };

static uint32_t fvdicon_pixel(int reg)
{
  /* hardware register -> RGB of the VDI pen fVDI maps onto it
   * (tos_colours inverse; fVDI drivers/common/colours.c defaults) */
  static const uint8_t rgb[16][3] = {
    {255,255,255}, {255,  0,  0}, {  0,255,  0}, {255,255,  0},
    {  0,  0,255}, {255,  0,255}, {  0,255,255}, {187,187,187},
    {136,136,136}, {170,  0,  0}, {  0,170,  0}, {170,170,  0},
    {  0,  0,170}, {170,  0,170}, {  0,170,170}, {  0,  0,  0}
  };
  reg &= 15;
  const uint32_t bpp = pistorm_fvdi_bpp();
  if (bpp == 8)
    return (uint32_t)reg;
  const uint32_t r = rgb[reg][0], g = rgb[reg][1], b = rgb[reg][2];
  if (bpp == 16)
    return ((r & 0xf8u) << 8) | ((g & 0xfcu) << 3) | (b >> 3);
  return (r << 16) | (g << 8) | b;
}

static void fvdicon_fill(int x, int y, int w, int h, uint32_t px)
{
  for (int yy = 0; yy < h; yy++)
    fvdi_fill_solid_span(x, y + yy, w, px);
}

static void fvdicon_clear_cells(int c0, int r0, int c1, int r1)  /* incl. */
{
  if (c1 < c0 || r1 < r0)
    return;
  fvdicon_fill(c0 * 8, r0 * g_con.ch, (c1 - c0 + 1) * 8,
               (r1 - r0 + 1) * g_con.ch, fvdicon_pixel(g_con.bg));
}

static void fvdicon_cursor_xor(void)
{
  const uint32_t bytes = fvdi_bytes_per_pixel();
  const uint32_t mask = bytes == 1 ? 0xffu : bytes == 2 ? 0xffffu : 0xffffffu;
  const int x = g_con.col * 8, y = g_con.row * g_con.ch;
  for (int r = 0; r < g_con.ch; r++) {
    uint8_t *p = fvdi_screen_span_ptr(x, y + r, 8);
    if (!p)
      continue;
    for (int i = 0; i < 8; i++)
      fvdi_store_px(p + i * bytes, bytes,
                    ~fvdi_load_px(p + i * bytes, bytes) & mask);
    fvdi_note_screen_span(x, y + r, 8);
  }
}

static void fvdicon_glyph(uint8_t c)
{
  const uint32_t bytes = fvdi_bytes_per_pixel();
  uint32_t fg = fvdicon_pixel(g_con.fg), bg = fvdicon_pixel(g_con.bg);
  if (g_con.reverse) {
    const uint32_t t = fg; fg = bg; bg = t;
  }
  const int x = g_con.col * 8, y = g_con.row * g_con.ch;
  for (int r = 0; r < g_con.ch; r++) {
    uint8_t *p = fvdi_screen_span_ptr(x, y + r, 8);
    if (!p)
      continue;
    const uint8_t bits = g_con.glyph[c][r];
    for (int i = 0; i < 8; i++)
      fvdi_store_px(p + i * bytes, bytes, (bits & (0x80u >> i)) ? fg : bg);
    fvdi_note_screen_span(x, y + r, 8);
  }
}

/* rows [r0, r1] move up one line; r1 is cleared */
static void fvdicon_scroll_up(int r0, int r1)
{
  if (r1 > r0)
    fvdi_screen_copy_rows(0, (r0 + 1) * g_con.ch, 0, r0 * g_con.ch,
                          g_con.cols * 8, (r1 - r0) * g_con.ch);
  fvdicon_clear_cells(0, r1, g_con.cols - 1, r1);
}

/* rows [r0, r1] move down one line; r0 is cleared */
static void fvdicon_scroll_down(int r0, int r1)
{
  if (r1 > r0)
    fvdi_screen_copy_rows(0, r0 * g_con.ch, 0, (r0 + 1) * g_con.ch,
                          g_con.cols * 8, (r1 - r0) * g_con.ch);
  fvdicon_clear_cells(0, r0, g_con.cols - 1, r0);
}

static void fvdicon_linefeed(void)
{
  if (g_con.row < g_con.rows - 1)
    g_con.row++;
  else
    fvdicon_scroll_up(0, g_con.rows - 1);
}

static void fvdicon_printable(uint8_t c)
{
  fvdicon_glyph(c);
  if (g_con.col < g_con.cols - 1) {
    g_con.col++;
  } else if (g_con.wrap) {
    g_con.col = 0;
    fvdicon_linefeed();
  }
}

static int fvdicon_clamp(int v, int lo, int hi)
{
  return v < lo ? lo : v > hi ? hi : v;
}

static void fvdicon_escape(uint8_t c)
{
  const int last_c = g_con.cols - 1, last_r = g_con.rows - 1;

  switch (g_con.esc) {
    case 2:                                  /* ESC Y <row> */
      g_con.esc_row = (int)c - 32;
      g_con.esc = 3;
      return;
    case 3:                                  /* ESC Y row <col> */
      g_con.row = fvdicon_clamp(g_con.esc_row, 0, last_r);
      g_con.col = fvdicon_clamp((int)c - 32, 0, last_c);
      g_con.esc = 0;
      return;
    case 4: g_con.fg = c & 15; g_con.esc = 0; return;   /* ESC b n */
    case 5: g_con.bg = c & 15; g_con.esc = 0; return;   /* ESC c n */
  }

  g_con.esc = 0;
  switch (c) {
    case 'A': if (g_con.row > 0) g_con.row--; break;
    case 'B': if (g_con.row < last_r) g_con.row++; break;
    case 'C': if (g_con.col < last_c) g_con.col++; break;
    case 'D': if (g_con.col > 0) g_con.col--; break;
    case 'E':
      fvdicon_clear_cells(0, 0, last_c, last_r);
      g_con.col = g_con.row = 0;
      break;
    case 'H': g_con.col = g_con.row = 0; break;
    case 'I':
      if (g_con.row > 0) g_con.row--;
      else fvdicon_scroll_down(0, last_r);
      break;
    case 'J':
      fvdicon_clear_cells(g_con.col, g_con.row, last_c, g_con.row);
      fvdicon_clear_cells(0, g_con.row + 1, last_c, last_r);
      break;
    case 'K': fvdicon_clear_cells(g_con.col, g_con.row, last_c, g_con.row); break;
    case 'L': fvdicon_scroll_down(g_con.row, last_r); g_con.col = 0; break;
    case 'M': fvdicon_scroll_up(g_con.row, last_r); g_con.col = 0; break;
    case 'Y': g_con.esc = 2; break;
    case 'b': g_con.esc = 4; break;
    case 'c': g_con.esc = 5; break;
    case 'd':
      fvdicon_clear_cells(0, 0, last_c, g_con.row - 1);
      fvdicon_clear_cells(0, g_con.row, g_con.col, g_con.row);
      break;
    case 'e': g_con.cursor_on = true; break;
    case 'f': g_con.cursor_on = false; break;
    case 'j': g_con.save_col = g_con.col; g_con.save_row = g_con.row; break;
    case 'k':
      g_con.col = fvdicon_clamp(g_con.save_col, 0, last_c);
      g_con.row = fvdicon_clamp(g_con.save_row, 0, last_r);
      break;
    case 'l':
      fvdicon_clear_cells(0, g_con.row, last_c, g_con.row);
      g_con.col = 0;
      break;
    case 'o': fvdicon_clear_cells(0, g_con.row, g_con.col, g_con.row); break;
    case 'p': g_con.reverse = true; break;
    case 'q': g_con.reverse = false; break;
    case 'v': g_con.wrap = true; break;
    case 'w': g_con.wrap = false; break;
    default: break;                          /* unknown: swallowed, as TOS */
  }
}

/* false = not ours (fVDI screen not up, no font, or BEL) */
static bool fvdicon_char(uint8_t c, bool raw)
{
  if (!g_con.have_font || !pistorm_fvdi_is_active() ||
      !fvdi_bytes_per_pixel() || !pistorm_fvdi_fb_ptr())
    return false;
  if (!raw && c == 7 && !g_con.esc)
    return false;                            /* the ROM rings the bell */

  const uint32_t w = pistorm_fvdi_width(), h = pistorm_fvdi_height();
  const uint32_t key = (w << 16) ^ (h << 4) ^ pistorm_fvdi_bpp();
  if (key != g_con.mode_key) {               /* new mode: fresh geometry */
    g_con.mode_key = key;
    g_con.cols = (int)(w / 8);
    g_con.rows = (int)(h / (uint32_t)g_con.ch);
    g_con.col = g_con.row = g_con.save_col = g_con.save_row = 0;
    g_con.esc = 0;
  }
  if (g_con.cols <= 0 || g_con.rows <= 0)
    return false;
  g_con.col = fvdicon_clamp(g_con.col, 0, g_con.cols - 1);
  g_con.row = fvdicon_clamp(g_con.row, 0, g_con.rows - 1);

  fvdi_mfdb_cache_reset();
  const bool m = fvdi_mouse_obscure_all();
  if (g_con.cursor_on)
    fvdicon_cursor_xor();                    /* lift the cursor */

  if (raw) {
    fvdicon_printable(c);
  } else if (g_con.esc) {
    fvdicon_escape(c);
  } else {
    switch (c) {
      case 7:  break;
      case 8:  if (g_con.col > 0) g_con.col--; break;
      case 9:
        g_con.col = (g_con.col + 8) & ~7;
        if (g_con.col > g_con.cols - 1) g_con.col = g_con.cols - 1;
        break;
      case 10: case 11: case 12: fvdicon_linefeed(); break;
      case 13: g_con.col = 0; break;
      case 27: g_con.esc = 1; break;
      default:
        if (c >= 32)
          fvdicon_printable(c);
        break;                               /* other controls ignored */
    }
  }

  if (g_con.cursor_on)
    fvdicon_cursor_xor();                    /* and put it back */
  fvdi_mouse_unobscure(m);
  return true;
}

static uae_u32 fvdicon_font(uaecptr hdr)
{
  if (!hdr)
    return 0;
  const uint32_t first = nf_read_word(hdr + 36);
  const uint32_t last  = nf_read_word(hdr + 38);
  const uint32_t cellw = nf_read_word(hdr + 52);
  const uaecptr  offt  = nf_read_long(hdr + 72);
  const uaecptr  dat   = nf_read_long(hdr + 76);
  const uint32_t fw    = nf_read_word(hdr + 80);
  const uint32_t fh    = nf_read_word(hdr + 82);
  if (cellw != 8 || !offt || !dat || !fw || fh == 0 || fh > 16 ||
      last < first || last > 255)
    return 0;

  memset(g_con.glyph, 0, sizeof g_con.glyph);
  for (uint32_t c = first; c <= last; c++) {
    const uint32_t bit = nf_read_word(offt + (c - first) * 2u);
    for (uint32_t r = 0; r < fh; r++) {
      uint8_t v = 0;
      for (uint32_t i = 0; i < 8; i++) {
        const uint32_t b = bit + i;
        if (nf_read_byte(dat + r * fw + (b >> 3)) & (0x80u >> (b & 7u)))
          v |= (uint8_t)(0x80u >> i);
      }
      g_con.glyph[c][r] = v;
    }
  }
  g_con.ch = (int)fh;
  g_con.mode_key = 0;                        /* geometry follows the font */
  g_con.have_font = true;
  PS_INFO("[FVDICON] console font %ux%u, chars %u-%u\n",
          (unsigned)cellw, (unsigned)fh, (unsigned)first, (unsigned)last);
  return 1;
}

static uae_u32 nf_call_fvdicon(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case FVDICON_VERSION: return 1;
    case FVDICON_PUTC:
      return fvdicon_char((uint8_t)nf_get_param(params, 0), false) ? 1 : 0;
    case FVDICON_RAWC:
      return fvdicon_char((uint8_t)nf_get_param(params, 0), true) ? 1 : 0;
    case FVDICON_FONT:
      return fvdicon_font(nf_get_param(params, 0));
  }
  return 0;
}

/* PSVIDEL: the XBIOS half of the Falcon Videl / SuperVidel (PSVIDEL.PRG
 * turns the video XBIOS calls into these). platforms/atari/psvidel/. */
enum nf_psvidel_ops {
  PSVIDEL_VERSION = 0,  /* -> 0x00010000                                  */
  PSVIDEL_ENABLE,       /* p0 = VsetMode(-1) the TSR computed -> bit0 armed,
                           bit1 video RAM window, bit2 Falcon DSP + sound,
                           bit3 Videl/SuperVidel video, bit4 Falcon TOS
                           owns the Videl: SuperVidel XBIOS only          */
  PSVIDEL_DISABLE,
  PSVIDEL_SETMODE,      /* p0 = mode -> old mode | PSV_SM_* flags          */
  PSVIDEL_FIXMODE,      /* p0 = mode -> Vfixmode                           */
  PSVIDEL_GETSIZE,      /* p0 = mode -> bytes                              */
  PSVIDEL_SETRGB,       /* p0 = index, p1 = count, p2 = ptr to longs
                           0x00RRGGBB, p3 = ptr to a word buffer: when the
                           mode uses the STE registers the STE values land
                           there -> how many (0 = none)                    */
  PSVIDEL_GETRGB,       /* p0 = index, p1 = count, p2 = ptr                */
  PSVIDEL_SETPHYS,      /* p0 = address                                    */
  PSVIDEL_GETPHYS,
  PSVIDEL_ACTIVE,       /* -> 1 while a Falcon/SV mode owns the HDMI       */
  PSVIDEL_VMALLOC,      /* p0 = mode, p1 = value: ct60_vmalloc semantics   */
  PSVIDEL_SCREEN_ALLOC, /* p0 = bytes -> cleared video RAM (frees the last)*/
  PSVIDEL_INFO,         /* p0 = 0 w 1 h 2 bpp 3 base 4 mode 5 src 6 free   */
  PSVIDEL_SNDX,         /* p0 = XBIOS opcode (104/105, 109/110, 128-141), p1 = ptr
                           to its arguments -> the XBIOS result            */
  PSVIDEL_FALCON_INFO   /* p0 = falcon_info() selector                     */
};

static uae_u32 nf_call_psvidel(uae_u32 subid, uaecptr params)
{
  switch (subid) {
    case PSVIDEL_VERSION:
      return 0x00010000u;
    case PSVIDEL_ENABLE:
    {
      uae_u32 flags = 0;
      /* Falcon TOS drives the Videl, DSP and sound itself. PSVIDEL.PRG in
       * an AUTO folder would re-arm with its ST-compatible start mode,
       * dropping the TOS desktop's Falcon mode off the HDMI, and hook
       * XBIOS over TOS's own. Refused: the PRG says so and exits. */
      if (emulator_falcon_tos()) {
        /* ... but the SuperVidel half is not TOS's: with the video RAM
         * window (cfg psvidel + a 32-bit bus) the PRG stays as the
         * SV_XBIOS a real CT60 runs - SupV cookie and the SV calls only
         * (bit4), the Videl/DSP/sound left to TOS. */
        static int said;
        if (psvidel_svhw()) {
          /* The SuperVidel's XBIOS is in that ROM: no SupV, no SV calls.
           * Setbuffer and Buffptr still have to come here (bit5, see
           * below); bit6 tells the PRG to hook nothing else. An older PRG
           * does not know bit6 (no bit 16 in its argument) and would take
           * the SV calls from the ROM. */
          const int knows = (nf_get_param(params, 0) >> 16) & 1;
          const int snd = knows && falcon_configured();
          if (!said++)
            fprintf(stderr, "[PSVIDEL] PSVIDEL.PRG under the CT60 TOS - %s\n",
                    snd ? "TT-RAM sound buffers only (the SuperVidel's XBIOS is in the ROM)"
                        : knows ? "refused (cfg falcon_dsp is off, nothing for it to do)"
                                : "refused: an older copy, sound buffers in TT-RAM will be "
                                  "silent - copy the new PSVIDEL.PRG to AUTO");
          return snd ? 1u | 16u | 32u | 64u : 0u;
        }
        if (psvidel_configured() && psvidel_vram()) {
          if (!said++)
            fprintf(stderr, "[PSVIDEL] PSVIDEL.PRG under Falcon TOS - SuperVidel "
                            "XBIOS only (TOS keeps the Videl)\n");
          /* bit5: Setbuffer and Buffptr through the host all the same.
           * TOS's Setbuffer writes the 24-bit DMA registers, so a buffer
           * in TT-RAM (Sonic Falcon: loaded to TT-RAM, its stream ring in
           * BSS at $010F59B0) played the ST-RAM alias ($0F59B0) - silence
           * and clicks - and TOS's Buffptr gave back a 24-bit position the
           * program never found in its buffer, so it stopped mixing. The
           * host keeps all 32 bits (falcon_sound_xbios); the registers it
           * sets are the same ones TOS reads. */
          return 1u | 2u | 16u | (falcon_configured() ? 32u : 0u);
        }
        if (!said++)
          fprintf(stderr, "[PSVIDEL] PSVIDEL.PRG under Falcon TOS - refused "
                          "(TOS drives the Videl itself; no video RAM window "
                          "for a SuperVidel)\n");
        return 0;
      }
      if (psvidel_configured()) {
        uae_u32 v = psvidel_enable(nf_get_param(params, 0) & 0xFFFFu);
        if (v & 1)
          flags |= v | 8u;
      }
      if (falcon_configured()) {
        falcon_arm();
        flags |= 1u | 4u;
      }
      return flags;
    }
    case PSVIDEL_DISABLE:
      psvidel_disable();
      return 0;
    case PSVIDEL_SETMODE:
      return psvidel_setmode(nf_get_param(params, 0) & 0xFFFFu);
    case PSVIDEL_FIXMODE:
      return psvidel_fixmode(nf_get_param(params, 0) & 0xFFFFu);
    case PSVIDEL_GETSIZE:
      return psvidel_getsize(nf_get_param(params, 0) & 0xFFFFu);
    case PSVIDEL_SETRGB:
    {
      uae_u32 idx = nf_get_param(params, 0) & 0xFFFFu;
      uae_u32 cnt = nf_get_param(params, 1) & 0xFFFFu;
      uaecptr src = nf_get_param(params, 2);
      uaecptr ste = nf_get_param(params, 3);
      const int use_ste = psvidel_ste_palette_mode();
      uae_u32 n_ste = 0;
      if (idx > 255)
        return 0;
      if (cnt > 256 - idx)
        cnt = 256 - idx;
      for (uae_u32 i = 0; i < cnt; i++) {
        uae_u32 rgb = nf_read_long(src + i * 4u);
        psvidel_set_rgb(idx + i, rgb);
        if (use_ste && ste && idx + i < 16)
          nf_write_word(ste + 2u * n_ste++, psvidel_rgb_to_ste(rgb));
      }
      return n_ste;
    }
    case PSVIDEL_GETRGB:
    {
      uae_u32 idx = nf_get_param(params, 0) & 0xFFFFu;
      uae_u32 cnt = nf_get_param(params, 1) & 0xFFFFu;
      uaecptr dst = nf_get_param(params, 2);
      if (idx > 255)
        return 0;
      if (cnt > 256 - idx)
        cnt = 256 - idx;
      for (uae_u32 i = 0; i < cnt; i++)
        nf_write_long(dst + i * 4u, psvidel_get_rgb(idx + i));
      return 0;
    }
    case PSVIDEL_SETPHYS:
      psvidel_setphys(nf_get_param(params, 0));
      return 0;
    case PSVIDEL_GETPHYS:
      return psvidel_getphys();
    case PSVIDEL_ACTIVE:
      return psvidel_active() ? 1u : 0u;
    case PSVIDEL_VMALLOC:
      return psvidel_vmalloc(nf_get_param(params, 0) & 0xFFFFu,
                             nf_get_param(params, 1));
    case PSVIDEL_SCREEN_ALLOC:
      return psvidel_screen_alloc(nf_get_param(params, 0));
    case PSVIDEL_INFO:
      return psvidel_info(nf_get_param(params, 0));
    case PSVIDEL_SNDX:
    {
      /* the Falcon sound XBIOS: arguments are words except setbuffer's
       * two addresses and buffptr's pointer */
      int op = (int)(nf_get_param(params, 0) & 0xFFFFu);
      uaecptr ap = nf_get_param(params, 1);
      static int sndx_log = -1;
      if (sndx_log < 0) { const char *e = getenv("PISTORM_SNDX_LOG"); sndx_log = (e && *e == '1'); }
      if (sndx_log) fprintf(stderr, "[SNDX] call op=%d\n", op);
      int32_t a[5] = { 0, 0, 0, 0, 0 };
      uint32_t out4[4] = { 0, 0, 0, 0 };
      if (op == 109 || op == 110) {
        /* Dsp_ExecProg(codeptr.l, codesize.l, ability.w) /
         * Dsp_ExecBoot(codeptr.l, codesize.l): codesize in DSP words of
         * 3 bytes. 32K words of memory plus block headers at most. */
        uaecptr code = nf_read_long(ap);
        uae_u32 n = nf_read_long(ap + 4);
        if (op == 110 && n > 512) n = 512;
        if (sndx_log) fprintf(stderr, "[SNDX] %s code=%06X n=%u\n",
                              op == 110 ? "ExecBoot" : "ExecProg", (unsigned)code, (unsigned)n);
        if (!code || n == 0 || n > 0x10000u) {
          if (sndx_log) fprintf(stderr, "[SNDX] ExecProg SKIPPED (bad code/n) -> 0\n");
          return 0;
        }
        uint32_t *w = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!w)
          return 0;
        for (uae_u32 i = 0; i < n; i++) {
          uaecptr p = code + 3u * i;
          w[i] = ((uint32_t)nf_read_byte(p) << 16) |
                 ((uint32_t)nf_read_byte(p + 1) << 8) |
                 (uint32_t)nf_read_byte(p + 2);
        }
        falcon_dsp_exec(w, n, op == 110);
        free(w);
        return 0;
      }
      switch (op) {
        case 130: case 133: case 135: case 137: case 138:
          a[0] = (int16_t)nf_read_word(ap);
          a[1] = (int16_t)nf_read_word(ap + 2);
          break;
        case 132: case 134: case 136: case 140:
          a[0] = (int16_t)nf_read_word(ap);
          break;
        case 131:
          a[0] = (int16_t)nf_read_word(ap);
          a[1] = (int32_t)nf_read_long(ap + 2);
          a[2] = (int32_t)nf_read_long(ap + 6);
          break;
        case 139:
          for (int i = 0; i < 5; i++)
            a[i] = (int16_t)nf_read_word(ap + 2u * (uae_u32)i);
          break;
        default:
          break;
      }
      int32_t r = falcon_sound_xbios(op, a, out4);
      if (sndx_log) fprintf(stderr, "[SNDX] op=%d a0=%d a1=%d a2=%d -> %d\n",
                            op, (int)a[0], (int)a[1], (int)a[2], (int)r);
      if (op == 141) {
        uaecptr p = nf_read_long(ap);
        if (p)
          for (int i = 0; i < 4; i++)
            nf_write_long(p + 4u * (uae_u32)i, out4[i]);
      }
      return (uae_u32)r;
    }
    case PSVIDEL_FALCON_INFO:
      return falcon_info(nf_get_param(params, 0));
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* HOSTDOS: HOSTFS drives under plain TOS (hostdos.cpp, PSHOSTFS.PRG)     */
/* ------------------------------------------------------------------ */
static void hostdos_mem_read(uint32_t addr, void *dst, uint32_t n)
{
  uae_u8 *p;
  if (nf_host_ram_ptr(addr, n, &p)) {
    memcpy(dst, p, n);
    return;
  }
  uae_u8 *d = (uae_u8 *)dst;
  for (uint32_t i = 0; i < n; i++)
    d[i] = nf_read_byte(addr + i);
}

/* ST-RAM goes through pistorm_dma_to_stram one 4 KB page at a time: it
 * checks only the first and last page of a call for compiled code, so a
 * page-sized chunk keeps a program load or a big Fread honest with the
 * JIT. TT-RAM is a plain copy - a page holding compiled code is host
 * write-protected and the TTSMC handler flushes on the fault. */
static void hostdos_mem_write(uint32_t addr, const void *src, uint32_t n)
{
  const uae_u8 *s = (const uae_u8 *)src;
  uint32_t top = pistorm_stram_top();
  while (n) {
    uae_u8 *p;
    if (addr < top) {
      uint32_t k = 0x1000u - (addr & 0xFFFu);
      if (k > n) k = n;
      if (k > top - addr) k = top - addr;
      pistorm_dma_to_stram(addr, s, k);
      addr += k; s += k; n -= k;
    } else if (nf_host_ram_ptr(addr, n, &p)) {
      memcpy(p, s, n);
      return;
    } else {
      nf_write_byte(addr, *s);
      addr++; s++; n--;
    }
  }
}

static int hostdos_debug(void)
{
  return hostfs_debug_enabled() ? 1 : 0;
}

static void hostdos_attach(void)
{
  static const hostdos_mem_t mem = { hostdos_mem_read, hostdos_mem_write };
  hostdos_drive_t d[HOSTDOS_DRIVES];
  memset(d, 0, sizeof d);
  for (unsigned i = 0; i < HOSTDOS_DRIVES && i < ATARI_NATFEAT_HOSTFS_MAX_DRIVES; i++) {
    d[i].enabled = g_nf_config.hostfs[i].enabled && g_nf_config.hostfs[i].path[0];
    d[i].readonly = g_nf_config.hostfs[i].readonly;
    snprintf(d[i].path, sizeof d[i].path, "%s", g_nf_config.hostfs[i].path);
  }
  hostdos_init(d, &mem, hostdos_debug);
}

static uae_u32 nf_call_hostdos(uae_u32 subid, uaecptr params)
{
  uint32_t p[4];
  for (unsigned i = 0; i < 4; i++)
    p[i] = nf_get_param(params, i);
  return hostdos_call(subid, p);
}

extern "C" volatile uint32_t pistorm_cpu_hostop;   /* emulator.c */

static uae_u32 nf_call(uaecptr stack)
{
  uae_u32 id = nf_read_long(stack + 4);
  uae_u32 index = NF_INDEX(id);
  uae_u32 subid = NF_SUBID(id);
  uaecptr params = stack + 8;

  if (index >= NF_FEATURE_COUNT)
    return 0;

  /* Tell ipl_task which host-side call is holding off interrupts
   * (emulator.c, WHAT THE CPU THREAD IS DOING). Cleared by the caller,
   * atari_natfeat_handle_opcode, once this returns. */
  pistorm_cpu_hostop = 0x80000000u | (index << 8) | (subid & 0xFFu);

  switch (index) {
    case NF_FEATURE_NAME:
      return nf_call_name(params);
    case NF_FEATURE_VERSION:
      return NF_VERSION_VALUE;
    case NF_FEATURE_STDERR:
      return nf_call_stderr(params);
    case NF_FEATURE_ETHERNET:
      return nf_call_ethernet(subid, params);
    case NF_FEATURE_HOSTFS:
      return nf_call_hostfs(subid, params);
    case NF_FEATURE_FVDI:
      return nf_call_fvdi(subid, params);
    case NF_FEATURE_MP3:
      return nf_call_mp3(subid, params);
    case NF_FEATURE_VIDEO:
      return nf_call_video(subid, params);
    case NF_FEATURE_PSCTRL:
      return nf_call_psctrl(subid, params);
    case NF_FEATURE_PSIMG:
      return nf_call_psimg(subid, params);
    case NF_FEATURE_STBOX:
      return nf_call_stbox(subid, params);
    case NF_FEATURE_PSPDF:
      return nf_call_pspdf(subid, params);
    case NF_FEATURE_PSWEB:
      return nf_call_psweb(subid, params);
    case NF_FEATURE_FVDICON:
      return nf_call_fvdicon(subid, params);
    case NF_FEATURE_PSVIDEL:
      return nf_call_psvidel(subid, params);
    case NF_FEATURE_PSDOS:
      return nf_call_psdos(subid, params);
    case NF_FEATURE_HOSTDOS:
      return nf_call_hostdos(subid, params);
    case NF_FEATURE_PS3D:
      return nf_call_ps3d(subid, params);
    case NF_FEATURE_PSPAD: {             /* the gamepad's mapping: padlive.h */
      uint32_t p[4];
      for (unsigned i = 0; i < 4; i++)
        p[i] = nf_get_param(params, i);
      return (uae_u32)padlive_call(subid, p);
    }
  }

  return 0;
}

/* INVARIANT (relied on by the JIT): this must behave as an ordinary
 * straight-line instruction. It may not modify the PC other than the +2
 * below, may not branch, and may not raise a 68k exception. build_comp()
 * declares 0x7300/0x7301 as cflow = fl_normal on the strength of that, which
 * lets a NatFeat call sit in the middle of a translated block instead of
 * terminating it. A future sub-handler that needs to change control flow
 * must revert that declaration to fl_trap. */
bool atari_natfeat_handle_opcode(uae_u32 opcode, uae_u32 *cycles)
{
  if (opcode != NF_ID_OPCODE && opcode != NF_CALL_OPCODE)
    return false;

  uaecptr stack = m68k_areg(regs, 7);
  uae_u32 result = opcode == NF_ID_OPCODE ? nf_get_id(stack) : nf_call(stack);
  pistorm_cpu_hostop = 0;
  m68k_dreg(regs, 0) = result;

  m68k_incpc_normal(2);
  /* The prefetch-accurate core (cpu_compatible) executes regs.ir, not
   * the word at the PC: without a refill it runs this $7300/$7301 again
   * at every following PC (field case 23 Oct: EmuTOS's NatFeat probe at
   * $E0A2A6, then $7300 "executed" two bytes at a time through the rest
   * of the ROM). A no-op for the other cores. */
  fill_prefetch();
  if (cycles)
    *cycles = (1 * 4 * CYCLE_UNIT / 2) * 4;
  return true;
}
