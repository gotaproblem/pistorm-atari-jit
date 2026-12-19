/* SPDX-License-Identifier: MIT
 *
 * stbox_host.c - the normal-core half of the ST sandbox: ROM/RAM loading,
 * DRM overlay presentation and lifecycle. Everything with a syscall in it
 * lives here; the core-3 slice engine in stbox.c never calls this file.
 *
 * Presentation follows vidplane.c's hard-won rules on the shared DRM fd:
 *   - legacy/atomic coexistence: non-blocking atomic commits with NO
 *     page-flip event, falling back to blocking SetPlane (see vidplane.c
 *     for why two event consumers on one fd steal each other's events).
 *   - plane choice: walk the plane list, skip the guest's plane and any
 *     plane that already has a framebuffer attached (vidplay's plane shows
 *     up busy, so the two features never fight over an overlay).
 *
 * The render thread runs SCHED_OTHER on cores 0/1 only - cores 2 (JIT CPU,
 * SCHED_FIFO) and 3 (ipl_task + the sandbox CPU) are off-limits, same
 * lesson as avrecord.c/vidplay.c.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <dirent.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include "stbox.h"
#include "../et4000/et4000_drm.h"
#include "../../../third_party/musashi/m68k.h"   /* m68k_disassemble */
#include "stbox_render.h"
#include "stbox_nf.h"
#include "stbox_disks.h"
#include "../fdd/atari_fdd.h"            /* fdd_next_in_set / fdd_nth_in_set */
#include "platforms/atari/psctrl/psctrl_tunables.h"   /* pst_dbg_hostfs */

/* config_file.h can't be included here: its M68K_CPU_TYPE_* enum (the
 * JIT-side copy) collides with the identical names in Musashi's m68k.h
 * above. Declare the two accessors we need instead. */
extern const char *emulator_config_stbox_tos(void);   /* "" if unset */
extern int emulator_config_stbox_plane(void);         /* 0 if unset  */
extern const char *emulator_config_rom_path(void);    /* "" if unset */
/* PSCTRL's box-class values (psctrl_settings.cpp): what the user chose in
 * the settings window this session, which the running config does not
 * see until the emulator restarts. NULL / 0 = PSCTRL has not been used. */
extern const char *psctrl_box_stbox_tos(void);
extern int psctrl_box_stbox_plane(int *plane);
extern const char *psctrl_box_stbox_floppy(void);
extern int psctrl_box_stbox_hostfs(int *mode);
/* config_file.c: the box's start disk and hostfs mode, and the machine's
 * own hostfs lines, which the box mirrors */
extern const char *emulator_config_stbox_floppy(void);   /* "" if unset */
extern int emulator_config_stbox_hostfs(void);           /* 0 off 1 ro 2 rw */
extern int emulator_config_hostfs_drive(int i, const char **path, int *ro);
extern int emulator_config_stbox_ste(void);
extern int emulator_config_stbox_16mhz(void);
extern int psctrl_box_stbox_ste(int *ste);
extern int psctrl_box_stbox_16mhz(int *on);

/* ------------------------------------------------------------------ */
/* state                                                              */
/* ------------------------------------------------------------------ */
static uint8_t *g_ram;                 /* sandbox ST-RAM (malloc'd)     */
static uint8_t *g_disk_cur;            /* drive A image buffer we own   */
static char     g_disk_path_cur[512];  /* ...and the file it came from  */
static stbox_cfg_t g_cfg;
static volatile int g_run;             /* render thread keepalive       */
static pthread_t g_thread;
static int g_started;

/* geometry from the GEM front-end (display pixels), plus focus */
static volatile int g_rx, g_ry, g_rw = -1, g_rh = -1;
static volatile int g_cx, g_cy, g_cw = -1, g_ch = -1;
static volatile int g_focus;
static volatile int g_route = 1;        /* kbd_usb.c ESC toggle, for logs */
static unsigned g_exc_shown;           /* guest exceptions printed (short form) */

/* DRM */
static int g_fd = -1;
static uint32_t g_crtc, g_plane;
static int g_mode_w, g_mode_h;
static uint32_t g_fourcc;

#define NBUF 2
struct sbuf {
    uint32_t handle, fb, pitch;
    uint8_t *map;
    size_t   size;
};
static struct sbuf g_buf[NBUF];
static int g_cur;

/* SCREEN CAPTURE (screendump + recorder, et4000.c).
 *
 * The box is on its own overlay plane, composited above the Atari
 * framebuffer at scanout, so a dump of the framebuffer has a black hole
 * where the box is. The render thread records what it last put on the
 * plane - which buffer, the source rect in it and the destination rect in
 * display pixels, plus the presenter geometry it mapped through - and
 * stbox_capture_blend() draws exactly that into a COPY of the framebuffer.
 *
 * g_cap_lock covers convert -> commit -> flip on the render thread, so a
 * capture can never read a buffer that is being rewritten. Both threads are
 * on cores 0/1; nothing here touches core 3. */
static pthread_mutex_t g_cap_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_cap_valid;       /* plane is showing g_cap_buf       */
static int g_cap_buf;
static uint32_t g_cap_sx, g_cap_sy, g_cap_sw, g_cap_sh;   /* in the buffer */
static int g_cap_dx, g_cap_dy, g_cap_dw, g_cap_dh;        /* display px    */
static int g_cap_ddx, g_cap_ddy, g_cap_ddw, g_cap_ddh;    /* presenter dst */

/* atomic props */
static int g_atomic;
static uint32_t pr_fb, pr_crtc, pr_cx, pr_cy, pr_cw, pr_ch,
                pr_sx, pr_sy, pr_sw, pr_sh;

#define SRC_W 640                      /* buffer is always 640x400      */
#define SRC_H 400

/* ------------------------------------------------------------------ */
/* plane + buffers                                                    */
/* ------------------------------------------------------------------ */
/* Property lookup with current value and range - needed for zpos, which on
 * vc4 is a RANGE property with real limits (see vidplane.c). */
static uint32_t prop_find(uint32_t plane, const char *name, uint64_t *cur,
                          int *mutable_, uint64_t *lo, uint64_t *hi)
{
    drmModeObjectProperties *pr =
        drmModeObjectGetProperties(g_fd, plane, DRM_MODE_OBJECT_PLANE);
    uint32_t id = 0;
    if (!pr) return 0;
    for (uint32_t i = 0; i < pr->count_props && !id; i++) {
        drmModePropertyRes *p = drmModeGetProperty(g_fd, pr->props[i]);
        if (p) {
            if (!strcmp(p->name, name)) {
                id = p->prop_id;
                if (cur) *cur = pr->prop_values[i];
                if (mutable_) *mutable_ = !(p->flags & DRM_MODE_PROP_IMMUTABLE);
                if ((p->flags & DRM_MODE_PROP_RANGE) && p->count_values >= 2) {
                    if (lo) *lo = p->values[0];
                    if (hi) *hi = p->values[1];
                }
            }
            drmModeFreeProperty(p);
        }
    }
    drmModeFreeObjectProperties(pr);
    return id;
}

static uint32_t plane_prop(uint32_t plane, const char *name)
{
    return prop_find(plane, name, NULL, NULL, NULL, NULL);
}

static long plane_zpos_of(uint32_t plane)
{
    uint64_t cur = 0;
    return prop_find(plane, "zpos", &cur, NULL, NULL, NULL) ? (long)cur : -1;
}

/* Sit ABOVE the guest plane - vidplane.c's hard-won lesson, quoted: the
 * guest plane is an opaque full-screen XRGB8888 surface, so a picture
 * underneath it is simply invisible. Raise ours to the top of its range;
 * if that still leaves us at or below the guest plane, push the GUEST
 * plane down (we are the DRM master, both planes are ours). */
static void raise_above_guest(uint32_t guest_plane)
{
    uint64_t cur = 0, lo = 0, hi = 0;
    int mut = 0;
    uint32_t zp = prop_find(g_plane, "zpos", &cur, &mut, &lo, &hi);
    if (zp && mut && hi > cur)
        drmModeObjectSetProperty(g_fd, g_plane, DRM_MODE_OBJECT_PLANE, zp, hi);

    long mine = plane_zpos_of(g_plane);
    long theirs = plane_zpos_of(guest_plane);
    if (mine >= 0 && theirs >= 0 && mine <= theirs) {
        uint64_t gcur = 0, glo = 0, ghi = 0;
        int gmut = 0;
        uint32_t gzp = prop_find(guest_plane, "zpos", &gcur, &gmut, &glo, &ghi);
        if (gzp && gmut && glo < (uint64_t)mine)
            drmModeObjectSetProperty(g_fd, guest_plane, DRM_MODE_OBJECT_PLANE,
                                     gzp, glo);
        theirs = plane_zpos_of(guest_plane);
    }
    STBOX_DBG("[STBOX] zpos: box plane %u = %ld, guest plane %u = %ld\n",
            g_plane, mine, guest_plane, theirs);
    if (mine >= 0 && theirs >= 0 && mine <= theirs)
        fprintf(stderr, "[STBOX] WARNING: still at or below the guest plane - "
                        "the picture will be invisible\n");
}

static int plane_type_of(uint32_t plane)
{
    drmModeObjectProperties *pr =
        drmModeObjectGetProperties(g_fd, plane, DRM_MODE_OBJECT_PLANE);
    int type = -1;
    if (!pr) return -1;
    for (uint32_t i = 0; i < pr->count_props && type < 0; i++) {
        drmModePropertyRes *p = drmModeGetProperty(g_fd, pr->props[i]);
        if (p) {
            if (!strcmp(p->name, "type")) type = (int)pr->prop_values[i];
            drmModeFreeProperty(p);
        }
    }
    drmModeFreeObjectProperties(pr);
    return type;
}

static int pick_plane(void)
{
    int fd = drmpres_fd();
    if (fd < 0) {
        fprintf(stderr, "[STBOX] DRM display not up - sandbox video needs "
                        "the DRM scanout path\n");
        return -1;
    }
    g_fd = fd;
    g_crtc = drmpres_crtc_id();
    g_mode_w = drmpres_mode_w();
    g_mode_h = drmpres_mode_h();
    int crtc_index = drmpres_crtc_index();
    uint32_t guest_plane = drmpres_plane_id();

    /* forced plane: env overrides cfg overrides auto-pick */
    const char *force = getenv("PISTORM_STBOX_PLANE");
    int box_plane = 0;
    if (!psctrl_box_stbox_plane(&box_plane))
        box_plane = emulator_config_stbox_plane();
    uint32_t want = force && *force ? (uint32_t)strtoul(force, NULL, 0)
                                    : (uint32_t)box_plane;

    drmModePlaneRes *pr = drmModeGetPlaneResources(g_fd);
    if (!pr) return -1;
    uint32_t chosen = 0, chosen_fmt = 0;
    for (uint32_t i = 0; i < pr->count_planes && !chosen; i++) {
        drmModePlane *pl = drmModeGetPlane(g_fd, pr->planes[i]);
        if (!pl) continue;
        int usable = (pl->possible_crtcs & (1u << crtc_index)) &&
                     pl->plane_id != guest_plane &&
                     plane_type_of(pl->plane_id) == DRM_PLANE_TYPE_OVERLAY &&
                     pl->fb_id == 0;              /* not in use (vidplay) */
        uint32_t fmt = 0;
        for (uint32_t f = 0; f < pl->count_formats && !fmt; f++)
            if (pl->formats[f] == DRM_FORMAT_XRGB8888 ||
                pl->formats[f] == DRM_FORMAT_ARGB8888)
                fmt = pl->formats[f];
        if (usable && fmt && (!want || pl->plane_id == want)) {
            chosen = pl->plane_id;
            chosen_fmt = fmt;
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(pr);
    if (!chosen) {
        fprintf(stderr, "[STBOX] no free RGB-capable overlay plane on CRTC %u"
                        " - is a video playing? (PISTORM_STBOX_PLANE forces)\n",
                g_crtc);
        return -1;
    }
    g_plane = chosen;
    g_fourcc = chosen_fmt;
    raise_above_guest(guest_plane);

    if (drmSetClientCap(g_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0) {
        pr_fb = plane_prop(g_plane, "FB_ID");
        pr_crtc = plane_prop(g_plane, "CRTC_ID");
        pr_cx = plane_prop(g_plane, "CRTC_X");
        pr_cy = plane_prop(g_plane, "CRTC_Y");
        pr_cw = plane_prop(g_plane, "CRTC_W");
        pr_ch = plane_prop(g_plane, "CRTC_H");
        pr_sx = plane_prop(g_plane, "SRC_X");
        pr_sy = plane_prop(g_plane, "SRC_Y");
        pr_sw = plane_prop(g_plane, "SRC_W");
        pr_sh = plane_prop(g_plane, "SRC_H");
        g_atomic = pr_fb && pr_crtc && pr_cx && pr_cy && pr_cw && pr_ch &&
                   pr_sx && pr_sy && pr_sw && pr_sh;
    }
    STBOX_DBG("[STBOX] plane %u (%s), present: %s\n", g_plane,
            g_fourcc == DRM_FORMAT_XRGB8888 ? "XRGB8888" : "ARGB8888",
            g_atomic ? "non-blocking atomic" : "blocking SetPlane");
    return 0;
}

static int buf_alloc(struct sbuf *b)
{
    struct drm_mode_create_dumb creq;
    struct drm_mode_map_dumb mreq;
    uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};

    memset(&creq, 0, sizeof creq);
    creq.width = SRC_W; creq.height = SRC_H; creq.bpp = 32;
    if (drmIoctl(g_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return -1;
    b->handle = creq.handle; b->pitch = creq.pitch; b->size = creq.size;

    handles[0] = creq.handle; pitches[0] = creq.pitch;
    if (drmModeAddFB2(g_fd, SRC_W, SRC_H, g_fourcc, handles, pitches,
                      offsets, &b->fb, 0) < 0) return -1;
    memset(&mreq, 0, sizeof mreq);
    mreq.handle = creq.handle;
    if (drmIoctl(g_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return -1;
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  g_fd, mreq.offset);
    if (b->map == MAP_FAILED) { b->map = NULL; return -1; }
    memset(b->map, 0, b->size);
    return 0;
}

static void buf_free(struct sbuf *b)
{
    if (b->map) munmap(b->map, b->size);
    if (b->fb) drmModeRmFB(g_fd, b->fb);
    if (b->handle) {
        struct drm_mode_destroy_dumb dreq = { .handle = b->handle };
        drmIoctl(g_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    memset(b, 0, sizeof *b);
}

static int commit(uint32_t fb, uint32_t sx, uint32_t sy, uint32_t sw,
                  uint32_t sh, int dx, int dy, int dw, int dh)
{
    if (!g_atomic)
        return drmModeSetPlane(g_fd, g_plane, g_crtc, fb, 0, dx, dy,
                               (uint32_t)dw, (uint32_t)dh,
                               sx << 16, sy << 16, sw << 16, sh << 16) < 0
               ? -1 : 0;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req) return -1;
    drmModeAtomicAddProperty(req, g_plane, pr_fb, fb);
    drmModeAtomicAddProperty(req, g_plane, pr_crtc, fb ? g_crtc : 0);
    drmModeAtomicAddProperty(req, g_plane, pr_cx, dx);
    drmModeAtomicAddProperty(req, g_plane, pr_cy, dy);
    drmModeAtomicAddProperty(req, g_plane, pr_cw, dw);
    drmModeAtomicAddProperty(req, g_plane, pr_ch, dh);
    drmModeAtomicAddProperty(req, g_plane, pr_sx, sx << 16);
    drmModeAtomicAddProperty(req, g_plane, pr_sy, sy << 16);
    drmModeAtomicAddProperty(req, g_plane, pr_sw, sw << 16);
    drmModeAtomicAddProperty(req, g_plane, pr_sh, sh << 16);
    int r = drmModeAtomicCommit(g_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL);
    drmModeAtomicFree(req);
    if (r == -EBUSY || (r < 0 && errno == EBUSY)) r = 0;  /* in flight */
    return r < 0 ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* frame conversion: ST planar -> XRGB8888                            */
/* ------------------------------------------------------------------ */
static const uint8_t lvl[8] = { 0, 36, 73, 109, 146, 182, 219, 255 };

/* Frame conversion, frame tier: one palette/resolution/base for the whole
 * frame (mid-frame changes smear rather than raster). The plain-ST path is
 * the original, untouched, so an ST box is bit-identical to before STE
 * existed; STE adds 4-bit palette, linewidth and hscroll. Line addresses
 * wrap within the (power-of-two) RAM size, so a base near the top of RAM
 * or a transiently wrong one can never read outside the buffer (field
 * report: SIGSEGV loading Xenon 2). */
/* The scanline capture (stbox.h, SCANLINE CAPTURE), drawn by
 * stbox_render.c: one consistent frame, every line as the box's GLUE
 * decided it, palette writes at their pixel. Returns 0 when there is no
 * capture to use yet and the live path below runs instead. */
static int convert_cap(uint8_t *dst, uint32_t pitch, int *out_w, int *out_h)
{
    uint32_t idx = stbox_shared.cap_idx;
    if (idx >= STBOX_CAP_BUFS)
        return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    static int view = -1;
    if (view < 0) {
        const char *e = getenv("PISTORM_STBOX_VIEW");
        view = (e && !strcmp(e, "monitor")) ? 1 : 0;
        if (view) stbox_render_set_view(24, 384);
    }
    int w = 0, h = 0;
    if (!stbox_render_cap(&stbox_cap[idx], stbox_shared.ste, (uint32_t *)dst,
                          pitch / 4u, &w, &h))
        return 0;
    if (w > SRC_W) w = SRC_W;                  /* buffer is 640 x 400   */
    if (h > SRC_H) h = SRC_H;
    *out_w = w;
    *out_h = h;
    return 1;
}

static void convert(uint8_t *dst, uint32_t pitch, int *out_w, int *out_h)
{
    if (convert_cap(dst, pitch, out_w, out_h))
        return;

    /* Low/med visible height: 200, or more when the guest opened the
     * bottom border this frame. Clamped so the linear read below cannot
     * leave the buffer whatever height was published. */
    int vh = (int)stbox_shared.vis_lines;
    if (vh < 200) vh = 200;
    if (vh > 248) vh = 248;

    if (!stbox_shared.ste) {
        uint32_t need = (uint32_t)vh * 160u;   /* low-res bytes for vh lines */
        uint32_t vb = stbox_shared.video_base & (stbox_shared.ram_size - 1);
        if (stbox_shared.ram_size >= need &&
            vb > stbox_shared.ram_size - need)
            vb = stbox_shared.ram_size - need;
        const uint8_t *src = stbox_shared.ram + vb;
        int res = stbox_shared.shift_res;
        uint32_t pal[16];
        for (int i = 0; i < 16; i++) {
            uint16_t p = stbox_shared.palette[i];
            pal[i] = 0xFF000000u | ((uint32_t)lvl[(p >> 8) & 7] << 16) |
                     ((uint32_t)lvl[(p >> 4) & 7] << 8) | lvl[p & 7];
        }
        if (res == 0) {
            for (int y = 0; y < vh; y++) {
                uint32_t *d = (uint32_t *)(dst + y * pitch);
                const uint8_t *s = src + y * 160;
                for (int g = 0; g < 20; g++, s += 8) {
                    uint16_t p0 = (s[0] << 8) | s[1], p1 = (s[2] << 8) | s[3];
                    uint16_t p2 = (s[4] << 8) | s[5], p3 = (s[6] << 8) | s[7];
                    for (int b = 15; b >= 0; b--)
                        *d++ = pal[((p0 >> b) & 1) | (((p1 >> b) & 1) << 1) |
                                   (((p2 >> b) & 1) << 2) | (((p3 >> b) & 1) << 3)];
                }
            }
            *out_w = 320; *out_h = vh;
        } else if (res == 1) {
            for (int y = 0; y < 200; y++) {
                uint32_t *d = (uint32_t *)(dst + y * pitch);
                const uint8_t *s = src + y * 160;
                for (int g = 0; g < 40; g++, s += 4) {
                    uint16_t p0 = (s[0] << 8) | s[1], p1 = (s[2] << 8) | s[3];
                    for (int b = 15; b >= 0; b--)
                        *d++ = pal[((p0 >> b) & 1) | (((p1 >> b) & 1) << 1)];
                }
            }
            *out_w = 640; *out_h = 200;
        } else {
            uint32_t fg = 0xFF000000u, bg = 0xFFFFFFFFu;
            if (!(stbox_shared.palette[0] & 1)) { fg = bg; bg = 0xFF000000u; }
            for (int y = 0; y < 400; y++) {
                uint32_t *d = (uint32_t *)(dst + y * pitch);
                const uint8_t *s = src + y * 80;
                for (int g = 0; g < 40; g++, s += 2) {
                    uint16_t p0 = (s[0] << 8) | s[1];
                    for (int b = 15; b >= 0; b--)
                        *d++ = ((p0 >> b) & 1) ? fg : bg;
                }
            }
            *out_w = 640; *out_h = 400;
        }
        return;
    }

    /* STE path */
    const uint8_t *ram = stbox_shared.ram;
    const uint32_t rmask = stbox_shared.ram_size - 1;
    const int res = stbox_shared.shift_res;
    const int hs  = stbox_shared.hscroll & 15;
    const int lw  = stbox_shared.linewidth * 2;
    uint32_t vb = stbox_shared.video_base & rmask;
    uint32_t pal[16];
    for (int i = 0; i < 16; i++) {
        uint16_t p = stbox_shared.palette[i];
        #define STE_LVL(n) ((uint8_t)(((((n) & 7) << 1) | (((n) >> 3) & 1)) * 17))
        pal[i] = 0xFF000000u | ((uint32_t)STE_LVL(p >> 8) << 16) |
                 ((uint32_t)STE_LVL(p >> 4) << 8) | STE_LVL(p);
        #undef STE_LVL
    }
    #define RD(o) ram[((o)) & rmask]
    if (res == 0) {
        const int groups = 20 + (hs ? 1 : 0);
        const uint32_t stride = (uint32_t)groups * 8 + (uint32_t)lw;
        uint8_t px[336];
        for (int y = 0; y < vh; y++) {
            uint32_t la = vb + (uint32_t)y * stride;
            uint8_t *o = px;
            for (int g = 0; g < groups; g++, la += 8) {
                uint16_t p0 = (RD(la)     << 8) | RD(la + 1);
                uint16_t p1 = (RD(la + 2) << 8) | RD(la + 3);
                uint16_t p2 = (RD(la + 4) << 8) | RD(la + 5);
                uint16_t p3 = (RD(la + 6) << 8) | RD(la + 7);
                for (int b = 15; b >= 0; b--)
                    *o++ = (uint8_t)(((p0 >> b) & 1) | (((p1 >> b) & 1) << 1) |
                                     (((p2 >> b) & 1) << 2) | (((p3 >> b) & 1) << 3));
            }
            uint32_t *d = (uint32_t *)(dst + y * pitch);
            const uint8_t *s = px + hs;
            for (int x = 0; x < 320; x++) *d++ = pal[s[x]];
        }
        *out_w = 320; *out_h = vh;
    } else if (res == 1) {
        const int groups = 40 + (hs ? 1 : 0);
        const uint32_t stride = (uint32_t)groups * 4 + (uint32_t)lw;
        uint8_t px[656];
        for (int y = 0; y < 200; y++) {
            uint32_t la = vb + (uint32_t)y * stride;
            uint8_t *o = px;
            for (int g = 0; g < groups; g++, la += 4) {
                uint16_t p0 = (RD(la)     << 8) | RD(la + 1);
                uint16_t p1 = (RD(la + 2) << 8) | RD(la + 3);
                for (int b = 15; b >= 0; b--)
                    *o++ = (uint8_t)(((p0 >> b) & 1) | (((p1 >> b) & 1) << 1));
            }
            uint32_t *d = (uint32_t *)(dst + y * pitch);
            const uint8_t *s = px + hs;
            for (int x = 0; x < 640; x++) *d++ = pal[s[x]];
        }
        *out_w = 640; *out_h = 200;
    } else {
        uint32_t fg = 0xFF000000u, bg = 0xFFFFFFFFu;
        if (!(stbox_shared.palette[0] & 1)) { fg = bg; bg = 0xFF000000u; }
        const int groups = 40 + (hs ? 1 : 0);
        const uint32_t stride = (uint32_t)groups * 2 + (uint32_t)lw;
        uint8_t px[656];
        for (int y = 0; y < 400; y++) {
            uint32_t la = vb + (uint32_t)y * stride;
            uint8_t *o = px;
            for (int g = 0; g < groups; g++, la += 2) {
                uint16_t p0 = (RD(la) << 8) | RD(la + 1);
                for (int b = 15; b >= 0; b--) *o++ = (uint8_t)((p0 >> b) & 1);
            }
            uint32_t *d = (uint32_t *)(dst + y * pitch);
            const uint8_t *s = px + hs;
            for (int x = 0; x < 640; x++) *d++ = s[x] ? fg : bg;
        }
        *out_w = 640; *out_h = 400;
    }
    #undef RD
}

/* ------------------------------------------------------------------ */
/* render thread                                                      */
/* ------------------------------------------------------------------ */
static void default_rect(int sw, int sh, int *dx, int *dy, int *dw, int *dh)
{
    /* largest integer scale that fits the display (square pixels for low
     * res means x2 vertical for med, x2 horizontal for high handled by
     * the natural aspect of each mode's pixel grid: just scale the source
     * to 4:3-ish by treating low as 320x200 doubled). */
    int scale = 1;
    while ((sw * (scale + 1)) <= g_mode_w && (sh * (scale + 1)) <= g_mode_h)
        scale++;
    *dw = sw * scale; *dh = sh * scale;
    *dx = (g_mode_w - *dw) / 2; *dy = (g_mode_h - *dh) / 2;
}

static void *render_main(void *arg)
{
    (void)arg;

    uint32_t last_frame = (uint32_t)-1;
    /* health line every 5 s while running: pace, plus the input state -
     * focus/routing and what actually reached the sandbox IKBD - so a
     * "mouse does nothing" report can be read off the log. Developer
     * output: only with PISTORM_STBOX_DBG=1. */
    time_t health_at = time(NULL) + 5;
    uint32_t last_frame_h = stbox_shared.frame;
    while (g_run) {
        if (stbox_log_verbose() && time(NULL) >= health_at) {
            health_at += 5;
            uint32_t in[6];
            stbox_input_stats(in);
            uint32_t sc[5];
            stbox_core_sched_stats(sc);
            fprintf(stderr, "[STBOX] health: %u frames/5s, %u cps "
                    "(expect ~250, ~%u) focus=%d route=%d "
                    "in: key=%u mouse=%u joy=%u raw=%u drop=%u acia_rx=%u\n"
                    "[STBOX]   sched: calls/s=%u slices/s=%u stop:cap=%u debt=%u "
                    "burst~%u ns\n",
                    stbox_shared.frame - last_frame_h, stbox_core_cps(),
                    g_cfg.cpu_16mhz ? 16042496u : 8021248u, /* CPU clocks/s */
                    g_focus, g_route,
                    in[0], in[1], in[2], in[3], in[4], in[5],
                    sc[0], sc[1], sc[2], sc[3], sc[4]);
            {
                extern void stbox_core_irq_state(uint32_t out[5]);
                uint32_t is[5];
                stbox_core_irq_state(is);
                fprintf(stderr, "[STBOX]   irq: sr=%04X pc=%06X "
                        "IERB=%02X IMRB=%02X IPRB=%02X ISRB=%02X VR=%02X "
                        "acia sr=%02X cr=%02X gpip=%02X fifo=%u\n",
                        is[0] & 0xFFFFu, is[1] & 0xFFFFFFu,
                        is[2] >> 24, (is[2] >> 16) & 0xFF, (is[2] >> 8) & 0xFF,
                        is[2] & 0xFF, is[3] >> 24, (is[3] >> 16) & 0xFF,
                        (is[3] >> 8) & 0xFF, is[3] & 0xFF, is[4]);
            }
            {
                static unsigned last_tr;
                unsigned tr = stbox_trace_count;
                if (tr != last_tr) {
                    fprintf(stderr, "[STBOX]   trace: %u exceptions (+%u/5s); first at ppc=%06X "
                            "-> handler %06X (pc=%06X sr=%04X a0=%08X sp=%08X)\n", tr, tr - last_tr,
                            stbox_trace_first_ppc, stbox_trace_vec, stbox_trace_first_pc,
                            stbox_trace_first_sr, stbox_trace_first_a0, stbox_trace_first_sp);
                    if (last_tr == 0) {
                        fprintf(stderr, "[STBOX]   trace frame+stack: %08X %08X %08X %08X %08X %08X\n",
                                stbox_trace_first_stack[0], stbox_trace_first_stack[1],
                                stbox_trace_first_stack[2], stbox_trace_first_stack[3],
                                stbox_trace_first_stack[4], stbox_trace_first_stack[5]);
                        uint32_t p = stbox_trace_first_ppc >= 16 ? stbox_trace_first_ppc - 16 : 0;
                        fprintf(stderr, "[STBOX]   around the traced instruction:\n");
                        for (int k = 0; k < 10; k++) {
                            char buf[96]; buf[0] = 0;
                            int len = m68k_disassemble(buf, p, M68K_CPU_TYPE_68000);
                            fprintf(stderr, "[STBOX]   %s%06X  %s\n",
                                    p == stbox_trace_first_ppc ? ">" : " ", p, buf);
                            p += (len > 0) ? (uint32_t)len : 2u;
                        }
                        p = stbox_trace_vec;
                        fprintf(stderr, "[STBOX]   trace handler:\n");
                        for (int k = 0; k < 24 && p; k++) {
                            char buf[96]; buf[0] = 0;
                            int len = m68k_disassemble(buf, p, M68K_CPU_TYPE_68000);
                            fprintf(stderr, "[STBOX]    %06X  %s\n", p, buf);
                            p += (len > 0) ? (uint32_t)len : 2u;
                        }
                    }
                    last_tr = tr;
                }
            }
            static int dbg = -1;
            if (dbg < 0) { const char *e = getenv("PISTORM_STBOX_DBG"); dbg = (e && *e == '1'); }
            if (dbg) {
                uint32_t pc = stbox_dbg_pc;
                char dis[80]; dis[0] = 0;
                m68k_disassemble(dis, pc, M68K_CPU_TYPE_68000);
                fprintf(stderr, "[STBOX]   pc=%06X [%s] pc-window=%06X..%06X "
                        "lastHWread=%06X @pc %06X\n",
                        pc, dis, stbox_dbg_pc_lo, stbox_dbg_pc_hi,
                        stbox_dbg_last_hwr, stbox_dbg_last_hwr_pc);
                stbox_dbg_pc_lo = 0xFFFFFFFFu; stbox_dbg_pc_hi = 0;
            }
            last_frame_h = stbox_shared.frame;
        }
        {
            static unsigned seen;
            unsigned n = stbox_exc_count;
            if (n != seen) {
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                unsigned from = (n - seen > STBOX_EXC_RING) ? n - STBOX_EXC_RING : seen;
                for (unsigned i = from; i != n; i++) {
                    stbox_exc_info_t e = stbox_exc_ring[i & (STBOX_EXC_RING - 1)];
                    const char *what =
                        e.vector == 2 ? "bus error" : e.vector == 3 ? "address error" :
                        e.vector == 4 ? "illegal instruction" : "privilege violation";
                    if (!stbox_log_verbose()) {
                        /* A user wants to know a program crashed and where;
                         * a few lines, then quiet - some games fault
                         * deliberately and would flood the console. */
                        if (g_exc_shown < 3)
                            fprintf(stderr, "[STBOX] guest %s at pc=%06X\n",
                                    what, e.ppc);
                        else if (g_exc_shown == 3)
                            fprintf(stderr, "[STBOX] more guest exceptions - "
                                    "not shown (PISTORM_STBOX_DBG=1 for all, "
                                    "with registers and code)\n");
                        g_exc_shown++;
                        continue;
                    }
                    char d1[80]; d1[0] = 0;
                    m68k_disassemble(d1, e.ppc, M68K_CPU_TYPE_68000);
                    fprintf(stderr, "[STBOX] EXCEPTION #%u vec %u (%s) at guest cycle %llu:"
                            " ppc=%06X [%s] sr=%04X sp=%08X d0=%08X a0=%08X a1=%08X a6=%08X\n",
                            i + 1, e.vector,
                            e.vector == 2 ? "bus error" : e.vector == 3 ? "ADDRESS ERROR" :
                            e.vector == 4 ? "illegal" : "privilege",
                            (unsigned long long)e.cycles,
                            e.ppc, d1, e.sr, e.sp, e.d0, e.a0, e.a1, e.a6);
                    fprintf(stderr, "[STBOX]   stack: %08X %08X %08X %08X %08X %08X %08X %08X\n",
                            e.stack[0], e.stack[1], e.stack[2], e.stack[3],
                            e.stack[4], e.stack[5], e.stack[6], e.stack[7]);
                    if (e.vector == 3 || e.vector == 4) {
                        /* the road to the fault: disassemble from a little
                         * before ppc (may start mid-instruction; resyncs) */
                        uint32_t p = e.ppc >= 32 ? e.ppc - 32 : 0;
                        fprintf(stderr, "[STBOX]   code before the fault:\n");
                        for (int k = 0; k < 14 && p <= e.ppc + 8; k++) {
                            char buf[96]; buf[0] = 0;
                            int len = m68k_disassemble(buf, p, M68K_CPU_TYPE_68000);
                            fprintf(stderr, "[STBOX]   %s%06X  %s\n",
                                    p == e.ppc ? ">" : " ", p, buf);
                            p += (len > 0) ? (uint32_t)len : 2u;
                        }
                    }
                }
                seen = n;
            }
        }
        if (stbox_core_take_reboot_report()) {
            /* the guest jumped to the TOS reset entry: the road there */
            const stbox_reboot_info_t *r = &stbox_reboot_info;
            fprintf(stderr, "[STBOX] GUEST REBOOT at guest cycle %llu: the box's "
                    "CPU went to the TOS reset entry (not after a cold reset)\n",
                    (unsigned long long)r->cycles);
            fprintf(stderr, "[STBOX]   d0-7 %08x %08x %08x %08x %08x %08x %08x %08x\n",
                    r->d[0], r->d[1], r->d[2], r->d[3], r->d[4], r->d[5], r->d[6], r->d[7]);
            fprintf(stderr, "[STBOX]   a0-7 %08x %08x %08x %08x %08x %08x %08x %08x  "
                    "sr %04x usp %08x ssp %08x\n",
                    r->a[0], r->a[1], r->a[2], r->a[3], r->a[4], r->a[5], r->a[6], r->a[7],
                    r->sr, r->usp, r->ssp);
            fprintf(stderr, "[STBOX]   DMA sound: ctrl %02x mode %02x frame %06x-%06x "
                    "in flight %06x-%06x\n", r->dma_ctrl, r->dma_mode,
                    r->dma_start, r->dma_end, r->dma_cur, r->dma_cur_end);
            fprintf(stderr, "[STBOX]   MFP: iera %02x ierb %02x ipra %02x iprb %02x "
                    "isra %02x isrb %02x imra %02x imrb %02x vr %02x | timer A "
                    "cr %02x dr %02x cnt %02x | gpip %02x aer %02x\n",
                    r->iera, r->ierb, r->ipra, r->iprb, r->isra, r->isrb,
                    r->imra, r->imrb, r->vr, r->tacr, r->tadr, r->tamain,
                    r->gpip, r->aer);
            fprintf(stderr, "[STBOX]   last %d PCs (oldest first):", STBOX_RB_PCS);
            for (int i = 0; i < STBOX_RB_PCS; i++)
                fprintf(stderr, "%s%06x", (i % 16) ? " " : "\n[STBOX]     ", r->pcs[i]);
            fprintf(stderr, "\n[STBOX]   code at the last distinct PCs (newest first):\n");
            for (int i = 0; i < r->ncode; i++) {
                fprintf(stderr, "[STBOX]     %06x:", r->code_pc[i]);
                for (int b = 0; b < 10; b += 2)
                    fprintf(stderr, " %02x%02x", r->code[i][b], r->code[i][b + 1]);
                fprintf(stderr, "\n");
            }
        }
        if (stbox_core_take_halt_report()) {
            fprintf(stderr, "[STBOX] DOUBLE BUS FAULT - box halted. "
                    "first fault @ %06x, second @ %06x, pc=%06x ppc=%06x "
                    "sr=%04x sp=%08x\n",
                    stbox_halt_info.fault1, stbox_halt_info.fault2,
                    stbox_halt_info.pc, stbox_halt_info.ppc,
                    stbox_halt_info.sr, stbox_halt_info.sp);
            unsigned idx = stbox_pc_ring_idx;
            int full = stbox_log_verbose();
            if (full) {
            fprintf(stderr, "[STBOX] last PCs (oldest first):");
            for (unsigned i = 0; i < STBOX_PC_RING; i++)
                fprintf(stderr, "%s%06x", (i % 8) ? " " : "\n[STBOX]   ",
                        stbox_pc_ring[(idx + i) & (STBOX_PC_RING - 1)]);
            fprintf(stderr, "\n");
            }

            /* The box is halted, its RAM is stable, and we link the
             * disassembler: print every 256-byte code page the ring
             * visited, so the report shows what the code DID, not just
             * where it went. */
            /* TOS's crash vault: when the BOMBS handler ran, the REAL
             * exception (number, registers, frame with the true PC) was
             * archived at $380 (proc_lives = $12345678). The PC ring can
             * be all TOS drawing bombs; this is the actual crash. */
            uint8_t *ram = stbox_shared.ram;
            uint32_t crash_pc = 0;
            uint32_t lives = ((uint32_t)ram[0x380] << 24) | (ram[0x381] << 16) |
                             (ram[0x382] << 8) | ram[0x383];
            if (lives == 0x12345678) {
                /* TOS 1.x high-byte-vector trick: the exception vectors
                 * carry the VECTOR NUMBER in the top byte of the handler
                 * address; the 68000 ignores it on the bus and the bomb
                 * handler pops it back out of the return address at $3C4.
                 * So the exception number is that longword's TOP BYTE. */
                uint32_t penum = ram[0x3C4];
                /* proc_stk at $3CC: group-0 frames (bus=2/addr=3) are
                 * [func.w][addr.l][ir.w][sr.w][pc.l] -> pc at +10;
                 * others [sr.w][pc.l] -> pc at +2 */
                uint32_t off = (penum == 2 || penum == 3) ? 0x3CC + 10
                                                          : 0x3CC + 2;
                crash_pc = ((uint32_t)ram[off] << 24) | (ram[off+1] << 16) |
                           (ram[off+2] << 8) | ram[off+3];
                uint32_t fault_addr = ((uint32_t)ram[0x3CE] << 24) |
                                      (ram[0x3CF] << 16) |
                                      (ram[0x3D0] << 8) | ram[0x3D1];
                fprintf(stderr, "[STBOX] TOS crash vault: ORIGINAL exception "
                        "#%u (%s) at pc=%06x%s%06x - the bombs and the "
                        "double fault are aftermath\n",
                        penum,
                        penum == 2 ? "bus error" :
                        penum == 3 ? "address error" :
                        penum == 4 ? "illegal instruction" :
                        penum == 5 ? "divide by zero" : "other",
                        crash_pc & 0xFFFFFF,
                        (penum == 2 || penum == 3) ? ", fault addr " : "",
                        (penum == 2 || penum == 3) ? (fault_addr & 0xFFFFFF) : 0);
            }

            if (!full)
                fprintf(stderr, "[STBOX] full crash report (PC trace, "
                        "disassembly): run with PISTORM_STBOX_DBG=1\n");
            uint32_t pages[5]; int npages = 0;
            if (crash_pc)
                pages[npages++] = (crash_pc & 0xFFFFFF) & ~0xFFu;
            for (unsigned i = 0; i < STBOX_PC_RING && npages < 5; i++) {
                uint32_t pg = (stbox_pc_ring[(idx + i) & (STBOX_PC_RING - 1)]
                              & 0xFFFFFF) & ~0xFFu;
                int seen = 0;
                for (int j = 0; j < npages; j++)
                    if (pages[j] == pg) seen = 1;
                if (!seen) pages[npages++] = pg;
            }
            for (int j = 0; full && j < npages; j++) {
                fprintf(stderr, "[STBOX] --- disassembly @ %06x ---\n",
                        pages[j]);
                uint32_t pc2 = pages[j];
                char buf[128];
                while (pc2 < pages[j] + 0x100) {
                    int n = m68k_disassemble(buf, pc2, M68K_CPU_TYPE_68000);
                    fprintf(stderr, "[STBOX]   %06x  %s\n", pc2, buf);
                    pc2 += (n > 0) ? (uint32_t)n : 2;
                }
            }
        }
        uint32_t fr = stbox_shared.frame;
        if (fr == last_frame) { usleep(2000); continue; }
        last_frame = fr;

        pthread_mutex_lock(&g_cap_lock);
        struct sbuf *b = &g_buf[g_cur];
        int sw, sh;
        int res_dbg = stbox_shared.shift_res;
        convert(b->map, b->pitch, &sw, &sh);

        /* The front-end reports rect/clip in GUEST DESKTOP pixels - all a
         * GEM app can know. The presenter integer-scales and centres the
         * guest image, so map through its geometry every frame (cheap, and
         * it tracks mode changes for free). */
        int gsw = (int)drmpres_src_w(), gsh = (int)drmpres_src_h();
        int ddx = drmpres_dst_x(), ddy = drmpres_dst_y();
        int ddw = drmpres_dst_w(), ddh = drmpres_dst_h();
        if (gsw <= 0 || gsh <= 0) { gsw = g_mode_w; gsh = g_mode_h;
                                    ddx = ddy = 0; ddw = g_mode_w; ddh = g_mode_h; }
        #define MAPX(v) (ddx + (int)((int64_t)(v) * ddw / gsw))
        #define MAPY(v) (ddy + (int)((int64_t)(v) * ddh / gsh))

        int dx, dy, dw, dh;
        if (g_rw > 0 && g_rh > 0) {
            dx = MAPX(g_rx); dy = MAPY(g_ry);
            dw = MAPX(g_rx + g_rw) - dx; dh = MAPY(g_ry + g_rh) - dy;
        }
        else default_rect(sw, sh, &dx, &dy, &dw, &dh);

        /* single clip rect from the front-end: crop dst, scale src */
        uint32_t sx = 0, sy = 0, vw = (uint32_t)sw, vh = (uint32_t)sh;
        if (g_cw >= 0 && g_ch >= 0) {
            int cx = MAPX(g_cx), cy = MAPY(g_cy);
            int cw = MAPX(g_cx + g_cw) - cx, ch = MAPY(g_cy + g_ch) - cy;
            int x0 = dx > cx ? dx : cx;
            int y0 = dy > cy ? dy : cy;
            int x1 = (dx + dw) < (cx + cw) ? (dx + dw) : (cx + cw);
            int y1 = (dy + dh) < (cy + ch) ? (dy + dh) : (cy + ch);
            if (x1 <= x0 || y1 <= y0) {        /* fully covered: hide  */
                commit(0, 0, 0, 0, 0, 0, 0, 0, 0);
                g_cap_valid = 0;
                pthread_mutex_unlock(&g_cap_lock);
                continue;
            }
            sx = (uint32_t)((int64_t)(x0 - dx) * sw / dw);
            sy = (uint32_t)((int64_t)(y0 - dy) * sh / dh);
            vw = (uint32_t)((int64_t)(x1 - x0) * sw / dw);
            vh = (uint32_t)((int64_t)(y1 - y0) * sh / dh);
            if (!vw) vw = 1;
            if (!vh) vh = 1;
            dx = x0; dy = y0; dw = x1 - x0; dh = y1 - y0;
        }
        int cr = commit(b->fb, sx, sy, vw, vh, dx, dy, dw, dh);
        static int commit_log = 3;     /* first three: say what happened */
        if (commit_log > 0 && stbox_log_verbose()) {
            commit_log--;
            fprintf(stderr, "[STBOX] commit fb=%u src=%u,%u %ux%u -> dst=%d,%d "
                    "%dx%d rc=%d errno=%d (frame %u, res %d, vidbase %06x)\n",
                    b->fb, sx, sy, vw, vh, dx, dy, dw, dh, cr,
                    cr < 0 ? errno : 0, fr, res_dbg, stbox_shared.video_base);
        }
        if (cr == 0) {
            g_cap_buf = g_cur;
            g_cap_sx = sx; g_cap_sy = sy; g_cap_sw = vw; g_cap_sh = vh;
            g_cap_dx = dx; g_cap_dy = dy; g_cap_dw = dw; g_cap_dh = dh;
            g_cap_ddx = ddx; g_cap_ddy = ddy; g_cap_ddw = ddw; g_cap_ddh = ddh;
            g_cap_valid = 1;
        } else
            g_cap_valid = 0;
        g_cur ^= 1;
        pthread_mutex_unlock(&g_cap_lock);
    }
    pthread_mutex_lock(&g_cap_lock);
    g_cap_valid = 0;
    pthread_mutex_unlock(&g_cap_lock);
    commit(0, 0, 0, 0, 0, 0, 0, 0, 0);         /* hide on exit */
    return NULL;
}

/* ------------------------------------------------------------------ */
/* screen capture                                                     */
/* ------------------------------------------------------------------ */
int stbox_capture_pending(void)
{
    return g_started && g_cap_valid;
}

int stbox_capture_blend(void *dstv, int dst_stride, int dst_w, int dst_h)
{
    return stbox_capture_blend_rect(dstv, dst_stride, dst_w, dst_h, NULL);
}

int stbox_capture_blend_rect(void *dstv, int dst_stride, int dst_w, int dst_h,
                             int rect[4])
{
    static uint32_t *xmap, *row;
    static int xmap_n, row_n;
    int rc = 0;

    if (!dstv || dst_stride <= 0 || dst_w <= 0 || dst_h <= 0)
        return 0;
    if (!stbox_capture_pending())
        return 0;

    pthread_mutex_lock(&g_cap_lock);
    if (!g_cap_valid || g_cap_ddw <= 0 || g_cap_ddh <= 0 ||
        !g_cap_sw || !g_cap_sh)
        goto out;
    {
        const struct sbuf *b = &g_buf[g_cap_buf];
        if (!b->map || !b->pitch)
            goto out;

        /* Display pixels -> framebuffer pixels: the inverse of the MAPX/MAPY
         * the render loop used, through the same presenter geometry. */
        int64_t fx0 = (int64_t)(g_cap_dx - g_cap_ddx) * dst_w / g_cap_ddw;
        int64_t fy0 = (int64_t)(g_cap_dy - g_cap_ddy) * dst_h / g_cap_ddh;
        int64_t fx1 = (int64_t)(g_cap_dx + g_cap_dw - g_cap_ddx) * dst_w / g_cap_ddw;
        int64_t fy1 = (int64_t)(g_cap_dy + g_cap_dh - g_cap_ddy) * dst_h / g_cap_ddh;
        int64_t fw = fx1 - fx0, fh = fy1 - fy0;
        if (fw < 1 || fh < 1)
            goto out;
        int x0 = fx0 < 0 ? 0 : (int)fx0;
        int y0 = fy0 < 0 ? 0 : (int)fy0;
        int x1 = fx1 > dst_w ? dst_w : (int)fx1;
        int y1 = fy1 > dst_h ? dst_h : (int)fy1;
        if (x1 <= x0 || y1 <= y0)
            goto out;

        /* Never read past the buffer, whatever the geometry says. */
        uint32_t sw = g_cap_sw, sh = g_cap_sh;
        if (g_cap_sx >= SRC_W || g_cap_sy >= SRC_H)
            goto out;
        if (g_cap_sx + sw > SRC_W) sw = SRC_W - g_cap_sx;
        if (g_cap_sy + sh > SRC_H) sh = SRC_H - g_cap_sy;

        int n = x1 - x0;
        if (xmap_n < n) {
            uint32_t *p = realloc(xmap, (size_t)n * sizeof *xmap);
            if (!p) goto out;
            xmap = p; xmap_n = n;
        }
        if (row_n < (int)sw) {
            uint32_t *p = realloc(row, (size_t)sw * sizeof *row);
            if (!p) goto out;
            row = p; row_n = (int)sw;
        }
        for (int x = x0; x < x1; x++)
            xmap[x - x0] = (uint32_t)((int64_t)(x - fx0) * sw / fw);

        /* The dumb buffer is write-combined, so CPU reads are slow: pull
         * each source row into cached memory once and scale from there.
         * Nearest neighbour - ST pixels are meant to look like squares. */
        int last_sy = -1;
        for (int y = y0; y < y1; y++) {
            int syy = (int)g_cap_sy + (int)((int64_t)(y - fy0) * sh / fh);
            if (syy != last_sy) {
                memcpy(row, b->map + (size_t)syy * b->pitch + (size_t)g_cap_sx * 4,
                       (size_t)sw * 4);
                last_sy = syy;
            }
            uint32_t *d = (uint32_t *)((uint8_t *)dstv + (size_t)y * dst_stride) + x0;
            for (int i = 0; i < n; i++)
                d[i] = row[xmap[i]] | 0xFF000000u;   /* XRGB -> opaque ARGB */
        }
        rc = 1;
        if (rect) {
            rect[0] = x0;     rect[1] = y0;
            rect[2] = x1 - 1; rect[3] = y1 - 1;
        }
    }
out:
    pthread_mutex_unlock(&g_cap_lock);
    return rc;
}

/* ------------------------------------------------------------------ */
/* disk images: stbox_diskimg.c loads .ST / .MSA                      */
/* ------------------------------------------------------------------ */
int stbox_disk_insert_path(const char *path)
{
    uint32_t size = 0;
    uint8_t *img = stbox_disk_load(path, &size);
    if (!img) return -1;
    uint8_t *old = stbox_core_disk_insert(img, size);
    free(old);
    g_disk_cur = img;
    snprintf(g_disk_path_cur, sizeof g_disk_path_cur, "%s", path);
    fprintf(stderr, "[STBOX] drive A: %s (%u KB)\n", path, size / 1024);
    return 0;
}

/* Ctrl+Alt+F1..F10 / Ctrl+Alt+Insert while the box has the keyboard
 * (kbd_usb.c): disk n of the set the disk in A: belongs to, 0 = the next
 * one ("(Disk 1 of 3)" -> "(Disk 2 of 3)", game1.st -> game2.st) - the
 * same set rules as the emulator's own drive (atari_fdd.c). */
int stbox_disk_key(int n)
{
    char want[512];
    if (!stbox_running())
        return -1;
    if (!g_disk_path_cur[0]) {
        fprintf(stderr, "[STBOX] drive A: no disk in it yet - nothing to change\n");
        return -1;
    }
    const int found = n ? fdd_nth_in_set(g_disk_path_cur, n, want, sizeof want)
                        : fdd_next_in_set(g_disk_path_cur, want, sizeof want);
    if (!found) {
        if (n) fprintf(stderr, "[STBOX] drive A: no disk %d in the set of %s\n", n, g_disk_path_cur);
        else   fprintf(stderr, "[STBOX] drive A: no next disk after %s\n", g_disk_path_cur);
        return -1;
    }
    if (!strcmp(want, g_disk_path_cur)) {
        fprintf(stderr, "[STBOX] drive A: disk %d is already in\n", n);
        return 0;
    }
    if (stbox_disk_insert_path(want) != 0) {
        fprintf(stderr, "[STBOX] drive A: could not load %s\n", want);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* HOSTFS in the box                                                  */
/* ------------------------------------------------------------------ */
/* The box gets the machine's own hostfs drives - the same letters as on
 * the desktop - when stbox_hostfs (or PSCTRL's Box hostfs drives) is ro
 * or rw. PSHOSTFS.PRG in the AUTO folder of the box's boot disk finds
 * the HOSTDOS NatFeat (stbox_nf.c) and mounts them, as on stboxmetal.
 * Off installs no hook: every NatFeat opcode is an illegal instruction,
 * as on a real ST. Must run before stbox_core_setup(), which hands the
 * hook to Musashi. */
static void box_hostfs_setup(void)
{
    static stbox_nf_drive_t d[26];
    int mode = 0, n = 0;
    const char *env = getenv("PISTORM_HOSTFS_DEBUG");
    const int dbg = pst_dbg_hostfs > 0 || (env && *env && *env != '0');

    if (!psctrl_box_stbox_hostfs(&mode))
        mode = emulator_config_stbox_hostfs();
    if (mode) {
        for (int i = 0; i < 26; i++) {
            const char *path = NULL;
            int ro = 0;
            if (!emulator_config_hostfs_drive(i, &path, &ro))
                continue;
            memset(&d[n], 0, sizeof d[n]);
            d[n].letter = (char)('A' + i);
            d[n].readonly = (mode == 1) ? 1 : ro;
            snprintf(d[n].path, sizeof d[n].path, "%s", path);
            fprintf(stderr, "[STBOX] hostfs %c: %s%s\n", d[n].letter, d[n].path,
                    d[n].readonly ? " (read-only)" : "");
            n++;
        }
        if (!n)
            fprintf(stderr, "[STBOX] stbox_hostfs is on but the machine has "
                            "no hostfs drives to share\n");
    }
    stbox_nf_async(1);               /* the box runs in ipl_task: no file
                                        I/O on core 3 (stbox_nf.c) */
    stbox_nf_hostfs_init(d, n, dbg);
}

/* ------------------------------------------------------------------ */
/* public lifecycle                                                   */
/* ------------------------------------------------------------------ */
int stbox_host_init(void) { return 0; }        /* lazy: work is in start */

/* ------------------------------------------------------------------ */
/* the box's settings, read at every box start AND every box reset     */
/* ------------------------------------------------------------------ */
/* Every ST Box setting - TOS, machine, CPU speed, hostfs, hard disks -
 * is read here when the box starts and again when it is reset (STBOX's
 * reset, a cold boot into a game, PSCTRL's "Reset the box now"). A
 * change in PSCTRL needs neither an emulator restart nor a box restart:
 * the next box reset boots with it. The disk in A: changes at once. */
static uint8_t g_rom_img[512 * 1024];

/* the TOS image, most explicit first:
 *   1. the path STBOX.PRG passed for THIS launch (a TOS on its command
 *      line);
 *   2. the Box TOS chosen in PSCTRL this session, else the .cfg's
 *      stbox_tos (already resolved against rom_path at load; a bare name
 *      from PSCTRL is resolved here);
 *   3. PISTORM_STBOX_TOS - the install default from the systemd unit.
 * Read into g_rom_img; its size, or 0 (and said why). */
static size_t box_rom(const char **used)
{
    const char *path = g_cfg.tos_path[0] ? g_cfg.tos_path : NULL;
    static char box_tos[512];
    if (!path || !*path) {
        const char *p = psctrl_box_stbox_tos();
        if (p && *p && !strchr(p, '/')) {
            const char *rp = emulator_config_rom_path();
            if (rp && *rp) {
                snprintf(box_tos, sizeof box_tos, "%s/%s", rp, p);
                p = box_tos;
            }
        }
        path = (p && *p) ? p : emulator_config_stbox_tos();
    }
    if (!path || !*path)
        path = getenv("PISTORM_STBOX_TOS");
    if (!path || !*path) {
        fprintf(stderr, "[STBOX] no TOS image (STBOX.PRG path, "
                        "PISTORM_STBOX_TOS, or cfg 'stbox_tos')\n");
        return 0;
    }
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[STBOX] %s: %s\n", path, strerror(errno)); return 0; }
    size_t rsz = fread(g_rom_img, 1, sizeof(g_rom_img), f);
    fclose(f);
    *used = path;

    /* TOS decides what the box is to its software: the _MCH cookie is the
     * ROM's own probe. A TOS older than 1.06 (1.00-1.04) predates the STE
     * and reports an ST - and has no cookie jar - whatever chips the box
     * has. Say which TOS, and say so when the two disagree. */
    if (rsz >= 4) {
        const unsigned ver = ((unsigned)g_rom_img[2] << 8) | g_rom_img[3];
        fprintf(stderr, "[STBOX] TOS %x.%02x (%s)\n", ver >> 8, ver & 0xFF, path);
        if (g_cfg.machine_ste && ver < 0x0106)
            fprintf(stderr, "[STBOX] machine STE but TOS %x.%02x knows no STE: the "
                            "box will look like an ST to its software - use TOS "
                            "1.06/1.62/2.06 (Box TOS image)\n", ver >> 8, ver & 0xFF);
    }
    return rsz;
}

/* machine and CPU clock: STBOX.PRG's explicit st/ste wins, else PSCTRL
 * this session, else the .cfg */
static void box_machine(void)
{
    int v = 0;
    if (!g_cfg.machine_explicit) {
        if (!psctrl_box_stbox_ste(&v))
            v = emulator_config_stbox_ste();
        g_cfg.machine_ste = v ? 1 : 0;
    }
    if (!psctrl_box_stbox_16mhz(&v))
        v = emulator_config_stbox_16mhz();
    g_cfg.cpu_16mhz = v ? 1 : 0;
}

int stbox_start(const stbox_cfg_t *cfg)
{
    if (g_started) return -1;
    g_cfg = *cfg;
    g_exc_shown = 0;
    if (!g_cfg.ram_kb) g_cfg.ram_kb = 4096;
    uint32_t ram_size = g_cfg.ram_kb * 1024u;

    box_machine();
    const char *path = NULL;
    size_t rsz = box_rom(&path);
    if (!rsz)
        return -1;
    uint8_t *rom = g_rom_img;

    /* +32K guard slop: no reader with a racy base can fall off the end */
    g_ram = calloc(1, ram_size + 32768);
    if (!g_ram) return -1;

    box_hostfs_setup();                          /* before core setup: the hook */
    stbox_disks_setup();                         /* IDE/ACSI: before arm   */
    stbox_core_set_machine(g_cfg.machine_ste);   /* before the first reset */
    stbox_core_set_cpu_16mhz(g_cfg.cpu_16mhz);   /* before arm             */
    if (g_cfg.cpu_16mhz)
        fprintf(stderr, "[STBOX] 68000 at 16 MHz (bus, video, timers at 8)\n");
    if (stbox_core_setup(g_ram, ram_size, rom, (uint32_t)rsz)) {
        fprintf(stderr, "[STBOX] core setup failed (rom %zu bytes)\n", rsz);
        free(g_ram); g_ram = NULL;
        return -1;
    }

    if (pick_plane()) { free(g_ram); g_ram = NULL; return -1; }
    for (int i = 0; i < NBUF; i++)
        if (buf_alloc(&g_buf[i])) {
            fprintf(stderr, "[STBOX] buffer alloc failed\n");
            for (int j = 0; j <= i; j++) buf_free(&g_buf[j]);
            free(g_ram); g_ram = NULL;
            return -1;
        }

    /* stbox_start runs in the NatFeat handler, i.e. ON the CPU thread:
     * SCHED_FIFO 99 pinned to isolated core 2. A thread created here with
     * default attributes is BORN FIFO-99 on core 2, queued behind a
     * real-time spinner that never yields - it never executes its first
     * instruction, so it cannot demote itself from inside. Policy and
     * affinity must be set on the attr, in the creator. vidplay.c calls
     * this "the whole ballgame" and it is. */
    pthread_attr_t attr;
    struct sched_param sp;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    CPU_SET(1, &set);
    memset(&sp, 0, sizeof sp);
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
    pthread_attr_setschedparam(&attr, &sp);
    pthread_attr_setaffinity_np(&attr, sizeof set, &set);

    g_run = 1;
    int trc = pthread_create(&g_thread, &attr, render_main, NULL);
    pthread_attr_destroy(&attr);
    if (trc) {
        for (int i = 0; i < NBUF; i++) buf_free(&g_buf[i]);
        free(g_ram); g_ram = NULL;
        g_run = 0;
        return -1;
    }

    uint64_t now, frq;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 54000000ULL;
    stbox_core_arm(now, frq);
    extern void jit_request_cpu_exit(void);
    stbox_cpu_kick = jit_request_cpu_exit;
    g_started = 1;
    stbox_psg_start();
    if (g_cfg.machine_ste)
        stbox_dmasnd_start();
    /* drive A: the disk STBOX.PRG named, else the box's start disk
     * (stbox_floppy, or PSCTRL's Box drive A: image this session) */
    if (g_cfg.floppy_a[0])
        stbox_disk_insert_path(g_cfg.floppy_a);
    else {
        const char *fd = psctrl_box_stbox_floppy();
        if (!fd || !*fd)
            fd = emulator_config_stbox_floppy();
        if (fd && *fd && stbox_disk_insert_path(fd) != 0)
            fprintf(stderr, "[STBOX] drive A: %s - cannot load\n", fd);
    }
    {
        const char *base = strrchr(path, '/');
        fprintf(stderr, "[STBOX] started: %s, %u KB, %s\n",
                base ? base + 1 : path, g_cfg.ram_kb,
                g_cfg.machine_ste ? "STE" : "ST");
        STBOX_DBG("[STBOX]   TOS %s (build %s %s)\n", path, __DATE__, __TIME__);
    }
    return 0;
}

void stbox_stop(void)
{
    if (!g_started) return;
    stbox_rfdc_abort();                    /* no new real-FDC errands */
    stbox_core_disarm();
    stbox_nf_quiesce();                    /* a HOSTDOS call writes g_ram */
    g_run = 0;
    pthread_join(g_thread, NULL);
    for (int i = 0; i < NBUF; i++) buf_free(&g_buf[i]);
    free(g_ram); g_ram = NULL;
    free(g_disk_cur); g_disk_cur = NULL;
    stbox_psg_stop();
    stbox_dmasnd_stop();
    g_started = 0;
    fprintf(stderr, "[STBOX] stopped\n");
}

/* A box reset reads every box setting again (box_rom, box_machine, hostfs,
 * disks) and cold-boots on them: what was changed in PSCTRL since the box
 * started applies now, with no emulator or box restart. Runs on the
 * caller's (host) thread with the engine disarmed: core 3 sees g_armed
 * clear at its next slice, and one in flight ends well inside 2 ms (the
 * burst cap is microseconds). The disk in A: goes back in. If the new TOS
 * cannot be read, the box keeps its old ROM and settings and just resets. */
void stbox_reset(void)
{
    if (!g_started) return;
    const char *path = NULL;
    const int was_ste = g_cfg.machine_ste;

    stbox_core_disarm();
    usleep(2000);
    stbox_nf_quiesce();                    /* no HOSTDOS call mid-reset */

    box_machine();
    size_t rsz = box_rom(&path);
    if (!rsz) {
        g_cfg.machine_ste = (uint8_t)was_ste;
        fprintf(stderr, "[STBOX] reset: TOS unreadable - same ROM, same machine\n");
    } else {
        box_hostfs_setup();                /* before core setup: the hook */
        stbox_disks_setup();
        stbox_core_set_machine(g_cfg.machine_ste);
        stbox_core_set_cpu_16mhz(g_cfg.cpu_16mhz);
        if (stbox_core_setup(g_ram, g_cfg.ram_kb * 1024u, g_rom_img, (uint32_t)rsz)) {
            fprintf(stderr, "[STBOX] reset: core setup failed (rom %zu bytes)\n", rsz);
            return;                        /* left disarmed: a dead box */
        }
        /* core setup dropped the medium: the old buffer is ours again */
        free(g_disk_cur);
        g_disk_cur = NULL;
        if (g_disk_path_cur[0]) {
            char p[sizeof g_disk_path_cur];
            snprintf(p, sizeof p, "%s", g_disk_path_cur);
            stbox_disk_insert_path(p);
        }
        if (g_cfg.machine_ste && !was_ste) stbox_dmasnd_start();
        if (!g_cfg.machine_ste && was_ste) stbox_dmasnd_stop();
        {
            const char *base = strrchr(path, '/');
            fprintf(stderr, "[STBOX] reset: %s, %u KB, %s%s\n",
                    base ? base + 1 : path, g_cfg.ram_kb,
                    g_cfg.machine_ste ? "STE" : "ST",
                    g_cfg.cpu_16mhz ? ", 16 MHz" : "");
        }
    }
    stbox_request_reset();
    uint64_t now, frq;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 54000000ULL;
    stbox_core_arm(now, frq);
}

int stbox_running(void) { return g_started; }

void stbox_set_rect(int x, int y, int w, int h)
{ g_rx = x; g_ry = y; g_rw = w; g_rh = h; }

void stbox_set_clip(int x, int y, int w, int h)
{ g_cx = x; g_cy = y; g_cw = w; g_ch = h; }

void stbox_set_focus(int focused)
{
    if (g_focus != focused)
        STBOX_DBG("[STBOX] focus %d -> %d (routing %s)\n",
                g_focus, focused, g_route ? "on" : "off");
    g_focus = focused;
}
void stbox_note_route(int on)     { g_route = on; }
int  stbox_get_focus(void)        { return g_focus; }

void stbox_get_stats(uint32_t out[4])
{
    out[0] = stbox_core_cps();
    out[1] = stbox_shared.frame;
    out[2] = stbox_core_overruns();
    out[3] = (uint32_t)g_started;
}

void stbox_host_shutdown(void) { stbox_stop(); }
