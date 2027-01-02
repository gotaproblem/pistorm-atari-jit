/*
 * setup_enums.c - see setup_enums.h.
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "setup_enums.h"

/* cpu_types[] in config_file.c, without NONE */
static const char *cpu[]     = { "68000", "68010", "68020", "68030",
                                 "68040", "68060" };
/* CONFITEM_MACHINE: st / ste / megast are the only hosts for the board;
 * falcon is the Falcon's _MCH on the STE hardware, for software that
 * insists on a Falcon (with psvidel + falcon_dsp) */
static const char *machine[] = { "st", "ste", "megast", "falcon", "ct60", "tt" };
/* CONFITEM_SHIFTER: strncasecmp(arg, "ste") decides, so two values */
static const char *shifter[] = { "st", "ste" };
/* CONFITEM_BLITTER: "real" = pass-through, else a boolean. No line =
 * follows the machine (config_file.c blitter_machine_default): off on a
 * plain ST, emulated on an STE, Mega ST or Falcon. "" = remove the key. */
static const char *blitter[] = { "", "disabled", "enabled", "real" };
static const char *blitter_l[]={ "not set - follows the machine",
                                 "off", "emulated", "real - the board's own chip" };
/* CONFITEM_MONITOR: forces the GPIP7 monitor-detect bit */
static const char *monitor[] = { "auto", "mono", "colour" };
/* the `vga` line is "<card> <driver>". Only the ET4000 has an
 * implementation (platforms/atari/et4000); ATI and MATROX are names in
 * graphics_card_types[] with nothing behind them, so they are not offered.
 * The four drivers are real: each selects an address map in emulator.c's
 * et4kaddresses[] (NOVA/NVDI/FVDI at $D00000, XVDI at $B00000). */
static const char *vga[]     = { "ET4000AX FVDI", "ET4000AX NVDI",
                                 "ET4000AX NOVA", "ET4000AX XVDI", "NONE" };
/* jit_cache is in KB; 16384 is the compiled-in maximum */
static const char *cache[]   = { "2048", "4096", "8192", "16384" };
/* CONFITEM_TTRAM: a bool, or a size; the parser clamps at 256 MB, which
 * is the natmem reserve and the emulator.c ceiling ("all three must agree") */
static const char *ttram[]   = { "disabled", "32M", "64M", "128M", "256M" };
/* CONFITEM_STBOX_MACHINE */
static const char *stbox[]   = { "st", "ste" };
/* CONFITEM_STBOX_HOSTFS: the machine's hostfs drives in the box */
static const char *boxfs[]   = { "off", "ro", "rw" };
static const char *boxfs_l[] = { "off - the box has floppy A: only",
                                 "ro - the hostfs drives, read-only",
                                 "rw - the hostfs drives, as their lines say" };
/* engine: what runs the build - this emulator, or stboxmetal (the box
 * ST in the Pi driving the real Shifter/YM/IKBD, stbox_metal.c) */
static const char *engine[]   = { "emulator", "metal" };
static const char *engine_l[] = { "emulator - JIT / 68000 core (default)",
                                  "metal - box ST on the real chips (games)" };
/* audio_frames: the SDL buffer ladder (psctrl_settings.cpp L_frames) */
static const char *frames[]  = { "512", "1024", "2048", "4096", "8192" };
/* fvdi_scale: how an fVDI screen fills HDMI (psctrl_settings.cpp L_fvdiscale) */
static const char *fvdiscale[]  = { "fit", "integer", "stretch", "fit_sharp" };
static const char *fvdiscale_l[]= { "fit - fill keeping aspect (default)",
                                    "integer - whole multiples only, centred",
                                    "stretch - fill, ignore aspect",
                                    "fit_sharp - fill keeping aspect, no smoothing" };
/* jit_power: 0 is the JIT off; 1..6 is the compiled-chain budget on a
 * log2 ladder, 256 << (n-1), so 3 is the 1024 default (psctrl_settings.cpp) */
/* cpu_speed: the interpreter paced at a real 68000 clock (JIT off) */
static const char *cpuspeed[]  = { "8mhz", "16mhz" };
static const char *cpuspeed_l[]= { "8mhz - a real ST", "16mhz - a Mega STE" };
static const char *jitpow[]  = { "0", "1", "2", "3", "4", "5", "6", "7", "8" };
static const char *jitpow_l[]= { "0 - JIT disabled", "1 - 256", "2 - 512",
                                 "3 - 1024 (default)", "4 - 2048",
                                 "5 - 4096", "6 - 8192", "7 - 16384", "8 - 32768" };
/* stram_size. The Pi-side ST-RAM is a flat 4 MB backed by Pi memory, and
 * that is what the guest sees when the key is ABSENT - a 1 MB board is
 * told it has 4 MB. Setting the key does the opposite: the Pi aliases
 * exactly like the real banks so TOS sizes the true amount, which the
 * native Shifter display needs (TOS puts the frame buffer at the top of
 * what it thinks it has). So "not set" is the way to get 4 MB, and the
 * sizes below CAP at the chips actually on the board. The empty value
 * means "remove the key". */
static const char *stram[]   = { "", "128K", "512K", "1M", "2M", "2560K", "4M" };
static const char *stram_l[] = { "not set - flat 4 MB, Pi-backed (APJ-OS)",
                                 "128K  (honest: caps at the board)",
                                 "512K  (honest: caps at the board)",
                                 "1M    (honest: caps at the board)",
                                 "2M    (honest: caps at the board)",
                                 "2.5M  (honest: caps at the board)",
                                 "4M    (honest: caps at the board)" };

/* falcon_stram: a Falcon's ST-RAM. Unset = the board's 4MB; 14M = a
 * 14MB Falcon, the 10MB above the board's 4MB backed by Pi memory
 * (Falcon TOS 4.0x sizes it; the real Shifter sees only the first 4MB). */
/* mmu: off, UAE's full MMU (interpreter only), or the 68030/040/060
 * translation layer with the JIT on (mmu_jit.cpp) */
static const char *mmu[]     = { "disabled", "enabled", "jit" };
static const char *mmu_l[]   = { "disabled",
                                 "enabled - full MMU, JIT forced off",
                                 "jit - 68030/040/060 MMU with the JIT on" };

static const char *fstram[]  = { "", "14M" };
static const char *fstram_l[]= { "not set - 4MB (the board's)",
                                 "14M - 14MB Falcon, Pi-backed above 4MB" };

/* The words the parser accepts for the same choice. A bare key counts as
 * the empty string: `blitter` alone means enabled, `ttram` alone means
 * 128M (CONFITEM_TTRAM: empty or a true word -> 128 MB). */
struct alias { const char *key, *word, *choice; };
static const struct alias aliases[] = {
    { "blitter", "",            "enabled"  },
    { "blitter", "on",          "enabled"  },
    { "blitter", "1",           "enabled"  },
    { "blitter", "yes",         "enabled"  },
    { "blitter", "true",        "enabled"  },
    { "blitter", "enable",      "enabled"  },
    { "blitter", "off",         "disabled" },
    { "blitter", "0",           "disabled" },
    { "blitter", "no",          "disabled" },
    { "blitter", "false",       "disabled" },
    { "blitter", "disable",     "disabled" },
    { "ttram",   "",            "128M"     },
    { "ttram",   "on",          "128M"     },
    { "ttram",   "1",           "128M"     },
    { "ttram",   "yes",         "128M"     },
    { "ttram",   "true",        "128M"     },
    { "ttram",   "enabled",     "128M"     },
    { "ttram",   "enable",      "128M"     },
    { "ttram",   "off",         "disabled" },
    { "ttram",   "0",           "disabled" },
    { "ttram",   "no",          "disabled" },
    { "ttram",   "false",       "disabled" },
    { "ttram",   "disable",     "disabled" },
    { "monitor", "",            "auto"     },
    { "monitor", "color",       "colour"   },
    { "monitor", "rgb",         "colour"   },
    { "monitor", "sc1224",      "colour"   },
    { "monitor", "monochrome",  "mono"     },
    { "monitor", "sm124",       "mono"     },
    { "monitor", "high",        "mono"     },
    { "shifter", "",            "st"       },
    { "mmu",     "",            "enabled"  },
    { "mmu",     "on",          "enabled"  },
    { "mmu",     "1",           "enabled"  },
    { "mmu",     "yes",         "enabled"  },
    { "mmu",     "true",        "enabled"  },
    { "mmu",     "enable",      "enabled"  },
    { "mmu",     "68030",       "enabled"  },
    { "mmu",     "68040",       "enabled"  },
    { "mmu",     "68060",       "enabled"  },
    { "mmu",     "off",         "disabled" },
    { "mmu",     "0",           "disabled" },
    { "mmu",     "no",          "disabled" },
    { "mmu",     "false",       "disabled" },
    { "mmu",     "disable",     "disabled" },
    { "machine", "mst",         "megast"   },
};

struct table { const char *key; const char **list; const char **labels; int n; };

#define T(k, a)      { k, a, NULL, (int)(sizeof(a) / sizeof(a[0])) }
#define TL(k, a, l)  { k, a, l,    (int)(sizeof(a) / sizeof(a[0])) }
static const struct table tables[] = {
    T("cpu", cpu), T("machine", machine), T("shifter", shifter),
    TL("blitter", blitter, blitter_l), T("monitor", monitor), T("vga", vga),
    T("jit_cache", cache), T("ttram", ttram), T("stbox_machine", stbox),
    TL("stbox_hostfs", boxfs, boxfs_l),
    TL("stbox_cpu_speed", cpuspeed, cpuspeed_l),
    T("audio_frames", frames),
    TL("engine", engine, engine_l),
    TL("fvdi_scale", fvdiscale, fvdiscale_l),
    TL("jit_power", jitpow, jitpow_l),
    TL("cpu_speed", cpuspeed, cpuspeed_l),
    TL("stram_size", stram, stram_l),
    TL("falcon_stram", fstram, fstram_l),
    TL("mmu", mmu, mmu_l),
};
#undef T
#undef TL

/*
 * Keys the page offers even when the section does not have them: a
 * machine with no `network` line could not be given one, because the
 * page could only edit what was already in the file. A row for one of
 * these shows its default until it is set, and setting it writes the key.
 */
static const struct { const char *key, *dflt; } known[] = {
    { "engine",       "emulator" },
    { "network",      "disabled" },
    { "jit_power",    "3"        },
    { "jit_cache",    "8192"     },   /* jit_glue.cpp: 8192 KB with no line */
    { "stram_size",   ""         },   /* "" = not set = flat 4 MB */
    { "blitter",      ""         },   /* "" = not set = follows the machine */
    { "acsi",         "disabled" },
    { "monitor",      "auto"     },
    { "shifter",      "st"       },
    { "stbox_tos",    ""         },
    { "stbox_floppy", ""         },
    { "stbox_hostfs", "off"      },
    { "stbox_cpu_speed", "8mhz"  },
    { "stbox_ide0",   ""         },
    { "stbox_ide1",   ""         },
    { "stbox_acsi0",  ""         },
    { "stbox_acsi1",  ""         },
    { "stram_cache",  "disabled" },
    { "stram_direct", "disabled" },
    { "mouse_thresh", "0"        },
    { "mouse_scale",  "1"        },
};

/* Typed numbers every build carries in the file, written with their
 * default on save when a section has no line for them. Every switch is
 * written the same way - se_default_word(). */
static const struct { const char *key, *dflt; } always[] = {
    { "mouse_thresh", "0"        },
    { "mouse_scale",  "1"        },
};

const char *se_always(int i, const char **dflt)
{
    if (i < 0 || i >= (int)(sizeof always / sizeof always[0]))
        return NULL;
    if (dflt) *dflt = always[i].dflt;
    return always[i].key;
}

const char *se_known(int i)
{
    if (i < 0 || i >= (int)(sizeof known / sizeof known[0]))
        return NULL;
    return known[i].key;
}

const char *se_known_default(const char *key)
{
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!strcasecmp(key, known[i].key))
            return known[i].dflt;
    return NULL;
}

/*
 * Where a setting belongs. Only the exceptions are listed: anything not
 * here is SE_BOTH, so a new .cfg key shows up in both sections rather
 * than vanishing.
 */
static const struct { const char *key; int env; } env_of[] = {
    /* the ST's own video: APJ-OS draws through fVDI on the ET4000 */
    { "monitor",        SE_GEM },
    { "shifter",        SE_GEM },
    /* slow the machine down to ST speed - for ST software, not a desktop */
    { "cpu_compatible", SE_GEM },
    { "cpu_speed",      SE_GEM },
    { "engine",         SE_GEM },
    /* vga is NOT here: a GEM build drives the ET4000 through NVDI.
     * native_hdmi is NOT here: it is the ST-screen mirror on HDMI
     * (config_file.c: "the native_hdmi ST-screen mirror"), which a GEM
     * machine on an HDMI monitor needs. (fps is retired: HDMI follows
     * the Atari's VBL.) */
    /* the ST Box - a sandboxed ST in a GEM window under APJ-OS */
    { "stbox_tos",      SE_APJ },
    { "stbox_machine",  SE_APJ },
    { "stbox_floppy",   SE_APJ },
    { "stbox_hostfs",   SE_APJ },
    { "stbox_cpu_speed", SE_APJ },
    { "stbox_ide0",     SE_APJ },
    { "stbox_ide1",     SE_APJ },
    { "stbox_acsi0",    SE_APJ },
    { "stbox_acsi1",    SE_APJ },
    { "stbox_plane",    SE_APJ },
    { "stbox_slice_cyc",SE_APJ },
    { "stbox_telemetry",SE_APJ },
};

/* Retired: parsed and read by nothing (the parser ignores them with a
 * note). Never a row, so a leftover line cannot pass for a setting.
 * Developer: real, but tuning/debug knobs - hidden unless Tab. */
static const char *retired[]   = { "vga_render", "loopcycles", "rtc", "fps",
                                   /* redundant: cpu_speed / jit_power do it */
                                   "m68k_speed", "cpu_clock_multiplier", "jit" };
static const char *developer[] = { "addr32", "stram_cache", "stram_direct",
                                   "network_debug" };

int se_retired(const char *key)
{
    for (unsigned i = 0; i < sizeof retired / sizeof retired[0]; i++)
        if (!strcasecmp(key, retired[i]))
            return 1;
    return 0;
}

int se_developer(const char *key)
{
    for (unsigned i = 0; i < sizeof developer / sizeof developer[0]; i++)
        if (!strcasecmp(key, developer[i]))
            return 1;
    return 0;
}

/* Keys that only matter while another key is on. */
static const struct { const char *key, *needs; } needs_of[] = {
    { "network_backend",  "network" },
    { "network_tap",      "network" },
    { "network_base",     "network" },
    { "network_mac",      "network" },
    { "network_irq",      "network" },
    { "network_host_ip",  "network" },
    { "network_atari_ip", "network" },
    { "network_netmask",  "network" },
    { "network_debug",    "network" },
};

int se_env(const char *key)
{
    for (unsigned i = 0; i < sizeof env_of / sizeof env_of[0]; i++)
        if (!strcasecmp(key, env_of[i].key))
            return env_of[i].env;
    return SE_BOTH;
}

const char *se_needs(const char *key)
{
    for (unsigned i = 0; i < sizeof needs_of / sizeof needs_of[0]; i++)
        if (!strcasecmp(key, needs_of[i].key))
            return needs_of[i].needs;
    return NULL;
}

/*
 * The catalogue. Placed by what reads the key: Machine = the CPU/memory/
 * ROM shape, Video = ET4000 + HDMI + shifter, Sound = YM/DMA, Input =
 * kbd/usb/mouse, Drives = the images (expanded to slots by the page),
 * Network = the tap, Tuning = the PSCTRL live tunables and developer
 * knobs. Kind decides the control: LIST has a chooser (se_count > 0),
 * SWITCH toggles, TEXT is typed, INT is typed and checked as a number.
 */
static const struct { const char *key; int tab; int kind; const char *tick; } cat[] = {
    /* Machine */
    { "engine",         SE_TAB_MACHINE, SE_K_LIST,   "metal"   },
    { "cpu",            SE_TAB_MACHINE, SE_K_LIST,   "68040"   },
    { "fpu",            SE_TAB_MACHINE, SE_K_SWITCH, "enabled" },
    { "mmu",            SE_TAB_MACHINE, SE_K_LIST,   "enabled" },
    { "machine",        SE_TAB_MACHINE, SE_K_LIST,   "ste"     },
    { "stram_size",     SE_TAB_MACHINE, SE_K_LIST,   "1M"      },
    { "falcon_stram",   SE_TAB_MACHINE, SE_K_LIST,   "14M"     },
    { "ttram",          SE_TAB_MACHINE, SE_K_LIST,   "128M"    },
    { "blitter",        SE_TAB_MACHINE, SE_K_LIST,   "enabled" },
    { "jit_power",      SE_TAB_MACHINE, SE_K_LIST,   "3"       },
    { "jit_cache",      SE_TAB_MACHINE, SE_K_LIST,   "16384"   },
    { "rom",            SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "stbox_tos",      SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "stbox_machine",  SE_TAB_MACHINE, SE_K_LIST,   "ste"     },
    { "stbox_floppy",   SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "stbox_hostfs",   SE_TAB_MACHINE, SE_K_LIST,   "rw"      },
    { "stbox_cpu_speed", SE_TAB_MACHINE, SE_K_LIST,  "16mhz"   },
    { "stbox_ide0",     SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "stbox_ide1",     SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "stbox_acsi0",    SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "stbox_acsi1",    SE_TAB_MACHINE, SE_K_TEXT,   ""        },
    { "cpu_compatible", SE_TAB_MACHINE, SE_K_SWITCH, "enabled" },
    { "cpu_speed",      SE_TAB_MACHINE, SE_K_LIST,   "8mhz"    },
    /* Video */
    { "vga",            SE_TAB_VIDEO,   SE_K_LIST,   "ET4000AX FVDI" },
    { "native_hdmi",    SE_TAB_VIDEO,   SE_K_SWITCH, "enabled" },
    { "hdmi_only",      SE_TAB_VIDEO,   SE_K_SWITCH, "enabled" },
    { "psvidel",        SE_TAB_VIDEO,   SE_K_SWITCH, "enabled" },
    { "monitor",        SE_TAB_VIDEO,   SE_K_LIST,   "auto"    },
    { "shifter",        SE_TAB_VIDEO,   SE_K_LIST,   "st"      },
    { "stbox_plane",    SE_TAB_VIDEO,   SE_K_INT,    "0"       },
    { "drm_dirtyband",  SE_TAB_VIDEO,   SE_K_SWITCH, "1"       },
    { "drm_async",      SE_TAB_VIDEO,   SE_K_SWITCH, "1"       },
    { "fvdi_scale",     SE_TAB_VIDEO,   SE_K_LIST,   "fit"     },
    { "vbl_refract_ns", SE_TAB_VIDEO,   SE_K_INT,    "5000000" },
    /* Sound */
    { "ym2149",         SE_TAB_SOUND,   SE_K_SWITCH, "enabled" },
    { "dma_sound",      SE_TAB_SOUND,   SE_K_SWITCH, "enabled" },
    { "falcon_dsp",     SE_TAB_SOUND,   SE_K_SWITCH, "enabled" },
    { "ym_gain",        SE_TAB_SOUND,   SE_K_INT,    "100"     },
    { "ym_lag_ms",      SE_TAB_SOUND,   SE_K_INT,    "100"     },
    { "lmc",            SE_TAB_SOUND,   SE_K_SWITCH, "1"       },
    /* Input */
    { "kbd",            SE_TAB_INPUT,   SE_K_SWITCH, "usb"     },
    { "usb",            SE_TAB_INPUT,   SE_K_SWITCH, "gamepad" },
    { "mouse_thresh",   SE_TAB_INPUT,   SE_K_INT,    "0"       },
    { "mouse_scale",    SE_TAB_INPUT,   SE_K_INT,    "1"       },
    { "pad_map",        SE_TAB_INPUT,   SE_K_TEXT,   ""        },   /* STL's Pad mappings */
    /* Drives - the page expands hdd/acsi/hostfs into slots (step 3) */
    { "ide",            SE_TAB_DRIVES,  SE_K_SWITCH, "enabled" },
    { "hdd",            SE_TAB_DRIVES,  SE_K_TEXT,   ""        },
    { "acsi",           SE_TAB_DRIVES,  SE_K_SWITCH, "enabled" },   /* the switch; images are the other acsi lines */
    { "fdd",            SE_TAB_DRIVES,  SE_K_TEXT,   ""        },
    { "hostfs",         SE_TAB_DRIVES,  SE_K_TEXT,   ""        },
    /* Network */
    { "network",        SE_TAB_NETWORK, SE_K_SWITCH, "enabled" },
    { "network_backend",SE_TAB_NETWORK, SE_K_TEXT,   "tap"     },
    { "network_tap",    SE_TAB_NETWORK, SE_K_TEXT,   "tap0"    },
    { "network_base",   SE_TAB_NETWORK, SE_K_TEXT,   "0x00F10000" },
    { "network_mac",    SE_TAB_NETWORK, SE_K_TEXT,   ""        },
    { "network_irq",    SE_TAB_NETWORK, SE_K_INT,    "4"       },
    { "network_host_ip",SE_TAB_NETWORK, SE_K_TEXT,   "192.168.50.1" },
    { "network_atari_ip",SE_TAB_NETWORK,SE_K_TEXT,   "192.168.50.2" },
    { "network_netmask",SE_TAB_NETWORK, SE_K_TEXT,   "255.255.255.0" },
    { "network_debug",  SE_TAB_NETWORK, SE_K_SWITCH, "enabled" },
    /* Tuning - live tunables and developer knobs */
    { "stram_cache",    SE_TAB_TUNING,  SE_K_SWITCH, "enabled" },
    { "stram_direct",   SE_TAB_TUNING,  SE_K_SWITCH, "enabled" },
    { "addr32",         SE_TAB_TUNING,  SE_K_SWITCH, "enabled" },
    { "comp_constjump", SE_TAB_TUNING,  SE_K_SWITCH, "1"       },
    { "compnf",         SE_TAB_TUNING,  SE_K_SWITCH, "1"       },
    { "compfpu",        SE_TAB_TUNING,  SE_K_SWITCH, "1"       },
    { "blit_timed_ns",  SE_TAB_TUNING,  SE_K_INT,    "0"       },
    { "stbox_slice_cyc",SE_TAB_TUNING,  SE_K_INT,    "64"      },
    { "stbox_telemetry",SE_TAB_TUNING,  SE_K_SWITCH, "1"       },
    { "ipl_confirm_ns", SE_TAB_TUNING,  SE_K_INT,    "2000"    },
    { "hbl",            SE_TAB_TUNING,  SE_K_SWITCH, "1"       },
    { "blit_trace",     SE_TAB_TUNING,  SE_K_INT,    "0"       },
    /* the HDMI audio buffer (SDL device frames): a tuning knob, not a
     * sound choice - the default suits everything but very heavy JIT load */
    { "audio_frames",   SE_TAB_TUNING,  SE_K_LIST,   "2048"    },
    { "debug",          SE_TAB_TUNING,  SE_K_TEXT,   ""        },
};
#define NCAT ((int)(sizeof cat / sizeof cat[0]))
static const char *tab_names[SE_TAB_N] = { "Machine", "Video", "Sound", "Input",
                                           "Drives", "Network", "Tuning" };

const char *se_tab_name(int tab)
{
    return (tab >= 0 && tab < SE_TAB_N) ? tab_names[tab] : "";
}

int se_tab_count(int tab)
{
    int n = 0;
    for (int i = 0; i < NCAT; i++)
        if (cat[i].tab == tab)
            n++;
    return n;
}

const char *se_tab_key(int tab, int i)
{
    for (int k = 0; k < NCAT; k++)
        if (cat[k].tab == tab && i-- == 0)
            return cat[k].key;
    return NULL;
}

int se_kind(const char *key)
{
    for (int k = 0; k < NCAT; k++)
        if (!strcasecmp(key, cat[k].key))
            return cat[k].kind;
    return SE_K_TEXT;
}

const char *se_tick_value(const char *key)
{
    for (int k = 0; k < NCAT; k++)
        if (!strcasecmp(key, cat[k].key))
            return cat[k].tick;
    return "";
}

/*
 * What the cpu line allows. config_file.c drops fpu/ttram/addr32 below a
 * 68020 ("CPU is 24-bit only"), the MMU cores exist for 68030+ only, and
 * cpu_compatible is the prefetch-accurate 68000 core. A key outside its
 * rule is greyed on the page, skipped by the cursor and never ticked.
 */
static const struct { const char *key; const char *cpus; const char *why; } rule[] = {
    { "fpu",            " 68020 68030 68040 68060 ", "needs 68020+" },
    { "ttram",          " 68020 68030 68040 68060 ", "needs 68020+" },
    { "addr32",         " 68020 68030 68040 68060 ", "needs 68020+" },
    { "mmu",            " 68030 68040 68060 ",       "needs 68030+" },
    { "cpu_compatible", " 68000 ",                   "68000 only"   },
};

const char *se_cpu_rule(const char *key, const char *cpu)
{
    char pad[16];
    if (!cpu || !*cpu)
        cpu = "68000";                        /* config_file.c: cpu_type 0 */
    snprintf(pad, sizeof pad, " %.12s ", cpu);
    for (unsigned i = 0; i < sizeof rule / sizeof rule[0]; i++)
        if (!strcasecmp(key, rule[i].key))
            return strstr(rule[i].cpus, pad) ? NULL : rule[i].why;
    return NULL;
}

/*
 * What the machine line implies. A Falcon has no ACSI port - its hard
 * disk port is SCSI, and TOS 4.0x has no ACSI code at all - and it is a
 * 68030 machine, so the 68000-only prefetch core means nothing to it.
 * It does have a blitter, Videl and the DSP, and Falcon TOS drives all
 * three from its first instructions, so choosing `falcon` switches them
 * on. A TT (TOS 3.06) has ACSI and DMA sound, no Videl or DSP.
 * Unlisted keys are allowed on every machine.
 */
static const struct { const char *key; const char *machines; const char *why; } mrule[] = {
    { "acsi",           " st ste megast tt ", "no ACSI on a Falcon" },
    { "cpu_compatible", " st ste megast ", "not on a 68030 machine" },
    { "falcon_stram",   " falcon ct60 ",   "Falcon only" },
    /* the emulator turns DMA sound on for these only (emulator.c
     * want_dmasnd); a dma_sound line elsewhere does nothing */
    { "dma_sound",      " ste falcon ct60 tt ", "STE/Falcon/TT only" },
    /* the LMC1992 shadow only sees Microwire writes through the DMA
     * sound bank (dmasnd_capture.c), so it follows dma_sound */
    { "lmc",            " ste falcon ct60 tt ", "STE/Falcon/TT only (needs DMA sound)" },
    /* a TT's screen is the TT Shifter's, drawn by the same renderer
     * (tt_hw.c); it has no Videl and no DSP */
    { "psvidel",        " st ste megast falcon ct60 ", "not on a TT" },
    { "falcon_dsp",     " st ste megast falcon ct60 ", "not on a TT" },
    /* emulator_config_shifter_ste(): the STE video personality exists
     * on machine ste only - on a Falcon the video is PSVIDEL's */
    { "shifter",        " ste ",           "STE only" },
};

static const char *machine_word(const char *machine)
{
    int i = (machine && *machine) ? se_index("machine", machine) : 0;
    const char *c = se_choice("machine", i < 0 ? 0 : i);
    return c ? c : "st";               /* config_file.c: absent = st */
}

const char *se_machine_rule(const char *key, const char *machine)
{
    char pad[16];
    snprintf(pad, sizeof pad, " %.12s ", machine_word(machine));
    for (unsigned i = 0; i < sizeof mrule / sizeof mrule[0]; i++)
        if (!strcasecmp(key, mrule[i].key))
            return strstr(mrule[i].machines, pad) ? NULL : mrule[i].why;
    return NULL;
}

/* STE and Mega ST shipped with the blitter too (config_file.c's
 * blitter_machine_default agrees): choosing either switches an explicit
 * `blitter disabled` back on. A `real` blitter line counts as on and is
 * left alone. */
static const struct { const char *machine, *key, *value; } mwants[] = {
    /* DMA sound is the STE/Falcon default: a `dma_sound disabled` left
     * from another machine is switched back on */
    { "ste",    "dma_sound",  "enabled" },
    { "falcon", "dma_sound",  "enabled" },
    { "tt",     "dma_sound",  "enabled" },
    /* and the LMC1992 volume/tone shadow with it: an `lmc 0` left by the
     * ST rule (no DMA sound, no LMC) is switched back on */
    { "ste",    "lmc",        "1" },
    { "falcon", "lmc",        "1" },
    { "tt",     "lmc",        "1" },
    { "ste",    "blitter",    "enabled" },
    { "megast", "blitter",    "enabled" },
    { "falcon", "blitter",    "enabled" },
    { "falcon", "psvidel",    "enabled" },
    { "falcon", "falcon_dsp", "enabled" },
    /* a CT60 is a Falcon with a 68060 card */
    { "ct60",   "dma_sound",  "enabled" },
    { "ct60",   "lmc",        "1" },
    { "ct60",   "blitter",    "enabled" },
    { "ct60",   "psvidel",    "enabled" },
    { "ct60",   "falcon_dsp", "enabled" },
};

int se_machine_wants(const char *machine, int i, const char **key, const char **value)
{
    const char *m = machine_word(machine);
    for (unsigned k = 0; k < sizeof mwants / sizeof mwants[0]; k++)
        if (!strcasecmp(m, mwants[k].machine) && i-- == 0) {
            *key = mwants[k].key;
            *value = mwants[k].value;
            return 1;
        }
    return 0;
}

/* The cpu a machine requires, exactly (NULL: any). Falcon TOS 4.0x runs
 * PMOVE on the 68030's MMU from reset - a 68040/060 halts there. */
const char *se_machine_min_cpu(const char *machine)
{
    /* TT TOS 3.06 too: PMOVE to the TC and TTRs in its first instructions */
    const char *m = machine_word(machine);
    if (!strcasecmp(m, "ct60"))
        return "68060";                 /* the CT60's processor */
    return (!strcasecmp(m, "falcon") || !strcasecmp(m, "tt")) ? "68030" : NULL;
}

/*
 * Switches the emulator has ON when the line is absent, and the word
 * that turns them off. config_file.c starts from all-zero except jit;
 * the PSCTRL tunables (psctrl_tunables.c) default lmc and drm_dirtyband
 * to 1, compfpu to -1 (on), comp_constjump / compnf to -1 = off.
 */
static const struct { const char *key; const char *off; int on; } absent_on[] = {
    { "lmc",            "0",        1 },
    { "hbl",            "0",        1 },
    { "drm_dirtyband",  "0",        1 },
    { "comp_constjump", "0",        0 },   /* off unless given (jit_glue) */
    { "compnf",         "0",        0 },
    { "compfpu",        "0",        1 },
    /* on with no line where it applies at all (machine ste / falcon -
     * se_machine_rule greys it elsewhere); `dma_sound disabled` turns
     * it off there (emulator.c want_dmasnd) */
    { "dma_sound",      "disabled", 1 },
    /* not absent-on (blitter is not either: no line = follows the
     * machine, the "" choice). Written out on untick so the image lines
     * below stay in the file, ignored, until the switch comes back -
     * and so the file says "ide disabled" rather than nothing */
    { "acsi",           "disabled", 0 },
    { "ide",            "disabled", 0 },
};

int se_absent_on(const char *key)
{
    for (unsigned i = 0; i < sizeof absent_on / sizeof absent_on[0]; i++)
        if (!strcasecmp(key, absent_on[i].key))
            return absent_on[i].on;
    return 0;
}

const char *se_off_value(const char *key)
{
    for (unsigned i = 0; i < sizeof absent_on / sizeof absent_on[0]; i++)
        if (!strcasecmp(key, absent_on[i].key))
            return absent_on[i].off;
    /* A developer knob is only a row while its line is in the build, so
     * unticking it must not drop the line: the row would vanish and the
     * page could never turn it back on (field case: stram_cache and
     * stram_direct gone from the Tuning tab after one untick). Write it
     * off instead - every developer switch parses "disabled" as false. */
    if (se_developer(key) && se_kind(key) == SE_K_SWITCH)
        return "disabled";
    return NULL;
}

/*
 * Ranges of the typed numbers, as PSCTRL's own table (psctrl_settings.cpp)
 * and config_file.c clamp them. The default is the catalogue tick value.
 */
static const struct { const char *key; long lo, hi; } irange[] = {
    { "vbl_refract_ns",   0, 20000000 },
    { "ym_gain",          0, 400 },        /* hundredths: 100 = unity */
    { "ym_lag_ms",        5, 200 },
    { "mouse_thresh",     0, 15 },
    { "mouse_scale",      1, 16 },
    { "stbox_plane",      0, 128 },
    { "stbox_slice_cyc",  8, 4096 },
    { "blit_timed_ns",    0, 2000 },
    { "ipl_confirm_ns",   0, 1000000 },
    { "blit_trace",       0, 1000000 },
    { "network_irq",      1, 7 },
};

int se_int_range(const char *key, long *lo, long *hi)
{
    for (unsigned i = 0; i < sizeof irange / sizeof irange[0]; i++)
        if (!strcasecmp(key, irange[i].key)) {
            if (lo) *lo = irange[i].lo;
            if (hi) *hi = irange[i].hi;
            return 1;
        }
    return 0;
}

/*
 * Which build a key belongs to. A build whose name starts with "apj" is
 * an APJ-OS build (apj-os, apj-os-test ...); anything else is a GEM
 * machine. stbox_* only mean something under APJ-OS; the ST-speed and
 * ST-video keys only mean something to a GEM machine.
 */
const char *se_env_rule(const char *key, const char *section)
{
    int apj = section && !strncasecmp(section, "apj", 3);
    int env = se_env(key);
    if (env == SE_APJ && !apj) return "apj-os only";
    if (env == SE_GEM && apj)  return "gem only";
    return NULL;
}

static const struct table *find(const char *key)
{
    for (unsigned i = 0; i < sizeof tables / sizeof tables[0]; i++)
        if (!strcasecmp(key, tables[i].key))
            return &tables[i];
    return NULL;
}

int se_count(const char *key)
{
    const struct table *t = find(key);
    return t ? t->n : 0;
}

const char *se_choice(const char *key, int i)
{
    const struct table *t = find(key);
    if (!t || i < 0 || i >= t->n)
        return NULL;
    return t->list[i];
}

const char *se_label(const char *key, int i)
{
    const struct table *t = find(key);
    if (!t || i < 0 || i >= t->n)
        return NULL;
    return t->labels ? t->labels[i] : t->list[i];
}

int se_index(const char *key, const char *val)
{
    const struct table *t = find(key);
    if (!t || !val)
        return -1;
    /* a bare key line (`blitter` alone) is what the parser makes of it,
     * not the "" = not-set choice */
    if (!*val)
        for (unsigned a = 0; a < sizeof aliases / sizeof aliases[0]; a++)
            if (!strcasecmp(key, aliases[a].key) && !*aliases[a].word)
                for (int i = 0; i < t->n; i++)
                    if (!strcasecmp(aliases[a].choice, t->list[i]))
                        return i;
    for (int i = 0; i < t->n; i++)
        if (!strcasecmp(val, t->list[i]))
            return i;
    /* a spelling the parser accepts for one of the choices */
    for (unsigned a = 0; a < sizeof aliases / sizeof aliases[0]; a++)
        if (!strcasecmp(key, aliases[a].key) &&
            !strcasecmp(val, aliases[a].word))
            for (int i = 0; i < t->n; i++)
                if (!strcasecmp(aliases[a].choice, t->list[i]))
                    return i;
    return -1;
}

/* the choice spelled exactly so - no aliases ("" is the not-set choice) */
int se_index_exact(const char *key, const char *val)
{
    const struct table *t = find(key);
    if (!t || !val)
        return -1;
    for (int i = 0; i < t->n; i++)
        if (!strcasecmp(val, t->list[i]))
            return i;
    return -1;
}

/* The line a switch gets written with when a build has none: what the
 * emulator does with no line, spelled so the parser reads it back the
 * same. NULL: not a switch. */
const char *se_default_word(const char *key, const char *machine)
{
    if (se_kind(key) != SE_K_SWITCH || se_retired(key))
        return NULL;
    int on = se_absent_on(key);
    if (!strcasecmp(key, "dma_sound")) {        /* on for STE / Falcon */
        const char *m = machine_word(machine);
        on = !strcasecmp(m, "ste") || !strcasecmp(m, "falcon") || !strcasecmp(m, "ct60") || !strcasecmp(m, "tt");
    }
    const char *t = se_tick_value(key);
    if (on)
        return t;
    if (!strcmp(t, "1"))
        return "0";
    if (!strcasecmp(key, "usb"))                /* CONFITEM_USB: "gamepad off" */
        return "gamepad off";
    return "disabled";                          /* kbd: not "usb ..." = off */
}

/* ---- notes and help: what a setting is for --------------------------- */

/* the one-line note beside a row (the value column's right): it must fit
 * the 17 characters there */
static const struct { const char *key, *note; } notes[] = {
    { "hbl", "games on, APJ off" },
};

const char *se_note(const char *key)
{
    for (unsigned i = 0; key && i < sizeof notes / sizeof notes[0]; i++)
        if (!strcasecmp(key, notes[i].key))
            return notes[i].note;
    return NULL;
}

/* The Help page: a paragraph per key, wrapped by the page. Taken from
 * doc/PSCTRL-CFG.md and the code that reads each key. */
static const struct { const char *key, *help; } helps[] = {
    /* Machine */
    { "engine", "Who runs the build. emulator: this emulator, with the JIT or the 68000 core. metal: stboxmetal, a plain 8 MHz ST emulated in the Pi that drives the board's real Shifter, YM and keyboard at the real beam's timing - for games and demos. A metal build takes the machine, its RAM and chips from the board." },
    { "cpu", "The CPU the guest sees. 68000/68010 are 24-bit: no TT-RAM, no JIT. 68030 is the Falcon/TT CPU; 68040 is the fastest with the JIT. No line: a 68000." },
    { "fpu", "A floating-point unit, for CPUs that can have one (68020 and up)." },
    { "mmu", "Full MMU emulation for the CPU in use (68030/040/060), for guests that program their own page tables: Basilisk II, MagiCMac, MiNT memory protection. enabled forces the JIT off (about half interpreter speed). jit keeps the JIT on, for guests that set their tables once (Rayman on ct60, Bad Mood on falcon); no access faults yet. Leave it off for APJ-OS." },
    { "machine", "What the guest is told it is (the _MCH cookie) and which hardware is modelled around it: st, ste (STE video, DMA sound, blitter), megast (blitter), falcon (Falcon030 on the STE personality; pins the CPU to 68030), ct60 (Falcon with a CT60; pins 68060), tt (TT030; pins 68030)." },
    { "stram_size", "The ST-RAM the guest sees. Set: the board's real RAM is probed and the largest real ST layout that fits is used - the real Shifter's display needs this. Not set: a flat 4 MB backed by the Pi (APJ-OS)." },
    { "falcon_stram", "machine falcon only: a 14 MB Falcon, the extra ST-RAM in Pi memory. The screen must then be PSVIDEL or fVDI on HDMI - the real Shifter and real disk DMA only reach the first 4 MB." },
    { "ttram", "TT-RAM (fast RAM) at $01000000, in the Pi's memory, up to the size chosen. Needs a 68020 or later. MiNT and the JIT both want it; PSVIDEL's video RAM needs it (or addr32)." },
    { "blitter", "The ST BLiTTER. On: emulated in the Pi (works with or without a real one). real: the board's own chip. Off: hidden, TOS draws in software. Not set: follows the machine (on for STE, Mega ST and Falcon)." },
    { "jit_power", "The JIT: 0 is the interpreter, 1-8 the JIT with a growing budget of compiled code run between checks for interrupts (256 to 32768). Higher is faster in big programs; lower answers interrupts sooner. 3 is the default." },
    { "jit_cache", "The JIT's translation cache in KB. 16384 for big applications (APJ-OS). Means nothing with the JIT off." },
    { "rom", "The TOS image. 256K and larger load at $E00000 (TOS 2/3/4, EmuTOS), 192K at $FC0000 (TOS 1.x). A bare name is looked for in the ROM folder." },
    { "stbox_tos", "APJ-OS's ST Box (a sandboxed 68000 ST in a GEM window): the TOS it boots - TOS 1.04/2.06 or a 192/256K EmuTOS. The ARAnyM EmuTOS of the main machine will not boot the box." },
    { "stbox_machine", "ST Box: st or ste, the box's default machine. An STE box wants an STE-aware TOS." },
    { "stbox_floppy", "ST Box: the disk in its drive A: when it starts. pshostfs.st (AUTO\\PSHOSTFS.PRG) gives the box the hostfs drives (stbox_hostfs)." },
    { "stbox_hostfs", "ST Box: the machine's hostfs drives inside the box. ro: all read-only; rw: as each hostfs line says; off: none. Needs PSHOSTFS.PRG in the AUTO folder of the disk the box boots." },
    { "stbox_cpu_speed", "ST Box: the box's 68000 clock. 16mhz runs the CPU twice as fast while video, timers and sound keep the ST's 8 MHz bus time." },
    { "stbox_ide0", "ST Box: its IDE master disk image. With a driver on the disk (HDDriver, AHDI) TOS 2.06 boots a full desktop in the box. A disk the main machine has attached is refused." },
    { "stbox_ide1", "ST Box: its IDE slave disk image." },
    { "stbox_acsi0", "ST Box: its ACSI ID 0 disk image." },
    { "stbox_acsi1", "ST Box: its ACSI ID 1 disk image." },
    { "cpu_compatible", "The prefetch-accurate 68000 core, whose bus-error frames carry the exact address - for software that works through bus-error traps (Spectre GCR). 68000 with the JIT off only; ticking it sets jit_power 0 and cpu_speed 8mhz." },
    { "cpu_speed", "Run the interpreter at a real 68000 clock, for games and demos timed to the CPU: 8mhz (a real ST, paced to the board's own clock) or 16mhz. JIT off only. Not set: as fast as the Pi goes." },
    /* Video */
    { "vga", "An ET4000AX graphics card on HDMI, and the Atari driver it is built for. FVDI is APJ-OS's. Not set: no card, the ST screen is the display." },
    { "native_hdmi", "Mirror the ST screen to HDMI, beam-exact: the whole frame with borders and overscan, raster splits to the pixel, at the ST's 50/60 Hz. Off: HDMI shows the logo and the real monitor is the display." },
    { "hdmi_only", "The HDMI mirror is the only display: screen writes stay off the bus, so a game that flips screens no longer stalls the CPU. The ST's own video output is then not kept up to date. Needs native_hdmi." },
    { "psvidel", "The Falcon's Videl and the SuperVidel on HDMI: Falcon and SV video modes, 112 MB of video RAM, the SuperBlitter. Armed by PSVIDEL.PRG in AUTO. Needs ttram or addr32." },
    { "monitor", "What TOS is told is plugged in. mono lets software that needs 640x400 run on a colour setup (Spectre GCR) - watch it on HDMI. auto: the real monitor's wire." },
    { "shifter", "Whether the HDMI mirror honours the STE's video registers (fine scroll, line offset). Follows the machine: st for an ST or Mega ST, ste for an STE." },
    { "stbox_plane", "ST Box: force a DRM overlay plane for the box's picture. 0 is automatic." },
    { "drm_dirtyband", "fVDI / graphics card on HDMI: copy only the band of the screen that changed each frame, not the whole screen. Leave on; off is for testing." },
    { "drm_async", "fVDI / graphics card on HDMI: flip pages without waiting for the display's vertical blank. Less delay, may tear." },
    { "fvdi_scale", "How an fVDI screen fills HDMI. fit: as large as keeps the aspect ratio, smoothed when not a whole multiple. integer: whole multiples, a black border. stretch: fill the display. fit_sharp: fit, never smoothed." },
    { "vbl_refract_ns", "The shortest gap, in ns, between two VBL (level 4) interrupts. A second VBL sooner than this is held back, so a glitch on the line is not a frame. Default 5 ms." },
    /* Sound */
    { "ym2149", "The YM sound chip on HDMI too: the real chip still plays, and its register writes are copied to a YM emulated for HDMI. Any machine." },
    { "dma_sound", "The STE's DMA sound on HDMI. STE, Falcon and CT60 machines only, where it is on unless switched off here." },
    { "falcon_dsp", "The Falcon's DSP56001, its sound matrix, 16-bit sound DMA and codec, sound on HDMI. Armed by PSVIDEL.PRG." },
    { "ym_gain", "The YM's volume on HDMI, in hundredths (100 = as the chip)." },
    { "ym_lag_ms", "How far behind the CPU, in ms, the HDMI YM plays: room for the writes to arrive in time. Lower is tighter to the picture; too low crackles." },
    { "lmc", "The STE's LMC1992 volume and tone chip, applied to DMA sound on HDMI. STE, Falcon and CT60 only." },
    /* Input */
    { "kbd", "A USB or Bluetooth keyboard and mouse on the Pi, fed to the ST as its own; the real keyboard and mouse keep working. Off: only the real ones." },
    { "usb", "USB or Bluetooth game controllers as the ST's joysticks and STE joypads: pad 0 is joystick 1 and pad A, pad 1 joystick 0 and pad B." },
    { "mouse_thresh", "The mouse threshold the IKBD reports with: movement smaller than this is held until it adds up. 0 is off." },
    { "mouse_scale", "Multiplies the Pi mouse's movement before it reaches the ST. 1 is as the mouse reports." },
    { "pad_map", "What the pad's buttons and sticks do in this build: one of STL's Pad mappings (M on the desktop). Not set: Normal." },
    /* Drives */
    { "ide", "The emulated IDE interface for the hdd images, at $F00000. Off: $F00000 is the real bus, so a real IDE interface on the ST works instead." },
    { "hdd", "An IDE hard disk image, up to 8 (slot 0 should boot). Needs ide." },
    { "acsi", "Emulated ACSI disks on the ST's DMA port, for AHDI/ICD/PP drivers and Spectre's Mac partitions, beside any real ACSI devices. .img: an Atari disk; .hfs: a Mac volume." },
    { "fdd", "Floppy images in the emulated drives A: and B: (.st and raw read-write, .msa read-only). No images: the ST's real drives." },
    { "hostfs", "A folder on the Pi as a GEMDOS drive letter (read-only with ro). Under MiNT through hostfs.xfs; under TOS or EmuTOS it needs PSHOSTFS.PRG in the boot drive's AUTO folder." },
    /* Network */
    { "network", "Networking for FreeMiNT through the ARAnyM ethernet NatFeat (nfeth.xif). The Pi side is set up after boot by netstart.sh." },
    { "network_backend", "The network backend: tap." },
    { "network_tap", "The Pi's TAP device: tap0." },
    { "network_base", "Where the interface's registers appear to the guest: 0x00F10000." },
    { "network_mac", "The guest's MAC address, if the built-in one must change." },
    { "network_irq", "The interface's interrupt level, 1-7: 4." },
    { "network_host_ip", "The Pi's address on the link to the Atari. Leave as installed." },
    { "network_atari_ip", "The Atari's address on the link. Leave as installed." },
    { "network_netmask", "The link's netmask." },
    { "network_debug", "Log the network packets on the console." },
    /* Tuning */
    { "stram_cache", "Keep a copy of ST-RAM in the Pi and read from it, writing to the board only what the real hardware must see (low memory, the screen). Much faster." },
    { "stram_direct", "Let the JIT read and write the ST-RAM copy directly. Faster again; breaks some software." },
    { "addr32", "A 32-bit address bus without TT-RAM. Rarely needed on its own." },
    { "comp_constjump", "JIT: follow jumps to fixed addresses into the same compiled block. Longer blocks; usually a little faster." },
    { "compnf", "JIT: skip working out condition flags that are overwritten before anything reads them. Faster." },
    { "compfpu", "JIT: compile FPU instructions too. Off: they run in the interpreter." },
    { "blit_timed_ns", "How long, in ns, each emulated blitter bus access takes. 0: blits finish at once. For software that times the blitter." },
    { "stbox_slice_cyc", "ST Box: the box's 68000 cycles per time slice on the Pi's interrupt core. Smaller is smoother next to the main machine, larger runs the box with less overhead." },
    { "stbox_telemetry", "ST Box: print the box's timing statistics on the console." },
    { "ipl_confirm_ns", "How long, in ns, a new interrupt level must hold before it counts. Filters glitches on the line; 0 takes every change at once." },
    { "hbl", "HBL: the video chip's interrupt at the end of every scanline (level 2). Leave it on for TOS, games and demos - raster effects and code that waits for a line need it. Switch it off for APJ-OS (an ARAnyM EmuTOS: nothing there uses it): with it on, each line's HBL wakes MiNT from idle, and the taskbar reads 30-100% CPU on an idle desktop." },
    { "blit_trace", "Trace this many blits on the console, then stop. 0: none." },
    { "audio_frames", "The HDMI sound buffer, in sample frames. Bigger: fewer drop-outs, more delay. 2048 is the default." },
    { "debug", "Console tracing, a list: verbose ipl irq mfp mfphub dmasnd acsi ide gemdos stram net ikbd hostfs. none: off." },
};

const char *se_help(const char *key)
{
    for (unsigned i = 0; key && i < sizeof helps / sizeof helps[0]; i++)
        if (!strcasecmp(key, helps[i].key))
            return helps[i].help;
    return NULL;
}
