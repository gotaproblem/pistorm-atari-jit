// SPDX-License-Identifier: MIT

#ifndef _CONFIG_FILE_H
#define _CONFIG_FILE_H

//#include "m68k.h"

#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>

//#pragma once

#define SIZE_KILO 1024
#define SIZE_MEGA (1024 * 1024)
#define SIZE_GIGA (1024 * 1024 * 1024)

#define M68K_CPU_TYPES 7
#define HOSTFS_MAX_DRIVES 32
#define HOSTFS_PATH_MAX 256


/* CPU types for use in m68k_set_cpu_type() */
enum
{
	M68K_CPU_TYPE_INVALID,
	M68K_CPU_TYPE_68000,
	M68K_CPU_TYPE_68010,
	M68K_CPU_TYPE_68020,
	M68K_CPU_TYPE_68030,
	M68K_CPU_TYPE_68040,
  M68K_CPU_TYPE_68060
};

typedef enum {
  NO_GRAPHICS_CARD,
  ET4000AX,
  ATI,
  MATROX,
  GRAPHICS_CARD_TYPES
} graphics_card;



typedef enum {
  NO_GRAPHICS_DRIVER,
  NOVA,
  XVDI,
  NVDI,
  FVDI,
  GRAPHICS_DRIVERS
} graphics_driver;

typedef struct ROM
{
  int rom_size;
  char rom_path [256];
  uint8_t *rom_ptr;
  uint32_t rom_address;
} ROM_s;

typedef struct HDD
{
  int drive;
  char img_path [256];
} HDD_s;

typedef struct FDD
{
  bool enabled;
  char img_path  [256];   /* drive A: (`fdd image`, `fdd A:image`)        */
  char img_path_b[256];   /* drive B: (`fdd B:image`) - empty = no image  */
} FDD_s;

typedef struct HOSTFS
{
  bool enabled;
  char drive;
  char path[HOSTFS_PATH_MAX];
  bool readonly;
} HOSTFS_s;

typedef struct VGA
{
  graphics_card card;
  graphics_driver driver;
} VGA_s;

struct emulator_config {
  uint8_t cpu_type;
  bool jit;
  bool cpu_compatible;   /* prefetch-accurate 68000 core (interpreter only) */
  bool mmu;              /* full MMU emulation, model follows cpu_type
                            (68030/040/060 only; interpreter only) */
  bool mmu_jit;          /* `mmu jit`: 68030/040/060 translation with the JIT
                            on (mmu_jit.cpp); excludes mmu */
  int  monitor_force;    /* MFP GPIP7 monitor detect: 0 real, 1 mono, 2 colour */
  bool fpu;
  VGA_s graphics;
  int fps;
  bool ttram;
  uint32_t ttram_size;
  bool addr32;
  ROM_s rom;//rom[2];
  //int rom_count;
  bool ide;
  int  ide_byteorder;  /* IDE data port: 1 native (default - HDDRIVER/AHDI),
                          0 swapped (PP-prepared images, EmuTOS adapts) */
  HDD_s hdd [8];
  FDD_s fdd;
  bool dma_sound;
  bool dma_sound_set;   /* a dma_sound line: off only by `dma_sound disabled` */
  bool ym2149;
  bool kbd_usb;        /* "kbd usb": inject USB/Bluetooth input into IKBD */
  bool kbd_grab;       /* grab evdev devices away from the Pi console     */
  int  kbd_mode;       /* 0 = auto-detect real IKBD, 1 = merge, 2 = standalone */
  int  kbd_mouse_div;  /* host mouse count divisor (1 = raw)              */
  bool usb_gamepad;    /* "usb gamepad": pads on the Pi = ST joysticks    */
  char pad_key[24][40];/* "pad_key <button> <key>" lines, as written      */
  int  n_pad_key;
  char pad_map[24];    /* "pad_map <name>": STL's Pad mappings, [psctrl] */
  bool blitter;
  bool blitter_set;    /* cfg had an explicit blitter line (override) */
  bool machine_set;    /* cfg 'machine ...' present */
  uint32_t machine_mch;/* forced _MCH value */
  int machine_kind;    /* 0=st 1=ste 2=megast 3=falcon (_MCH only, STE hardware) */
  bool ct60;           /* machine ct60: machine_kind 3 with a 68060      */
  bool shifter_set;    /* cfg set shifter explicitly */
  bool lmc_set;       /* an `lmc` line was read (the key itself is a PSCTRL tunable) */
  bool shifter_ste;   /* shifter ste: mirror honours STE video regs ($FF820D/0F/8265); default ST ignores them like the real chip */
  bool blitter_real;   /* blitter=true: false = emulated (default), true = real chip */
  bool stram_cache;
  bool fastboot;      /* skip TOS's cold-boot RAM test + 80 s hard-disk wait */
  bool stram_direct;
  uint32_t stram_size;   /* PHYSICAL ST-RAM bytes (0 = flat 4MB model) */
  uint32_t falcon_stram; /* Falcon ST-RAM bytes, 14MB = Pi-backed above 4MB (0 = 4MB) */
  bool native_hdmi;
  bool native_hdmi_snapshot; /* native_hdmi snapshot: the old once-a-VBL copy
                              * instead of the beam-exact mirror (shifter_mirror.c) */
  bool hdmi_only;     /* nobody watches the ST's own video output */
  int  cpu_speed_khz;     /* cpu_speed: governed 68000 speed in kHz, 0 = unthrottled.
                            Interpreter only (jit_power 0) */
  bool jit_cache_set;
  int jit_cache;
  bool network_enabled;
  char network_backend[16];
  char network_tap[64];
  uint32_t network_base;
  char network_mac[32];
  uint8_t network_irq_level;
  char network_host_ip[32];
  char network_atari_ip[32];
  char network_netmask[32];
  bool network_debug;
  HOSTFS_s hostfs[HOSTFS_MAX_DRIVES];
  char stbox_tos[256];   /* TOS ROM for the sandboxed ST (STBOX)        */
  bool stbox_ste;        /* default sandbox machine: false ST, true STE */
  int  stbox_plane;      /* force a DRM overlay plane id (0 = auto)     */
  char stbox_floppy[256];/* drive A: image the box starts with, "" none */
  int  stbox_hostfs;     /* the hostfs drives in the box: 0 off, 1 ro, 2 rw */
  int  stbox_16mhz;      /* the box's 68000 at 16 MHz (stbox_cpu_speed) */
  char stbox_ide[2][256];  /* the box's own IDE master/slave images ""   */
  char stbox_acsi[2][256]; /* the box's own ACSI ID 0/1 images ""        */
  bool psvidel;          /* Falcon Videl + SuperVidel on HDMI (PSVIDEL) */
  bool falcon_dsp;       /* Falcon DSP56001 + sound matrix (FALCON-DSP) */
};


unsigned int get_m68k_cpu_type(char *name);

#ifdef __cplusplus
extern "C" {
#endif

struct emulator_config *load_config_file(char *filename);

/* psctrl.cfg holds one section per machine ([gem], [apj-os], ...) plus
 * the setup page's own [psctrl] block. This loads ONE of them: lines in
 * any other section are skipped, and so are the section headers.
 * `section` NULL behaves exactly as load_config_file() always has, for a
 * flat .cfg with no headers. */
struct emulator_config *load_config_file_section(char *filename,
                                                 const char *section);
void free_config_file(struct emulator_config *cfg);

void emulator_config_set_current(const struct emulator_config *cfg);
const struct emulator_config *emulator_config_current(void);
bool emulator_config_machine_set(uint32_t *mch);
int emulator_config_machine_kind(void); /* -1 unset, 0 st, 1 ste, 2 megast, 3 falcon */
int emulator_config_ct60(void);         /* 1: machine ct60 (a Falcon with a 68060) */
bool emulator_config_fpu(void);
int  emulator_config_monitor_force(void); /* GPIP7: 0 real, 1 mono, 2 colour */
bool emulator_config_shifter_ste(void);
bool emulator_config_blitter_enabled(void);
int  emulator_config_blitter_mode(void);  /* 0=off 1=real 2=emulated */
bool emulator_config_stram_cache_enabled(void);
bool emulator_config_stram_direct_enabled(void);
bool emulator_config_native_hdmi_enabled(void);
bool emulator_config_native_hdmi_exact(void);
bool emulator_config_hdmi_only(void);
bool emulator_config_psvidel_enabled(void);
bool emulator_config_falcon_dsp_enabled(void);
bool emulator_config_display_enabled(void);
bool emulator_config_et4k_enabled(void);
bool emulator_config_fvdi_enabled(void);
int emulator_config_graphics_driver(void);
int emulator_config_fps(void);
const char *emulator_config_stbox_tos(void);   /* "" if unset */
int emulator_config_stbox_plane(void);         /* 0 if unset  */
uint32_t emulator_config_stram_size(void);     /* bytes; 0 = flat 4MB */
uint32_t emulator_config_falcon_stram(void);   /* bytes; 0 = 4MB       */
/* The file the running config was loaded from - PS_SAVE edits that one */
const char *emulator_config_path(void);
/* The section of that file the running config was loaded from, or "" if
 * the file had no [sections]. The saver edits only within this block. */
const char *emulator_config_section(void);
/* The configured rom_path directory (for the TOS-image picker), or "". */
const char *emulator_config_rom_path(void);
int emulator_config_stbox_ste(void);           /* 1 = STE default */
const char *emulator_config_stbox_floppy(void);/* "" if unset */
int emulator_config_stbox_hostfs(void);        /* 0 off, 1 ro, 2 rw */
int emulator_config_stbox_16mhz(void);         /* 1 = stbox_cpu_speed 16mhz */
/* the box's hard disks: kind 0 = IDE slot n, 1 = ACSI ID n; "" if none */
const char *emulator_config_stbox_disk(int kind, int n);
const char *emulator_config_disk_path(void);   /* disk_path, ~ expanded */
const char *emulator_config_fdd_path(void);    /* fdd_path, ~ expanded */
/* 1 if the main machine has this image attached (IDE or ACSI) */
int emulator_config_image_in_use(const char *path);
/* hostfs drive i (0 = A:): 1 + its host path and ro flag, or 0 if unset */
int emulator_config_hostfs_drive(int i, const char **path, int *readonly);
/* Rewrite the .cfg in place, keeping comments, ordering and every key the
 * emulator does not manage. See config_file_save.c. */
int config_file_save(const char *path, const struct emulator_config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* _CONFIG_FILE_H */
