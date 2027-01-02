/*
 * joy_usb.h - USB/Bluetooth game controllers as Atari joysticks
 *
 * "usb gamepad" in the cfg. Xbox (and any other evdev gamepad) pads on the
 * Pi become the ST's joysticks: pad 0 is joystick 1 (the game port, IKBD
 * $FF packets) and STE enhanced joypad A; pad 1 is joystick 0 (the mouse
 * port, $FE) and joypad B. Joystick only - the pad never drives the GEM
 * pointer.
 *
 * The evdev reading lives in kbd_usb.c's input thread (it already owns
 * /dev/input, hotplug and the ACIA injection ring); this module owns the
 * pad state, the mapping and the STE port register model.
 *
 * Threading:
 *   input thread : joy_usb_dev_*, joy_usb_handle_event, joy_usb_tick
 *   CPU thread   : joy_usb_state, joy_usb_ste_*, joy_usb_real_rx_filter
 */
#ifndef JOY_USB_H
#define JOY_USB_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct input_event;

/* Master enable ("usb gamepad"). Pads are only opened when set. */
extern bool JOY_USB_enabled;

#define JOY_USB_MAX_PADS 2

/* ST joystick byte: bits 0-3 up/down/left/right, bit 7 fire */
#define STJOY_UP    0x01
#define STJOY_DOWN  0x02
#define STJOY_LEFT  0x04
#define STJOY_RIGHT 0x08
#define STJOY_FIRE  0x80

/* STE joypad extra buttons (Jaguar-pad layout, see Hatari joy.c) */
#define STPAD_A      0x01
#define STPAD_B      0x02
#define STPAD_C      0x04
#define STPAD_OPTION 0x08
#define STPAD_PAUSE  0x10

/* ---- input thread --------------------------------------------------- */
/* Is this evdev node a gamepad? keybits/absbits are the EVIOCGBIT masks
 * the caller already fetched. */
int  joy_usb_is_gamepad(const unsigned long *evbits,
                        const unsigned long *keybits,
                        const unsigned long *absbits);
/* Claim a pad slot for an open fd (reads the axis ranges). Returns the
 * pad index, or -1 when both slots are taken. */
int  joy_usb_dev_open(int fd, const char *name);
void joy_usb_dev_close(int pad);
void joy_usb_handle_event(int pad, const struct input_event *ev);
/* Periodic (every input-thread tick): emit IKBD packets for changed
 * state. Hook provided by kbd_usb.c; see joy_usb_emit_hooks. */
void joy_usb_tick(void);

/* What kbd_usb.c provides for emission. joy_usb.c never touches the ring
 * directly, so all IKBD-mode gating stays in one place (kbd_usb.c). */
typedef struct {
    /* Send a joystick event for ST port (0 = mouse port, 1 = game port)
     * with the given state byte and the STE pad extras (STPAD_*). Return
     * 1 if it was accepted (so the pad's "last sent" state advances), 0
     * to retry next tick. */
    int (*send_joy)(int st_port, uint8_t state, uint8_t pad_buttons);
    /* Pad 0's fire while the IKBD mouse is on = right mouse button. */
    void (*set_joy_rbutton)(int down);
    /* The mouse buttons the pads' mappings hold (bit1 left, bit0 right,
     * as in the IKBD's F8 header), and mouse motion from a stick mapped
     * stick_mouse, in ST mouse counts. NULL: not offered. */
    void (*set_pad_mbuttons)(int buttons);
    void (*add_pad_mouse)(int dx, int dy);
    /* Start button -> Space bar tap (ST scancode $39). */
    void (*send_key)(uint8_t st_scan, int pressed);
    /* Raw bytes for the guest (monitoring-mode reports). */
    void (*send_raw)(const uint8_t *bytes, int n);
    /* 1 when no real IKBD is answering, so nobody else will report. */
    int  (*standalone)(void);
    /* The DOS window (PSDOS) is on top: the pads are its, whole - every
     * button, both sticks, the triggers - and the Atari gets nothing from
     * them (a direction held at the switch is released first). */
    int  (*dos_owns)(void);
    /* Full pad state for DOS. buttons = JOYB_* bits; ax = left X, left Y,
     * right X, right Y (-32768..32767), left/right trigger (0..32767).
     * 0 = not taken (queue full): it is offered again next tick. */
    int  (*dos_pad)(int pad, unsigned buttons, const int16_t ax[6]);
} joy_usb_emit_hooks;

/* the pad's buttons as dos_pad reports them (Xbox names) */
#define JOYB_A       0x00001
#define JOYB_B       0x00002
#define JOYB_X       0x00004
#define JOYB_Y       0x00008
#define JOYB_LB      0x00010
#define JOYB_RB      0x00020
#define JOYB_START   0x00040
#define JOYB_SELECT  0x00080
#define JOYB_DUP     0x00100
#define JOYB_DDOWN   0x00200
#define JOYB_DLEFT   0x00400
#define JOYB_DRIGHT  0x00800
#define JOYB_TRIG    0x01000   /* BTN_TRIGGER: a classic joystick's fire */
#define JOYB_L3      0x02000
#define JOYB_R3      0x04000
#define JOYB_LT      0x08000   /* digital trigger (TL2), or the analogue one past half */
#define JOYB_RT      0x10000
#define JOYB_LS      0x20000   /* the sticks: never pressed, only mapped */
#define JOYB_RS      0x40000
void joy_usb_set_hooks(const joy_usb_emit_hooks *h);

/* The pad mapping (padmap.h; STL's Mappings page, [psctrl] pad_map):
 * joy_usb_map_clear forgets it; joy_usb_map_set gives one button
 * ("lb", padmap.h's names) one or two targets ("jag_b fire", "key_z").
 * A mapped button does its targets and stops doing its joystick/joypad
 * job; "normal" puts it back. Both pads. 0, or -1 with a [JOY] line
 * saying what was wrong. Before the pads open (emulator start). */
void joy_usb_map_clear(void);
int  joy_usb_map_set(const char *button, const char *targets);
/* "pad_key <button> <key>" (a profile's cfg, used only while the mapping
 * is Normal): the same as map_set(button, "key_<key>") */
int  joy_usb_key_line(const char *line);

/* A whole new mapping while the pads are in use (PSPAD), by padmap_btns
 * index: the input thread takes it over at its next tick and lets go of
 * whatever the old one held. Any thread. */
void joy_usb_map_live(const uint16_t act[][2]);
/* The buttons held now on any pad, and the sticks pushed past half way
 * (JOYB_* bits; any thread, for a display). A pad's name, "" if none. */
unsigned joy_usb_held(void);
const char *joy_usb_name(int pad);

/* The IKBD (re)entered joystick event mode ($14): a real IKBD forgets its
 * previous joystick state, so held directions are sent again. Any thread. */
void joy_usb_resend(void);

/* ---- CPU thread ----------------------------------------------------- */
/* Current ST joystick byte for a port (0 = mouse port, 1 = game port). */
uint8_t joy_usb_state(int st_port);
int joy_usb_describe(int pad, char *buf, int n);    /* diagnostic line */
/* Number of pads attached (for status displays). */
int     joy_usb_count(void);

/* Real-IKBD byte on its way to the main guest: merge pad state into a
 * joystick-interrogation reply ($FD j0 j1) or a monitoring report. Keeps
 * its own packet framing; call it with EVERY real byte the main guest
 * receives, in order. */
uint8_t joy_usb_real_rx_filter(uint8_t v);

/* IKBD $17 (joystick monitoring, rate in 1/100 s) / $18 (fire button
 * monitoring): the IKBD then sends nothing but reports. mode 0 = off,
 * 1 = joystick monitoring, 2 = fire monitoring. Any thread. */
#define JOY_MON_OFF  0
#define JOY_MON_JOY  1
#define JOY_MON_FIRE 2
void joy_usb_monitor_set(int mode, int rate_cs);

/* STE enhanced joypad ports, $FF9200 (buttons) / $FF9202 (directions and
 * column select). The real chips answer on an STE - merge our pads into
 * what came back (active low). `a` is the folded 24-bit address, `size`
 * 1/2/4, `real` the bus value. On a plain ST the bus errors before this
 * is reached, so no machine-type switch is needed. */
uint32_t joy_usb_ste_read(uint32_t a, int size, uint32_t real);
void     joy_usb_ste_write(uint32_t a, int size, uint32_t v);
static inline int joy_usb_ste_addr(uint32_t a)
{
    return (a & 0x00FFFFFCu) == 0x00FF9200u;
}

#ifdef __cplusplus
}
#endif

#endif /* JOY_USB_H */
