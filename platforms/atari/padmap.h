/*
 * padmap.h - pad mappings: what each Xbox pad button does, chosen on
 * STL's Mappings page and used by the emulator (joy_usb.c) for every
 * profile it launches. Shared by both; no other dependencies.
 *
 * In psctrl.cfg, all in [psctrl]:
 *   pad_map  = jaguar                    the mapping in use (none/normal:
 *                                        the pad does what it always did)
 *   pad_maps = jaguar spacecadet         the mappings, in page order
 *   map_jaguar_a = jag_b fire            one line per button that is not
 *                                        left at normal: one or two targets
 *
 * Buttons: a b x y lb rb lt rt back start l3 r3 dup ddown dleft dright.
 * The left stick stays the joystick.
 * Targets: none, fire, joy_up joy_down joy_left joy_right,
 *          jag_a jag_b jag_c jag_option jag_pause (Jaguar / STE pad),
 *          kp_0 .. kp_9 kp_star kp_hash (the Jaguar keypad),
 *          key_<key> (an ST key: key_z key_space key_f2 key_up ...).
 */
#ifndef PADMAP_H
#define PADMAP_H

#include <stdint.h>

#define PADMAP_NBTN   16
#define PADMAP_NAME   16          /* longest mapping name, letters/digits/- */
#define PADMAP_MAX    24          /* mappings on the page                   */

/* a target: type in the high byte, its value in the low one; 0 = normal */
enum { PT_NORMAL = 0, PT_NONE, PT_FIRE, PT_JOY, PT_JAG, PT_KP, PT_KEY };
#define PT(t, v)      ((uint16_t)(((t) << 8) | ((v) & 0xFF)))
#define PT_TYPE(x)    ((x) >> 8)
#define PT_VAL(x)     ((x) & 0xFF)
enum { PJ_UP, PJ_DOWN, PJ_LEFT, PJ_RIGHT };
enum { PG_A, PG_B, PG_C, PG_OPTION, PG_PAUSE };
#define PK_STAR 10
#define PK_HASH 11

struct padmap_btn {
    const char *name;      /* cfg token: "lb"                         */
    const char *label;     /* the page: "LB (left bumper)"            */
    unsigned    bit;       /* JOYB_* (joy_usb.h)                      */
};
extern const struct padmap_btn padmap_btns[PADMAP_NBTN];
int padmap_btn_index(const char *name);          /* -1: no such button */

/* "jag_b" -> PT(PT_JAG, PG_B); -1 if it is not a target */
int  padmap_parse(const char *tok);
/* the cfg token / the page's words for a target */
void padmap_token(uint16_t t, char *out, int n);
void padmap_label(uint16_t t, char *out, int n);

/* an ST key name ("z", "space", "f2", "$2C") -> scancode, -1 if none */
int  padmap_key_sc(const char *k);

/* every target the page offers, in its order */
int  padmap_choices(const uint16_t **list);

/* the built-in mappings STL writes into psctrl.cfg the first time the page
 * opens: name, then "button target [target]" lines ending in NULL */
struct padmap_builtin { const char *name; const char *const *lines; };
extern const struct padmap_builtin padmap_builtins[];
extern const int padmap_nbuiltins;

/* a name the page and the cfg accept (1) */
int  padmap_name_ok(const char *s);

#endif
