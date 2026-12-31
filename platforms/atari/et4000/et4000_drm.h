/* et4000_drm.h - direct DRM/KMS scanout presenter (phase 2).
 *
 * Phase 2 vs phase 1:
 *   - HVS HARDWARE SCALING. The guest image is rendered into a small buffer at
 *     its NATIVE resolution and shown on a DRM plane whose destination rect is
 *     the whole display. The vc4 HVS upscales it to fullscreen during scanout,
 *     for free - so every guest mode (320x200 ST ... 1024x768 NOVA) fills the
 *     panel, not just an exact-mode fvdi.
 *   - DOUBLE BUFFERED. Two native source buffers. The emulator renders into its
 *     padded staging buffer as usual; the caller copies the visible frame into
 *     the back source buffer, we flip it onto the plane at vblank, then swap.
 *     The buffer being scanned is never written, so no shear.
 *
 * The present cost is one frame copy (cached staging -> write-combined source)
 * plus a single drmModeSetPlane latched at vblank - no SDL, no GL texture
 * upload, no GPU composite, and the HVS scale is free.
 *
 * Default display path; opt out with PISTORM_VGA_DRM=0 (or PISTORM_VGA_SDL=1).
 * et4000.c falls back to the SDL path if DRM init fails. Requires the console
 * (DRM master) - no X/Wayland/desktop.
 *
 *   drmpres_open()        once: card, connected connector's preferred mode,
 *                         CRTC, a black mode-size primary, and a scaling plane.
 *   drmpres_set_source()  (re)allocate the native double buffer; call whenever
 *                         the guest resolution changes (cheap no-op if same).
 *   drmpres_backbuffer()  the buffer to render THIS frame into (native size).
 *   drmpres_flip()        scale-present the back buffer (already filled by the
 *                         caller from the staging buffer), then swap.
 *   drmpres_close()       restore the saved CRTC and free everything.
 */
#ifndef ET4000_DRM_H
#define ET4000_DRM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Open the vc4 card, pick the connected connector's preferred mode, light the
 * CRTC with a black primary, and locate a scaling-capable plane. 0 on success,
 * -1 on any failure (caller should fall back to SDL). */
int drmpres_open(void);

/* (Re)allocate the double-buffered native source at w x h. Safe to call every
 * frame: only reallocates when the size actually changes. Returns 0 on success
 * (buffers ready), -1 on failure. After a (re)allocation the next flip performs
 * a full carry so both buffers converge. */
int drmpres_set_source(uint32_t w, uint32_t h);

/* What the source is, for the scaling policy (see compute_dst in
 * et4000_drm.c). fVDI follows the `fvdi_scale` tunable and fills the display
 * keeping aspect by default; everything else keeps integer scaling. Set it
 * before each drmpres_set_source(); it is read at every flip. */
#define DRMPRES_SRC_OTHER 0
#define DRMPRES_SRC_FVDI  1
#define DRMPRES_SRC_ST    2   /* exact ST mirror: shown as drmpres_set_shape() */
void drmpres_set_source_kind(int kind);

/* How an fVDI screen is scaled onto HDMI - the live PSCTRL / .cfg tunable
 * `fvdi_scale fit|integer|stretch|fit_sharp` (psctrl_tunables.c). Declared
 * here rather than in psctrl_tunables.h so adding it rebuilds the presenter
 * and the settings table, not everything that includes the tunables. */
#define PST_FVDI_SCALE_FIT       0   /* fill keeping aspect, smooth if fractional */
#define PST_FVDI_SCALE_INTEGER   1   /* whole multiple only, centred (old default) */
#define PST_FVDI_SCALE_STRETCH   2   /* fill the display, ignore aspect */
#define PST_FVDI_SCALE_FIT_SHARP 3   /* fill keeping aspect, nearest-neighbour */
extern volatile int pst_fvdi_scale;

/* DRMPRES_SRC_ST: the source is w x h buffer pixels but is one picture of
 * shape_w x shape_h square pixels (the exact ST mirror draws on a half-cycle
 * grid, 832 wide for a 416-pixel-wide picture). Scaling is decided on the
 * shape. */
void drmpres_set_shape(uint32_t shape_w, uint32_t shape_h);

uint8_t *drmpres_backbuffer(void);   /* current render target (native size) */
uint32_t drmpres_src_pitch(void);    /* bytes per scanline of the source     */
uint32_t drmpres_src_w(void);
uint32_t drmpres_src_h(void);

/* Present the current back buffer, scaled to fill the display, and swap. The
 * caller is expected to have written the complete frame into drmpres_backbuffer()
 * before calling (so the newly-back buffer is always current). */
void drmpres_flip(void);

void drmpres_close(void);

/* frames drmpres_flip() did not show because the previous flip had not
 * latched yet (async path), since start */
unsigned drmpres_flips_dropped(void);

/* scale the current mode's pixel clock (within 0.5 %) so the panel runs at
 * exactly `hz`; returns the refresh set, 0 if unchanged */
double drmpres_trim_refresh(double hz);

/* --- accessors for other users of the SAME DRM master fd -------------------
 * Only the DRM master may touch planes, and that is us. The host video player
 * (platforms/atari/video/) puts movies on a SECOND overlay plane of this same
 * CRTC, so it needs our fd and geometry rather than opening the card again.
 * drmpres_fd() returns -1 until drmpres_open() has succeeded. */
int      drmpres_fd(void);
uint32_t drmpres_crtc_id(void);
int      drmpres_crtc_index(void);
uint32_t drmpres_plane_id(void);   /* the plane the GUEST image uses */
/* Switch the display to a refresh the given frame rate divides into (48/50/60
 * ...), keeping the resolution. Returns the new rate, 0 if nothing better is
 * available or it is disabled, -1 on error. drmpres_restore_refresh() puts the
 * original mode back and is also called from drmpres_close(). */
int  drmpres_match_refresh(double fps);
void drmpres_restore_refresh(void);

/* Where the guest image sits on the display. It no longer fills the screen by
 * default (integer scaling, centred), so anything mapping guest coordinates to
 * display pixels must go through these rather than assuming 0,0..mode_w,mode_h. */
int drmpres_dst_x(void);
int drmpres_dst_y(void);
int drmpres_dst_w(void);
int drmpres_dst_h(void);

uint32_t drmpres_mode_w(void);
/* refresh in hundredths of a Hz, line rate in Hz; 0 = no HDMI output */
int      drmpres_mode_sync(uint32_t *hz_x100, uint32_t *hsync_hz);
uint32_t drmpres_mode_h(void);

#ifdef __cplusplus
}
#endif

#endif /* ET4000_DRM_H */
