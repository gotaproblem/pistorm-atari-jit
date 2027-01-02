/*
 * joy_usb.c - USB/Bluetooth game controllers as Atari joysticks
 *
 * See joy_usb.h for the contract. Two pads: pad 0 = ST joystick 1 (game
 * port) + STE joypad A, pad 1 = ST joystick 0 (mouse port) + STE joypad B.
 *
 * Mapping (Xbox names; any evdev gamepad with the standard BTN_GAMEPAD
 * codes works the same - wired xpad and Bluetooth hid-microsoft both do):
 *
 *   D-pad or left stick   direction (bits 0-3)
 *   A (or BTN_TRIGGER)    fire (bit 7)            STE pad button A
 *   B                                             STE pad button B
 *   X                                             STE pad button C
 *   Y                                             STE pad button OPTION
 *   Start                 Space bar tap           STE pad PAUSE
 *
 * The stick is read through EVIOCGABS ranges, never assumed: xpad reports
 * -32768..32767, the Bluetooth HID path 0..65535. Engage at 50% of the
 * half-range, release at 35% (hysteresis), so a stick resting near the
 * threshold cannot chatter packets down the 7812.5 bps IKBD link.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <time.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "joy_usb.h"
#include "padmap.h"

bool JOY_USB_enabled = false;

/* Older kernel headers lack the gamepad aliases. */
#ifndef BTN_SOUTH
#define BTN_SOUTH BTN_A
#define BTN_EAST  BTN_B
#define BTN_NORTH BTN_X
#define BTN_WEST  BTN_Y
#endif
#ifndef BTN_DPAD_UP
#define BTN_DPAD_UP    0x220
#define BTN_DPAD_DOWN  0x221
#define BTN_DPAD_LEFT  0x222
#define BTN_DPAD_RIGHT 0x223
#endif

/* pressed evdev buttons, input-thread private (= the JOYB_* bits) */
#define B_A      JOYB_A
#define B_B      JOYB_B
#define B_X      JOYB_X
#define B_Y      JOYB_Y
#define B_LB     JOYB_LB
#define B_RB     JOYB_RB
#define B_START  JOYB_START
#define B_SELECT JOYB_SELECT
#define B_DUP    JOYB_DUP
#define B_DDOWN  JOYB_DDOWN
#define B_DLEFT  JOYB_DLEFT
#define B_DRIGHT JOYB_DRIGHT
#define B_TRIG   JOYB_TRIG
#define B_L3     JOYB_L3
#define B_R3     JOYB_R3
#define B_LT     JOYB_LT
#define B_RT     JOYB_RT
#define B_LS     JOYB_LS
#define B_RS     JOYB_RS

/* the analogue axes DOS gets: sticks and triggers */
enum { AX_LX, AX_LY, AX_RX, AX_RY, AX_LT, AX_RT, AX_N };

typedef struct {
    int  fd;                   /* -1 = slot free                        */
    char name[64];
    struct { int on, off, centre; } ax[2];   /* X, Y thresholds        */
    int  stick[2];             /* -1 / 0 / 1 after hysteresis           */
    int  rstick[2];            /* the right stick the same way (mapped)  */
    unsigned mbtn;             /* mouse buttons its mapping holds (F8)   */
    int  mfrac[2];             /* stick_mouse: motion carried, 1/65536   */
    int  hat[2];               /* ABS_HAT0X/Y                           */
    unsigned btn;              /* B_* bitmask                            */
    unsigned atrig;            /* B_LT/B_RT from the analogue triggers   */
    int  dirty;                /* recompute at EV_SYN                    */
    unsigned mapped;           /* the mapped buttons held, at publish    */
    /* published (any thread reads) */
    _Atomic uint8_t joy;       /* STJOY_* byte                           */
    _Atomic uint8_t pad;       /* STPAD_* extras                         */
    _Atomic uint16_t kp;       /* Jaguar keypad: bit n = n, 10 *, 11 #   */
    /* emission bookkeeping (input thread) */
    int  last_sent;            /* -1 = nothing sent yet                  */
    int  start_sent;
    /* the whole pad, for DOS (psdos): raw axis values and their ranges */
    struct { int code, min, max, ok; } an[AX_N];
    int  raw[AX_N];
    int  dos;                  /* DOS owned the pad at the last tick     */
    unsigned dos_btn;          /* what DOS was last sent                 */
    int16_t  dos_ax[AX_N];
} joypad;

static joypad pads[JOY_USB_MAX_PADS] = {
    { .fd = -1, .last_sent = -1 }, { .fd = -1, .last_sent = -1 },
};
static _Atomic int n_pads;
static _Atomic int resend_wanted;
static joy_usb_emit_hooks hooks;

/* the pad mapping in use (padmap.h, STL's Mappings page): per JOYB_* bit
 * up to two targets; map_mask = the bits not left at normal, which stop
 * doing their usual job. keys_down is what the Atari has been sent as
 * held by key targets */
#define MAP_BITS 19
static uint16_t map_act[MAP_BITS][2];
static unsigned map_mask;
static uint8_t  keys_down[128 / 8];
/* joy_usb_map_live: the next mapping, taken over by the input thread */
static pthread_mutex_t next_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t next_act[PADMAP_NBTN][2];
static _Atomic int next_wanted;

/* monitoring modes ($17 / $18): what the IKBD reports, and how often */
static int mbtn_sent;                      /* what set_pad_mbuttons last got */
static uint64_t mouse_last_us;             /* stick_mouse: the last tick     */
static _Atomic int mon_mode;
static _Atomic int mon_rate_cs;
static _Atomic int mon_idx;                /* byte parity of real reports */
static uint64_t    mon_next_us;            /* standalone: next report due */

static uint64_t mon_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* $17 report: %000000AB (A joystick 0 fire, B joystick 1 fire), then
 * %LLLLRRRR (joystick 0 directions, joystick 1 directions) */
static uint8_t mon_buttons(void)
{
    return (uint8_t)(((pads[1].joy & STJOY_FIRE) ? 2 : 0) |
                     ((pads[0].joy & STJOY_FIRE) ? 1 : 0));
}
static uint8_t mon_dirs(void)
{
    return (uint8_t)(((pads[1].joy & 0x0F) << 4) | (pads[0].joy & 0x0F));
}
/* $18 report: joystick 1's fire sampled eight times a byte */
static uint8_t mon_fire(void)
{
    return (pads[0].joy & STJOY_FIRE) ? 0xFF : 0x00;
}

void joy_usb_monitor_set(int mode, int rate_cs)
{
    atomic_store(&mon_mode, mode);
    atomic_store(&mon_rate_cs, rate_cs < 1 ? 1 : rate_cs);
    atomic_store(&mon_idx, 0);
    mon_next_us = 0;
}

static int has_bit(const unsigned long *bits, int bit)
{
    return (bits[bit / (8 * (int)sizeof(long))] >>
            (bit % (8 * (int)sizeof(long)))) & 1;
}

void joy_usb_set_hooks(const joy_usb_emit_hooks *h)
{
    hooks = *h;
}

/* ------------------------------------------------------------------ */
/* device classification + slots (input thread)                        */
/* ------------------------------------------------------------------ */

int joy_usb_is_gamepad(const unsigned long *evbits,
                       const unsigned long *keybits,
                       const unsigned long *absbits)
{
    if (!has_bit(evbits, EV_KEY) || !has_bit(evbits, EV_ABS))
        return 0;
    /* a gamepad (BTN_GAMEPAD == BTN_SOUTH/BTN_A) or a classic joystick
     * (BTN_JOYSTICK == BTN_TRIGGER) with an X/Y axis pair */
    if (!has_bit(keybits, BTN_GAMEPAD) && !has_bit(keybits, BTN_JOYSTICK))
        return 0;
    return has_bit(absbits, ABS_X) && has_bit(absbits, ABS_Y);
}

static void axis_setup(int fd, int code, joypad *p, int i)
{
    struct input_absinfo ai;
    memset(&ai, 0, sizeof ai);
    if (ioctl(fd, EVIOCGABS(code), &ai) < 0 || ai.maximum <= ai.minimum)
    {
        ai.minimum = -32768;              /* xpad's range, a safe guess */
        ai.maximum =  32767;
    }
    const int half = (ai.maximum - ai.minimum) / 2;
    p->ax[i].centre = ai.minimum + half;
    p->ax[i].on  = half / 2;              /* 50 %                      */
    p->ax[i].off = (half * 35) / 100;     /* 35 %                      */
}

/* one analogue axis for DOS: its range if the pad has it */
static void an_setup(int fd, joypad *p, int ax, int code)
{
    struct input_absinfo ai;
    memset(&ai, 0, sizeof ai);
    p->an[ax].code = code;
    p->an[ax].ok = 0;
    if (code < 0 || ioctl(fd, EVIOCGABS(code), &ai) < 0 || ai.maximum <= ai.minimum)
        return;
    p->an[ax].min = ai.minimum;
    p->an[ax].max = ai.maximum;
    p->an[ax].ok = 1;
    p->raw[ax] = ai.value;
}

/* Which evdev axes are the right stick and the triggers. xpad (wired) and
 * hid-sony: right stick ABS_RX/RY, triggers ABS_Z/RZ. xpadneo / hid-
 * microsoft over Bluetooth: triggers ABS_BRAKE/GAS. A generic HID pad
 * with no RX/RY uses Z/RZ as its right stick and has no analogue
 * triggers. */
static void an_map(int fd, joypad *p)
{
    unsigned long ab[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))];
    memset(ab, 0, sizeof ab);
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof ab), ab);
    const int rxy = has_bit(ab, ABS_RX) && has_bit(ab, ABS_RY);
    an_setup(fd, p, AX_LX, ABS_X);
    an_setup(fd, p, AX_LY, ABS_Y);
    an_setup(fd, p, AX_RX, rxy ? ABS_RX : (has_bit(ab, ABS_Z)  ? ABS_Z  : -1));
    an_setup(fd, p, AX_RY, rxy ? ABS_RY : (has_bit(ab, ABS_RZ) ? ABS_RZ : -1));
    if (rxy && has_bit(ab, ABS_BRAKE) && has_bit(ab, ABS_GAS)) {
        an_setup(fd, p, AX_LT, ABS_BRAKE);
        an_setup(fd, p, AX_RT, ABS_GAS);
    } else if (rxy) {
        an_setup(fd, p, AX_LT, has_bit(ab, ABS_Z)  ? ABS_Z  : -1);
        an_setup(fd, p, AX_RT, has_bit(ab, ABS_RZ) ? ABS_RZ : -1);
    } else {
        an_setup(fd, p, AX_LT, -1);
        an_setup(fd, p, AX_RT, -1);
    }
}

int joy_usb_dev_open(int fd, const char *name)
{
    for (int i = 0; i < JOY_USB_MAX_PADS; i++)
    {
        joypad *p = &pads[i];
        if (p->fd >= 0)
            continue;
        memset(p, 0, sizeof *p);
        p->fd = fd;
        p->last_sent = -1;
        snprintf(p->name, sizeof p->name, "%s", name ? name : "?");
        axis_setup(fd, ABS_X, p, 0);
        axis_setup(fd, ABS_Y, p, 1);
        an_map(fd, p);
        atomic_store(&p->joy, 0);
        atomic_store(&p->pad, 0);
        atomic_fetch_add(&n_pads, 1);
        printf("[JOY] pad %d: %s -> ST joystick %d%s\n", i, p->name,
               i == 0 ? 1 : 0, i == 0 ? " (game port), STE pad A"
                                      : " (mouse port), STE pad B");
        return i;
    }
    printf("[JOY] %s ignored: both pad slots in use\n", name ? name : "?");
    return -1;
}

void joy_usb_dev_close(int pad)
{
    if (pad < 0 || pad >= JOY_USB_MAX_PADS || pads[pad].fd < 0)
        return;
    joypad *p = &pads[pad];
    /* release everything it was holding */
    p->btn = p->atrig = p->mapped = p->mbtn = 0; p->stick[0] = p->stick[1] = p->hat[0] = p->hat[1] = 0;
    p->rstick[0] = p->rstick[1] = 0;
    for (int a = 0; a < AX_N; a++)         /* sticks centred, triggers out */
        p->raw[a] = a < AX_LT ? (p->an[a].min + p->an[a].max) / 2 : p->an[a].min;
    atomic_store(&p->kp, 0);
    atomic_store(&p->joy, 0);
    atomic_store(&p->pad, 0);
    joy_usb_tick();                        /* flush the release        */
    printf("[JOY] pad %d lost (%s)\n", pad, p->name);
    p->fd = -1;
    atomic_fetch_sub(&n_pads, 1);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

static void stick_update(joypad *p, int i, int value)
{
    const int d = value - p->ax[i].centre;
    int s = p->stick[i];
    if (s == 0)
    {
        if (d >=  p->ax[i].on) s =  1;
        else if (d <= -p->ax[i].on) s = -1;
    }
    else if (s > 0)
    {
        if (d < p->ax[i].off) s = (d <= -p->ax[i].on) ? -1 : 0;
    }
    else
    {
        if (d > -p->ax[i].off) s = (d >= p->ax[i].on) ? 1 : 0;
    }
    if (s != p->stick[i]) { p->stick[i] = s; p->dirty = 1; }
}

static void publish(joypad *p)
{
    uint8_t joy = 0, pad = 0;
    uint16_t kp = 0;
    unsigned all = p->btn | p->atrig;
    if (p->hat[0] < 0) all |= B_DLEFT;
    if (p->hat[0] > 0) all |= B_DRIGHT;
    if (p->hat[1] < 0) all |= B_DUP;
    if (p->hat[1] > 0) all |= B_DDOWN;
    /* a mapped button does its targets and not its usual job */
    const unsigned b = all & ~map_mask;
    /* a mapped left stick is keys or the mouse, not the joystick */
    const int x = (map_mask & B_LS) ? 0 : p->stick[0];
    const int y = (map_mask & B_LS) ? 0 : p->stick[1];
    unsigned mb = 0;

    if (y < 0 || (b & B_DUP))    joy |= STJOY_UP;
    if (y > 0 || (b & B_DDOWN))  joy |= STJOY_DOWN;
    if (x < 0 || (b & B_DLEFT))  joy |= STJOY_LEFT;
    if (x > 0 || (b & B_DRIGHT)) joy |= STJOY_RIGHT;
    if (b & (B_A | B_TRIG))      joy |= STJOY_FIRE;
    if (b & (B_A | B_TRIG))      pad |= STPAD_A;
    if (b & B_B)                 pad |= STPAD_B;
    if (b & B_X)                 pad |= STPAD_C;
    if (b & B_Y)                 pad |= STPAD_OPTION;
    if (b & B_START)             pad |= STPAD_PAUSE;

    static const uint8_t jdir[4] = { STJOY_UP, STJOY_DOWN, STJOY_LEFT, STJOY_RIGHT };
    static const uint8_t jag[5]  = { STPAD_A, STPAD_B, STPAD_C, STPAD_OPTION, STPAD_PAUSE };
    const unsigned m = all & map_mask;
    p->mapped = m;
    for (int k = 0; m && k < MAP_BITS; k++) {
        if (!(m & (1u << k)))
            continue;
        for (int t = 0; t < 2; t++) {
            const uint16_t a = map_act[k][t];
            const int v = PT_VAL(a);
            switch (PT_TYPE(a)) {
            case PT_FIRE: joy |= STJOY_FIRE; break;
            case PT_JOY:  joy |= jdir[v & 3]; break;
            case PT_JAG:  pad |= jag[v % 5]; break;
            case PT_KP:   kp |= (uint16_t)(1u << v); break;
            case PT_MOUSE: mb |= v == PM_LEFT ? 0x02u : 0x01u; break;
            default: break;                 /* none; keys: padkey_tick */
            }
        }
    }
    /* opposite directions cancel, as a real stick cannot do both */
    if ((joy & (STJOY_UP | STJOY_DOWN)) == (STJOY_UP | STJOY_DOWN))
        joy &= (uint8_t)~(STJOY_UP | STJOY_DOWN);
    if ((joy & (STJOY_LEFT | STJOY_RIGHT)) == (STJOY_LEFT | STJOY_RIGHT))
        joy &= (uint8_t)~(STJOY_LEFT | STJOY_RIGHT);

    p->mbtn = mb;
    atomic_store_explicit(&p->kp, kp, memory_order_relaxed);
    atomic_store_explicit(&p->joy, joy, memory_order_relaxed);
    atomic_store_explicit(&p->pad, pad, memory_order_relaxed);
    p->dirty = 0;
}

static int16_t an_norm(const joypad *p, int a);
static int bit_index(unsigned bit);
static void map_put(int bi, const uint16_t a[2]);

void joy_usb_handle_event(int pad, const struct input_event *ev)
{
    if (pad < 0 || pad >= JOY_USB_MAX_PADS)
        return;
    joypad *p = &pads[pad];
    if (p->fd < 0)
        return;

    if (ev->type == EV_ABS)
    {
        for (int a = 0; a < AX_N; a++)       /* every axis DOS reads */
            if (p->an[a].ok && p->an[a].code == ev->code) {
                p->raw[a] = ev->value;
                if (a == AX_LT || a == AX_RT) {
                    /* an analogue trigger is the digital one past half
                     * (on at 50 %, off below 35 %: no chatter) */
                    const unsigned bit = a == AX_LT ? B_LT : B_RT;
                    const int v = an_norm(p, a);
                    unsigned t = p->atrig;
                    if (v > 16384) t |= bit;
                    else if (v < 11469) t &= ~bit;
                    if (t != p->atrig) { p->atrig = t; p->dirty = 1; }
                }
            }
        switch (ev->code)
        {
            case ABS_X: stick_update(p, 0, ev->value); break;
            case ABS_Y: stick_update(p, 1, ev->value); break;
            case ABS_HAT0X:
                if (p->hat[0] != ev->value) { p->hat[0] = ev->value; p->dirty = 1; }
                break;
            case ABS_HAT0Y:
                if (p->hat[1] != ev->value) { p->hat[1] = ev->value; p->dirty = 1; }
                break;
            default: break;
        }
        return;
    }
    if (ev->type == EV_KEY)
    {
        unsigned bit = 0;
        switch (ev->code)
        {
            case BTN_SOUTH:      bit = B_A;      break;
            case BTN_EAST:       bit = B_B;      break;
            case BTN_NORTH:      bit = B_X;      break;
            case BTN_WEST:       bit = B_Y;      break;
            case BTN_TL:         bit = B_LB;     break;
            case BTN_TR:         bit = B_RB;     break;
            case BTN_START:      bit = B_START;  break;
            case BTN_SELECT:     bit = B_SELECT; break;
            case BTN_DPAD_UP:    bit = B_DUP;    break;
            case BTN_DPAD_DOWN:  bit = B_DDOWN;  break;
            case BTN_DPAD_LEFT:  bit = B_DLEFT;  break;
            case BTN_DPAD_RIGHT: bit = B_DRIGHT; break;
            case BTN_TRIGGER:    bit = B_TRIG;   break;
            case BTN_THUMBL:     bit = B_L3;     break;
            case BTN_THUMBR:     bit = B_R3;     break;
            case BTN_TL2:        bit = B_LT;     break;
            case BTN_TR2:        bit = B_RT;     break;
            default: return;
        }
        if (ev->value == 2)                 /* autorepeat: not for us */
            return;
        const unsigned nb = ev->value ? (p->btn | bit) : (p->btn & ~bit);
        if (nb != p->btn) { p->btn = nb; p->dirty = 1; }
        return;
    }
    if (ev->type == EV_SYN && p->dirty)
        publish(p);
}

/* ------------------------------------------------------------------ */
/* emission (input thread tick)                                        */
/* ------------------------------------------------------------------ */

/* -32768..32767 for a stick, 0..32767 for a trigger */
static int16_t an_norm(const joypad *p, int a)
{
    if (!p->an[a].ok)
        return 0;
    long lo = p->an[a].min, hi = p->an[a].max, v = p->raw[a];
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    if (a >= AX_LT)
        return (int16_t)((v - lo) * 32767L / (hi - lo));
    long c2 = lo + hi;                      /* twice the centre */
    long r = ((2 * v - c2) * 32767L) / (hi - lo);
    if (r > 32767) r = 32767;
    if (r < -32768) r = -32768;
    return (int16_t)r;
}

/*
 * The DOS window owns the pads while it is on top (no capture needed: a
 * pad cannot steer the desktop). On the way in, whatever the Atari was
 * holding is released; on the way out, the Atari is sent the pad as it is
 * now. Sends only on a change: a button, or a stick moving more than 1%.
 * Returns 1 when the pad is DOS's (the Atari emission is skipped).
 */
static int dos_tick(joypad *p, int i, int dos)
{
    if (!dos) {
        if (p->dos) {
            p->dos = 0;
            p->last_sent = -1;             /* the Atari gets it afresh   */
        }
        return 0;
    }
    if (!p->dos) {
        const int st_port = (i == 0) ? 1 : 0;
        if (p->last_sent > 0 && hooks.send_joy)
            hooks.send_joy(st_port, 0, 0); /* the Atari's: let go of it  */
        if (p->start_sent && hooks.send_key) {
            hooks.send_key(0x39, 0);
            p->start_sent = 0;
        }
        p->last_sent = 0;
        p->dos = 1;
        p->dos_btn = ~0u;                  /* force the first report    */
    }
    if (!hooks.dos_pad)
        return 1;
    int16_t ax[AX_N];
    unsigned btn = p->fd >= 0 ? p->btn : 0;
    int changed = btn != p->dos_btn;
    for (int a = 0; a < AX_N; a++) {
        ax[a] = p->fd >= 0 ? an_norm(p, a) : 0;
        int d = ax[a] - p->dos_ax[a];
        if (d > 327 || d < -327 || (ax[a] == 0) != (p->dos_ax[a] == 0))
            changed = 1;
    }
    /* an analogue trigger past half counts as the digital one too */
    if (ax[AX_LT] > 16384) btn |= B_LT;
    if (ax[AX_RT] > 16384) btn |= B_RT;
    if (changed && hooks.dos_pad(i, btn, ax)) {
        p->dos_btn = p->fd >= 0 ? p->btn : 0;
        memcpy(p->dos_ax, ax, sizeof ax);
    }
    return 1;
}

/* a stick mapped stick_wasd / stick_arrows: its four keys, held while it
 * is pushed past half way (the left stick's own hysteresis; the right
 * one gets the same here: on at 50 %, off below 35 %) */
static void rstick_update(joypad *p)
{
    for (int i = 0; i < 2; i++) {
        const int v = an_norm(p, AX_RX + i), s = p->rstick[i];
        int n = s;
        if (s == 0) n = v > 16384 ? 1 : v < -16384 ? -1 : 0;
        else if (s > 0) n = v < 11469 ? (v < -16384 ? -1 : 0) : 1;
        else n = v > -11469 ? (v > 16384 ? 1 : 0) : -1;
        p->rstick[i] = n;
    }
}

static void stick_keys(joypad *p, uint8_t *want)
{
    static const uint8_t sc[2][4] = {
        { 0x11, 0x1F, 0x1E, 0x20 },        /* W S A D: up down left right */
        { 0x48, 0x50, 0x4B, 0x4D },        /* the cursor keys            */
    };
    for (int s = 0; s < 2; s++) {
        const unsigned bit = s ? B_RS : B_LS;
        if (!(map_mask & bit))
            continue;
        const uint16_t a = map_act[bit_index(bit)][0];
        if (PT_TYPE(a) != PT_STICK || PT_VAL(a) > PS_ARROWS)
            continue;
        if (s) rstick_update(p);
        const int x = s ? p->rstick[0] : p->stick[0];
        const int y = s ? p->rstick[1] : p->stick[1];
        const uint8_t *k = sc[PT_VAL(a)];
        const int on[4] = { y < 0, y > 0, x < 0, x > 0 };
        for (int d = 0; d < 4; d++)
            if (on[d])
                want[k[d] >> 3] |= (uint8_t)(1u << (k[d] & 7));
    }
}

/* a stick mapped stick_mouse moves the IKBD mouse: nothing inside 20 %,
 * then speed rising with the square of the push to STICK_MOUSE_MAX ST
 * counts a second at full; fractions carry to the next tick. The mapped
 * mouse buttons (mouse_left / mouse_right) go with it. */
#define STICK_MOUSE_MAX 900
static void pad_mouse_tick(int dos)
{
    const uint64_t now = mon_now_us();
    uint64_t dt = mouse_last_us ? now - mouse_last_us : 0;
    mouse_last_us = now;
    if (dt > 50000) dt = 50000;            /* a stalled tick is no jump  */
    int mb = 0, dx = 0, dy = 0;
    for (int i = 0; i < JOY_USB_MAX_PADS && !dos; i++) {
        joypad *p = &pads[i];
        if (p->fd < 0)
            continue;
        mb |= (int)p->mbtn;
        for (int s = 0; s < 2; s++) {
            const unsigned bit = s ? B_RS : B_LS;
            if (!(map_mask & bit) || map_act[bit_index(bit)][0] != PT(PT_STICK, PS_MOUSE))
                continue;
            for (int c = 0; c < 2; c++) {
                const int v = an_norm(p, (s ? AX_RX : AX_LX) + c);
                const int m = v < 0 ? -v : v;
                if (m <= 6553) {
                    p->mfrac[c] = 0;
                    continue;
                }
                /* f = (m - dz) / (1 - dz), 0..1 in 1/32768 */
                const int64_t f = ((int64_t)(m - 6553) * 32768) / (32767 - 6553);
                /* counts in 1/65536: MAX * f^2 * dt */
                int64_t q = (int64_t)STICK_MOUSE_MAX * f * f / 32768;   /* MAX*f in 1/32768 units */
                q = q * 2 * (int64_t)dt / 1000000;                      /* to 1/65536 per dt */
                if (v < 0) q = -q;
                p->mfrac[c] += (int)q;
                const int whole = p->mfrac[c] / 65536;
                p->mfrac[c] -= whole * 65536;
                if (c) dy += whole; else dx += whole;
            }
        }
    }
    if ((dx || dy) && hooks.add_pad_mouse)
        hooks.add_pad_mouse(dx, dy);
    if (mb != mbtn_sent && hooks.set_pad_mbuttons) {
        hooks.set_pad_mbuttons(mb);
        mbtn_sent = mb;
    }
}

/* the keys the pads' mapped buttons hold, both pads together (LB and
 * LT on one key: held while either is); the DOS window has the pads
 * whole, so the Atari's keys are let go while it is on top */
static void padkey_tick(int dos)
{
    if (!map_mask || !hooks.send_key)
        return;
    uint8_t want[sizeof keys_down];
    memset(want, 0, sizeof want);
    for (int i = 0; i < JOY_USB_MAX_PADS && !dos; i++) {
        joypad *p = &pads[i];
        if (p->fd < 0)
            continue;
        for (int k = 0; k < MAP_BITS; k++)
            if (p->mapped & (1u << k))
                for (int t = 0; t < 2; t++)
                    if (PT_TYPE(map_act[k][t]) == PT_KEY) {
                        const int sc = PT_VAL(map_act[k][t]);
                        want[sc >> 3] |= (uint8_t)(1u << (sc & 7));
                    }
        stick_keys(p, want);
    }
    for (int sc = 1; sc < 128; sc++) {
        const int w = (want[sc >> 3] >> (sc & 7)) & 1;
        const int d = (keys_down[sc >> 3] >> (sc & 7)) & 1;
        if (w != d) {
            hooks.send_key((uint8_t)sc, w);
            keys_down[sc >> 3] ^= (uint8_t)(1u << (sc & 7));
        }
    }
}

void joy_usb_map_clear(void)
{
    memset(map_act, 0, sizeof map_act);
    map_mask = 0;
    memset(keys_down, 0, sizeof keys_down);
}

static int bit_index(unsigned bit)
{
    int k = 0;
    while (k < MAP_BITS && !(bit & (1u << k)))
        k++;
    return k;
}

int joy_usb_map_set(const char *button, const char *targets)
{
    const int bi = padmap_btn_index(button);
    if (bi < 0) {
        printf("[JOY] map: no such button \"%s\" (a b x y lb rb lt rt back start l3 r3 dup ddown dleft dright ls rs)\n", button);
        return -1;
    }
    char t[2][32] = { "", "" }, extra[8] = "";
    const int n = sscanf(targets, "%31s %31s %7s", t[0], t[1], extra);
    if (n < 1 || n > 2) {
        printf("[JOY] map %s \"%s\": want one or two targets\n", button, targets);
        return -1;
    }
    uint16_t a[2] = { 0, 0 };
    for (int i = 0; i < n; i++) {
        const int v = padmap_parse(t[i]);
        if (v < 0) {
            printf("[JOY] map %s: \"%s\" is not a target\n", button, t[i]);
            return -1;
        }
        if (!padmap_fits(bi, (uint16_t)v)) {
            printf("[JOY] map %s: \"%s\" is not for a %s\n", button, t[i],
                   bi >= PADMAP_STICK0 ? "stick" : "button");
            return -1;
        }
        a[i] = (uint16_t)v;
    }
    map_put(bi, a);
    return 0;
}

static void map_put(int bi, const uint16_t a[2])
{
    const unsigned bit = padmap_btns[bi].bit;
    const int k = bit_index(bit);
    map_act[k][0] = a[0];
    map_act[k][1] = a[1];
    if (a[0] || a[1]) map_mask |= bit;
    else map_mask &= ~bit;
    if (bit == B_A)                 /* a classic joystick's fire is A's */
    {
        const int kt = bit_index(B_TRIG);
        map_act[kt][0] = a[0];
        map_act[kt][1] = a[1];
        if (a[0] || a[1]) map_mask |= B_TRIG;
        else map_mask &= ~B_TRIG;
    }
}

void joy_usb_map_live(const uint16_t act[][2])
{
    pthread_mutex_lock(&next_lock);
    memcpy(next_act, act, sizeof next_act);
    atomic_store(&next_wanted, 1);
    pthread_mutex_unlock(&next_lock);
}

/* input thread: what the old mapping holds is let go, then the new one is
 * read against the pads as they are now */
static void map_take_next(void)
{
    if (!atomic_load_explicit(&next_wanted, memory_order_relaxed))
        return;
    for (int sc = 1; sc < 128; sc++)
        if (((keys_down[sc >> 3] >> (sc & 7)) & 1) && hooks.send_key)
            hooks.send_key((uint8_t)sc, 0);
    joy_usb_map_clear();
    pthread_mutex_lock(&next_lock);
    atomic_store(&next_wanted, 0);
    for (int b = 0; b < PADMAP_NBTN; b++)
        map_put(b, next_act[b]);
    pthread_mutex_unlock(&next_lock);
    for (int i = 0; i < JOY_USB_MAX_PADS; i++)
        if (pads[i].fd >= 0)
            publish(&pads[i]);
}

unsigned joy_usb_held(void)
{
    unsigned m = 0;
    for (int i = 0; i < JOY_USB_MAX_PADS; i++) {
        const joypad *p = &pads[i];
        if (p->fd < 0)
            continue;
        m |= p->btn | p->atrig;
        if (p->hat[0] < 0) m |= B_DLEFT;
        if (p->hat[0] > 0) m |= B_DRIGHT;
        if (p->hat[1] < 0) m |= B_DUP;
        if (p->hat[1] > 0) m |= B_DDOWN;
        for (int a = AX_LX; a <= AX_RY; a++) {
            const int v = an_norm(p, a);
            if (v > 16384 || v < -16384) m |= a <= AX_LY ? B_LS : B_RS;
        }
    }
    return m;
}

const char *joy_usb_name(int pad)
{
    return pad >= 0 && pad < JOY_USB_MAX_PADS && pads[pad].fd >= 0 ? pads[pad].name : "";
}

int joy_usb_key_line(const char *line)
{
    char btn[16] = "", key[24] = "", extra[8] = "", tgt[32];
    const int n = sscanf(line, "%15s %23s %7s", btn, key, extra);
    if (n != 2) {
        printf("[JOY] pad_key \"%s\": want a button and a key (pad_key lb z)\n", line);
        return -1;
    }
    if (padmap_key_sc(key) < 0) {
        printf("[JOY] pad_key %s %s: no such key\n", btn, key);
        return -1;
    }
    snprintf(tgt, sizeof tgt, "key_%s", key);
    if (joy_usb_map_set(btn, tgt) != 0)
        return -1;
    printf("[JOY] pad_key: %s presses %s\n", btn, key);
    return 0;
}

void joy_usb_resend(void)
{
    atomic_store(&resend_wanted, 1);
}

void joy_usb_tick(void)
{
    const int resend = atomic_exchange(&resend_wanted, 0);
    map_take_next();

    /* monitoring with no real IKBD to do the reporting: report ourselves
     * at the rate the guest asked for */
    const int mon = atomic_load(&mon_mode);
    if (mon != JOY_MON_OFF && hooks.send_raw && hooks.standalone && hooks.standalone())
    {
        for (int i = 0; i < JOY_USB_MAX_PADS; i++)
            if (pads[i].dirty) publish(&pads[i]);
        const uint64_t now = mon_now_us();
        if (now >= mon_next_us)
        {
            mon_next_us = now + (uint64_t)atomic_load(&mon_rate_cs) * 10000u;
            if (mon == JOY_MON_JOY)
            {
                uint8_t r[2] = { mon_buttons(), mon_dirs() };
                hooks.send_raw(r, 2);
            }
            else
            {
                uint8_t r = mon_fire();
                hooks.send_raw(&r, 1);
            }
        }
        return;                            /* nothing else is reported  */
    }

    const int dos = hooks.dos_owns && hooks.dos_owns();
    for (int i = 0; i < JOY_USB_MAX_PADS; i++)
    {
        joypad *p = &pads[i];
        if (p->fd < 0 && p->last_sent <= 0 && !p->dos)
            continue;                      /* free and already released */
        if (p->dirty)
            publish(p);                    /* SYN-less device           */

        if (dos_tick(p, i, dos))
            continue;                      /* the DOS window has it     */

        const int joy = atomic_load_explicit(&p->joy, memory_order_relaxed);
        const int pad = atomic_load_explicit(&p->pad, memory_order_relaxed);
        const int st_port = (i == 0) ? 1 : 0;
        /* the STE extras (B/C/OPTION/PAUSE) only matter to the STBOX STE
         * tier; the main machine reads them straight from joy_usb_ste_* */
        const int key = joy | (pad << 8);

        if (key != p->last_sent || (resend && joy != 0))
        {
            if (i == 0 && hooks.set_joy_rbutton)
                hooks.set_joy_rbutton((joy & STJOY_FIRE) != 0);
            if (!hooks.send_joy ||
                hooks.send_joy(st_port, (uint8_t)joy, (uint8_t)pad))
                p->last_sent = key;
        }

        /* Start -> Space: many ST games start or pause on the space bar,
         * unless the mapping gives Start a job of its own */
        const int start = (p->fd >= 0) && (p->btn & B_START) && !(map_mask & B_START);
        if (start != p->start_sent && hooks.send_key)
        {
            hooks.send_key(0x39, start);
            p->start_sent = start;
        }
        if (p->fd < 0)
            p->last_sent = 0;              /* release flushed, slot idle */
    }
    padkey_tick(dos);
    if (map_mask & (B_LS | B_RS) || mbtn_sent ||
        pads[0].mbtn || pads[1].mbtn)
        pad_mouse_tick(dos);
}

/* ------------------------------------------------------------------ */
/* CPU-thread readers                                                  */
/* ------------------------------------------------------------------ */

/* one pad as joy_usb sees it, for a diagnostic line (any thread; a
 * torn value costs one misleading line) */
int joy_usb_describe(int pad, char *buf, int n)
{
    if (pad < 0 || pad >= JOY_USB_MAX_PADS) return 0;
    const joypad *p = &pads[pad];
    if (p->fd < 0) return snprintf(buf, (size_t)n, "pad %d: none", pad);
    return snprintf(buf, (size_t)n,
        "pad %d: joy %02X sent %X | buttons %04X hat %d,%d stick %d,%d"
        " (x %d y %d, centre %d,%d on %d off %d) start %d",
        pad, (unsigned)atomic_load(&p->joy), (unsigned)p->last_sent, p->btn,
        p->hat[0], p->hat[1], p->stick[0], p->stick[1], p->raw[AX_LX], p->raw[AX_LY],
        p->ax[0].centre, p->ax[1].centre, p->ax[0].on, p->ax[0].off, p->start_sent);
}

uint8_t joy_usb_state(int st_port)
{
    const joypad *p = &pads[st_port == 1 ? 0 : 1];
    return atomic_load_explicit(&p->joy, memory_order_relaxed);
}

int joy_usb_count(void)
{
    return atomic_load(&n_pads);
}

/* Real-IKBD packet framing: bytes owed after each header. */
static int ikbd_pkt_len(uint8_t h)
{
    switch (h)
    {
        case 0xF6: return 7;               /* status                   */
        case 0xF7: return 5;               /* absolute mouse           */
        case 0xF8: case 0xF9: case 0xFA: case 0xFB: return 2;
        case 0xFC: return 6;               /* clock                    */
        case 0xFD: return 2;               /* joystick interrogation   */
        case 0xFE: case 0xFF: return 1;    /* joystick event           */
        default:   return 0;               /* key                      */
    }
}

uint8_t joy_usb_real_rx_filter(uint8_t v)
{
    static int left, idx;
    static uint8_t hdr;

    if (!JOY_USB_enabled)
        return v;
    /* monitoring: the real IKBD sends nothing but reports, so the pad is
     * ORed into each one - pairs for $17, single bytes for $18 */
    const int mon = atomic_load(&mon_mode);
    if (mon == JOY_MON_JOY)
    {
        const int i = atomic_fetch_xor(&mon_idx, 1);
        return (uint8_t)(v | (i == 0 ? mon_buttons() : mon_dirs()));
    }
    if (mon == JOY_MON_FIRE)
        return (uint8_t)(v | mon_fire());
    if (left == 0)
    {
        hdr  = v;
        left = ikbd_pkt_len(v);
        idx  = 0;
        return v;
    }
    left--;
    idx++;
    if (hdr == 0xFD)                        /* $FD j0 j1: OR our pads in */
        v |= joy_usb_state(idx == 1 ? 0 : 1);
    return v;
}

/* ------------------------------------------------------------------ */
/* STE enhanced joypad ports                                           */
/*                                                                     */
/* $FF9202 write: column select, active low. Bits 0-3 pad A, 4-7 pad B; */
/* bit 0/4 = directions + fire A + PAUSE, 1/5 = B + keypad row 1,      */
/* 2/6 = C + row 2, 3/7 = OPTION + row 3 (Jaguar pad; Hatari joy.c).  */
/* $FF9200 read, low byte: bit 1 pad A button (of the selected column), */
/* bit 0 pad A PAUSE; bits 3/2 the same for pad B. High byte = Mega STE */
/* DIP switches, left as the bus returned it.                          */
/* $FF9202 read, high byte: low nibble pad A directions (or keypad row) */
/* for the selected column, high nibble pad B. All active low.         */
/* We only ever clear bits, so a real pad on the real port still works.*/
/* ------------------------------------------------------------------ */

static _Atomic uint16_t ste_select;        /* last $FF9202 write       */

static uint8_t pad_nibble(int pad, int sel)      /* sel = 4 column bits */
{
    const joypad *p = &pads[pad];
    if (p->fd < 0 || (sel & 0x0F) == 0x0F)
        return 0x0F;                        /* no column: all high      */
    if (!(sel & 0x01))
        return (uint8_t)(~atomic_load_explicit(&p->joy, memory_order_relaxed) & 0x0F);
    /* keypad rows, bits 0-3 top to bottom of the column: column 1
     * * 7 4 1, column 2 0 8 5 2, column 3 # 9 6 3 (STE/Falcon enhanced
     * joystick, the Jaguar pad's matrix) */
    static const uint8_t col[3][4] = {
        { PK_STAR, 7, 4, 1 }, { 0, 8, 5, 2 }, { PK_HASH, 9, 6, 3 },
    };
    const int c = !(sel & 0x02) ? 0 : !(sel & 0x04) ? 1 : !(sel & 0x08) ? 2 : -1;
    if (c < 0)
        return 0x0F;
    const uint16_t kp = atomic_load_explicit(&p->kp, memory_order_relaxed);
    uint8_t v = 0x0F;
    for (int r = 0; r < 4; r++)
        if (kp & (1u << col[c][r]))
            v &= (uint8_t)~(1u << r);
    return v;
}

static uint8_t pad_buttons(int pad, int sel)     /* 2 bits: fire, pause */
{
    const joypad *p = &pads[pad];
    uint8_t v = 0x03;
    if (p->fd < 0 || (sel & 0x0F) == 0x0F)
        return v;
    const uint8_t b = atomic_load_explicit(&p->pad, memory_order_relaxed);
    if (!(sel & 0x01))
    {
        if (b & STPAD_A)      v &= (uint8_t)~0x02;
        if (b & STPAD_PAUSE)  v &= (uint8_t)~0x01;
    }
    else if (!(sel & 0x02)) { if (b & STPAD_B)      v &= (uint8_t)~0x02; }
    else if (!(sel & 0x04)) { if (b & STPAD_C)      v &= (uint8_t)~0x02; }
    else if (!(sel & 0x08)) { if (b & STPAD_OPTION) v &= (uint8_t)~0x02; }
    return v;
}

uint32_t joy_usb_ste_read(uint32_t a, int size, uint32_t real)
{
    if (!JOY_USB_enabled || atomic_load(&n_pads) == 0)
        return real;

    const int sel = atomic_load_explicit(&ste_select, memory_order_relaxed);
    /* our 4-byte window, active-low, 1 = leave the bus bit alone */
    const uint8_t btn  = (uint8_t)(0xF0 | (pad_buttons(1, sel >> 4) << 2)
                                        |  pad_buttons(0, sel));
    const uint8_t dirs = (uint8_t)((pad_nibble(1, sel >> 4) << 4)
                                  | pad_nibble(0, sel));
    const uint32_t mask = 0xFF000000u | ((uint32_t)btn << 16) |
                          ((uint32_t)dirs << 8) | 0xFFu;   /* 9200.b 9201.b 9202.b 9203.b */

    const int off = (int)(a & 3);
    uint32_t m;
    if (size == 4)      m = mask;
    else if (size == 2) m = (mask >> (16 - off * 8)) & 0xFFFFu;
    else                m = (mask >> (24 - off * 8)) & 0xFFu;
    return real & m;
}

void joy_usb_ste_write(uint32_t a, int size, uint32_t v)
{
    if (!JOY_USB_enabled)
        return;
    const int off = (int)(a & 3);
    uint16_t w;
    if (size == 4)      w = (uint16_t)(v & 0xFFFF);          /* 9202 = low word */
    else if (size == 2) { if (off != 2) return; w = (uint16_t)v; }
    else
    {
        if (off != 2 && off != 3) return;
        uint16_t cur = atomic_load(&ste_select);
        w = off == 2 ? (uint16_t)((cur & 0x00FF) | (v << 8))
                     : (uint16_t)((cur & 0xFF00) | (v & 0xFF));
    }
    atomic_store_explicit(&ste_select, w, memory_order_relaxed);
}
