// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pwd.h>
#include <unistd.h>
#include <strings.h>
#include <ctype.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "config_file.h"
#include "../platforms/atari/setup/setup_cfg.h"  /* sc_invoking_user() */

/* platforms/atari/psctrl/psctrl_settings.cpp */
extern int psctrl_settings_config_key(const char *key, const char *value);
#include "../platforms/atari/fdd/atari_fdd.h"
//#include "../platforms/atari/fdd/psg.h"
#include <fcntl.h>

extern void set_hard_drive_image_file_atari ( uint8_t, char* );


typedef enum {
  CONFITEM_NONE,
  CONFITEM_CPU,
  CONFITEM_CPU_COMPATIBLE,
  CONFITEM_MMU,
  CONFITEM_MONITOR,
  CONFITEM_FPU,
  CONFITEM_GRAPHICS_CARD,
  CONFITEM_FPS,
  CONFITEM_TTRAM,
  CONFITEM_ADDR32,
  CONFITEM_ROM,
  CONFITEM_IDE,
  CONFITEM_IDE_BYTEORDER,
  CONFITEM_HDD_ORDER,
  CONFITEM_ACSI_ORDER,
  CONFITEM_CPU_SPEED,
  CONFITEM_HDD,
  CONFITEM_FDD,
  CONFITEM_ACSI,
  CONFITEM_DMA_SOUND,
  CONFITEM_YM2149,
  CONFITEM_KBD,
  CONFITEM_USB,
  CONFITEM_PAD_KEY,
  CONFITEM_PAD_MAP,
  CONFITEM_BLITTER,
  CONFITEM_SHIFTER,
  CONFITEM_MACHINE,
  CONFITEM_STRAM_CACHE,
  CONFITEM_FASTBOOT,
  CONFITEM_STRAM_DIRECT,
  CONFITEM_NATIVE_HDMI,
  CONFITEM_HDMI_ONLY,
  CONFITEM_PSVIDEL,
  CONFITEM_FALCON_DSP,
  CONFITEM_JIT_CACHE,
  CONFITEM_NETWORK,
  CONFITEM_NETWORK_BACKEND,
  CONFITEM_NETWORK_TAP,
  CONFITEM_NETWORK_BASE,
  CONFITEM_NETWORK_MAC,
  CONFITEM_NETWORK_IRQ,
  CONFITEM_NETWORK_HOST_IP,
  CONFITEM_NETWORK_ATARI_IP,
  CONFITEM_NETWORK_NETMASK,
  CONFITEM_NETWORK_DEBUG,
  CONFITEM_HOSTFS,
  CONFITEM_STBOX_TOS,
  CONFITEM_STBOX_MACHINE,
  CONFITEM_STBOX_PLANE,
  CONFITEM_STBOX_FLOPPY,
  CONFITEM_STBOX_HOSTFS,
  CONFITEM_STBOX_CPU_SPEED,
  CONFITEM_STBOX_IDE0,
  CONFITEM_STBOX_IDE1,
  CONFITEM_STBOX_ACSI0,
  CONFITEM_STBOX_ACSI1,
  CONFITEM_STRAM_SIZE,
  CONFITEM_FALCON_STRAM,
} config_item;

typedef struct {
  const char *name;
  config_item item;
} config_switch_def;

static const struct emulator_config *current_config;

const char *cpu_types[M68K_CPU_TYPES] = {
  "NONE",
  "68000",
  "68010",
  "68020",
  "68030",
  "68040",
  "68060"
};

static const config_switch_def config_switches[] = {
  { "cpu", CONFITEM_CPU },
  { "cpu_compatible", CONFITEM_CPU_COMPATIBLE },
  { "mmu", CONFITEM_MMU },
  { "monitor", CONFITEM_MONITOR },
  { "fpu", CONFITEM_FPU },
  { "vga", CONFITEM_GRAPHICS_CARD },
  { "fps", CONFITEM_FPS },
  { "ttram", CONFITEM_TTRAM },
  { "addr32", CONFITEM_ADDR32 },
  { "rom", CONFITEM_ROM },
  { "ide", CONFITEM_IDE },
  { "ide_byteorder", CONFITEM_IDE_BYTEORDER },
  { "hdd_order", CONFITEM_HDD_ORDER },
  { "acsi_order", CONFITEM_ACSI_ORDER },
  { "hdd", CONFITEM_HDD },
  { "fdd", CONFITEM_FDD },
  { "acsi", CONFITEM_ACSI },
  { "dma_sound", CONFITEM_DMA_SOUND },
  { "ym2149", CONFITEM_YM2149 },
  { "kbd", CONFITEM_KBD },
  { "usb", CONFITEM_USB },
  { "pad_key", CONFITEM_PAD_KEY },
  { "pad_map", CONFITEM_PAD_MAP },
  { "blitter", CONFITEM_BLITTER },
  { "shifter", CONFITEM_SHIFTER },
  { "machine", CONFITEM_MACHINE },
  { "stram_cache", CONFITEM_STRAM_CACHE },
  { "fastboot", CONFITEM_FASTBOOT },
  { "stram_direct", CONFITEM_STRAM_DIRECT },
  { "native_hdmi", CONFITEM_NATIVE_HDMI },
  { "hdmi_only", CONFITEM_HDMI_ONLY },
  { "psvidel", CONFITEM_PSVIDEL },
  { "falcon_dsp", CONFITEM_FALCON_DSP },
  { "cpu_speed", CONFITEM_CPU_SPEED },
  { "jit_cache", CONFITEM_JIT_CACHE },
  { "network", CONFITEM_NETWORK },
  { "network_backend", CONFITEM_NETWORK_BACKEND },
  { "network_tap", CONFITEM_NETWORK_TAP },
  { "network_base", CONFITEM_NETWORK_BASE },
  { "network_mac", CONFITEM_NETWORK_MAC },
  { "network_irq", CONFITEM_NETWORK_IRQ },
  { "network_host_ip", CONFITEM_NETWORK_HOST_IP },
  { "network_atari_ip", CONFITEM_NETWORK_ATARI_IP },
  { "network_netmask", CONFITEM_NETWORK_NETMASK },
  { "network_debug", CONFITEM_NETWORK_DEBUG },
  { "hostfs", CONFITEM_HOSTFS },
  { "stbox_tos", CONFITEM_STBOX_TOS },
  { "stbox_machine", CONFITEM_STBOX_MACHINE },
  { "stbox_plane", CONFITEM_STBOX_PLANE },
  { "stbox_floppy", CONFITEM_STBOX_FLOPPY },
  { "stbox_hostfs", CONFITEM_STBOX_HOSTFS },
  { "stbox_cpu_speed", CONFITEM_STBOX_CPU_SPEED },
  { "stbox_ide0", CONFITEM_STBOX_IDE0 },
  { "stbox_ide1", CONFITEM_STBOX_IDE1 },
  { "stbox_acsi0", CONFITEM_STBOX_ACSI0 },
  { "stbox_acsi1", CONFITEM_STBOX_ACSI1 },
  { "stram_size", CONFITEM_STRAM_SIZE },
  { "falcon_stram", CONFITEM_FALCON_STRAM },
};

const char *graphics_card_types[GRAPHICS_CARD_TYPES] = {
  "NONE",
  "ET4000AX",
  "ATI",
  "MATROX"
};

const char *graphics_card_drivers[GRAPHICS_DRIVERS] = {
  "NONE",
  "NOVA",
  "XVDI",
  "NVDI",
  "FVDI"
};

char cfg_filename[256];

/* Where the running config came from, so PS_SAVE can edit that same file
 * rather than guessing. Set by load_config_file(). */
static char g_cfg_path[512];

/* And WHICH block of it - psctrl.cfg is one file with [gem]/[apj-os]/
 * [games] sections, and a save must stay inside the one that was booted
 * or it rewrites the others. Empty means the file had no sections (an old
 * single-block .cfg), and the saver then edits the whole file as before. */
static char g_cfg_section[32];

const char *emulator_config_path(void)
{
  return g_cfg_path;
}

const char *emulator_config_section(void)
{
  return g_cfg_section;
}


static config_item get_config_item_type(char *cmd) {
  for (size_t i = 0; i < sizeof(config_switches) / sizeof(config_switches[0]); i++) {
    if (strcmp(cmd, config_switches[i].name) == 0) {
      return config_switches[i].item;
    }
  }

  return CONFITEM_NONE;
}

void emulator_config_set_current(const struct emulator_config *cfg)
{
  current_config = cfg;
}

const struct emulator_config *emulator_config_current(void)
{
  return current_config;
}

int emulator_config_ct60(void)
{
  return current_config && current_config->machine_set && current_config->ct60;
}

int emulator_config_machine_kind(void)
{
  if (!current_config || !current_config->machine_set)
    return -1;
  return current_config->machine_kind;
}

bool emulator_config_machine_set(uint32_t *mch)
{
  if (current_config && current_config->machine_set) {
    if (mch) *mch = current_config->machine_mch;
    return true;
  }
  return false;
}

bool emulator_config_fpu(void)
{
  return current_config ? current_config->fpu : false;
}

/* MFP GPIP7 monitor-detect override: 0 = use the real wire, 1 = force
 * mono (SM124), 2 = force colour. Read on every GPIP access, so keep it
 * trivial. See the `monitor` case in the parser for why this exists. */
int emulator_config_monitor_force(void)
{
  return current_config ? current_config->monitor_force : 0;
}

bool emulator_config_shifter_ste(void)
{
  /* STE video personality exists ONLY on an STE-class machine. The
   * default machine (no `machine` line) is a plain ST, so a stray
   * `shifter ste` line alone enables nothing - `shifter` is an override
   * WITHIN an STE machine (machine ste + shifter st = cookie/sound
   * without the video personality), not a backdoor. */
  if (!current_config || !current_config->machine_set)
    return false;
  if (current_config->machine_kind != 1)   /* STE only */
    return false;
  return current_config->shifter_ste;
}

/* Blitter presence follows the machine unless the cfg says otherwise.
 * Hardware reality: Mega ST, STE, Mega STE and Falcon have a blitter;
 * plain ST (the default machine) and TT do not. An explicit `blitter`
 * line overrides in either direction - `machine st` + `blitter on` is
 * the historically real "STFM with a blitter fitted in the socket". */
static bool blitter_machine_default(void)
{
  if (!current_config || !current_config->machine_set)
    return false;                   /* default machine = plain ST */
  /* STE, Mega ST and Falcon shipped with the blitter; plain ST did not. */
  return current_config->machine_kind == 1 ||
         current_config->machine_kind == 2 ||
         current_config->machine_kind == 3;
}

bool emulator_config_blitter_enabled(void)
{
  if (!current_config)
    return false;
  if (current_config->blitter_set)
    return current_config->blitter;
  return blitter_machine_default();
}

int emulator_config_blitter_mode(void)
{
  if (!emulator_config_blitter_enabled())
    return 0;
  return (current_config && current_config->blitter_real) ? 1 : 2;
}

const char *emulator_config_stbox_tos(void)
{
  return current_config ? current_config->stbox_tos : "";
}

int emulator_config_stbox_plane(void)
{
  return current_config ? current_config->stbox_plane : 0;
}

int emulator_config_stbox_ste(void)
{
  return (current_config && current_config->stbox_ste) ? 1 : 0;
}

const char *emulator_config_stbox_floppy(void)
{
  return current_config ? current_config->stbox_floppy : "";
}

int emulator_config_stbox_hostfs(void)
{
  return current_config ? current_config->stbox_hostfs : 0;
}

int emulator_config_stbox_16mhz(void)
{
  return (current_config && current_config->stbox_16mhz) ? 1 : 0;
}

const char *emulator_config_stbox_disk(int kind, int n)
{
  if (!current_config || n < 0 || n > 1)
    return "";
  return kind ? current_config->stbox_acsi[n] : current_config->stbox_ide[n];
}

/* the main machine's ACSI images as attached at load (the box must never
 * open one of them: two writers on one FAT is a corrupted disk) */
static char g_main_acsi[8][512];
static int  g_main_acsi_n;

static int same_file(const char *a, const char *b)
{
  struct stat sa, sb;
  if (!a || !b || !*a || !*b)
    return 0;
  if (stat(a, &sa) == 0 && stat(b, &sb) == 0)
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
  return !strcmp(a, b);
}

int emulator_config_image_in_use(const char *path)
{
  if (!current_config)
    return 0;
  if (current_config->ide)
    for (int i = 0; i < 8; i++)
      if (same_file(path, current_config->hdd[i].img_path))
        return 1;
  for (int i = 0; i < g_main_acsi_n; i++)
    if (same_file(path, g_main_acsi[i]))
      return 1;
  return 0;
}

/* The box mirrors the machine's own `hostfs X path [ro]` lines rather than
 * carrying a second set: the same letters in the box as on the desktop.
 * stbox_host.c cannot include this header (Musashi's enum collides), hence
 * a plain accessor. */
int emulator_config_hostfs_drive(int i, const char **path, int *readonly)
{
  if (!current_config || i < 0 || i >= HOSTFS_MAX_DRIVES)
    return 0;
  if (!current_config->hostfs[i].enabled || !current_config->hostfs[i].path[0])
    return 0;
  if (path)
    *path = current_config->hostfs[i].path;
  if (readonly)
    *readonly = current_config->hostfs[i].readonly ? 1 : 0;
  return 1;
}

uint32_t emulator_config_stram_size(void)
{
  return current_config ? current_config->stram_size : 0;
}

uint32_t emulator_config_falcon_stram(void)
{
  return current_config ? current_config->falcon_stram : 0;
}

bool emulator_config_stram_cache_enabled(void)
{
  return current_config ? current_config->stram_cache : false;
}

bool emulator_config_stram_direct_enabled(void)
{
  return current_config ? current_config->stram_direct : false;
}

bool emulator_config_native_hdmi_enabled(void)
{
  return current_config ? current_config->native_hdmi : true;
}

bool emulator_config_native_hdmi_exact(void)
{
  return emulator_config_native_hdmi_enabled() &&
         !(current_config && current_config->native_hdmi_snapshot);
}

/* hdmi_only: the HDMI mirror is the only display anyone looks at, so the
 * real Shifter's picture does not matter - pistorm_natmem.cpp then sends
 * no screen writes and no shadow-frame-buffer copies over the bus. */
bool emulator_config_hdmi_only(void)
{
  return current_config ? current_config->hdmi_only : false;
}

bool emulator_config_psvidel_enabled(void)
{
  return current_config ? current_config->psvidel : false;
}

bool emulator_config_falcon_dsp_enabled(void)
{
  return current_config ? current_config->falcon_dsp : false;
}

bool emulator_config_display_enabled(void)
{
  /* The render thread always runs: it owns the HDMI output. It drives the
   * emulated VGA card and/or the native_hdmi ST-screen mirror when they are
   * enabled, and presents the Fuji splash whenever nothing is being rendered
   * (e.g. native_hdmi disabled for shifter-output gaming). */
  return current_config != NULL;
}

bool emulator_config_et4k_enabled(void)
{
  return current_config &&
         current_config->graphics.card == ET4000AX &&
         current_config->graphics.driver != FVDI;
}

bool emulator_config_fvdi_enabled(void)
{
  return current_config &&
         current_config->graphics.card != NO_GRAPHICS_CARD &&
         current_config->graphics.driver == FVDI;
}

int emulator_config_graphics_driver(void)
{
  if (!current_config)
    return NO_GRAPHICS_DRIVER;
  return current_config->graphics.driver;
}

int emulator_config_fps(void)
{
  int fps = current_config ? current_config->fps : 0;
  if (fps < 10 || fps > 60)
    fps = 25;
  return fps;
}

char *uppercase ( char *str )
{
  for ( int n = 0; n < strlen ( str ); n++ )
  {
    str [n] = toupper ( str [n] );
  }

  return str;
}

unsigned int get_m68k_cpu_type(char *name) 
{
  for (int i = 0; i < M68K_CPU_TYPES; i++) 
  {
    if (strcmp(name, cpu_types[i]) == 0) 
    {
      printf ("[CFG] Set CPU type to %s\n", cpu_types[i]);
      return i;
    }
  }

  printf ("[CFG] Invalid CPU type %s specified, defaulting to 68000.\n", name);
  return M68K_CPU_TYPE_68000;
}

void trim_whitespace(char *str) {
  while (strlen(str) != 0 && (str[strlen(str) - 1] == ' ' || str[strlen(str) - 1] == '\t' || str[strlen(str) - 1] == 0x0A || str[strlen(str) - 1] == 0x0D)) {
    str[strlen(str) - 1] = '\0';
  }
}

unsigned int get_int(char *str) {
  if (strlen(str) == 0)
    return -1;

  while (*str == ' ' || *str == '\t')
    str++;

  char *end = NULL;
  unsigned long ret_int = strtoul(str, &end, 0);

  while (end && (*end == ' ' || *end == '\t'))
    end++;

  if (end && *end) {
    switch (toupper((unsigned char)*end)) {
      case 'K':
        ret_int *= SIZE_KILO;
        break;
      case 'M':
        ret_int *= SIZE_MEGA;
        break;
      case 'G':
        ret_int *= SIZE_GIGA;
        break;
      default:
        break;
    }
  }

  return (unsigned int)ret_int;
}

static int get_size_kb(char *str)
{
  while (*str == ' ' || *str == '\t')
    str++;

  if (*str == '\0')
    return 0;

  char *end = NULL;
  unsigned long value = strtoul(str, &end, 0);

  while (end && (*end == ' ' || *end == '\t'))
    end++;

  if (end && *end) {
    switch (toupper((unsigned char)*end)) {
      case 'G':
        value *= SIZE_MEGA;
        break;
      case 'M':
        value *= SIZE_KILO;
        break;
      case 'K':
      default:
        break;
    }
  }

  return (int)value;
}

static bool get_bool_default_true(char *str)
{
  while (*str == ' ' || *str == '\t')
    str++;

  if (*str == '\0')
    return true;

  char value[32];
  memset(value, 0, sizeof(value));
  size_t n = 0;
  while (str[n] && str[n] != ' ' && str[n] != '\t' && n + 1 < sizeof(value)) {
    value[n] = (char)tolower((unsigned char)str[n]);
    n++;
  }

  return strcmp(value, "0") != 0 &&
         strcmp(value, "off") != 0 &&
         strcmp(value, "no") != 0 &&
         strcmp(value, "false") != 0 &&
         strcmp(value, "disabled") != 0 &&
         strcmp(value, "disable") != 0;
}

static int hostfs_drive_index(char drive)
{
  drive = (char)toupper((unsigned char)drive);
  if (drive >= 'A' && drive <= 'Z')
    return drive - 'A';
  if (drive >= '0' && drive <= '5')
    return 26 + drive - '0';
  return -1;
}

static bool is_bool_false(char *str)
{
  while (*str == ' ' || *str == '\t')
    str++;

  char value[32];
  memset(value, 0, sizeof(value));
  size_t n = 0;
  while (str[n] && str[n] != ' ' && str[n] != '\t' && n + 1 < sizeof(value)) {
    value[n] = (char)tolower((unsigned char)str[n]);
    n++;
  }

  return strcmp(value, "0") == 0 ||
         strcmp(value, "off") == 0 ||
         strcmp(value, "no") == 0 ||
         strcmp(value, "false") == 0 ||
         strcmp(value, "disabled") == 0 ||
         strcmp(value, "disable") == 0;
}

static bool is_bool_true(char *str)
{
  while (*str == ' ' || *str == '\t')
    str++;

  char value[32];
  memset(value, 0, sizeof(value));
  size_t n = 0;
  while (str[n] && str[n] != ' ' && str[n] != '\t' && n + 1 < sizeof(value)) {
    value[n] = (char)tolower((unsigned char)str[n]);
    n++;
  }

  return strcmp(value, "1") == 0 ||
         strcmp(value, "on") == 0 ||
         strcmp(value, "yes") == 0 ||
         strcmp(value, "true") == 0 ||
         strcmp(value, "enabled") == 0 ||
         strcmp(value, "enable") == 0;
}

void get_next_string(char *str, char *str_out, int *strpos, char separator) {
  int str_pos = 0, out_pos = 0, startquote = 0, endstring = 0;

  if (!str_out)
    return;

  if (strpos)
    str_pos = *strpos;

  while ((str[str_pos] == ' ' || str[str_pos] == '\t') && str_pos < (int)strlen(str)) {
    str_pos++;
  }

  if (str[str_pos] == '\"') {
    str_pos++;
    startquote = 1;
  }


  for (int i = str_pos; i < (int)strlen(str); i++) {
    str_out[out_pos] = str[i];

    if (startquote) {
      if (str[i] == '\"')
        endstring = 1;
    } else {
      if ((separator == ' ' && (str[i] == ' ' || str[i] == '\t')) || str[i] == separator) {
        endstring = 1;
      }
    }

    if (endstring) {
      str_out[out_pos] = '\0';
      if (strpos) {
        *strpos = i + 1;
      }
      break;
    }

    out_pos++;
    if (i + 1 == (int)strlen(str) && strpos) {
      *strpos = i + 1;
      str_out[out_pos] = '\0';
    }
  }
}


/*
 * Path variables from the [psctrl] block. `rom_path`, `disk_path` and
 * `fdd_path` let the machine sections name bare files (rom emutos.rom,
 * hdd dk0.img, fdd 720k.st) and have them resolved under a common
 * directory. Captured from the file wherever they appear, before the
 * section filter, so they are set even though [psctrl] is not the loaded
 * section; empty by default, so an unprefixed or "../roms/..." path still
 * works exactly as before.
 */
static char g_rom_path[512];
static char g_disk_path[512];
static char g_fdd_path[512];

static void expand_home(const char *in, char *out, size_t n);   /* below */

/* The [psctrl] rom_path, expanded, so the settings UI can opendir() it to
 * list the TOS images beside the configured one. Returning the raw value
 * left a leading ~ that opendir cannot resolve, the scan found nothing,
 * and the picker fell back to the GEM file selector - which stores an
 * unusable guest path. Empty if the file set no rom_path. */
const char *emulator_config_rom_path(void)
{
  static char expanded[512];

  if (!g_rom_path[0])
    return "";
  expand_home(g_rom_path, expanded, sizeof expanded);
  return expanded;
}

/* fdd_path, ~ expanded - where PSCTRL's file selector opens for floppies */
const char *emulator_config_fdd_path(void)
{
  static char expanded[512];

  if (!g_fdd_path[0])
    return "";
  expand_home(g_fdd_path, expanded, sizeof expanded);
  return expanded;
}

/* disk_path, ~ expanded - where PSCTRL's file selector opens for disks */
const char *emulator_config_disk_path(void)
{
  static char expanded[512];

  if (!g_disk_path[0])
    return "";
  expand_home(g_disk_path, expanded, sizeof expanded);
  return expanded;
}

/* expand a leading ~ / ~/ to the INVOKING user's home - not $HOME, which
 * is /root under sudo and under pistorm.service (sc_invoking_user(), else
 * $HOME) */
static const char *user_home(void)
{
  static char home[512];
  if (home[0])
    return home;
  const struct passwd *pw = sc_invoking_user();
  const char *h = (pw && pw->pw_dir && *pw->pw_dir) ? pw->pw_dir : getenv("HOME");
  snprintf(home, sizeof home, "%s", h ? h : ".");
  return home;
}

static void expand_home(const char *in, char *out, size_t n)
{
  if (in[0] == '~' && (in[1] == '/' || in[1] == '\0'))
    snprintf(out, n, "%s%s", user_home(), in + 1);
  else
    snprintf(out, n, "%s", in);
}

/* Resolve `file` against `base`:
 *   absolute (/... or ~...) -> used as given (base ignored)
 *   base set, file relative  -> <base>/<file>
 *   base empty               -> file unchanged (old behaviour)
 * ~ in either part expands to the invoking user's home. */
/* "3:image" or "3 image" -> slot 3 and "image"; anything else -> slot -1
 * and the value untouched. Only a single digit 0-7 counts. */
/* As slot_prefix(), but for the floppy: the drive may be named by letter
 * (`A:` / `B:`, as every Atari user thinks of it) or by number (`0:` /
 * `1:`, the form the generic slot machinery writes). */
static const char *fdd_slot_prefix(const char *val, int *slot)
{
  *slot = -1;
  while (*val == ' ' || *val == '\t')
    val++;
  {
    char c = *val;
    int  d = -1;
    if (c >= '0' && c <= '9')                 d = c - '0';
    else if (c == 'A' || c == 'a')            d = 0;
    else if (c == 'B' || c == 'b')            d = 1;
    if (d >= 0 && (val[1] == ':' || val[1] == ' ' || val[1] == '\t')) {
      /* A bare filename beginning "b " or "0:" is not a thing, but a
       * PATH could start with a letter and a colon on no system we run
       * on, so the two-character prefix is unambiguous here. */
      *slot = d;
      val += 2;
      while (*val == ' ' || *val == '\t')
        val++;
    }
  }
  return val;
}

static const char *slot_prefix(const char *val, int *slot)
{
  *slot = -1;
  while (*val == ' ' || *val == '\t')
    val++;
  if (val[0] >= '0' && val[0] <= '7' &&
      (val[1] == ':' || val[1] == ' ' || val[1] == '\t')) {
    *slot = val[0] - '0';
    val += 2;
    while (*val == ' ' || *val == '\t')
      val++;
  }
  return val;
}

static const char *resolve_path(const char *base, const char *file,
                                char *out, size_t n)
{
  while (*file == ' ' || *file == '\t')
    file++;
  if (file[0] == '/' || file[0] == '~') {
    expand_home(file, out, n);
    return out;
  }
  if (base && base[0]) {
    char bexp[512];
    expand_home(base, bexp, sizeof bexp);
    size_t L = strlen(bexp);
    if (L && bexp[L - 1] == '/')
      snprintf(out, n, "%s%s", bexp, file);
    else
      snprintf(out, n, "%s/%s", bexp, file);
    return out;
  }
  snprintf(out, n, "%s", file);
  return out;
}

/* "[gem]" -> "gem" in `out`, else 0. Leading blanks allowed. */
static int config_section_header(const char *line, char *out, size_t n)
{
  while (*line == ' ' || *line == '\t')
    line++;
  if (*line != '[')
    return 0;
  line++;
  size_t i = 0;
  while (*line && *line != ']' && i + 1 < n)
    out[i++] = (char)tolower((unsigned char)*line++);
  out[i] = '\0';
  return *line == ']' && i > 0;
}

struct emulator_config *load_config_file(char *filename) {
  return load_config_file_section(filename, NULL);
}

struct emulator_config *load_config_file_section(char *filename,
                                                 const char *want_section) {
  FILE *in = fopen(filename, "rb");

  snprintf(g_cfg_path, sizeof(g_cfg_path), "%s", filename ? filename : "");
  snprintf(g_cfg_section, sizeof(g_cfg_section), "%s",
           want_section ? want_section : "");
  if (in == NULL) {
    printf ("[CFG] Failed to open config file %s for reading.\n", filename);
    return NULL;
  }

  char *parse_line = NULL;
  char cur_cmd[128];
  struct emulator_config *cfg = NULL;
  int cur_line = 1;

  parse_line = (char *)calloc(1, 512);
  if (!parse_line) {
    printf ("[CFG] Failed to allocate memory for config file line buffer.\n");
    return NULL;
  }
  cfg = (struct emulator_config *)calloc(1, sizeof(struct emulator_config));
  if (!cfg) {
    printf ("[CFG] Failed to allocate memory for temporary emulator config.\n");
    free(cfg);
    cfg = NULL;
    return cfg;
  }

  memset(cfg, 0x00, sizeof(struct emulator_config));
  cfg->cpu_type = M68K_CPU_TYPE_68000 - 1;
  /* ACSI: the switch and the image lines, attached once the section is read */
  int  acsi_enabled = 0, acsi_switch_seen = 0, acsi_n = 0, acsi_id[8];
  static char acsi_img[8][512];
  cfg->jit = true;
  cfg->blitter = true;
  cfg->ide_byteorder = 1;     /* IDE data port native unless cfg says swapped */
  cfg->native_hdmi = false;   /* default off: shifter is the game display;
                                 HDMI shows the splash unless enabled */
  
  char cur_section[32];
  memset(cur_section, 0, sizeof cur_section);
  g_rom_path[0] = g_disk_path[0] = g_fdd_path[0] = '\0';

  while (!feof(in)) 
  {
    int str_pos = 0;
    memset(parse_line, 0x00, 512);
    fgets(parse_line, 512, in);

    if (strlen(parse_line) <= 2 || parse_line[0] == '#' || parse_line[0] == '/')
      goto skip_line;

    /* psctrl.cfg sections: remember which one we are in, and skip every
     * line outside the one asked for (the [psctrl] block included). */
    {
      char sec_name[32];
      if (config_section_header(parse_line, sec_name, sizeof sec_name)) {
        memset(cur_section, 0, sizeof cur_section);
        strncpy(cur_section, sec_name, sizeof cur_section - 1);
        goto skip_line;
      }
      /* rom_path / disk_path / fdd_path apply wherever they sit (the
       * [psctrl] block, which the section filter below would skip). */
      {
        int p = 0; char kw[32];
        memset(kw, 0, sizeof kw);
        get_next_string(parse_line, kw, &p, ' ');
        if (!strcasecmp(kw, "rom_path") || !strcasecmp(kw, "disk_path") ||
            !strcasecmp(kw, "fdd_path")) {
          char val[512];
          /* the value is the rest of the line; this runs before
           * trim_whitespace, so strip the trailing newline/blanks here */
          snprintf(val, sizeof val, "%s", parse_line + p);
          size_t L = strlen(val);
          while (L && (val[L-1]=='\n' || val[L-1]=='\r' ||
                       val[L-1]==' '  || val[L-1]=='\t'))
            val[--L] = '\0';
          char *vp = val;
          while (*vp == ' ' || *vp == '\t') vp++;
          if (!strcasecmp(kw, "rom_path"))  snprintf(g_rom_path,  sizeof g_rom_path,  "%s", vp);
          else if (!strcasecmp(kw, "disk_path")) snprintf(g_disk_path, sizeof g_disk_path, "%s", vp);
          else                              snprintf(g_fdd_path,  sizeof g_fdd_path,  "%s", vp);
          goto skip_line;
        }
      }

      if (want_section && strcasecmp(cur_section, want_section) != 0)
        goto skip_line;
    }

    trim_whitespace(parse_line);

    get_next_string(parse_line, cur_cmd, &str_pos, ' ');

    switch (get_config_item_type (cur_cmd)) 
    {
      case CONFITEM_CPU:
        cfg->cpu_type = get_m68k_cpu_type(parse_line + str_pos) - 1;
        break;

      case CONFITEM_MONITOR:
        {
          /* Forces the MFP GPIP7 monitor-detect bit the guest reads, so
           * TOS can be told a monitor is attached that physically is
           * not. `mono` is what lets software needing ST high resolution
           * run on a colour setup - Spectre GCR presents a 512x342
           * one-bit Mac screen and requires 640x400. The real monitor
           * then shows garbage by definition; use native_hdmi to see the
           * true output. Default (key absent) reads the real wire. */
          char arg[32];
          int p = 0;
          memset(arg, 0, sizeof(arg));
          get_next_string(parse_line + str_pos, arg, &p, ' ');
          for (int i = 0; arg[i]; i++)
            arg[i] = (char)tolower((unsigned char)arg[i]);

          if (!strcmp(arg, "mono") || !strcmp(arg, "monochrome") ||
              !strcmp(arg, "sm124") || !strcmp(arg, "high"))
            cfg->monitor_force = 1;
          else if (!strcmp(arg, "colour") || !strcmp(arg, "color") ||
                   !strcmp(arg, "rgb") || !strcmp(arg, "sc1224"))
            cfg->monitor_force = 2;
          else if (!strcmp(arg, "auto") || !arg[0])
            cfg->monitor_force = 0;
          else {
            printf("[CFG] monitor: unknown value '%s' - expected "
                   "mono/colour/auto; using the real monitor wire\n", arg);
            cfg->monitor_force = 0;
          }
          printf("[CFG] monitor detect: %s\n",
                 cfg->monitor_force == 1 ? "forced MONO (GPIP7 low)" :
                 cfg->monitor_force == 2 ? "forced COLOUR (GPIP7 high)" :
                                           "real hardware wire");
        }
        break;

      case CONFITEM_CPU_COMPATIBLE:
        cfg->cpu_compatible = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] CPU compatible mode %s (prefetch-accurate 68000 core, "
                "needs jit disabled)\n",
                cfg->cpu_compatible ? "enabled" : "disabled");
        break;

      case CONFITEM_MMU:
        {
          /* Full MMU emulation, model picked up from the cpu line
           * (68030/68040/68060 - a 68000/010/020 has no MMU and logs an
           * IGNORED warning at CPU init). Runs interpreter-only (UAE's
           * MMU cores have no JIT path), so this forces the JIT off.
           * Needed by guests that program real translation: Basilisk II,
           * MagiCMac, MiNT memory protection.
           * Accepts enabled/disabled; legacy explicit values like
           * 'mmu 68040' still parse as enabled (model still comes from
           * the cpu line). */
          /* 'mmu jit': 68030/040/060 translation layer with the JIT kept on
           * (mmu_jit.cpp) - for guests that set their tables up and leave
           * them (Rayman's CT60 path). No access-fault exceptions yet. */
          {
            const char *v = parse_line + str_pos;
            while (*v == ' ' || *v == '\t') v++;
            cfg->mmu_jit = !strncasecmp(v, "jit", 3);
          }
          if (cfg->mmu_jit) {
            cfg->mmu = false;
            printf("[CFG] MMU jit (68030/040/060 translation with the JIT on)\n");
            break;
          }
          cfg->mmu = get_bool_default_true(parse_line + str_pos);
          printf("[CFG] MMU %s%s\n",
                 cfg->mmu ? "enabled" : "disabled",
                 cfg->mmu ? " (model follows the cpu line; interpreter "
                            "only - JIT will be forced off)" : "");
        }
        break;

      case CONFITEM_FPU:
        cfg->fpu = get_bool_default_true(parse_line + str_pos);
        break;

      case CONFITEM_GRAPHICS_CARD:
        {
          cfg->graphics.card = 0;
          cfg->graphics.driver = 0;

          char next[128];
          memset(next, 0, 128);
          get_next_string(parse_line, next, &str_pos, ' ');

          for (int i = 0; i < GRAPHICS_CARD_TYPES; i++) 
          {
            if (strcmp(next, graphics_card_types [i]) == 0) 
            {
              printf ("[CFG] Set VGA card to %s\n", graphics_card_types[i]);
              cfg->graphics.card = i;

              memset(next, 0, 128);
              get_next_string(parse_line, next, &str_pos, ' ');

              for (int j = 0; j < GRAPHICS_DRIVERS; j++) 
              { 
                if (strcmp(next, graphics_card_drivers [j]) == 0) 
                {
                  printf ("[CFG] Set VGA driver to %s\n", graphics_card_drivers [j]);
                  cfg->graphics.driver = j;
                  break;
                }
              }
              break;
            }
          }
        }
        break;

      case CONFITEM_FPS:
        /* Retired: the HDMI picture follows the Atari's own VBL now (see
         * et4000.c render_frame). Ignored so an old .cfg still loads. */
        printf ("[CFG] fps is retired - HDMI is paced by the Atari's VBL - ignored\n");
        break;

      case CONFITEM_TTRAM:
        
        cfg->ttram = get_bool_default_true(parse_line + str_pos);
        if (cfg->ttram) {
          
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;

          if (*arg == '\0' || is_bool_true(arg))
          {
            cfg->ttram_size = 128u * SIZE_MEGA;
          }
          else if (is_bool_false(arg))
          {
            cfg->ttram = false;
            cfg->ttram_size = 0;
          }
          else
          {
            cfg->ttram_size = get_int(arg);
          }
        }
        
        break;

      case CONFITEM_ADDR32:
        cfg->addr32 = get_bool_default_true(parse_line + str_pos);
        break;

      case CONFITEM_ROM:
        {
          FILE *fp;

          /* resolve under [psctrl] rom_path, then open */
          resolve_path(g_rom_path, parse_line + str_pos,
                       cfg->rom.rom_path, sizeof cfg->rom.rom_path);
          fp = fopen ( cfg->rom.rom_path, "rb" );

          if ( !fp )
          { 
            printf ( "[CFG] Failed to open rom image %s\n", cfg->rom.rom_path );

            break;
          }

          fseek ( fp, 0, SEEK_END );

          cfg->rom.rom_size = (int)ftell (fp);

          if (cfg->rom.rom_size >= 256 * 1024)
            cfg->rom.rom_address = 0x00E00000;

          else if (cfg->rom.rom_size >= 192 * 1024)
            cfg->rom.rom_address = 0x00FC0000;

          else
          {
            printf ("[CFG] unexpected ROM size %d - can not load\n", cfg->rom.rom_size);
            break;
          }
          
          /* alloc mem */
          cfg->rom.rom_ptr = calloc (1, cfg->rom.rom_size);

          if (cfg->rom.rom_ptr == NULL) {
            perror("[CFG] ABORT - temp rom copy failed"); 
            abort();
          }
          /* read file and write to memory */
          fseek (fp, 0, 0);
          fread (cfg->rom.rom_ptr, 1, cfg->rom.rom_size, fp);
          fclose (fp);
          printf ("[CFG] %dK ROM image %s loaded\n", 
            cfg->rom.rom_size / 1024, cfg->rom.rom_path);
        }
        break;

      case CONFITEM_IDE:
        cfg->ide = get_bool_default_true(parse_line + str_pos);
        break;

      case CONFITEM_IDE_BYTEORDER:
        /* retired: the IDE byte order is decided per image at attach
         * (platforms/atari/disk_order.c) - native for TOS / HDDRIVER /
         * AHDI images, the twisted-cable order for PP-prepared images,
         * swapped files presented unswapped. Old cfg files keep loading. */
        printf ("[CFG] ide_byteorder is automatic now (per image) - line %d ignored\n", cur_line);
        break;

      case CONFITEM_HDD_ORDER:
      case CONFITEM_ACSI_ORDER:
        {
          /* `hdd_order <slot> auto|native|swapped`, `acsi_order <id> ...`:
           * how that image FILE is stored (disk_order.c). auto (default)
           * reads sector 0; native/swapped override the detection. */
          extern int  disk_order_parse_mode (const char *s);
          extern void disk_order_set_hdd (int slot, int mode);
          extern void disk_order_set_acsi (int id, int mode);
          const char *a = parse_line + str_pos;
          int is_hdd = !strcmp (cur_cmd, "hdd_order");
          int n = -1, m = -1;
          while (*a == ' ' || *a == '\t') a++;
          if (*a >= '0' && *a <= '7' && (a[1] == ' ' || a[1] == '\t')) {
            n = *a - '0';
            m = disk_order_parse_mode (a + 2);
          }
          if (n < 0 || m < 0)
            printf ("[CFG] %s: expected '<0-7> auto|native|swapped' on line %d\n",
                    is_hdd ? "hdd_order" : "acsi_order", cur_line);
          else if (is_hdd)
            disk_order_set_hdd (n, m);
          else
            disk_order_set_acsi (n, m);
        }
        break;

      case CONFITEM_HDD:
        {
        /* `hdd image` takes the next IDE slot in file order; `hdd 3:image`
         * pins slot 3 (the setup page writes the pinned form so a slot
         * keeps its number when another is removed). The prefix is split
         * off BEFORE disk_path is applied, so the image stays bare. */
        static int idx = 0;
        int slot;
        const char *img = slot_prefix(parse_line + str_pos, &slot);
        if (slot < 0)
          slot = idx < 8 ? idx++ : -1;
        if (slot >= 0 && slot < 8) {
          char hp[512];
          resolve_path(g_disk_path, img, hp, sizeof hp);
          set_hard_drive_image_file_atari ( (uint8_t)slot, hp );
        } else
          printf ("[CFG] hdd: no free IDE slot for '%s' on line %d.\n", img, cur_line);
        }
        break;

      case CONFITEM_FDD:
        {
          /* `fdd image`     - the next free drive, A then B
           * `fdd A:image`   - pinned to drive A    (also `fdd 0:image`)
           * `fdd B:image`   - pinned to drive B    (also `fdd 1:image`)
           * The setup page writes the pinned form, so editing or
           * removing one drive never moves the other - the same rule
           * `hdd` and `acsi` follow. The prefix is split off BEFORE
           * fdd_path is applied, so the image name stays bare. */
          int drv;
          const char *img = fdd_slot_prefix(parse_line + str_pos, &drv);
          if (drv < 0)
            drv = cfg->fdd.img_path[0] ? 1 : 0;
          if (drv > 1) {
            printf ("[CFG] fdd: only drives A and B exist, line %d ignored.\n",
                    cur_line);
            break;
          }
          cfg->fdd.enabled = true;
          if (drv == 0)
            resolve_path(g_fdd_path, img,
                         cfg->fdd.img_path, sizeof cfg->fdd.img_path);
          else
            resolve_path(g_fdd_path, img,
                         cfg->fdd.img_path_b, sizeof cfg->fdd.img_path_b);
        }
        break;

      case CONFITEM_ACSI:
        {
          /* `acsi enabled` / `acsi disabled` is the switch, like `ide`;
           * every other `acsi` line is an image: `acsi image` takes the
           * lowest free ID, `acsi 3:image` pins ID 3 (split off before
           * disk_path, as for hdd). The images are attached after the
           * file is read, and only if the switch is on - so the switch
           * may sit anywhere in the section. .hfs images are bare Mac
           * HFS volumes (doc/ACSI-DESIGN.md). */
          if (is_bool_true(parse_line + str_pos) || is_bool_false(parse_line + str_pos)) {
            int on = get_bool_default_true(parse_line + str_pos) ? 1 : 0;
            /* Two switch lines in one section is a broken file, and the
             * last one deciding silently cost an afternoon (field case
             * 17 Oct: `acsi enabled` then `acsi disabled`, the images
             * ignored, TOS probing an empty bus). Say so. */
            if (acsi_switch_seen && on != acsi_enabled)
              printf ("[CFG] *** a second `acsi` switch line (line %d) overrides the "
                      "earlier one - remove one of them ***\n", cur_line);
            acsi_switch_seen = 1;
            acsi_enabled = on;
            printf ("[CFG] ACSI %s\n", acsi_enabled ? "enabled" : "disabled");
          } else if (acsi_n < 8) {
            int id;
            const char *img = slot_prefix(parse_line + str_pos, &id);
            acsi_id[acsi_n] = id;
            resolve_path(g_disk_path, img, acsi_img[acsi_n], sizeof acsi_img[acsi_n]);
            acsi_n++;
          }
        }
        break;

      case CONFITEM_DMA_SOUND:
        cfg->dma_sound = get_bool_default_true(parse_line + str_pos);
        cfg->dma_sound_set = true;
        printf ("[CFG] DMA Sound %s\n", cfg->dma_sound ? "enabled" : "disabled");
        break;

      case CONFITEM_YM2149:
        cfg->ym2149 = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] YM2149 sound %s\n", cfg->ym2149 ? "enabled" : "disabled");
        break;

      case CONFITEM_KBD:
        {
          /* "kbd usb" or "kbd usb nograb" - inject USB/Bluetooth keyboard
           * and mouse into the IKBD stream (real IKBD keeps working) */
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          if (strncasecmp(arg, "usb", 3) == 0)
          {
            cfg->kbd_usb  = true;
            cfg->kbd_grab = (strstr(arg, "nograb") == NULL);
            /* real IKBD handling: auto (default) / merge / standalone */
            if (strstr(arg, "standalone") != NULL)
              cfg->kbd_mode = 2;
            else if (strstr(arg, "merge") != NULL)
              cfg->kbd_mode = 1;
            else
              cfg->kbd_mode = 0;

            /* optional "mousediv N" - divide host mouse counts */
            {
              char *md = strstr(arg, "mousediv");
              cfg->kbd_mouse_div = 1;
              if (md)
              {
                int n = atoi(md + 8);
                if (n >= 1 && n <= 16)
                  cfg->kbd_mouse_div = n;
              }
            }
          }
          else
          {
            cfg->kbd_usb = get_bool_default_true(arg);
            cfg->kbd_grab = true;
            cfg->kbd_mode = 0;
          }
          printf ("[CFG] USB/Bluetooth keyboard+mouse injection %s%s%s\n",
                  cfg->kbd_usb ? "enabled" : "disabled",
                  (cfg->kbd_usb && !cfg->kbd_grab) ? " (nograb)" : "",
                  !cfg->kbd_usb ? "" :
                    cfg->kbd_mode == 2 ? " (standalone: real IKBD ignored)" :
                    cfg->kbd_mode == 1 ? " (merge: real IKBD always trusted)" :
                                         " (auto-detect real IKBD)");
        }
        break;

      case CONFITEM_USB:
        {
          /* "usb gamepad" [off] - USB/Bluetooth game controllers on the Pi
           * become the ST's joysticks (pad 0 = joystick 1 / STE pad A,
           * pad 1 = joystick 0 / STE pad B), on the main machine and in
           * STBOX. Joystick only: never the GEM pointer. Independent of
           * "kbd usb" - either line alone starts the IKBD injection. */
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          if (strncasecmp(arg, "gamepad", 7) == 0)
          {
            arg += 7;
            while (*arg == ' ' || *arg == '\t')
              arg++;
            cfg->usb_gamepad = (*arg == '\0') ? true : get_bool_default_true(arg);
            printf ("[CFG] USB/Bluetooth gamepads as ST joysticks %s\n",
                    cfg->usb_gamepad ? "enabled" : "disabled");
          }
          else
            printf ("[CFG] usb: unknown device class '%s' (know: gamepad)\n", arg);
        }
        break;

      case CONFITEM_PAD_KEY:
        {
          /* "pad_key <button> <key>": that gamepad button presses a key
           * instead of its joystick/joypad job (joy_usb.c has the names;
           * emulator.c hands the lines over and they are checked there). */
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          if (cfg->n_pad_key < (int)(sizeof cfg->pad_key / sizeof cfg->pad_key[0]))
            snprintf (cfg->pad_key[cfg->n_pad_key++], sizeof cfg->pad_key[0], "%s", arg);
          else
            printf ("[CFG] pad_key on line %d: too many pad_key lines - ignored\n", cur_line);
        }
        break;

      case CONFITEM_PAD_MAP:
        {
          /* "pad_map <name>": this build's pad mapping, one of STL's Pad
           * mappings ([psctrl] map_<name>_*); emulator.c loads it */
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          snprintf (cfg->pad_map, sizeof cfg->pad_map, "%s", arg);
          char *e = cfg->pad_map + strlen (cfg->pad_map);
          while (e > cfg->pad_map && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
            *--e = '\0';
        }
        break;

      case CONFITEM_MACHINE:
        {
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          /* Machines that can physically host the PiStorm: ST, STE,
           * Mega ST. (TT/Falcon are 68030 machines - no socket for the
           * board; megaste dropped for the same product reason.) Mega ST
           * reports the SAME _MCH as a plain ST on real hardware - the
           * kind field is what carries the difference (blitter fitted,
           * no STE hardware).
           * `falcon` is the exception: the _MCH of a Falcon030 for
           * software that insists on one (with psvidel and falcon_dsp
           * giving it the Falcon's video and DSP), on the STE hardware
           * personality otherwise. The OS and everything after it then
           * believe they are on a Falcon - an experiment per build, not
           * a default. */
          cfg->machine_set = true;
          /* `tt`: TT TOS 3.0x on the ST board, its own chips answered on
           * the Pi (platforms/atari/tt/tt_hw.c, doc/TT-DESIGN.md). TOS
           * writes the TT _MCH itself; forcing the same value is a no-op */
          /* `ct60`: a Falcon with a CT60/CT63 card - the Falcon's chips
           * and _MCH with a 68060. Stock Falcon TOS 4.0x cannot boot on a
           * 68060 (PMOVE to the 68030 MMU right after reset); a CT60 runs
           * its own patched TOS from flash, and EmuTOS sets a 68060 up
           * itself - the ROM for this machine. */
          cfg->ct60 = false;
          if (strncasecmp(arg, "ct60", 4) == 0)
            { cfg->machine_mch = 0x00030000u; cfg->machine_kind = 3; cfg->ct60 = true; }
          else if (strncasecmp(arg, "tt", 2) == 0)
            { cfg->machine_mch = 0x00020000u; cfg->machine_kind = 4; }
          else if (strncasecmp(arg, "falcon", 6) == 0)
            { cfg->machine_mch = 0x00030000u; cfg->machine_kind = 3; }
          else if (strncasecmp(arg, "megast", 6) == 0 ||
              strncasecmp(arg, "mst", 3) == 0)
            { cfg->machine_mch = 0x00000000u; cfg->machine_kind = 2; }
          else if (strncasecmp(arg, "ste", 3) == 0)
            { cfg->machine_mch = 0x00010000u; cfg->machine_kind = 1; }
          else if (strncasecmp(arg, "st", 2) == 0)
            { cfg->machine_mch = 0x00000000u; cfg->machine_kind = 0; }
          else { cfg->machine_set = false;
                 printf ("[CFG] machine: unknown '%s' (st / ste / megast / falcon / ct60 / tt)\n", arg); break; }
          /* STE (and the Falcon, whose shifter registers are the STE's)
           * imply the STE shifter personality for the native mirror
           * unless the cfg set shifter explicitly */
          if (!cfg->shifter_set && (cfg->machine_kind == 1 || cfg->machine_kind == 3))
            cfg->shifter_ste = true;
          printf ("[CFG] Machine: %s - _MCH forced to 0x%08X%s\n",
                  cfg->machine_kind == 4 ? "TT030 (TT TOS 3.0x)" :
                  cfg->ct60 ? "Falcon with CT60 (68060)" :
                  cfg->machine_kind == 3 ? "Falcon (_MCH only)" :
                  cfg->machine_kind == 2 ? "Mega ST" :
                  cfg->machine_kind == 1 ? "STE" : "ST",
                  cfg->machine_mch,
                  cfg->shifter_ste ? " (shifter: STE)" : "");
        }
        break;

      case CONFITEM_SHIFTER:
        {
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          cfg->shifter_ste = (strncasecmp(arg, "ste", 3) == 0);
          cfg->shifter_set = true;
          printf ("[CFG] Shifter model: %s\n", cfg->shifter_ste ? "STE" : "ST");
        }
        break;

      case CONFITEM_BLITTER:
        {
          char *arg = parse_line + str_pos;
          while (*arg == ' ' || *arg == '\t')
            arg++;
          if (strncasecmp(arg, "real", 4) == 0) {
            cfg->blitter = true;
            cfg->blitter_real = true;
          } else {
            cfg->blitter = get_bool_default_true(parse_line + str_pos);
            cfg->blitter_real = false;
          }
          cfg->blitter_set = true;
          printf ("[CFG] Blitter %s (explicit - overrides machine default)\n",
                  !cfg->blitter ? "disabled" :
                  cfg->blitter_real ? "real (pass-through)" : "emulated");
        }
        break;

      case CONFITEM_FASTBOOT:
        /* `fastboot enabled`: skip TOS's cold-boot memory test and
         * hard-disk spin-up wait (tos_fastboot_patch, emulator.c) */
        cfg->fastboot = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] fastboot %s\n", cfg->fastboot ? "enabled" : "disabled");
        break;

      case CONFITEM_STRAM_CACHE:
        cfg->stram_cache = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] ST-RAM cache %s\n", cfg->stram_cache ? "enabled" : "disabled");
        break;

      case CONFITEM_STRAM_DIRECT:
        cfg->stram_direct = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] ST-RAM direct %s\n", cfg->stram_direct ? "enabled" : "disabled");
        break;

      case CONFITEM_NATIVE_HDMI:
      {
        /* native_hdmi true|exact  - beam-exact mirror (borders, overscan,
         *                           raster splits, race-the-beam drawing)
         * native_hdmi snapshot    - the old once-a-VBL copy
         * native_hdmi false       - off */
        const char *arg = parse_line + str_pos;
        while (*arg == ' ' || *arg == '\t')
          arg++;
        cfg->native_hdmi_snapshot = (strncasecmp(arg, "snap", 4) == 0);
        if (cfg->native_hdmi_snapshot || strncasecmp(arg, "exact", 5) == 0)
          cfg->native_hdmi = true;
        else
          cfg->native_hdmi = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] Native HDMI %s\n", !cfg->native_hdmi ? "disabled" :
                cfg->native_hdmi_snapshot ? "enabled (VBL snapshot)" : "enabled (beam-exact)");
        break;
      }

      case CONFITEM_HDMI_ONLY:
        cfg->hdmi_only = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] HDMI only %s%s\n", cfg->hdmi_only ? "enabled" : "disabled",
                cfg->hdmi_only ? " - the ST's own video output is not kept up to date" : "");
        break;

      case CONFITEM_PSVIDEL:
        /* Falcon Videl + SuperVidel, HDMI only (doc/PSVIDEL.md). Needs
         * PSVIDEL.PRG in AUTO to arm it; the 0xA0000000 video RAM window
         * needs a 32-bit bus (ttram or addr32). */
        cfg->psvidel = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] PSVIDEL (Falcon/SuperVidel on HDMI) %s\n",
                cfg->psvidel ? "enabled" : "disabled");
        break;

      case CONFITEM_FALCON_DSP:
        /* Falcon DSP56001 + sound matrix/DMA, audio on HDMI
         * (doc/FALCON-DSP.md). Armed by PSVIDEL.PRG like PSVIDEL. */
        cfg->falcon_dsp = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] Falcon DSP + sound %s\n",
                cfg->falcon_dsp ? "enabled" : "disabled");
        break;

      case CONFITEM_CPU_SPEED:
        /* `cpu_speed 8mhz | 16mhz`: pace the interpreter at that 68000
         * clock (the governor in cpu/events.cpp). No 32mhz: a Pi 4's
         * interpreter tops out near 20 MHz (governor, 23 Oct). JIT off only -
         * jit_glue.cpp says so and ignores it with the JIT on. `max` (or
         * no line) = unthrottled. Replaces m68k_speed and
         * cpu_clock_multiplier, which are still read below. */
        {
          const char *arg = parse_line + str_pos;
          int mhz = atoi(arg);
          if (!strncasecmp(arg, "max", 3))
            cfg->cpu_speed_khz = 0;
          else if (mhz == 8 || mhz == 16)
            cfg->cpu_speed_khz = mhz * 1000;
          else
            printf ("[CFG] cpu_speed '%s' not understood - use 8mhz or 16mhz\n", arg);
        }
        break;

      case CONFITEM_JIT_CACHE:
        cfg->jit_cache = get_size_kb(parse_line + str_pos);
        cfg->jit_cache_set = true;
        printf ("[CFG] JIT cache %dKB\n", cfg->jit_cache);
        break;

      case CONFITEM_NETWORK:
        cfg->network_enabled = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] Network %s\n", cfg->network_enabled ? "enabled" : "disabled");
        break;

      case CONFITEM_NETWORK_BACKEND:
        get_next_string(parse_line, cfg->network_backend, &str_pos, ' ');
        printf ("[CFG] Network backend %s\n", cfg->network_backend);
        break;

      case CONFITEM_NETWORK_TAP:
        get_next_string(parse_line, cfg->network_tap, &str_pos, ' ');
        printf ("[CFG] Network TAP %s\n", cfg->network_tap);
        break;

      case CONFITEM_NETWORK_BASE:
        cfg->network_base = get_int(parse_line + str_pos);
        printf ("[CFG] Network base 0x%06X\n", cfg->network_base);
        break;

      case CONFITEM_NETWORK_MAC:
        get_next_string(parse_line, cfg->network_mac, &str_pos, ' ');
        printf ("[CFG] Network MAC %s\n", cfg->network_mac);
        break;

      case CONFITEM_NETWORK_IRQ:
        cfg->network_irq_level = (uint8_t)get_int(parse_line + str_pos);
        printf ("[CFG] Network IRQ IPL%u\n", cfg->network_irq_level);
        break;

      case CONFITEM_NETWORK_HOST_IP:
        get_next_string(parse_line, cfg->network_host_ip, &str_pos, ' ');
        printf ("[CFG] Network host IP %s\n", cfg->network_host_ip);
        break;

      case CONFITEM_NETWORK_ATARI_IP:
        get_next_string(parse_line, cfg->network_atari_ip, &str_pos, ' ');
        printf ("[CFG] Network Atari IP %s\n", cfg->network_atari_ip);
        break;

      case CONFITEM_NETWORK_NETMASK:
        get_next_string(parse_line, cfg->network_netmask, &str_pos, ' ');
        printf ("[CFG] Network netmask %s\n", cfg->network_netmask);
        break;

      case CONFITEM_NETWORK_DEBUG:
        cfg->network_debug = get_bool_default_true(parse_line + str_pos);
        printf ("[CFG] Network debug %s\n", cfg->network_debug ? "enabled" : "disabled");
        break;

      case CONFITEM_HOSTFS:
        {
          char drive[8];
          char option[32];
          int idx;

          memset(drive, 0, sizeof(drive));
          memset(option, 0, sizeof(option));
          get_next_string(parse_line, drive, &str_pos, ' ');
          idx = drive[0] ? hostfs_drive_index(drive[0]) : -1;
          if (idx < 0) {
            printf ("[CFG] Invalid hostfs drive '%s' on line %d.\n", drive, cur_line);
            break;
          }

          while (parse_line[str_pos] == ' ' || parse_line[str_pos] == '\t')
            str_pos++;

          if (parse_line[str_pos] == '\0') {
            printf ("[CFG] Missing hostfs path for drive %c on line %d.\n",
                    (char)toupper((unsigned char)drive[0]), cur_line);
            break;
          }

          strncpy(cfg->hostfs[idx].path, parse_line + str_pos,
                  sizeof(cfg->hostfs[idx].path) - 1);
          cfg->hostfs[idx].path[sizeof(cfg->hostfs[idx].path) - 1] = '\0';
          trim_whitespace(cfg->hostfs[idx].path);

          char *last_space = strrchr(cfg->hostfs[idx].path, ' ');
          if (last_space) {
            strncpy(option, last_space + 1, sizeof(option) - 1);
            for (char *p = option; *p; p++)
              *p = (char)tolower((unsigned char)*p);
            if (strcmp(option, "readonly") == 0 || strcmp(option, "ro") == 0) {
              *last_space = '\0';
              trim_whitespace(cfg->hostfs[idx].path);
              cfg->hostfs[idx].readonly = true;
            } else if (strcmp(option, "readwrite") == 0 || strcmp(option, "rw") == 0) {
              *last_space = '\0';
              trim_whitespace(cfg->hostfs[idx].path);
              cfg->hostfs[idx].readonly = false;
            }
          }

          cfg->hostfs[idx].enabled = true;
          cfg->hostfs[idx].drive = (char)toupper((unsigned char)drive[0]);
          printf ("[CFG] HostFS %c: %s%s\n",
                  cfg->hostfs[idx].drive,
                  cfg->hostfs[idx].path,
                  cfg->hostfs[idx].readonly ? " readonly" : "");
        }
        break;

      case CONFITEM_STBOX_TOS:
        /* the whole remainder of the line: TOS images live in directories
         * with spaces in their names often enough (TOSEC...) that a
         * space-delimited token would silently truncate the path */
        while (parse_line[str_pos] == ' ' || parse_line[str_pos] == '\t')
          str_pos++;
        resolve_path(g_rom_path, parse_line + str_pos,
                     cfg->stbox_tos, sizeof cfg->stbox_tos);
        trim_whitespace(cfg->stbox_tos);
        printf ("[CFG] STBOX TOS %s\n", cfg->stbox_tos);
        break;

      case CONFITEM_STRAM_SIZE:
        /* PHYSICAL ST-RAM on the board ("1M", "2560" = KB for 2.5M).
         * Below 4MB the Pi-side ST-RAM aliases like the real banks so
         * TOS sizes the true amount - a 4MB model on a smaller board
         * puts the frame buffer outside physical DRAM and scrambles
         * the native display. */
        cfg->stram_size = (uint32_t)get_size_kb(parse_line + str_pos) * 1024u;
        printf ("[CFG] Physical ST-RAM %uKB\n", cfg->stram_size >> 10);
        break;

      case CONFITEM_FALCON_STRAM:
        /* Falcon ST-RAM: "14M" gives a Falcon the 14MB a real one can
         * have - the 4MB above the board's are Pi memory, ST-RAM to the
         * guest (Mxalloc mode 0 finds it). Only with `machine falcon`;
         * checked where the map is built (pistorm_natmem.cpp), since
         * `machine` may come later in the section. */
        cfg->falcon_stram = (uint32_t)get_size_kb(parse_line + str_pos) * 1024u;
        printf ("[CFG] Falcon ST-RAM %uKB\n", cfg->falcon_stram >> 10);
        break;

      case CONFITEM_STBOX_FLOPPY:
        /* The disk the box puts in drive A: when it starts, if STBOX.PRG
         * names none - e.g. a boot floppy with PSHOSTFS.PRG in AUTO. The
         * whole remainder of the line, a bare name under fdd_path as the
         * fdd lines resolve it. */
        while (parse_line[str_pos] == ' ' || parse_line[str_pos] == '\t')
          str_pos++;
        resolve_path(g_fdd_path, parse_line + str_pos,
                     cfg->stbox_floppy, sizeof cfg->stbox_floppy);
        trim_whitespace(cfg->stbox_floppy);
        printf ("[CFG] STBOX drive A: %s\n", cfg->stbox_floppy);
        break;

      case CONFITEM_STBOX_HOSTFS:
        {
          /* The machine's hostfs drives in the box too (for PSHOSTFS.PRG
           * in the box's AUTO folder): off, ro (read-only whatever the
           * hostfs line says) or rw (as the hostfs line says). */
          char arg[16];
          int p = 0;
          memset(arg, 0, sizeof(arg));
          get_next_string(parse_line + str_pos, arg, &p, ' ');
          if (!strcasecmp(arg, "ro") || !strcasecmp(arg, "readonly"))
            cfg->stbox_hostfs = 1;
          else if (!strcasecmp(arg, "rw") || !strcasecmp(arg, "readwrite") ||
                   !strcasecmp(arg, "true") || !strcasecmp(arg, "enabled"))
            cfg->stbox_hostfs = 2;
          else if (!strcasecmp(arg, "off") || !strcasecmp(arg, "false") ||
                   !strcasecmp(arg, "disabled") || !arg[0])
            cfg->stbox_hostfs = 0;
          else
            printf ("[CFG] stbox_hostfs: unknown value '%s' - expected off/ro/rw\n", arg);
          printf ("[CFG] STBOX hostfs %s\n",
                  cfg->stbox_hostfs == 2 ? "rw" : cfg->stbox_hostfs ? "ro" : "off");
        }
        break;

      case CONFITEM_STBOX_IDE0:
      case CONFITEM_STBOX_IDE1:
      case CONFITEM_STBOX_ACSI0:
      case CONFITEM_STBOX_ACSI1:
        {
          /* the box's own hard disks (stbox_disks.c): the IDE master /
           * slave at $F00000 and ACSI IDs 0/1 on its DMA port. A bare
           * name is under disk_path, as the hdd/acsi lines resolve it. */
          const int item = get_config_item_type (cur_cmd);
          const int ide = (item == CONFITEM_STBOX_IDE0 || item == CONFITEM_STBOX_IDE1);
          const int n = (item == CONFITEM_STBOX_IDE1 || item == CONFITEM_STBOX_ACSI1);
          char *dst = ide ? cfg->stbox_ide[n] : cfg->stbox_acsi[n];
          while (parse_line[str_pos] == ' ' || parse_line[str_pos] == '\t')
            str_pos++;
          resolve_path(g_disk_path, parse_line + str_pos, dst, 256);
          trim_whitespace(dst);
          printf ("[CFG] STBOX %s %d: %s\n", ide ? "IDE" : "ACSI", n, dst);
        }
        break;

      case CONFITEM_STBOX_CPU_SPEED:
        {
          /* the box's 68000: 8mhz (a real ST) or 16mhz - the emulator's
           * cpu_speed for the box; its bus, video and timers stay at 8 */
          char arg[16];
          int p = 0;
          memset(arg, 0, sizeof(arg));
          get_next_string(parse_line + str_pos, arg, &p, ' ');
          if (!strcasecmp(arg, "16mhz") || !strcmp(arg, "16"))
            cfg->stbox_16mhz = 1;
          else if (!strcasecmp(arg, "8mhz") || !strcmp(arg, "8") || !arg[0])
            cfg->stbox_16mhz = 0;
          else
            printf ("[CFG] stbox_cpu_speed: unknown value '%s' - expected 8mhz/16mhz\n", arg);
          printf ("[CFG] STBOX CPU %s\n", cfg->stbox_16mhz ? "16 MHz" : "8 MHz");
        }
        break;

      case CONFITEM_STBOX_PLANE:
        cfg->stbox_plane = get_int(parse_line + str_pos);
        printf ("[CFG] STBOX forced overlay plane %d\n", cfg->stbox_plane);
        break;

      case CONFITEM_STBOX_MACHINE:
        {
          /* Default machine for the sandbox: 'st' (plain ST, the default)
           * or 'ste' (blitter, DMA sound, STE shifter, joypad ports).
           * STBOX.PRG's 'st' / 'ste' argument overrides per launch. */
          char arg[16];
          int p = 0;
          memset(arg, 0, sizeof(arg));
          get_next_string(parse_line + str_pos, arg, &p, ' ');
          for (int i = 0; arg[i]; i++)
            arg[i] = (char)tolower((unsigned char)arg[i]);
          if (!strcmp(arg, "ste"))
            cfg->stbox_ste = true;
          else if (!strcmp(arg, "st") || !arg[0])
            cfg->stbox_ste = false;
          else
            printf ("[CFG] stbox_machine: unknown value '%s' - expected st/ste; "
                    "keeping %s\n", arg, cfg->stbox_ste ? "ste" : "st");
          printf ("[CFG] STBOX machine %s\n", cfg->stbox_ste ? "STE" : "ST");
        }
        break;

      case CONFITEM_NONE:
      default:
        /* The PSCTRL descriptor table is the second half of the key
         * namespace: every runtime tunable's name IS its .cfg key, so a
         * key added there needs no case here and no parser change. It
         * only warns if neither list knows the key. */
        if (!strcasecmp(cur_cmd, "jit_power")) {
          /* jit_power 0 is "JIT off" and it means it from boot: the
           * interpreter is chosen by jit_cpu_init() from cfg->jit, so
           * set that here. 1..8 is JIT on with that chain budget (the
           * budget itself is the PSCTRL tunable below). */
          cfg->jit = strtol(parse_line + str_pos, NULL, 0) != 0;
          printf ("[CFG] JIT %s (jit_power)\n", cfg->jit ? "enabled" : "disabled");
        }
        if (!strcasecmp(cur_cmd, "lmc"))
          cfg->lmc_set = true;          /* emulator.c: STE-class only */
        if (psctrl_settings_config_key(cur_cmd, parse_line + str_pos))
          break;
        /* `engine metal` and its metal_* keys belong to stboxmetal
         * (emulator.c starts it for such a build before this parser
         * runs); `engine emulator` is this program, the default. */
        if (!strcasecmp(cur_cmd, "engine") || !strncasecmp(cur_cmd, "metal_", 6))
          break;
        /* `stl_icon` (and any stl_*): STL's own, where its icon sits */
        if (!strncasecmp(cur_cmd, "stl_", 4))
          break;
        if (!strcasecmp(cur_cmd, "vga_render") ||
            !strcasecmp(cur_cmd, "loopcycles") ||
            !strcasecmp(cur_cmd, "rtc")) {
          /* Retired: parsed into the config and never read by anything
           * (the last two were marked deprecated years ago). Ignored
           * quietly so an old .cfg still loads. */
          if (!strcasecmp(cur_cmd, "rtc"))
            printf ("[CFG] rtc is retired - the IKBD clock answers with the Pi's time by itself (PISTORM_IKBD_CLOCK=0 turns that off); PISTORM.PRG in AUTO is no longer needed\n");
          else
            printf ("[CFG] %s is retired and does nothing - ignored\n", cur_cmd);
          break;
        }
        {
          /* Redundant: another key does the job now. Ignored, loudly, so
           * the line can be taken out of the file. */
          static const struct { const char *key, *by; } redundant[] = {
            { "jit",                  "jit_power (0 = off, 1-8 = on)" },
            { "m68k_speed",           "cpu_speed" },
            { "cpu_clock_multiplier", "cpu_speed" },
          };
          for (unsigned r = 0; r < sizeof redundant / sizeof redundant[0]; r++)
            if (!strcasecmp(cur_cmd, redundant[r].key)) {
              printf ("[CFG] *** `%s` on line %d is redundant - replaced by %s - "
                      "ignored, remove it ***\n", cur_cmd, cur_line, redundant[r].by);
              goto skip_line;
            }
        }
        printf ("[CFG] Unknown config item %s on line %d.\n", cur_cmd, cur_line);
        break;
    }

  skip_line:
    cur_line++;
  }

  if (acsi_n && acsi_enabled == 1) {
    extern int acsi_attach_at (int id, const char *path);
    g_main_acsi_n = 0;
    for (int i = 0; i < acsi_n; i++) {
      acsi_attach_at (acsi_id[i], acsi_img[i]);
      snprintf (g_main_acsi[g_main_acsi_n++], sizeof g_main_acsi[0], "%s", acsi_img[i]);
    }
  } else if (acsi_n)
    printf ("[CFG] ACSI: %d image line%s ignored - the section has no `acsi enabled`\n",
            acsi_n, acsi_n == 1 ? "" : "s");

  /* `machine falcon` is a 68030 and nothing else. Falcon TOS 4.0x
   * programs the 68030's own MMU (PMOVE) in its first instructions after
   * reset; a 68040/060 has no PMOVE, takes a line-F trap before any
   * vector is set and halts. Below a 68030 there is no 32-bit bus for
   * TT-RAM/PSVIDEL. Whatever order the cpu and machine lines came in,
   * the build boots as a 68030. */
  /* `machine ct60` is a 68060, whatever cpu line came with it */
  if (cfg->machine_set && cfg->ct60 && cfg->cpu_type != M68K_CPU_TYPE_68060 - 1) {
    printf ("[CFG] machine ct60: cpu 68060 (a CT60's processor)\n");
    cfg->cpu_type = M68K_CPU_TYPE_68060 - 1;
  }
  if (cfg->machine_set && (cfg->machine_kind == 3 || cfg->machine_kind == 4) && !cfg->ct60 &&
      cfg->cpu_type != M68K_CPU_TYPE_68030 - 1)
  {
    /* TT TOS 3.06 as well: PMOVE to the TC and TTRs right after reset */
    printf ("[CFG] machine %s: cpu %s not allowed - %s TOS needs a "
            "68030, forcing 68030\n",
            cfg->machine_kind == 4 ? "tt" : "falcon",
            (cfg->cpu_type + 1 >= 0 && cfg->cpu_type + 1 < M68K_CPU_TYPES)
              ? cpu_types[cfg->cpu_type + 1] : "?",
            cfg->machine_kind == 4 ? "TT" : "Falcon");
    cfg->cpu_type = M68K_CPU_TYPE_68030 - 1;
  }

  /* A TT always has its 68882, and TT TOS 3.06 needs it from the first
   * instructions: startup.S does FRESTORE before it has a vector table
   * (bios/startup.S, "#if TOSVERSION >= 0x306 FRESTORE(zero)"), so with
   * no FPU that is a line-F trap through an unset vector - a halt. */
  if (cfg->machine_set && cfg->machine_kind == 4 && !cfg->fpu)
  {
    printf ("[CFG] machine tt: FPU on - TT TOS 3.06 executes FRESTORE at "
            "reset and halts without one\n");
    cfg->fpu = true;
  }

  /* a TT's screen is the TT Shifter's on the PSVIDEL renderer (tt_hw.c),
   * and it has no Videl or DSP to arm */
  if (cfg->machine_set && cfg->machine_kind == 4 && (cfg->psvidel || cfg->falcon_dsp))
  {
    printf ("[CFG] machine tt: %s%s%s ignored - a TT has no Videl or DSP\n",
            cfg->psvidel ? "psvidel" : "", cfg->psvidel && cfg->falcon_dsp ? ", " : "",
            cfg->falcon_dsp ? "falcon_dsp" : "");
    cfg->psvidel = false;
    cfg->falcon_dsp = false;
  }

  if (cfg->cpu_type < M68K_CPU_TYPE_68020 - 1)
  {
    if (cfg->fpu)
      printf ("[CFG] FPU ignored: CPU does not support external FPU\n");
    cfg->fpu = false;

    if (cfg->ttram)
      printf ("[CFG] TT-RAM ignored: CPU is 24-bit only\n");
    cfg->ttram = false;
    cfg->ttram_size = 0;

    if (cfg->addr32)
      printf ("[CFG] 32-bit address space ignored: CPU is 24-bit only\n");
    cfg->addr32 = false;
  }
  else
  {
    if (cfg->fpu)
      printf ("[CFG] FPU enabled\n");

    if (cfg->ttram)
    {
      if (cfg->ttram_size == 0)
        cfg->ttram_size = 128u * SIZE_MEGA;
      /* Ceiling matches the natmem reserve (TT_RAM_SIZE in pistorm_natmem.cpp)
       * and the emulator.c clamp: 256MB. All three must agree. */
      if (cfg->ttram_size > 256u * SIZE_MEGA)
        cfg->ttram_size = 256u * SIZE_MEGA;
      cfg->addr32 = true;
      printf ("[CFG] TT-RAM enabled - %uMB\n", cfg->ttram_size >> 20);
    }

    if (cfg->addr32)
      printf ("[CFG] 32-bit address space enabled\n");
  }
  /*
  goto load_successful;

  load_failed:;
  if (cfg) {
    for (int i = 0; i < MAX_NUM_MAPPED_ITEMS; i++) {
      if (cfg->map_data[i])
        free(cfg->map_data[i]);
      cfg->map_data[i] = NULL;
    }
    free(cfg);
    cfg = NULL;
  }
  load_successful:;
  if (parse_line)
    free(parse_line);
*/
  return cfg;
}
