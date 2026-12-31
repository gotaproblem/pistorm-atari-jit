/* SPDX-License-Identifier: MIT
 *
 * stbox_metal.c - STBOX on the metal: the sandbox ST (Musashi 68000 with
 * the box's own MFP, GLUE timing, ACIA, FDC) runs in the Pi, and drives
 * the REAL ST's chips: the real Shifter shows the picture on the ST's own
 * monitor, the real YM plays the sound, the real keyboard, mouse and
 * joysticks are the input.
 *
 * Why. With the CPU on the Pi and the chips on the far side of the
 * PiStorm bus, every bus read waits ~1 us and interrupts are seen up to
 * 15 us late, so every game needs its own timing fix. Here nothing the
 * guest does ever waits on the bus: the timing that matters (MFP timers,
 * Timer B, HBL/VBL, the video counter) is the box's own, exact and
 * deterministic, and the real chips only receive writes - each one
 * played onto the real bus at the cycle the box made it, against the
 * real beam. tools/beamtest proved that works: right-border writes land
 * in their 4-cycle bus slot on >99.99 % of lines (22 Nov 2026, Pi 4).
 *
 *   sudo systemctl stop pistorm
 *   make stboxmetal
 *   sudo ./stboxmetal --tos /home/pistorm/roms/tos104uk.rom \
 *        --disk "/home/pistorm/games-share/Xenon2.st" 2>&1 | tee stboxmetal.log
 *
 * Normally it is started by the setup page: a psctrl.cfg build with
 * `engine metal` (doc/PSCTRL-CFG.md) makes the emulator exec
 *   ./stboxmetal --config ../configs/psctrl.cfg --build <section>
 * which takes the build's rom, fastboot, IDE (hdd) and ACSI images and
 * floppies from the file.
 *
 * USB / Bluetooth gamepads (Xbox pads) work as in the emulator: the first
 * is joystick 1, the second joystick 0, Start is the Space bar.
 *
 * Keys (real keyboard): Ctrl+Alt+Undo = back to the setup page (exit 42,
 * run-pistorm.sh relaunches the emulator) when started from a build, a
 * cold reset of the box when started by hand; Ctrl+Alt+F1..F10 = put
 * disk 1..10 in drive A, Ctrl+Alt+Help = capture the next frame (its
 * writes, stale RAM per line, the box's own picture - into the log and
 * stboxmetal-frame-N.ppm), Ctrl+Alt+Shift+Undo = quit (so does Ctrl+C).
 * The ST's reset button (RESET on GPIO4): stboxmetal restarts itself, same
 * arguments - the same build boots afresh.
 *
 * HOW IT RUNS. One thread on an isolated core owns the bus and does
 * everything, in priority order:
 *   1. a timed write due within GUARD: wait for its moment, write it;
 *   2. the box behind the beam + AHEAD: run one box slice (<= 64 cycles);
 *   3. RAM the box wrote and the real Shifter may show: copy it over
 *      (dirty bitmap, the box's current screen first);
 *   4. the real ACIA: poll for IKBD bytes, send queued commands.
 * Box cycles map to Pi time linearly (mT0, mA0, TPC). The map starts from
 * beamtest's lock (a plain 50 Hz screen) at the box's cold reset, and is
 * kept by reading the real video counter once a frame on a displayed line
 * and comparing it with what the box's GLUE says the counter is there.
 *
 * WHAT GOES TO THE REAL ST. Guest writes to $FF8200-$FF82FF (video base,
 * sync, palette, resolution) and $FF8800-$FF88FF (YM), as the CPU made
 * them, at their cycle; RAM, through the dirty bitmap. Never: the MMU
 * ($FF8001 - the real one is set once from the real banks), the MFP, the
 * FDC/DMA, the ACIA (the box emulates them; the real IKBD is read here
 * and its keys, mouse and joysticks fed to the box's IKBD model, which
 * answers the guest in whatever mode the guest asked for).
 *
 * Hard disks: IDE at $F00000 and emulated ACSI targets, the emulator's
 * own IDE.c / acsi.c behind the box's address decode and DMA chip.
 *
 * The Pi's HDMI mirrors the box's picture (hdmi_thread), and plays the
 * box's sound: every YM write goes to the real YM AND to the sandbox's
 * emu2149 (stbox_psg.c, the box's own PSG ring), on the emulator's HDMI
 * audio device (dmasnd_init, dmasnd_hdmi.c).
 *
 * THE MACHINE is the board's, never the config's: at start the board is
 * asked (native_probe.c, 68k halted) and the box is what it finds - an
 * STE (the DMA sound chip answers at $FF8901) gets the box's STE tier
 * (BLiTTER, DMA sound with the LMC1992, STE Shifter, enhanced joypads),
 * a Mega ST (a blitter at $FF8A00 in an ST) an ST with the blitter, an ST
 * a plain ST. Nothing the real machine lacks is emulated; `machine` is
 * not read. On a real STE the STE Shifter registers are played onto its
 * own Shifter like the rest; `blitter disabled` / `dma_sound disabled`
 * take the board's chip out of the box. DMA sound plays on HDMI (the real
 * STE's DMA chip is not driven). Not yet: the real floppy drive (disk
 * images only).
 */
#define BEAMTEST_NO_MAIN
#include "platforms/atari/setup/shifter_setup.h"
#include "../../../tools/beamtest/beamtest.c"

#include <errno.h>
#include <dirent.h>
#include <strings.h>
#include <pthread.h>
#include <fcntl.h>
#include <poll.h>
#include <linux/input.h>
#include "stbox.h"
#include "../joy_usb.h"
#include <linux/input.h>
#include "../linux_st_scan.h"
#include "../et4000/et4000_drm.h"                 /* the HDMI mirror's presenter */
#include "../psctrl/psctrl.h"
#include "../psctrl/psctrl_idle.h"                /* PS_HDMI_*                   */
#include "../psctrl/psctrl_host.h"
#include "stbox_render.h"
#include "../../../third_party/musashi/m68k.h"

volatile int stbox_errand_active;           /* real-FDC bridge: not here */

/* dmasnd_hdmi.c (the emulator's HDMI audio device) reaches these; the box
 * has no screen recorder and no main-machine YM */
int  avrecord_active(void) { return 0; }
void avrecord_audio_push_f32(const float *s, int n) { (void)s; (void)n; }
void ym2149_set_gain(float g) { (void)g; }


/* console: 0 quiet (default) - a start-up summary, then only what needs
 * attention (halt, lost lock, dropped writes or keyboard bytes, Ctrl+Alt+
 * Help captures); 1 full - every table and the 5 s reports, the input log
 * and border case reports (metal_log full / --log full, for debugging) */
static int  g_log;

#define ST_HZ          8021248u             /* the box's pacing clock     */
#define GUARD_NS       2500.0               /* wait for a write this close */
#define BOXRUN_NS      5000.0               /* a box slice needs this gap  */
#define FLUSH_NS       2500.0               /* a long to RAM needs this    */
#define POLL_NS        2200.0
#define PAL_DROP_NS    64000.0              /* a colour write this late is dropped */               /* an ACIA poll needs this     */
#define ACIA_POLL_US   100.0

/* ---- the time map: box cycle -> Pi tick ------------------------------- */
static double   mT0;                        /* tick of box cycle mA0      */
static uint64_t mA0;
static int      g_ahead = 1024;             /* box runs this far ahead    */
static uint64_t g_synth;                    /* the box's clock: monotonic */
static inline double m_time(double abs) { return mT0 + (abs - (double)mA0) * TPC; }
static inline double m_abs(double t)    { return (double)mA0 + (t - mT0) / TPC; }

/* ---- stats (written by the bus thread, printed by the reporter) ------- */
static struct {
    uint64_t writes, late1us, burst, runs_moved, pal_drop, q_drop, q_max, box_slices, box_behind;
    double   burst_late_max_ns;
    uint64_t flushed, acia_in, acia_out, acia_ovr, acia_fe, acia_zero;
    uint64_t probes, probe_ok, probe_rej, probe_late, probe_skip;
    double   e_sum, e_sq, e_max, late_max_ns, slice_max_ns, box_ns, flush_ns, wait_ns, write_ns;
    uint64_t relocks, resets;
    /* top/bottom border checks: [0] box shut, [1] box open */
    uint64_t top_n[2], top_ok[2], bot_n, bot_ok, case_n[2];
    /* what ran just before a write that went out over 1 us late */
    uint64_t late_by[6];
    double   late_by_ns[6], flush_max_ns, poll_max_ns, probe_max_ns;
} M;
#define M_INIT() memset(&M, 0, sizeof M)

/* ---- timed writes ------------------------------------------------------ */
typedef struct { uint64_t abs; uint32_t a; uint16_t v; uint8_t size, cap; uint16_t line; int16_t lcyc; uint32_t pc; } mev_t;

/* ---- frame capture (Ctrl+Alt+Help) --------------------------------------
 * One box frame, as it went out: every timed write with its line, cycle
 * and how late it left; for every displayed line, how many longs of what
 * it shows were still not copied to the real RAM when the real beam got
 * there; and the box's own picture of the frame (stboxmetal-frame-N.ppm,
 * borders included) - what the real monitor should have shown. */
static uint64_t *g_dirty;                   /* RAM mirroring, below */
static uint32_t  g_ram_bytes;
#define CW 8192
typedef struct { uint16_t line; int16_t lcyc; uint32_t a; uint16_t v; uint8_t burst; int32_t late_ns; uint32_t pc; } cw_t;
typedef struct { uint64_t abs_line; uint32_t vcnt; uint16_t line, bytes; int16_t fstart; int16_t stale; } cl_t;
static struct {
    volatile int req;                       /* hotkey: capture next frame */
    int      state;                         /* 0 idle, 1 armed, 2 on, 3 box
                                               done, 4 picture taken, 5
                                               all out: report             */
    uint32_t frame, arm_frame;              /* box frame being captured   */
    unsigned nw, nl, chk, n;
    cw_t     w[CW];
    cl_t     l[320];
    stbox_cap_t pic;                        /* the box's picture of it    */
    int      have_pic;
    /* the real ST's side, read back once the frame is out: its video base
     * and the 32000 bytes there against the box's RAM */
    uint32_t real_base, box_base;
    unsigned diff_words, diff_dirty, first_diff[8], nfirst;
    uint16_t real_scr[16000];
} FC;
static void fc_line(uint64_t abs_line, unsigned line, int fstart, unsigned bytes, uint32_t vcnt)
{
    if (FC.state == 1 && stbox_shared.frame != FC.arm_frame) {
        FC.state = 2; FC.frame = stbox_shared.frame; FC.nw = FC.nl = FC.chk = 0;
    }
    if (FC.state != 2) return;
    if (stbox_shared.frame != FC.frame) {   /* the next frame began: done */
        FC.state = 3;
        return;
    }
    if (FC.nl < 320)
        FC.l[FC.nl++] = (cl_t){ abs_line, vcnt, (uint16_t)line, (uint16_t)bytes, (int16_t)fstart, -1 };
}
/* bus thread: the beam has reached the start of line k - what is stale? */
static void fc_check(double now)
{
    while (FC.chk < FC.nl && m_time((double)(FC.l[FC.chk].abs_line + (uint64_t)FC.l[FC.chk].fstart) + g_cal) <= now) {
        cl_t *c = &FC.l[FC.chk++];
        int st = 0;
        for (uint32_t o = c->vcnt & ~3u; o < c->vcnt + c->bytes && o < g_ram_bytes; o += 4)
            if (g_dirty[o >> 8] & (1ull << ((o >> 2) & 63))) st++;
        c->stale = (int16_t)st;
    }
}
#define MQ (1u << 16)
static mev_t    mq[MQ];
static unsigned mq_r, mq_w;

/* The vertical border decision (cycle 502 of lines 33, 62, 233, 262 in
 * the box's GLUE): a sync/resolution write a few cycles either side of it
 * opens or keeps a border, and a landing error of a cycle or two puts it
 * on the wrong side on the real GLUE (run 4: Defender's 50 Hz write at
 * cycle 504 of line 262 kept the bottom border open on only 90 % of
 * frames). Such a write is moved, if need be, to land at least
 * VMARGIN cycles on the same side of the REAL decision as it is of the
 * box's: g_vdec = the last cycle that still counts as before it on the
 * real ST (measured at start-up, beamtest's F sweep). */
#define VMARGIN 3
static double g_vdec = 502.0;
static int    vdec_forced;
static uint64_t g_vmoved;

static uint64_t g_last_abs;
static void m_hw(uint64_t abs, uint32_t a, uint32_t v, int size, unsigned line, int lcyc)
{
    if ((a == 0xFF820A || a == 0xFF8260) && (line == 33 || line == 62 || line == 233 || line == 262) &&
        lcyc >= 502 - 32 && lcyc <= 502 + 32) {
        double tgt = lcyc;
        if (lcyc <= 502) { if (tgt > g_vdec - VMARGIN) tgt = floor(g_vdec - VMARGIN); }
        else             { if (tgt < g_vdec + 1 + VMARGIN) tgt = ceil(g_vdec + 1 + VMARGIN); }
        if (tgt != lcyc) { abs = (uint64_t)((int64_t)abs + (int64_t)(tgt - lcyc)); g_vmoved++; }
    }
    /* writes are at least a bus cycle apart: Musashi stamps every write
     * of one instruction (movem to the palette) with the same cycle */
    if (abs < g_last_abs + 4 && g_last_abs - abs < 1024) abs = g_last_abs + 4;
    g_last_abs = abs;
    if (mq_w - mq_r >= MQ) { M.q_drop++; return; }
    mq[mq_w & (MQ - 1)] = (mev_t){ abs, a, (uint16_t)v, (uint8_t)size,
                                   (uint8_t)(FC.state == 2 && stbox_shared.frame == FC.frame),
                                   (uint16_t)line, (int16_t)lcyc,
                                   FC.state == 2 ? m68k_get_reg(NULL, M68K_REG_PPC) : 0 };
    mq_w++;
    if (mq_w - mq_r > M.q_max) M.q_max = mq_w - mq_r;
}

/* the real floppy: play every queued YM write now, in order, so the guest's
 * drive/side select (PSG port A) is on the real YM before the real FDC
 * gets the command it is for (stbox.c calls this before each FDC access).
 * The box runs at most g_ahead cycles in front, so a YM write is never
 * more than ~130 us early - nothing a listener hears. Played entries are
 * left in the ring as tombstones (size 0) that the bus loop skips; the
 * video writes keep their beam times. */
static unsigned g_psg_flushed;              /* YM writes m_psg_flush played */
static void m_psg_flush(void)
{
    for (unsigned j = mq_r; j != mq_w; j++) {
        mev_t *e = &mq[j & (MQ - 1)];
        if (!e->size || (e->a & 0xFFFF00) != 0xFF8800) continue;
        if (e->size == 1) ps_write_8(e->a, e->v);
        else              ps_write_16(e->a, e->v);
        e->size = 0;
        e->a = 0;
        M.writes++;
        g_psg_flushed++;
    }
}

/* ---- lock tracking: one real counter read a frame ---------------------- */
typedef struct { uint64_t abs_line; unsigned line; int fstart; unsigned bytes; uint32_t vcnt; } mline_t;
static struct {
    int      pending;                       /* a read scheduled           */
    uint64_t abs;                           /* where                      */
    mline_t  ln;                            /* the line it is on          */
    uint64_t last_abs;                      /* last good read             */
    int      rej_run, coarse_n;
    double   coarse_e;
    uint32_t frame_seen;                    /* box frame of the last one  */
} P1;

static void v_line(uint64_t abs_line, unsigned line, int fstart, unsigned bytes, uint32_t vcnt);
static void m_line(uint64_t abs_line, unsigned line, int fstart, unsigned bytes, uint32_t vcnt)
{
    v_line(abs_line, line, fstart, bytes, vcnt);
    if (FC.state) fc_line(abs_line, line, fstart, bytes, vcnt);
    /* one read a box frame, mid-line on a plain-ish displayed line, where
     * no timed write is queued within 64 cycles of it */
    if (P1.pending || P1.frame_seen == stbox_shared.frame) return;
    if (bytes < 160 || fstart > 56 || line < 40) return;
    const uint64_t at = abs_line + (uint64_t)fstart + 64u + (uint64_t)(P1.frame_seen & 3);
    for (unsigned j = mq_w; j != mq_r; ) {
        j--;
        const mev_t *e = &mq[j & (MQ - 1)];
        if (e->abs + 64 < at) break;
        if (e->abs <= at + 64) { M.probe_skip++; return; }
    }
    P1.pending = 1;
    P1.abs = at;
    P1.ln = (mline_t){ abs_line, line, fstart, bytes, vcnt };
    P1.frame_seen = stbox_shared.frame;
}

static double g_plead_ns;
static double g_cap_every;                   /* --capture-every S          */
static uint64_t g_run_end;                   /* colour runs moved earlier   */
static double   g_run_shift;                    /* lock read start -> its stamp */
static void m_probe(void)
{
    P1.pending = 0;
    M.probes++;
    uint32_t cnt; uint64_t t;
    const double due = m_time((double)P1.abs);
    const uint64_t p0 = ticks();
    if (!read_counter(&cnt, &t)) { M.probe_rej++; P1.rej_run++; return; }
    /* the read's stamp is the middle of the counter's low byte, two bus
     * reads after the start: ~1.2 us on a Pi 4 but ~3 us on a 3A+, where
     * every read came out "late" (2 of 250 a second used) and the lock
     * drifted to 6 cycles sd. Learn that time and start the read that
     * much early (main loop), so the stamp itself lands on time. */
    {
        const double ov = (double)(t - p0) * NSPT;
        if (ov > 0 && ov < 8000.0) g_plead_ns = g_plead_ns > 0 ? 0.9 * g_plead_ns + 0.1 * ov : ov;
    }
    if (((double)t - due) * NSPT > 2000.0) { M.probe_late++; return; }
    const long off = (long)cnt - (long)P1.ln.vcnt;
    if (off <= 0 || off >= (long)P1.ln.bytes) {
        /* The real beam is not on the box's line: a late write made the
         * real GLUE do something the box's didn't (run 3: one did, and
         * the lock never came back - every write after it landed lines
         * away). Take whole lines of the box's width from the byte
         * difference; four reads in a row within 32 cycles of each other
         * move the map there, and the fine loop takes over. */
        M.probe_rej++; P1.rej_run++;
        const long B = (long)P1.ln.bytes;
        const long ln = off >= 0 ? off / B : -((-off + B - 1) / B), rem = off - ln * B;
        const double abs_r = (double)P1.ln.abs_line + P1.ln.fstart + 2.0 * rem + 2.0 + (double)ln * 512.0;
        const double ec = m_abs((double)t) - abs_r;
        if (P1.coarse_n && fabs(ec - P1.coarse_e) < 32.0) P1.coarse_n++;
        else { P1.coarse_n = 1; P1.coarse_e = ec; }
        if (P1.coarse_n >= 4 && fabs(ec) < 160256.0) {
            mT0 += ec * TPC;
            P1.coarse_n = 0; P1.rej_run = 0; P1.last_abs = 0;
            M.relocks++;
        }
        return;
    }
    P1.coarse_n = 0;
    const double abs_true = (double)P1.ln.abs_line + P1.ln.fstart + 2.0 * off + 2.0;
    const double e = m_abs((double)t) - abs_true;      /* + = map runs early */
    if (fabs(e) > 64.0) {
        M.probe_rej++;
        if (++P1.rej_run >= 8) {              /* trust the counter        */
            mT0 += e * TPC; P1.rej_run = 0; M.relocks++;
        }
        return;
    }
    P1.rej_run = 0;
    M.probe_ok++; M.e_sum += e; M.e_sq += e * e;
    if (fabs(e) > M.e_max) M.e_max = fabs(e);
    /* shifter_mirror.c's loop: phase a quarter (all beyond 8 cycles),
     * rate a sixteenth spread over the cycles since the last good read;
     * re-anchored at this read so a new rate moves nothing behind it */
    const double Tn = m_time(abs_true) + (fabs(e) > 8.0 ? e : e / 4.0) * TPC;
    if (P1.last_abs && abs_true > (double)P1.last_abs) {
        const double dc = abs_true - (double)P1.last_abs;
        if (dc < 4.0 * 160256.0) TPC += e * TPC / 16.0 / dc;
    }
    mA0 = (uint64_t)abs_true;
    mT0 = Tn - (abs_true - (double)mA0) * TPC;
    P1.last_abs = (uint64_t)abs_true;
}

/* ---- top/bottom border checks ------------------------------------------
 * Twice a frame the real counter is read on a line where the box's GLUE
 * says the real one must be displaying: two lines into the box's first
 * displayed line (its top border open or not) and line 268 when the box
 * opened the bottom border. A mismatch is a frame where the real ST did
 * not do what the box did; the reporter prints, for the first ones, the
 * sync/resolution writes made around those lines and how late each
 * landed - the data for whatever window the real GLUE has there. */
enum { V_TOP, V_BOT };
static struct { int pending; uint64_t abs; mline_t ln; int tag, box_open; } PV[2];
static uint32_t v_frame = 0xFFFFFFFFu;
static unsigned v_first;                     /* box's first DE line      */
static uint64_t v_frame_abs;

/* executed sync/resolution writes, for the reports */
typedef struct { uint64_t abs; uint8_t a, v; int16_t late10; } xw_t;
#define XW 1024
static xw_t xw[XW];
static unsigned xw_n;

typedef struct {
    uint32_t frame; uint8_t tag, box_open, nw; uint16_t first, line;
    int32_t real_off, model_off;
    struct { int16_t line, cyc, late10; uint8_t a, v; } w[16];
} vcase_t;
#define VC 16
static vcase_t vc[VC];
static volatile unsigned vc_w, vc_r;

static int v_free(uint64_t at)               /* no queued write near it  */
{
    for (unsigned j = mq_w; j != mq_r; ) {
        j--;
        const mev_t *e = &mq[j & (MQ - 1)];
        if (e->abs + 64 < at) break;
        if (e->abs <= at + 64) return 0;
    }
    return 1;
}

static void v_line(uint64_t abs_line, unsigned line, int fstart, unsigned bytes, uint32_t vcnt)
{
    if (stbox_shared.frame != v_frame) {     /* first displayed line     */
        v_frame = stbox_shared.frame;
        v_first = line;
        v_frame_abs = abs_line - (uint64_t)line * 512u;
    }
    const int top = line == v_first + 2, bot = line == 268;
    if (!top && !bot) return;
    const int k = top ? V_TOP : V_BOT;
    if (PV[k].pending || bytes < 160) return;
    const uint64_t at = abs_line + (uint64_t)fstart + 72u;
    if (!v_free(at)) { M.probe_skip++; return; }
    PV[k] = (typeof(PV[k])){ 1, at, { abs_line, line, fstart, bytes, vcnt }, k, v_first < 63 };
}

static void v_probe(int k)
{
    PV[k].pending = 0;
    uint32_t cnt; uint64_t t;
    if (!read_counter(&cnt, &t)) return;
    const double cin = m_abs((double)t) - (double)PV[k].ln.abs_line;
    const long model = lround((cin - PV[k].ln.fstart - 2.0) / 2.0) & ~1L;
    const long off = (long)cnt - (long)PV[k].ln.vcnt;
    const int ok = off > 0 && off < (long)PV[k].ln.bytes && labs(off - model) <= 8;
    if (k == V_TOP) { M.top_n[PV[k].box_open]++; M.top_ok[PV[k].box_open] += ok; }
    else            { M.bot_n++; M.bot_ok += ok; }
    if (ok) return;
    /* the first 8 of each kind since the last reset, then 1 in 250 */
    if (++M.case_n[k] > 8 && M.case_n[k] % 250) return;
    if (vc_w - vc_r >= VC) return;
    vcase_t *c = &vc[vc_w & (VC - 1)];
    memset(c, 0, sizeof *c);
    c->frame = v_frame; c->tag = (uint8_t)k; c->box_open = (uint8_t)PV[k].box_open;
    c->first = (uint16_t)v_first; c->line = (uint16_t)PV[k].ln.line;
    c->real_off = (int32_t)off; c->model_off = (int32_t)model;
    /* the writes around the decision (vertical DE is decided at cycle
     * 502 of line 33 / 262), oldest first: back to the window's start,
     * then forward */
    const int l0 = k == V_TOP ? 31 : 260, l1 = k == V_TOP ? 34 : 263;
    unsigned j = xw_n;
    while (j != xw_n - XW) {
        const xw_t *x = &xw[(j - 1) & (XW - 1)];
        if (x->abs < v_frame_abs || (x->abs - v_frame_abs) / 512u < (uint64_t)l0) break;
        j--;
    }
    for (; j != xw_n && c->nw < 16; j++) {
        const xw_t *x = &xw[j & (XW - 1)];
        const uint64_t d = x->abs - v_frame_abs;
        const int L = (int)(d / 512u), cy = (int)(d % 512u);
        if (L < l0 || L > l1 || (L == l1 && cy > 100)) continue;
        c->w[c->nw].line = (int16_t)L; c->w[c->nw].cyc = (int16_t)cy;
        c->w[c->nw].a = x->a; c->w[c->nw].v = x->v; c->w[c->nw].late10 = x->late10;
        c->nw++;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    vc_w++;
}

/* ---- RAM: the box's writes, copied to the real ST-RAM ------------------ */
static uint64_t *g_dirty;
static uint8_t  *g_blk;
static uint32_t  g_ram_bytes;
static uint32_t  g_cur_scr, g_cur_all;       /* scan cursors              */

/* Next dirty long in [lo, hi): blocks in order from the one *cur is in,
 * wrapping, lowest address first inside a block. A block found with no
 * bit left is marked clean. -1 = nothing dirty in the range. */
static long dirty_next(uint32_t lo, uint32_t hi, uint32_t *cur)
{
    if (hi <= lo) return -1;
    const uint32_t blo = lo >> 14, bhi = (hi - 1) >> 14;
    uint32_t b = (*cur >= lo && *cur < hi) ? (*cur >> 14) : blo;
    for (uint32_t i = 0; i <= bhi - blo; i++) {
        if (g_blk[b]) {
            int any = 0;
            for (uint32_t w = b << 6; w < (b + 1) << 6; w++) {
                uint64_t m = g_dirty[w];
                if (!m) continue;
                any = 1;
                while (m) {
                    const uint32_t o = (w << 8) + 4u * (uint32_t)__builtin_ctzll(m);
                    if (o >= lo && o < hi) { *cur = o; return (long)o; }
                    m &= m - 1;
                }
            }
            if (!any) g_blk[b] = 0;
        }
        b = b == bhi ? blo : b + 1;
    }
    return -1;
}

static int flush_one(void)
{
    if (!stbox_metal_any) return 0;
    const uint32_t vb = stbox_shared.video_base & (g_ram_bytes - 1) & ~0xFFu;
    uint32_t hi = vb + 0x10000u; if (hi > g_ram_bytes) hi = g_ram_bytes;
    long o = dirty_next(vb, hi, &g_cur_scr);
    if (o < 0) o = dirty_next(0, g_ram_bytes, &g_cur_all);
    if (o < 0) { stbox_metal_any = 0; return 0; }
    g_dirty[o >> 8] &= ~(1ull << ((o >> 2) & 63));
    const uint8_t *p = stbox_shared.ram + o;
    ps_write_32((uint32_t)o, ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                             ((uint32_t)p[2] << 8) | p[3]);
    M.flushed++;
    return 1;
}

/* ---- the real IKBD ----------------------------------------------------- */
#define R_ACIA_CR  0x00FFFC00u
#define R_ACIA_DR  0x00FFFC02u
static uint8_t  atx[256]; static unsigned atx_r, atx_w;     /* to the IKBD */
static void acia_send(uint8_t b) { if (atx_w - atx_r < sizeof atx) atx[atx_w++ & 255] = b; }

/* the guest changed the IKBD's mode: the real one follows, so its packets
 * carry what the guest expects (joystick 0 instead of the mouse, etc.) */
/* ---- the input log: every input change on its way to the guest -------
 * Written by the bus thread only (pad queue drain, real IKBD packets,
 * the guest's IKBD commands), printed by the reporter every 5 s. Kinds:
 * 'P' pad -> joystick (port, state), 'S' pad Start -> Space (down),
 * 'J' real IKBD joystick packet (port, state), 'K' real key (code),
 * 'C' guest IKBD command (byte), 'X' command forwarded to the real IKBD. */
#define ILOG 1024
typedef struct { uint32_t ms; char kind; uint8_t a, b; } ilog_t;
static ilog_t   ilog[ILOG];
static volatile unsigned ilog_w;
static uint64_t ilog_t0;
static void ilog_put(char kind, uint8_t a, uint8_t b)
{
    const unsigned w = ilog_w;
    ilog[w & (ILOG - 1)] = (ilog_t){ (uint32_t)((ticks() - ilog_t0) * NSPT / 1e6), kind, a, b };
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ilog_w = w + 1;
}

static void m_ikbd(const uint8_t *c, int len)
{
    ilog_put('C', c[0], len > 1 ? c[1] : 0);
    switch (c[0]) {
    case 0x08: case 0x12: case 0x14: case 0x15: case 0x1A:
        ilog_put('X', c[0], 0);
        acia_send(c[0]); break;
    case 0x80:
        if (len >= 2 && c[1] == 0x01) { acia_send(0x80); acia_send(0x01); }
        break;
    default: break;
    }
}

/* hotkeys and disks */
static char    *g_disks[10];
static int      g_ndisks;
static int      g_kctrl, g_kalt, g_kshift;
static volatile int g_want_reset, g_want_quit, g_want_disk = -1;
static int g_relaunch;                      /* exit 42: run-pistorm.sh relaunches */
/* The ST's reset button: its RESET line on GPIO4 (CPLD firmware 1.0b,
 * ps_st_reset_pin), sampled every 10 ms by the bus thread - a plain GPLEV
 * read. Low on two samples running: the real chips (Shifter, MMU, YM, MFP)
 * have just been reset under the box, so stboxmetal tears down, waits for
 * the button to be let go and starts again with the same arguments - the
 * same build boots afresh, as a real ST's reset does. PISTORM_RESET_PIN=0
 * turns it off (as the emulator's). */
static int g_rst_sense, g_reset_btn;

static void key_in(uint8_t code)
{
    const int down = !(code & 0x80);
    const uint8_t k = code & 0x7F;
    ilog_put('K', code, 0);
    if (k == 0x1D) g_kctrl = down;
    if (k == 0x38) g_kalt = down;
    if (k == 0x2A || k == 0x36) g_kshift = down;
    if (down && g_kctrl && g_kalt) {
        if (k == 0x61) { if (g_kshift) g_want_quit = 1; else g_want_reset = 1; return; }
        if (k >= 0x3B && k <= 0x44) { g_want_disk = k - 0x3B; return; }
        if (k == 0x62) { FC.req = 1; return; }                 /* Help: capture a frame */
    }
    stbox_key_event(k, down);
}

/* real IKBD bytes -> the box's input model */
static struct { uint8_t buf[8]; int n, need; } pk;
static void ikbd_byte(uint8_t b)
{
    M.acia_in++;
    if (pk.need) {
        pk.buf[pk.n++] = b;
        if (pk.n < pk.need) return;
        const uint8_t h = pk.buf[0];
        if (h >= 0xF8 && h <= 0xFB)           /* relative mouse          */
            stbox_mouse_rel((int8_t)pk.buf[1], (int8_t)pk.buf[2], h & 3);
        else if (h == 0xFE || h == 0xFF) {     /* joystick 0 / 1 event    */
            ilog_put('J', h - 0xFE, pk.buf[1]);
            stbox_joy_event(h - 0xFE, pk.buf[1]);
        } else if (h == 0xFD) {                /* joystick report         */
            ilog_put('J', 0, pk.buf[1]); ilog_put('J', 1, pk.buf[2]);
            stbox_joy_event(0, pk.buf[1]); stbox_joy_event(1, pk.buf[2]);
        }
        pk.need = pk.n = 0;
        return;
    }
    /* $00 is no key: outside a packet it is line noise, and passed on it
     * would be a key press the guest clicks for */
    if (b == 0x00) { M.acia_zero++; return; }
    int len = 0;
    if (b >= 0xF8 && b <= 0xFB) len = 3;
    else if (b == 0xFE || b == 0xFF) len = 2;
    else if (b == 0xFD) len = 3;
    else if (b == 0xF6) len = 8;
    else if (b == 0xF7) len = 6;
    else if (b == 0xFC) len = 7;
    else if (b == 0xF0 || b == 0xF1) return;   /* reset reply             */
    if (len) { pk.buf[0] = b; pk.n = 1; pk.need = len; return; }
    key_in(b);
}

static void acia_poll(void)
{
    const uint8_t sr = ps_read_8(R_ACIA_CR);
    if (sr & 0x20) M.acia_ovr++;
    if (sr & 0x01) {
        const uint8_t b = ps_read_8(R_ACIA_DR);
        /* a framing error is no byte the IKBD sent: a line held low (a
         * keyboard unplugged, or its 6301 held in reset) reads as a
         * stream of $00s, each with FE set, at the full 7812 baud */
        if (sr & 0x10) { M.acia_fe++; pk.need = pk.n = 0; }
        else ikbd_byte(b);
    }
    else if ((sr & 0x02) && atx_r != atx_w) { ps_write_8(R_ACIA_DR, atx[atx_r++ & 255]); M.acia_out++; }
}

static void acia_init(void)
{
    ps_write_8(R_ACIA_CR, 0x03);               /* master reset            */
    ps_write_8(R_ACIA_CR, 0x16);               /* /64, 8N1, no IRQs       */
    for (int i = 0; i < 4; i++) (void)ps_read_8(R_ACIA_DR);
    atx_r = atx_w = 0;
    acia_send(0x80); acia_send(0x01);          /* IKBD reset: mouse + joy */
}

static void ym_silence(void)
{
    static const uint8_t r[][2] = { { 7, 0x3F }, { 8, 0 }, { 9, 0 }, { 10, 0 } };
    for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++) {
        ps_write_8(0x00FF8800u, r[i][0]);
        ps_write_8(0x00FF8802u, r[i][1]);
    }
}

/* what the bus thread did last, and for how long: a late write is put
 * down to it (0 waiting, 1 box slice, 2 RAM copy, 3 ACIA, 4 counter
 * read, 5 the write before) */
static int    g_act;
static double g_act_ns;
static const char *act_name[6] = { "nothing", "box slice", "RAM copy", "IKBD poll", "counter read", "previous write" };
static inline void act(int a, uint64_t t0)
{
    g_act = a;
    g_act_ns = (double)(ticks() - t0) * NSPT;
}

/* ---- USB / Bluetooth gamepads (joy_usb.c, as the emulator's) ----------
 * A thread on core 1 reads the pads through evdev; joy_usb.c maps them
 * (pad 0 = joystick 1, the game port; pad 1 = joystick 0; Start = Space).
 * The box's input ring has one producer - the bus thread - so the pad
 * thread posts here and the bus thread passes it on. */
#define PADQ 256
static volatile uint32_t padq[PADQ];
static volatile unsigned padq_w, padq_r;
static void padq_put(uint32_t v)
{
    unsigned w = padq_w;
    if (w - padq_r >= PADQ) return;
    padq[w & (PADQ - 1)] = v;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    padq_w = w + 1;
}
static int  pad_send_joy(int st_port, uint8_t state, uint8_t pad_buttons)
{
    padq_put(0x01000000u | ((uint32_t)(pad_buttons & 0x1F) << 16) | ((uint32_t)st_port << 8) | state);
    return 1;
}
static void pad_send_key(uint8_t sc, int down) { padq_put(0x02000000u | ((uint32_t)(down != 0) << 8) | sc); }
static int  pad_standalone(void) { return 0; }
static void padq_drain(void)                   /* bus thread */
{
    while (padq_r != padq_w) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t v = padq[padq_r & (PADQ - 1)];
        padq_r++;
        const unsigned kind = v >> 24;
        if (kind == 1)      { ilog_put('P', (v >> 8) & 1, (uint8_t)v);
                              stbox_joypad_event((v >> 8) & 1, (uint8_t)v, (v >> 16) & 0x1F); }
        else if (kind == 3) key_in((uint8_t)v);           /* USB/BT keyboard: as the real one, hotkeys too */
        else if (kind == 4) { ilog_put('M', (uint8_t)v, (uint8_t)(v >> 8));
                              stbox_mouse_rel((int8_t)(v & 0xFF), (int8_t)((v >> 8) & 0xFF), (v >> 16) & 3); }
        else                { ilog_put('S', (uint8_t)v, (v >> 8) & 1); stbox_key_event((uint8_t)v, (v >> 8) & 1); }
    }
}

static volatile int g_pad_stop;
static volatile int g_n_kbd, g_n_mouse, g_n_pad;   /* attached, for PSCTRL      */
static int g_pads;                          /* gamepads wanted (psctrl.cfg `usb`), below */
static void *pad_thread(void *arg)
{
    (void)arg;
    cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(1, &cs);
    sched_setaffinity(0, sizeof cs, &cs);
    static const joy_usb_emit_hooks h = {
        .send_joy = pad_send_joy, .send_key = pad_send_key, .standalone = pad_standalone,
    };
    JOY_USB_enabled = true;
    joy_usb_set_hooks(&h);
    /* kind: 1 gamepad (joy_usb), 2 keyboard, 4 mouse - a combo receiver
     * can be keyboard and mouse at once */
    struct { int fd, pad, kind; char node[32]; } dev[16];
    int mdx = 0, mdy = 0, mbut = 0, msent = 0, mdirty = 0;
    int nd = 0;
    uint64_t next_scan = 0;
    while (!g_pad_stop) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
        if (now >= next_scan) {                 /* hotplug: look once a second */
            next_scan = now + 1000;
            DIR *d = opendir("/dev/input");
            struct dirent *de;
            while (d && (de = readdir(d)) && nd < 16) {
                if (strncmp(de->d_name, "event", 5)) continue;
                char path[32];
                snprintf(path, sizeof path, "/dev/input/%.20s", de->d_name);
                int have = 0;
                for (int i = 0; i < nd; i++) if (!strcmp(dev[i].node, path)) have = 1;
                if (have) continue;
                int fd = open(path, O_RDONLY | O_NONBLOCK);
                if (fd < 0) continue;
                unsigned long ev[(EV_MAX / (8 * sizeof(long))) + 1] = {0};
                unsigned long key[(KEY_MAX / (8 * sizeof(long))) + 1] = {0};
                unsigned long ab[(ABS_MAX / (8 * sizeof(long))) + 1] = {0};
                ioctl(fd, EVIOCGBIT(0, sizeof ev), ev);
                ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key);
                ioctl(fd, EVIOCGBIT(EV_ABS, sizeof ab), ab);
                unsigned long rl[(REL_MAX / (8 * sizeof(long))) + 1] = {0};
                ioctl(fd, EVIOCGBIT(EV_REL, sizeof rl), rl);
#define HASB(a, b) (((a)[(b) / (8 * sizeof(long))] >> ((b) % (8 * sizeof(long)))) & 1)
                int pad = -1, kind = 0;
                char name[64] = "?";
                ioctl(fd, EVIOCGNAME(sizeof name), name);
                if (joy_usb_is_gamepad(ev, key, ab)) {
                    if (g_pads) pad = joy_usb_dev_open(fd, name);
                    if (pad >= 0) kind = 1;
                } else {
                    if (HASB(ev, EV_KEY) && HASB(key, KEY_A) && HASB(key, KEY_SPACE) && HASB(key, KEY_ENTER)) kind |= 2;
                    if (HASB(ev, EV_REL) && HASB(rl, REL_X) && HASB(rl, REL_Y) && HASB(key, BTN_LEFT)) kind |= 4;
                }
#undef HASB
                if (!kind) { close(fd); continue; }
                if (kind == 1)
                    printf("[METAL] gamepad %d: %s (%s) = ST joystick %d\n", pad, name, path, pad == 0 ? 1 : 0);
                else {
                    /* keys and motion go to the ST only, not the Pi's console */
                    ioctl(fd, EVIOCGRAB, (void *)1L);
                    printf("[METAL] %s%s%s: %s (%s)\n", kind & 2 ? "keyboard" : "", kind == 6 ? " + " : "",
                           kind & 4 ? "mouse" : "", name, path);
                }
                dev[nd].fd = fd; dev[nd].pad = pad; dev[nd].kind = kind;
                snprintf(dev[nd].node, sizeof dev[nd].node, "%s", path);
                nd++;
            }
            if (d) closedir(d);
        }
        {
            int k = 0, m = 0, p = 0;
            for (int i = 0; i < nd; i++) { k += !!(dev[i].kind & 2); m += !!(dev[i].kind & 4); p += dev[i].kind == 1; }
            g_n_kbd = k; g_n_mouse = m; g_n_pad = p;
        }
        struct pollfd pf[16];
        for (int i = 0; i < nd; i++) { pf[i].fd = dev[i].fd; pf[i].events = POLLIN; }
        poll(pf, (nfds_t)nd, 10);
        for (int i = 0; i < nd; i++) {
            struct input_event e;
            for (;;) {
                ssize_t r = read(dev[i].fd, &e, sizeof e);
                if (r == (ssize_t)sizeof e) {
                    if (dev[i].kind == 1) { joy_usb_handle_event(dev[i].pad, &e); continue; }
                    if (e.type == EV_KEY && e.value != 2) {           /* 2 = autorepeat: the ST repeats itself */
                        const int down = e.value != 0;
                        if (e.code == BTN_LEFT)  { mbut = down ? (mbut | 2) : (mbut & ~2); mdirty = 1; }
                        else if (e.code == BTN_RIGHT) { mbut = down ? (mbut | 1) : (mbut & ~1); mdirty = 1; }
                        else if (e.code <= KEY_MAX && st_scan[e.code] != ST_NONE)
                            padq_put(0x03000000u | (down ? 0 : 0x80) | st_scan[e.code]);
                    } else if (e.type == EV_REL) {
                        if (e.code == REL_X) { mdx += e.value; mdirty = 1; }
                        else if (e.code == REL_Y) { mdy += e.value; mdirty = 1; }
                    } else if (e.type == EV_SYN && mdirty) {
                        /* one IKBD packet moves at most 127 each way */
                        do {
                            const int sx = mdx > 127 ? 127 : mdx < -127 ? -127 : mdx;
                            const int sy = mdy > 127 ? 127 : mdy < -127 ? -127 : mdy;
                            if (!sx && !sy && mbut == msent) break;
                            padq_put(0x04000000u | ((uint32_t)mbut << 16) | ((uint32_t)(uint8_t)sy << 8) | (uint8_t)sx);
                            mdx -= sx; mdy -= sy; msent = mbut;
                        } while (mdx || mdy);
                        mdirty = 0;
                    }
                    continue;
                }
                if (r < 0 && errno == EAGAIN) break;
                if (dev[i].kind == 1) {
                    printf("[METAL] gamepad %d gone\n", dev[i].pad);
                    joy_usb_dev_close(dev[i].pad);
                } else
                    printf("[METAL] %s gone (%s)\n", dev[i].kind & 2 ? "keyboard" : "mouse", dev[i].node);
                close(dev[i].fd);
                dev[i] = dev[--nd];
                i--;
                break;
            }
        }
        joy_usb_tick();
    }
    return NULL;
}

/* ---- the reporter (core 0: printf stays off the bus core) ------------- */
/* A double bus fault: everything needed to find out why, in one go -
 * the fault addresses, the head of the exception burst that led to it
 * (registers, stack, the 512 instructions before its first exception),
 * the instructions before the halt, and the whole of the box's RAM in
 * stboxmetal-halt-N.ram (raw, $000000 up) beside the log. */
static int g_ide_on, g_acsi_on;               /* hard disks, below */
void ide_dump_stats(void);                     /* IDE.c */
static const char *g_dis_tag = "[HALT]";       /* m_dis / m_pcs line prefix */
static void m_dis(uint32_t pc)
{
    char buf[128];
    pc &= 0xFFFFFF;
    m68k_disassemble(buf, pc, M68K_CPU_TYPE_68000);
    printf("%s     %06X  %s\n", g_dis_tag, pc, buf);
}
static void m_pcs(const uint32_t *pcs, int n)
{
    /* runs of a loop collapse: an address seen in the last 16 is not repeated */
    int skipped = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = i - 1; j >= 0 && j >= i - 16; j--) if (pcs[j] == pcs[i]) { dup = 1; break; }
        if (dup) { skipped++; continue; }
        if (skipped) { printf("%s       (%d repeats of the lines above)\n", g_dis_tag, skipped); skipped = 0; }
        m_dis(pcs[i]);
    }
    if (skipped) printf("%s       (%d repeats of the lines above)\n", g_dis_tag, skipped);
}
static void m_exc(const char *tag, const stbox_exc_info_t *e)
{
    printf("%s   %s vec%u at pc %06X (next %06X) sr %04X sp %06X d0 %08X a0 %06X a1 %06X a6 %06X cyc %llu",
           g_dis_tag, tag, e->vector, e->ppc, e->pc, e->sr, e->sp, e->d0, e->a0, e->a1, e->a6,
           (unsigned long long)e->cycles);
    if (e->vector == 2) printf(" fault $%06X", e->addr);
    printf("\n%s     stack:", g_dis_tag);
    for (int i = 0; i < 8; i++) printf(" %08X", e->stack[i]);
    printf("\n");
}
static void m_halt_report(void)
{
    static int nh;
    const stbox_halt_info_t *h = &stbox_halt_info;
    printf("[HALT] guest HALTED (double bus fault) at pc %06X (next %06X), sr %04X, sp %06X:"
           " first fault $%06X, second $%06X\n", h->ppc, h->pc, h->sr, h->sp, h->fault1, h->fault2);
    printf("[HALT] exceptions taken %u; the burst that led here started at exception %u:\n",
           stbox_exc_count, stbox_exc_head_at);
    printf("[HALT]   the %d instructions before its first exception (oldest first):\n", STBOX_HEAD_PCS);
    m_pcs(stbox_exc_head_pcs, STBOX_HEAD_PCS);
    for (unsigned i = 0; i < stbox_exc_head_n; i++) m_exc("burst", &stbox_exc_head[i]);
    printf("[HALT]   the last exceptions:\n");
    for (int i = STBOX_EXC_RING; i > 0; i--)
        if (stbox_exc_count >= (unsigned)i)
            m_exc("last", &stbox_exc_ring[(stbox_exc_count - i) & (STBOX_EXC_RING - 1)]);
    printf("[HALT]   the 256 instructions before the halt:\n");
    {
        static uint32_t last[256];
        const unsigned idx = stbox_pc_ring_idx;
        for (int i = 0; i < 256; i++) last[i] = stbox_pc_ring[(idx - 256 + i) & (STBOX_PC_RING - 1)];
        m_pcs(last, 256);
    }
    if (g_ide_on) { fflush(stdout); ide_dump_stats(); }
    char fn[64];
    snprintf(fn, sizeof fn, "stboxmetal-halt-%d.ram", ++nh);
    FILE *f = fopen(fn, "wb");
    if (f) { fwrite(stbox_shared.ram, 1, g_ram_bytes, f); fclose(f); }
    printf("[HALT] RAM ($000000-$%06X) written to %s%s\n", g_ram_bytes - 1, fn, f ? "" : " - FAILED");
    printf("[METAL] guest HALTED (double bus fault) at pc %06X: Ctrl+Alt+Undo to restart\n", h->ppc);
}

/* ---- a box that stopped: no timed write and no RAM change for 5 s -------
 * (Defender on the 3A+ froze ~15 s into its attract mode: no halt, no
 * exception, the box still slicing.) Where the CPU is going round, its
 * registers, the MFP's interrupt state and a RAM dump, once per stall. */
static void m_stall_report(int sec, const char *T)
{
    static int ns;
    g_dis_tag = T;
    const unsigned idx = stbox_pc_ring_idx;
    const uint32_t pc = m68k_get_reg(NULL, M68K_REG_PC), sr = m68k_get_reg(NULL, M68K_REG_SR);
    printf("%s %dm%02ds: %s pc %06X sr %04X (int mask %u), %u instructions since the last report\n",
           T, sec / 60, sec % 60,
           strcmp(T, "[STALL]") ? "where the guest is (Ctrl+Alt+Help):" :
           "the guest has made no video write and changed no RAM for 5 s - not halted;",
           pc & 0xFFFFFF, sr, (sr >> 8) & 7, idx - ns);
    printf("%s   d0-d7:", T);
    for (int r = M68K_REG_D0; r <= M68K_REG_D7; r++) printf(" %08X", m68k_get_reg(NULL, r));
    printf("\n%s   a0-a7:", T);
    for (int r = M68K_REG_A0; r <= M68K_REG_A7; r++) printf(" %08X", m68k_get_reg(NULL, r));
    printf(" usp %08X\n", m68k_get_reg(NULL, M68K_REG_USP));
    /* the loop: distinct PCs among the last 4096, with how often each ran */
    {
        enum { NPC = 48 };
        uint32_t u[NPC]; unsigned c[NPC]; int nu = 0, more = 0;
        for (unsigned i = idx - 4096; i != idx; i++) {
            const uint32_t q = stbox_pc_ring[i & (STBOX_PC_RING - 1)] & 0xFFFFFF;
            int k = 0;
            while (k < nu && u[k] != q) k++;
            if (k < nu) c[k]++;
            else if (nu < NPC) { u[nu] = q; c[nu] = 1; nu++; }
            else more++;
        }
        for (int a = 1; a < nu; a++)              /* by address */
            for (int b = a; b > 0 && u[b - 1] > u[b]; b--) {
                uint32_t t = u[b]; u[b] = u[b - 1]; u[b - 1] = t;
                unsigned tc = c[b]; c[b] = c[b - 1]; c[b - 1] = tc;
            }
        printf("%s   the last 4096 instructions ran at %d addresses%s:\n", T, nu, more ? " (and more)" : "");
        for (int k = 0; k < nu; k++) {
            char buf[128];
            m68k_disassemble(buf, u[k], M68K_CPU_TYPE_68000);
            printf("%s     %06X %5u x  %s\n", T, u[k], c[k], buf);
        }
    }
    printf("%s   MFP gpip..vr:", T);
    for (uint32_t a = 0xFFFA01; a <= 0xFFFA17; a += 2) printf(" %02X", stbox_bus_r8(a));
    printf("  tacr..tcdcr:");
    for (uint32_t a = 0xFFFA19; a <= 0xFFFA1D; a += 2) printf(" %02X", stbox_bus_r8(a));
    printf("  acia kbd %02X midi %02X\n", stbox_bus_r8(0xFFFC00), stbox_bus_r8(0xFFFC04));
    printf("%s   the 256 instructions before now:\n", T);
    {
        static uint32_t last[256];
        for (int i = 0; i < 256; i++) last[i] = stbox_pc_ring[(idx - 256 + i) & (STBOX_PC_RING - 1)];
        m_pcs(last, 256);
    }
    printf("%s   the last exceptions:\n", T);
    for (int i = STBOX_EXC_RING; i > 0; i--)
        if (stbox_exc_count >= (unsigned)i)
            m_exc("last", &stbox_exc_ring[(stbox_exc_count - i) & (STBOX_EXC_RING - 1)]);
    char fn[64];
    static int nf;
    snprintf(fn, sizeof fn, strcmp(T, "[STALL]") ? "stboxmetal-where-%d.ram" : "stboxmetal-stall-%d.ram", ++nf);
    FILE *f = fopen(fn, "wb");
    if (f) { fwrite(stbox_shared.ram, 1, g_ram_bytes, f); fclose(f); }
    printf("%s   RAM ($000000-$%06X) written to %s%s\n", T, g_ram_bytes - 1, fn, f ? "" : " - FAILED");
    ns = idx;
    g_dis_tag = "[HALT]";
}

/* the frame capture, written out by the reporter thread */
#include "stbox_render.h"
static const char *m_reg(uint32_t a)
{
    static char b[16];
    if (a >= 0xFF8240 && a < 0xFF8260) { snprintf(b, sizeof b, "col%u", (a - 0xFF8240) / 2); return b; }
    switch (a) {
        case 0xFF820A: return "sync";  case 0xFF8260: return "rez";
        case 0xFF8201: return "vbhi";  case 0xFF8203: return "vbmid";
        case 0xFF8800: return "ymsel"; case 0xFF8802: return "ymdat";
    }
    snprintf(b, sizeof b, "%06X", a);
    return b;
}
/* the box's access watch (stbox.c): every access with address bits
 * 24-31 set, the TOS fast-RAM variables ($5A0-$5AB) and every bus error,
 * printed as [WATCH] lines - at most 3000 in all, so a guest that faults
 * in a loop does not flood the console */
/* a polling loop's repeats are counted on its entry (stbox.c): (xN).
 * The newest entry may still be counting, so it waits for the next
 * report - or for the end (all = 1). */
static unsigned watch_seen, watch_printed, watch_said_over;
static void watch_print_n(int all)
{
    unsigned kept = stbox_accw_n;
    const unsigned total = stbox_accw_total;
    if (!all && kept) kept--;                  /* the newest may still count */
    for (; watch_seen < kept && watch_printed < 12000; watch_seen++, watch_printed++) {
        const stbox_accw_t e = stbox_accw_ring[watch_seen];
        char x[24] = "";
        if (e.rep > 1) snprintf(x, sizeof x, "  (x%u)", e.rep);
        if (e.kind == 'B')
            printf("[WATCH] f%u pc $%06X bus error at $%06X%s\n", e.frame, e.pc, e.addr, x);
        else if (e.kind == 'T')
            printf("[WATCH] f%u pc $%06X GEMDOS Maddalt($%08X, %u bytes = %u MB)%s\n", e.frame, e.pc,
                   e.addr, e.val, e.val >> 20, x);
        else
            printf("[WATCH] f%u pc $%06X %s.%c $%08X = $%0*X%s\n", e.frame, e.pc,
                   e.kind == 'w' ? "write" : "read ", "?bw?l"[e.size <= 4 ? e.size : 0],
                   e.addr, e.size * 2, e.val, x);
    }
    if (all && stbox_snap.taken) {
        const stbox_snap_t *z = &stbox_snap;
        printf("[MADDALT] f%u at the first Maddalt: SR %04X USP %06X\n", z->frame, z->sr & 0xFFFF, z->usp);
        printf("[MADDALT]   D0-D7 %08X %08X %08X %08X %08X %08X %08X %08X\n",
               z->d[0], z->d[1], z->d[2], z->d[3], z->d[4], z->d[5], z->d[6], z->d[7]);
        printf("[MADDALT]   A0-A7 %08X %08X %08X %08X %08X %08X %08X %08X\n",
               z->a[0], z->a[1], z->a[2], z->a[3], z->a[4], z->a[5], z->a[6], z->a[7]);
        printf("[MADDALT]   code copied $%06X-$%06X; the %d instructions before it (a loop shown once):\n",
               z->base, z->base + z->len, STBOX_SNAP_PCS);
        const char *tag = g_dis_tag;
        g_dis_tag = "[MADDALT]";
        stbox_dasm_snap = 1;
        m_pcs(z->pcs, STBOX_SNAP_PCS);
        stbox_dasm_snap = 0;
        g_dis_tag = tag;
    }
    if (all && total != watch_said_over) {
        printf("[WATCH] %u accesses seen, %u kept (a code site past %d is counted only), %u lines printed\n",
               total, stbox_accw_n, 24, watch_printed);
        watch_said_over = total;
    }
}
static void watch_print(void) { watch_print_n(0); }

static unsigned ilog_seen;
static void ilog_r_skip(void) { ilog_seen = ilog_w; }
static void ilog_print(void)
{
    unsigned seen = ilog_seen;
    const unsigned n = ilog_w;
    if (n == seen) return;
    if (n - seen > ILOG) seen = n - ILOG;
    char line[600]; int L = 0;
    for (; seen != n; seen++) {
        const ilog_t e = ilog[seen & (ILOG - 1)];
        char it[40];
        switch (e.kind) {
        case 'P': snprintf(it, sizeof it, " %u.%03u pad>j%u=%02X", e.ms / 1000, e.ms % 1000, e.a, e.b); break;
        case 'S': snprintf(it, sizeof it, " %u.%03u start>space%s", e.ms / 1000, e.ms % 1000, e.b ? "dn" : "up"); break;
        case 'J': snprintf(it, sizeof it, " %u.%03u ikbd>j%u=%02X", e.ms / 1000, e.ms % 1000, e.a, e.b); break;
        case 'K': snprintf(it, sizeof it, " %u.%03u key%02X", e.ms / 1000, e.ms % 1000, e.a); break;
        case 'M': snprintf(it, sizeof it, " %u.%03u mouse%+d,%+d", e.ms / 1000, e.ms % 1000, (int8_t)e.a, (int8_t)e.b); break;
        case 'C': snprintf(it, sizeof it, " %u.%03u guest-cmd%02X", e.ms / 1000, e.ms % 1000, e.a); break;
        default:  snprintf(it, sizeof it, " %u.%03u to-ikbd%02X", e.ms / 1000, e.ms % 1000, e.a); break;
        }
        const int il = (int)strlen(it);
        if (L + il > 160) { printf("[INPUT]%s\n", line); L = 0; }
        memcpy(line + L, it, (size_t)il + 1); L += il;
    }
    if (L) printf("[INPUT]%s\n", line);
    ilog_seen = seen;
}
static void input_state(const char *tag)
{
    uint32_t o[14];
    stbox_input_snapshot(o);
    printf("%s box IKBD: joy0 %02X joy1 %02X (last sent %02X %02X), joystick events %s, mouse %s%s,"
           " fifo %u, fifo drops %u, ring drops %u, packets %u/%u, ACIA rx irq %s, fire-as-RMB %u\n",
           tag, o[0], o[1], o[2], o[3], o[4] ? "on" : "off",
           o[5] == 0 ? "rel" : o[5] == 1 ? "abs" : o[5] == 2 ? "keys" : "off", o[6] ? " (both)" : "",
           o[7], o[8], o[9], o[10], o[11], (o[12] & 0x80) ? "on" : "off", o[13]);
    for (int i = 0; i < 2; i++) {
        char b[256];
        joy_usb_describe(i, b, sizeof b);
        printf("%s %s\n", tag, b);
    }
}

/* bus thread, once a capture's writes are all out: what the real Shifter
 * is pointed at, and whether the real RAM there holds what the box has
 * (16000 word reads, ~20 ms - a one-off, the next frame's writes wait) */
static void fc_readback(void)
{
    FC.box_base  = (stbox_bus_r8(0xFF8201) << 16) | (stbox_bus_r8(0xFF8203) << 8);
    FC.real_base = (ps_read_8(0xFF8201) << 16) | (ps_read_8(0xFF8203) << 8);
    FC.diff_words = FC.diff_dirty = FC.nfirst = 0;
    const uint32_t b = FC.box_base;
    for (unsigned i = 0; i < 16000; i++) {
        const uint32_t a = b + 2 * i;
        if (a + 1 >= g_ram_bytes) { FC.real_scr[i] = 0; continue; }
        const uint16_t r = ps_read_16(a);
        FC.real_scr[i] = r;
        const uint16_t x = (uint16_t)((stbox_shared.ram[a] << 8) | stbox_shared.ram[a + 1]);
        if (r != x) {
            FC.diff_words++;
            if (g_dirty[a >> 8] & (1ull << ((a >> 2) & 63))) FC.diff_dirty++;
            if (FC.nfirst < 8) FC.first_diff[FC.nfirst++] = a;
        }
    }
}
static void fc_report(void)
{
    /* where the CPU is going round, as a stall report has it: a capture
     * taken while the machine seems to wait shows what it waits on */
    m_stall_report(0, "[WHERE]");
    FC.n++;
    unsigned stale_lines = 0, stale_longs = 0, late = 0;
    for (unsigned i = 0; i < FC.nl; i++) if (FC.l[i].stale > 0) { stale_lines++; stale_longs += FC.l[i].stale; }
    for (unsigned i = 0; i < FC.nw; i++) if (FC.w[i].late_ns > 1000) late++;
    {
        char tag[24]; snprintf(tag, sizeof tag, "[FRAME %d]", FC.n);
        input_state(tag);
    }
    printf("[FRAME %d] box frame %u: %u displayed lines, %u of them showed RAM not yet copied (%u longs);"
           " %u timed writes, %u over 1 us late\n", FC.n, FC.frame, FC.nl, stale_lines, stale_longs, FC.nw, late);
    printf("[FRAME %d] video base: box $%06X, real Shifter $%06X%s\n", FC.n, FC.box_base, FC.real_base,
           FC.box_base == FC.real_base ? "" : "  <- DIFFERENT: the real ST shows another buffer");
    printf("[FRAME %d] real RAM at the box's screen: %u of 16000 words differ from the box's (%u of them still"
           " waiting to be copied)", FC.n, FC.diff_words, FC.diff_dirty);
    for (unsigned i = 0; i < FC.nfirst; i++) {
        const uint32_t a = FC.first_diff[i];
        printf("%s $%06X real %04X box %04X", i ? "," : "; first:", a, FC.real_scr[(a - FC.box_base) / 2],
               (stbox_shared.ram[a] << 8) | stbox_shared.ram[a + 1]);
    }
    printf("\n");
    {
        char fn[64]; snprintf(fn, sizeof fn, "stboxmetal-frame-%d-real.scr", FC.n);
        FILE *f = fopen(fn, "wb");
        if (f) {
            for (unsigned i = 0; i < 16000; i++) { fputc(FC.real_scr[i] >> 8, f); fputc(FC.real_scr[i] & 0xFF, f); }
            fclose(f);
        }
        printf("[FRAME %d] the real ST's 32000 bytes there written to %s%s\n", FC.n, fn, f ? "" : " - FAILED");
    }
    {   /* the box's whole RAM: the picture's source, the code that drew it */
        char fn[64]; snprintf(fn, sizeof fn, "stboxmetal-frame-%d.ram", FC.n);
        FILE *f = fopen(fn, "wb");
        if (f) { fwrite(stbox_shared.ram, 1, g_ram_bytes, f); fclose(f); }
        printf("[FRAME %d] the box's RAM ($000000-$%06X) written to %s%s\n", FC.n, g_ram_bytes - 1, fn,
               f ? "" : " - FAILED");
    }
    printf("[FRAME %d] line bytes vcnt   stale | writes on the line: cycle reg=value +late_ns (b = in a burst) @pc\n", FC.n);
    unsigned wi = 0;
    for (unsigned i = 0; i < FC.nl || wi < FC.nw; ) {
        /* writes before this line (borders, lines without DE) get their own rows */
        const unsigned ln = i < FC.nl ? FC.l[i].line : 9999;
        if (wi < FC.nw && FC.w[wi].line < ln) {
            const unsigned wl = FC.w[wi].line;
            printf("[FRAME %d] %4u      -        - |", FC.n, wl);
            for (; wi < FC.nw && FC.w[wi].line == wl; wi++)
                printf(" %d %s=%X +%d%s @%06X", FC.w[wi].lcyc, m_reg(FC.w[wi].a), FC.w[wi].v, FC.w[wi].late_ns,
                       FC.w[wi].burst ? "b" : "", FC.w[wi].pc);
            printf("\n");
            continue;
        }
        if (i >= FC.nl) break;
        const cl_t *c = &FC.l[i++];
        printf("[FRAME %d] %4u %5u %06X %5d |", FC.n, c->line, c->bytes, c->vcnt, c->stale);
        for (; wi < FC.nw && FC.w[wi].line == c->line; wi++)
            printf(" %d %s=%X +%d%s @%06X", FC.w[wi].lcyc, m_reg(FC.w[wi].a), FC.w[wi].v, FC.w[wi].late_ns,
                   FC.w[wi].burst ? "b" : "", FC.w[wi].pc);
        printf("\n");
    }
    if (FC.have_pic) {
        static uint32_t px[1024 * 512];
        int w = 0, h = 0;
        stbox_render_set_view(24, 384);              /* borders too */
        if (stbox_render_cap(&FC.pic, 0, px, 1024, &w, &h)) {
            char fn[64];
            snprintf(fn, sizeof fn, "stboxmetal-frame-%d.ppm", FC.n);
            FILE *f = fopen(fn, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", w, h);
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        const uint32_t v = px[(size_t)y * 1024 + x];
                        fputc((v >> 16) & 255, f); fputc((v >> 8) & 255, f); fputc(v & 255, f);
                    }
                fclose(f);
            }
            printf("[FRAME %d] the box's own picture of it (%dx%d, row 0 = line %u): %s%s\n", FC.n, w, h,
                   FC.pic.first_line, fn, f ? "" : " - FAILED");
        }
    }
    FC.state = 0;
}

/* ---- HDMI mirror ---------------------------------------------------------
 * The box's own picture of every frame, on the Pi's HDMI, beside the real
 * ST's monitor. Core 3 already captures each frame line by line as its
 * GLUE drew it (stbox.h, SCANLINE CAPTURE: borders opened, raster splits,
 * colour changes at their pixel - all exact, whatever the bus could carry
 * to the real ST); this thread draws the newest one (stbox_render.c, the
 * monitor's view: side borders and overscan shown) and puts it on a DRM
 * plane with the emulator's presenter (et4000_drm.c), scaled by the HVS.
 * On core 2, never the bus core. No display connected: one line, off.
 * native_hdmi false (the emulator's key) / --hdmi off: the Pi's screen is
 * left as it is. */
static int g_hdmi = 1;
static volatile int g_hdmi_stop;
static volatile int g_hdmi_up;                 /* the mirror is showing      */

/* ---- PSCTRL's Pi figures (PSINFO's Pi page) ---------------------------- */
/* The box asks on the bus thread, which must not touch a file: it gets the
 * last sample. The sampler reads the sensors only while something is asking
 * (within the last 3 s), so a game never has it running beside it. */
static struct psctrl_host g_host;
static volatile uint32_t g_host_asked;         /* bumped by every question   */

static uint32_t m_psctrl_host(uint32_t index)
{
    uint32_t hz, line, w;

    g_host_asked++;
    switch (index) {
    case PS_HDMI_HZ_X100: case PS_HDMI_HSYNC_HZ: case PS_HDMI_SIZE:
        if (!g_hdmi_up || !drmpres_mode_sync(&hz, &line)) return 0;
        return index == PS_HDMI_HZ_X100 ? hz : index == PS_HDMI_HSYNC_HZ ? line :
               drmpres_mode_w() << 16 | drmpres_mode_h();
    case PS_HOST_INPUT:                        /* kbd_usb_input_word()'s bits */
        w = 1 | 255u << 8;                     /* age of the last event: not kept */
        if (g_n_kbd)   w |= 2;
        if (g_n_mouse) w |= 4;
        if (M.acia_in > M.acia_zero) w |= 8;   /* real bytes from the ST's IKBD */
        if (g_n_pad)   w |= 16;
        return w;
    }
    return psctrl_host_getint(&g_host, index);
}

static void *host_thread(void *arg)
{
    (void)arg;
    cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(0, &cs);
    sched_setaffinity(0, sizeof cs, &cs);
    uint32_t seen = g_host_asked;
    int left = 1;                              /* one sample before anyone asks */
    for (int n = 0; ; usleep(500000)) {
        if (g_host_asked != seen) { seen = g_host_asked; left = 6; }
        if (!left) { n = 0; continue; }
        left--;
        psctrl_host_sample(&g_host);
        if ((n++ & 3) == 0) psctrl_host_sample_net(&g_host);
    }
    return NULL;
}
static volatile unsigned g_hdmi_shown, g_hdmi_skip, g_hdmi_render_max_us;
static void *hdmi_thread(void *arg)
{
    (void)arg;
    cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(2, &cs);
    sched_setaffinity(0, sizeof cs, &cs);
    if (drmpres_open() != 0) {
        printf("[METAL] HDMI: no display to mirror to - mirror off\n");
        return NULL;
    }
    drmpres_set_source_kind(DRMPRES_SRC_ST);
    g_hdmi_up = 1;
    printf("[METAL] HDMI mirror on, %ux%u\n", drmpres_mode_w(), drmpres_mode_h());
    /* The panel follows the ST's frame rate: every second the box's frames
     * are counted against the Pi's clock; when the ST settles on a
     * different rate (50 Hz PAL, 60 Hz, 71 Hz mono - a game switching
     * for good, not a border trick's few cycles) the panel moves to the
     * mode nearest it and its pixel clock is trimmed to the real ST's
     * exact rate (the beam lock's cycle time x the frame's cycles), so no
     * frame is dropped or doubled. 71 Hz has no HDMI mode: left as is. */
    uint64_t rt0 = ticks();
    uint32_t rf0 = stbox_shared.frame;
    int cls = 0, cand = 0, cand_n = 0;
    static uint32_t px[768 * STBOX_CAP_ROWS];
    stbox_render_set_view(24, 384);
    uint32_t last = (uint32_t)-1;
    unsigned shown = 0;
    while (!g_hdmi_stop) {
        const uint32_t fr = stbox_shared.frame, idx = stbox_shared.cap_idx;
        if (fr == last || idx >= STBOX_CAP_BUFS) { usleep(1000); continue; }
        if (last != (uint32_t)-1 && fr - last > 1) g_hdmi_skip += fr - last - 1;   /* box frames never drawn */
        last = fr;
        const uint64_t r0 = ticks();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        int w = 0, h = 0;
        if (!stbox_render_cap(&stbox_cap[idx], stbox_shared.ste, px, 768, &w, &h) || w <= 0 || h <= 0) continue;
        /* square-pixel shape: a low-res pixel is one unit wide (medium
         * draws two per unit), lines one unit high; mono 640 x 400 */
        if (stbox_cap[idx].mono) drmpres_set_shape((uint32_t)w, (uint32_t)h);
        else drmpres_set_shape(384, (uint32_t)h);
        if (drmpres_set_source((uint32_t)w, (uint32_t)h) != 0) continue;
        uint8_t *bb = drmpres_backbuffer();
        const uint32_t pitch = drmpres_src_pitch();
        if (!bb) continue;
        for (int y = 0; y < h; y++)
            memcpy(bb + (size_t)y * pitch, px + (size_t)y * 768, (size_t)w * 4);
        drmpres_flip();
        shown++;
        {
            const uint64_t tn = ticks();
            const double dt = (double)(tn - rt0) / HZ;
            if (dt >= 1.0) {
                const double fps = (double)(fr - rf0) / dt;
                rt0 = tn; rf0 = fr;
                const int c = fps > 66.0 ? 71 : fps > 55.0 ? 60 : fps > 40.0 ? 50 : 0;
                if (c && c == cand) cand_n++; else { cand = c; cand_n = 1; }
                if (c && c != cls && cand_n >= 2) {          /* two seconds the same */
                    cls = c;
                    const double cyc = c == 50 ? 160256.0 : c == 60 ? 133604.0 : 112224.0;
                    const double st_hz = HZ / (TPC * cyc);
                    drmpres_match_refresh((double)c);
                    const double got = drmpres_trim_refresh(st_hz);
                    if (got > 0) printf("[METAL] HDMI at the ST's own %.3f Hz\n", got);
                    else printf("[METAL] the ST runs at %.3f Hz; HDMI has no mode within 0.5 %% of it - left as is\n", st_hz);
                }
            }
        }
        g_hdmi_shown = shown;
        {
            const unsigned us = (unsigned)((double)(ticks() - r0) * NSPT / 1000.0);
            if (us > g_hdmi_render_max_us) g_hdmi_render_max_us = us;
        }
    }
    drmpres_close();
    if (g_log) printf("[METAL] HDMI mirror: %u frames shown\n", shown);
    return NULL;
}

static volatile int g_report_stop;
static void *reporter(void *arg)
{
    (void)arg;
    cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(0, &cs);
    sched_setaffinity(0, sizeof cs, &cs);
    uint64_t lw = 0, lf = 0, lfr = 0;
    for (int sec = 5; !g_report_stop; sec += 5) {
        for (int i = 0; i < 50 && !g_report_stop; i++) {
            usleep(100000);
            if (FC.state == 5) fc_report();
        }
        {   /* the guest stopped doing anything visible: say where, once */
            static uint64_t s_w, s_f; static uint32_t s_fr; static int stalled;
            const int quiet_5s = M.writes == s_w && M.flushed == s_f;
            const int now_st = quiet_5s && stbox_shared.frame - s_fr > 200 && !stbox_core_halted() && sec > 10;
            if (now_st && !stalled) { m_stall_report(sec, "[STALL]"); stalled = 1; }
            else if (!quiet_5s && stalled) { printf("[STALL] %dm%02ds: the guest is moving again\n", sec / 60, sec % 60); stalled = 0; }
            s_w = M.writes; s_f = M.flushed; s_fr = stbox_shared.frame;
        }
        watch_print();
        if (!g_log) {                     /* quiet: only what needs attention */
            static uint64_t q_rel, q_drop, q_ovr, q_fe, q_zero;
            if (stbox_core_take_halt_report()) m_halt_report();
            {   /* colour writes a line late, dropped: say when it starts and ends */
                static uint64_t pd0, pd_start; static int dropping;
                if (M.pal_drop != pd0 && !dropping) {
                    printf("[METAL] %dm%02ds: more colour changes than the bus keeps up with - dropping the ones"
                           " a line late (a many-colour picture?)\n", sec / 60, sec % 60);
                    dropping = 1; pd_start = pd0;
                } else if (M.pal_drop == pd0 && dropping) {
                    printf("[METAL] %dm%02ds: colour writes caught up (%llu dropped)\n", sec / 60, sec % 60,
                           (unsigned long long)(M.pal_drop - pd_start));
                    dropping = 0;
                }
                pd0 = M.pal_drop;
            }
            char why[200]; int L = 0;
            if (M.relocks != q_rel)
                L += snprintf(why + L, sizeof why - L, " lost the beam and re-locked (%llu so far);",
                              (unsigned long long)M.relocks);
            if (M.q_drop != q_drop)
                L += snprintf(why + L, sizeof why - L, " %llu timed writes dropped (queue full);",
                              (unsigned long long)(M.q_drop - q_drop));
            /* a dead line (framing errors) overruns now and then too:
             * that is noise from the unplugged keyboard, not a lost key */
            if (M.acia_ovr != q_ovr && !(M.acia_fe - q_fe > 100 || M.acia_zero - q_zero > 100))
                L += snprintf(why + L, sizeof why - L, " %llu keyboard bytes lost (ACIA overrun);",
                              (unsigned long long)(M.acia_ovr - q_ovr));
            {   /* said once when it starts and once when it stops: an ST whose
                 * keyboard is unplugged would otherwise say it every 5 s */
                static int dead;
                const int now_dead = M.acia_fe - q_fe > 100 || M.acia_zero - q_zero > 100;
                if (now_dead && !dead)
                    L += snprintf(why + L, sizeof why - L, " the ST keyboard line is dead (%llu framing errors in 5 s) -"
                                  " keyboard unplugged? Its bytes are ignored; USB/Bluetooth keyboards still work;",
                                  (unsigned long long)(M.acia_fe - q_fe));
                else if (!now_dead && dead)
                    L += snprintf(why + L, sizeof why - L, " the ST keyboard line is alive again;");
                else if (!now_dead && (M.acia_fe != q_fe || M.acia_zero != q_zero))
                    L += snprintf(why + L, sizeof why - L, " %llu bad keyboard bytes dropped;",
                                  (unsigned long long)(M.acia_fe - q_fe + M.acia_zero - q_zero));
                dead = now_dead;
            }
            q_fe = M.acia_fe; q_zero = M.acia_zero;
            if (L) printf("[METAL] %dm%02ds:%s\n", sec / 60, sec % 60, why);
            q_rel = M.relocks; q_drop = M.q_drop; q_ovr = M.acia_ovr;
            /* keep the per-interval maxima from growing without bound */
            M.late_max_ns = 0; M.slice_max_ns = 0; M.q_max = 0; M.e_max = 0; M.burst_late_max_ns = 0;
            M.box_ns = M.flush_ns = M.wait_ns = M.write_ns = 0; M.box_behind = 0;
            M.flush_max_ns = M.poll_max_ns = M.probe_max_ns = 0;
            vc_r = vc_w;
            ilog_r_skip();
            continue;
        }
        ilog_print();
        const double n = M.probe_ok ? (double)M.probe_ok : 1.0;
        const double em = M.e_sum / n, sd = sqrt(fmax(0.0, M.e_sq / n - em * em));
        printf("[METAL] %3ds frames %u (+%llu) cps %u | writes +%llu (in bursts %llu, max %.0f ns late, colour runs moved early %llu) others late>1us %llu max %.0f ns, colour dropped %llu, queue max %llu drop %llu"
               " | RAM longs +%llu | lock reads ok %llu rejected %llu late %llu skipped %llu, err sd %.2f max %.1f cyc, relocks %llu"
               " | box %.0f %% (slice max %.0f ns, behind %llu), RAM copy %.0f %%, waiting %.0f %%, writing %.0f %% | IKBD in %llu out %llu ovr %llu fe %llu zero %llu\n",
               sec, stbox_shared.frame, (unsigned long long)(stbox_shared.frame - lfr), stbox_core_cps(),
               (unsigned long long)(M.writes - lw), (unsigned long long)M.burst, M.burst_late_max_ns, (unsigned long long)M.runs_moved,
               (unsigned long long)M.late1us, M.late_max_ns,
               (unsigned long long)M.pal_drop, (unsigned long long)M.q_max, (unsigned long long)M.q_drop,
               (unsigned long long)(M.flushed - lf),
               (unsigned long long)M.probe_ok, (unsigned long long)M.probe_rej,
               (unsigned long long)M.probe_late, (unsigned long long)M.probe_skip,
               sd, M.e_max, (unsigned long long)M.relocks,
               M.box_ns / 5e7, M.slice_max_ns, (unsigned long long)M.box_behind,
               M.flush_ns / 5e7, M.wait_ns / 5e7, M.write_ns / 5e7,
               (unsigned long long)M.acia_in, (unsigned long long)M.acia_out, (unsigned long long)M.acia_ovr,
               (unsigned long long)M.acia_fe, (unsigned long long)M.acia_zero);
        if (M.late1us) {
            printf("[METAL]       late writes came after:");
            for (int i = 0; i < 6; i++)
                if (M.late_by[i]) printf(" %s %llu (longest %.0f ns)", act_name[i],
                                         (unsigned long long)M.late_by[i], M.late_by_ns[i]);
            printf(" | longest RAM copy %.0f ns, IKBD poll %.0f ns, counter read %.0f ns\n",
                   M.flush_max_ns, M.poll_max_ns, M.probe_max_ns);
            M.flush_max_ns = M.poll_max_ns = M.probe_max_ns = 0;
        }
        if (g_vmoved) printf("[METAL]       writes moved off the vertical decision: %llu\n", (unsigned long long)g_vmoved);
        if (stbox_core_take_halt_report()) m_halt_report();
        if (g_hdmi_up) {
            static unsigned h_sh, h_sk, h_dr;
            const unsigned sh = g_hdmi_shown, sk = g_hdmi_skip, dr = drmpres_flips_dropped();
            printf("[METAL]       HDMI: %u frames drawn, %u box frames never drawn, %u drawn but not shown"
                   " (flip pending), longest draw %u us\n", sh - h_sh, sk - h_sk, dr - h_dr, g_hdmi_render_max_us);
            h_sh = sh; h_sk = sk; h_dr = dr; g_hdmi_render_max_us = 0;
        }
        printf("[METAL]       top border: box shut %llu/%llu frames real agrees, box open %llu/%llu"
               " | bottom border (box open): %llu/%llu\n",
               (unsigned long long)M.top_ok[0], (unsigned long long)M.top_n[0],
               (unsigned long long)M.top_ok[1], (unsigned long long)M.top_n[1],
               (unsigned long long)M.bot_ok, (unsigned long long)M.bot_n);
        while (vc_r != vc_w) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const vcase_t *c = &vc[vc_r & (VC - 1)];
            printf("[METAL]   frame %u: real ST differs at line %u (%s border, box %s, box's first displayed line %u):"
                   " real counter %+d bytes into the line, box says %+d\n",
                   c->frame, c->line, c->tag == V_TOP ? "top" : "bottom",
                   (c->tag == V_BOT || c->box_open) ? "open" : "shut", c->first, c->real_off, c->model_off);
            printf("[METAL]     writes:");
            for (int i = 0; i < c->nw; i++)
                printf(" L%d c%d %s=%02X (+%dns)", c->w[i].line, c->w[i].cyc,
                       c->w[i].a == 0x0A ? "sync" : "rez", c->w[i].v, c->w[i].late10 * 10);
            if (!c->nw) printf(" none");
            printf("\n");
            vc_r++;
        }
        lw = M.writes; lf = M.flushed; lfr = stbox_shared.frame;
        M.late_max_ns = 0; M.slice_max_ns = 0; M.q_max = 0; M.e_max = 0; M.burst_late_max_ns = 0;
        M.box_ns = M.flush_ns = M.wait_ns = M.write_ns = 0; M.box_behind = 0;
        if (stbox_exc_count) {
            static unsigned seen;
            const unsigned n = stbox_exc_count;
            if (n - seen > STBOX_EXC_RING) {
                printf("[METAL] guest exceptions: %u in 5 s, the last %d:\n", n - seen, STBOX_EXC_RING);
                seen = n - STBOX_EXC_RING;
            }
            for (; seen != n; seen++) {
                stbox_exc_info_t e = stbox_exc_ring[seen & (STBOX_EXC_RING - 1)];
                if (e.vector == 2)
                    printf("[METAL] guest exception vec2 (bus error at $%06X) at pc %06X (sr %04X)\n",
                           e.addr, e.ppc, e.sr);
                else
                    printf("[METAL] guest exception vec%u at pc %06X (sr %04X)\n", e.vector, e.ppc, e.sr);
            }
        }
    }
    return NULL;
}

/* ---- start / restart ---------------------------------------------------- */
/* (Re)lock to a plain screen and start the box from a cold reset with its
 * frame 0 on the next real frame. */
static int m_start_box(void)
{
    bt_plain_screen();
    ym_silence();
    usleep(60000);
    if (lock(g_log ? 1 : 2) != 0) return -1;
    mq_r = mq_w = 0; g_run_end = 0;
    g_last_abs = 0;
    memset(&P1, 0, sizeof P1);
    memset(PV, 0, sizeof PV);
    v_frame = 0xFFFFFFFFu; xw_n = 0;
    M.case_n[0] = M.case_n[1] = 0;
    P1.frame_seen = 0xFFFFFFFFu;
    long n = (long)floor(((double)ticks() - O) / P) + 2;
    mA0 = 0;
    mT0 = O + (double)n * P;                   /* box cycle 0 = that frame */
    stbox_core_disarm();
    stbox_core_cold_reset_now();               /* its cycle count is 0 now */
    g_synth = 0;
    stbox_core_arm(0, ST_HZ);                  /* 1 synthetic tick = 1 cycle */
    return 0;
}

/* ---- hard disks --------------------------------------------------------- */
/* IDE at $F00000 is platforms/atari/IDE.c and ACSI on the DMA port is
 * platforms/atari/fdd/acsi.c, the emulator's own code; the box decodes
 * the addresses (stbox.c, stbox_ide_* / stbox_acsi) and owns the DMA
 * chip they move data through (stbox_dma_*). Disk I/O runs inside a box
 * slice: a sector from the page cache costs a few us, inside the AHEAD
 * margin; a cold read from the SD card can make the writes after it
 * late, which the late-write report shows as "box slice". */
#include "../IDE.h"
#include "../disk_order.h"
#include "../fdd/acsi.h"
#include "stbox_nf.h"
#include "../psctrl/psctrl_tunables.h"
#include <ctype.h>
void set_hard_drive_image_file_atari(uint8_t index, char *filename);   /* IDE.c */
extern bool IDE_enabled;

int emulator_falcon_tos(void) { return 0; }        /* idedriver.c: never */

uint32_t fdd_dma_base(void)                        { return stbox_dma_addr(); }
void     fdd_dma_base_advance(uint32_t n)          { stbox_dma_advance(n); }
int      fdd_dma_dir_is_write(void)                { return stbox_dma_write_dir(); }
void     fdd_dma_note_ok(int count_zero)           { stbox_dma_count_zero(count_zero); }
void     fdd_dma_copy_to_ram(uint32_t a, const uint8_t *b, uint32_t n) { stbox_dma_to_ram(a, b, n); }
void     fdd_dma_copy_from_ram(uint32_t a, uint8_t *b, uint32_t n)     { stbox_dma_from_ram(a, b, n); }

static uint32_t m_ide_read(uint32_t a, int size)
{
    return size == 1 ? readIDEB(a) : readIDE(a);
}
static void m_ide_write(uint32_t a, uint32_t v, int size)
{
    if (size == 1) writeIDEB(a, v); else writeIDE(a, v);
}
static int m_disk_irq(void)
{
    return (g_ide_on && IDE_intrq_pending()) || (g_acsi_on && acsi_irq_active());
}
/* ---- real ACSI devices on the ST's DMA port ----------------------------
 * The box owns the DMA chip for its floppy and its disk images; a command
 * for any other ID is the real bus's (stbox.c, stbox_racsi). Those run on
 * the real DMA chip, which moves data between the device and the REAL
 * ST-RAM: a write's data is put there first, a read's is copied into the
 * box's RAM when the driver reads the status. All of it inside a box
 * slice, on this thread, like the emulated disks' file I/O. */
#include <time.h>
static double ra_t(void)                     /* seconds, as acsi.c's lines */
{
    static struct timespec t0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!t0.tv_sec && !t0.tv_nsec) t0 = t;
    return (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) * 1e-9;
}
static uint32_t ra_addr;                     /* next byte to copy back    */
static int      ra_read;                     /* the device -> RAM         */
static uint16_t ra_mode;                     /* the real DMA mode         */
static uint32_t ra_end;                      /* where the transfer stops  */

/* PISTORM_FDD_DEBUG=1: the real floppy's commands and status (no fdd images) */
static int fdd_dbg(void)
{
    static int d = -1;
    if (d < 0) { const char *e = getenv("PISTORM_FDD_DEBUG"); d = e && *e && *e != '0'; }
    return d;
}
/* the box's RAM for a transfer into the real RAM, whole longs (an address
 * that is 2 mod 4 left the last word out - 16 Dec, the HxC selector's
 * write at $03354A): all of it for a write; for a read only what the box
 * changed, so no later copy of the box's RAM lands on what the read puts
 * there before it is synced */
static void ra_copy(int read, uint32_t addr, uint16_t count)
{
    const uint8_t *ram = stbox_shared.ram;
    uint32_t lo = addr & ~3u, end = (addr + (uint32_t)count * 512u + 3u) & ~3u;
    if (end > g_ram_bytes) end = g_ram_bytes;
    for (uint32_t o = lo; o < end && o + 3 < g_ram_bytes; o += 4) {
        const uint64_t bit = 1ull << ((o >> 2) & 63);
        if (!read || (g_dirty[o >> 8] & bit))
            ps_write_32(o, ((uint32_t)ram[o] << 24) | ((uint32_t)ram[o + 1] << 16) |
                           ((uint32_t)ram[o + 2] << 8) | ram[o + 3]);
        g_dirty[o >> 8] &= ~bit;
    }
}
static void ra_prep(uint16_t mode, uint32_t addr, uint16_t count)
{
    if (mode & 0x100) ra_copy(0, addr & 0xFFFFFE, count);
}
static void ra_begin(uint16_t mode, uint32_t addr, uint16_t count)
{
    const uint8_t *ram = stbox_shared.ram;
    addr &= 0xFFFFFE;
    ra_addr = addr;
    ra_end = addr + (uint32_t)count * 512u;
    ra_read = !(mode & 0x100);
    if (count) {
        ra_copy(ra_read, addr, count);
        if (fdd_dbg() && !(mode & 0x08) && !ra_read) {
            /* a floppy write: what goes to the drive, and whether the
             * real RAM holds it */
            const uint32_t n = (uint32_t)count * 512u;
            unsigned bad = 0;
            for (uint32_t o = addr; o + 1 < addr + n && o + 1 < g_ram_bytes; o += 2) {
                const uint16_t w = ps_read_16(o);
                if (w != (uint16_t)((ram[o] << 8) | ram[o + 1])) bad++;
            }
            printf("[FDD %8.3f] write data $%06X:", ra_t(), addr);
            for (unsigned i = 0; i < 32 && addr + i < g_ram_bytes; i++) printf(" %02X", ram[addr + i]);
            printf(" | real RAM copy: %s (%u words differ)\n", bad ? "WRONG" : "ok", bad);
        }
    }
    /* the DMA chip as the box has it: address (low byte last read by the
     * chip, so as TOS writes it: low, mid, high), FIFO cleared by a
     * direction toggle, the sector count, then the mode */
    ps_write_8(0xFF860D, addr & 0xFF);
    ps_write_8(0xFF860B, (addr >> 8) & 0xFF);
    ps_write_8(0xFF8609, (addr >> 16) & 0xFF);
    const uint16_t dir = mode & 0x100;
    ps_write_16(0xFF8606, (uint16_t)((dir ^ 0x100) | 0x90));
    ps_write_16(0xFF8606, (uint16_t)(dir | 0x90));
    ps_write_16(0xFF8604, count);
    ps_write_16(0xFF8606, mode);
    ra_mode = mode;
    if (pst_dbg_acsi || (fdd_dbg() && !(mode & 0x08)))
        printf("[%s %8.3f] real bus: %s %u sectors at $%06X (mode $%04X)\n",
               (mode & 0x08) ? "ACSI" : "FDD", ra_t(),
               ra_read ? "read" : "write", count, addr, mode);
}
static void ra_w(uint32_t a, uint32_t v, int size)
{
    if (fdd_dbg() && a == 0xFF8604 && !(ra_mode & 0x18)) {
        static const char *const rn[4] = { "command", "track", "sector", "data" };
        printf("[FDD %8.3f] %s <- $%02X (mode $%04X, real GPIP5 %s)\n", ra_t(),
               rn[(ra_mode >> 1) & 3], v & 0xFF, ra_mode,
               (ps_read_8(0xFFFA01) & 0x20) ? "high" : "LOW");
    }
    if (size == 1) ps_write_8(a, v & 0xFF); else ps_write_16(a, v & 0xFFFF);
    /* the driver setting up its next transfer: copying back starts from
     * the address it gives, up to the count it gives (3 Dec: the address
     * for the next command, written while the last was still ours, was
     * taken for a 35890-byte read and stale real RAM copied over TOS) */
    if (a == 0xFF8609 || a == 0xFF860B || a == 0xFF860D) {
        const int sh = a == 0xFF8609 ? 16 : a == 0xFF860B ? 8 : 0;
        ra_addr = (ra_addr & ~(0xFFu << sh)) | ((v & 0xFF) << sh);
        ra_addr &= 0xFFFFFE;
        ra_end = ra_addr;
    } else if (a == 0xFF8604 && (ra_mode & 0x10)) {
        ra_end = ra_addr + (v & 0xFF) * 512u;    /* the sector count     */
    }
    if (a == 0xFF8606) { ra_mode = (uint16_t)v; ra_read = !(v & 0x100); }
    else if (a == 0xFF8604 && (ra_mode & 0x18) == 0x08) {
        /* a command byte: give the device time to take it before the
         * driver's next look at GPIP5. The box runs ahead of real time,
         * so its driver can poll within a microsecond and see the IRQ of
         * the byte before; the emulator found the same with an RP2040
         * HDC (atari_fdd.c: TOS 2.06 needs 20 us). PISTORM_ACSI_CDB_GAP_US
         * as there, default 20. */
        static int gap = -1;
        if (gap < 0) {
            const char *e = getenv("PISTORM_ACSI_CDB_GAP_US");
            gap = e ? atoi(e) : 20;
            if (gap < 0) gap = 0;
            if (gap > 1000) gap = 1000;
        }
        const uint64_t t0 = ticks();
        while ((double)(ticks() - t0) * NSPT < gap * 1000.0) ;
        if (pst_dbg_acsi) {             /* did the device take it?       */
            const uint64_t t1 = ticks();
            int irq = 0;
            while (!irq && (double)(ticks() - t1) * NSPT < 2e6)   /* 2 ms */
                irq = !(ps_read_8(0xFFFA01) & 0x20);
            printf("[ACSI %8.3f] real bus: byte $%02X (mode $%04X): %s\n", ra_t(), v & 0xFF, ra_mode,
                   irq ? "IRQ" : "no IRQ within 2 ms");
        }
    }
}
static uint32_t ra_r(uint32_t a, int size)
{
    const uint32_t v = size == 1 ? ps_read_8(a) : ps_read_16(a);
    if (pst_dbg_acsi && a == 0xFF8604 && (ra_mode & 0x18) == 0x08)
        printf("[ACSI %8.3f] real bus: status $%02X\n", ra_t(), v & 0xFF);
    if (fdd_dbg() && a == 0xFF8606 && !(ra_mode & 0x08)) {
        static uint32_t lastd = 0x10000;
        if ((v & 0xFFFF) != lastd)
            printf("[FDD %8.3f] DMA status $%04X\n", ra_t(), v & 0xFFFF);
        lastd = v & 0xFFFF;
    }
    if (fdd_dbg() && a == 0xFF8604 && !(ra_mode & 0x18) && !((ra_mode >> 1) & 3)) {
        static uint32_t last = 0x100, reps;            /* polls: once each */
        if ((v & 0xFF) != last) {
            if (reps) printf("[FDD %8.3f]   (x%u)\n", ra_t(), reps + 1);
            printf("[FDD %8.3f] status $%02X\n", ra_t(), v & 0xFF);
            last = v & 0xFF; reps = 0;
        } else reps++;
    }
    return v;
}
static uint32_t ra_sync(void)
{
    const uint32_t now = ((uint32_t)ps_read_8(0xFF8609) << 16) |
                         ((uint32_t)ps_read_8(0xFF860B) << 8) | ps_read_8(0xFF860D);
    uint32_t top = now < ra_end ? now : ra_end;      /* never past the count */
    if (top > g_ram_bytes) top = g_ram_bytes;
    if (ra_read && top > ra_addr) {
        uint8_t *ram = stbox_shared.ram;
        for (uint32_t o = ra_addr; o + 1 < top; o += 2) {
            const uint16_t w = ps_read_16(o);
            ram[o] = (uint8_t)(w >> 8); ram[o + 1] = (uint8_t)w;
        }
        if (pst_dbg_acsi || fdd_dbg()) {
            printf("[DMA %8.3f] real bus: %u bytes read into $%06X", ra_t(), top - ra_addr, ra_addr);
            if (fdd_dbg() && !(ra_mode & 0x08)) {
                printf(":");
                for (uint32_t i = 0; i < 32 && ra_addr + i < top; i++) printf(" %02X", ram[ra_addr + i]);
            }
            printf("\n");
        }
    }
    ra_addr = now;
    return now;
}
static int ra_irq(void) { return !(ps_read_8(0xFFFA01) & 0x20); }
static const stbox_racsi_ops_t m_racsi_ops = { ra_begin, ra_w, ra_r, ra_sync, ra_irq, ra_prep };
static void m_fdd_irq_trace(const char *what, int src, uint8_t ierb, uint8_t imrb,
                            uint8_t iprb, uint8_t isrb, uint32_t pc)
{
    if (!fdd_dbg()) return;
    printf("[FDD %8.3f] %s ($%02X): ch7 IER %d IMR %d IPR %d ISR %d, pc $%06X\n", ra_t(), what, src,
           (ierb >> 7) & 1, (imrb >> 7) & 1, (iprb >> 7) & 1, (isrb >> 7) & 1, pc);
}
static void m_fdd_trace(uint8_t cmd, uint8_t psg7, uint8_t psg14)
{
    if (!fdd_dbg()) return;
    static unsigned seen;
    printf("[FDD %8.3f] cmd $%02X: PSG reg7 $%02X (port A %s), reg14 $%02X (drive %s, side %d), "
           "%u YM write%s played early\n", ra_t(), cmd, psg7, (psg7 & 0x40) ? "out" : "IN",
           psg14, !(psg14 & 2) ? "A" : !(psg14 & 4) ? "B" : "none", (~psg14) & 1,
           g_psg_flushed - seen, g_psg_flushed - seen == 1 ? "" : "s");
    seen = g_psg_flushed;
}

static const stbox_acsi_ops_t m_acsi_ops = {
    acsi_cmd_byte, acsi_status_read, acsi_owns_dma, acsi_residual_count,
    acsi_release, acsi_dma_fifo_reset,
};

/* TOS's cold-boot memory test and hard-disk spin-up wait, and the 2.06
 * ROM CRC check: emulator.c's tos_fastboot_patch, same patterns */
static void m_fastboot(uint8_t *rom, int size)
{
    static const uint8_t wait_pat[] = { 0x2E,0x3C,0x00,0x00,0x3E,0x80,
                                        0xBE,0xB9,0x00,0x00,0x04,0xBA, 0x65,0x00 };
    static const uint8_t crc_pat[]  = { 0x0C,0xB9,0x00,0x00,0x3E,0x80,
                                        0x00,0x00,0x04,0xBA, 0x64,0x00 };
    int n = 0;
    for (int i = 0; i + (int)sizeof wait_pat <= size; i += 2) {
        if (!memcmp(rom + i, wait_pat, sizeof wait_pat)) { rom[i + 12] = 0x60; n++; }
        else if (!memcmp(rom + i, crc_pat, sizeof crc_pat)) { rom[i + 10] = 0x60; n++; }
    }
    if (g_log) printf("fastboot: %d patch%s\n", n, n == 1 ? "" : "es");
}

/* ---- psctrl.cfg --------------------------------------------------------- */
/* A build is a section of psctrl.cfg with `engine metal`; the setup page
 * starts this program for it (emulator.c) with --config and --build. The
 * keys mean what they mean to the emulator, read with its rules
 * (config_file.c): rom_path / disk_path / fdd_path wherever they sit,
 * a bare file name under its path, / or ~ as given (~ = the invoking
 * user's home). Keys the box has no use for are ignored. */
#include "setup_cfg.h"
#include <pwd.h>

static struct sc_cfg g_cfg;

/* ---- the calibration each Pi measured ------------------------------------
 * The write calibration and the vertical decision depend on the Pi and the
 * PiStorm, not on the build: a Pi 4 and a Pi 3A+ booting the same cloned
 * psctrl.cfg need their own. stboxmetal.cal (beside psctrl.cfg) holds one
 * line per Pi model - "model|cal|vdec" - measured the first time that model
 * runs a build without metal_cal / metal_vdec, then reused. Delete the line
 * (or the file), or set metal_cal measure, to measure again. */
static char g_cal_file[600];
static int  g_cal_measure, g_vdec_measure, g_cal_cached, g_vdec_cached, g_vdec_failed;
static void m_model(char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen("/proc/device-tree/model", "rb");
    if (f) { size_t k = fread(out, 1, n - 1, f); out[k] = 0; fclose(f); }
    for (char *p = out; *p; p++) if (*p == '|' || *p == '\n') *p = ' ';
    if (!out[0]) snprintf(out, n, "unknown Pi");
}
static void m_cal_load(void)
{
    if (!g_cal_file[0]) return;
    char model[128], line[256];
    m_model(model, sizeof model);
    FILE *f = fopen(g_cal_file, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *a = strchr(line, '|'); if (!a) continue;
        *a++ = 0;
        if (strcmp(line, model)) continue;
        double c, v;
        if (sscanf(a, "%lf|%lf", &c, &v) == 2) {
            if (!cal_forced && !g_cal_measure)   { g_cal = c;  cal_forced = 1;  g_cal_cached = 1; }
            if (!vdec_forced && !g_vdec_measure) { g_vdec = v; vdec_forced = 1; g_vdec_cached = 1; }
        }
    }
    fclose(f);
}
static void m_cal_save(void)
{
    if (!g_cal_file[0]) return;
    char model[128], line[256], tmp[640];
    m_model(model, sizeof model);
    snprintf(tmp, sizeof tmp, "%s.new", g_cal_file);
    FILE *o = fopen(tmp, "w");
    if (!o) { printf("[METAL] cannot write %s: %s\n", tmp, strerror(errno)); return; }
    FILE *f = fopen(g_cal_file, "r");
    if (f) {                                   /* keep the other Pis' lines */
        while (fgets(line, sizeof line, f)) {
            const char *a = strchr(line, '|');
            if (a && (size_t)(a - line) == strlen(model) && !strncmp(line, model, strlen(model))) continue;
            fputs(line, o);
        }
        fclose(f);
    }
    fprintf(o, "%s|%.2f|%.1f\n", model, g_cal, g_vdec);
    fclose(o);
    if (rename(tmp, g_cal_file) != 0) printf("[METAL] cannot write %s: %s\n", g_cal_file, strerror(errno));
    else printf("[METAL] %s: calibration %+.2f, vertical decision %.1f saved for this %s\n",
                g_cal_file, g_cal, g_vdec, model);
    /* the file belongs to the user who ran sudo, like psctrl.cfg */
    const char *su = getenv("SUDO_UID"), *sg = getenv("SUDO_GID");
    if (su && sg && chown(g_cal_file, (uid_t)atoi(su), (gid_t)atoi(sg)) != 0) { /* not fatal */ }
}
static char g_rom_path[512], g_disk_path[512], g_fdd_path[512];
static char g_tos_buf[512], g_disk_buf[10][512];
static int  g_from_cfg, g_fastboot, g_pads = 1;


static const char *m_home(void)
{
    static char home[512];
    if (home[0]) return home;
    const char *u = getenv("SUDO_USER");
    const struct passwd *pw = (u && *u) ? getpwnam(u) : NULL;
    const char *h = (pw && pw->pw_dir && *pw->pw_dir) ? pw->pw_dir : getenv("HOME");
    snprintf(home, sizeof home, "%s", h ? h : ".");
    return home;
}
static void m_resolve(const char *base, const char *file, char *out, size_t n)
{
    char b[512];
    while (*file == ' ' || *file == '\t') file++;
    if (file[0] == '~' && (file[1] == '/' || !file[1])) { snprintf(out, n, "%s%s", m_home(), file + 1); return; }
    if (file[0] == '/' || !base[0]) { snprintf(out, n, "%s", file); return; }
    if (base[0] == '~' && (base[1] == '/' || !base[1])) snprintf(b, sizeof b, "%s%s", m_home(), base + 1);
    else snprintf(b, sizeof b, "%s", base);
    const size_t L = strlen(b);
    snprintf(out, n, "%s%s%s", b, (L && b[L - 1] == '/') ? "" : "/", file);
}
/* "3:img" / "3 img" -> 3; "A:img" / "B:img" too when letters is set */
static const char *m_slot(const char *v, int *slot, int letters)
{
    *slot = -1;
    while (*v == ' ' || *v == '\t') v++;
    int d = -1;
    if (v[0] >= '0' && v[0] <= '7') d = v[0] - '0';
    else if (letters && (v[0] == 'A' || v[0] == 'a')) d = 0;
    else if (letters && (v[0] == 'B' || v[0] == 'b')) d = 1;
    if (d >= 0 && (v[1] == ':' || v[1] == ' ' || v[1] == '\t')) {
        *slot = d; v += 2;
        while (*v == ' ' || *v == '\t') v++;
    }
    return v;
}
static int m_word_is(const char *v, const char *const *w)
{
    char s[16]; int n = 0;
    while (*v == ' ' || *v == '\t') v++;
    while (v[n] && v[n] != ' ' && v[n] != '\t' && n < 15) { s[n] = (char)tolower((unsigned char)v[n]); n++; }
    s[n] = 0;
    for (; *w; w++) if (!strcmp(s, *w)) return 1;
    return 0;
}
static const char *const k_true[]  = { "1", "on", "yes", "true", "enabled", "enable", NULL };
static const char *const k_false[] = { "0", "off", "no", "false", "disabled", "disable", NULL };
static int m_bool(const char *v)                   /* present = on, as the emulator */
{
    return v && !m_word_is(v, k_false);
}

/* the machine: the board's (m_board, after bt_init). The config can only
 * take a chip the board has out (`blitter disabled`, `dma_sound
 * disabled`); `ym2149 disabled` = no HDMI copy of the YM */
static int g_ste, g_blit, g_dmasnd, g_ym_hdmi = 1;
static int g_cfg_noblit, g_cfg_nodma, g_cfg_blit_asked;
static const char *g_cfg_machine;
static int g_audio_ok;

/* HDMI sound, as stbox_host.c starts it for the sandbox in the emulator:
 * the emulator's audio device, then the box's PSG and (STE) DMA sound
 * streams on it. Before bt_init, so SDL's audio thread is not born on the
 * bus core. The PSG ring is stamped in box cycles (the box is armed on
 * its own cycle count, m_start_box), so that is its clock. */
#include "../audio/dmasnd.h"
static uint64_t m_box_clock(void) { return __atomic_load_n(&g_synth, __ATOMIC_RELAXED); }
static void m_audio_start(void)
{
    /* the device is opened here, before the board is asked, in case it
     * is an STE (its DMA sound stream is bound in m_board) */
    if (!g_ym_hdmi && g_cfg_nodma) return;
    if (dmasnd_init(NULL) != 0) { printf("[METAL] no HDMI audio device - sound on the ST only\n"); return; }
    g_audio_ok = 1;
    if (g_ym_hdmi) {
        stbox_psg_clock = m_box_clock;
        stbox_psg_clock_hz = ST_HZ;
        stbox_psg_start();
    }
}

/* the machine is the board: asked with the 68k halted (after bt_init) */
#include "native_probe.h"
static void m_board(void)
{
    const int ste = np_board_ste() == 1;
    const int blit = ste || np_board_blitter() == 1;
    g_ste = ste;
    g_blit = blit && !g_cfg_noblit;
    g_dmasnd = ste && !g_cfg_nodma;
    const char *board = ste ? "STE" : blit ? "Mega ST" : "ST";
    if (g_cfg_machine && !m_word_is(g_cfg_machine, ste ? (const char *const[]){ "ste", NULL } :
                                    blit ? (const char *const[]){ "megast", "mst", NULL } :
                                           (const char *const[]){ "st", "stf", "stfm", NULL }))
        printf("  machine %s: ignored - metal is the board, an %s\n", g_cfg_machine, board);
    if (!blit && !g_cfg_noblit && g_cfg_blit_asked)
        printf("  blitter: the board has none - not emulated\n");
    if (g_dmasnd && g_audio_ok) stbox_dmasnd_start();
    if (g_audio_ok || g_log)
        printf("[METAL] HDMI sound:%s%s\n", g_ym_hdmi && g_audio_ok ? " YM" : "",
               g_dmasnd && g_audio_ok ? " DMA sound" : "");
}

/* 0 = loaded; prints why not */
static int m_load_cfg(const char *path, const char *build, const char **tos)
{
    if (sc_load(&g_cfg, path) != 0) { printf("%s: cannot read\n", path); return -1; }
    char sec[SC_SEC_LEN];
    snprintf(sec, sizeof sec, "%s", build);
    for (char *p = sec; *p; p++) *p = (char)tolower((unsigned char)*p);
    int found = 0;
    for (int i = 0; i < g_cfg.n; i++) {
        const struct sc_line *l = &g_cfg.line[i];
        if (!strcmp(l->sec, sec)) found = 1;
        char *dst = !strcasecmp(l->key, "rom_path") ? g_rom_path :
                    !strcasecmp(l->key, "disk_path") ? g_disk_path :
                    !strcasecmp(l->key, "fdd_path") ? g_fdd_path : NULL;
        if (dst) {                       /* the last one wins, as there */
            const char *v = l->text;
            while (*v == ' ' || *v == '\t') v++;
            while (*v && *v != ' ' && *v != '\t') v++;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(dst, 512, "%s", v);
            size_t L = strlen(dst);
            while (L && (dst[L - 1] == ' ' || dst[L - 1] == '\t' || dst[L - 1] == '\r')) dst[--L] = 0;
        }
    }
    if (!found) { printf("%s: no build [%s]\n", path, sec); return -1; }
    { const char *lv = sc_get(&g_cfg, sec, "metal_log"); if (lv && !strncasecmp(lv, "full", 4)) g_log = 1; }
    if (g_log) printf("config %s, build [%s]\n", path, sec);

    const char *v;
    g_cfg_machine = sc_get(&g_cfg, sec, "machine");      /* only to say it is ignored */
    if ((v = sc_get(&g_cfg, sec, "blitter"))) {
        if (m_word_is(v, k_false)) g_cfg_noblit = 1;
        else g_cfg_blit_asked = 1;
    }
    if ((v = sc_get(&g_cfg, sec, "dma_sound")) && m_word_is(v, k_false)) g_cfg_nodma = 1;
    if ((v = sc_get(&g_cfg, sec, "ym2149")) && m_word_is(v, k_false)) g_ym_hdmi = 0;
    if ((v = sc_get(&g_cfg, sec, "rom"))) { m_resolve(g_rom_path, v, g_tos_buf, sizeof g_tos_buf); *tos = g_tos_buf; }
    g_fastboot = m_bool(sc_get(&g_cfg, sec, "fastboot"));
    if ((v = sc_get(&g_cfg, sec, "usb")) && m_word_is(v, k_false)) g_pads = 0;
    /* a number fixes it; `measure` measures at every start; no key: the
     * value this Pi measured before, from stboxmetal.cal (m_cal_load) */
    if ((v = sc_get(&g_cfg, sec, "metal_cal"))) {
        if (!strncasecmp(v, "measure", 7)) g_cal_measure = 1; else { g_cal = atof(v); cal_forced = 1; }
    }
    if ((v = sc_get(&g_cfg, sec, "metal_vdec"))) {
        if (!strncasecmp(v, "measure", 7)) g_vdec_measure = 1; else { g_vdec = atof(v); vdec_forced = 1; }
    }
    {   /* the cache sits beside the config file */
        const char *sl = strrchr(path, '/');
        if (sl) snprintf(g_cal_file, sizeof g_cal_file, "%.*s/stboxmetal.cal", (int)(sl - path), path);
        else    snprintf(g_cal_file, sizeof g_cal_file, "stboxmetal.cal");
    }
    if ((v = sc_get(&g_cfg, sec, "metal_log")) && !strncasecmp(v, "full", 4)) g_log = 1;
    /* the emulator's key: off keeps the Pi's screen as it is */
    if ((v = sc_get(&g_cfg, sec, "native_hdmi")) && m_word_is(v, k_false)) g_hdmi = 0;
    if ((v = sc_get(&g_cfg, sec, "stram_size")))
        printf("  stram_size ignored: the box has the real ST's RAM\n");

    /* floppies: every fdd line is a disk for Ctrl+Alt+F1..; drive A's first.
     * No disk images at all: the real ST's floppy drives */
    {
        const int nf = sc_count(&g_cfg, sec, "fdd");
        int a_first = -1;
        for (int i = 0; i < nf && g_ndisks < 10; i++) {
            int drv;
            const char *img = m_slot(sc_get_n(&g_cfg, sec, "fdd", i), &drv, 1);
            if (!*img || m_word_is(img, k_true) || m_word_is(img, k_false)) continue;
            m_resolve(g_fdd_path, img, g_disk_buf[g_ndisks], sizeof g_disk_buf[0]);
            if (drv == 0 && a_first < 0) a_first = g_ndisks;
            g_disks[g_ndisks] = g_disk_buf[g_ndisks];
            g_ndisks++;
        }
        if (a_first > 0) { char *t = g_disks[0]; g_disks[0] = g_disks[a_first]; g_disks[a_first] = t; }
        stbox_real_fdd = g_ndisks == 0;
        printf("  FDD: %s\n", stbox_real_fdd ? "the real drives (no fdd images)"
                                              : "disk images - the real drives are not used");
    }

    /* IDE: `ide` switches it on, `hdd [N:]image` fills slots, `hdd_order` */
    if (m_bool(sc_get(&g_cfg, sec, "ide"))) {
        const int nh = sc_count(&g_cfg, sec, "hdd");
        int next = 0, any = 0;
        for (int i = 0; i < nh; i++) {
            int slot;
            const char *img = m_slot(sc_get_n(&g_cfg, sec, "hdd", i), &slot, 0);
            if (slot < 0) slot = next < 8 ? next++ : -1;
            if (slot < 0 || !*img) continue;
            char p[512];
            m_resolve(g_disk_path, img, p, sizeof p);
            set_hard_drive_image_file_atari((uint8_t)slot, p);
            if (g_log) printf("  IDE slot %d: %s\n", slot, p);
            any = 1;
        }
        const int no = sc_count(&g_cfg, sec, "hdd_order");
        for (int i = 0; i < no; i++) {
            int slot;
            const char *m = m_slot(sc_get_n(&g_cfg, sec, "hdd_order", i), &slot, 0);
            const int mode = disk_order_parse_mode(m);
            if (slot >= 0 && mode >= 0) disk_order_set_hdd(slot, mode);
        }
        if (any) g_ide_on = 1;
    }

    /* ACSI: `acsi enabled` is the switch; other acsi lines are [N:]images */
    {
        const int na = sc_count(&g_cfg, sec, "acsi");
        int on = 0;
        for (int i = 0; i < na; i++) {
            const char *a = sc_get_n(&g_cfg, sec, "acsi", i);
            if (m_word_is(a, k_true)) on = 1;
            else if (m_word_is(a, k_false)) on = 0;
        }
        const int no = sc_count(&g_cfg, sec, "acsi_order");
        for (int i = 0; i < no; i++) {
            int id;
            const char *m = m_slot(sc_get_n(&g_cfg, sec, "acsi_order", i), &id, 0);
            const int mode = disk_order_parse_mode(m);
            if (id >= 0 && mode >= 0) disk_order_set_acsi(id, mode);
        }
        if (on)
            for (int i = 0; i < na; i++) {
                const char *a = sc_get_n(&g_cfg, sec, "acsi", i);
                if (m_word_is(a, k_true) || m_word_is(a, k_false)) continue;
                int id;
                const char *img = m_slot(a, &id, 0);
                char p[512];
                m_resolve(g_disk_path, img, p, sizeof p);
                if (acsi_attach_at(id, p) >= 0) printf("  ACSI %d: %s\n", id, p);
                else                             printf("  ACSI %s: NOT attached\n", p);
            }
        if (on && acsi_enabled()) g_acsi_on = 1;
    }

    /* HOSTFS: `hostfs X /path [ro|rw]` - a Pi directory as drive X: for
     * PSHOSTFS.PRG in the AUTO folder (the HOSTDOS NatFeat, stbox_nf.c),
     * read as the emulator's config_file.c reads it */
    {
        static stbox_nf_drive_t hd[26];
        int nh = 0;
        const int n = sc_count(&g_cfg, sec, "hostfs");
        for (int i = 0; i < n && nh < 26; i++) {
            const char *v = sc_get_n(&g_cfg, sec, "hostfs", i);
            while (*v == ' ' || *v == '\t') v++;
            const char L = (char)toupper((unsigned char)*v);
            if (L < 'A' || L > 'Z') { printf("  HOSTFS: '%s' - not a drive letter\n", v); continue; }
            v++;
            if (*v == ':') v++;
            while (*v == ' ' || *v == '\t') v++;
            stbox_nf_drive_t *d = &hd[nh];
            memset(d, 0, sizeof *d);
            d->letter = L;
            snprintf(d->path, sizeof d->path, "%s", v);
            size_t k = strlen(d->path);
            while (k && (d->path[k - 1] == ' ' || d->path[k - 1] == '\t')) d->path[--k] = 0;
            char *sp = strrchr(d->path, ' ');
            if (sp && (!strcasecmp(sp + 1, "ro") || !strcasecmp(sp + 1, "readonly") ||
                       !strcasecmp(sp + 1, "rw") || !strcasecmp(sp + 1, "readwrite"))) {
                d->readonly = !strcasecmp(sp + 1, "ro") || !strcasecmp(sp + 1, "readonly");
                *sp = 0;
                k = strlen(d->path);
                while (k && (d->path[k - 1] == ' ' || d->path[k - 1] == '\t')) d->path[--k] = 0;
            }
            if (!d->path[0]) { printf("  HOSTFS %c: no path\n", L); continue; }
            printf("  HOSTFS %c: %s%s\n", L, d->path, d->readonly ? " (read-only)" : "");
            nh++;
        }
        const char *dbg = getenv("PISTORM_HOSTFS_DEBUG");
        if (stbox_nf_hostfs_init(hd, nh, dbg && *dbg && *dbg != '0'))
            printf("  HOSTFS: %d drive%s for PSHOSTFS.PRG (the HOSTDOS NatFeat)\n", nh, nh == 1 ? "" : "s");
    }
    g_from_cfg = 1;
    return 0;
}

static void m_disks_on(void)
{
    if (g_ide_on) {
        InitIDE();
        if (!IDE_enabled) { g_ide_on = 0; printf("IDE: no image attached\n"); }
    }
    if (g_ide_on) { stbox_ide_read = m_ide_read; stbox_ide_write = m_ide_write; }
    if (g_acsi_on) stbox_acsi = &m_acsi_ops;
    stbox_racsi = &m_racsi_ops;              /* real devices on the port  */
    if (g_ide_on || g_acsi_on) stbox_disk_irq = m_disk_irq;
}

static void m_disk(int i)
{
    if (i < 0 || i >= g_ndisks) return;
    uint32_t sz = 0;
    uint8_t *img = stbox_disk_load(g_disks[i], &sz);
    if (!img) return;
    stbox_core_disarm();                        /* adopt synchronously     */
    uint8_t *old = stbox_core_disk_insert(img, sz);
    free(old);
    stbox_core_arm(g_synth, ST_HZ);
    printf("[METAL] drive A: %s\n", g_disks[i]);
}

int main(int argc, char **argv)
{
    const char *tos = "/home/pistorm/roms/tos104uk.rom";
    double cal_secs = 5.0;
    int core = 3;
    const char *cfg = NULL, *build = NULL;
    int hdmi_arg = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) cfg = argv[++i];
        else if (!strcmp(argv[i], "--build") && i + 1 < argc) build = argv[++i];
        else if (!strcmp(argv[i], "--tos") && i + 1 < argc) tos = argv[++i];
        else if (!strcmp(argv[i], "--disk") && i + 1 < argc) { if (g_ndisks < 10) g_disks[g_ndisks++] = argv[++i]; else i++; }
        else if (!strcmp(argv[i], "--cal") && i + 1 < argc) { g_cal = atof(argv[++i]); cal_forced = 1; }
        else if (!strcmp(argv[i], "--cal-secs") && i + 1 < argc) cal_secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "--vdec") && i + 1 < argc) { g_vdec = atof(argv[++i]); vdec_forced = 1; }
        else if (!strcmp(argv[i], "--ahead") && i + 1 < argc) g_ahead = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--core") && i + 1 < argc) core = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) g_log = !strncmp(argv[++i], "full", 4);
        else if (!strcmp(argv[i], "--hdmi") && i + 1 < argc) hdmi_arg = strcmp(argv[++i], "off") != 0;
        else if (!strcmp(argv[i], "--capture-every") && i + 1 < argc) g_cap_every = atof(argv[++i]);
        else {
            fprintf(stderr, "usage: %s [--config psctrl.cfg --build SECTION] [--tos ROM] [--disk IMG]...\n"
                            "       [--cal CYCLES | --cal-secs S] [--vdec CYCLE] [--ahead CYCLES] [--core N] [--log quiet|full] [--hdmi on|off] [--capture-every SECONDS]\n", argv[0]);
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef PI5
    /* Pi 4 only: the writes are timed to one 500 ns bus slot, and a bus
     * write through the Pi 5's RP1 takes 2.7-6.8 us (beamtest, 5 Dec 2026):
     * the calibration cannot succeed and the borders cannot open. */
    fprintf(stderr, "stboxmetal runs on a Pi 4 only: the Pi 5's GPIO is too slow "
                    "for its bus timing. Use an emulator build on this Pi.\n");
    (void) cal_secs; (void) core; (void) hdmi_arg;
    return 1;
#endif
    psctrl_tunables_init();                    /* PISTORM_IDE_TRACE, PISTORM_ACSI_DEBUG, ... */
    if (cfg || build) {
        if (!cfg || !build) { printf("--config and --build go together\n"); return 2; }
        if (m_load_cfg(cfg, build, &tos) != 0) return 2;
    }

    /* ROM and RAM before the bus: a bad path costs nothing */
    static uint8_t rom[512 * 1024];
    FILE *f = fopen(tos, "rb");
    if (!f) { printf("%s: %s\n", tos, strerror(errno)); return 2; }
    size_t rsz = fread(rom, 1, sizeof rom, f);
    fclose(f);
    if (g_fastboot) m_fastboot(rom, (int)rsz);
    m_disks_on();

    {   /* PISTORM_STBOX_WATCH=1: the box's access watch, as [WATCH] lines */
        const char *w = getenv("PISTORM_STBOX_WATCH");
        stbox_accw_on = w && *w && *w != '0';
    }
    m_audio_start();                           /* before the bus pins us */
    if (bt_init("stboxmetal", core)) return 1;
    ps_get_firmware_revision();                /* ps_st_reset_pin needs it */
    m_board();                                 /* the box is the board's machine */
    {
        const char *re = getenv("PISTORM_RESET_PIN");
        g_rst_sense = !(re && *re == '0') && ps_st_reset_pin() >= 0;
        if (g_log || !g_rst_sense)
            printf("[METAL] ST reset button: %s\n", g_rst_sense ? "on (GPIO4)" :
                   ps_st_reset_pin() < 0 ? "off (CPLD firmware has no RESET pin - needs 1.0b)"
                                         : "off (PISTORM_RESET_PIN=0)");
    }
    g_ram_bytes = scr.bank0 + scr.bank1;
    if (g_ram_bytes != (512u << 10) && g_ram_bytes != (1024u << 10) &&
        g_ram_bytes != (2048u << 10) && g_ram_bytes != (4096u << 10)) {
        printf("ST-RAM %u K is not a size the box models (512 K, 1, 2, 4 MB)\n", g_ram_bytes >> 10);
        return 1;
    }
    uint8_t *ram = calloc(1, g_ram_bytes + 32768);
    g_dirty = calloc(g_ram_bytes / 256, sizeof *g_dirty);
    g_blk = calloc(g_ram_bytes / 16384 + 1, 1);
    if (!ram || !g_dirty || !g_blk) { printf("out of memory\n"); return 1; }
    stbox_shared.ram = ram; stbox_shared.ram_size = g_ram_bytes;
    stbox_core_set_machine(g_ste);
    stbox_core_set_blitter(g_blit);
    stbox_core_set_dmasnd(g_dmasnd);
    /* PSCTRL for PSSYSINF and PSINFO; before setup, which hands the hook to the CPU */
    stbox_nf_metal(g_ste ? 1 : g_blit ? 2 : 0, g_blit, m_psctrl_host);
    if (stbox_core_setup(ram, g_ram_bytes, rom, (uint32_t)rsz)) { printf("box setup failed (ROM?)\n"); return 1; }
    if (g_ndisks) {
        uint32_t sz = 0;
        uint8_t *img = stbox_disk_load(g_disks[0], &sz);
        if (img) { stbox_core_disk_insert(img, sz); if (g_log) printf("drive A: %s\n", g_disks[0]); }
    }
    if (g_log) printf("box: TOS %s, %u K\n", tos, g_ram_bytes >> 10);
    bt_quiet = !g_log;

    m_cal_load();
    const int measured_any = !cal_forced || !vdec_forced;

    /* calibrate the write landing, as beamtest's B */
    if (g_log) printf("\n[A] LOCK\n");
    if (lock(g_log ? 0 : 2) != 0) return 1;
    measure_writes();
    if (!cal_forced) {
        if (g_log) printf("\n[B] RIGHT BORDER SWEEP (calibration, %.0f s)\n", cal_secs);
        else       printf("[METAL] measuring the write calibration on this Pi (%.0f s, once)\n", 2 * cal_secs);
        run_phase(PH_RIGHT, cal_secs);
        if (g_log) { report_common(); report_sweep(1); }
        bt_calibrate_from_sweep(cal_secs);
    } else if (g_log)
        printf("calibration %+.2f cycles (--cal)\n", g_cal);
    if (!vdec_forced) {
        if (g_log) printf("\n[F] VERTICAL DECISION SWEEP (%.0f s)\n", cal_secs);
        else       printf("[METAL] measuring the vertical decision on this Pi (%.0f s, once)\n", cal_secs);
        lock(g_log ? 1 : 2);
        run_phase(PH_VSWEEP, cal_secs);
        /* the first 50 Hz cycle from which top and bottom together open
         * at least half the time, every later one too (the 50 % point of
         * the step): the decision is the cycle before it */
        int first = -1;
        for (int i = VS_N - 1; i >= 0; i--) {
            const double t = R.vs_n[i] ? (double)R.vs_top[i] / R.vs_n[i] : 0.0;
            const double b = R.vs_n[i] ? (double)R.vs_bot[i] / R.vs_n[i] : 0.0;
            if (t + b >= 1.0) first = 496 + i; else break;
        }
        for (int i = 0; i < VS_N && g_log; i++)
            printf("  50 Hz back at %d: top opened %5.1f %%, bottom %5.1f %% (%u frames)\n", 496 + i,
                   R.vs_n[i] ? 100.0 * R.vs_top[i] / R.vs_n[i] : 0.0,
                   R.vs_n[i] ? 100.0 * R.vs_bot[i] / R.vs_n[i] : 0.0, R.vs_n[i]);
        if (first > 496) g_vdec = first - 1;
        if (first <= 496) g_vdec_failed = 1;
        if (g_log || first <= 496)
            printf("  vertical decision: %s cycle %.0f (box model 502)\n",
                   first > 496 ? "real ST at" : "NOT FOUND - using", g_vdec);
        bt_plain_screen();
    } else if (g_log)
        printf("vertical decision %.0f (--vdec)\n", g_vdec);

    if (measured_any && !g_cal_measure && !g_vdec_measure) {
        if (bt_cal_failed || g_vdec_failed)
            printf("[METAL] the %s measurement failed: not saved, it is measured again next start\n",
                   bt_cal_failed ? "write calibration" : "vertical decision");
        else
            m_cal_save();
    }

    /* hand the machine to the box */
    M_INIT();
    stbox_metal_hw = m_hw;
    stbox_psg_flush = m_psg_flush;
    stbox_fdd_trace = m_fdd_trace;
    stbox_fdd_irq_trace = m_fdd_irq_trace;
    stbox_metal_line = m_line;
    stbox_metal_ikbd = m_ikbd;
    stbox_metal_dirty = g_dirty;
    stbox_metal_blk = g_blk;
    ilog_t0 = ticks();
    acia_init();
    if (m_start_box() != 0) return 1;
    if (g_log) {
        printf("\n[METAL] running: Ctrl+Alt+Undo %s, Ctrl+Alt+F1..F%d disks, Ctrl+Alt+Help frame capture, Ctrl+Alt+Shift+Undo quit\n",
               g_from_cfg ? "setup page" : "reset", g_ndisks ? g_ndisks : 1);
        if (g_ide_on || g_acsi_on) printf("[METAL] hard disks:%s%s\n", g_ide_on ? " IDE" : "", g_acsi_on ? " ACSI" : "");
    } else {
        const char *tn = strrchr(tos, '/');
        printf("[METAL] %s, running %s, %u K%s%s%s%s | ST clock %.0f Hz, calibration %+.2f, vertical decision %.1f\n",
               g_ste ? (g_blit ? "STE (the board)" : "STE (the board), blitter off") : g_blit ? "Mega ST (the board)" : "ST (the board)",
               tn ? tn + 1 : tos, g_ram_bytes >> 10, g_ide_on ? ", IDE" : "", g_acsi_on ? ", ACSI" : "",
               g_ndisks ? ", A: " : "", g_ndisks ? (strrchr(g_disks[0], '/') ? strrchr(g_disks[0], '/') + 1 : g_disks[0]) : "",
               FRAME_CYC * HZ / P, g_cal, g_vdec);
        printf("[METAL] keys: Ctrl+Alt+Undo %s, Ctrl+Alt+F1..F%d disks, Ctrl+Alt+Help capture, Ctrl+Alt+Shift+Undo quit\n",
               g_from_cfg ? "setup page" : "reset", g_ndisks ? g_ndisks : 1);
    }
    if (hdmi_arg >= 0) g_hdmi = hdmi_arg;
    pthread_t rep, padt, hdmit, hostt;
    pthread_create(&rep, NULL, reporter, NULL);
    pthread_create(&padt, NULL, pad_thread, NULL);   /* pads (unless usb off), keyboards, mice */
    if (pthread_create(&hostt, NULL, host_thread, NULL) == 0)   /* PSCTRL's Pi figures */
        pthread_detach(hostt);
    if (g_hdmi) pthread_create(&hdmit, NULL, hdmi_thread, NULL);

    const double guard = GUARD_NS / NSPT, boxrun = BOXRUN_NS / NSPT,
                 flushg = FLUSH_NS / NSPT, pollg = POLL_NS / NSPT;
    const uint64_t poll_every = (uint64_t)(ACIA_POLL_US * 1000.0 / NSPT);
    uint64_t next_poll = ticks();
    const uint64_t rst_every = (uint64_t)(HZ / 100.0);   /* 10 ms */
    uint64_t next_rst = ticks() + rst_every;
    unsigned rst_low = 0;

#ifdef BEAMTEST_SIM
    const char *trs = getenv("SIM_RESET_S");          /* test the reset path */
    uint64_t test_reset_at = trs ? ticks() + (uint64_t)(atof(trs) * HZ) : 0;
    const char *tfc = getenv("SIM_FCAP_S");
    uint64_t fcap_at = tfc ? ticks() + (uint64_t)(atof(tfc) * HZ) : 0;
    const char *tcr = getenv("SIM_CRASH_S");
    uint64_t crash_at = tcr ? ticks() + (uint64_t)(atof(tcr) * HZ) : 0;
    const char *tst = getenv("SIM_STALL_S");           /* test the stall report */
    uint64_t stall_at = tst ? ticks() + (uint64_t)(atof(tst) * HZ) : 0;
    const char *sim_in = getenv("SIM_INPUT");
    const uint64_t sim_t0 = ticks();
    const char *tsh = getenv("SIM_SHOT_S");           /* SIM_SHOT=file.pgm */
    uint64_t shot_at = (tsh && getenv("SIM_SHOT")) ? ticks() + (uint64_t)(atof(tsh) * HZ) : 0;
#endif
    while (!g_stop && !g_want_quit) {
#ifdef BEAMTEST_SIM
        if (test_reset_at && ticks() > test_reset_at) { test_reset_at = 0; g_want_reset = 1; }
        if (sim_in && *sim_in) {                       /* SIM_INPUT="secs:j1=80 secs:k=39 ..." */
            const double at = atof(sim_in);
            if ((double)(ticks() - sim_t0) >= at * HZ) {
                const char *c = strchr(sim_in, ':');
                if (c) {
                    unsigned v = 0;
                    int mx, my;
                    if (c[1] == 'j' && sscanf(c + 3, "=%x", &v) == 1) stbox_joy_event(c[2] - '0', (uint8_t)v);
                    else if (c[1] == 'm' && sscanf(c + 2, "=%d,%d", &mx, &my) == 2) stbox_mouse_rel(mx, my, 0);
                    else if (c[1] == 'k' && sscanf(c + 2, "=%x", &v) == 1) {
                        stbox_key_event(v & 0x7F, !(v & 0x80));
                    }
                    printf("[sim] input %.*s\n", (int)strcspn(sim_in, " "), sim_in);
                }
                sim_in += strcspn(sim_in, " ");
                while (*sim_in == ' ') sim_in++;
            }
        }
        if (fcap_at && ticks() > fcap_at) { fcap_at = 0; FC.req = 1; }
        if (crash_at && ticks() > crash_at) {          /* test the halt report */
            crash_at = 0;
            m68k_set_reg(M68K_REG_SP, 0xD00100);
            m68k_set_reg(M68K_REG_PC, 0xD00000);
        }
        if (stall_at && ticks() > stall_at) {          /* ipl 7, bra.s * at $600 */
            stall_at = 0;
            stbox_shared.ram[0x600] = 0x60; stbox_shared.ram[0x601] = 0xFE;
            m68k_set_reg(M68K_REG_SR, 0x2700);
            m68k_set_reg(M68K_REG_PC, 0x600);
        }
        if (shot_at && ticks() > shot_at) {           /* the box's screen, as a PGM */
            shot_at = 0;
            const uint32_t base = (stbox_bus_r8(0xFF8201) << 16) | (stbox_bus_r8(0xFF8203) << 8);
            const int rez = stbox_bus_r8(0xFF8260) & 3;
            const int w = rez ? 640 : 320, h = rez == 2 ? 400 : 200, planes = rez == 0 ? 4 : rez == 1 ? 2 : 1;
            FILE *o = fopen(getenv("SIM_SHOT"), "wb");
            fprintf(o, "P5 %d %d 15\n", w, h);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const uint32_t wa = base + (uint32_t)y * 160 + (uint32_t)(x / 16) * planes * 2;
                    int c = 0;
                    for (int pl = 0; pl < planes; pl++) {
                        const uint16_t wd = (uint16_t)((stbox_shared.ram[wa + pl * 2] << 8) | stbox_shared.ram[wa + pl * 2 + 1]);
                        c |= ((wd >> (15 - (x & 15))) & 1) << pl;
                    }
                    fputc(planes == 1 ? (c ? 0 : 15) : 15 - c * (planes == 2 ? 5 : 1), o);
                }
            fclose(o);
            printf("[sim] screen base %06X rez %d -> %s\n", base, rez, getenv("SIM_SHOT"));
        }
#endif
        if (g_rst_sense && ticks() >= next_rst) {      /* the ST's reset button */
            next_rst = ticks() + rst_every;
            rst_low = ps_st_reset_pin() == 1 ? rst_low + 1 : 0;
            if (rst_low >= 2) { g_reset_btn = 1; break; }
        }
        if (g_want_reset && g_from_cfg) {        /* back to the setup page */
            g_relaunch = 1;
            break;
        }
        if (g_want_reset) {
            g_want_reset = 0; M.resets++;
            printf("[METAL] cold reset\n");
            if (m_start_box() != 0) break;
            continue;
        }
        if (g_want_disk >= 0) { int d = g_want_disk; g_want_disk = -1; m_disk(d); continue; }

        const double now = (double)ticks();
        if (FC.req && !FC.state) { FC.req = 0; FC.arm_frame = stbox_shared.frame; FC.state = 1; }
        if (FC.state >= 2) {
            fc_check(now);
            if (FC.state == 3) {                       /* the box published it */
                const uint32_t ci = stbox_shared.cap_idx;
                FC.have_pic = ci < STBOX_CAP_BUFS;
                if (FC.have_pic) memcpy(&FC.pic, &stbox_cap[ci], sizeof FC.pic);
#ifdef BEAMTEST_SIM
                { FILE *rf = fopen("/tmp/mt/fcap.ram", "wb"); fwrite(stbox_shared.ram, 1, g_ram_bytes, rf); fclose(rf);
                  printf("[sim] MFP:");
                  for (uint32_t r = 0xFFFA01; r <= 0xFFFA25; r += 2) printf(" %02X", stbox_bus_r8(r));
                  printf("  vectors: hbl %08X vbl %08X tb %08X\n", stbox_bus_r32(0x68), stbox_bus_r32(0x70), stbox_bus_r32(0x120)); }
#endif
                FC.state = 4;
            } else if (FC.state == 4 && FC.chk >= FC.nl) {
                int pending = 0;                       /* its writes all out? */
                for (unsigned j = mq_r; j != mq_w && !pending; j++) pending = mq[j & (MQ - 1)].cap;
                if (!pending) { fc_readback(); FC.state = 5; }
            }
        }
        /* --capture-every S: a frame capture every S seconds, no key needed
         * (a game that reacts to any key - No Second Prize - can't be
         * captured with Ctrl+Alt+Help) */
        if (g_cap_every > 0.0) {
            static uint64_t next_cap;
            const uint64_t tc = ticks();
            if (!next_cap) next_cap = tc + (uint64_t)(g_cap_every * HZ);
            else if (tc > next_cap && FC.state == 0 && !FC.req) {
                FC.req = 1;
                next_cap = tc + (uint64_t)(g_cap_every * HZ);
            }
        }
        /* the next timed thing: a queued write or the lock read */
        while (mq_r != mq_w && !mq[mq_r & (MQ - 1)].size)
            mq_r++;                                /* played by m_psg_flush */
        double tn = 1e30; int is_probe = 0;
        if (mq_r != mq_w) {
            const mev_t *e = &mq[mq_r & (MQ - 1)];
            tn = m_time((double)e->abs + g_cal) - (e->size == 1 ? LEAD8 : LEAD16);
            /* A run of colour writes closer together than the bus can
             * take them (a movem to the palette: one every 4 cycles, the
             * Pi's back-to-back write ~8) can't all land on time; sent
             * from their own times the last of 16 came ~8 us late, ~140
             * pixels into the next line (No Second Prize's sky bands
             * stepped at the left). The whole run is moved earlier by
             * what it lacks, so its LAST write lands on time and the
             * early ones fall in the line's blanking before it - where a
             * colour change does not show. Colour registers only, never
             * sync/rez/base; at most 200 cycles (25 us). */
            if (e->a >= 0xFF8240 && e->a < 0xFF8260) {
                if (e->abs >= g_run_end) {               /* the start of a run? */
                    const double wcyc = BURST_NS / NSPT / TPC;
                    double lack = 0.0; uint64_t last = e->abs; unsigned n = 1;
                    for (unsigned j = mq_r + 1; j != mq_w && n < 64; j++, n++) {
                        const mev_t *x = &mq[j & (MQ - 1)];
                        if (x->a < 0xFF8240 || x->a >= 0xFF8260) break;
                        const double d = (double)(x->abs - last);
                        if (d >= wcyc) break;
                        lack += wcyc - d;
                        last = x->abs;
                    }
                    g_run_shift = n > 1 ? (lack > 200.0 ? 200.0 : lack) : 0.0;
                    g_run_end = last + 1;
                    if (n > 1) M.runs_moved++;
                }
                tn -= g_run_shift * TPC;
            }
        }
        if (P1.pending) {
            const double tp = m_time((double)P1.abs) - g_plead_ns / NSPT;
            if (tp < tn) { tn = tp; is_probe = 1; }
        }
        for (int k = 0; k < 2; k++)
            if (PV[k].pending) {
                const double tp = m_time((double)PV[k].abs);
                if (tp < tn) { tn = tp; is_probe = 2 + k; }
            }
        const double gap = tn - now;

        if (gap < guard) {
            const uint64_t w0 = ticks();
            if ((double)w0 < tn) g_act = 0;
            while ((double)ticks() < tn) ;
            M.wait_ns += (double)(ticks() - w0) * NSPT;
            if (is_probe) {
                const uint64_t p0 = ticks();
                if (is_probe == 1) m_probe(); else v_probe(is_probe - 2);
                act(4, p0);
                if (g_act_ns > M.probe_max_ns) M.probe_max_ns = g_act_ns;
                continue;
            }
            const mev_t *e = &mq[mq_r & (MQ - 1)];
            const uint64_t t0 = ticks();
            /* a colour write a whole line late shows nothing useful: its
             * line has gone and the same colour is rewritten after it. A picture that changes the palette 48 times a
             * line (PP's loader pictures, Spectrum 512) needs more bus time
             * than a Pi write takes once the box falls behind, and without
             * this the backlog grew to seconds and starved the RAM copy -
             * the bitmap never reached the real ST (random pixels under
             * stripes of colour). Dropped, the thread catches up. */
            if (e->a >= 0xFF8240 && e->a < 0xFF8260 && ((double)t0 - tn) * NSPT > PAL_DROP_NS) {
                /* only when a later write to the same colour is already
                 * queued: a game that sets a colour once must never lose
                 * it to a one-off hiccup */
                int later = 0;
                for (unsigned j = mq_r + 1, n = 0; j != mq_w && n < 128 && !later; j++, n++)
                    later = mq[j & (MQ - 1)].a == e->a;
                if (later) {
                    M.pal_drop++;
                    mq_r++;
                    continue;
                }
            }
            if (e->size == 1) ps_write_8(e->a, e->v);
            else              ps_write_16(e->a, e->v);
            const double late = ((double)t0 - tn) * NSPT;
            /* a write within 16 cycles of the one before is a burst (movem
             * to the palette): our bus write is ~0.7 us against the
             * 68000's 0.5, so a burst falls behind by design. The lateness
             * that matters for raster tricks is that of the others. */
            static uint64_t prev_abs;
            const int burst = e->abs - prev_abs < 16;
            if (burst) {
                M.burst++;
                if (late > M.burst_late_max_ns) M.burst_late_max_ns = late;
            } else {
                if (late > 1000.0) {
                    M.late1us++;
                    M.late_by[g_act]++;
                    if (g_act_ns > M.late_by_ns[g_act]) M.late_by_ns[g_act] = g_act_ns;
                }
                if (late > M.late_max_ns) M.late_max_ns = late;
            }
            prev_abs = e->abs;
            if (e->a == 0xFF820A || e->a == 0xFF8260) {
                xw_t *x = &xw[xw_n++ & (XW - 1)];
                x->abs = e->abs; x->a = (uint8_t)e->a; x->v = (uint8_t)e->v;
                x->late10 = (int16_t)(late / 10.0 > 32000 ? 32000 : late / 10.0);
            }
            if (e->cap && FC.nw < CW)
                FC.w[FC.nw++] = (cw_t){ e->line, e->lcyc, e->a, e->v, (uint8_t)burst,
                                        (int32_t)late, e->pc };
            M.writes++;
            mq_r++;
            act(5, t0);
            M.write_ns += g_act_ns;
            continue;
        }

        /* the box: keep it AHEAD cycles in front of the beam */
        const double beam = m_abs(now);
        const uint64_t box = stbox_core_total_cyc();
        /* a halted box never moves on: slicing it would take every
         * turn of this loop, and the keyboard - Ctrl+Alt+Undo - with it */
        if ((double)box < beam + g_ahead && gap > boxrun && !stbox_core_halted()) {
            if ((double)box < beam) M.box_behind++;
            const uint64_t s0 = ticks();
            /* owe it exactly one slice: we decide when it runs, so its
             * own clamp (drop debt past a frame) never loses time and a
             * box that fell behind after a stall catches up */
            if (box + 64 > g_synth) g_synth = box + 64;
            stbox_slice(g_synth);
            const double ns = (double)(ticks() - s0) * NSPT;
            g_act = 1; g_act_ns = ns;
            if (ns > M.slice_max_ns) M.slice_max_ns = ns;
            M.box_ns += ns;
            M.box_slices++;
            continue;
        }

        if ((uint64_t)now >= next_poll && gap > pollg) {
            const uint64_t a0 = ticks();
            padq_drain();
            acia_poll();
            act(3, a0);
            if (g_act_ns > M.poll_max_ns) M.poll_max_ns = g_act_ns;
            next_poll = (uint64_t)now + poll_every;
            continue;
        }

        if (gap > flushg) {
            const uint64_t f0 = ticks();
            const int did = flush_one();
            M.flush_ns += (double)(ticks() - f0) * NSPT;
            if (did) {
                act(2, f0);
                if (g_act_ns > M.flush_max_ns) M.flush_max_ns = g_act_ns;
            }
            if (did) continue;
        }
    }

    g_report_stop = 1; g_pad_stop = 1; g_hdmi_stop = 1;
    pthread_join(rep, NULL);
    watch_print_n(1);                  /* what came after the last report */
    pthread_join(padt, NULL);
    if (g_hdmi) pthread_join(hdmit, NULL);
    stbox_metal_hw = NULL; stbox_metal_line = NULL; stbox_metal_ikbd = NULL;
    stbox_psg_flush = NULL; stbox_fdd_trace = NULL; stbox_fdd_irq_trace = NULL;
    stbox_core_disarm();
    ym_silence();
    bt_plain_screen();
    printf("\nstboxmetal done%s: %u frames, %llu writes (%llu over 1 us late), %llu RAM longs\n",
           g_stop ? " (Ctrl+C)" : "", stbox_shared.frame, (unsigned long long)M.writes,
           (unsigned long long)M.late1us, (unsigned long long)M.flushed);
    if (g_reset_btn) {
        printf("[METAL] ST reset button - starting again when it is let go\n");
        for (int i = 0; i < 1000 && ps_st_reset_pin() == 1; i++)   /* <= 10 s */
            usleep(10000);
        fflush(stdout); fflush(stderr);
        pistorm_bus_unlock();                  /* the new image takes it again */
        execv("/proc/self/exe", argv);
        printf("[METAL] cannot restart (%s) - back to the setup page (exit 42)\n", strerror(errno));
        return 42;
    }
    if (g_relaunch) { printf("[METAL] Ctrl+Alt+Undo: back to the setup page (exit 42)\n"); return 42; }
    /* stopped (Ctrl+C, systemctl stop, Ctrl+Alt+Shift+Undo): leave a
     * clean screen on the ST and HDMI, not the lock's test pattern */
    ss_goodbye("stboxmetal has stopped", "To start it again:  sudo systemctl restart pistorm");
    return 0;
}
