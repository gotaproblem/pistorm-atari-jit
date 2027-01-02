/*
 * padlive.h - the "PSPAD" NatFeat: PSPAD.PRG's view of the gamepad. Which
 * mapping the pad uses is changed here and now, from the desktop, without
 * a restart; "keep" makes it the profile's (its pad_map line). The same
 * mappings as STL's Pad mappings page, in the same psctrl.cfg.
 */
#ifndef PADLIVE_H
#define PADLIVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSPAD_API_VERSION 1

enum pspad_op {
    PSPAD_VERSION = 0,
    PSPAD_INFO,      /* p0 = PSI_*                              -> value    */
    PSPAD_STR,       /* p0 = PSS_*, p1 i, p2 buf, p3 len        -> length   */
    PSPAD_USE,       /* p0 mapping (0 = Normal)     in use now, not saved   */
    PSPAD_KEEP,      /* the mapping in use becomes the profile's            */
    PSPAD_TARGETS,   /* p0 button               -> how many things it can do */
    PSPAD_TARGET,    /* p0 mapping, p1 button   -> which one it does        */
    PSPAD_SET,       /* p0 mapping, p1 button, p2 target      saved at once */
    PSPAD_FIRE,      /* p0 mapping, p1 button   the joystick's fire too: on/off */
    PSPAD_NEW,       /* p0 mapping to copy, p1 name ptr     -> its number   */
    PSPAD_RELOAD     /* read psctrl.cfg again                               */
};
enum pspad_info {
    PSI_ENABLED = 0, /* the profile has `usb gamepad`        */
    PSI_PADS,        /* pads connected                       */
    PSI_MAPS,        /* mappings, Normal (0) included        */
    PSI_USED,        /* the one in use                       */
    PSI_KEPT,        /* the profile's own                    */
    PSI_BUTTONS,     /* buttons and sticks a mapping has     */
    PSI_HELD         /* bit n = button n is held now         */
};
enum pspad_str {
    PSS_MAP = 0,     /* mapping i's name                     */
    PSS_BUTTON,      /* button i's label                     */
    PSS_DOES,        /* i = mapping << 8 | button: in words  */
    PSS_TARGET,      /* i = button << 8 | target: in words   */
    PSS_PAD,         /* pad i's name                         */
    PSS_PROFILE      /* the profile's name                   */
};
#define PSPAD_E_BAD   -1
#define PSPAD_E_SAVE  -2
#define PSPAD_E_NAME  -3    /* 1-16 small letters, digits or - */
#define PSPAD_E_TAKEN -4
#define PSPAD_E_FULL  -5

/* at start, once the profile's mapping is set */
void padlive_init(const char *cfg_path, const char *section, const char *map);
/* CPU thread. STR and NEW go through psctrl_guest_write/_read */
int32_t padlive_call(uint32_t op, const uint32_t p[4]);

#ifdef __cplusplus
}
#endif
#endif
