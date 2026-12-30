/*
 * kbd_usb.c - USB/Bluetooth keyboard & mouse -> Atari ST IKBD injection
 *
 * Design (hybrid, real IKBD kept alive):
 *
 *   evdev thread                     CPU thread                ipl_task
 *   ------------                     ----------                --------
 *   scan /dev/input                  hw_bget($FFFC00/02)       poll
 *   keys  -> ST scancodes    ---->   shadow: merge virtual     kbd_usb_irq_wanted()
 *   mouse -> IKBD rel pkts   ring    RDRF/byte with real bus   -> g_irq = 6
 *   hotplug via inotify              writes snooped (IKBD
 *                                    command state machine)
 *
 * Merge rules (both directions protected against packet interleave):
 *   - a new injected packet only starts when the real RX stream has been
 *     quiet for >= 2 byte-times (real IKBD sends nothing when idle);
 *   - once an injected packet has started, its remaining bytes take
 *     priority over real RX until the packet completes;
 *   - injected bytes are paced at the real 7812.5 bps serial rate
 *     (~1.28 ms/byte) so guest handlers written against real timing hold up.
 *
 * Interrupts: the real MFP cannot latch an interrupt for us (its GPIP4 pin
 * is wired to the real ACIA), so the level-6 raise and the vector (0x46)
 * are synthesised host-side - see hooks in emulator.c / jit_glue.cpp.
 * The guest's IERB/IMRB writes are snooped so masking works.
 */

#include <stdio.h>
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include "mfp_hub.h"
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "kbd_usb.h"
#include "ikbd_clock.h"
#include "joy_usb.h"
#include "fdd/atari_fdd.h"                 /* fdd_toggle_disk (F11) */

/* real-IKBD -> STBOX divert, defined with the routing block further down */
static int stbox_divert_real_byte(uint8_t v);
/* the ST keyboard: a key byte the hotkeys took (hk_key), for the divert to
 * drop rather than hand to the ST Box (kbd_hotkey_ikbd_byte sets it) */
static int hk_drop_pending = -1;
/* USB injection: the shims watched this byte's hotkeys before the divert */
static int hk_watched;
static void send_key_main(uint8_t scan, int pressed);
static int raw_main_pending;     /* defined, = -1, with the STBOX/PSDOS routing */
static int stbox_divert_next(void);

/* Per-second [KBD] state line: off unless explicitly built in. */
#ifndef KBD_USB_DIAG
#define KBD_USB_DIAG 0
#endif

bool KBD_USB_enabled = false;

volatile uint32_t kbd_usb_stat_injected_bytes;
volatile uint32_t kbd_usb_stat_virtual_iacks;
volatile uint32_t kbd_usb_stat_dropped_bytes;

/* ------------------------------------------------------------------ */
/* timing                                                              */
/* ------------------------------------------------------------------ */

#define IKBD_BYTE_US      1280      /* 7812.5 bps, 10 bits/byte          */
#define REAL_QUIET_US     2560      /* 2 byte-times: real pkt gap guard  */
#define MOUSE_TICK_US     8000      /* mouse packet generation ~125 Hz   */
#define MOUSE_MAX_QUEUE      6      /* bytes in flight: ~2 packets       */
#define MOUSE_CARRY_CLAMP  384      /* max banked counts per axis        */

/* Host-count divisor, "kbd usb mousediv N". 1 = raw host counts. */
int kbd_usb_mouse_div = 1;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

/* ------------------------------------------------------------------ */
/* MPSC ring of IKBD bytes; bit 8 marks "start of packet"              */
/* Producers: evdev input thread, plus the CPU thread when it           */
/* synthesises an IKBD command response in standalone mode - hence the  */
/* push lock. Consumer: CPU thread only.                                */
/* ------------------------------------------------------------------ */

#define RING_SIZE 1024              /* power of two                      */
#define RING_MASK (RING_SIZE - 1)
#define PKT_START 0x100

static uint16_t         ring[RING_SIZE];
static _Atomic uint32_t ring_head;  /* consumer (CPU thread)             */
static _Atomic uint32_t ring_tail;  /* producers (see above)             */
static pthread_mutex_t  ring_push_lock = PTHREAD_MUTEX_INITIALIZER;

/* consumer-side presentation state (CPU thread owns, ipl_task reads)   */
static _Atomic uint64_t next_ready_us;   /* serial pacing gate           */
static _Atomic uint64_t real_quiet_us;   /* no new pkt before this       */
static _Atomic int      in_packet;       /* mid-injected-packet flag     */

/* guest MFP mask shadow: assume keyboard irq enabled until told else   */
/* MFP interrupt state (IERB/IMRB/ISRB/VR shadows, in-service/EOI
 * semantics, channel priority) lives in mfp_hub.c now - the per-source
 * copy here missed the in-service rule and nested the guest's handler
 * until the supervisor stack ran through the sysvars (Petra/Paula
 * corruption). This file only REPORTS its level: kbd_level_poll() below
 * is registered with the hub as channel 6 (GPIP4), as an EDGE source -
 * one interrupt per injected byte, keyed by the ring index of the byte
 * at the head (kbd_head_seq), like the real ACIA line's falling edge. */

/* ------------------------------------------------------------------ */
/* Real IKBD presence state (see the detection section further down)   */
/* ------------------------------------------------------------------ */

extern uint8_t ps_read_8(uint32_t address);   /* gpio/ps_protocol.h      */
/* guest-side keyboard ACIA reads: serve bytes ipl_task rescued from the
 * chip during a long host call first (gpio/ps_protocol.c) */
extern uint8_t ps_acia_kbd_read8(uint32_t address);

#define KBD_ACIA_CTRL_ADDR 0x00FFFC00u
#define KBD_ACIA_DATA_ADDR 0x00FFFC02u

/* 6850 status bits */
#define ACIA_RDRF  0x01
#define ACIA_TDRE  0x02
#define ACIA_FE    0x10
#define ACIA_OVRN  0x20
#define ACIA_PE    0x40
#define ACIA_IRQ   0x80
#define ACIA_ERRS  (ACIA_OVRN | ACIA_FE | ACIA_PE)

enum { IKBD_UNKNOWN = 0, IKBD_PRESENT, IKBD_ABSENT };

static _Atomic int      real_state = IKBD_UNKNOWN;
static _Atomic uint32_t real_err_run;        /* consecutive bad reads     */
static _Atomic uint32_t real_good_run;       /* consecutive clean reads   */
static _Atomic uint64_t reset_probe_due;     /* IKBD reset answer deadline*/
static _Atomic int      reset_probe_armed;
static _Atomic int      probe_saw_clean;     /* real reply during probe   */
static _Atomic uint32_t real_drained;        /* garbage bytes swallowed   */
static _Atomic uint32_t real_rx_total;       /* real bytes consumed       */
static _Atomic uint32_t real_rx_passed;      /* real bytes given to guest */
static _Atomic uint32_t rate_win_bytes;      /* bytes in current window   */
static _Atomic uint64_t rate_win_start;
static _Atomic uint32_t rate_last_bps;       /* last completed window     */
static _Atomic uint32_t rate_hot_wins;       /* consecutive flood windows */
static _Atomic uint8_t  real_last_status;    /* for diagnostics           */

/* forced mode from config: 0 = auto, 1 = force merge, 2 = force standalone */
int kbd_usb_force_mode = 0;

#define ERR_RUN_TO_ABSENT   12   /* noisy line -> quarantine              */
#define GOOD_RUN_TO_PRESENT  4   /* clean bytes -> trust the real IKBD    */
#define RESET_ANSWER_US 400000   /* IKBD reset reply window (0xF1)        */
#define RATE_FLOOD_BPS     400   /* B/s above which it cannot be a human  */
#define RATE_HOT_WINS        2   /* consecutive flood seconds -> absent   */

/* Last control-register value the guest wrote to the keyboard ACIA. The
 * register is write-only (reads return status), so we have to remember it
 * to be able to put it back. TOS writes 0x96: RIE on, /64, 8N1. */
static _Atomic uint8_t last_ctrl_written = 0x96;

/* NOTE: must match gpio/ps_protocol.h exactly - the data argument is
 * uint16_t there, not uint8_t. */
extern void ps_write_8(uint32_t address, uint16_t value);

static int quarantined(void);

/* Hiding the garbage from the guest is not enough on its own: the real
 * ACIA still asserts its IRQ output on every noise byte, so the real MFP
 * keeps raising level 6 and TOS runs its ACIA handler thousands of times a
 * second for nothing. That storm is pure emulated-CPU overhead and shows up
 * as jerky mouse movement. Clearing RIE (control bit 7) stops the real ACIA
 * driving GPIP4 at all, while leaving it perfectly able to receive - so we
 * can still read RDRF to notice a keyboard being plugged back in, and our
 * synthesised level-6 is unaffected because it never goes near the MFP.
 * Only the keyboard ACIA is touched; the MIDI ACIA keeps its own RIE. */
static void real_acia_set_rie(int on)
{
    /* Never re-arm the real receiver's interrupt while quarantined. In
     * forced standalone the state machine can still wander to PRESENT off
     * cleanly-framed noise, and without this guard that would switch the
     * IRQ storm back on behind the user's back - silently, since the data
     * itself stays hidden, so there is no bell to warn you. */
    if (on && quarantined())
        return;

    uint8_t c = atomic_load_explicit(&last_ctrl_written, memory_order_relaxed);
    c = on ? (uint8_t)(c | 0x80) : (uint8_t)(c & ~0x80);
    ps_write_8(KBD_ACIA_CTRL_ADDR, c);
}

uint8_t kbd_usb_ctrl_filter(uint8_t v)
{
    atomic_store_explicit(&last_ctrl_written, v, memory_order_relaxed);
    if (quarantined())
        v &= (uint8_t)~0x80;          /* keep the real receiver silent   */
    return v;
}

static void real_state_set(int s)
{
    int old = atomic_exchange(&real_state, s);
    if (old == s)
        return;
    printf("[KBD] real IKBD %s - %s\n",
           s == IKBD_PRESENT ? "detected"
         : s == IKBD_ABSENT  ? "absent/noisy" : "unknown",
           s == IKBD_PRESENT ? "merging real + USB input"
                             : "quarantining real ACIA, USB input only");
    fflush(stdout);

    /* Runs on the CPU thread (all detection does), so touching the bus
     * here is safe. */
    real_acia_set_rie(s != IKBD_ABSENT);
}

static int quarantined(void)
{
    if (kbd_usb_force_mode == 1) return 0;
    if (kbd_usb_force_mode == 2) return 1;
    return atomic_load_explicit(&real_state, memory_order_relaxed) == IKBD_ABSENT;
}

static int ring_used(void)
{
    return (int)((atomic_load_explicit(&ring_tail, memory_order_acquire) -
                  atomic_load_explicit(&ring_head, memory_order_acquire)) & RING_MASK);
}

static int ring_free(void)
{
    return RING_SIZE - 1 - ring_used();
}

static void ring_push_packet(const uint8_t *bytes, int n)
{
    pthread_mutex_lock(&ring_push_lock);
    if (ring_free() < n)
    {
        kbd_usb_stat_dropped_bytes += (uint32_t)n;  /* whole packet or none */
        pthread_mutex_unlock(&ring_push_lock);
        return;
    }
    uint32_t t = atomic_load_explicit(&ring_tail, memory_order_relaxed);
    for (int i = 0; i < n; i++)
        ring[(t + (uint32_t)i) & RING_MASK] = (uint16_t)bytes[i] | (i == 0 ? PKT_START : 0);
    atomic_store_explicit(&ring_tail, t + (uint32_t)n, memory_order_release);
    pthread_mutex_unlock(&ring_push_lock);
}

/* ------------------------------------------------------------------ */
/* IKBD state machine (snooped from guest command writes)              */
/* ------------------------------------------------------------------ */

enum { MOUSE_REL, MOUSE_ABS, MOUSE_KEYCODE, MOUSE_OFF };

static struct {
    pthread_mutex_t lock;
    int  mouse_mode;
    int  y0_top;             /* 1: y increases downward (TOS default)    */
    int  paused;
    int  joy_event;          /* joystick event reporting on              */
    /* Real-IKBD reset quirk (Hatari ikbd.c): for ~63 ms after $80 $01
     * the controller is still booting, and a $14 (joystick events on,
     * which normally silences the mouse) arriving inside that window
     * after a $08 or $12 leaves BOTH mouse and joystick reporting on -
     * Barbarian and Hammerfist depend on it. Likewise $12 + $1A inside
     * the window turn both back on rather than off. */
    uint64_t reset_us;       /* when the last $80 $01 was seen           */
    int  mouse_touched;      /* $08 or $12 seen inside the window        */
    int  both;               /* mouse + joystick reporting together      */
    int  mouse_off_cmd;      /* $12 seen (for the $12 + $1A quirk)       */
    int  joy_off_cmd;        /* $1A seen                                 */
    /* command parameter consumption */
    int  pending_cmd;
    int  pending_params;     /* params still to swallow                  */
    int  memload_left;       /* extra counted bytes for cmd 0x20         */
    uint8_t param[8];        /* the parameter bytes themselves           */
    int  param_n;
    /* $09 absolute mouse mode. ikbd_apply() only ever runs for commands
     * with NO parameters, so its $09/$0A cases were unreachable: the mode
     * was never recorded and relative packets kept being injected into a
     * guest expecting $F7 reports. Handled in ikbd_apply_params() now.  */
    int  abs_x, abs_y;
    int  abs_max_x, abs_max_y;
    int  abs_btn_action;     /* $07 param: bit0 report press, bit1 rel.  */
    int  abs_btn_latch;      /* $F7 button byte, latched since last read */
} ikbd = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .mouse_mode = MOUSE_REL, .y0_top = 1, .paused = 0, .joy_event = 1,
};

#define IKBD_RESET_WINDOW_US 63000     /* 502000 cycles at 8 MHz (Hatari) */

static int ikbd_in_reset_window(void)
{
    return now_us() - ikbd.reset_us < IKBD_RESET_WINDOW_US;
}

/* Joystick interrogation ($16) answer when nothing real will answer it:
 * a live IKBD replies $FD j0 j1. Queued from the CPU thread (the ring's
 * push lock covers that). Declared here, defined with the other CPU-side
 * helpers further down. */
static int quarantined(void);
static void ring_push_packet(const uint8_t *bytes, int n);
static _Atomic int joy_last_pkt[2];
static const char *acc_src = "";       /* debug ikbd: origin of the last data byte */

/* total parameter bytes following each IKBD command opcode */
static int ikbd_param_len(uint8_t cmd)
{
    switch (cmd)
    {
        case 0x80: return 1;                /* RESET (0x01)              */
        case 0x07: return 1;                /* set mouse button action   */
        case 0x09: return 4;                /* set absolute positioning  */
        case 0x0A: return 2;                /* set keycode mouse         */
        case 0x0B: return 2;                /* set threshold             */
        case 0x0C: return 2;                /* set scale                 */
        case 0x0E: return 5;                /* load mouse position       */
        case 0x17: return 1;                /* joystick monitoring       */
        case 0x19: return 6;                /* keycode joystick          */
        case 0x1B: return 6;                /* set time-of-day           */
        case 0x20: return 3;                /* memory load (+ counted)   */
        case 0x21: return 2;                /* memory read               */
        case 0x22: return 2;                /* controller execute        */
        default:   return 0;
    }
}

/* Clamp the tracked absolute position to the box set by $09. */
static void ikbd_abs_clamp(void)
{
    if (ikbd.abs_x < 0) ikbd.abs_x = 0;
    if (ikbd.abs_y < 0) ikbd.abs_y = 0;
    if (ikbd.abs_x > ikbd.abs_max_x) ikbd.abs_x = ikbd.abs_max_x;
    if (ikbd.abs_y > ikbd.abs_max_y) ikbd.abs_y = ikbd.abs_max_y;
}

/* $F7 absolute position report. Button byte is the latched
 * since-last-read set: b0 right down, b1 right up, b2 left down,
 * b3 left up. Caller holds ikbd.lock. */
static void ikbd_abs_report(void)
{
    uint8_t pkt[6];
    pkt[0] = 0xF7;
    pkt[1] = (uint8_t)ikbd.abs_btn_latch;
    pkt[2] = (uint8_t)((ikbd.abs_x >> 8) & 0xFF);
    pkt[3] = (uint8_t)(ikbd.abs_x & 0xFF);
    pkt[4] = (uint8_t)((ikbd.abs_y >> 8) & 0xFF);
    pkt[5] = (uint8_t)(ikbd.abs_y & 0xFF);
    ikbd.abs_btn_latch = 0;
    ring_push_packet(pkt, 6);
}

/* Effects of the commands that carry parameters. These never reached
 * ikbd_apply(), so until now $09/$0A/$07/$0E did nothing at all.
 * Caller holds ikbd.lock. */
static void ikbd_apply_params(uint8_t cmd)
{
    switch (cmd)
    {
        case 0x07:                      /* set mouse button action      */
            ikbd.abs_btn_action = ikbd.param[0];
            break;
        case 0x09:                      /* set absolute positioning     */
            ikbd.abs_max_x = (ikbd.param[0] << 8) | ikbd.param[1];
            ikbd.abs_max_y = (ikbd.param[2] << 8) | ikbd.param[3];
            ikbd.abs_x = ikbd.abs_y = 0;
            ikbd.abs_btn_latch = 0;
            ikbd.mouse_mode = MOUSE_ABS;
            break;
        case 0x0A:                      /* set keycode mouse            */
            ikbd.mouse_mode = MOUSE_KEYCODE;
            break;
        case 0x0E:                      /* load position: fill,xh,xl,yh,yl */
            ikbd.abs_x = (ikbd.param[1] << 8) | ikbd.param[2];
            ikbd.abs_y = (ikbd.param[3] << 8) | ikbd.param[4];
            ikbd_abs_clamp();
            break;
        default: break;
    }
}

static void ikbd_apply(uint8_t cmd)
{
    if (pst_dbg_ikbd)
        printf("[IKBD] cmd $%02X\n", cmd);
    /* a monitoring mode ($17/$18) lasts until the next real command */
    if (cmd != 0x18 && cmd != 0x11 && cmd != 0x13)
        joy_usb_monitor_set(JOY_MON_OFF, 0);
    switch (cmd)
    {
        case 0x18:
            /* fire button monitoring: joystick 1's fire, eight samples a
             * byte, continuously - and nothing else */
            joy_usb_monitor_set(JOY_MON_FIRE, 1);
            ikbd.joy_event  = 0;
            ikbd.mouse_mode = MOUSE_OFF;
            break;
        case 0x08:
            ikbd.mouse_mode = MOUSE_REL;
            if (ikbd_in_reset_window())
                ikbd.mouse_touched = 1;
            joy_usb_resend();               /* fire moves to the mouse */
            break;
        case 0x09: ikbd.mouse_mode = MOUSE_ABS;              break;
        case 0x0A: ikbd.mouse_mode = MOUSE_KEYCODE;          break;
        case 0x12:
            ikbd.mouse_mode = MOUSE_OFF;
            ikbd.mouse_off_cmd = 1;
            if (ikbd_in_reset_window())
            {
                ikbd.mouse_touched = 1;
                if (ikbd.joy_off_cmd)           /* $1A then $12: both on */
                {
                    ikbd.mouse_mode = MOUSE_REL;
                    ikbd.joy_event  = 1;
                    ikbd.both       = 1;
                }
            }
            joy_usb_resend();               /* fire moves to the stick */
            break;
        case 0x0D:
            /* interrogate absolute mouse position. Only answer when no
             * real IKBD is there to answer for us - same rule as $16. */
            if (ikbd.mouse_mode == MOUSE_ABS && quarantined())
                ikbd_abs_report();
            break;
        case 0x0F: ikbd.y0_top = 0;                          break;
        case 0x10: ikbd.y0_top = 1;                          break;
        case 0x11: ikbd.paused = 0; joy_usb_resend();        break;
        case 0x13: ikbd.paused = 1;                          break;
        case 0x14:
            /* joystick event reporting: on a real IKBD this also turns
             * the mouse OFF, unless the reset quirk above applies */
            ikbd.joy_event = 1;
            if (ikbd_in_reset_window() && ikbd.mouse_touched)
            {
                ikbd.mouse_mode = MOUSE_REL;
                ikbd.both = 1;
            }
            else
                ikbd.mouse_mode = MOUSE_OFF;
            /* the IKBD forgets its previous joystick state here and
             * reports the current one straight away */
            atomic_store(&joy_last_pkt[0], -1);
            atomic_store(&joy_last_pkt[1], -1);
            joy_usb_resend();
            break;
        case 0x15: ikbd.joy_event = 0;                       break;
        case 0x1C:
            /* time-of-day: the real IKBD's answer is rewritten on its way
             * in (ikbd_clock.c); with none to rewrite, answer for it */
            if (quarantined())
            {
                uint8_t r[7];
                ikbd_clock_packet(r);
                ring_push_packet(r, 7);
            }
            break;
        case 0x16:
            /* interrogation: the real IKBD answers when present; when it
             * is quarantined nobody would, so answer with our pads */
            if (quarantined())
            {
                uint8_t r[3] = { 0xFD, joy_usb_state(0), joy_usb_state(1) };
                ring_push_packet(r, 3);
            }
            break;
        case 0x1A:
            ikbd.joy_event = 0;
            ikbd.joy_off_cmd = 1;
            if (ikbd_in_reset_window() && ikbd.mouse_off_cmd)
            {                                   /* $12 then $1A: both on */
                ikbd.mouse_mode = MOUSE_REL;
                ikbd.joy_event  = 1;
                ikbd.both       = 1;
            }
            break;
        default: break;
    }
}

/* ------------------------------------------------------------------ */
/* Native mouse: fewer IKBD reports, same pointer speed                */
/*                                                                     */
/* The level-6 interrupts a moving mouse costs are raised by the REAL  */
/* MFP, because the real ACIA latched a byte. By the time this file    */
/* sees that byte the interrupt has already been taken, so dropping or */
/* rewriting it here saves nothing. The only way to spend fewer        */
/* interrupts is to make the IKBD send fewer bytes - and IKBD command  */
/* 0x0B (set relative mouse threshold) does exactly that: it withholds */
/* a report until accumulated motion exceeds the threshold, so N costs */
/* roughly 1/N the packets for the same hand movement. At 7812.5 baud, */
/* 8N1, three bytes a packet, the stream tops out near 260 packets/s = */
/* ~780 level-6/s, on top of Timer C's 200/s.                          */
/*                                                                     */
/* The threshold BATCHES motion, it does not shrink it: the report      */
/* carries the full accumulated delta, so total distance is unchanged   */
/* and only the granularity gets coarser. Scaling therefore defaults to */
/* 1 - an earlier version defaulted it to N "to compensate", which made */
/* the pointer travel N times too far in N*N-count steps and was very   */
/* hard to position. SCALE is a speed preference, not a correction.     */
/*                                                                     */
/*   PISTORM_MOUSE_THRESH=N   1..15. 0 or unset = feature off entirely */
/*   PISTORM_MOUSE_SCALE=M    delta multiplier, default 1 (unscaled)   */
/*                                                                     */
/* Real IKBD bytes only. Injected USB packets are generated host-side  */
/* and cost no real interrupt, so they are left exactly as they are.   */
/*                                                                     */
/* This works with or without "kbd usb". Wanting a quieter native      */
/* mouse is not a reason to take on the USB injection layer and its    */
/* presence detection - that machinery can quarantine the real ACIA    */
/* and drop you to USB-only input, which is the opposite of what       */
/* someone asking for a better NATIVE mouse wants. So there are two    */
/* thin drivers over the same threshold/scale state:                   */
/*                                                                     */
/*   kbd usb ON  - hooks inside kbd_usb_acia_data_shim/tx_snoop, and   */
/*                 the extra presence guards apply because that state  */
/*                 exists and is meaningful;                           */
/*   kbd usb OFF - kbd_native_* below, called directly from the ACIA   */
/*                 paths in emulator.c. No presence detection, no      */
/*                 quarantine, no RIE handling - nothing to upset,     */
/*                 because none of it is running.                      */
/* ------------------------------------------------------------------ */

static int      mouse_thresh = -1;      /* -1 = env not read yet        */
static int      mouse_scale  = 1;
static uint8_t  thresh_tx[3];
static int      thresh_tx_left;         /* bytes of 0x0B x y still due  */
static uint64_t thresh_due_us;
static int      mouse_pkt_left;         /* dx/dy bytes still expected   */
/* native-path command tracker (see kbd_native_* below) */
static int      nat_cmd;
static int      nat_params;
static int      nat_memload;
static int      nat_mouse_rel = 1;      /* IKBD powers up relative      */

static void mouse_cfg_init(void)
{
    mouse_thresh = pst_mouse_thresh;
    if (mouse_thresh < 0)  mouse_thresh = 0;
    if (mouse_thresh > 15) mouse_thresh = 15;

    mouse_scale = pst_mouse_scale;
    if (mouse_scale < 1)  mouse_scale = 1;
    if (mouse_scale > 16) mouse_scale = 16;

    if (mouse_thresh)
        printf("[KBD] native mouse: IKBD threshold %d, delta scale %d\n",
               mouse_thresh, mouse_scale);
}

static void mouse_thresh_arm(uint64_t delay_us);

/*
 * The settings accessory changed pst_mouse_thresh / _scale. The scale is
 * read on every packet so it takes at once; the threshold is a command
 * the real IKBD has to be told about, so re-arm the 0x0B.
 */
void kbd_usb_mouse_cfg_changed(void)
{
    mouse_cfg_init();
    mouse_thresh_arm(50000);
}

/* Queue "0x0B thresh thresh" to the real IKBD, not before now+delay -
 * after a reset the controller needs time before it will listen. */
static void mouse_thresh_arm(uint64_t delay_us)
{
    if (mouse_thresh <= 0)
        return;
    thresh_tx[0] = 0x0B;
    thresh_tx[1] = (uint8_t) mouse_thresh;
    thresh_tx[2] = (uint8_t) mouse_thresh;
    thresh_tx_left = 3;
    thresh_due_us  = now_us() + delay_us;
}

/* One byte per call at most. Called from the guest's ACIA read path, so
 * it is already serialised against the guest's own ACIA writes.
 *
 * The guards matter more than the write does. Injecting a byte at the
 * wrong moment makes the IKBD answer oddly, or not at all, and the
 * presence detector reads that as a missing or noisy keyboard - it
 * quarantines the real ACIA and drops to USB input only. So:
 *
 *   - only ever talk to a keyboard already confirmed PRESENT. UNKNOWN
 *     means detection has not finished; ABSENT means it is quarantined
 *     and a write would be pointless anyway;
 *   - never while the reset probe is armed. That window exists to hear
 *     the IKBD's 0xF1 answer, and a command arriving inside it is the
 *     most direct way to make a healthy keyboard look dead;
 *   - never part-way through a command the guest is sending, checked
 *     under ikbd.lock rather than racing the snoop that maintains it.
 */
/* Shared tail: emit one queued byte if the transmitter will take it. */
static void mouse_thresh_tx_one(void)
{
    uint8_t st = ps_acia_kbd_read8(KBD_ACIA_CTRL_ADDR);

    if (!(st & ACIA_TDRE))
        return;                         /* transmitter still busy       */
    ps_write_8(KBD_ACIA_DATA_ADDR, thresh_tx[3 - thresh_tx_left]);
    if (--thresh_tx_left == 0)
        printf("[KBD] native mouse: IKBD threshold %d applied\n", mouse_thresh);
}

/* USB path. */
static void mouse_thresh_pump(void)
{
    int busy;

    if (thresh_tx_left <= 0 || now_us() < thresh_due_us)
        return;
    if (atomic_load_explicit(&real_state, memory_order_relaxed) != IKBD_PRESENT)
        return;
    if (atomic_load_explicit(&reset_probe_armed, memory_order_relaxed))
        return;

    pthread_mutex_lock(&ikbd.lock);
    busy = (ikbd.pending_params > 0 || ikbd.memload_left > 0);
    pthread_mutex_unlock(&ikbd.lock);
    if (busy)
        return;

    mouse_thresh_tx_one();
}

/* Native path. None of the presence state above exists or is maintained
 * when USB injection is off, so the guards are just the post-reset delay
 * and not interleaving into a command the guest is sending. Nothing here
 * can quarantine anything, because there is no quarantine. */
static void mouse_native_pump(void)
{
    if (thresh_tx_left <= 0 || now_us() < thresh_due_us)
        return;
    if (nat_params > 0 || nat_memload > 0)
        return;
    mouse_thresh_tx_one();
}

/* Scale the dx/dy of a relative mouse packet on its way to the guest.
 * 0xF8..0xFB is the header (buttons in bits 0-1) followed by two signed
 * bytes. Only engaged in relative mode - in absolute or keycode mode
 * those byte values mean something else entirely. mouse_mode is written
 * under ikbd.lock by a single writer; a stale read here costs at worst
 * one mis-scaled packet across a mode change. */
static uint8_t mouse_scale_byte_mode(uint8_t v, int relative)
{
    if (mouse_thresh <= 0 || mouse_scale <= 1)
        return v;

    if (mouse_pkt_left > 0)
    {
        int d = (int)(int8_t) v * mouse_scale;
        if (d >  127) d =  127;
        if (d < -128) d = -128;
        mouse_pkt_left--;
        return (uint8_t)(int8_t) d;
    }
    if (v >= 0xF8 && v <= 0xFB && relative)
        mouse_pkt_left = 2;
    return v;
}

static uint8_t mouse_scale_byte(uint8_t v)
{
    return mouse_scale_byte_mode(v, ikbd.mouse_mode == MOUSE_REL);
}

/* ------------------------------------------------------------------ */
/* Real mouse: a worn button switch                                    */
/*                                                                     */
/* A worn ST mouse switch drops out while held: in a drag the IKBD     */
/* reports the left button up for 15-20 ms, then down again (traced:   */
/* clean packets, no ACIA errors - it is the mouse). GEM takes that as */
/* a drop, or, early in the press, as a double click that opens the    */
/* file. So a RELEASE is passed on only once the button has stayed up  */
/* for PISTORM_MOUSE_DEBOUNCE ms; a press inside that time means the   */
/* release was a drop-out, and the guest never sees it. Presses go     */
/* through at once (a bounce after one is a short release, caught by   */
/* the same rule). The packet's dx/dy are untouched.                   */
/*                                                                     */
/* A held-back release that no later packet confirms (button let go    */
/* with the mouse still) is sent by the input thread as its own packet */
/* when the time is up - so the hold needs the USB/Bluetooth injection */
/* layer ("kbd usb", or gamepads, on). Without it nothing can be sent  */
/* later, and releases pass straight through (trace still works).      */
/*                                                                     */
/*   PISTORM_MOUSE_DEBOUNCE=ms   0 = off, default 40, max 150          */
/*   PISTORM_MOUSE_TRACE=1       one line per button change seen       */
/*   PISTORM_MOUSE_TRACE=2       ... and every real IKBD packet, with   */
/*                               its time, length and the ACIA's error  */
/*                               flags (an overrun means a lost byte)   */
/*                                                                     */
/* Real IKBD bytes only, relative mode only. Only header bytes are     */
/* looked at; the packet tracker skips the data bytes of every IKBD    */
/* packet so a dy of -8..-5 is never read as a header.                 */
/* ------------------------------------------------------------------ */

static int      db_ms = -1;             /* -1 = env not read yet        */
static int      db_trace;
static int      db_skip;                /* data bytes of the packet     */
static uint8_t  db_state;               /* accepted button bits         */
static uint64_t db_at[2];               /* last accepted change, per bit */
static uint8_t  db_pend;                /* bits whose release is held   */
static uint64_t db_pend_at[2];          /* ... since                    */
static _Atomic int db_inject_ok;        /* input thread can send later  */
static pthread_mutex_t db_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t db_t0;
static char     pk_txt[64];             /* trace 2: the packet so far   */
static int      pk_len;
static uint8_t  pk_err;
static uint64_t pk_at, pk_prev;

static void pk_flush(void)
{
    if (!pk_len)
        return;
    printf("[IKBD] %9.1f ms  +%7.1f  %-26s%s%s%s\n",
           (pk_at - db_t0) / 1000.0, (pk_at - pk_prev) / 1000.0, pk_txt,
           (pk_err & ACIA_OVRN) ? " OVERRUN" : "",
           (pk_err & ACIA_FE) ? " FRAMING" : "",
           (pk_err & ACIA_PE) ? " PARITY" : "");
    pk_prev = pk_at;
    pk_len = 0;
    pk_err = 0;
}

static void pk_byte(uint8_t v, uint8_t rs, int start)
{
    if (start)
        pk_flush();
    if (!pk_len)
        pk_at = now_us();
    if (pk_len < (int)sizeof pk_txt - 4)
        pk_len += snprintf(pk_txt + pk_len, sizeof pk_txt - pk_len,
                           "%s%02X", pk_len ? " " : "", v);
    pk_err |= rs;
}

static void debounce_init(void)
{
    const char *e = getenv("PISTORM_MOUSE_DEBOUNCE");
    db_ms = e && *e ? atoi(e) : 40;
    if (db_ms < 0)   db_ms = 0;
    if (db_ms > 150) db_ms = 150;
    e = getenv("PISTORM_MOUSE_TRACE");
    db_trace = e && (*e == '1' || *e == '2') ? *e - '0' : 0;
    db_t0 = now_us();
    printf("[KBD] mouse button: a release counts after %d ms up%s\n", db_ms,
           db_trace ? ", trace on" : "");
}

int kbd_mouse_debounce_on(void)
{
    if (db_ms < 0)
        debounce_init();
    return db_ms > 0 || db_trace;
}

/* data bytes following an IKBD packet header */
static int ikbd_pkt_len(uint8_t v)
{
    switch (v) {
    case 0xF6: return 7;                /* status report                */
    case 0xF7: return 5;                /* absolute mouse               */
    case 0xF8: case 0xF9: case 0xFA: case 0xFB: return 2;
    case 0xFC: return 6;                /* time of day                  */
    case 0xFD: return 2;                /* both joysticks               */
    case 0xFE: case 0xFF: return 1;     /* joystick event               */
    default:   return 0;                /* key make/break               */
    }
}

/* One FRESH real byte on its way to the guest. */
static uint8_t mouse_debounce(uint8_t v, int relative, uint8_t rs)
{
    if (db_ms < 0)
        debounce_init();
    if (db_skip > 0) {
        db_skip--;
        if (db_trace == 2) {
            pk_byte(v, rs, 0);
            if (!db_skip)
                pk_flush();
        }
        return v;
    }
    db_skip = ikbd_pkt_len(v);
    if (db_trace == 2) {
        pk_byte(v, rs, 1);
        if (!db_skip)
            pk_flush();
    }
    if (!relative || v < 0xF8 || v > 0xFB || (db_ms <= 0 && !db_trace))
        return v;

    uint64_t now = now_us();
    uint8_t  in = v & 3;
    int hold = db_ms > 0 && atomic_load(&db_inject_ok);

    pthread_mutex_lock(&db_lock);
    for (int b = 0; b < 2; b++) {
        uint8_t m = (uint8_t)(1 << b);
        const char *nm = b ? "left" : "right";
        double t = (now - db_t0) / 1000.0;
        if (in & m) {                           /* reported down        */
            if (db_pend & m) {                  /* a drop-out, swallowed */
                db_pend &= (uint8_t)~m;
                if (db_trace)
                    printf("[MOUSE] %8.1f ms  %s down again after %.1f ms up - drop-out, not passed on\n",
                           t, nm, (now - db_pend_at[b]) / 1000.0);
            } else if (!(db_state & m)) {
                db_state |= m;
                if (db_trace)
                    printf("[MOUSE] %8.1f ms  %s down  %.1f ms after the last change\n",
                           t, nm, (now - db_at[b]) / 1000.0);
                db_at[b] = now;
            }
        } else if (db_state & m) {              /* reported up          */
            if (!hold) {
                db_state &= (uint8_t)~m;
                if (db_trace)
                    printf("[MOUSE] %8.1f ms  %s up    %.1f ms after the last change\n",
                           t, nm, (now - db_at[b]) / 1000.0);
                db_at[b] = now;
            } else if (!(db_pend & m)) {
                db_pend |= m;
                db_pend_at[b] = now;
            } else if (now - db_pend_at[b] >= (uint64_t)db_ms * 1000u) {
                db_pend &= (uint8_t)~m;
                db_state &= (uint8_t)~m;
                if (db_trace)
                    printf("[MOUSE] %8.1f ms  %s up    after %.1f ms down, %.1f ms up\n",
                           t, nm, (db_pend_at[b] - db_at[b]) / 1000.0,
                           (now - db_pend_at[b]) / 1000.0);
                db_at[b] = now;
            }
        }
    }
    uint8_t out = db_state;
    pthread_mutex_unlock(&db_lock);
    return (uint8_t)(0xF8 | out);
}

/* Input thread, every few ms: a held release whose time is up and that
 * no real packet has confirmed goes to the guest as its own packet. */
static void mouse_debounce_tick(void)
{
    uint8_t pkt[3];
    int send = 0;

    atomic_store(&db_inject_ok, 1);
    if (db_ms <= 0 || !db_pend)
        return;
    if (ikbd.mouse_mode != MOUSE_REL) {         /* no relative packet now */
        db_pend = 0;
        return;
    }
    uint64_t now = now_us();
    pthread_mutex_lock(&db_lock);
    for (int b = 0; b < 2; b++) {
        uint8_t m = (uint8_t)(1 << b);
        if ((db_pend & m) && now - db_pend_at[b] >= (uint64_t)db_ms * 1000u) {
            db_pend &= (uint8_t)~m;
            db_state &= (uint8_t)~m;
            if (db_trace)
                printf("[MOUSE] %8.1f ms  %s up    after %.1f ms down, %.1f ms up (sent)\n",
                       (now - db_t0) / 1000.0, b ? "left" : "right",
                       (db_pend_at[b] - db_at[b]) / 1000.0,
                       (now - db_pend_at[b]) / 1000.0);
            db_at[b] = now;
            send = 1;
        }
    }
    pkt[0] = (uint8_t)(0xF8 | db_state);
    pthread_mutex_unlock(&db_lock);
    if (send) {
        pkt[1] = pkt[2] = 0;
        ring_push_packet(pkt, 3);
    }
}

/* ---- native path: used when "kbd usb" is OFF ---------------------- */
/* Its own tiny command tracker, because kbd_usb_tx_snoop() returns
 * immediately when USB is disabled and so ikbd.pending_params is not
 * maintained. Everything else - the threshold queue, the scaling - is
 * shared with the USB path above. */

int kbd_native_mouse_enabled(void)
{
    if (mouse_thresh < 0)
        mouse_cfg_init();
    return mouse_thresh > 0;
}

/* Native path: does anything need to see the guest's IKBD commands? */
int kbd_native_tx_wanted(void)
{
    return kbd_native_mouse_enabled() || ikbd_clock_on();
}

/* Guest -> IKBD. Track command boundaries so our own byte is never
 * interleaved into one, and re-arm whenever the guest resets the
 * controller or sets a threshold of its own. */
void kbd_native_tx_snoop(uint8_t v)
{
    ikbd_clock_tx(v);
    if (mouse_thresh <= 0)
        return;

    if (nat_memload > 0)
    {
        nat_memload--;
        return;
    }
    if (nat_params > 0)
    {
        nat_params--;
        if (nat_cmd == 0x80 && v == 0x01)
        {
            /* full IKBD reset: back to threshold 1,1 and relative mode.
             * Leave it well alone until the controller has settled. */
            nat_mouse_rel = 1;
            mouse_pkt_left = 0;
            mouse_thresh_arm(RESET_ANSWER_US + 200000);
        }
        if (nat_cmd == 0x20 && nat_params == 0)
            nat_memload = v;
        if (nat_params == 0 && nat_cmd != 0x20)
        {
            if (nat_cmd == 0x0B)        /* guest replaced ours */
                mouse_thresh_arm(2000);
            nat_cmd = 0;
        }
        return;
    }

    nat_params = ikbd_param_len(v);
    if (nat_params > 0)
    {
        nat_cmd = v;
        return;
    }
    switch (v)
    {
        case 0x08: nat_mouse_rel = 1; break;   /* relative reporting  */
        case 0x09: case 0x0A: case 0x12:
                   nat_mouse_rel = 0; break;   /* absolute/keycode/off */
        default: break;
    }
}

/* IKBD -> guest. One byte, already read from the ACIA by the caller.
 * First call: the STBOX divert - while the sandbox window is focused the
 * real IKBD's output (keys, mouse and joystick packets, raw) is its. The
 * main guest already saw RDRF in the status register, so it must be
 * handed SOMETHING: a release code for scancode 0, which no TOS or MiNT
 * keyboard handler acts on (a key-up of a key that does not exist). Not
 * $FF: that is the joystick-1 event header and would eat the next real
 * byte as joystick state when routing hands the stream back. */
#define IKBD_DIVERTED_BYTE 0x80
static uint8_t nat_last;
uint8_t kbd_native_rx_filter(uint8_t v, int fresh)
{
    if (raw_main_pending >= 0)
    {
        v = (uint8_t)raw_main_pending;   /* decided already: the main guest's */
        raw_main_pending = -1;
    }
    else if (stbox_divert_real_byte(v))
    {
        mouse_pkt_left = 0;            /* scaler restarts at the next header */
        db_skip = 0;                   /* ... and so does the debounce */
        return IKBD_DIVERTED_BYTE;
    }
    if (fresh)
        nat_last = v = mouse_debounce(v, nat_mouse_rel, 0);
    else if (kbd_mouse_debounce_on())
        v = nat_last;                   /* the chip repeats: as we sent it */
    if (mouse_thresh <= 0)
        return v;
    if (thresh_tx_left > 0)
        mouse_native_pump();
    return mouse_scale_byte_mode(v, nat_mouse_rel);
}

static void ikbd_reset_state(void)
{
    joy_usb_monitor_set(JOY_MON_OFF, 0);
    ikbd.mouse_mode = MOUSE_REL;
    ikbd.y0_top = 1;
    ikbd.paused = 0;
    ikbd.joy_event = 1;
    ikbd.reset_us = now_us();
    ikbd.mouse_touched = ikbd.both = 0;
    ikbd.mouse_off_cmd = ikbd.joy_off_cmd = 0;
    ikbd.pending_cmd = 0;
    ikbd.pending_params = 0;
    ikbd.memload_left = 0;
    ikbd.param_n = 0;
    ikbd.abs_x = ikbd.abs_y = 0;
    ikbd.abs_max_x = ikbd.abs_max_y = 0;
    ikbd.abs_btn_action = ikbd.abs_btn_latch = 0;
    /* flush anything queued under the old mode */
    atomic_store(&ring_head, atomic_load(&ring_tail));
    atomic_store(&in_packet, 0);
    /* a reset returns the IKBD to threshold 1,1 - put ours back once the
     * controller has finished resetting */
    mouse_pkt_left = 0;
    mouse_thresh_arm(RESET_ANSWER_US);
}

void kbd_usb_tx_snoop(uint8_t v)
{
    if (!KBD_USB_enabled)
        return;
    ikbd_clock_tx(v);

    pthread_mutex_lock(&ikbd.lock);

    if (ikbd.memload_left > 0)
    {
        ikbd.memload_left--;
    }
    else if (ikbd.pending_params > 0)
    {
        if (ikbd.param_n < (int)sizeof ikbd.param)
            ikbd.param[ikbd.param_n++] = v;
        ikbd.pending_params--;
        if (ikbd.pending_cmd == 0x80 && v == 0x01)
        {
            ikbd_reset_state();
            /* Arm the presence probe: a live IKBD answers a reset with
             * 0xF1 within a few hundred ms. Silence means no keyboard.
             * This is the only route back out of quarantine, so open the
             * real receiver's interrupt for the duration of the window -
             * otherwise a keyboard that HAS been reconnected can never be
             * heard, because quarantine keeps RIE clear. A few hundred ms
             * of noise is a fair price for being able to recover at all. */
            const int was_quarantined = quarantined();
            atomic_store(&probe_saw_clean, 0);
            atomic_store(&reset_probe_due, now_us() + RESET_ANSWER_US);
            /* only auto-detect resolves a probe; armed under a forced
             * mode it would never close (and would hold back the native
             * mouse threshold, which waits for it) */
            atomic_store(&reset_probe_armed, kbd_usb_force_mode == 0);
            atomic_store(&real_good_run, 0);
            atomic_store(&rate_hot_wins, 0);
            atomic_store(&rate_win_bytes, 0);
            if (was_quarantined)
            {
                /* Only open the real receiver for the probe in AUTO mode.
                 * Under forced standalone we are never leaving quarantine,
                 * so a probe window would be 400ms of pointless IRQ storm
                 * on every guest reset. */
                if (kbd_usb_force_mode == 0)
                    real_acia_set_rie(1);
                /* Nothing real will answer if the line is dead, so answer
                 * for it - otherwise TOS waits out its own timeout. */
                static const uint8_t ack = 0xF1;
                ring_push_packet(&ack, 1);
            }
        }
        if (ikbd.pending_cmd == 0x20 && ikbd.pending_params == 0)
            ikbd.memload_left = v;          /* 3rd param = byte count    */
        if (ikbd.pending_params == 0 && ikbd.pending_cmd != 0x20)
        {
            /* The guest just set its own mouse threshold, which replaces
             * ours. Put ours back, or the saving silently disappears the
             * first time TOS or an app touches the mouse parameters. */
            if (pst_dbg_ikbd)
                printf("[IKBD] cmd $%02X (last param $%02X)\n", ikbd.pending_cmd, v);
            if (ikbd.pending_cmd == 0x0B)
                mouse_thresh_arm(2000);
            /* joystick monitoring: both sticks every v/100 s, nothing
             * else reported, until the next command */
            if (ikbd.pending_cmd == 0x17)
            {
                joy_usb_monitor_set(JOY_MON_JOY, v);
                ikbd.joy_event  = 0;
                ikbd.mouse_mode = MOUSE_OFF;
            }
            else
                ikbd_apply_params((uint8_t)ikbd.pending_cmd);
            ikbd.pending_cmd = 0;
        }
    }
    else
    {
        int n = ikbd_param_len(v);
        if (n > 0)
        {
            ikbd.pending_cmd = v;
            ikbd.pending_params = n;
            ikbd.param_n = 0;
        }
        else
        {
            ikbd_apply(v);
        }
    }

    pthread_mutex_unlock(&ikbd.lock);
}

void kbd_usb_ctrl_snoop(uint8_t v)
{
    if (!KBD_USB_enabled)
        return;
    if ((v & 0x03) == 0x03)                 /* 6850 master reset         */
    {
        pthread_mutex_lock(&ikbd.lock);
        atomic_store(&ring_head, atomic_load(&ring_tail));
        atomic_store(&in_packet, 0);
        pthread_mutex_unlock(&ikbd.lock);
    }
}

/* (MFP register snooping moved wholesale to mfp_hub_write_snoop.) */

/* ------------------------------------------------------------------ */
/* consumer side (CPU thread) + observer (ipl_task)                    */
/* ------------------------------------------------------------------ */

/* the byte at the head of the ring is due (pacing, packet order) - this
 * is what raises the interrupt.
 *
 * Every byte, the rest of a packet included, waits out the serial link:
 * 1.28 ms after the previous one at 7812.5 bps. The rest of a packet
 * used to be released the instant its first byte was read, so that no
 * real-IKBD byte could land between header and state - but that gave a
 * game 40 us between the two interrupts where the hardware gives it
 * 1.28 ms, and Xenon 2 does something in that time it needs. The packet
 * still goes ahead of real bytes (priority) once it has started. */
static int rx_priority_level(void)
{
    return KBD_USB_enabled &&
           atomic_load_explicit(&in_packet, memory_order_relaxed) &&
           ring_used() > 0 &&
           now_us() >= atomic_load_explicit(&next_ready_us, memory_order_relaxed);
}

static int rx_ready_level(void)
{
    if (!KBD_USB_enabled || ring_used() == 0)
        return 0;

    uint64_t t = now_us();
    if (t < atomic_load_explicit(&next_ready_us, memory_order_relaxed))
        return 0;                            /* serial pacing             */

    if (!atomic_load_explicit(&in_packet, memory_order_relaxed))
    {
        /* starting a new packet: require the real stream to be quiet    */
        if (t < atomic_load_explicit(&real_quiet_us, memory_order_relaxed))
            return 0;
    }
    return 1;
}

/*
 * When the guest may SEE the byte (status RDRF, data register).
 *
 * On the real chip a byte lands, RDRF and the IRQ assert together, and
 * the CPU takes the interrupt before it can run more than an instruction
 * or two - the handler reads the byte. Here the interrupt is raised
 * through the MFP hub and taken a little later, and in that gap a game
 * whose main loop polls $FFFC02 (Xenon 2 does, every 10 us) can read the
 * byte first. Then the handler runs, finds the NEXT byte - a joystick
 * state without its $FF header - and takes it for a key: state $01 is
 * ESC. So a due byte stays hidden from status and data until the hub
 * has acknowledged the channel-6 interrupt for it, or 100 us have
 * passed (a game that polls with the interrupt masked still gets it).
 */
#define INJ_GRACE_US 100
static uint32_t inj_seen_head = ~0u;        /* ring_head the times are for */
static uint64_t inj_ready_at;               /* when it became due          */
static _Atomic int inj_iacked;

static int head_visible(void)
{
    uint32_t h = atomic_load_explicit(&ring_head, memory_order_relaxed);
    uint64_t t = now_us();
    if (h != inj_seen_head)
    {
        inj_seen_head = h;
        inj_ready_at  = t;
        atomic_store(&inj_iacked, 0);
    }
    return atomic_load(&inj_iacked) || t - inj_ready_at >= INJ_GRACE_US;
}

void kbd_usb_note_iack(void)
{
    atomic_store(&inj_iacked, 1);
}

int kbd_usb_rx_priority(void)
{
    return rx_priority_level() && head_visible();
}

int kbd_usb_rx_ready(void)
{
    return rx_ready_level() && head_visible();
}

uint8_t kbd_usb_rx_read(void)
{
    uint32_t h = atomic_load_explicit(&ring_head, memory_order_relaxed);
    if (((atomic_load_explicit(&ring_tail, memory_order_acquire) - h) & RING_MASK) == 0)
        return 0;                            /* defensive: empty          */

    uint16_t e = ring[h & RING_MASK];
    atomic_store_explicit(&ring_head, h + 1, memory_order_release);

    /* peek: are we now mid-packet? (next entry exists, not pkt start)   */
    uint32_t t2 = atomic_load_explicit(&ring_tail, memory_order_acquire);
    int mid = ((t2 - (h + 1)) & RING_MASK) != 0 &&
              !(ring[(h + 1) & RING_MASK] & PKT_START);
    atomic_store_explicit(&in_packet, mid, memory_order_relaxed);

    atomic_store_explicit(&next_ready_us, now_us() + IKBD_BYTE_US,
                          memory_order_relaxed);
    kbd_usb_stat_injected_bytes++;
    /* the guest took a joystick packet header: the way to see whether a
     * game reads what the pad queued */
    acc_src = "injected";
    return (uint8_t)e;
}

void kbd_usb_note_real_rx(void)
{
    if (!KBD_USB_enabled)
        return;
    atomic_store_explicit(&real_quiet_us, now_us() + REAL_QUIET_US,
                          memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/* Real IKBD presence detection + quarantine                           */
/*                                                                      */
/* With the ST keyboard unplugged the 6850's RX pin floats: noise gets  */
/* framed as bytes, so the ACIA sits there with framing/overrun errors  */
/* set and garbage in RDRF. Passed to TOS that garbage becomes nonsense */
/* scancodes, an overflowing keyboard buffer and the constant bell -    */
/* and it also starves the injected stream, because the merge logic     */
/* defers to real bytes.                                                */
/*                                                                      */
/* So: watch the real receiver, and when it looks dead-or-noisy rather  */
/* than like an IKBD, QUARANTINE it - drain the ACIA (which also clears */
/* its IRQ, stopping the real GPIP4 storm) and hide it from the guest.  */
/* Clean real traffic reappearing flips straight back to merge mode, so */
/* hot-plugging the ST keyboard back in works without a restart.        */
/* ------------------------------------------------------------------ */

/* Called on every guest ACIA status read. Only the reset-probe timeout
 * lives here: RDRF and the error flags persist in the 6850 until RDR is
 * read, so a polling guest would see the SAME byte dozens of times.
 * Classification therefore happens per consumed byte, below. */
static void real_observe_status(uint8_t rs)
{
    (void)rs;
    if (kbd_usb_force_mode != 0)
        return;
    if (!atomic_load_explicit(&reset_probe_armed, memory_order_relaxed) ||
        now_us() <= atomic_load_explicit(&reset_probe_due, memory_order_relaxed))
        return;

    /* Probe window closed. A real IKBD answers a reset within a few
     * hundred ms; silence (or nothing but noise) means there is nobody
     * on the other end. This is the ONLY way back out of quarantine. */
    atomic_store_explicit(&reset_probe_armed, 0, memory_order_relaxed);
    const int clean = atomic_exchange(&probe_saw_clean, 0);
    real_state_set(clean ? IKBD_PRESENT : IKBD_ABSENT);
}

/* Classify one byte actually taken out of the real receiver.
 *
 * Error flags alone are NOT a sufficient test: a floating RX line produces
 * plenty of noise that happens to frame cleanly, and an earlier version of
 * this code counted those as proof of a live keyboard - so it stayed in
 * merge mode and kept feeding TOS garbage.
 *
 * The reliable discriminator is throughput. A real IKBD is silent unless
 * you touch it, and is hard-limited to ~780 bytes/s by the 7812.5 bps link;
 * even continuous mouse movement sits near 300 B/s. A floating line streams
 * at close to line rate without pause. So: sustained flood => no keyboard. */
static void real_byte_consumed(uint8_t rs)
{
    /* An explicit mode from the config is a decision, not a hint - don't
     * let detection second-guess it (and save the work while we're here). */
    if (kbd_usb_force_mode != 0)
        return;

    const uint64_t t = now_us();

    if (rs & ACIA_ERRS)
    {
        atomic_store_explicit(&real_good_run, 0, memory_order_relaxed);
        if (atomic_fetch_add(&real_err_run, 1) + 1 >= ERR_RUN_TO_ABSENT &&
            atomic_load_explicit(&real_state, memory_order_relaxed) != IKBD_ABSENT)
            real_state_set(IKBD_ABSENT);
    }
    else
    {
        atomic_store_explicit(&real_err_run, 0, memory_order_relaxed);
        /* Positive evidence of a live keyboard, but only from a cold start
         * or inside a reset probe - see the comment on recovery below. */
        if (atomic_load_explicit(&reset_probe_armed, memory_order_relaxed))
            atomic_store_explicit(&probe_saw_clean, 1, memory_order_relaxed);
        if (atomic_fetch_add(&real_good_run, 1) + 1 >= GOOD_RUN_TO_PRESENT &&
            atomic_load_explicit(&real_state, memory_order_relaxed) == IKBD_UNKNOWN)
            real_state_set(IKBD_PRESENT);
    }

    /* --- rate window --- */
    uint64_t ws = atomic_load_explicit(&rate_win_start, memory_order_relaxed);
    if (ws == 0)
    {
        atomic_store_explicit(&rate_win_start, t, memory_order_relaxed);
    }
    else if (t - ws >= 1000000)
    {
        const uint32_t n = atomic_exchange(&rate_win_bytes, 0);
        atomic_store_explicit(&rate_win_start, t, memory_order_relaxed);
        atomic_store_explicit(&rate_last_bps, n, memory_order_relaxed);

        if (n > RATE_FLOOD_BPS)
        {
            if (atomic_fetch_add(&rate_hot_wins, 1) + 1 >= RATE_HOT_WINS &&
                atomic_load_explicit(&real_state, memory_order_relaxed) != IKBD_ABSENT)
                real_state_set(IKBD_ABSENT);
        }
        else
        {
            atomic_store_explicit(&rate_hot_wins, 0, memory_order_relaxed);
        }

        /* NO rate-based recovery here. Quarantine works precisely BY making
         * the stream quiet (RIE is cleared, so the flood stops), so judging
         * "is the keyboard back?" from the observed rate is a feedback loop:
         * quarantine succeeds -> looks calm -> un-quarantine -> flood and
         * bell return -> quarantine again, oscillating once a second. The
         * only way out of quarantine is the reset probe below, which is
         * positive evidence rather than absence of evidence. */
    }

    /* Flood detection inside the window too, so a screaming line is caught
     * in a fraction of a second instead of taking two full windows - that
     * is the difference between a blip and a second of bell at boot.
     *
     * This also has to cancel any open reset probe: with RIE re-enabled for
     * the probe, a floating line delivers plenty of cleanly-framed noise,
     * and without this the probe would see a "clean reply" and conclude a
     * keyboard had appeared. A flood is decisive - it is not a keyboard. */
    if (atomic_load_explicit(&rate_win_bytes, memory_order_relaxed) > RATE_FLOOD_BPS &&
        atomic_load_explicit(&real_state, memory_order_relaxed) != IKBD_ABSENT)
    {
        atomic_store_explicit(&reset_probe_armed, 0, memory_order_relaxed);
        atomic_store_explicit(&probe_saw_clean, 0, memory_order_relaxed);
        real_state_set(IKBD_ABSENT);
    }
    /* Absolute mode ($09): every byte arriving here is a $F7 report the
     * guest asked for with its own $0D interrogation. Basilisk II polls
     * continuously and clears RATE_FLOOD_BPS with ease - that is the guest
     * talking, not a noisy line, so it must not feed the flood windows or
     * a working keyboard gets quarantined two seconds into the session.
     * Same unlocked read of mouse_mode the scaler uses; a stale value
     * costs one miscounted byte across a mode change. */
    if (ikbd.mouse_mode != MOUSE_ABS)
        atomic_fetch_add(&rate_win_bytes, 1);
    atomic_fetch_add(&real_rx_total, 1);
}

/* Swallow a pending real byte. Reading RDR also clears the ACIA's IRQ
 * output, which is what stops the real MFP GPIP4 interrupt storm. */
/* --- STBOX input routing -------------------------------------------------
 * While the sandbox's GEM window is focused, USB input goes to the sandbox
 * IKBD instead of the main machine - that is what gives games real key-up
 * events and a mouse (GEM's fallback path in STBOX.PRG has neither). F11
 * toggles the routing while focused, because with the mouse captured by the
 * box there is no other way to click outside its window. F12 keeps its
 * existing main-machine grab meaning. */
#include "stbox/stbox.h"
#include "dos/psdos_client.h"
static int stbox_route_enabled = 1;

static int stbox_wants_input(void)
{
    return stbox_route_enabled && stbox_running() && stbox_get_focus();
}

/* --- real IKBD -> sandbox -------------------------------------------
 * The real keyboard/mouse/joystick arrive as IKBD protocol bytes through
 * the ACIA. Every byte the guest pops from the real receiver comes
 * through stbox_divert_real_byte() on ALL paths (USB shims and the
 * native, no-"kbd usb" path) so that one place decides who gets it:
 *
 *  - IKBD packets are framed here (F6 status 7, F7 abs mouse 5, F8-FB
 *    rel mouse 2, FC clock 6, FD joysticks 2, FE/FF joystick event 1;
 *    anything else is a single key byte) and a packet goes WHOLE to
 *    whoever owned its header, so neither side sees half a mouse packet
 *    when focus changes.
 *  - ESC make ($01) at a packet boundary with the box focused toggles
 *    routing, same as the USB keyboard: with the real mouse captured
 *    there is no other way to click outside the window. Its break code
 *    follows the stream wherever routing then points (a stray release
 *    is harmless to both sides).
 * Called from the CPU thread only (ACIA data reads), so plain statics. */
static int stbox_raw_left;      /* data bytes still owed to the packet  */
static int stbox_raw_to_box;    /* owner of the current packet          */

static int stbox_raw_pkt_len(uint8_t h)
{
    switch (h) {
        case 0xF6: return 7;                                /* status   */
        case 0xF7: return 5;                                /* abs mouse*/
        case 0xF8: case 0xF9: case 0xFA: case 0xFB: return 2; /* rel mouse*/
        case 0xFC: return 6;                                /* clock    */
        case 0xFD: return 2;                                /* joysticks*/
        case 0xFE: case 0xFF: return 1;                     /* joy event*/
        default:   return 0;                                /* key      */
    }
}

/* --- PSDOS: the DOS window (platforms/atari/dos/psdos_client.c) ------
 * A third owner for the real IKBD stream, beside the main machine and
 * the STBOX sandbox. While the DOS window has captured the input (a click
 * in it; Undo or Scroll Lock releases, never ESC - DOS games need ESC),
 * whole packets go to psdos: key make/break, relative mouse, joysticks.
 * The USB paths below take the same branch. Owner codes for
 * stbox_raw_to_box: 0 main, 1 STBOX, 2 DOS. */
static int raw_sink_wanted(void)
{
    if (psdos_wants_input())
        return 2;
    return stbox_wants_input() ? 1 : 0;
}

/* Framing is tracked whenever a sandbox or the DOS window is OPEN, not
 * only while one has the input: capture can start between a packet's
 * header and its data bytes (a mouse moving while the window is clicked),
 * and owner decisions are only right at packet boundaries. A gap longer
 * than any packet's byte spacing (1.28 ms at 7812.5 baud) re-syncs. */
static int raw_divert_possible(void)
{
    return stbox_running() || psdos_view_open();
}

static uint64_t raw_last_us;
static uint8_t  raw_key_owner[128];  /* who got each key's make: its break follows */
static int      raw_main_pending = -1;   /* popped early, but the main guest's */

static void raw_resync(void)
{
    uint64_t now = now_us();
    if (stbox_raw_left && now - raw_last_us > 4000)
        stbox_raw_left = 0;
}

/* Will the NEXT real byte be taken (so a status shim may pop it early)? */
static int stbox_divert_next(void)
{
    if (raw_main_pending >= 0 || !raw_divert_possible())
        return 0;
    raw_resync();
    return stbox_raw_left ? stbox_raw_to_box : raw_sink_wanted();
}

/* One byte just popped from the real ACIA. 1 = taken by the sandbox (or
 * swallowed as the ESC toggle), 0 = belongs to the main guest. */
static int stbox_divert_real_byte(uint8_t v)
{
    if (!raw_divert_possible())
    {
        stbox_raw_left = 0;            /* re-sync framing on the next start */
        memset(raw_key_owner, 0, sizeof raw_key_owner);
        return 0;
    }
    raw_resync();
    raw_last_us = now_us();
    int is_key = 0;
    if (stbox_raw_left == 0)
    {
        if (v == 0x01 && stbox_running() && stbox_get_focus() &&
            !psdos_wants_input())
        {
            stbox_route_enabled = !stbox_route_enabled;
            stbox_note_route(stbox_route_enabled);
            STBOX_DBG("[STBOX] input routing %s (real IKBD ESC)\n",
                    stbox_route_enabled ? "ON (ESC releases)" : "OFF");
            return 1;
        }
        stbox_raw_left   = stbox_raw_pkt_len(v);
        stbox_raw_to_box = raw_sink_wanted();
        /* the real ST joystick ports follow the USB pads: DOS's while
         * its window is on top, captured or not */
        if (stbox_raw_to_box == 0 && (v == 0xFE || v == 0xFF) &&
            psdos_pads_wanted())
            stbox_raw_to_box = 2;
        if (stbox_raw_left == 0)
        {
            is_key = 1;
            /* a key: its break goes wherever its make went, so a key held
             * across a capture change is never left down on either side */
            uint8_t sc = v & 0x7F;
            if (!(v & 0x80))
                raw_key_owner[sc] = (uint8_t)stbox_raw_to_box;
            else
            {
                stbox_raw_to_box = raw_key_owner[sc];
                raw_key_owner[sc] = 0;
            }
        }
        /* an owner that has gone away gets nothing */
        if ((stbox_raw_to_box == 1 && !stbox_running()) ||
            (stbox_raw_to_box == 2 && !psdos_view_open()))
            stbox_raw_to_box = 0;
    }
    else
        stbox_raw_left--;

    if (hk_drop_pending >= 0) {
        const int d = hk_drop_pending;
        hk_drop_pending = -1;
        if (d == v && is_key && stbox_raw_to_box == 1)
            return 1;                   /* a hotkey's own key: not the box's */
    }
    if (!stbox_raw_to_box)
        return 0;
    if (stbox_raw_to_box == 2)
        psdos_ikbd_byte(v);
    else
        stbox_ikbd_byte(v);
    return 1;
}

/* --- Emulator hotkeys, from the ST's own keyboard or a USB one -------
 *
 *   Ctrl + Alt + Undo          restart the emulator (exit 42: the launcher
 *                              relaunches, the setup page comes up and the
 *                              .cfg is re-read)
 *   Ctrl + Alt + Shift + Undo  shut Linux down (exit 43: run-pistorm.sh
 *                              halts the Pi; run by hand, the emulator just
 *                              ends)
 *   Ctrl + Alt + Clr/Home      eject the disk in A:
 *   Ctrl + Alt + Insert        put the next disk of the set in A:
 *                              ("(Disk 1 of 2)" -> "(Disk 2 of 2)")
 *   ...while the ST Box has the keyboard, its drive A instead:
 *   Ctrl + Alt + F1..F10       disk 1..10 of the set (stbox_disk_key)
 *   Ctrl + Alt + Insert        the next disk; the keys never reach the box
 *   Ctrl + Alt + Help          HDMI screen dump to screendumps/screendumpN.png
 *                              (as kill -USR1; Help is PgUp on a USB
 *                              keyboard, and there the key never reaches
 *                              the guest - on the ST keyboard it does, and
 *                              TOS may take Alt+Help as hardcopy)
 *
 * Undo is End or PgDn on a USB keyboard. Undo, not Help: TOS acts on
 * Alt+Help itself (hardcopy) inside its keyboard handler, Undo it leaves
 * alone. TOS uses Ctrl+Alt+Del (warm) and Ctrl+Alt+RShift+Del (cold). The native
 * keyboard is watched at the ACIA: every FRESH byte the guest reads off
 * the real IKBD (kbd_hotkey_ikbd_byte, called from natmem's data read and
 * the USB data shim) - so the native combination needs the guest to be
 * reading the keyboard. USB keys are watched where they arrive, so the
 * USB combination works whatever the guest is doing. PISTORM_HOTKEYS=0
 * turns both off. */
extern void pistorm_request_exit(int mode);   /* emulator.c: 1 restart, 0 stop, 2 halt */
extern void display_request_screendump(void); /* et4000.c: HDMI screen dump */

struct hk_state { uint8_t ctrl, alt, lsh, rsh, help_eaten; uint8_t eat[128]; };

/* THE ST BOX'S DRIVE A (stbox_host.c): while the box has the keyboard,
 * Ctrl+Alt+F1..F10 puts disk 1..10 of the set in its drive A and
 * Ctrl+Alt+Insert the next one - as stboxmetal does. The key itself (make
 * and break) never reaches the box. 19 Dec 2026: a multi-disk game in the
 * APJ-OS ST Box had no way to change disk. */
extern int stbox_disk_key(int n);           /* 0 next, 1..10 disk n */
static int box_has_keys(void) { return raw_sink_wanted() == 1; }


/* returns 1 when the key was the hotkey's own and the USB path should
 * keep it from the guest (only Help: the others always went through) */
static int hk_key(struct hk_state *h, uint8_t sc, int down, const char *src)
{
    switch (sc) {
        case 0x1D: h->ctrl = (uint8_t)down; return 0; /* Control     */
        case 0x38: h->alt  = (uint8_t)down; return 0; /* Alternate   */
        case 0x2A: h->lsh  = (uint8_t)down; return 0; /* Left Shift  */
        case 0x36: h->rsh  = (uint8_t)down; return 0; /* Right Shift */
        default:   break;
    }
    if (!down && h->eat[sc]) {                        /* an eaten key's break */
        h->eat[sc] = 0;
        return 1;
    }
    if (down && h->ctrl && h->alt && box_has_keys() &&
        ((sc >= 0x3B && sc <= 0x44) || sc == 0x52)) {  /* F1..F10, Insert */
        const int n = sc == 0x52 ? 0 : sc - 0x3B + 1;
        printf("[KBD] Ctrl+Alt+%s%.0d on the %s keyboard - ST Box drive A\n",
               n ? "F" : "Insert", n, src);
        stbox_disk_key(n);
        fflush(stdout);
        h->eat[sc] = 1;
        return 1;
    }
    if (sc == 0x62) {                                 /* Help        */
        if (down && h->ctrl && h->alt) {
            printf("[KBD] Ctrl+Alt+Help on the %s keyboard - screen dump\n", src);
            fflush(stdout);
            display_request_screendump();
            h->help_eaten = 1;
            return 1;
        }
        if (!down && h->help_eaten) {                 /* its release too */
            h->help_eaten = 0;
            return 1;
        }
        return 0;
    }
    /* floppy A: inside any game: Clr/Home ejects, Insert puts in the
     * next disk of the set (atari_fdd.c) */
    if (sc == 0x47 && down && h->ctrl && h->alt && !box_has_keys()) {  /* Clr/Home */
        fdd_hotkey_eject(0);
        fflush(stdout);
        return 0;
    }
    if (sc == 0x52 && down && h->ctrl && h->alt) {  /* Insert      */
        fdd_hotkey_next(0);
        fflush(stdout);
        return 0;
    }
    if (sc == 0x61 && down && h->ctrl && h->alt) {  /* Undo        */
        int halt_it = h->lsh || h->rsh;
        printf("[KBD] Ctrl+Alt+%sUndo on the %s keyboard - %s\n",
               halt_it ? "Shift+" : "", src,
               halt_it ? "shutting Linux down" : "restarting the emulator");
        fflush(stdout);
        pistorm_request_exit(halt_it ? 2 : 1);
    }
    return 0;
}

static int hk_trace;                     /* PISTORM_HOTKEYS=2: log every byte */

int kbd_hotkeys_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PISTORM_HOTKEYS");
        on = !(e && (*e == '0' || !strcasecmp(e, "off") || !strcasecmp(e, "false")));
        hk_trace = e && *e == '2';
        if (on)
            printf("[KBD] hotkeys: Ctrl+Alt+Undo restarts, Ctrl+Alt+Shift+Undo "
                   "shuts Linux down, Ctrl+Alt+Clr/Home ejects A:, "
                   "Ctrl+Alt+Insert inserts the next disk (in the ST Box: Ctrl+Alt+F1..F10 "
                   "disk 1..10, Insert the next), Ctrl+Alt+Help "
                   "takes a screen dump (PISTORM_HOTKEYS=0 turns them off%s)\n",
                   hk_trace ? "; =2 tracing" : "");
    }
    return on;
}

/* Packet framing as stbox_raw_pkt_len(): only a header's make/break byte
 * is a key; mouse, joystick and clock data bytes are skipped. A gap longer
 * than any packet's byte spacing re-syncs (a byte lost to a crash). */
void kbd_hotkey_ikbd_byte(uint8_t v, int fresh)
{
    static struct hk_state st;
    static int left;
    static uint64_t last;
    if (!kbd_hotkeys_on())
        return;
    if (hk_trace) {
        printf("[KBD] hk: data read $%02X %s left=%d ctrl=%u alt=%u\n", v,
               fresh ? "FRESH" : "stale", left, st.ctrl, st.alt);
        fflush(stdout);
    }
    if (!fresh)
        return;
    uint64_t now = now_us();
    if (left && now - last > 4000)
        left = 0;
    last = now;
    if (left) {
        left--;
        return;
    }
    left = stbox_raw_pkt_len(v);
    if (left == 0 && hk_key(&st, v & 0x7F, !(v & 0x80), "ST"))
        hk_drop_pending = v;            /* not for the box: see stbox_divert_real_byte */
}

/* natmem / emulator.c: shadow the ACIA data register for the divert even
 * when neither USB injection nor the native mouse threshold is on - and
 * always while the hotkeys are on, so every real byte passes them. The
 * shadow is transparent when nothing diverts: kbd_native_rx_filter hands
 * the byte back unchanged. */
int kbd_ikbd_divert_active(void)
{
    return stbox_running() || psdos_view_open() || raw_main_pending >= 0 ||
           kbd_hotkeys_on() || ikbd_clock_on() || kbd_mouse_debounce_on();
}

static void real_drain(uint8_t rs)
{
    if (!(rs & (ACIA_RDRF | ACIA_ERRS)))
        return;
    (void)ps_acia_kbd_read8(KBD_ACIA_DATA_ADDR);
    atomic_fetch_add(&real_drained, 1);
    real_byte_consumed(rs);
}

/* ---- shared ACIA/GPIP shims (used by pistorm_natmem.cpp and the ---- */
/* ---- legacy emulator.c memory handlers)                          ---- */

/* debug ikbd: how the guest reads the ACIA around a joystick packet -
 * the accesses that follow a $FE/$FF header, with the gap between them
 * and where each data byte came from. This is what shows whether a
 * game takes one byte per interrupt, polls, or reads a pair at once. */
static _Atomic int acc_trace_left;          /* data reads still to show  */
static uint64_t    acc_prev_us;
static int         acc_status_n;            /* status reads since then   */
static uint8_t     acc_status_last;
static void acc_note(char kind, uint8_t v)
{
    if (!pst_dbg_ikbd)
        return;
    if (kind == 'S') {                       /* counted, shown with the next data read */
        if (atomic_load(&acc_trace_left) > 0) { acc_status_n++; acc_status_last = v; }
        return;
    }
    if ((v == 0xFE || v == 0xFF) && strcmp(acc_src, "held")) {
        atomic_store(&acc_trace_left, 4);
        acc_prev_us = now_us();
        acc_status_n = 0;
        printf("[IKBD] --- joystick header $%02X (%s) ---\n", v, acc_src);
        return;
    }
    if (atomic_load(&acc_trace_left) > 0) {
        atomic_fetch_sub(&acc_trace_left, 1);
        uint64_t t = now_us();
        printf("[IKBD]   +%5llu us data $%02X %s  (%d status reads between, last $%02X)\n",
               (unsigned long long)(t - acc_prev_us), v, acc_src,
               acc_status_n, acc_status_last);
        acc_prev_us = t;
        acc_status_n = 0;
    }
}

static uint8_t status_shim_inner(uint8_t real);
uint8_t kbd_usb_acia_status_shim(uint8_t real)
{
    uint8_t v = status_shim_inner(real);
    acc_note('S', v);
    return v;
}

static uint8_t status_shim_inner(uint8_t real)
{
    atomic_store_explicit(&real_last_status, real, memory_order_relaxed);
    real_observe_status(real);

    /* Sandbox focused: the real IKBD's output belongs to the box. Capture
     * the byte here (every real byte raises GPIP4, so the guest polls this
     * status at least once per byte - the capture keeps the 1-byte ACIA
     * from overrunning) and hide the real receiver from the main guest.
     * Raw bytes: the box's TOS does its own mouse handling, so the main
     * screen's threshold/scale tuning must not touch them. */
    if ((real & ACIA_RDRF) && stbox_divert_next())
    {
        uint8_t v = ikbd_clock_rx(ps_acia_kbd_read8(KBD_ACIA_DATA_ADDR), 1);
        real_byte_consumed(real);
        kbd_usb_note_real_rx();
        kbd_hotkey_ikbd_byte(v, 1);     /* before the box takes it */
        if (stbox_divert_real_byte(v))
            real &= (uint8_t)~(ACIA_RDRF | ACIA_ERRS | ACIA_IRQ);
        else
            raw_main_pending = v;   /* the break of a key the Atari pressed:
                                     * it is handed over at the next data read */
    }
    if (raw_main_pending >= 0)
        real |= (ACIA_RDRF | ACIA_IRQ);

    if (quarantined())
    {
        /* hide the real receiver entirely: no RDRF, no error flags, no
         * IRQ claim - then present our own byte if one is due */
        real_drain(real);
        real &= (uint8_t)~(ACIA_RDRF | ACIA_ERRS | ACIA_IRQ);
        if (kbd_usb_rx_priority() || kbd_usb_rx_ready())
            real |= (ACIA_RDRF | ACIA_IRQ);
        return real;
    }

    if (kbd_usb_rx_priority() || (!(real & ACIA_RDRF) && kbd_usb_rx_ready()))
    {
        /* Presenting an injected byte: the error flags belong to the real
         * receiver, not to our byte. Leaving them set makes TOS discard
         * the character we just handed it. */
        real &= (uint8_t)~ACIA_ERRS;
        real |= (ACIA_RDRF | ACIA_IRQ);
    }
    return real;
}

/*
 * The 6850's receive data register holds the last byte received until
 * the next one arrives, and a read of it with RDRF clear returns that
 * byte again. Games lean on this: Xenon 2 never looks at RDRF at all,
 * it reads $FFFC02 in a loop and acts on whatever is there, so a real
 * joystick packet's state byte is "seen" for the 1.28 ms until the next
 * byte. An injected byte used to be handed out exactly once - the next
 * read fell through to the real chip's register, which still held the
 * real IKBD's last byte - so the pad's state was visible for one read
 * of ten microseconds and the game never caught it. The merged stream
 * now keeps its own "last byte", whichever side it came from.
 */
static uint8_t acia_last = 0xFF;             /* idle line at power-on     */

static uint8_t data_shim_inner(int *fresh);
uint8_t kbd_usb_acia_data_shim(void)
{
    int fresh = 0;
    acc_src = "real";
    uint8_t v = data_shim_inner(&fresh);
    if (fresh)
    {
        acia_last = v;
        if (!hk_watched)                /* real bytes were watched above */
            kbd_hotkey_ikbd_byte(v, 1);
    }
    else
    {
        v = acia_last;
        acc_src = "held";
        kbd_hotkey_ikbd_byte(v, 0);
    }
    hk_watched = 0;
    acc_note('D', v);
    return v;
}

/* *fresh = 1 when a new byte was consumed (real or injected); 0 means
 * nothing new and the caller repeats the last one, as the chip does */
static uint8_t data_shim_inner(int *fresh)
{
    if (mouse_thresh < 0)
        mouse_cfg_init();
    if (thresh_tx_left > 0)
        mouse_thresh_pump();

    *fresh = 1;
    if (raw_main_pending >= 0)
    {
        uint8_t v = (uint8_t)raw_main_pending;   /* popped by the status shim */
        raw_main_pending = -1;
        hk_watched = 1;                          /* ... which watched it */
        return joy_usb_real_rx_filter(mouse_scale_byte(
                   mouse_debounce(v, ikbd.mouse_mode == MOUSE_REL, atomic_load_explicit(&real_last_status, memory_order_relaxed) & ACIA_ERRS)));
    }
    if (kbd_usb_rx_priority())
        return kbd_usb_rx_read();

    uint8_t rs = ps_acia_kbd_read8(KBD_ACIA_CTRL_ADDR);
    real_observe_status(rs);

    if (quarantined())
    {
        real_drain(rs);
        if (kbd_usb_rx_ready())
            return kbd_usb_rx_read();
        *fresh = 0;
        return 0;
    }

    /* fresh real status decides whose byte the guest gets */
    if (rs & ACIA_RDRF)
    {
        uint8_t v = ikbd_clock_rx(ps_acia_kbd_read8(KBD_ACIA_DATA_ADDR), 1);
        atomic_fetch_add(&real_rx_passed, 1);
        real_byte_consumed(rs);
        kbd_usb_note_real_rx();
        kbd_hotkey_ikbd_byte(v, 1);     /* before the box takes it */
        hk_watched = 1;
        if (stbox_divert_real_byte(v))  /* raw, for the sandbox */
        {
            db_skip = 0;
            if (kbd_usb_rx_ready())
                return kbd_usb_rx_read();
            return IKBD_DIVERTED_BYTE;   /* nothing for the main guest */
        }
        return joy_usb_real_rx_filter(mouse_scale_byte(
                   mouse_debounce(v, ikbd.mouse_mode == MOUSE_REL, rs & ACIA_ERRS)));
    }
    if (kbd_usb_rx_ready())
        return kbd_usb_rx_read();
    *fresh = 0;
    return 0;
}

uint8_t kbd_usb_gpip_shim(uint8_t real)
{
    if (kbd_usb_rx_ready() || kbd_usb_rx_priority())
        real &= (uint8_t)~0x10;              /* GPIP4 low (active low)    */
    else if (quarantined())
        real |= 0x10;                        /* hide the noisy real ACIA  */
    return real;
}

int kbd_usb_real_ikbd_present(void)
{
    return atomic_load_explicit(&real_state, memory_order_relaxed) == IKBD_PRESENT;
}

/* Once-per-second state dump. OFF by default - it was for bringing the
 * merge/quarantine logic up and is just noise on a working system. Build
 * with -DKBD_USB_DIAG=1 to get it back if the input path ever misbehaves.
 * Called from the input thread. */
#if KBD_USB_DIAG
void kbd_usb_diag_tick(void)
{
    static uint32_t last_real, last_inj, last_drain;
    const uint32_t r = atomic_load(&real_rx_total);
    const uint32_t i = kbd_usb_stat_injected_bytes;
    const uint32_t d = atomic_load(&real_drained);
    const int      st = atomic_load(&real_state);

    if (r == last_real && i == last_inj && d == last_drain)
        return;                                  /* idle - stay quiet      */

    printf("[KBD] %s real=%u/s (passed=%u drained=%u) inj=%u/s "
           "status=$%02X errs=%u vIACK=%u\n",
           kbd_usb_force_mode == 2 ? "STANDALONE(forced)"
         : kbd_usb_force_mode == 1 ? "MERGE(forced)"
         : st == IKBD_ABSENT       ? "QUARANTINE(auto)"
         : st == IKBD_PRESENT      ? "MERGE(auto)" : "PROBING",
           r - last_real,
           atomic_load(&real_rx_passed),
           d - last_drain,
           i - last_inj,
           atomic_load(&real_last_status),
           atomic_load(&real_err_run),
           kbd_usb_stat_virtual_iacks);
    fflush(stdout);
    last_real = r; last_inj = i; last_drain = d;
}
#else
void kbd_usb_diag_tick(void) { }
#endif

/* Level poll for the hub (channel 6 = GPIP4): asserting exactly while
 * injected bytes are waiting. Enable/mask/in-service/priority are the
 * hub's business, not ours. Registered in kbd_usb_init() as an edge
 * source with kbd_head_seq() below. */
static int kbd_level_poll(void)
{
    if (!KBD_USB_enabled)
        return 0;
    if (rx_ready_level() || rx_priority_level())
    {
        (void)head_visible();                /* start the grace clock     */
        return 1;
    }
    return 0;
}

/* Which assertion the level belongs to: the free-running ring index of
 * the byte at the head. It moves only when the guest consumes a byte
 * (kbd_usb_rx_read) or the ring is flushed, so "same seq" means "the same
 * unread byte" and the hub raises GPIP4 once for it - see
 * mfp_hub_register_edge(). */
static uint32_t kbd_head_seq(void)
{
    return atomic_load_explicit(&ring_head, memory_order_acquire);
}

/* ------------------------------------------------------------------ */
/* Linux keycode -> Atari ST scancode                                  */
/* ------------------------------------------------------------------ */

#include "linux_st_scan.h"

/* ------------------------------------------------------------------ */
/* evdev input thread                                                  */
/* ------------------------------------------------------------------ */

#define MAX_DEVS 16

typedef struct {
    int  fd;
    int  is_mouse;
    int  is_kbd;
    int  pad;                   /* joy_usb pad index, -1 = not a gamepad */
    char node[64];
} in_dev;

/* Which device classes the thread opens: KBD_USB_DEV_KBDMOUSE for
 * "kbd usb", KBD_USB_DEV_GAMEPAD for "usb gamepad". Either alone turns
 * the ACIA injection machinery on; the mask only decides what feeds it. */
static int dev_mask;

/* For the taskbar's USB icon (PSCTRL PS_HOST_INPUT): device counts kept
 * by the evdev thread as it opens and closes nodes, and the time of the
 * last event it forwarded. Plain atomics, read from the sampler thread. */
static _Atomic int  g_n_kbd, g_n_mouse;
static _Atomic uint64_t g_last_event_us;

static struct {
    pthread_t tid;
    _Atomic int running;
    int grab_wanted;
    _Atomic int grab_active;
    in_dev dev[MAX_DEVS];
    int ndev;
    int ifd;                    /* inotify on /dev/input                 */
    /* accumulated mouse state (thread-local use only) */
    int dx, dy;
    int buttons;                /* bit1 = left, bit0 = right (IKBD)      */
    int last_sent_buttons;
    uint64_t next_mouse_us;
    uint64_t next_diag_us;
} in_state;

static int has_bit(const unsigned long *bits, int bit)
{
    return (bits[bit / (8 * (int)sizeof(long))] >>
            (bit % (8 * (int)sizeof(long)))) & 1;
}

static void dev_try_open(const char *name)
{
    if (strncmp(name, "event", 5) != 0 || in_state.ndev >= MAX_DEVS)
        return;

    char path[64];
    snprintf(path, sizeof path, "/dev/input/%s", name);

    for (int i = 0; i < in_state.ndev; i++)
        if (!strcmp(in_state.dev[i].node, path))
            return;                          /* already open              */

    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return;

    unsigned long evbits[(EV_MAX / (8 * sizeof(long))) + 1];
    unsigned long keybits[(KEY_MAX / (8 * sizeof(long))) + 1];
    unsigned long relbits[(REL_MAX / (8 * sizeof(long))) + 1];
    unsigned long absbits[(ABS_MAX / (8 * sizeof(long))) + 1];
    memset(evbits, 0, sizeof evbits);
    memset(keybits, 0, sizeof keybits);
    memset(relbits, 0, sizeof relbits);
    memset(absbits, 0, sizeof absbits);
    ioctl(fd, EVIOCGBIT(0, sizeof evbits), evbits);

    int is_kbd = 0, is_mouse = 0, pad = -1;
    if (has_bit(evbits, EV_KEY))
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybits), keybits);
    if (has_bit(evbits, EV_ABS))
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof absbits), absbits);

    /* Gamepads first: an Xbox pad has neither KEY_A..KEY_Z nor BTN_LEFT
     * so it would otherwise be dropped; a pad that DID advertise them
     * must still not be taken for a keyboard. */
    if (joy_usb_is_gamepad(evbits, keybits, absbits))
    {
        if (!(dev_mask & KBD_USB_DEV_GAMEPAD))
        {
            close(fd);
            return;
        }
        char dname[64] = "?";
        ioctl(fd, EVIOCGNAME(sizeof dname), dname);
        pad = joy_usb_dev_open(fd, dname);
        if (pad < 0)
        {
            close(fd);
            return;
        }
        if (in_state.grab_wanted && atomic_load(&in_state.grab_active))
            ioctl(fd, EVIOCGRAB, (void *)1);
        in_dev *d = &in_state.dev[in_state.ndev++];
        d->fd = fd;
        d->is_mouse = d->is_kbd = 0;
        d->pad = pad;
        snprintf(d->node, sizeof d->node, "%s", path);
        return;
    }
    if (!(dev_mask & KBD_USB_DEV_KBDMOUSE))
    {
        close(fd);
        return;
    }

    if (has_bit(evbits, EV_KEY))
    {
        if (has_bit(keybits, KEY_A) && has_bit(keybits, KEY_Z))
            is_kbd = 1;
        if (has_bit(keybits, BTN_LEFT))
            is_mouse = 1;
    }
    if (has_bit(evbits, EV_REL))
    {
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof relbits), relbits);
        if (has_bit(relbits, REL_X) && has_bit(relbits, REL_Y) && is_mouse)
            is_mouse = 1;
        else if (!is_kbd)
            is_mouse = 0;
    }
    else
    {
        is_mouse = 0;
    }

    if (!is_kbd && !is_mouse)
    {
        close(fd);
        return;
    }

    if (in_state.grab_wanted && atomic_load(&in_state.grab_active))
        ioctl(fd, EVIOCGRAB, (void *)1);

    in_dev *d = &in_state.dev[in_state.ndev++];
    d->fd = fd;
    d->is_mouse = is_mouse;
    d->is_kbd = is_kbd;
    d->pad = -1;
    snprintf(d->node, sizeof d->node, "%s", path);
    if (is_kbd)   atomic_fetch_add(&g_n_kbd, 1);
    if (is_mouse) atomic_fetch_add(&g_n_mouse, 1);

    char dname[64] = "?";
    ioctl(fd, EVIOCGNAME(sizeof dname), dname);
    printf("[KBD] using %s (%s)%s\n", path, dname,
           is_mouse ? " [mouse]" : " [keyboard]");
}

static void dev_scan_all(void)
{
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *e;
    while ((e = readdir(dir)))
        dev_try_open(e->d_name);
    closedir(dir);
}

static void dev_close(int idx)
{
    printf("[KBD] lost %s\n", in_state.dev[idx].node);
    if (in_state.dev[idx].pad >= 0)
        joy_usb_dev_close(in_state.dev[idx].pad);
    close(in_state.dev[idx].fd);
    if (in_state.dev[idx].is_kbd)   atomic_fetch_sub(&g_n_kbd, 1);
    if (in_state.dev[idx].is_mouse) atomic_fetch_sub(&g_n_mouse, 1);
    in_state.dev[idx] = in_state.dev[--in_state.ndev];
}

/* The taskbar's USB input word (PSCTRL PS_HOST_INPUT):
 *   bit 0  the bridge is running ('kbd usb' in the config)
 *   bit 1  a USB/Bluetooth keyboard is attached
 *   bit 2  a USB/Bluetooth mouse is attached
 *   bit 3  the real IKBD is present and trusted (merge mode)
 *   bit 4  a USB/Bluetooth gamepad is attached ('usb gamepad')
 *   bits 8-15  seconds since the last forwarded key or motion, 255 = never
 * Callable from any thread. */
uint32_t kbd_usb_input_word(void)
{
    uint32_t w = 0;
    if (atomic_load(&in_state.running)) {
        w |= 1;
        if (atomic_load(&g_n_kbd) > 0)   w |= 2;
        if (atomic_load(&g_n_mouse) > 0) w |= 4;
        if (joy_usb_count() > 0)         w |= 16;
        uint64_t last = atomic_load(&g_last_event_us);
        uint64_t age = last ? (now_us() - last) / 1000000ull : 255;
        if (age > 255) age = 255;
        w |= (uint32_t)age << 8;
    }
    if (kbd_usb_real_ikbd_present())
        w |= 8;
    return w;
}

static void grab_set(int on)
{
    atomic_store(&in_state.grab_active, on);
    for (int i = 0; i < in_state.ndev; i++)
        ioctl(in_state.dev[i].fd, EVIOCGRAB, (void *)(long)(on ? 1 : 0));
    printf("[KBD] input grab %s (F12 toggles)\n", on ? "ON" : "OFF");
}

static void send_key(uint8_t scan, int pressed)
{
    /* ESC toggles the capture. F11 was the first choice but ST keyboards
     * have no F11 - the USB scancode table maps it to nothing, so the
     * event died before reaching this function. ESC (ST scancode $01)
     * always arrives. The cost: while captured, ESC itself never reaches
     * the game - release and re-top the window if a game needs it. */
    if (scan == 0x01 /* ESC */ && stbox_running() && stbox_get_focus() &&
        !psdos_wants_input())
    {
        if (pressed)
        {
            stbox_route_enabled = !stbox_route_enabled;
            stbox_note_route(stbox_route_enabled);
            STBOX_DBG("[STBOX] input routing %s\n",
                    stbox_route_enabled ? "ON (ESC releases)" : "OFF");
        }
        return;
    }
    if (psdos_wants_input())
    {
        psdos_key_st(scan, pressed);
        return;
    }
    if (stbox_wants_input())
    {
        stbox_key_event(scan, pressed);
        return;
    }
    send_key_main(scan, pressed);
}

/* the main machine's IKBD, whoever has the input */
static void send_key_main(uint8_t scan, int pressed)
{
    pthread_mutex_lock(&ikbd.lock);
    int ok = !ikbd.paused;
    pthread_mutex_unlock(&ikbd.lock);
    if (!ok)
        return;
    uint8_t b = pressed ? scan : (uint8_t)(scan | 0x80);
    ring_push_packet(&b, 1);
}

/* ---- gamepad -> IKBD (joy_usb.c emit hooks) ------------------------
 * All IKBD-mode gating lives here, next to the keyboard/mouse rules, so
 * joy_usb.c never has to know what mode the guest put the IKBD in.
 *   - box focused: the sandbox's own IKBD model decides;
 *   - joystick events off ($15/$1A) or output paused ($13): dropped, and
 *     re-sent by joy_usb_resend() when the mode comes back;
 *   - mouse on: joystick 0 is the mouse port and is not reported at all
 *     (unless the reset quirk enabled both); joystick 1's fire is the
 *     right mouse button and travels in the F8 header (mouse_flush). */
static _Atomic int joy_rbutton;            /* pad 0 fire while mouse on */
static _Atomic int pad_mbuttons;           /* mapped mouse buttons (F8)  */
static _Atomic int joy_last_pkt[2] = { -1, -1 };   /* declared above     */

static int joy_send(int st_port, uint8_t state, uint8_t pad_buttons)
{
    /* USB pads never come here for DOS: joy_usb hands the whole pad to
     * psdos_pad() while the DOS window is on top (joy_dos_owns), and what
     * does come here then is the Atari's release - it goes to the Atari. */
    if (stbox_wants_input() && !psdos_pads_wanted())
    {
        stbox_joypad_event(st_port, state, pad_buttons);
        return 1;
    }
    pthread_mutex_lock(&ikbd.lock);
    const int ev       = ikbd.joy_event;
    const int paused   = ikbd.paused;
    const int mouse_on = ikbd.mouse_mode != MOUSE_OFF;
    const int both     = ikbd.both;
    pthread_mutex_unlock(&ikbd.lock);

    if (!ev || paused)
    {
        if (pst_dbg_ikbd)
            printf("[IKBD] pad -> joystick %d state $%02X NOT sent (%s)\n",
                   st_port, state, paused ? "paused" : "event reporting off");
        return 1;                          /* not reported in this mode */
    }
    if (st_port == 0 && mouse_on && !both)
        return 1;                          /* port 0 belongs to the mouse */
    if (st_port == 1 && mouse_on)
        state &= (uint8_t)~STJOY_FIRE;     /* fire = right mouse button */

    if (atomic_exchange(&joy_last_pkt[st_port], state) == state)
        return 1;                          /* nothing new on the wire   */
    uint8_t pkt[2] = { (uint8_t)(0xFE | (st_port & 1)), state };
    ring_push_packet(pkt, 2);
    if (pst_dbg_ikbd)
        printf("[IKBD] pad -> $%02X $%02X queued (mouse %s, ring %u)\n",
               pkt[0], pkt[1], mouse_on ? "on" : "off", (unsigned)ring_used());
    return 1;
}

static void joy_set_rbutton(int down)
{
    atomic_store_explicit(&joy_rbutton, down, memory_order_relaxed);
}

/* a pad mapping's mouse_left / mouse_right, and a stick mapped
 * stick_mouse: both ride on the mouse the IKBD reports (mouse_flush),
 * with the user's own. Motion comes in ST counts; the accumulator is in
 * host counts (mouse_flush divides by the mouse scale). Input thread,
 * as in_state is. */
static void joy_set_mbuttons(int buttons)
{
    atomic_store_explicit(&pad_mbuttons, buttons & 0x03, memory_order_relaxed);
}

static void joy_add_mouse(int dx, int dy)
{
    const int d = kbd_usb_mouse_div > 0 ? kbd_usb_mouse_div : 1;
    in_state.dx += dx * d;
    in_state.dy += dy * d;
}

static void joy_send_key(uint8_t st_scan, int pressed)
{
    if (psdos_pads_wanted())
        send_key_main(st_scan, pressed);   /* the Start->Space release */
    else
        send_key(st_scan, pressed);
}

static int joy_dos_owns(void)
{
    return psdos_pads_wanted();
}

static int joy_dos_pad(int pad, unsigned buttons, const int16_t ax[6])
{
    return psdos_pad(pad, buttons, ax);
}

static void joy_send_raw(const uint8_t *bytes, int n)
{
    if (!stbox_wants_input() && !psdos_wants_input())
        ring_push_packet(bytes, n);
}

static int joy_standalone(void)
{
    return quarantined();
}

static void mouse_flush(void)
{
    if (psdos_wants_input())
    {
        /* the DOS window: motion and buttons as they are, then clear the
         * accumulators so nothing reaches the Atari's pointer */
        static uint8_t dos_last_buttons;
        if (in_state.dx || in_state.dy ||
            in_state.buttons != dos_last_buttons)
        {
            psdos_mouse(in_state.dx, in_state.dy, in_state.buttons);
            dos_last_buttons = (uint8_t)in_state.buttons;
            in_state.dx = in_state.dy = 0;
        }
        return;
    }
    if (stbox_wants_input())
    {
        /* forward accumulated motion and button changes, then clear the
         * accumulators so nothing leaks to the main machine when focus
         * returns. Idle flushes send nothing - each ring entry becomes an
         * IKBD F8 packet and the box's 7812.5 baud serial pace is easy to
         * flood. */
        static uint8_t stbox_last_buttons;
        if (in_state.dx || in_state.dy ||
            in_state.buttons != stbox_last_buttons)
        {
            stbox_mouse_rel(in_state.dx, in_state.dy, in_state.buttons);
            stbox_last_buttons = (uint8_t)in_state.buttons;
            in_state.dx = in_state.dy = 0;
        }
        return;
    }
    pthread_mutex_lock(&ikbd.lock);
    int mode   = ikbd.mouse_mode;
    int y0top  = ikbd.y0_top;
    int paused = ikbd.paused;
    pthread_mutex_unlock(&ikbd.lock);

    /* While the IKBD mouse is on, joystick 1's fire button IS the right
     * mouse button (the IKBD wires them together - Hatari
     * IKBD_DuplicateMouseFireButtons), so pad 0's fire rides in the F8
     * header here and is stripped from its $FF packets in joy_send(). */
    const int buttons = in_state.buttons |
                        (atomic_load_explicit(&joy_rbutton, memory_order_relaxed) ? 0x01 : 0) |
                        atomic_load_explicit(&pad_mbuttons, memory_order_relaxed);

    if (paused || mode == MOUSE_OFF || mode == MOUSE_KEYCODE)
    {
        /* not injectable in keycode/off modes - drop deltas so they
         * don't burst out when relative mode returns */
        in_state.dx = in_state.dy = 0;
        in_state.last_sent_buttons = buttons;
        return;
    }

    if (mode == MOUSE_ABS)
    {
        /* $09: the IKBD reports nothing of its own accord in absolute
         * mode - it maintains a position the guest polls with $0D, plus
         * button reports if $07 asked for them. Accumulating here is what
         * the old code was missing; it discarded the deltas, which pinned
         * the pointer at 0,0 for anything that uses absolute mode
         * (Basilisk II sets 639x399 at startup). */
        const int d = kbd_usb_mouse_div > 0 ? kbd_usb_mouse_div : 1;
        int ax = in_state.dx / d, ay = in_state.dy / d;
        in_state.dx -= ax * d;          /* keep the sub-division remainder */
        in_state.dy -= ay * d;
        const int down = buttons & ~in_state.last_sent_buttons;
        const int up   = in_state.last_sent_buttons & ~buttons;
        in_state.last_sent_buttons = buttons;

        pthread_mutex_lock(&ikbd.lock);
        if (!ikbd.y0_top)
            ay = -ay;
        ikbd.abs_x += ax;
        ikbd.abs_y += ay;
        ikbd_abs_clamp();
        /* latched button bits: b0 right down, b1 right up,
         *                      b2 left down,  b3 left up          */
        if (down & 0x02) ikbd.abs_btn_latch |= 0x01;
        if (up   & 0x02) ikbd.abs_btn_latch |= 0x02;
        if (down & 0x01) ikbd.abs_btn_latch |= 0x04;
        if (up   & 0x01) ikbd.abs_btn_latch |= 0x08;
        if (quarantined() &&
            ((down && (ikbd.abs_btn_action & 0x01)) ||
             (up   && (ikbd.abs_btn_action & 0x02))))
            ikbd_abs_report();
        pthread_mutex_unlock(&ikbd.lock);
        return;
    }

    /* Scale host counts down to something ST-like. A real ST mouse is
     * ~200 CPI; modern optical mice are 800-1600 and will happily produce
     * more motion per second than a 7812.5 bps IKBD link can carry. The
     * remainder is carried, so slow movement stays pixel-accurate. */
    const int div = kbd_usb_mouse_div > 0 ? kbd_usb_mouse_div : 1;

    /* Cap carried motion. Without this a fast swipe banks thousands of
     * counts that then dribble out over seconds. */
    if (in_state.dx >  MOUSE_CARRY_CLAMP) in_state.dx =  MOUSE_CARRY_CLAMP;
    if (in_state.dx < -MOUSE_CARRY_CLAMP) in_state.dx = -MOUSE_CARRY_CLAMP;
    if (in_state.dy >  MOUSE_CARRY_CLAMP) in_state.dy =  MOUSE_CARRY_CLAMP;
    if (in_state.dy < -MOUSE_CARRY_CLAMP) in_state.dy = -MOUSE_CARRY_CLAMP;

    while (in_state.dx / div || in_state.dy / div ||
           buttons != in_state.last_sent_buttons)
    {
        /* Bounded queue. The old test let the ring fill to ~1016 bytes -
         * 1.3 SECONDS of backlogged motion at the IKBD byte rate, which
         * showed up as the pointer lagging then catching up in lurches.
         * Holding only ~2 packets in flight keeps latency near 8ms and
         * lets unsent motion coalesce into the next packet instead. */
        if (ring_used() >= MOUSE_MAX_QUEUE)
            break;

        int sx = in_state.dx / div, sy = in_state.dy / div;
        if (sx > 127)  sx = 127;
        if (sx < -128) sx = -128;
        if (sy > 127)  sy = 127;
        if (sy < -128) sy = -128;
        in_state.dx -= sx * div;      /* keep the sub-division remainder */
        in_state.dy -= sy * div;
        in_state.last_sent_buttons = buttons;

        if (!y0top)
            sy = -sy;

        uint8_t pkt[3];
        pkt[0] = (uint8_t)(0xF8 | (buttons & 0x03));
        pkt[1] = (uint8_t)(int8_t)sx;
        pkt[2] = (uint8_t)(int8_t)sy;
        ring_push_packet(pkt, 3);
    }
}

static void handle_event(const struct input_event *ev, int is_mouse)
{
    if (ev->type == EV_REL)
    {
        if (ev->code == REL_X)
            in_state.dx += ev->value;
        else if (ev->code == REL_Y)
            in_state.dy += ev->value;
        else if (ev->code == REL_WHEEL && ev->value != 0)
        {
            /* wheel -> Up/Down arrow taps (Eiffel convention) */
            uint8_t scan = ev->value > 0 ? 0x48 : 0x50;
            int n = ev->value > 0 ? ev->value : -ev->value;
            if (n > 4) n = 4;
            for (int i = 0; i < n; i++)
            {
                send_key(scan, 1);
                send_key(scan, 0);
            }
        }
        return;
    }

    if (ev->type != EV_KEY || ev->value == 2)   /* ignore autorepeat:    */
        return;                                  /* TOS/games do their own */

    int pressed = ev->value == 1;

    /* emulator hotkeys, before any routing - DOS capture, ST Box or a
     * hung guest cannot swallow them */
    if (ev->code <= KEY_MAX && kbd_hotkeys_on())
    {
        static struct hk_state usb_hk;
        uint8_t sc = st_scan[ev->code];
        if (hk_trace) {
            printf("[KBD] hk: USB code %u -> st $%02X %s\n", (unsigned)ev->code,
                   sc, pressed ? "down" : "up");
            fflush(stdout);
        }
        if (sc != ST_NONE && hk_key(&usb_hk, sc, pressed, "USB"))
            return;                     /* Ctrl+Alt+Help: not for the guest */
    }

    if (ev->code == BTN_LEFT)
    {
        in_state.buttons = pressed ? (in_state.buttons | 0x02)
                                   : (in_state.buttons & ~0x02);
        return;
    }
    if (ev->code == BTN_RIGHT)
    {
        in_state.buttons = pressed ? (in_state.buttons | 0x01)
                                   : (in_state.buttons & ~0x01);
        return;
    }
    if (ev->code == BTN_MIDDLE)
    {
        /* the DOS window's mouse release: the one key every USB mouse
         * has, and no Atari or common DOS use for it (End/PgDn are the
         * ST's Undo here, but DOS games need them, so they go to DOS) */
        if (pressed && psdos_wants_input())
            psdos_set_capture(0);
        return;
    }

    /* DOS window captured: the whole PC keyboard goes to psdos by Linux
     * key code (F11, F12, PgUp, End, Insert, keypad, right Ctrl/Alt - the
     * keys the ST table folds away). Ctrl+Alt+G, Scroll Lock, Ctrl+Alt+F12
     * or the middle mouse button releases the capture. */
    {
        /* a key's release goes where its press went, so nothing is left
         * held down on either side when the capture changes */
        static uint8_t usb_key_dos[KEY_MAX + 1];
        if (ev->code <= KEY_MAX)
        {
            if (pressed && psdos_wants_input())
            {
                usb_key_dos[ev->code] = 1;
                psdos_key_linux(ev->code, 1);
                return;
            }
            if (!pressed && usb_key_dos[ev->code])
            {
                usb_key_dos[ev->code] = 0;
                psdos_key_linux(ev->code, 0);
                return;
            }
            if (pressed)
                usb_key_dos[ev->code] = 0;
            if (!pressed && psdos_wants_input())
            {
                /* pressed for the Atari before the capture: release it there */
                if (ev->code != KEY_F12 && ev->code != KEY_F11)
                {
                    uint8_t sc = st_scan[ev->code];
                    if (sc != ST_NONE)
                        send_key_main(sc, 0);
                }
                return;
            }
        }
    }

    if (ev->code == KEY_F12)                     /* grab toggle           */
    {
        if (pressed && in_state.grab_wanted)
            grab_set(!atomic_load(&in_state.grab_active));
        return;
    }

    if (ev->code == KEY_F11)                     /* floppy A eject/insert */
    {                                            /* (no F11 on an ST, so  */
        if (pressed)                             /* the key is free)      */
            fdd_toggle_disk(0);
        return;
    }

    if (ev->code > KEY_MAX)
        return;
    uint8_t scan = st_scan[ev->code];
    if (scan == ST_NONE)
        return;
    (void)is_mouse;
    send_key(scan, pressed);
}

static void *input_thread(void *arg)
{
    (void)arg;

    in_state.ifd = inotify_init1(IN_NONBLOCK);
    if (in_state.ifd >= 0)
        inotify_add_watch(in_state.ifd, "/dev/input", IN_CREATE | IN_ATTRIB);

    dev_scan_all();
    if (in_state.ndev == 0)
        printf("[KBD] no input devices yet - waiting for hotplug "
               "(pair Bluetooth devices from the Pi as usual; they appear "
               "as evdev nodes)\n");

    in_state.next_mouse_us = now_us() + MOUSE_TICK_US;
    in_state.next_diag_us  = now_us() + 1000000;

    while (atomic_load(&in_state.running))
    {
        struct pollfd pfd[MAX_DEVS + 1];
        int n = 0;
        for (int i = 0; i < in_state.ndev; i++)
        {
            pfd[n].fd = in_state.dev[i].fd;
            pfd[n].events = POLLIN;
            n++;
        }
        pfd[n].fd = in_state.ifd;
        pfd[n].events = POLLIN;
        n++;

        (void)poll(pfd, (nfds_t)n, 4 /* ms */);
        mouse_debounce_tick();

        /* hotplug */
        if (in_state.ifd >= 0 && (pfd[n - 1].revents & POLLIN))
        {
            char buf[512];
            ssize_t len = read(in_state.ifd, buf, sizeof buf);
            for (char *p = buf; len > 0 && p < buf + len; )
            {
                struct inotify_event *ie = (struct inotify_event *)p;
                if (ie->len)
                    dev_try_open(ie->name);
                p += sizeof(struct inotify_event) + ie->len;
            }
        }

        /* device events */
        for (int i = 0; i < in_state.ndev; i++)
        {
            struct input_event ev;
            for (;;)
            {
                ssize_t r = read(in_state.dev[i].fd, &ev, sizeof ev);
                if (r == (ssize_t)sizeof ev)
                {
                    if (ev.type == EV_KEY || ev.type == EV_REL ||
                        ev.type == EV_ABS)
                        atomic_store(&g_last_event_us, now_us());
                    if (in_state.dev[i].pad >= 0)
                        joy_usb_handle_event(in_state.dev[i].pad, &ev);
                    else
                        handle_event(&ev, in_state.dev[i].is_mouse);
                }
                else if (r < 0 && errno == EAGAIN)
                {
                    break;
                }
                else
                {
                    dev_close(i);
                    i--;
                    break;
                }
            }
        }

        /* gamepads: emit changed joystick state (cheap when idle) */
        if (dev_mask & KBD_USB_DEV_GAMEPAD)
            joy_usb_tick();

        /* periodic mouse packet generation */
        uint64_t t = now_us();
        if (t >= in_state.next_mouse_us)
        {
            mouse_flush();
            in_state.next_mouse_us = t + MOUSE_TICK_US;
        }

        if (t >= in_state.next_diag_us)
        {
            kbd_usb_diag_tick();
            in_state.next_diag_us = t + 1000000;
        }
    }

    for (int i = 0; i < in_state.ndev; i++)
        close(in_state.dev[i].fd);
    if (in_state.ifd >= 0)
        close(in_state.ifd);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */

int kbd_usb_init(int grab, int devices)
{
    if (atomic_load(&in_state.running))
        return 0;

    dev_mask = devices;
    if (!(dev_mask & KBD_USB_DEV_KBDMOUSE))
    {
        /* "usb gamepad" alone: the ST's own keyboard and mouse ARE the
         * input. Nothing here may judge them - presence detection reads
         * a fast native mouse as a noisy line and quarantines the real
         * ACIA, which kills the keyboard and mouse the user is holding.
         * The pads' packets are merged into the real stream, always. */
        kbd_usb_force_mode = 1;
        atomic_store(&real_state, IKBD_PRESENT);
    }
    if (dev_mask & KBD_USB_DEV_GAMEPAD)
    {
        static const joy_usb_emit_hooks h = {
            .send_joy        = joy_send,
            .set_joy_rbutton = joy_set_rbutton,
            .set_pad_mbuttons = joy_set_mbuttons,
            .add_pad_mouse   = joy_add_mouse,
            .send_key        = joy_send_key,
            .send_raw        = joy_send_raw,
            .standalone      = joy_standalone,
            .dos_owns        = joy_dos_owns,
            .dos_pad         = joy_dos_pad,
        };
        joy_usb_set_hooks(&h);
    }

    /* channel 6 = GPIP4 (keyboard/MIDI ACIA IRQ) on the virtual MFP */
    mfp_hub_register_edge(6, kbd_level_poll, kbd_head_seq);

    in_state.grab_wanted = grab;
    atomic_store(&in_state.grab_active, grab);
    atomic_store(&in_state.running, 1);

    if (pthread_create(&in_state.tid, NULL, input_thread, NULL))
    {
        atomic_store(&in_state.running, 0);
        fprintf(stderr, "[KBD] input thread create failed\n");
        return -1;
    }
    printf("[KBD] USB/Bluetooth IKBD injection enabled: %s%s%s%s\n",
           (dev_mask & KBD_USB_DEV_KBDMOUSE) ? "keyboard+mouse" : "",
           dev_mask == (KBD_USB_DEV_KBDMOUSE | KBD_USB_DEV_GAMEPAD) ? ", " : "",
           (dev_mask & KBD_USB_DEV_GAMEPAD)  ? "gamepads" : "",
           (grab && (dev_mask & KBD_USB_DEV_KBDMOUSE)) ? " (devices grabbed, F12 releases)"
         : !(dev_mask & KBD_USB_DEV_KBDMOUSE) ? " (ST keyboard+mouse merged, never quarantined)" : "");
    return 0;
}

void kbd_usb_shutdown(void)
{
    if (!atomic_load(&in_state.running))
        return;
    atomic_store(&in_state.running, 0);
    pthread_join(in_state.tid, NULL);
}
