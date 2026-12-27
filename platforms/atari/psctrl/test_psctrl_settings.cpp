// SPDX-License-Identifier: MIT
//
// Host test for the PSCTRL settings surface. Builds psctrl_settings.cpp,
// psctrl_tunables.c and config_file_save.c against the stubs below and
// exercises them the way the accessory does - including parsing the
// PS_DESCRIBE record with the same byte offsets psctrl.c uses, which is
// the one place a silent disagreement between host and guest would show
// up as a dialog full of nonsense rather than as a compile error.
//
// It runs on the build machine, not the Pi, and needs nothing from SDL,
// libdrm or the JIT:
//
//   c++ -std=gnu++17 -Wall -D_GNU_SOURCE -I. -Iinclude -Igpio -Ithreaddep
//       -Isoftfloat -Ijit -o /tmp/pstest
//       platforms/atari/psctrl/test_psctrl_settings.cpp
//       platforms/atari/psctrl/psctrl_settings.cpp
//       platforms/atari/psctrl/psctrl_tunables.c
//       config_file/config_file_save.c
//   (all on one line; see tests/run-psctrl-test.sh)
//   /tmp/pstest
//
// Exit 0 = every check passed.

#include "sysconfig.h"
#include "sysdeps.h"
#include "options.h"

#include "platforms/atari/psctrl/psctrl.h"
#include "platforms/atari/psctrl/psctrl_settings.h"
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include "config_file/config_file.h"

#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ stubs --- */

struct uae_prefs currprefs, changed_prefs;
int pissoff_value = 0;
int config_changed = 0;

/* The real one sets SPCFLAG_MODE_CHANGE and the CPU loop re-derives
 * cpucycleunit. Here it just does what that eventually does to the
 * prefs, so the deferred multiplier can be checked end to end. */
void check_prefs_changed_cpu(void)
{
  if (!config_changed)
    return;
  currprefs.cpu_clock_multiplier = changed_prefs.cpu_clock_multiplier;
  config_changed = 0;
}

extern "C" void jit_request_cpu_exit(void) { }
extern "C" void psctrl_jit_flush_now(void) { }
extern "C" void pistorm_request_exit(int restart) { (void) restart; }
bool check_prefs_changed_comp(bool checkonly)
{
  if (!checkonly) {
    currprefs.cachesize = changed_prefs.cachesize;
    currprefs.compnf = changed_prefs.compnf;
    currprefs.comp_constjump = changed_prefs.comp_constjump;
    currprefs.compfpu = changed_prefs.compfpu;
    currprefs.cpu_clock_multiplier = changed_prefs.cpu_clock_multiplier;
  }
  return true;
}

extern "C" uint32_t psctrl_getint(uint32_t index)
{
  if (psctrl_settings_owns(index))
    return psctrl_settings_getint(index);
  return 0;
}

extern "C" int stbox_running(void) { return 0; }
extern "C" int stbox_disk_insert_path(const char *p) { (void)p; return 0; }
extern "C" void stbox_reset(void) {}
/* one hostfs drive, S: = /tmp, for the file selector's start folder */
extern "C" int psctrl_settings_config_key(const char *key, const char *value);
extern "C" int emulator_config_hostfs_drive(int i, const char **path, int *ro)
{
  if (i != 'S' - 'A') return 0;
  if (path) *path = "/tmp";
  if (ro) *ro = 0;
  return 1;
}
extern "C" const char *emulator_config_fdd_path(void) { return ""; }
extern "C" const char *emulator_config_rom_path(void) { return ""; }
extern "C" const char *psctrl_box_stbox_floppy(void);   /* psctrl_settings.cpp */
extern "C" const char *emulator_config_section(void) { return ""; }   /* config_file.c */
extern "C" int emulator_gemdos_to_host(const char *gem, char *out, size_t n) { (void)gem; (void)out; (void)n; return 0; }   /* atari_natfeat.cpp */
extern "C" void ym2149_settings_changed(void) { }
extern "C" void kbd_usb_mouse_cfg_changed(void) { }

/* a fake drive, enough for the floppy rows */
static char g_img[2][256] = { "", "" };
static int  g_wp[2] = { 0, 0 };
static int  g_pulsed[2] = { 0, 0 };

extern "C" int fdd_insert_disk(int d, const char *p, bool wp)
{
  if (d < 0 || d > 1) return -1;
  snprintf(g_img[d], sizeof(g_img[0]), "%s", p);
  g_wp[d] = wp;
  return 0;
}
extern "C" void fdd_eject_disk(int d)        { if (d >= 0 && d < 2) g_img[d][0] = 0; }
extern "C" void fdd_set_write_protect(int d, bool wp) { if (d >= 0 && d < 2) g_wp[d] = wp; }
extern "C" void fdd_pulse_media(int d)       { if (d >= 0 && d < 2) g_pulsed[d]++; }
extern "C" int  fdd_emulated(void)           { return 1; }
extern "C" void ide_hide_next_boot(void)     { }
extern "C" int  fdd_query(int d, char *path, int n, int *wp, int *busy)
{
  if (d < 0 || d > 1) return -1;
  if (wp) *wp = g_wp[d];
  if (busy) *busy = 0;
  if (path && n > 0) { strncpy(path, g_img[d], n - 1); path[n - 1] = 0; }
  return g_img[d][0] ? 1 : 0;
}

/* the config the settings code reads its boot shadow from */
static struct emulator_config g_cfg;
static char g_cfgpath[512];

const struct emulator_config *emulator_config_current(void) { return &g_cfg; }
extern "C" const char *emulator_config_path(void) { return g_cfgpath; }
int emulator_config_fps(void) { return g_cfg.fps ? g_cfg.fps : 25; }
static char g_diskpath[64];
extern "C" const char *emulator_config_disk_path(void) { return g_diskpath; }

/* guest memory: a plain buffer, which is what the NatFeat would write into */
static unsigned char g_guest[4096];

extern "C" void psctrl_guest_write(uint32_t addr, const void *src, uint32_t n)
{
  if (addr + n <= sizeof(g_guest))
    memcpy(g_guest + addr, src, n);
}

extern "C" void psctrl_guest_read(uint32_t addr, char *dst, uint32_t n)
{
  uint32_t i = 0;

  for (; i + 1 < n && addr + i < sizeof(g_guest); i++) {
    dst[i] = (char)g_guest[addr + i];
    if (!dst[i]) return;
  }
  dst[i] = 0;
}

/* ------------------------------------------------------------- test --- */

static int fails;

static void fail(const char *fmt, ...)
{
  va_list ap;

  fputs("FAIL ", stderr);
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  fails++;
}

/*
 * Exactly the offsets psctrl.c's parse_desc() uses - and the same
 * signedness. On the 68k a long is 32 bits, so the shift-and-or there
 * yields -1 for 0xFFFFFFFF all by itself; on a 64-bit host it yields
 * 4294967295 and every negative minimum (m68k_speed's -1 = "max") looks
 * like a colossal positive one. The cast is what makes this test the
 * same test the accessory runs.
 */
static long be32(const unsigned char *p)
{
  return (long)(int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                         ((uint32_t)p[2] << 8) | p[3]);
}
static int be16(const unsigned char *p) { return (p[0] << 8) | p[1]; }

struct row {
  char name[24], title[64], label[12][24];
  int tab, kind, klass, nenum, unit, flags;
  long min, max, step, value;
};

static int parse(int idx, struct row *r)
{
  long got = (long)psctrl_settings_call(PSCTRL_DESCRIBE, idx, 64,
                                        sizeof(g_guest) - 64, 0);
  const unsigned char *b = g_guest + 64;
  long off;
  int i;

  if (got <= 0)
    return 0;
  memset(r, 0, sizeof(*r));
  memcpy(r->name, b, 23);
  r->tab = b[24]; r->kind = b[25]; r->klass = b[26]; r->nenum = b[27];
  r->min = be32(b + 28); r->max = be32(b + 32); r->step = be32(b + 36);
  r->unit = be16(b + 40); r->flags = be16(b + 42); r->value = be32(b + 44);
  off = PS_DESC_FIXED;
  for (i = 0; i < r->nenum && off < got; i++) {
    snprintf(r->label[i], sizeof(r->label[0]), "%s", (const char *)b + off);
    off += (long)strlen((const char *)b + off) + 1;
  }
  if (off < got)
    snprintf(r->title, sizeof(r->title), "%s", (const char *)b + off);
  return 1;
}

int main(void)
{
  int n, i, ntab[PS_TAB_N];
  struct row r;

  /* a plausible machine */
  memset(&g_cfg, 0, sizeof(g_cfg));
  g_cfg.cpu_type = 4;            /* 68040: the parser stores enum - 1 */
  g_cfg.fpu = true;
  g_cfg.machine_set = true;
  g_cfg.machine_kind = 1;        /* ste */
  g_cfg.blitter = true;
  g_cfg.blitter_real = false;
  g_cfg.ttram = true;
  g_cfg.ttram_size = 128u * 1024u * 1024u;
  g_cfg.addr32 = true;
  g_cfg.stram_size = 4096u * 1024u;
  g_cfg.fps = 60;
  g_cfg.kbd_usb = true;
  g_cfg.kbd_grab = true;
  g_cfg.kbd_mode = 1;
  g_cfg.kbd_mouse_div = 2;
  g_cfg.jit_cache_set = true;
  g_cfg.jit_cache = 8192;
  snprintf(g_cfg.rom.rom_path, sizeof(g_cfg.rom.rom_path),
           "/home/pistorm/roms/tos206uk.img");
  currprefs.cachesize = changed_prefs.cachesize = 8192;
  currprefs.m68k_speed = -1;
  currprefs.compnf = currprefs.comp_constjump = true;
  psctrl_tunables_init();

  n = (int)psctrl_settings_call(PSCTRL_COUNT, 0, 0, 0, 0);
  printf("%d settings, settings API %u\n", n,
         psctrl_settings_call(PSCTRL_SETAPI, 0, 0, 0, 0));
  if (n < 40)
    fail("only %d settings - the table looks truncated", n);

  memset(ntab, 0, sizeof(ntab));

  /* --- every descriptor must survive the round trip -------------- */
  for (i = 0; i < n; i++) {
    if (!parse(i, &r)) {
      fail("DESCRIBE %d returned nothing", i);
      continue;
    }
    if (!r.name[0])       fail("setting %d has no name", i);
    if (!r.title[0])      fail("%s has no title", r.name);
    if (r.tab >= PS_TAB_N) fail("%s has tab %d", r.name, r.tab);
    if (r.kind > PS_K_INFO) fail("%s has kind %d", r.name, r.kind);
    if (r.klass > PS_C_RO)  fail("%s has class %d", r.name, r.klass);
    if (r.nenum > 12)     fail("%s has %d labels", r.name, r.nenum);
    ntab[r.tab]++;

    /* an enum's labels must all be there and non-empty - a missing one
     * is a radio with no caption and is invisible on screen */
    if (r.kind == PS_K_ENUM || r.kind == PS_K_BOOL) {
      int k;

      if (r.nenum < 2)
        fail("%s is an enum with %d labels", r.name, r.nenum);
      for (k = 0; k < r.nenum; k++)
        if (!r.label[k][0])
          fail("%s label %d is empty", r.name, k);
      if (r.max != r.nenum - 1)
        fail("%s: max %ld but %d labels", r.name, r.max, r.nenum);
    }
    if (r.kind == PS_K_INT && r.max <= r.min)
      fail("%s: empty range %ld..%ld", r.name, r.min, r.max);

    /* PS_GETINT on the settings index must agree with DESCRIBE */
    if (r.kind != PS_K_STR && r.kind != PS_K_ACTION) {
      long v = (long)(int32_t)psctrl_settings_getint(PS_SET_BASE + i);

      if (v != r.value)
        fail("%s: DESCRIBE says %ld, GETINT says %ld", r.name, r.value, v);
    }
  }
  for (i = 0; i < PS_TAB_N; i++) {
    printf("  tab %d: %d rows\n", i, ntab[i]);
    if (!ntab[i])
      fail("tab %d is empty", i);
  }

  /*
   * --- a boot row must show what the CONFIG SAYS ------------------
   *
   * Not the label one either side of it. This is worth its own check
   * because the enums here are indices into two different tables -
   * cpu_type is the M68K_CPU_TYPE_* enum minus one, the dialog wants a
   * plain 0..5, and the cfg writer wants the enum back - and an
   * off-by-one in any of the three is invisible except as a machine
   * quietly reporting the wrong CPU. Which is exactly what happened:
   * a 68040 read as 68030 on hardware.
   */
  {
    static const struct { const char *key, *want; } expect[] = {
      { "cpu",     "68040" },     /* g_cfg.cpu_type = 4 */
      { "machine", "ste"   },     /* machine_kind = 1   */
      { "blitter", "emulated" },  /* blitter && !real   */
      { "ttram",   "128M"  },     /* 128 MB             */
    };
    unsigned k;

    for (k = 0; k < sizeof(expect) / sizeof(expect[0]); k++) {
      int found = 0;

      for (i = 0; i < n; i++) {
        parse(i, &r);
        if (strcmp(r.name, expect[k].key))
          continue;
        found = 1;
        if (r.value < 0 || r.value >= r.nenum)
          fail("%s: value %ld is outside its %d labels",
               r.name, r.value, r.nenum);
        else if (strcmp(r.label[r.value], expect[k].want))
          fail("%s reads '%s', the config says '%s'",
               r.name, r.label[r.value], expect[k].want);
        break;
      }
      if (!found)
        fail("no %s row in the table", expect[k].key);
    }
  }

  /*
   * --- the three classes answer differently -----------------------
   *
   * From here on the table is MUTATED, so anything that checks a value
   * against the config has to have run above this point. The first
   * version of the check above sat below it and failed because this
   * block had already set `machine` to st.
   */
  {
    int live = -1, defer = -1, boot = -1;

    for (i = 0; i < n; i++) {
      parse(i, &r);
      if (live < 0 && r.klass == PS_C_LIVE && r.kind == PS_K_INT) live = i;
      if (defer < 0 && r.klass == PS_C_DEFER && r.kind == PS_K_ENUM) defer = i;
      if (boot < 0 && r.klass == PS_C_BOOT && r.kind == PS_K_ENUM) boot = i;
    }
    if (live >= 0) {
      long mid;

      parse(live, &r);
      mid = r.min + (r.max - r.min) / 2;
      if ((int)psctrl_settings_call(PSCTRL_SETINT, live, mid, 0, 0) != PS_R_OK)
        fail("%s: a live setting did not answer OK", r.name);
      if ((long)(int32_t)psctrl_settings_getint(PS_SET_BASE + live) != mid)
        fail("%s: a live setting did not take", r.name);
      /* and out of range is refused, not clamped silently */
      if ((int)psctrl_settings_call(PSCTRL_SETINT, live, r.max + 1000, 0, 0)
          != PS_R_REJECT)
        fail("%s: an out-of-range value was not refused", r.name);
    }
    if (defer >= 0) {
      if ((int)psctrl_settings_call(PSCTRL_SETINT, defer, 1, 0, 0) != PS_R_DEFER)
        fail("a deferred setting did not answer DEFER");
      if (!psctrl_pending_armed)
        fail("a deferred setting did not arm the boundary hook");
      psctrl_apply_pending();
      if (psctrl_pending_armed)
        fail("apply_pending did not disarm");
    }
    if (boot >= 0) {
      if ((int)psctrl_settings_call(PSCTRL_SETINT, boot, 0, 0, 0) != PS_R_RESTART)
        fail("a boot setting did not answer RESTART");
    }

    /*
     * jit_power is one control with two classes, and that is the whole
     * reason the dialog cannot be trusted to know: 1..8 is a store to
     * pissoff_value, but 0 means cachesize = 0, which means
     * alloc_cache(), which cannot happen inside a translated block. The
     * handler has to upgrade it to deferred on its own.
     */
    for (i = 0; i < n; i++) {
      parse(i, &r);
      if (strcmp(r.name, "jit_power"))
        continue;
      if ((int)psctrl_settings_call(PSCTRL_SETINT, i, 4, 0, 0) != PS_R_OK)
        fail("jit_power 4 was not applied live");
      if ((int)psctrl_settings_call(PSCTRL_SETINT, i, 8, 0, 0) != PS_R_OK
          || pst_pissoff_mult != 32768)
        fail("jit_power 8 was not applied live as 32768");
      if ((int)psctrl_settings_call(PSCTRL_SETINT, i, 9, 0, 0) != PS_R_REJECT)
        fail("jit_power 9 was not rejected");
      if ((int)psctrl_settings_call(PSCTRL_SETINT, i, 0, 0, 0) != PS_R_DEFER)
        fail("jit_power 0 (JIT off) was not deferred");
      psctrl_apply_pending();
      if (currprefs.cachesize != 0)
        fail("jit_power 0 did not turn the cache off at the boundary");
      /* and back on again */
      if ((int)psctrl_settings_call(PSCTRL_SETINT, i, 3, 0, 0) != PS_R_DEFER)
        fail("jit_power back on was not deferred");
      psctrl_apply_pending();
      if (currprefs.cachesize == 0)
        fail("jit_power could not be turned back on");
      break;
    }

    /* m68k_speed and cpu_clock_multiplier were replaced by the .cfg
     * key cpu_speed (setup page only): PSCTRL no longer offers them */
    for (i = 0; i < n; i++) {
      parse(i, &r);
      if (!strcmp(r.name, "m68k_speed") || !strcmp(r.name, "cpu_clock_multiplier"))
        fail("%s is still a PSCTRL setting", r.name);
      break;
    }
  }

  /* --- strings ---------------------------------------------------- */
  for (i = 0; i < n; i++) {
    parse(i, &r);
    if (r.kind != PS_K_STR)
      continue;
    psctrl_settings_call(PSCTRL_GETSTR, i, 64, 256, 0);
    if (!strcmp(r.name, "rom") &&
        !strstr((const char *)g_guest + 64, "tos206uk"))
      fail("rom GETSTR gave '%s'", (const char *)g_guest + 64);
    if (!strcmp(r.name, "floppy_a")) {
      snprintf((char *)g_guest + 512, 64, "%s", "/tmp/disk1.st");
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, i, 512, 0, 0) != PS_R_OK)
        fail("inserting a floppy was refused");
      if (!g_pulsed[0])
        fail("inserting a floppy did not pulse the media change");
    }
    /* the box's start disk: a host path is kept (box class, read back
     * on GETSTR, rendered on save); a bare name the box could not open
     * is refused rather than stored */
    if (!strcmp(r.name, "stbox_floppy")) {
      snprintf((char *)g_guest + 512, 64, "%s", "BARE.ST");
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, i, 512, 0, 0) != PS_R_REJECT)
        fail("stbox_floppy took a bare name");
      snprintf((char *)g_guest + 512, 64, "%s", "/tmp/boot.st");
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, i, 512, 0, 0) != PS_R_BOXBOOT)
        fail("stbox_floppy: a host path was not box class");
      psctrl_settings_call(PSCTRL_GETSTR, i, 64, 256, 0);
      if (strcmp((const char *)g_guest + 64, "/tmp/boot.st"))
        fail("stbox_floppy GETSTR gave '%s'", (const char *)g_guest + 64);
      if (!psctrl_box_stbox_floppy() || strcmp(psctrl_box_stbox_floppy(), "/tmp/boot.st"))
        fail("psctrl_box_stbox_floppy() does not see the new disk");
    }
  }

  /* --- games_path: PSGAMES's folder, kept outside the machine config
   * (parsed and rendered by name) and read back as the guest sees it */
  {
    char dir[128], file[160], want[160], line[512], cfg[128];
    int gi = -1, saw = 0;
    FILE *f;

    for (i = 0; i < n; i++) {
      parse(i, &r);
      if (!strcmp(r.name, "games_path"))
        gi = i;
    }
    if (gi < 0)
      fail("no games_path row");
    else {
      parse(gi, &r);
      if (r.kind != PS_K_STR || r.tab != PS_TAB_STBOX || r.klass != PS_C_LIVE)
        fail("games_path: not a live string on the ST Box tab");
      snprintf(dir, sizeof dir, "/tmp/psgames test %d", (int)getpid());
      mkdir(dir, 0755);
      snprintf(file, sizeof file, "%s/Turrican II (1991).st", dir);
      f = fopen(file, "w");
      if (f) fclose(f);

      psctrl_settings_call(PSCTRL_GETSTR, gi, 64, 256, 0);
      if (strcmp((const char *)g_guest + 64, "(none)"))
        fail("games_path unset reads '%s'", (const char *)g_guest + 64);

      snprintf((char *)g_guest + 512, 160, "%s", "GAMES");
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, gi, 512, 0, 0) != PS_R_REJECT)
        fail("games_path took a bare name");
      snprintf((char *)g_guest + 512, 160, "%s", "/tmp/no such folder/x");
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, gi, 512, 0, 0) != PS_R_REJECT)
        fail("games_path took a folder that is not there");

      /* a game picked in the selector: its folder is what is kept */
      snprintf((char *)g_guest + 512, 160, "%s", file);
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, gi, 512, 0, 0) != PS_R_OK)
        fail("games_path refused a game in a real folder");
      snprintf(want, sizeof want, "S:\\psgames test %d\\", (int)getpid());
      psctrl_settings_call(PSCTRL_GETSTR, gi, 64, 256, 0);
      if (strcmp((const char *)g_guest + 64, want))
        fail("games_path GETSTR gave '%s', not '%s'", (const char *)g_guest + 64, want);
      if ((int)psctrl_settings_call(PSCTRL_LIST, 3, gi, 64, 256) <= 0 ||
          strcmp((const char *)g_guest + 64, want))
        fail("games_path: the selector does not open in the folder ('%s')",
             (const char *)g_guest + 64);

      /* saved as the host folder, once */
      snprintf(cfg, sizeof cfg, "/tmp/psgames-test-%d.cfg", (int)getpid());
      snprintf(g_cfgpath, sizeof(g_cfgpath), "%s", cfg);
      f = fopen(cfg, "w");
      fprintf(f, "machine ste\ngames_path /old/one\n");
      fclose(f);
      if ((int)psctrl_settings_call(PSCTRL_SAVE, 0, 0, 0, 0) != PS_R_OK)
        fail("SAVE with games_path failed");
      snprintf(want, sizeof want, "games_path %s\n", dir);
      f = fopen(cfg, "r");
      while (f && fgets(line, sizeof line, f)) {
        if (!strncmp(line, "games_path", 10)) {
          saw++;
          if (strcmp(line, want))
            fail("games_path written as '%s'", line);
        }
      }
      if (f) fclose(f);
      if (saw != 1)
        fail("games_path written %d times", saw);

      /* read back from a .cfg line: the whole rest of it, spaces kept */
      snprintf(line, sizeof line, "  %s/  \r\n", dir);
      if (!psctrl_settings_config_key("games_path", line))
        fail("the .cfg loader does not take games_path");
      psctrl_settings_call(PSCTRL_GETSTR, gi, 64, 256, 0);
      snprintf(want, sizeof want, "S:\\psgames test %d\\", (int)getpid());
      if (strcmp((const char *)g_guest + 64, want))
        fail("games_path from the .cfg reads '%s'", (const char *)g_guest + 64);

      /* cleared: the line goes */
      snprintf((char *)g_guest + 512, 160, "%s", "");
      if ((int)psctrl_settings_call(PSCTRL_SETSTR, gi, 512, 0, 0) != PS_R_OK)
        fail("clearing games_path was refused");
      psctrl_settings_call(PSCTRL_SAVE, 0, 0, 0, 0);
      saw = 0;
      f = fopen(cfg, "r");
      while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "games_path", 10))
          saw++;
      if (f) fclose(f);
      if (saw)
        fail("a cleared games_path left its line");

      unlink(cfg);
      snprintf(line, sizeof line, "%s.bak", cfg);
      unlink(line);
      unlink(file);
      rmdir(dir);
    }
  }

  /* --- the config writer keeps the file --------------------------- */
  {
    FILE *f;
    char line[512];
    int saw_comment = 0, saw_unknown = 0, saw_cpu = 0, saw_debug = 0, nmach = 0;
    int saw_boxfd = 0, saw_boxfs = 0, saw_boxmhz = 0;

    snprintf(g_cfgpath, sizeof(g_cfgpath), "/tmp/psctrl-test-%d.cfg",
             (int)getpid());
    f = fopen(g_cfgpath, "w");
    fprintf(f, "# a comment that must survive\n");
    fprintf(f, "machine ste\n");
    fprintf(f, "cpu 68000\n");
    fprintf(f, "something_we_do_not_manage 42\n");
    fprintf(f, "\n# and a trailing one\n");
    fclose(f);

    if ((int)psctrl_settings_call(PSCTRL_SAVE, 0, 0, 0, 0) != PS_R_OK)
      fail("SAVE failed");

    f = fopen(g_cfgpath, "r");
    if (!f)
      fail("the config vanished");
    else {
      while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "a comment that must survive")) saw_comment++;
        if (strstr(line, "something_we_do_not_manage 42")) saw_unknown++;
        if (!strncmp(line, "cpu ", 4)) saw_cpu++;
        if (!strncmp(line, "machine ", 8)) nmach++;
        if (!strncmp(line, "debug", 5)) saw_debug++;
        if (!strcmp(line, "stbox_floppy /tmp/boot.st\n")) saw_boxfd++;
        if (!strncmp(line, "stbox_hostfs ", 13)) saw_boxfs++;
        if (!strncmp(line, "stbox_cpu_speed ", 16)) saw_boxmhz++;
      }
      fclose(f);
    }
    if (!saw_comment) fail("the writer dropped a comment");
    if (!saw_unknown) fail("the writer dropped a key it does not manage");
    if (saw_cpu != 1)  fail("cpu appears %d times", saw_cpu);
    if (nmach != 1)    fail("machine appears %d times", nmach);
    if (!saw_debug)    fail("no debug line was written");
    if (saw_boxfd != 1) fail("stbox_floppy written %d times", saw_boxfd);
    if (saw_boxfs != 1) fail("stbox_hostfs written %d times", saw_boxfs);
    if (saw_boxmhz != 1) fail("stbox_cpu_speed written %d times", saw_boxmhz);

    /* the original is kept */
    {
      char bak[600];

      snprintf(bak, sizeof(bak), "%s.bak", g_cfgpath);
      f = fopen(bak, "r");
      if (!f)
        fail("no .bak was left behind");
      else
        fclose(f);
      remove(bak);
    }

    /* --- one line per managed key, whatever the file had -----------
     *
     * A doubled key is not a setting, it is a question of which copy
     * the parser saw last. The writer keeps the first and drops the
     * rest; keys it does not manage (hdd, hostfs) may repeat by design
     * and are left alone. And a boot item that lives in a tunable
     * (audio_frames) must be written at all - it was not. */
    {
      int nstram = 0, nhdd = 0, nframes = 0, frames_idx = -1;
      char bak[600];

      for (i = 0; i < n; i++)
        if (parse(i, &r) && !strcmp(r.name, "audio_frames"))
          frames_idx = i;
      f = fopen(g_cfgpath, "w");
      fprintf(f, "stram_size 4M\nhdd a.img\nhdd b.img\nstram_size 1M\n");
      fclose(f);
      if (frames_idx < 0)
        fail("no audio_frames item");
      else if ((int)psctrl_settings_call(PSCTRL_SETINT, frames_idx, 3, 0, 0) != PS_R_RESTART)
        fail("audio_frames 3 was refused");
      if ((int)psctrl_settings_call(PSCTRL_SAVE, 0, 0, 0, 0) != PS_R_OK)
        fail("SAVE failed");
      f = fopen(g_cfgpath, "r");
      while (f && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "stram_size ", 11)) nstram++;
        if (!strncmp(line, "hdd ", 4))         nhdd++;
        if (!strcmp(line, "audio_frames 4096\n")) nframes++;
      }
      if (f) fclose(f);
      if (nstram != 1) fail("stram_size appears %d times after a save", nstram);
      if (nhdd != 2)   fail("hdd lines: %d, expected both kept", nhdd);
      if (!nframes)    fail("audio_frames 4096 was set and saved, but the file does not say so");
      snprintf(bak, sizeof(bak), "%s.bak", g_cfgpath);
      remove(bak);
    }

    /* --- EVERY accepted change is saved --------------------------------
     *
     * The rule the field asked for: change a thing in the dialog, Save,
     * and the file says so - whatever class the thing is, wherever its
     * value happens to live (boot shadow, currprefs, a tunable). Each
     * settable item is moved to a different valid value and the file
     * must change; jit_cache, fps and the three JIT switches were all
     * silently not saved before this check existed.
     *
     * Not config, by design: the floppy write-protect toggles (media).
     * hostfs_debug 'off' and 'follow cfg' both render as absent. */
    for (i = 0; i < n; i++) {
      long v, rc, sz0, sz1;
      unsigned long h0 = 0, h1 = 0;
      int c;

      if (!parse(i, &r))
        continue;
      if (r.kind == PS_K_STR || r.kind == PS_K_INFO || r.kind == PS_K_ACTION)
        continue;
      if (!strcmp(r.name, "floppy_a_wp") || !strcmp(r.name, "floppy_b_wp") ||
          !strcmp(r.name, "hostfs_debug"))
        continue;
      if (r.kind == PS_K_BOOL)      v = !r.value;
      else if (r.kind == PS_K_ENUM) v = (r.value + 1) % r.nenum;
      else                          v = (r.value == r.max) ? r.min : r.max;

      psctrl_settings_call(PSCTRL_SAVE, 0, 0, 0, 0);
      f = fopen(g_cfgpath, "r"); sz0 = 0; h0 = 5381;
      while (f && (c = fgetc(f)) != EOF) { h0 = (h0 * 33) ^ (unsigned)c; sz0++; }
      if (f) fclose(f);

      rc = (long)psctrl_settings_call(PSCTRL_SETINT, i, (uint32_t)v, 0, 0);
      if (rc != PS_R_OK && rc != PS_R_RESTART && rc != PS_R_DEFER &&
          rc != PS_R_BOXBOOT) {
        fail("%s: %ld -> %ld refused (%ld)", r.name, r.value, v, rc);
        continue;
      }
      if (rc == PS_R_DEFER)
        psctrl_apply_pending();

      psctrl_settings_call(PSCTRL_SAVE, 0, 0, 0, 0);
      f = fopen(g_cfgpath, "r"); sz1 = 0; h1 = 5381;
      while (f && (c = fgetc(f)) != EOF) { h1 = (h1 * 33) ^ (unsigned)c; sz1++; }
      if (f) fclose(f);
      if (sz0 == sz1 && h0 == h1)
        fail("%s: changed %ld -> %ld and saved, but the .cfg did not change", r.name, r.value, v);
    }
    {
      char bak[600];
      snprintf(bak, sizeof(bak), "%s.bak", g_cfgpath);
      remove(bak);
    }
    remove(g_cfgpath);
  }

  /* PS_LIST_DIR: real long names, folders first, images only */
  {
    char dir[] = "/tmp/pslistXXXXXX";
    const char *mk[] = {
      "Shadow of the Beast (1990)(Psygnosis)(Disk 1 of 2)[cr Replicants][t +2][a].st",
      "b.MSA", "c.img", "notes.txt", ".hidden.st" };
    char path[600], buf[256];
    long n, k;

    if (!mkdtemp(dir)) { fail("list: mkdtemp"); }
    else {
      for (k = 0; k < 5; k++) {
        snprintf(path, sizeof path, "%s/%s", dir, mk[k]);
        FILE *f = fopen(path, "w"); if (f) fclose(f);
      }
      snprintf(path, sizeof path, "%s/games", dir);
      mkdir(path, 0755);

      memset(g_guest, 0, sizeof g_guest);
      memcpy(g_guest + 100, dir, strlen(dir) + 1);
      n = (long)(int32_t)psctrl_settings_call(PSCTRL_LIST, 1, (uint32_t)-1, 100, 0);
      if (n != 4)
        fail("list: %ld entries, wanted 4 (games/ + 3 images)", n);
      const char *want[] = { "games/", "b.MSA", "c.img", mk[0] };
      for (k = 0; k < 4 && k < n; k++) {
        psctrl_settings_call(PSCTRL_LIST, 1, (uint32_t)k, 1000, 256);
        memcpy(buf, g_guest + 1000, 256); buf[255] = 0;
        if (strcmp(buf, want[k]))
          fail("list: entry %ld is '%s', wanted '%s'", k, buf, want[k]);
      }
      psctrl_settings_call(PSCTRL_LIST, 1, (uint32_t)-2, 1000, 256);
      if (strcmp((char *)g_guest + 1000, dir))
        fail("list: folder '%s', wanted '%s'", (char *)g_guest + 1000, dir);
      /* a short buffer is cut and still terminated */
      psctrl_settings_call(PSCTRL_LIST, 1, 3, 2000, 8);
      if (strlen((char *)g_guest + 2000) != 7)
        fail("list: short buffer not cut to 7");
      snprintf(path, sizeof path, "rm -rf '%s'", dir);
      if (system(path)) {}
    }
  }

  /* the box's hard disks: the GEM file selector picks them (PS_LIST
   * kind 3 = where it opens, as a GEMDOS path on a hostfs drive); a host
   * path is stored (box class), a bare name is under disk_path, a name
   * not there is refused, "" clears */
  {
    char dir[] = "/tmp/psdiskXXXXXX";
    char path[600];
    long k, row = -1;

    if (!mkdtemp(dir)) { fail("disks: mkdtemp"); }
    else {
      snprintf(g_diskpath, sizeof g_diskpath, "%s", dir);
      snprintf(path, sizeof path, "%s/Apj.img", dir);
      { FILE *f = fopen(path, "w"); if (f) fclose(f); }
      for (k = 0; k < (long)psctrl_settings_call(PSCTRL_COUNT, 0, 0, 0, 0); k++) {
        struct row rr;
        if (parse((int)k, &rr) && !strcmp(rr.name, "stbox_acsi1")) row = k;
      }
      if (row < 0) fail("disks: no stbox_acsi1 row");
      else {
        char want[600];
        /* nothing chosen: opens in disk_path, S:\psdiskXXXXXX\ */
        memset(g_guest + 1000, 0, 256);
        if ((long)(int32_t)psctrl_settings_call(PSCTRL_LIST, 3, (uint32_t)row, 1000, 256) <= 0)
          fail("disks: no start folder");
        snprintf(want, sizeof want, "S:\\%s\\", dir + 5);
        if (strcmp((char *)g_guest + 1000, want))
          fail("disks: start folder '%s', wanted '%s'", (char *)g_guest + 1000, want);
        snprintf((char *)g_guest + 512, 64, "%s", "Apj.img");
        if ((int)psctrl_settings_call(PSCTRL_SETSTR, (uint32_t)row, 512, 0, 0) != PS_R_BOXBOOT)
          fail("disks: an image there was not box class");
        psctrl_settings_call(PSCTRL_GETSTR, (uint32_t)row, 64, 256, 0);
        if (strcmp((const char *)g_guest + 64, path))
          fail("disks: GETSTR gave '%s'", (const char *)g_guest + 64);
        snprintf((char *)g_guest + 512, 64, "%s", "gone.img");
        if ((int)psctrl_settings_call(PSCTRL_SETSTR, (uint32_t)row, 512, 0, 0) != PS_R_REJECT)
          fail("disks: a missing image was taken");
        snprintf((char *)g_guest + 512, 64, "%s", "");
        psctrl_settings_call(PSCTRL_SETSTR, (uint32_t)row, 512, 0, 0);
        psctrl_settings_call(PSCTRL_GETSTR, (uint32_t)row, 64, 256, 0);
        if (strcmp((const char *)g_guest + 64, "(none)"))
          fail("disks: an empty pick did not clear");
      }
      snprintf(path, sizeof path, "rm -rf '%s'", dir);
      if (system(path)) {}
    }
  }

  printf(fails ? "%d CHECK(S) FAILED\n" : "all checks passed\n", fails);
  return fails ? 1 : 0;
}
