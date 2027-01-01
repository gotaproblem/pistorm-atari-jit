// SPDX-License-Identifier: MIT
//
// pistorm_natmem.cpp — single-array guest memory map for the Amiberry ARM64 JIT
// on pistorm-atari. Replaces Amiberry's shm/natmem allocator with one flat mmap
// reservation that we own, and wires the per-64KB bank table so that:
//
//   * RAM/ROM/TT-RAM are DIRECT-mapped  -> JIT bangs [x27 + addr], full speed
//   * I/O (HW regs, IDE) are HANDLER-routed -> ps_* over the bus, never banged
//   * ST-RAM reads are direct; writes can be write-through or cached + SMC-invalidate
//
// Verified against BlitterStudio/amiberry master: natmem_offset (uae_u8*),
// addrbank{lget..bput,baseaddr,flags,jit_read_flag,jit_write_flag,lgeti,wgeti},
// mem_banks[]/baseaddr[] (bankindex = addr>>16), invalidate_block/cache_invalidate,
// do_get_mem_*/do_put_mem_*.
//
// Symbols to confirm against YOUR live tree (/home/pistorm/pistorm-atari-jit/):
//   - `fc` declaration/type (set by ps_protocol before a bus cycle)
//   - S_READ / S_WRITE values (memory.h)
//   - the one-line hook in compile_block() that calls pistorm_mark_code()

#include "platforms/atari/falcon/ct60_card.h"
#include "sysconfig.h"
#include "sysdeps.h"
#include "pistorm_hugepage.h"
#include "options.h"
#include "memory.h"
#include "newcpu.h"
#include "mmu_jit.h"
#include "jit/compemu.h"
#include "platforms/atari/et4000/et4000.h"
#include "config_file/config_file.h"
#include <sys/mman.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include <time.h>
#include "platforms/atari/audio/dmasnd.h"
#include "platforms/atari/mfp_hub.h"
#include "platforms/atari/audio/ym2149.h"
#include "platforms/atari/st_blitter.h"
#include "platforms/atari/kbd_usb.h"
#include "platforms/atari/ikbd_clock.h"
#include "platforms/atari/joy_usb.h"
#include "platforms/atari/psvidel/psvidel.h"
#include "platforms/atari/falcon/falcon.h"
#include "platforms/atari/falcon/falcon_tos.h"
#include "platforms/atari/tt/tt_hw.h"

extern "C"
{
    extern volatile uint8_t fc; // CONFIRM type/name in your tree

    unsigned int m68k_read_memory_8(unsigned int address);
    unsigned int m68k_read_memory_16(unsigned int address);
    unsigned int m68k_read_memory_32(unsigned int address);
    void m68k_write_memory_8(unsigned int address, unsigned int value);
    void m68k_write_memory_16(unsigned int address, unsigned int value);
    void m68k_write_memory_32(unsigned int address, unsigned int value);

    uint8_t ps_read_8(uint32_t address);
    uint16_t ps_read_16(uint32_t address);
    uint32_t ps_read_32(uint32_t address);

    void ps_write_8(uint32_t address, uint16_t data);
    void ps_write_16(uint32_t address, uint16_t data);
    void ps_write_32(uint32_t address, uint32_t data);
#include "platforms/atari/stram_wb.h"   /* PISTORM_WRBEHIND */
#include "platforms/atari/setup/shifter_setup.h"   /* ss_memconf */

    uint8_t et4000_io_read8(ET4000State *, uint32_t);
    uint16_t et4000_io_read16(ET4000State *, uint32_t);
    int et4000_io_write8(ET4000State *, uint32_t, uint8_t);
    int et4000_io_write16(ET4000State *, uint32_t, uint16_t);
    int et4000_io_write32(ET4000State *, uint32_t, uint32_t);

    uint8_t et4000_vram_read8(ET4000State *, uint32_t);
    uint16_t et4000_vram_read16(ET4000State *, uint32_t);
    uint32_t et4000_vram_read32(ET4000State *, uint32_t);
    void et4000_vram_write8(ET4000State *, uint32_t, uint8_t);
    void et4000_vram_write16(ET4000State *, uint32_t, uint16_t);
    void et4000_vram_write32(ET4000State *, uint32_t, uint32_t);

    uint8_t et4000_engine_io_read(uint16_t port);
    void et4000_engine_io_write(uint16_t port, uint8_t val);

    uint8_t et4000_engine_vram_read8(uint32_t off);
    uint16_t et4000_engine_vram_read16(uint32_t off);
    uint32_t et4000_engine_vram_read32(uint32_t off);
    void et4000_engine_vram_write8(uint32_t off, uint8_t v);
    void et4000_engine_vram_write16(uint32_t off, uint16_t v);
    void et4000_engine_vram_write32(uint32_t off, uint32_t v);
    int et4000_engine_direct_vram_ok(void);
}

#ifndef ATARI_VGA_BANK_PROFILE
#define ATARI_VGA_BANK_PROFILE 0
#endif
#define ATARI_BLITTER_TRACE 0
#define ATARI_ACIA_TRACE 1     /* runtime-gated on `debug ikbd` - see acia_trace_enabled() */

#if ATARI_VGA_BANK_PROFILE
typedef struct {
    uint64_t calls;
    uint64_t bytes;
    uint64_t total_ns;
    uint64_t max_ns;
} pistorm_vga_prof_counter_t;

enum {
    VGA_BANK_PROF_VRAM_RD_DIRECT,
    VGA_BANK_PROF_VRAM_WR_DIRECT,
    VGA_BANK_PROF_VRAM_RD_ENGINE,
    VGA_BANK_PROF_VRAM_WR_ENGINE,
    VGA_BANK_PROF_IO_RD,
    VGA_BANK_PROF_IO_WR,
    VGA_BANK_PROF_COUNT
};

static pistorm_vga_prof_counter_t vga_bank_prof[VGA_BANK_PROF_COUNT];
static uint64_t vga_bank_prof_window_start_ns;
static uint64_t vga_bank_prof_next_print_ns;
static double vga_bank_prof_peak_read_mb_s;
static double vga_bank_prof_peak_write_mb_s;

static int vga_bank_profile_enabled(void)
{
    return 1;
}

static uint64_t vga_bank_profile_now_ns(void)
{
    struct timespec ts;
#ifdef CLOCK_MONOTONIC_RAW
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void vga_bank_profile_init_window(uint64_t now)
{
    if (vga_bank_prof_next_print_ns)
        return;
    vga_bank_prof_window_start_ns = now;
    vga_bank_prof_next_print_ns = now + 5000000000ULL;
}

static uint64_t vga_bank_profile_bytes(unsigned a, unsigned b, unsigned c)
{
    return vga_bank_prof[a].bytes + vga_bank_prof[b].bytes + vga_bank_prof[c].bytes;
}

extern "C" void pistorm_vga_bank_profile_poll(void)
{
    uint64_t now = vga_bank_profile_now_ns();

    if (!vga_bank_profile_enabled())
        return;

    vga_bank_profile_init_window(now);
    if (now < vga_bank_prof_next_print_ns)
        return;

    double window_s = (double)(now - vga_bank_prof_window_start_ns) / 1000000000.0;
    if (window_s <= 0.0)
        window_s = 1.0;

    uint64_t read_bytes = vga_bank_profile_bytes(VGA_BANK_PROF_VRAM_RD_DIRECT,
                                                 VGA_BANK_PROF_VRAM_RD_ENGINE,
                                                 VGA_BANK_PROF_IO_RD);
    uint64_t write_bytes = vga_bank_profile_bytes(VGA_BANK_PROF_VRAM_WR_DIRECT,
                                                  VGA_BANK_PROF_VRAM_WR_ENGINE,
                                                  VGA_BANK_PROF_IO_WR);
    double read_mb_s = ((double)read_bytes / 1000000.0) / window_s;
    double write_mb_s = ((double)write_bytes / 1000000.0) / window_s;

    if (read_mb_s > vga_bank_prof_peak_read_mb_s)
        vga_bank_prof_peak_read_mb_s = read_mb_s;
    if (write_mb_s > vga_bank_prof_peak_write_mb_s)
        vga_bank_prof_peak_write_mb_s = write_mb_s;

    fprintf(stderr, "[VGABANK/5s] read MB/s=%.2f peak=%.2f\n",
            read_mb_s, vga_bank_prof_peak_read_mb_s);
    fprintf(stderr, "[VGABANK/5s] write MB/s=%.2f peak=%.2f\n",
            write_mb_s, vga_bank_prof_peak_write_mb_s);

    memset(vga_bank_prof, 0, sizeof(vga_bank_prof));
    vga_bank_prof_window_start_ns = now;
    vga_bank_prof_next_print_ns = now + 5000000000ULL;
}

static void vga_bank_profile_add(unsigned idx, uint64_t ns, unsigned bytes)
{
    if (!vga_bank_profile_enabled() || idx >= VGA_BANK_PROF_COUNT)
        return;

    vga_bank_profile_init_window(vga_bank_profile_now_ns());

    vga_bank_prof[idx].calls++;
    vga_bank_prof[idx].bytes += bytes;
    vga_bank_prof[idx].total_ns += ns;
    if (ns > vga_bank_prof[idx].max_ns)
        vga_bank_prof[idx].max_ns = ns;
}
#else
#define vga_bank_profile_enabled() 0
#define vga_bank_profile_now_ns() 0
#define vga_bank_profile_add(idx, ns, bytes) ((void)0)
extern "C" void pistorm_vga_bank_profile_poll(void) {}
#endif

extern "C"
{
    uint8_t readIDEB(uint32_t);
    uint16_t readIDE(uint32_t);
    uint32_t readIDEL(uint32_t);
    void writeIDEB(uint32_t, unsigned int);
    void writeIDE(uint32_t, unsigned int);
    void writeIDEL(uint32_t, uint32_t);
}

extern "C"
{
    uint32_t fdd_io_read      (uint32_t addr, int size);
    void     fdd_io_write     (uint32_t addr, uint32_t val, int size);
    bool     fdd_owns_address (uint32_t addr);
    bool     fdd_route_address(uint32_t addr);   /* FDD/ACSI dispatch gate */
    bool     fdd_dma_routed   (void);              /* any of the above on   */
    bool     acsi_enabled     (void);           /* emulated ACSI targets? */
    /* real bus-master DMA mirror coherence - see dma_snoop.h */
    int      dma_snoop_active (void);
    int      dma_snoop_owns   (uint32_t addr);
    void     dma_snoop_write  (uint32_t addr, uint32_t val, int size);
    void     dma_snoop_read   (uint32_t addr, uint32_t val, int size);
    uint8_t  fdd_gpip         (uint8_t other_gpip);
    void     mfp_note_eoi_write(uint32_t addr, uint32_t value, bool word);
    void     pistorm_mfp_ier_note(uint32_t addr, uint32_t value, int size);
}
extern bool FDD_enabled;
extern bool DMA_Sound_enabled;

#define MFP_GPIP            0x00FFFA01u

void invalidate_block(blockinfo *); // verified in compemu_support_arm.cpp

/* cache_invalidate() is OURS (not an Amiberry symbol — the JIT exposes the
 * flush_icache function pointer instead). pistorm_smc() calls it only when a
 * write lands on a 4KB page previously marked as holding compiled code, so the
 * full flush here is coarse but infrequent. flush_icache is set during JIT
 * init; guard against the pre-init NULL. */
void cache_invalidate(void)
{
    extern uint32_t g_jp_smc;   /* attribution counter, newcpu.cpp */
    g_jp_smc++;
    if (flush_icache)
        flush_icache(0);
}

/* ------------------------------------------------------------------ */
/* INSTALL CONSTANTS — set these for your machine                      */
/* ------------------------------------------------------------------ */
static uint32_t pistorm_rom_size = 0; // derived from image length at load, 64KB-rounded
extern uint32_t ROM_START;
extern uint32_t ROM_END;

#define ST_RAM_SIZE (0x00400000u)  // 0x000000.. the board's ST-RAM window (real bus behind it)
/* Top of guest ST-RAM. 4MB, or 14MB on a Falcon (cfg falcon_stram 14M):
 * then $400000-$DFFFFF is Pi memory the guest sees as ST-RAM - a real
 * Falcon's 14MB. Nothing above ST_RAM_SIZE ever goes to the real bus
 * (the board has no RAM there): it is mapped mirror-only, the real
 * Shifter cannot show it (PSVIDEL/fVDI on HDMI can), and real-chip DMA
 * (FDC/ACSI on the board) cannot reach it. Set once in jit_mem_init. */
static uint32_t g_stram_top = ST_RAM_SIZE;
extern "C" uint32_t pistorm_stram_top(void) { return g_stram_top; }
/* NOTE: the ROM base is NOT a constant - TOS 1.x lives at 0x00FC0000 and
 * EmuTOS / TOS 2.06 at 0x00E00000. Use pistorm_rom_start (set in emulator.c
 * from the image length); this define is only the legacy default. */
#define ROM_BASE (0x00E00000u)     // 0xFC0000 for TOS 1.x
#define ROM_TOP (0x00F00000u)      // ROM_END
#define ROM_MAX_SIZE (0x00100000u) // up to IDE @ 0xF00000 => 1MB max at 0xE00000
#define TT_RAM_BASE (0x01000000u)
/* TT_RAM_SIZE is the RESERVE ceiling: it sizes the natmem mmap (MAP_NORESERVE,
 * so a larger virtual reserve costs no physical RAM until pages are touched)
 * and the code_page[] table. The runtime TT-RAM size (tt_ram_size, from the
 * cfg 'ttram' line) must never exceed this - emulator.c clamps it to match.
 * Ceiling here is 256MB: TT-RAM spans 0x01000000..0x11000000, still well below
 * the FVDI framebuffer at 0x20000000 (512MB), so no address-map collision.
 * Going beyond ~496MB would require relocating FVDI_FB_BASE above the TT top. */
#define TT_RAM_SIZE (0x10000000u) // 256MB reserve ceiling
#define IO_IDE_BASE (0x00F00000u)
#define IO_IDE_SIZE (0x00000100u)
#define IO_HW_BASE (0x00FF8000u) //(0x00FF8000u)                  // shifter/DMA/PSG/MFP/ACIA
#define IO_HW_SIZE (0x00008000u) //(0x00008000u)                // 0xFF8000..0xFFFFFF, abuts TT_RAM_BASE (do NOT round to 64KB: that overruns TT-RAM)
#define VRAM_SIZE (0x00100000u)
#define VGA_IO_SIZE (0x00100000u)
#define VGA_BASE_XVDI (0x00A00000u) // XVDI
#define VGA_IO_BASE_XVDI (0x00B00000u)
#define VGA_BASE_NOVA (0x00C00000u) // NOVA
#define VGA_IO_BASE_NOVA (0x00D00000u)
#define FVDI_FB_BASE (0x20000000u)
#define FVDI_FB_MAX_BYTES (0x01000000u)

#define PISTORM_LEGACY_MEM_HOOKS 0

#define GUEST_RESERVE (TT_RAM_BASE + TT_RAM_SIZE) // 0x01000000 + 0x10000000 = 16MB + 256MB

uae_u8 *natmem_offset = NULL; // the one array; x27 in JIT
extern rtg_s rtg;
extern volatile uint16_t st_palette[16];
extern "C" void st_palette_log(unsigned idx, uint16_t val);  /* et4000.c */
#include "platforms/atari/raster_trace.h"   /* PISTORM_RASTER_TRACE */
#include "platforms/atari/video/shifter_mirror.h"   /* exact HDMI mirror */
#include "platforms/atari/video/beam_clock.h"       /* BACK-DATED READS */

#define STRAM_LOW_WRITE_THROUGH_SIZE 0x000005B4u
#define STRAM_LOW_CONTROL_BANK_SIZE 0x00010000u
#define STRAM_SCREEN_WRITE_THROUGH_SIZE 0x00020000u
#define STRAM_DIRECT_START 0x00010000u
#define STRAM_DIRECT_TOP_RESERVE 0x00080000u
#define STRAM_DIRECT_END (ST_RAM_SIZE - STRAM_DIRECT_TOP_RESERVE)

/* ==================================================================
 * ST-RAM physical-size aliasing (cfg `stram_size`)
 *
 * The Pi-side ST-RAM model is a flat 4MB. On a board with less real
 * DRAM that is a lie with one victim: the NATIVE display. TOS sizes
 * the flat 4MB, puts the frame buffer at the top, and programs memcfg
 * for banks the board does not have - the real Shifter then scans
 * physically absent, wrongly-multiplexed DRAM (field symptom: each
 * scanline's halves swapped with a one-line skew, image ghosted).
 *
 * Fix: make the Pi-side 4MB alias EXACTLY like the real banks, so the
 * guest's own sizing probe discovers the true size (same bank model as
 * stbox.c ram_map, which is field-verified against TOS/EmuTOS memory
 * detection). The JIT reads ST-RAM through x27 with no C accessor to
 * hook, so the aliasing is done in the PAGE TABLES: the first 4MB of
 * natmem is backed by a memfd and the same file pages are mapped at
 * every guest address that aliases to them. Layout is recomputed when
 * the guest writes memcfg ($FF8001) - rare, boot-time, CPU thread.
 * Off (flat, exactly the old behaviour) unless cfg stram_size < 4MB.
 * ================================================================== */
extern volatile uint8_t g_buserr;      /* ps_protocol's sticky BERR latch */
extern "C" int emulator_machine_is_ste(void);   /* emulator.c (built as
                                        * C++, but exported with C
                                        * linkage like its neighbours) */
extern "C" int emulator_config_machine_kind(void);   /* config_file.c */

static int      g_stram_alias = 0;
static int      g_stram_fd = -1;
static uint32_t g_stram_act[2];        /* installed bank sizes         */
static uint32_t g_stram_cfgb[2];       /* memcfg-programmed bank sizes */
static uint8_t  g_stram_memcfg = 0x0A; /* boot default: 2M|2M probe    */

static const uint32_t stram_bank_tab[4] = {128u<<10, 512u<<10, 2048u<<10, 2048u<<10};
#define STRAM_ALIAS_CHUNK (128u << 10) /* gcd of all bank sizes        */

/* ==================================================================
 * PLAIN-ST MMU FOLDING (field case: Mega ST 1MB + TOS 2.06 sized 4MB)
 *
 * The memfd page aliasing above folds a too-small bank MODULO its
 * size - which is what the STE MMU does (its muxing drops the top
 * LINEAR address bits, folds at +0x40000/+0x80000). The plain ST MMU
 * muxes differently: 2M mode is col=A10..A1, row=A20..A11, so a 512K
 * chip drops the col MSB A10 and row MSB A20 and folds at +0x400 /
 * +0x100000 - a BIT COMPRESSION, sub-page-granular, inexpressible in
 * page tables. TOS 2.06 on a machine it knows is a plain ST checks
 * the ST offsets (+0x208/+0x408), our modulo model showed no fold
 * there, and TOS sized 2M banks on 512K chips: v_bas_ad=0x3F8000,
 * real MMU in 2M muxing, shifter scanning A10-folded DRAM = the
 * multiple-Fuji screen. (EmuTOS checks the STE offsets FIRST, which
 * modulo satisfies - why STBOX's model never caught this.)
 *
 * So when the machine flavour is plain ST and the configured banks
 * exceed the actual chips (i.e. only during TOS's cold sizing), the
 * sr_* accessors compute the true ST fold against a FLAT view of the
 * backing file. Once TOS programs memcfg to match the chips, the
 * layout is flat and the normal paths resume. Known hole, accepted:
 * a JIT config with machine=ST would still size through the modulo
 * page tables (readmem_real inlines natmem) - JIT configs here are
 * machine=STE, whose fold IS modulo. */
static uae_u8 *g_stram_backing = NULL;  /* flat map of the memfd      */
static int g_stram_st_mmu = 0;          /* machine flavour: plain ST  */
static int g_stram_fold_hook = 0;       /* ST fold active (cfg > act) */

static inline unsigned stram_colbits(uint32_t size)
{
    return size >= (2048u << 10) ? 10 : size >= (512u << 10) ? 9 : 8;
}

/* offset within one bank -> offset within its chip, plain-ST muxing:
 * keep the LOW col/row bits the smaller chip actually decodes */
static inline uint32_t stram_st_fold(uint32_t o, uint32_t cfg, uint32_t act)
{
    if (act >= cfg)
        return o;
    unsigned cb_cfg = stram_colbits(cfg);
    unsigned cb_act = stram_colbits(act);
    uint32_t word = o >> 1, low = o & 1u;
    uint32_t col = word & ((1u << cb_cfg) - 1u);
    uint32_t row = word >> cb_cfg;
    col &= (1u << cb_act) - 1u;
    row &= (1u << cb_act) - 1u;    /* row width == col width per size  */
    return ((((row << cb_act) | col) << 1) | low);
}

/* guest ST-RAM address -> offset in the flat backing file */
static inline uint32_t stram_st_map(uae_u32 a)
{
    uint32_t cfg0 = g_stram_cfgb[0], cfg1 = g_stram_cfgb[1];
    uint32_t total = cfg0 + cfg1;
    if (total && a >= total)
        a %= total;                          /* MMU ignores high bits  */
    if (a < cfg0)
        return stram_st_fold(a, cfg0, g_stram_act[0]);
    a -= cfg0;
    if (g_stram_act[1])
        return g_stram_act[0] + stram_st_fold(a, cfg1, g_stram_act[1]);
    return stram_st_fold(a, cfg1, g_stram_act[0]);   /* absent bank 1:
        routed to the real bus by the banks; backed here only so the
        pointer math stays valid */
}

static inline void stram_fold_hook_update(void)
{
    g_stram_fold_hook = g_stram_alias && g_stram_st_mmu && g_stram_backing &&
        !(g_stram_cfgb[0] == g_stram_act[0] &&
          (g_stram_cfgb[1] == g_stram_act[1] || g_stram_act[1] == 0));
}

/* the ST-RAM mirror pointer the sr_* accessors must use */
static inline uae_u8 *sr_ptr(uaecptr a)
{
    if (__builtin_expect(g_stram_fold_hook, 0))
        return g_stram_backing + stram_st_map(a);
    return natmem_offset + a;
}

static void stram_alias_layout(void)
{
    uint32_t cfg0 = g_stram_cfgb[0], cfg1 = g_stram_cfgb[1];
    uint32_t total = cfg0 + cfg1;
    for (uint32_t g = 0; g < ST_RAM_SIZE; g += STRAM_ALIAS_CHUNK) {
        /* beyond the configured banks the MMU ignores the high bits */
        uint32_t a = (g < total) ? g : (g % total);
        uint32_t off;
        if (a < cfg0)
            off = a & (g_stram_act[0] - 1);
        else if (g_stram_act[1])
            off = g_stram_act[0] + ((a - cfg0) & (g_stram_act[1] - 1));
        else
            /* absent bank 1: these pages are never reached - the whole
             * range above bank 0 is routed to the REAL bus (see
             * stram_alias_apply_banks), where the actual machine's
             * open bus answers the probe exactly as real hardware
             * does. Map bank 0 here only so the address space stays
             * backed. */
            off = (a - cfg0) & (g_stram_act[0] - 1);
        if (mmap(natmem_offset + g, STRAM_ALIAS_CHUNK,
                 PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                 g_stram_fd, off) == MAP_FAILED) {
            perror("[STRAM] alias mmap");
            abort();
        }
    }
}

/* re-route mem_banks[] for the current bank layout (defined after the
 * addrbank definitions below; needed by the runtime memcfg snoop) */
static void stram_alias_apply_banks(void);

static void stram_alias_recfg(uint8_t memcfg)
{
    if (memcfg == g_stram_memcfg)
        return;
    g_stram_memcfg = memcfg;
    g_stram_cfgb[0] = stram_bank_tab[(memcfg >> 2) & 3];
    g_stram_cfgb[1] = stram_bank_tab[memcfg & 3];
    stram_fold_hook_update();
    stram_alias_layout();
    stram_alias_apply_banks();
    PS_INFO("[STRAM] memcfg $%02X: banks configured %uK+%uK "
            "(installed %uK+%uK)\n", memcfg,
            g_stram_cfgb[0] >> 10, g_stram_cfgb[1] >> 10,
            g_stram_act[0] >> 10, g_stram_act[1] >> 10);
}

/* observe guest writes that land on memcfg ($FF8001); a is 24-bit */
static inline void stram_memcfg_snoop(uaecptr a, uae_u32 v, int size)
{
    if (!g_stram_alias)
        return;
    uae_u8 mc = 0; int hit = 0;
    if      (size == 1 && a == 0x00FF8001u) { mc = (uae_u8)v;         hit = 1; }
    else if (size == 2 && a == 0x00FF8000u) { mc = (uae_u8)v;         hit = 1; }
    else if (size == 4 && a == 0x00FF8000u) { mc = (uae_u8)(v >> 16); hit = 1; }
    if (hit) {
        /* PISTORM_STRAM_DEBUG=1: trace EVERY guest memcfg write, not
         * just changes - during sizing triage "TOS wrote $0A again" vs
         * "TOS wrote nothing" is exactly the distinction that matters
         * (it is how the missing-snoop bug was found). Quiet by
         * default; recfg below still logs actual changes. */
        if (__builtin_expect(pst_dbg_stram != 0, 0))
            fprintf(stderr, "[STRAM] guest memcfg write $%02X\n", mc);
        stram_alias_recfg(mc);
    }
}

/* The legacy (non-natmem) write path in emulator.c is the one that runs
 * for IO when the JIT is off - it carries the video and keyboard snoops
 * but had no memcfg snoop, so a TOS memcfg write reached the REAL chip
 * while this model kept its boot value: model and machine diverged and
 * everything downstream (fold, memtop scan, phystop) went with it.
 * Field case: 1MB Mega ST, TOS 2.06, interpreter config - TOS sized
 * 512K+512K correctly off the real chips, wrote $05, and the model
 * never heard it. */
extern "C" void pistorm_stram_memcfg_snoop(unsigned int a, unsigned int v,
                                           int size)
{
    /* callers vary in whether they have masked to 24 bits yet */
    stram_memcfg_snoop((uaecptr)(a & 0x00FFFFFFu), (uae_u32)v, size);
}

/* The PHYSICAL DRAM banks, probed over the real bus by ss_memconf()
 * (shifter_setup.c) - EmuTOS's memconf, which is TOS 1.6's algorithm,
 * the one PROVEN on real MMUs of both flavours. It also leaves $FF8001
 * set to the banks found, as TOS does.
 *
 * Two things the first version of this probe got wrong (field case: a
 * Mega ST with 512K+512K probed as 2048K+2048K):
 *
 * 1. THE FOLD OFFSETS DIFFER BETWEEN THE ST AND STE MMU. With the
 *    controller programmed 2M|2M, a 512K chip aliases at +0x80000
 *    (A19) on an STE - but at +0x400 (A10) on a plain ST, whose 2M
 *    muxing gives the chip A19 as a row bit it still decodes. Testing
 *    only the STE offset leaves the base pattern intact on an ST and
 *    the bank reads as 2M. TOS therefore checks BOTH offsets per size,
 *    and so do we: 128K = +0x40008 (STE) or +0x208 (ST); 512K =
 *    +0x80008 (STE) or +0x408 (ST).
 *
 * 2. ONE WORD IS NOT PROOF. A floating bus can echo a single marker
 *    back (TOS 1.6 comment, via EmuTOS: "without SIMM the memory bus
 *    [lines] are floating and may present the good pattern value").
 *    An arithmetic pattern of ~250 words (+0xFA54 per step) is written
 *    at base+8..base+0x1FF and every check verifies the WHOLE pattern
 *    at the alias offset. */
static void stram_alias_init(void)
{
    uint32_t want = emulator_config_stram_size();
    if (!want)
        return;              /* key absent: legacy flat 4MB, no probe */
    if (want > ST_RAM_SIZE)
        want = ST_RAM_SIZE;

    /* what does the board actually have? Drive a VALID function code
     * for the probe accesses: fc is still 0 (reserved) this early, and
     * the GLUE does not decode RAM cycles for FC 0 - the probe then
     * sees nothing at all (field-reported: bank0 0K on a live board). */
    uint8_t old_fc = fc;
    fc = 0x5;                                  /* supervisor data     */
    uint32_t phys0 = 0, phys1 = 0;             /* EmuTOS's memconf    */
    ss_memconf(&phys0, &phys1, NULL);
    fc = old_fc;
    g_buserr = 0;                              /* no latched surprise */
    PS_INFO("[STRAM] physical DRAM probed: bank0 %uK, bank1 %uK "
            "(cfg requests %uK)\n", phys0 >> 10, phys1 >> 10, want >> 10);
    if (!phys0) {
        fprintf(stderr, "[STRAM] bank 0 not detected - probe unreliable, "
                "keeping the flat 4MB model\n");
        return;
    }

    /* largest real ST configuration fitting BOTH the request and the
     * board. A guest bank rides a physical chip at least its size (a
     * window into a bigger chip is fine); an absent physical bank can
     * serve nothing. Banks come in 128K/512K/2M only - no 1M bank, so
     * e.g. 3MB never existed and a request rounds down. */
    static const struct { uint32_t b0, b1; } combo[] = {
        { 2048u << 10, 2048u << 10 },          /* 4M   */
        { 2048u << 10,  512u << 10 },          /* 2.5M */
        { 2048u << 10,           0 },          /* 2M   */
        {  512u << 10,  512u << 10 },          /* 1M   */
        {  512u << 10,           0 },          /* 512K */
        {  128u << 10,           0 },          /* 128K */
    };
    uint32_t eff0 = 0, eff1 = 0;
    for (unsigned i = 0; i < sizeof combo / sizeof combo[0]; i++) {
        if (combo[i].b0 + combo[i].b1 <= want &&
            combo[i].b0 <= phys0 &&
            (combo[i].b1 == 0 || combo[i].b1 <= phys1)) {
            eff0 = combo[i].b0; eff1 = combo[i].b1;
            break;
        }
    }
    if (!eff0) {
        fprintf(stderr, "[STRAM] no realizable configuration <= %uK on "
                "this board - keeping the flat 4MB model\n", want >> 10);
        return;
    }
    if (eff0 + eff1 != want)
        PS_INFO("[STRAM] configuring %uK (largest real ST config "
                "fitting request and board)\n", (eff0 + eff1) >> 10);
    if (eff0 + eff1 >= ST_RAM_SIZE) {
        fprintf(stderr, "[STRAM] full 4MB realizable - flat model\n");
        return;
    }
    g_stram_act[0] = eff0;
    g_stram_act[1] = eff1;
    g_stram_fd = memfd_create("stram", 0);
    if (g_stram_fd < 0 ||
        ftruncate(g_stram_fd, g_stram_act[0] + g_stram_act[1]) < 0) {
        perror("[STRAM] memfd");
        abort();
    }
    g_stram_cfgb[0] = stram_bank_tab[(g_stram_memcfg >> 2) & 3];
    g_stram_cfgb[1] = stram_bank_tab[g_stram_memcfg & 3];

    /* flat second view of the backing for the plain-ST fold accessors -
     * natmem itself is remapped modulo by stram_alias_layout and cannot
     * serve as a flat window */
    g_stram_backing = (uae_u8 *)mmap(NULL, g_stram_act[0] + g_stram_act[1],
                                     PROT_READ | PROT_WRITE, MAP_SHARED,
                                     g_stram_fd, 0);
    if (g_stram_backing == MAP_FAILED) {
        perror("[STRAM] backing mmap");
        abort();
    }
    g_stram_st_mmu = !emulator_machine_is_ste();
    g_stram_alias = 1;
    stram_fold_hook_update();
    if (g_stram_st_mmu)
        fprintf(stderr, "[STRAM] plain-ST MMU flavour: A10/A20 bit-fold "
                "modelled in the accessors while configured > actual\n");
    /* hugetlbfs natmem (PISTORM_HUGETLB=1): MAP_FIXED of a 128K chunk can't
     * split a 2 MB hugetlb page (EINVAL -> abort). The 4 MB ST window is
     * exactly two whole huge pages at a 2 MB-aligned base, so drop them
     * first; the alias layout then maps into the hole (4K pages, 4 MB). */
    if (pistorm_huge_is_hugetlb(natmem_offset) &&
        munmap(natmem_offset, ST_RAM_SIZE) != 0) {
        perror("[STRAM] hugetlb ST window unmap");
        abort();
    }
    stram_alias_layout();
    /* mem_banks[] routing for an absent bank is applied by jit_mem_init
     * once the banks exist (stram_alias_apply_banks) */
    fprintf(stderr, "[STRAM] guest ST-RAM %uKB (banks %uK+%uK) - bank "
            "aliasing engaged; TOS will size it cold, as on real "
            "hardware\n", (eff0 + eff1) >> 10, eff0 >> 10, eff1 >> 10);
}

/* ==================================================================
 * THE REAL MMU'S MEMORY CONFIGURATION ($FF8001)
 *
 * The guest's idea of how much ST-RAM there is and the REAL MMU's idea
 * of what chips are soldered to the board are two different facts, and
 * only one of them is negotiable.
 *
 * With `stram_size` absent the Pi-side model is a flat 4MB, TOS sizes
 * 4MB out of Pi RAM (sr_bget never touches the real chips), and then
 * writes memcfg $0A - 2M|2M - to the real MMU. On a board with two
 * 512K chips that programs the wrong row/column multiplexing, and the
 * victim is the NATIVE display: the CPU presents a full address for its
 * write-through while the Shifter's fetch runs off the MMU's own video
 * counter, so the two no longer agree about where a pixel lives. Field
 * symptom on a 1MB Mega ST: the picture doubled and shifted.
 *
 * The guest may believe whatever the model tells it. The chip gets the
 * truth. So: probe the banks once at startup, program the board's own
 * value, and substitute that value into every guest write that would
 * land on $FF8001 - while reads give the guest back what it wrote, so
 * its own bookkeeping stays self-consistent.
 *
 * This is a no-op on a board whose real size matches what the guest was
 * told, because then the guest writes the same value we would.
 * ================================================================== */

/* defined below, used by pistorm_stram_phys_init() */
static inline uae_u32 stram_screen_base(void);
static void stram_shadow_init(uint32_t phys_top, int mirrors);

static uint32_t g_stram_phys_top    = 0;     /* real DRAM the board has  */
static uint8_t g_stram_phys_memcfg  = 0;     /* 0 = not established yet  */
static uint8_t g_stram_guest_memcfg = 0x0A;  /* what the guest last wrote*/
static int     g_stram_mirror_ok    = -1;    /* -1 unknown, 1 mirrors    */

/* memcfg field encoding, matching stram_bank_tab above: 0=128K, 1=512K,
 * 2=2M. Bank 0 is bits 3:2, bank 1 bits 1:0. An absent bank takes the
 * smallest code, which is what a stock machine ends up holding. */
static uint8_t stram_bank_code(uint32_t sz)
{
    if (sz >= (2048u << 10)) return 2;
    if (sz >= (512u << 10))  return 1;
    return 0;
}

/* Does the board repeat its RAM every megabyte across the 4MB space?
 *
 * It decides whether the flat model can work at all on the native
 * display: TOS puts the frame buffer just under the top of the memory
 * it was told about - about $3F8000 on a 4MB model - which is nowhere
 * near 1MB of real DRAM. If the MMU ignores the address bits above its
 * programmed size then $3F8000 and $0F8000 are the same cells, the
 * Shifter's fetch and our write-through alias identically, and the
 * picture is correct. If it does not, no amount of memcfg fixing will
 * put that frame buffer on the screen and it needs a shadow buffer in
 * low RAM instead.
 *
 * Two patterns, because one proves nothing: a floating bus can return
 * the value you just wrote. The mirror has to FOLLOW. */
static void stram_probe_mirror(void)
{
    const uint32_t a = 0x000400u;          /* past the vectors; the guest
                                              has not booted yet, so the
                                              contents are nobody's */
    const uint32_t pat[2] = { 0xA5A50F0Fu, 0x5A5AF0F0u };
    uint8_t old_fc = fc;
    int ok[3] = { 1, 1, 1 };

    fc = 0x5;                              /* supervisor data */
    for (int p = 0; p < 2; p++) {
        ps_write_32(a, pat[p]);
        for (int i = 0; i < 3; i++) {
            uint32_t off = (uint32_t)(i + 1) * 0x100000u;
            if (ps_read_32(off + a) != pat[p])
                ok[i] = 0;
        }
    }
    ps_write_32(a, 0);
    fc = old_fc;
    g_buserr = 0;

    g_stram_mirror_ok = (ok[0] && ok[1] && ok[2]);
    fprintf(stderr, "[STRAM] 4MB mirror: 1M=%s 2M=%s 3M=%s - %s\n",
            ok[0] ? "yes" : "no", ok[1] ? "yes" : "no", ok[2] ? "yes" : "no",
            g_stram_mirror_ok
              ? "a frame buffer above the real RAM still reaches the Shifter"
              : "the Shifter CANNOT reach a frame buffer above the real RAM"
                " (a shadow buffer in low RAM would be needed)");
}

/* Probe the board and take ownership of $FF8001. Call once, after the
 * bus is up and before the guest runs. */
extern "C" void pistorm_stram_phys_init(void)
{
    uint8_t old_fc = fc;
    uint32_t p0, p1;

    /* An escape hatch, because this is the one thing here that writes the
     * real MMU's configuration register: PISTORM_STRAM_PHYS=0 leaves
     * $FF8001 to the guest exactly as before, for an A/B. */
    {
        const char *e = getenv("PISTORM_STRAM_PHYS");
        if (e && *e == '0') {
            fprintf(stderr, "[STRAM] PISTORM_STRAM_PHYS=0 - $FF8001 left to "
                            "the guest\n");
            return;
        }
    }

    fc = 0x5;                                  /* supervisor data      */
    ss_memconf(&p0, &p1, NULL);                /* EmuTOS's memconf     */
    fc = old_fc;
    g_buserr = 0;

    if (!p0) {
        fprintf(stderr, "[STRAM] bank 0 not detected - leaving $FF8001 to "
                        "the guest, as before\n");
        return;
    }

    g_stram_phys_memcfg = (uint8_t)((stram_bank_code(p0) << 2) |
                                     stram_bank_code(p1));

    /* PISTORM_STRAM_MEMCFG=<hex> forces the value instead, for a board
     * the probe reads wrong - the probe has been wrong before (a Mega ST
     * with 512K+512K once probed as 2048K+2048K). $05 is 512K+512K,
     * $0A is 2M+2M, $00 is 128K+128K. Bank 0 is bits 3:2. */
    {
        const char *e = getenv("PISTORM_STRAM_MEMCFG");
        if (e && *e) {
            unsigned long f = strtoul(e, NULL, 0);
            g_stram_phys_memcfg = (uint8_t)(f & 0x0Fu);
            fprintf(stderr, "[STRAM] PISTORM_STRAM_MEMCFG overrides the "
                            "probe: $%02X\n", g_stram_phys_memcfg);
        }
    }

    fc = 0x5;
    ps_write_8(0xFF8001u, g_stram_phys_memcfg);
    fc = old_fc;
    g_buserr = 0;

    fprintf(stderr, "[STRAM] board memcfg $%02X (bank0 %uK, bank1 %uK) - the "
                    "chip keeps this whatever the guest writes\n",
            g_stram_phys_memcfg, p0 >> 10, p1 >> 10);

    stram_probe_mirror();

    /* Probed sizes, not the memcfg codes: an absent bank is coded 128K
     * (the smallest field value, which is what a stock machine holds)
     * and counting that would put the shadow in a bank that is not
     * there. */
    g_stram_phys_top = p0 + p1;
    stram_shadow_init(g_stram_phys_top, g_stram_mirror_ok);
}

/* How much DRAM the board really has, 0 if never established.
 *
 * Anything that moves data over the REAL bus on the guest's behalf has
 * to respect this, because the guest's own idea of memory is the flat
 * 4MB model and the board is not obliged to agree. It matters most for
 * a REAL bus-master DMA and its mirror sync: the device writes into
 * space the board does not decode, and the sync then reads that nothing
 * back and lays it over the guest's good memory in natmem. Before the
 * memcfg fix this was hidden - the board was programmed 2M|2M, so those
 * addresses folded into real cells and a write followed by a read still
 * round-tripped. With the MMU told the truth they do not. */
extern "C" unsigned int pistorm_stram_phys_top(void)
{
    return g_stram_phys_top;
}

/* Substitute the board's value into anything that would write $FF8001.
 * Byte at $FF8001, or the word/long at $FF8000 that covers it; every
 * other address passes through untouched. Also records what the guest
 * meant to write, for the read shim below. */
extern "C" unsigned int pistorm_stram_memcfg_bus_value(unsigned int a,
                                                       unsigned int v,
                                                       int size)
{
    a &= 0x00FFFFFFu;
    if (!g_stram_phys_memcfg)
        return v;                          /* never established */

    if (size == 1 && a == 0x00FF8001u) {
        g_stram_guest_memcfg = (uint8_t)v;
        return g_stram_phys_memcfg;
    }
    if (size == 2 && a == 0x00FF8000u) {
        g_stram_guest_memcfg = (uint8_t)v;
        return (v & 0xFF00u) | g_stram_phys_memcfg;
    }
    if (size == 4 && a == 0x00FF8000u) {
        g_stram_guest_memcfg = (uint8_t)(v >> 16);
        return (v & 0xFF00FFFFu) | ((unsigned int)g_stram_phys_memcfg << 16);
    }
    return v;
}

/* Give the guest back its own value. Returns 1 when it served the read. */
extern "C" int pistorm_stram_memcfg_read_shim(unsigned int a, int size,
                                              unsigned int *out)
{
    a &= 0x00FFFFFFu;
    if (!g_stram_phys_memcfg || size != 1 || a != 0x00FF8001u)
        return 0;
    *out = g_stram_guest_memcfg;
    return 1;
}

/* ==================================================================
 * SHADOW FRAME BUFFER
 *
 * Measured on a 1MB Mega ST: the MMU does NOT repeat its RAM across the
 * 4MB space (mirror 1M=no 2M=no 3M=no). So with the flat 4MB model the
 * guest's frame buffer sits at about $3F8000, the board decodes nothing
 * above $0FFFFF, and the Shifter has nothing to scan - a black screen.
 *
 * Before the memcfg fix above, that same frame buffer WAS visible, but
 * only by accident: the wrongly-programmed 2M|2M muxing folded those
 * addresses back into real cells in an order nobody chose, which is the
 * doubled and shifted picture. So there is no memcfg value that both
 * addresses the chips correctly and puts a 4MB-model frame buffer on
 * the screen. The buffer has to be somewhere the board really has.
 *
 * So: reserve the top 32K of real DRAM, point the REAL Shifter at it,
 * and send the guest's screen writes there instead of to an address
 * that decodes nowhere.
 *
 * Cost. The guest's screen writes were already being written through to
 * the bus - stram_needs_bus_write() has always included the screen - so
 * translating the address is free. The one new cost is a refill when
 * the guest MOVES its screen: 32K of bus writes, about 2ms. A static
 * screen never pays it; a double-buffered game that flips every frame
 * pays it once a frame, because the back buffer it was drawing into is
 * at an address we were not translating.
 *
 * The guest's own view never changes: rtg.high/mid/low keep the guest's
 * base, so the HDMI renderer and everything else still see the screen
 * where the guest put it. Only the real chip is told otherwise, and
 * guest reads of those registers are answered from the shadow of its
 * own writes.
 * ================================================================== */

#define STRAM_SHADOW_SIZE 0x8000u      /* one ST screen               */

static uint32_t g_shadow_base = 0;     /* 0 = not engaged             */
static uint32_t g_shadow_src  = 0;     /* the guest base it mirrors   */
static int      g_shadow_have_base = 0;/* the guest has programmed it */
static int      g_shadow_ste_reg = 0;  /* the REAL Shifter has $FF820D -
                                        * probed, never taken from cfg */

static inline int stram_shadow_on(void) { return g_shadow_base != 0; }

/* cfg hdmi_only (a load of the config pointer and a flag: not cached, so
 * a call before the .cfg is loaded cannot fix the answer at "off") */
static inline int pistorm_hdmi_only(void)
{
    return emulator_config_hdmi_only() ? 1 : 0;
}

/* WHERE THE GUEST SAYS ITS SCREEN IS - from the registers it wrote, and
 * only once it has written them. Deliberately NOT stram_screen_base(),
 * which falls back to _v_bas_ad at $44e: during TOS 2.06's memory test
 * that word is whatever the test last left there, and a garbage base
 * would redirect unrelated write-through into the shadow.
 *
 * The same flag gates the register read shim. Answering a read of
 * $FF8201/$FF8203 out of rtg before the guest has written them hands
 * back 0 - and TOS 2.06 reads those registers for Physbase(). A screen
 * at address 0 means the next screen clear wipes the vector table, and
 * the machine lands on an illegal instruction: four bombs, straight
 * after the memory test. Before the first write the real chip answers,
 * exactly as it did before any of this. */
static inline uae_u32 stram_shadow_guest_base(void)
{
    uae_u32 b;

    if (!g_shadow_have_base)
        return 0;
    b = (((uae_u32)rtg.high) << 16) |
        (((uae_u32)rtg.mid)  << 8)  |
        ((uae_u32)rtg.low & 0xFEu);

    /* SANITY. A screen base below $8000 is not a screen - it is the
     * vector table, the sysvars and the OS variables, and no TOS puts a
     * frame buffer there. Believing one would redirect the low-RAM
     * write-through into the shadow, leave the real low RAM stale, and
     * the next hdc_sync_pull() would haul that staleness back over the
     * guest's own vectors. Which is what an illegal instruction at
     * $000000FC with a vector table full of ROM fragments looks like.
     * Out of range means no translation, which is the old behaviour. */
    if (b < 0x8000u || b + STRAM_SHADOW_SIZE > ST_RAM_SIZE)
        return 0;
    return b;
}

/* Point the real Shifter at the shadow. fc is already data here - every
 * caller arrives through a guest write path that has run fc_data(). */
static void stram_shadow_program_base(void)
{
    if (!stram_shadow_guest_base())
        return;                        /* nothing sane to mirror yet */
    stram_wb_flush();
    ps_write_8(0x00FF8201u, (uae_u8)(g_shadow_base >> 16));
    ps_write_8(0x00FF8203u, (uae_u8)(g_shadow_base >> 8));
    if (g_shadow_ste_reg)             /* $FF820D is STE-only - see the
                                         detection note below */
        ps_write_8(0x00FF820Du, (uae_u8)(g_shadow_base & 0xFEu));
}

/* Copy the guest's screen into the shadow. Only when the guest's base
 * has actually moved - a register rewritten with the same value is the
 * common case and must not cost 32K of bus traffic. */
static void stram_shadow_refill(void)
{
    uae_u32 scr = stram_shadow_guest_base();

    if (!scr || scr == g_shadow_src)
        return;
    const uae_u32 prev = g_shadow_src;
    stram_wb_flush();                  /* queued writes carry the old mapping */
    g_shadow_src = scr;
    {   /* the first few moves, so the log says what the shadow believes
         * when something goes wrong later */
        static int shown;
        if (shown < 8) {
            shown++;
            fprintf(stderr, "[STRAM] shadow: guest screen $%06X -> $%06X\n",
                    scr, g_shadow_base);
        }
    }
    /* ONLY WHAT CHANGED. Copying all 32K over the bus held the CPU thread
     * inside the guest's base-register write for milliseconds, with no
     * interrupt taken: a game that flips screens (Frontier, every 6-8
     * VBLs) had its VBL and Timer B handlers run 0.5-12ms late, so its
     * palettes landed part-way down the frame - on the Shifter and on
     * the HDMI mirror alike. The shadow already holds the previous
     * screen exactly (every write to it while it was shown was sent
     * here, and nothing else writes here while the stram cache keeps
     * other addresses off the bus), so only the longs that differ from
     * that screen need the bus. Without the cache every write goes
     * through at its own address, the invariant does not hold, and the
     * whole screen is copied as before. */
    const int diff = prev && emulator_config_stram_cache_enabled();
    for (uint32_t o = 0; o < STRAM_SHADOW_SIZE; o += 4)
    {
        const uae_u32 v = do_get_mem_long((uae_u32 *)(natmem_offset + scr + o));
        if (diff && v == do_get_mem_long((uae_u32 *)(natmem_offset + prev + o)))
            continue;
        ps_write_32(g_shadow_base + o, v);
    }
}

/* Screen writes land in the shadow; everything else keeps its address. */
static inline uae_u32 stram_bus_addr(uaecptr a)
{
    if (__builtin_expect(g_shadow_base == 0, 1))
        return a & 0x00FFFFFFu;
    {
        uae_u32 scr = stram_shadow_guest_base();
        if (scr && a >= scr && a < scr + STRAM_SHADOW_SIZE)
            return g_shadow_base + (a - scr);
    }
    return a & 0x00FFFFFFu;
}

/* The guest's write is ALWAYS forwarded to the chip first, and the base
 * bytes are corrected afterwards. Two reasons it is this way round and
 * not a "consume the write" shim:
 *
 * 1. $FF820D IS THE STE DETECTION. EmuTOS and TOS 2.06 decide which
 *    machine they are on by writing that register and reading it back -
 *    on a plain ST the write does not stick and the read does not agree.
 *    Swallowing the write and answering the read from our own shadow
 *    made both of them believe a 1MB Mega ST was an STE, and they went
 *    off to program hardware that is not fitted: no boot, nothing on the
 *    console. TOS 1.04 does not run that test, which is why it was the
 *    only one that worked.
 * 2. A word or long write covers neighbours. The long at $FF820C spans
 *    $FF820F, the STE line width - consuming it would quietly drop that.
 *
 * So the chip sees exactly what it always saw, and then we put the
 * shadow's address back into the two (three on an STE) bytes that say
 * where to scan from. */
static void stram_shadow_video_after(uaecptr a, int size)
{
    int hit;

    if (!stram_shadow_on())
        return;
    if (psvidel_active())
        return;                         /* HDMI shows it: no 32 KB copy per
                                         * screen flip (see stram_needs_bus_write) */
    a &= 0x00FFFFFFu;
    if (size == 1)
        hit = (a == 0x00FF8201u || a == 0x00FF8203u || a == 0x00FF820Du);
    else if (size == 2)
        hit = (a == 0x00FF8200u || a == 0x00FF8202u || a == 0x00FF820Cu);
    else
        hit = (a == 0x00FF8200u || a == 0x00FF820Cu);
    if (!hit)
        return;
    g_shadow_have_base = 1;            /* the guest owns a base now */
    if (pistorm_hdmi_only())
        return;                         /* cfg hdmi_only: nobody looks at the
                                         * real Shifter, so no 32K copy per
                                         * screen flip - the copy held the 68k
                                         * for milliseconds with no interrupt
                                         * taken. Guest reads of the base
                                         * registers are still answered from
                                         * its own writes (flag above). */
    stram_shadow_refill();
    stram_shadow_program_base();
}

/* Guest reads of the base registers get the guest's own value back.
 *
 * $FF820D is NOT answered on a plain ST: it does not exist there, and
 * answering it is the STE-detection trap described above. On an STE it
 * is a real register and the guest is entitled to read its own value. */
/* `shifter ste`: the STE video extras - base low byte $FF820D, line width
 * $FF820F, fine scroll $FF8265 (and the unused even bytes beside them) -
 * read back what the guest wrote, from the snoops, not from the board.
 * On an ST board those addresses are not STE registers at all, and the
 * real bus answered with junk ($FE, $FF): a demo that saved them on entry
 * and wrote them back on exit restored line width 255 and base low byte
 * $FE into the HDMI mirror, which then drew the desktop 510 bytes a line
 * apart, 49 lines of it, while the ST's own Shifter (which ignores both)
 * looked fine (3 Nov 2026). On an STE board the snoops hold the same
 * values as the chip, so answering from them changes nothing there.
 * Whole access inside $FF820C-$FF820F or $FF8264-$FF8265 only. */
extern bool emulator_config_shifter_ste(void);
static int ste_video_extras_read(uaecptr a, int size, uae_u32 *out)
{
    a &= 0x00FFFFFFu;
    const uaecptr e = a + (uaecptr)size - 1u;
    if (!((a >= 0x00FF820Cu && e <= 0x00FF820Fu) ||
          (a >= 0x00FF8264u && e <= 0x00FF8265u)))
        return 0;
    if (!emulator_config_shifter_ste())
        return 0;
    uae_u32 v = 0;
    for (uaecptr i = a; i <= e; i++) {
        uae_u8 b;
        switch (i) {
        case 0x00FF820Du: b = (uae_u8)(rtg.low & 0xFEu);    break;
        case 0x00FF820Fu: b = rtg.linewidth;                break;
        case 0x00FF8265u: b = (uae_u8)(rtg.hscroll & 0x0Fu); break;
        default:          b = 0;                            break;
        }
        v = (v << 8) | b;
    }
    *out = v;
    return 1;
}

extern "C" int pistorm_video_base_read_shim(unsigned int a, int size,
                                            unsigned int *out)
{
    if (!g_shadow_base || !g_shadow_have_base || size != 1)
        return 0;                      /* see stram_shadow_guest_base() */
    switch (a & 0x00FFFFFFu) {
    case 0x00FF8201u: *out = rtg.high; return 1;
    case 0x00FF8203u: *out = rtg.mid;  return 1;
    case 0x00FF820Du:
        if (!g_shadow_ste_reg)
            return 0;                  /* let the real bus answer */
        *out = rtg.low;
        return 1;
    default:          return 0;
    }
}

/* Engage if the board cannot reach where the guest puts its screen.
 * Called from pistorm_stram_phys_init once the banks and the mirror are
 * known. Never engages when bank aliasing is on - there the guest has
 * been told the truth about the board and puts its screen inside it. */
static void stram_shadow_init(uint32_t phys_top, int mirrors)
{
    {
        const char *e = getenv("PISTORM_STRAM_SHADOW");
        if (e && *e == '0') {
            fprintf(stderr, "[STRAM] PISTORM_STRAM_SHADOW=0 - no shadow "
                            "frame buffer\n");
            return;
        }
    }
    if (g_stram_alias || mirrors || !phys_top || phys_top >= ST_RAM_SIZE)
        return;
    if (phys_top < STRAM_SHADOW_SIZE * 2)
        return;                        /* nowhere sensible to put it  */
    g_shadow_base = (phys_top - STRAM_SHADOW_SIZE) & 0x00FFFF00u;
    fprintf(stderr, "[STRAM] shadow frame buffer at $%06X (top 32K of the "
                    "board's %uK) - the Shifter scans this, the guest keeps "
                    "its own screen address\n",
            g_shadow_base, phys_top >> 10);

    /* Does the REAL Shifter have $FF820D? The cfg `machine` key cannot
     * say: 'machine ste' on an ST board is a supported setup (the HDMI
     * mirror plays the STE shifter), and answering $FF820D from the
     * shadow there hands EmuTOS's STE probe (write 90, read 90, write 0,
     * read 0) a pass - it then clears $FF820F, which the board does not
     * decode: Panic: Bus Error, addr=00ff820f. Same test EmuTOS runs,
     * once, before the guest exists. */
    {
        uint8_t old_fc = fc, save, r1, r2;
        fc = 0x5;                              /* supervisor data     */
        save = ps_read_8(0x00FF820Du);
        ps_write_8(0x00FF820Du, 0x5A);
        (void)ps_read_8(0x00FF8203u);
        r1 = ps_read_8(0x00FF820Du);
        ps_write_8(0x00FF820Du, 0x00);
        (void)ps_read_16(0x00FF8240u);
        r2 = ps_read_8(0x00FF820Du);
        ps_write_8(0x00FF820Du, save);
        fc = old_fc;
        g_buserr = 0;                          /* absent reg: no latch */
        g_shadow_ste_reg = (r1 == 0x5A && r2 == 0x00);
        fprintf(stderr, "[STRAM] shadow: board Shifter %s $FF820D "
                        "(probe %02X/%02X)\n",
                g_shadow_ste_reg ? "HAS" : "has no", r1, r2);
    }
}

static inline uae_u32 stram_be32(uaecptr a)
{
    return ((uae_u32)natmem_offset[a] << 24) |
           ((uae_u32)natmem_offset[a + 1] << 16) |
           ((uae_u32)natmem_offset[a + 2] << 8) |
           (uae_u32)natmem_offset[a + 3];
}

/* Called from the SIGSEGV crash handler: the host-side report says where
 * the HOST died; this says what the GUEST was doing - registers, the
 * exception vectors, the sysvars, the stack, and a scan for the wild
 * value so the corrupted slot names itself. Async-signal safety is
 * knowingly ignored: we are printing on the way to _exit(). */
extern "C" unsigned pistorm_pc_ring_get(unsigned k);   /* cpu/newcpu.cpp */

extern "C" void pistorm_crash_dump_guest(void)
{
    if (!natmem_offset)
        return;
    fprintf(stderr,
            "[GUEST] pc=%08X instr_pc=%08X pc_p-natmem=%08lX opcode=%04X "
            "sr=%04X %s vbr=%08X\n",
            regs.pc, regs.instruction_pc,
            (unsigned long)(regs.pc_p - natmem_offset),
            regs.opcode, regs.sr, regs.s ? "SUP" : "usr", regs.vbr);
    for (int i = 0; i < 16; i += 8) {
        fprintf(stderr, "[GUEST] %c: ", i ? 'A' : 'D');
        for (int j = 0; j < 8; j++)
            fprintf(stderr, "%08X ", regs.regs[i + j]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[GUEST] usp=%08X isp=%08X exception=%d intmask=%d "
            "stopped=%d\n", regs.usp, regs.isp, regs.exception,
            regs.intmask, (int)regs.stopped);
    {
        extern volatile uae_u32 pistorm_dm_berr_addr, pistorm_dm_berr_count;
        fprintf(stderr, "[GUEST] dummy-bank BERRs: %u, last at %08X\n",
                pistorm_dm_berr_count, pistorm_dm_berr_addr);
    }

    /* PISTORM_DUMP_ADDR=addr[,addr...] - hex+ASCII of 64 bytes at each
     * address, read host-side from the mirror so it cannot fault. For
     * chasing what a guest was POINTING at when it died: a GEMDOS call's
     * argument, the code buffer it was executing from, a basepage. */
    {
        const char *spec = getenv("PISTORM_DUMP_ADDR");
        while (spec && *spec) {
            char *end = NULL;
            unsigned long a = strtoul(spec, &end, 0);
            if (end == spec)
                break;
            uae_u32 base = (uae_u32)(a & 0x00FFFFF0u);
            fprintf(stderr, "[GUEST] dump @%08lX:\n", a);
            for (int row = 0; row < 4; row++) {
                uae_u32 at = base + (uae_u32)row * 16;
                fprintf(stderr, "[GUEST]   %06X:", at);
                for (int b = 0; b < 16; b++)
                    fprintf(stderr, "%s%02X", (b & 1) ? "" : " ",
                            natmem_offset[at + b]);
                fprintf(stderr, "  ");
                for (int b = 0; b < 16; b++) {
                    uae_u8 c = natmem_offset[at + b];
                    fputc((c >= 0x20 && c < 0x7F) ? c : '.', stderr);
                }
                fprintf(stderr, "\n");
            }
            spec = (*end == ',') ? end + 1 : end;
        }
    }

    fprintf(stderr, "[GUEST] vectors ($00-$BF):\n");
    for (uae_u32 a = 0; a < 0xC0; a += 32) {
        fprintf(stderr, "[GUEST]   %03X:", a);
        for (uae_u32 j = 0; j < 32; j += 4)
            fprintf(stderr, " %08X", stram_be32(a + j));
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[GUEST] memvalid=%08X memcntlr=%02X phystop=%08X "
            "flock=%04X v_bas_ad=%08X hz200=%08X\n",
            stram_be32(0x420), natmem_offset[0x424], stram_be32(0x42E),
            (unsigned)((natmem_offset[0x43E] << 8) | natmem_offset[0x43F]),
            stram_be32(0x44E), stram_be32(0x4BA));
    /* TOS BIOS/XBIOS trap dispatcher state. The dispatcher saves the
     * caller's registers through savptr ($4A2), a pointer that walks DOWN a
     * small area as calls nest, and restores them from it on the way out.
     * A wild savptr - or one walked off the end by deep nesting - is what
     * fills every register with garbage at once. */
    {
        uae_u32 sp_ = stram_be32(0x4A2);
        fprintf(stderr, "[GUEST] savptr($4A2)=%08X", sp_);
        if (sp_ >= 46 && sp_ < ST_RAM_SIZE) {
            fprintf(stderr, " ->");
            for (uae_u32 j = 0; j < 46; j += 2)
                fprintf(stderr, " %04X",
                        (unsigned)((natmem_offset[sp_ + j] << 8) |
                                   natmem_offset[sp_ + j + 1]));
        }
        fprintf(stderr, "\n");
    }
    {
        fprintf(stderr, "[GUEST] last 64 pcs, oldest first:");
        for (unsigned k = 0; k < 64; k++)
            fprintf(stderr, "%s%08X", (k & 7) ? " " : "\n[GUEST]   ",
                    pistorm_pc_ring_get(192 + k));
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[STRAM] alias=%d memcfg=$%02X act=%uK+%uK cfg=%uK+%uK\n",
            g_stram_alias, g_stram_memcfg,
            g_stram_act[0] >> 10, g_stram_act[1] >> 10,
            g_stram_cfgb[0] >> 10, g_stram_cfgb[1] >> 10);

    /* the stack the CPU was on, if it is in ST-RAM */
    uae_u32 a7 = regs.regs[15];
    if (a7 < ST_RAM_SIZE - 64) {
        fprintf(stderr, "[GUEST] stack @%08X:", a7);
        for (uae_u32 j = 0; j < 64; j += 4)
            fprintf(stderr, " %08X", stram_be32(a7 + j));
        fprintf(stderr, "\n");
    }

    /* name the poisoned slots: scan low RAM for the wild high-byte
     * pattern the crash keeps landing on */
    int hits = 0;
    for (uae_u32 a = 0; a < 0x10000 && hits < 16; a += 2) {
        uae_u32 v = stram_be32(a);
        if ((v & 0xFF000000u) == 0x26000000u) {
            fprintf(stderr, "[GUEST] $26xxxxxx-value at %05X: %08X\n", a, v);
            hits++;
        }
    }
    if (!hits)
        fprintf(stderr, "[GUEST] no $26xxxxxx values in low 64K\n");
}

static inline uae_u16 stram_be16(uaecptr a)
{
    return ((uae_u16)natmem_offset[a] << 8) |
           (uae_u16)natmem_offset[a + 1];
}

static inline void stram_refresh_physbase(void)
{
    if (natmem_offset)
        rtg.vram_base = stram_be32(0x44e) & 0x00FFFFFEu;
}

static inline void stram_snoop_lowram(uaecptr a, int sz)
{
    a &= 0x00FFFFFFu;
    uae_u32 end = (uae_u32)a + (uae_u32)sz;
    if (!natmem_offset)
        return;

    if (a == 0x448u)
        rtg.PAL = (uae_u8)stram_be16(0x448);
    if (a == 0x44cu) {
        uae_u8 mode = (uae_u8)stram_be16(0x44c);
        if (rtg.shift_mode != mode) {
            rtg.shift_mode = mode;
            rtg.res_changed = 1;
        }
    }
    if (a < 0x452u && end > 0x44eu)
        stram_refresh_physbase();
}

/* PISTORM_VID_DEBUG=1: trace shifter register writes (LIVE bank-layer
 * copy - the emulator.c snoops are legacy-path and compiled out). */
static inline int vid_dbg(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("PISTORM_VID_DEBUG");
        v = (e && *e == '1') ? 1 : 0;
    }
    return v;
}

static inline void vid_dbg_w(uint32_t a, uint32_t value)
{
    if (vid_dbg())
        fprintf(stderr, "[vid] W %06X=%02X\n", a, value & 0xFFu);
}

/* Stale-value guard for 'shifter ste' mode: an OS that believes the
 * machine is an ST sets screens by writing ONLY hi/mid and never clears
 * $FF820D (EmuTOS's boot probe leaves residue there -> skewed desktop).
 * A hi/mid write clears $FF820D and nothing else - exactly what the STE
 * shifter does. Line width ($FF820F) and fine scroll ($FF8265) survive
 * base writes on the STE and must here: FastBobs writes $FF820F=$30
 * (256-byte lines) ONCE, then flips buffers with hi/mid every VBL;
 * clearing all three threw the line width away every frame and HDMI
 * showed the 256-byte screen at 160 bytes a line (bobs in stripes).
 * Line width / fine scroll a finished program leaves set are dropped at
 * its Pterm instead (emulator.c pistorm_ste_extras_reset). */
static inline void st_video_ste_extras_clear(void)
{
    rtg.low = 0;
}

static void st_rez_sync_trace(uint32_t a, uint8_t v);

static inline void st_video_snoop8(uint32_t address, uint8_t value)
{
    uint32_t a = address & 0x00FFFFFFu;

    if (a == 0x00FF8201u) {
        rtg.high = value;
        st_video_ste_extras_clear();
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF8203u) {
        rtg.mid = value;
        st_video_ste_extras_clear();
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF820Du) {
        rtg.low = value;
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF820Fu) {
        rtg.linewidth = value;      /* STE: extra words per scanline */
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF8265u) {
        rtg.hscroll = value & 0x0Fu; /* STE: fine horizontal scroll */
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF8260u) {
        rtg.shift_mode = value;
        rtg.hw_rez = value;          /* hardware truth for the renderer */
        st_rez_sync_trace(a, value);
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF820Au) {
        st_rez_sync_trace(a, value);
    }
    else if (a >= 0x00FF8240u && a < 0x00FF8260u) {
        /* a byte of a palette entry: even address = the high byte (red),
         * odd = the low byte (green, blue). Used to be dropped, so a
         * move.b into the palette reached the real chip and not the
         * palette shadow (Atari field-service cart: menu text in colour 1
         * drawn as 000 - black on blue - while the ST monitor showed it).
         * The beam-exact mirror logs byte writes itself (shm_io_write);
         * the shadow still serves guest palette reads and the old mirror. */
        unsigned i = (a - 0x00FF8240u) >> 1;
        uint16_t w = st_palette[i];
        w = (a & 1) ? (uint16_t)((w & 0xFF00u) | value)
                    : (uint16_t)((w & 0x00FFu) | ((uint16_t)value << 8));
        st_palette[i] = w;
        st_palette_log(i, w);
    }
}

/* GLUE mode changes are rare (a handful per boot) and are exactly what
 * the 71.4Hz investigations need timestamped - so this trace is ALWAYS
 * on. REZ $FF8260 = 2 means someone put the GLUE into mono/hi-res
 * timing (71.4Hz VBL); SYNC $FF820A bit1 selects 50/60Hz. The printed
 * t= matches the [dmasnd] SUM clock so the two logs line up directly. */
/* The rate the GLUE is producing right now, published for the render
 * thread. 0.0 means "not established yet" - nothing has written REZ or
 * SYNC - and the consumer must treat that as do-nothing so the HDMI mode
 * is never switched on a guess during boot. Written only here (guest
 * write path, single writer); read by render_frame. */
extern "C" { volatile double pistorm_guest_hz = 0.0; }

extern "C" uae_u32 pistorm_guest_pc(void);      /* cpu/newcpu.cpp */
extern "C" int pistorm_addr24;                  /* jit_glue.cpp   */

static void st_rez_sync_trace(uint32_t a, uint8_t v)
{
    static uint8_t last_rez = 0xFF, last_sync = 0xFF;
    struct timespec ts;
    double hz;
    if (a == 0x00FF8260u) { if (v == last_rez)  return; last_rez  = v; }
    else                  { if (v == last_sync) return; last_sync = v; }

    /* Mono/hi-res timing is 71.4Hz whatever SYNC says; otherwise SYNC
     * bit1 picks 50 or 60. Only publish once the deciding register has
     * actually been seen - 0xFF is the never-written marker. */
    hz = 0.0;
    if (last_rez != 0xFF && (last_rez & 3) == 2)
        hz = 71.4;
    else if (last_sync != 0xFF)
        hz = (last_sync & 2) ? 50.0 : 60.0;
    if (hz > 0.0)
        pistorm_guest_hz = hz;
    /* NOTE this print spent its life inside "#if (0)" while the comment
     * above the function said "ALWAYS on" - so every conclusion of the
     * form "no REZ line, therefore TOS never switched resolution" was
     * built on a trace that could not print. Runtime-gated now; the
     * writes are deduplicated above and number a handful per boot, so
     * the gate is the only cost. */
    /* Was a bare getenv() presence test, so PISTORM_MFP_DEBUG=0 silenced
     * mfp_trace() below but left this one printing. One flag now. */
    if (pst_dbg_mfp) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        fprintf(stderr, "[vid] t=%llu.%03llus %s write = 0x%02X pc=%08X%s  guest=%.1fHz\n",
                (unsigned long long)ts.tv_sec,
                (unsigned long long)(ts.tv_nsec / 1000000L),
                (a == 0x00FF8260u) ? "REZ  $FF8260" : "SYNC $FF820A", v,
                pistorm_guest_pc(),
                (a == 0x00FF8260u && (v & 3) == 2) ? "  << MONO/71.4Hz" : "",
                hz);
    }
}

/* The legacy dispatcher in emulator.c updates rtg.shift_mode itself and
 * never came through here, so resolution changes taken on that route
 * were invisible to both the trace and the guest-Hz publication. It now
 * calls this. */
extern "C" void pistorm_rez_sync_trace(uint32_t a, uint8_t v)
{
    st_rez_sync_trace(a, v);
}

static inline void st_video_snoop16(uint32_t address, uint16_t value)
{
    uint32_t a = address & 0x00FFFFFFu;

    if (a == 0x00FF8200u) {
        rtg.high = (uint8_t)value;
        st_video_ste_extras_clear();
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF8202u) {
        rtg.mid = (uint8_t)value;
        st_video_ste_extras_clear();
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF820Cu) {
        rtg.low = (uint8_t)value;
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF820Eu) {
        rtg.linewidth = (uint8_t)value;
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF8264u) {
        rtg.hscroll = (uint8_t)(value & 0x0Fu);
        vid_dbg_w(a, value);
    }
    else if (a == 0x00FF8260u) {
        rtg.shift_mode = (uint8_t)(value >> 8);
        /* The HDMI renderer reads ONLY hw_rez (et4000.c render loop and
         * the VBL snapshot). The byte and long paths set it; this word
         * path did not, so a `move.w`/`clr.w` to $FF8260 changed the real
         * Shifter but left HDMI decoding the screen at the previous
         * resolution - TOS writes rez with move.b and never hit it, code
         * that runs before TOS (a diagnostic cartridge) can. */
        rtg.hw_rez = (uint8_t)(value >> 8);
        st_rez_sync_trace(a, (uint8_t)(value >> 8));
        vid_dbg_w(a, value >> 8);
    }
    else if (a == 0x00FF820Au) {
        st_rez_sync_trace(a, (uint8_t)(value >> 8));
    }
    else if (a >= 0x00FF8240u && a < 0x00FF8260u) {
        st_palette[(a - 0x00FF8240u) >> 1] = value;
        st_palette_log((a - 0x00FF8240u) >> 1, value);
        rt_palette((a - 0x00FF8240u) >> 1, value);
    }
}

static inline void st_video_snoop32(uint32_t address, uint32_t value)
{
    uint32_t a = address & 0x00FFFFFFu;

    if (a == 0x00FF8200u) {
        rtg.high = (uint8_t)(value >> 16);
        rtg.mid = (uint8_t)value;
        st_video_ste_extras_clear();
        vid_dbg_w(a, value >> 16);
        vid_dbg_w(a + 2, value);
    } else if (a == 0x00FF820Cu) {
        rtg.low = (uint8_t)(value >> 16);
        rtg.linewidth = (uint8_t)value;   /* long write spans $0C..$0F */
        vid_dbg_w(a, value >> 16);
        vid_dbg_w(a + 2, value);
    } else if (a >= 0x00FF8240u && a < 0x00FF8260u) {
        unsigned i = (a - 0x00FF8240u) >> 1;
        st_palette[i] = (uint16_t)(value >> 16);
        st_palette_log(i, (uint16_t)(value >> 16));
        rt_palette(i, (uint16_t)(value >> 16));
        if (i + 1 < 16) {
            st_palette[i + 1] = (uint16_t)value;
            st_palette_log(i + 1, (uint16_t)value);
            rt_palette(i + 1, (uint16_t)value);
        } else
            /* $FF825E: palette 15 in the high word, the low word lands on
             * $FF8260 - the resolution register. This used to be dropped,
             * so a rez written with a move.l reached the real GLUE but
             * neither the trace nor the HDMI mirror: the machine ran
             * 71.4 Hz timing while the picture looked low-res. */
            st_video_snoop8(0x00FF8260u, (uint8_t)(value >> 8));
    } else if (a == 0x00FF8260u) {
        /* rez in the high byte; $FF8262 (low word) has no register on an ST */
        st_video_snoop8(a, (uint8_t)(value >> 24));
    } else if (a == 0x00FF8208u) {
        /* long over $FF8208..$FF820B: $820A (sync) sits in the low word */
        st_video_snoop8(0x00FF820Au, (uint8_t)(value >> 8));
    }
}

static inline uae_u32 stram_screen_base(void)
{
    uae_u32 regbase = (((uae_u32)rtg.high) << 16) |
                      (((uae_u32)rtg.mid) << 8) |
                      ((uae_u32)rtg.low & 0xFEu);
    if (regbase && regbase < ST_RAM_SIZE)
        return regbase;

    if (rtg.vram_base && rtg.vram_base < ST_RAM_SIZE)
        return rtg.vram_base & 0x00FFFFFEu;

    if (natmem_offset) {
        uae_u32 physbase = stram_be32(0x44e) & 0x00FFFFFEu;
        if (physbase && physbase < ST_RAM_SIZE)
            return physbase;
    }

    return 0;
}

static inline int stram_range_overlaps(uaecptr a, int sz, uae_u32 start, uae_u32 len)
{
    uae_u32 end = (uae_u32)a + (uae_u32)sz;
    uae_u32 win_end = start + len;
    return a < win_end && end > start;
}

static inline int stram_needs_bus_write(uaecptr a, int sz)
{
    a &= 0x00FFFFFFu;
    if (a >= ST_RAM_SIZE)
        return 0;                 /* Falcon 14MB: no board RAM up there */
    if (!emulator_config_stram_cache_enabled())
        return 1;

    if (a < STRAM_LOW_WRITE_THROUGH_SIZE)
        return 1;

    uae_u32 screen = stram_screen_base();
    if (screen && stram_range_overlaps(a, sz, screen, STRAM_SCREEN_WRITE_THROUGH_SIZE)) {
        /* The screen is written through so the real Shifter can show it.
         * While PSVIDEL has the display (a Falcon or SV mode on HDMI) the
         * real Shifter shows nothing anyone looks at, and the write-through
         * was most of a Falcon game's frame time: Beats of Rage draws a
         * 150 KB screen a frame, and each of those words crossed the bus. */
        return !psvidel_active() && !pistorm_hdmi_only();
    }

    return 0;
}

/* The bank map itself (memory.cpp is not compiled). get_mem_bank(addr) ==
 * *mem_banks[addr>>16]. Neither stubs nor this file defined it before — both
 * comments pointed at the other. jit_mem_init() below fills every slot
 * (dummy_bank for unmapped space) so no entry is ever NULL at run time. */
addrbank *mem_banks[MEMORY_BANKS];

extern const uint8_t *pistorm_rom_ptr; // your loaded ROM bytes (m68k order)
extern uint32_t pistorm_rom_start, pistorm_rom_end;

#ifdef __cplusplus
extern "C"
{
#endif

    extern bool tt_ram_available;
    extern uint32_t tt_ram_size;
    extern ET4KADDRESSES_s *et4k_addr_ptr;

#ifdef __cplusplus
}
#endif

/* ------------------------------------------------------------------ */
/* SMC: per-4KB "page produced compiled code" bitmap                   */
/* ------------------------------------------------------------------ */
#define PAGE_SHIFT 12
static uint8_t code_page[GUEST_RESERVE >> PAGE_SHIFT]; // 8KB table for 32MB

/* ------------------------------------------------------------------ */
/* TT-RAM SMC: host write-protection of pages that produced code        */
/* ------------------------------------------------------------------ */
/* ST-RAM stores go through lo_/stram_ handlers that call pistorm_smc(), so
 * code modified in ST-RAM is caught. TT-RAM stores are inlined by the JIT
 * (that is the whole point of TT-RAM) and nothing watched them: a guest
 * that writes fresh code into TT-RAM it has executed before - XVDI regenerates
 * its 256-colour drawing routines into the same Malloc'd buffer on a mode
 * change - ran the STALE translation. Real 68030s get away with no cache
 * flush because their I-cache is 256 bytes; the translation cache is not.
 *
 * So: when compile_block() records a TT-RAM page as code, mprotect() its
 * host page read-only. The next guest store to it SIGSEGVs; the handler
 * makes the page writable again, drops its code mark, does the same lazy
 * flush pistorm_smc() does, and returns so the store re-executes. Blocks
 * from that page fail their checksum on next entry and are recompiled.
 *
 * Pages that keep faulting (code and hot data sharing a 4 KB page) are
 * given up on after TTSMC_MAX_FAULTS - protected no more, logged once - so
 * a pathological layout costs a bounded number of signals, not a stall.
 * PISTORM_TTSMC=0 disables the mechanism for A/B. */
#include <signal.h>
#define TTSMC_MAX_FAULTS 32
static uint8_t  ttsmc_prot[GUEST_RESERVE >> PAGE_SHIFT];   /* page is mprotect(PROT_READ) */
static uint8_t  ttsmc_faults[GUEST_RESERVE >> PAGE_SHIFT]; /* faults taken on this page */
static int      ttsmc_enabled = -1;
static struct sigaction ttsmc_prev_sa;
static unsigned ttsmc_stat_prot, ttsmc_stat_fault, ttsmc_stat_gaveup;

static void ttsmc_sigsegv(int sig, siginfo_t *si, void *uctx)
{
    extern uint32_t tt_ram_size;
    uintptr_t a = (uintptr_t)si->si_addr;
    uintptr_t base = (uintptr_t)natmem_offset;
    if (natmem_offset && a >= base + TT_RAM_BASE && a < base + TT_RAM_BASE + tt_ram_size) {
        uae_u32 g = (uae_u32)(a - base);
        uae_u32 pg = g >> PAGE_SHIFT;
        if (ttsmc_prot[pg]) {
            mprotect(natmem_offset + (pg << PAGE_SHIFT), 1u << PAGE_SHIFT, PROT_READ | PROT_WRITE);
            ttsmc_prot[pg] = 0;
            code_page[pg] = 0;
            ttsmc_stat_fault++;
            if (ttsmc_faults[pg] < 255)
                ttsmc_faults[pg]++;
            if (ttsmc_faults[pg] == TTSMC_MAX_FAULTS) {
                ttsmc_stat_gaveup++;
                fprintf(stderr, "[TTSMC] page %08X: %d code/data faults - no longer protected "
                        "(self-modifying code on this page is now undetected)\n",
                        pg << PAGE_SHIFT, TTSMC_MAX_FAULTS);
            }
            cache_invalidate();          /* lazy flush: blocks re-verify by checksum */
            return;                      /* re-execute the store */
        }
    }
    /* Not ours: hand on to whatever was installed before (default: die). */
    if (ttsmc_prev_sa.sa_flags & SA_SIGINFO && ttsmc_prev_sa.sa_sigaction)
        ttsmc_prev_sa.sa_sigaction(sig, si, uctx);
    else if (ttsmc_prev_sa.sa_handler == SIG_IGN)
        return;
    else if (ttsmc_prev_sa.sa_handler != SIG_DFL && ttsmc_prev_sa.sa_handler)
        ttsmc_prev_sa.sa_handler(sig);
    else {
        signal(SIGSEGV, SIG_DFL);        /* returning re-faults with the default action */
    }
}

static void ttsmc_init(void)
{
    const char *e = getenv("PISTORM_TTSMC");
    ttsmc_enabled = !(e && *e == '0');
    if (!ttsmc_enabled) {
        fprintf(stderr, "[TTSMC] disabled (PISTORM_TTSMC=0) - TT-RAM self-modifying code undetected\n");
        return;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ttsmc_sigsegv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, &ttsmc_prev_sa);
    PS_INFO("[TTSMC] TT-RAM code pages write-protected on the host; guest stores to them flush the JIT\n");
}

extern "C" void pistorm_ttsmc_stats(unsigned *prot, unsigned *faults, unsigned *gaveup)
{
    if (prot)   *prot   = ttsmc_stat_prot;
    if (faults) *faults = ttsmc_stat_fault;
    if (gaveup) *gaveup = ttsmc_stat_gaveup;
}

extern void pistorm_mark_code(uaecptr pc) // call from compile_block()
{
    if (pc >= GUEST_RESERVE)
        return;
    uae_u32 pg = pc >> PAGE_SHIFT;
    code_page[pg] = 1;

    if (pc < TT_RAM_BASE)
        return;
    if (ttsmc_enabled < 0)
        ttsmc_init();
    if (!ttsmc_enabled || ttsmc_prot[pg] || ttsmc_faults[pg] >= TTSMC_MAX_FAULTS)
        return;
    if (mprotect(natmem_offset + (pg << PAGE_SHIFT), 1u << PAGE_SHIFT, PROT_READ) == 0) {
        ttsmc_prot[pg] = 1;
        ttsmc_stat_prot++;
    }
}

static inline void pistorm_smc(uaecptr addr, int sz)
{
    uae_u32 first_page, last_page;

    if (addr >= GUEST_RESERVE)
        return;

    first_page = addr >> PAGE_SHIFT;
    if (code_page[first_page]) {
        cache_invalidate(); // coarse but correct; targeted later
        return;
    }

    last_page = (addr + sz - 1) >> PAGE_SHIFT;
    if (last_page != first_page && code_page[last_page])
        cache_invalidate(); // coarse but correct; targeted later
}

extern "C" void pistorm_dma_from_stram(uint32_t addr, uint8_t *dst, uint32_t n)
{
    if (addr < g_stram_top && n <= g_stram_top - addr)
        memcpy(dst, natmem_offset + addr, n);
}

/* DMA path (fdc.c) calls this so the mirror stays coherent with bus DMA-in */
extern "C" void pistorm_dma_to_stram(uaecptr addr, const uint8_t *src, uint32_t n)
{
    if (addr < g_stram_top && n <= g_stram_top - addr)
        memcpy(natmem_offset + addr, src, n);
    pistorm_smc(addr, n);
}

/* ====================================================================== *
 * pistorm_bank_profile.inc.cpp
 * --------------------------------------------------------------------- *
 * Drop-in handler-bank profiler. Paste this block into pistorm_natmem.cpp
 * ABOVE the bank handlers (e.g. just after the fc_data()/fc_prog() helpers),
 * then add the PROF_* hooks shown at the bottom into the dm_* / io_* / sr_*
 * handlers. Build with -DPISTORM_BANK_PROFILE to enable; with the define
 * absent every hook compiles to nothing, so you can leave the hooks in
 * permanently at zero cost.
 *
 * Find the pid (ps aux | grep emulator) and:   kill -USR1 <pid>
 * to print: total reads/writes per bank, and the top-N hottest 64KB pages
 * across ALL handler banks — i.e. exactly where your bus cycles are going.
 * ====================================================================== */
#ifdef PISTORM_BANK_PROFILE
#include <signal.h>
#include <stdio.h>
#include <stdint.h>

static uint64_t prof_dummy_r = 0, prof_dummy_w = 0;
static uint64_t prof_io_r = 0, prof_io_w = 0;
static uint64_t prof_ide_r = 0, prof_ide_w = 0;
static uint64_t prof_fdd_r = 0, prof_fdd_w = 0;
static uint64_t prof_stram_w = 0;     /* ST-RAM writes go to the bus too */
static uint32_t prof_page_r[0x10000]; /* per-64KB-page read hits  */
static uint32_t prof_page_w[0x10000]; /* per-64KB-page write hits */

#define PROF_DUMMY_R(a)                      \
    do                                       \
    {                                        \
        prof_dummy_r++;                      \
        prof_page_r[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_DUMMY_W(a)                      \
    do                                       \
    {                                        \
        prof_dummy_w++;                      \
        prof_page_w[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_IO_R(a)                         \
    do                                       \
    {                                        \
        prof_io_r++;                         \
        prof_page_r[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_IO_W(a)                         \
    do                                       \
    {                                        \
        prof_io_w++;                         \
        prof_page_w[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_IDE_R(a)                        \
    do                                       \
    {                                        \
        prof_ide_r++;                        \
        prof_page_r[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_IDE_W(a)                        \
    do                                       \
    {                                        \
        prof_fdd_w++;                        \
        prof_page_w[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_FDD_R(a)                        \
    do                                       \
    {                                        \
        prof_fdd_r++;                        \
        prof_page_r[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_FDD_W(a)                        \
    do                                       \
    {                                        \
        prof_ide_w++;                        \
        prof_page_w[((a) >> 16) & 0xffff]++; \
    } while (0)
#define PROF_STRAM_W(a)                      \
    do                                       \
    {                                        \
        prof_stram_w++;                      \
        prof_page_w[((a) >> 16) & 0xffff]++; \
    } while (0)

static void prof_dump_top(const char *tag, uint32_t *tbl)
{
    /* Non-destructive top-16: snapshot-free, just scan 16 times. 64K scans
     * are nothing next to how long you've been running. */
    for (int k = 0; k < 16; k++)
    {
        uint32_t best = 0;
        int bi = -1;
        for (int i = 0; i < 0x10000; i++)
            if (tbl[i] > best)
            {
                best = tbl[i];
                bi = i;
            }
        if (bi < 0 || best == 0)
            break;
        fprintf(stderr, "[PROF] %s page %04X0000  hits=%u\n", tag, (unsigned)bi, best);
        tbl[bi] = 0; /* consume so the next pass finds the next */
    }
}

extern "C" void pistorm_bank_profile_dump(int sig)
{
    (void)sig;
    fprintf(stderr,
            "\n[PROF] ===== handler-bank totals =====\n"
            "[PROF] dummy  reads=%llu writes=%llu\n"
            "[PROF] io     reads=%llu writes=%llu\n"
            "[PROF] ide    reads=%llu writes=%llu\n"
            "[PROF] stram  writes=%llu (write-through to bus)\n"
            "[PROF] ----- hottest read pages -----\n",
            (unsigned long long)prof_dummy_r, (unsigned long long)prof_dummy_w,
            (unsigned long long)prof_io_r, (unsigned long long)prof_io_w,
            (unsigned long long)prof_ide_r, (unsigned long long)prof_ide_w,
            (unsigned long long)prof_stram_w);
    prof_dump_top("R", prof_page_r);
    fprintf(stderr, "[PROF] ----- hottest write pages -----\n");
    prof_dump_top("W", prof_page_w);
    fprintf(stderr, "[PROF] ================================\n\n");
    fflush(stderr);
    /* counters left as-is except the consumed top entries; call again later
     * to see the next tier, or wire a reset if you prefer windowed sampling. */
}

/* Call once from jit_mem_init() (or main) to arm the SIGUSR1 dumper. */
extern "C" void pistorm_bank_profile_init(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = pistorm_bank_profile_dump;
    sigaction(SIGUSR1, &sa, NULL);
    fprintf(stderr, "[PROF] bank profiler armed: kill -USR1 %d to dump\n", (int)getpid());
}
#else
#define PROF_DUMMY_R(a) ((void)0)
#define PROF_DUMMY_W(a) ((void)0)
#define PROF_IO_R(a) ((void)0)
#define PROF_IO_W(a) ((void)0)
#define PROF_IDE_R(a) ((void)0)
#define PROF_IDE_W(a) ((void)0)
#define PROF_FDD_R(a) ((void)0)
#define PROF_FDD_W(a) ((void)0)
#define PROF_STRAM_W(a) ((void)0)
static inline void pistorm_bank_profile_init(void) {}
#endif

/* ---------------------------------------------------------------------- *
 * Hook placement (add the first line of each handler body):
 *
 *   dm_lget/wget/bget:  PROF_DUMMY_R(a);
 *   dm_lput/wput/bput:  PROF_DUMMY_W(a);
 *   io_lget/wget/bget:  PROF_IO_R(a);
 *   io_lput/wput/bput:  PROF_IO_W(a);
 *   sr_lput/wput/bput:  PROF_STRAM_W(a);   // optional: catch RAM write-through
 *
 * And in jit_mem_init(), once:  pistorm_bank_profile_init();
 * ---------------------------------------------------------------------- */

/* Guest-COHERENT word access for host modules (STBOX real-FDC pump).
 * ST-RAM reads are served Pi-side with write-through, so a raw ps_write
 * changes the real chips but not what the guest reads - a mutual-
 * exclusion variable written that way is invisible to the guest. These
 * go through the banked accessors: Pi-side copy AND write-through. CPU
 * thread only. */
extern "C" uint16_t pistorm_guest_get_word(uint32_t a) { return get_word(a); }
extern "C" void pistorm_guest_put_word(uint32_t a, uint16_t v) { put_word(a, v); }

/* FC: drive the bus function-code from supervisor bit + access space */
static inline void fc_data(void) { fc = regs.s ? 0x5 : 0x1; } // 5 = supervisor data, 1 = user data
static inline void fc_prog(void) { fc = regs.s ? 0x6 : 0x2; } // 6 = supervisor program, 2 = user program

/* ps_protocol sets g_buserr when the addressed device never returns DTACK
 * (undecoded address on the real ST bus). The JIT engine acts on it HERE,
 * after the bus cycle has fully unwound — not inside ps_read, which is shared
 * with the interpreter/devices. hardware_exception2() raises a real 68k
 * vector-2 bus error: in JIT-compiled code it longjmps to the run loop
 * (JIT_HAS_BUS_ERROR_RECOVERY), in the interpreter it THROWs — either way it
 * does NOT return here. g_buserr is sticky, so clear it before raising. */
extern volatile uint8_t g_buserr;
/* MFP GPIP ($FFFA01) read with a retry on bus error.
 *
 * A real ST never bus-errors an MFP read. On the PiStorm one can come back
 * flagged when the read overlaps the DMA chip taking the bus: firmware
 * 252/253 report PI_BERR if BGACK appears during our cycle, because the
 * data that cycle latched is the DMA's, not the MFP's. GPIP is exactly what
 * an ACSI driver polls in a tight loop WHILE the DMA runs (Putnik's driver:
 * BTST #5,$FFFFFA01 at $12AE6), so that is where it lands - as two bombs,
 * intermittently, mid-boot. The cycle is safe to repeat (GPIP has no read
 * side effects), so repeat it; only a BERR that survives three retries is
 * passed on to the guest as a real one. */
static unsigned mfp_gpip_berr_retries;
extern "C" void hdc_trace_tcdr(uint8_t v, int berr);   /* fdd/atari_fdd.c */

static inline void mfp_berr_note(uaecptr a)
{
    if (mfp_gpip_berr_retries++ < 32)
        fprintf(stderr, "[MFP] read $%06X bus error (arbitration overlap?) "
                "- retrying, %u so far\n", (unsigned)a, mfp_gpip_berr_retries);
}

static inline uae_u8 mfp_gpip_read(uaecptr a)
{
    uae_u8 v = ps_read_8(a);
    for (int i = 0; g_buserr && i < 3; i++) {
        mfp_berr_note(a);
        g_buserr = 0;
        v = ps_read_8(a);
    }
    return v;
}

/* Every other MFP register, same reason. HDDRIVER's ACSI wait loop
 * (HDDRIVER.SYS $177A/$1BB2/$2928) reads GPIP and then Timer C data
 * ($FFFA23) to count its timeout, back to back, for the whole of a DMA
 * transfer - the overlap lands on the TCDR read as often as on GPIP, and
 * that one went to the guest as a bus error: two bombs mid-transfer
 * (Pexec of a file from C: halted the CPU, a 64 KB HDDRUTIL write was
 * abandoned without its status). Not the USART data register
 * ($FFFA2F): reading it pops the receive buffer, so it is not repeated. */
static inline bool mfp_read_repeatable(uaecptr a)
{
    return (a | 1u) != 0x00FFFA2Fu;
}

static inline uae_u8 mfp_read8_retry(uaecptr a)
{
    uae_u8 v = ps_read_8(a);
    for (int i = 0; g_buserr && i < 3 && mfp_read_repeatable(a); i++) {
        mfp_berr_note(a);
        g_buserr = 0;
        v = ps_read_8(a);
    }
    return v;
}

static inline uae_u16 mfp_read16_retry(uaecptr a)
{
    uae_u16 v = ps_read_16(a);
    for (int i = 0; g_buserr && i < 3 && mfp_read_repeatable(a); i++) {
        mfp_berr_note(a);
        g_buserr = 0;
        v = ps_read_16(a);
    }
    return v;
}

static inline void pistorm_buserr(uaecptr a, uae_u32 v, bool read, int size)
{
    if (g_buserr)
    {
        hardware_exception2(a, v, read, false, size);
    }
}

/* ================================================================== */
/* Dummy bank — catch-all for unmapped space so no mem_banks[] slot is  */
/* ever NULL (a NULL entry => the JIT dereferences a null addrbank and   */
/* SIGSEGVs at a small offset). Routes to the bus like io_bank, but logs */
/* the first handful of accesses so we can see what guest address an     */
/* unmapped touch was aimed at (e.g. 32-bit Atari I/O at 0xFFFF8xxx).     */
/* ================================================================== */

#define DUMMY_LOG_LIMIT 256
static int dummy_log_n = 0;
static inline int dummy_log_ok(void) { return dummy_log_n < DUMMY_LOG_LIMIT ? (++dummy_log_n, 1) : 0; }
/* diagnostics: undecoded-space touches the dummy bank swallowed */
volatile uae_u32 pistorm_dm_berr_addr, pistorm_dm_berr_count;

/* Undecoded high space (>=16MB, not an 0xFFxxxxxx alias) reads 0 and
 * sinks writes - SILENTLY, no bus error. This is a deliberate platform
 * contract, not an oversight: this EmuTOS sizes FastRAM by probing past
 * TT-RAM top with NO berr catcher installed (it never needed one here),
 * so raising "hardware-correct" TT-style bus errors panics the boot
 * (field report: Panic addr=090FFFFF pc=00E12558). Software that sizes
 * by write/readback still terminates correctly on the constant 0. */
static inline bool dm_bus_addr(uaecptr *a)
{
    /* 24-BIT MAP (no TT-RAM, no addr32): a 68000 has no A24-A31, so
     * there is no high space and the silent-zero contract below cannot
     * apply - $015FA89C IS $5FA89C. Without this mask, a wild jump into
     * a 24-bit mirror of undecoded space (field case 15 Oct: Bad Apple
     * landed at $015FA89C) fetched silent zeros and slid ~8 MB of
     * ori.b #0,d0 into the ROM mirror and a cold reboot, where a real ST
     * takes a bus error on the first fetch. Masked, the access goes to
     * the real bus and the GLUE's own BERR answers it. */
    if (pistorm_addr24)
        *a &= 0x00FFFFFF;
    else if ((*a & 0xFF000000) == 0xFF000000)
        *a &= 0x00FFFFFF;
    if ((*a & 0xFF000000) == 0)
        return true;
    pistorm_dm_berr_addr = *a;
    pistorm_dm_berr_count++;
    return false;
}

static inline uae_u32 ps_bus_lget(uaecptr a)
{
    uae_u32 hi = ps_read_16(a);
    uae_u32 lo = ps_read_16(a + 2);
    return (hi << 16) | (lo & 0xffff);
}

static inline void ps_bus_lput(uaecptr a, uae_u32 v)
{
    ps_write_16(a, (uae_u16)(v >> 16));
    ps_write_16(a + 2, (uae_u16)v);
}

static int pistorm_blitter_real_bus = 1;

/* Blitter handling mode for the $FF8A00 page:
 *   0 = off   (page hidden; guest bus error, like a machine with no blitter)
 *   1 = real  (pass-through to the real chip - needs bus arbitration in the
 *              CPLD, which the current bitstream does not have)
 *   2 = emu   (st_blitter.c software blitter over the natmem mirror; the
 *              real chip is never touched)                                  */
static int pistorm_blitter_mode = 2;

extern "C" void pistorm_set_blitter_mode(int mode)
{
    pistorm_blitter_mode = (mode >= 0 && mode <= 2) ? mode : 2;
    pistorm_blitter_real_bus = (pistorm_blitter_mode == 1) ? 1 : 0;
}

/* the mode in force: PSCTRL's PS_CFG_BLITTER hands it to the guest */
extern "C" int pistorm_get_blitter_mode(void)
{
    return pistorm_blitter_mode;
}

extern "C" void pistorm_set_blitter_enabled(int enabled)   /* legacy shim */
{
    pistorm_set_blitter_mode(enabled ? 2 : 0);
}

static inline int blitter_addr(uaecptr a)
{
    a &= 0x00FFFFFF;
    return a >= 0x00FF8A00u && a < 0x00FF8C00u;
}

static inline int blitter_real_bus_enabled(void)
{
    return pistorm_blitter_real_bus;
}

static inline int blitter_hide_addr(uaecptr a)
{
    return blitter_addr(a) && pistorm_blitter_mode == 0;
}

static inline int blitter_emulated(void)
{
    return pistorm_blitter_mode == 2;
}

static inline uae_u32 blitter_absent_value(int size)
{
    return size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu;
}

static uae_u8 blitter_shadow[0x40];

static inline uae_u16 blitter_shadow_w(unsigned off)
{
    return ((uae_u16)blitter_shadow[off] << 8) | blitter_shadow[off + 1];
}

static inline uae_u32 blitter_shadow_l(unsigned off)
{
    return ((uae_u32)blitter_shadow[off] << 24) |
           ((uae_u32)blitter_shadow[off + 1] << 16) |
           ((uae_u32)blitter_shadow[off + 2] << 8) |
           blitter_shadow[off + 3];
}

static void blitter_shadow_write(uaecptr a, uae_u32 v, int size)
{
    unsigned off = (unsigned)(a & 0x3f);
    if (!blitter_addr(a) || off + (unsigned)size > sizeof(blitter_shadow))
        return;

    if (size == 4)
    {
        blitter_shadow[off] = (uae_u8)(v >> 24);
        blitter_shadow[off + 1] = (uae_u8)(v >> 16);
        blitter_shadow[off + 2] = (uae_u8)(v >> 8);
        blitter_shadow[off + 3] = (uae_u8)v;
    }
    else if (size == 2)
    {
        blitter_shadow[off] = (uae_u8)(v >> 8);
        blitter_shadow[off + 1] = (uae_u8)v;
    }
    else
    {
        blitter_shadow[off] = (uae_u8)v;
    }
}

static void blitter_sync_dest(void)
{
    uae_u32 dst = blitter_shadow_l(0x32) & 0x00FFFFFEu;
    int dx = (int16_t)blitter_shadow_w(0x2e);
    int dy = (int16_t)blitter_shadow_w(0x30);
    uint32_t xcnt = blitter_shadow_w(0x36);
    uint32_t ycnt = blitter_shadow_w(0x38);

    if (!xcnt)
        xcnt = 65536;
    if (!ycnt)
        ycnt = 65536;
    if (!xcnt || !ycnt || xcnt > 4096 || ycnt > 4096)
        return;

    int64_t xlast = (int64_t)(xcnt - 1) * dx;
    int64_t ylast = (int64_t)(ycnt - 1) * dy;
    int64_t minoff = 0;
    int64_t maxoff = 2;

    if (xlast < minoff)
        minoff = xlast;
    if (xlast + 2 > maxoff)
        maxoff = xlast + 2;
    if (ylast < minoff)
        minoff = ylast;
    if (ylast + 2 > maxoff)
        maxoff = ylast + 2;
    if (xlast + ylast < minoff)
        minoff = xlast + ylast;
    if (xlast + ylast + 2 > maxoff)
        maxoff = xlast + ylast + 2;

    int64_t start64 = (int64_t)dst + minoff;
    int64_t end64 = (int64_t)dst + maxoff;
    if (end64 <= 0 || start64 >= ST_RAM_SIZE)
        return;
    if (start64 < 0)
        start64 = 0;
    if (end64 > ST_RAM_SIZE)
        end64 = ST_RAM_SIZE;

    uae_u32 start = (uae_u32)start64 & ~1u;
    uae_u32 end = ((uae_u32)end64 + 1u) & ~1u;
    if (end > ST_RAM_SIZE)
        end = ST_RAM_SIZE;
    if (end <= start)
        return;

    uint8_t old_fc = fc;
    fc = 5;
    for (uae_u32 p = start; p + 1 < end; p += 2)
    {
        g_buserr = 0;
        uae_u16 w = ps_read_16(p);
        if (g_buserr)
        {
            g_buserr = 0;
            break;
        }
        natmem_offset[p] = (uae_u8)(w >> 8);
        natmem_offset[p + 1] = (uae_u8)w;
    }
    fc = old_fc;
    pistorm_smc(start, end - start);
}

static void blitter_after_write(uaecptr a, uae_u32 v, int size)
{
    blitter_shadow_write(a, v, size);
    if (!blitter_addr(a))
        return;

    uae_u32 folded = a & 0x00FFFFFFu;
    if (folded <= 0x00FF8A3Cu && folded + (uae_u32)size > 0x00FF8A3Cu && (blitter_shadow[0x3c] & 0x80))
    {
        uint8_t old_fc = fc;
        fc = 5;
        for (unsigned i = 0; i < 100000; i++)
        {
            g_buserr = 0;
            if (!(ps_read_8(0x00FF8A3Cu) & 0x80) || g_buserr)
                break;
        }
        g_buserr = 0;
        fc = old_fc;
        blitter_sync_dest();
    }
}

#if ATARI_BLITTER_TRACE
static inline void blitter_trace(const char *op, uaecptr a, uae_u32 v, int size)
{
    static unsigned count;
    if (!blitter_addr(a) || count >= 64)
        return;
    count++;
    fprintf(stderr, "[BLITTER] %s%d %06X %0*X berr=%u\n",
            op, size * 8, (unsigned)(a & 0x00FFFFFFu),
            size * 2, (unsigned)v, (unsigned)g_buserr);
}
#else
#define blitter_trace(op, a, v, size) ((void)0)
#endif

#if ATARI_ACIA_TRACE
/* Runtime gate: `debug ikbd` in the cfg, or PISTORM_IKBD_DEBUG=1. Was
 * referenced but never defined, so the trace could not be compiled in. */
static inline int acia_trace_enabled(void)
{
    return pst_dbg_ikbd != 0;
}

static inline int acia_addr(uaecptr a)
{
    a &= 0x00FFFFFFu;
    return a >= 0x00FFFC00u && a < 0x00FFFC08u;
}

static inline void acia_trace(const char *op, uaecptr a, uae_u32 v, int size)
{
    static unsigned count;
    if (!acia_trace_enabled() || !acia_addr(a))
        return;
    /* A status read with RDRF clear is an idle poll. A guest that spins
     * on the status register (Basilisk II does) produces thousands a
     * second, which exhausted the old 256000-line cap in seconds and
     * made the trace look as if it had stopped. The 6850 sits on D8-D15,
     * so the register byte is the high byte of a word/long access. */
    const unsigned reg = a & 0x00FFFFFFu;
    const unsigned rb  = (size == 1) ? (v & 0xFFu)
                       : (size == 2) ? ((v >> 8) & 0xFFu)
                                     : ((v >> 24) & 0xFFu);
    if (op[0] == 'R' && (reg == 0x00FFFC00u || reg == 0x00FFFC04u) && !(rb & 0x01u))
        return;
    if (count >= 2000000)
    {
        if (count == 2000000)
        {
            count++;
            fprintf(stderr, "[ACIA] trace cap reached - further lines suppressed\n");
        }
        return;
    }
    count++;
    fprintf(stderr, "[ACIA] %s%d %06X -> %0*X berr=%u fc=%u\n",
            op, size * 8, (unsigned)(a & 0x00FFFFFFu),
            size * 2, (unsigned)v, (unsigned)g_buserr, (unsigned)fc);
}
#else
#define acia_trace(op, a, v, size) ((void)0)
#endif
/* reads: log the VALUE the bus returned, then raise BERR if undecoded */

// static uae_u32 dm_lget(uaecptr a){ fc_data(); uae_u32 v=m68k_read_memory_32(a); if(dummy_log_ok()) fprintf(stderr,"[DUMMY] lget @0x%08x -> 0x%08x%s\n",a,v,g_buserr?" BERR":""); pistorm_buserr(a,0,true,sz_long); return v; }
// static uae_u32 dm_wget(uaecptr a){ fc_data(); uae_u32 v=m68k_read_memory_16(a); if(dummy_log_ok()) fprintf(stderr,"[DUMMY] wget @0x%08x -> 0x%04x%s\n",a,v&0xffff,g_buserr?" BERR":""); pistorm_buserr(a,0,true,sz_word); return v; }
// static uae_u32 dm_bget(uaecptr a){ fc_data(); uae_u32 v=m68k_read_memory_8 (a); if(dummy_log_ok()) fprintf(stderr,"[DUMMY] bget @0x%08x -> 0x%02x%s\n",a,v&0xff,g_buserr?" BERR":""); pistorm_buserr(a,0,true,sz_byte); return v; }

// static void dm_lput(uaecptr a, uae_u32 v){ if(dummy_log_ok()) fprintf(stderr,"[DUMMY] lput @0x%08x = 0x%08x\n",a,v); fc_data(); m68k_write_memory_32(a, v); pistorm_buserr(a,v,false,sz_long); }
// static void dm_wput(uaecptr a, uae_u32 v){ if(dummy_log_ok()) fprintf(stderr,"[DUMMY] wput @0x%08x = 0x%04x\n",a,v&0xffff); fc_data(); m68k_write_memory_16(a, v); pistorm_buserr(a,v,false,sz_word); }
// static void dm_bput(uaecptr a, uae_u32 v){ if(dummy_log_ok()) fprintf(stderr,"[DUMMY] bput @0x%08x = 0x%02x\n",a,v&0xff); fc_data(); m68k_write_memory_8 (a, v); pistorm_buserr(a,v,false,sz_byte); }

static uae_u32 dm_lget(uaecptr a)
{
    PROF_DUMMY_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    uae_u32 v = m68k_read_memory_32(a);
    pistorm_buserr(a, 0, true, sz_long);
    return v;
#else
    g_buserr = 0;
    fc_data();
    if (!dm_bus_addr(&a))
        return 0;                  /* silent: see dm_bus_addr comment */
    uae_u32 v = ps_bus_lget(a);
    pistorm_buserr(a, 0, true, sz_long);
    return v;
#endif
}
static uae_u32 dm_wget(uaecptr a)
{
    PROF_DUMMY_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    uae_u32 v = m68k_read_memory_16(a);
    pistorm_buserr(a, 0, true, sz_word);
    return (uae_u16)v;
#else
    g_buserr = 0;
    fc_data();
    if (!dm_bus_addr(&a))
        return 0;                  /* silent: see dm_bus_addr comment */
    uae_u16 v = ps_read_16(a);
    pistorm_buserr(a, 0, true, sz_word);
    return v;
#endif
}
static uae_u32 dm_bget(uaecptr a)
{
    PROF_DUMMY_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    uae_u32 v = m68k_read_memory_8(a);
    pistorm_buserr(a, 0, true, sz_byte);
    return (uae_u8)v;
#else
    g_buserr = 0;
    fc_data();
    if (!dm_bus_addr(&a))
        return 0;                  /* silent: see dm_bus_addr comment */
    uae_u8 v = ps_read_8(a);
    pistorm_buserr(a, 0, true, sz_byte);
    return v;
#endif
}

/*
static uae_u32 dm_lget(uaecptr a){ PROF_DUMMY_R(a); fc_data(); a &= 0x00FFFFFF; uae_u32 v=ps_read_32(a); pistorm_buserr(a,0,true,sz_long); return v; }
static uae_u32 dm_wget(uaecptr a){ PROF_DUMMY_R(a); fc_data(); a &= 0x00FFFFFF; uae_u16 v=ps_read_16(a); pistorm_buserr(a,0,true,sz_word); return v; }
static uae_u32 dm_bget(uaecptr a){ PROF_DUMMY_R(a); fc_data(); a &= 0x00FFFFFF; uae_u8  v=ps_read_8 (a); pistorm_buserr(a,0,true,sz_byte); return v; }
*/

static void dm_lput(uaecptr a, uae_u32 v)
{
    PROF_DUMMY_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    m68k_write_memory_32(a, v);
    pistorm_buserr(a, v, false, sz_long);
#else
    g_buserr = 0;
    fc_data();
    if (!dm_bus_addr(&a))
        return;                    /* silent: see dm_bus_addr comment */
    ps_bus_lput(a, v);
    pistorm_buserr(a, v, false, sz_long);
#endif
}
static void dm_wput(uaecptr a, uae_u32 v)
{
    PROF_DUMMY_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    m68k_write_memory_16(a, v);
    pistorm_buserr(a, v, false, sz_word);
#else
    g_buserr = 0;
    fc_data();
    if (!dm_bus_addr(&a))
        return;                    /* silent: see dm_bus_addr comment */
    ps_write_16(a, (uint16_t)v);
    pistorm_buserr(a, v, false, sz_word);
#endif
}
static void dm_bput(uaecptr a, uae_u32 v)
{
    PROF_DUMMY_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    m68k_write_memory_8(a, v);
    pistorm_buserr(a, v, false, sz_byte);
#else
    g_buserr = 0;
    fc_data();
    if (!dm_bus_addr(&a))
        return;                    /* silent: see dm_bus_addr comment */
    ps_write_8(a, (uint8_t)v);
    pistorm_buserr(a, v, false, sz_byte);
#endif
}

/*
static void dm_lput(uaecptr a, uae_u32 v){ PROF_DUMMY_W(a); fc_data(); ps_write_32(a, v); pistorm_buserr(a,v,false,sz_long); }
static void dm_wput(uaecptr a, uae_u32 v){ PROF_DUMMY_W(a); fc_data(); ps_write_16(a, (uint16_t)v); pistorm_buserr(a,v,false,sz_word); }
static void dm_bput(uaecptr a, uae_u32 v){ PROF_DUMMY_W(a); fc_data(); ps_write_8 (a, (uint8_t)v); pistorm_buserr(a,v,false,sz_byte); }
*/
static int dm_check(uaecptr a, uae_u32 sz) { return 0; }//return a < 0x01000000; }                 // not directly addressable
static uae_u8 *dm_xlate(uaecptr a) { return natmem_offset + a; }           // never used (check=0)

addrbank pistorm_dummy_bank = {
    dm_lget,
    dm_wget,
    dm_bget,
    dm_lput,
    dm_wput,
    dm_bput,
    dm_xlate,
    dm_check,
    NULL,
    "pistorm dummy",
    "pistorm dummy",
    dm_lget,
    dm_wget,
    ABFLAG_RAM | ABFLAG_INDIRECT,
    S_READ,
    S_WRITE,
};

/* NOVA aliases VGA I/O ports 0x3C0..0x3DF into the ST I/O area at 0xFF83C0..0xFF83DF */
// static inline int vga_ioalias(uaecptr a){ uint32_t o = a & 0xFFFF; return o >= 0x83B0 && o <= 0x83DF; }

/* ================================================================== */
/* I/O bank — handler-routed, hits the bus via your existing dispatch  */
/* ================================================================== */
/*
static uae_u32 io_lget(uaecptr a){ PROF_IO_R(a); fc_data(); uae_u32 v=m68k_read_memory_32(a); pistorm_buserr(a,0,true,sz_long); return v; }
static uae_u32 io_wget(uaecptr a){ PROF_IO_R(a); fc_data(); uae_u32 v=m68k_read_memory_16(a); pistorm_buserr(a,0,true,sz_word); return (uint16_t)v; }
static uae_u32 io_bget(uaecptr a){ PROF_IO_R(a); fc_data(); uae_u32 v=m68k_read_memory_8 (a); pistorm_buserr(a,0,true,sz_byte); return (uint8_t)v; }
*/

/* Shifter palette read-back, $FF8240-$FF825F. On an ST/STF the unused bits
 * of a palette register (3, 7, 11 and 12-15) are not latched and read back
 * as bus noise; an STE/TT/Falcon returns exactly what was written. Software
 * written for the later machines takes the read-back at face value - XVDI
 * derives its console clear colour from palette 0 and painted the screen
 * with 0xCA3A (= a dark ST 9-bit value plus noise in every undefined bit)
 * on a 16-bit ET4000 screen. Every palette write is already snooped into
 * st_palette[] for the native display, so serve reads from that shadow,
 * masked to the 12 bits a real STE returns. PISTORM_PALETTE_BUS=1 restores
 * the raw bus read. */
static inline int palette_shadow_reads(void)
{
    static int en = -1;
    if (en < 0) { const char *e = getenv("PISTORM_PALETTE_BUS"); en = !(e && *e == '1'); }
    return en;
}
static inline int palette_addr(uae_u32 a) { return a >= 0x00FF8240u && a < 0x00FF8260u; }

static uae_u32 io_lget(uaecptr a)
{
    PROF_IO_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    uae_u32 v = m68k_read_memory_32(a);
    pistorm_buserr(a, 0, true, sz_long);
    return v;
#else
    g_buserr = 0;
    fc_data();
    a &= 0x00FFFFFF;
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT semantics: raise a guest bus error exactly like a
         * machine with no blitter, so TOS/EmuTOS's presence probe fails and
         * it uses software rendering. Returning a value here (old code) made
         * the probe detect a phantom blitter whose writes were swallowed -
         * desktop with no menus. */
        blitter_trace("H", a, 0, 4);
        hardware_exception2(a, 0, true, false, sz_long);
        return 0xFFFFFFFFu; /* not reached */
    }
    if (fdd_route_address(a))
        return fdd_io_read(a, 4);
    /* host-emulated STE DMA sound: serve reads from the register shadow
       (the range bus-errors on the real ST bus - hardware is host-side) */
    if (DMA_Sound_enabled && dmasnd_owns(a))
        return dmasnd_reg_read32(a);
    if (palette_addr(a) && palette_shadow_reads()) {
        unsigned i = (a - 0x00FF8240u) >> 1;
        uae_u32 hi = st_palette[i] & 0x0FFFu;
        uae_u32 lo = (i + 1 < 16) ? (st_palette[i + 1] & 0x0FFFu) : 0;
        pistorm_buserr(a, 0, true, sz_long);
        return (hi << 16) | lo;
    }
    uae_u32 v = ps_bus_lget(a);
    pistorm_buserr(a, 0, true, sz_long);
    acia_trace("R", a, v, 4);
    blitter_trace("R", a, v, 4);
    return v;
#endif
}
static uae_u32 io_wget(uaecptr a)
{
    PROF_IO_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    uae_u32 v = m68k_read_memory_16(a);
    pistorm_buserr(a, 0, true, sz_word);
    return (uae_u16)v;
#else
    g_buserr = 0;
    fc_data();
    a &= 0x00FFFFFF;
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("H", a, 0, 2);
        hardware_exception2(a, 0, true, false, sz_word);
        return 0xFFFFu; /* not reached */
    }
    if (FDD_enabled)
    {
        if (a == MFP_GPIP)
        {
            uae_u16 v = fdd_gpip(mfp_gpip_read(a));
            if (DMA_Sound_enabled)
                v = dmasnd_gpip_shim((uae_u8)v);
            pistorm_buserr(a, 0, true, sz_word);
            return v;
        }
        if (fdd_owns_address(a))
            return (uae_u16)fdd_io_read(a, 2);
    }
    /* host-emulated STE DMA sound: serve reads from the register shadow */
    if (DMA_Sound_enabled && dmasnd_owns(a))
        return dmasnd_reg_read16(a);
    if (palette_addr(a) && palette_shadow_reads()) {
        pistorm_buserr(a, 0, true, sz_word);
        return st_palette[(a - 0x00FF8240u) >> 1] & 0x0FFFu;
    }
    uae_u16 v = ps_read_16(a);
    pistorm_buserr(a, 0, true, sz_word);
    acia_trace("R", a, v, 2);
    blitter_trace("R", a, v, 2);
    return v;
#endif
}
static uae_u32 io_bget(uaecptr a)
{
    PROF_IO_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    uae_u32 v = m68k_read_memory_8(a);
    pistorm_buserr(a, 0, true, sz_byte);
    return (uae_u8)v;
#else
    g_buserr = 0;
    fc_data();
    a &= 0x00FFFFFF;
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("H", a, 0, 1);
        hardware_exception2(a, 0, true, false, sz_byte);
        return 0xFFu; /* not reached */
    }
    if (FDD_enabled)
    {
        if (a == MFP_GPIP)
        {
            uae_u8 v = fdd_gpip(mfp_gpip_read(a));
            if (DMA_Sound_enabled)
                v = dmasnd_gpip_shim(v);
            pistorm_buserr(a, 0, true, sz_byte);
            return v;
        }
        if (fdd_owns_address(a))
            return (uae_u8)fdd_io_read(a, 1);
    }
    /* host-emulated STE DMA sound: serve reads from the register shadow */
    if (DMA_Sound_enabled && dmasnd_owns(a))
        return dmasnd_reg_read8(a);
    if (palette_addr(a) && palette_shadow_reads()) {
        uae_u16 w = st_palette[(a - 0x00FF8240u) >> 1] & 0x0FFFu;
        pistorm_buserr(a, 0, true, sz_byte);
        return (a & 1) ? (uae_u8)w : (uae_u8)(w >> 8);
    }
    uae_u8 v = ps_read_8(a);
    pistorm_buserr(a, 0, true, sz_byte);
    acia_trace("R", a, v, 1);
    blitter_trace("R", a, v, 1);
    return v;
#endif
}
/*
static void io_lput(uaecptr a, uae_u32 v){ PROF_IO_W(a); fc_data(); m68k_write_memory_32(a, v); pistorm_buserr(a,v,false,sz_long); }
static void io_wput(uaecptr a, uae_u32 v){ PROF_IO_W(a); fc_data(); m68k_write_memory_16(a, (uint16_t)v); pistorm_buserr(a,v,false,sz_word); }
static void io_bput(uaecptr a, uae_u32 v){ PROF_IO_W(a); fc_data(); m68k_write_memory_8 (a, (uint8_t)v); pistorm_buserr(a,v,false,sz_byte); }
*/

/* PISTORM_IPL_TIMELINE (emulator.c): guest writes to the sync register
 * $FF820A and resolution register $FF8260, in the interrupt timeline. After
 * a write that puts $FF820A back to 50 Hz the real video counter is read
 * and logged as its distance from the screen base (line:byte at 160 bytes
 * a line) - where the real beam was. The 60 Hz write is only stamped: bus
 * reads after it would delay the 50 Hz write that follows. The code
 * around each new writing pc goes to stderr once. */
extern "C" int pistorm_tl_enabled(void);
extern "C" void pistorm_tl_cpu(uint8_t k, uint8_t a, uint8_t b, uint8_t c, uint32_t d);
/* Exact HDMI mirror calibration (shifter_mirror.c, via the governor) and
 * the beam clock's (beam_clock.c):
 * the real video counter and the tick its low byte was read at. The mid
 * byte is read again after: if it moved, the low byte wrapped between the
 * reads and the value is torn - the caller tries again on its next poll.
 *
 * QUIET reads (gpio/ps_protocol.c): supervisor data fc passed in, and a
 * bus error comes back in berr only. This runs from the governor, i.e. in
 * the middle of whatever the guest is doing, and must leave the CPU
 * thread's `fc` and sticky g_buserr exactly as it found them. The first
 * version used ps_read_8 and cleared g_buserr afterwards - wiping any
 * latch that was pending at that moment - and IDE stopped working with
 * calibration on (2 Nov 2026: PISTORM_SHM_CAL=0 fixed it). */
extern "C" uint8_t ps_read_8_quiet(uint32_t addr, uint8_t fc_value, uint8_t *berr_out);
extern "C" int pistorm_shm_read_counter(uint32_t *cnt, uint64_t *t)
{
    uint8_t e1 = 0, e2 = 0, e3 = 0, e4 = 0;
    const uae_u32 hi  = ps_read_8_quiet(0x00FF8205u, 5, &e1);
    const uae_u32 mid = ps_read_8_quiet(0x00FF8207u, 5, &e2);
    const uint64_t t0 = shm_ticks();
    const uae_u32 lo  = ps_read_8_quiet(0x00FF8209u, 5, &e3);
    const uint64_t t1 = shm_ticks();
    const uae_u32 mid2 = ps_read_8_quiet(0x00FF8207u, 5, &e4);
    /* PISTORM_IPL_TIMELINE: every calibration read, kept or torn, on the
     * interrupt timeline (Bad Apple, 6 Nov 2026: 54 VBLs/s taken with
     * the exact mirror on, 50 with PISTORM_SHM=0) */
    if (pistorm_tl_enabled())
        pistorm_tl_cpu('K', (uint8_t)((e1 | e2 | e3 | e4) ? 2 : mid2 != mid ? 1 : 0),
                       0, 0, (hi << 16) | (mid << 8) | lo);
    if (e1 | e2 | e3 | e4 || mid2 != mid)
        return 0;
    uint32_t c = (hi << 16) | (mid << 8) | lo;
    /* the real Shifter may be fetching from the screen shadow (STRAM
     * SHADOW above): give the counter in the guest's own addresses */
    if (stram_shadow_on() && g_shadow_src &&
        c - g_shadow_base < STRAM_SHADOW_SIZE)
        c = c - g_shadow_base + g_shadow_src;
    *cnt = c;
    *t = t0 + (t1 - t0) / 2u;
    return 1;
}

/* The GLUE's sync mode, for the HDMI mirror when the guest has never
 * written it (shifter_mirror.c, sync_known). CPU thread, quiet: the
 * guest's fc and bus error latch are untouched. */
extern "C" int pistorm_shm_read_sync(uint8_t *v)
{
    uint8_t e = 0;
    const uae_u32 s = ps_read_8_quiet(0x00FF820Au, 5, &e);
    if (e)
        return 0;
    *v = (uint8_t)s;
    return 1;
}

static void tl_video_write(uaecptr a, uae_u32 v, int size)
{
    uae_u32 val;
    a &= 0x00FFFFFFu;
    if (a != 0x00FF820Au && a != 0x00FF8260u)
        return;
    val = size == 1 ? (v & 0xFF) : ((v >> 8) & 0xFF);
    uint32_t off = 0xFFFFFFFFu;
    if (a == 0x00FF820Au && (val & 0x02)) {
        const uint8_t save_fc = fc;
        fc = 0x5;
        const uae_u32 cnt = ((uae_u32)ps_read_8(0x00FF8205u) << 16) |
                            ((uae_u32)ps_read_8(0x00FF8207u) << 8) |
                            (uae_u32)ps_read_8(0x00FF8209u);
        fc = save_fc;
        g_buserr = 0;
        const uae_u32 base = ((uae_u32)rtg.high << 16) | ((uae_u32)rtg.mid << 8);
        off = cnt - base;
    }
    pistorm_tl_cpu('W', (uint8_t)(a & 0xFF), (uint8_t)val, 0, off);

    const uae_u32 pc = regs.instruction_pc & 0x00FFFFFFu;
    static uae_u32 seen[32];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == pc)
            return;
    if (nseen < 32 && pc >= 0x40u && pc + 32 < 0x00400000u) {
        seen[nseen++] = pc;
        fprintf(stderr, "[TL] CODE %06X:", (unsigned)pc);
        for (uae_u32 q = pc - 32; q < pc + 32; q += 2)
            fprintf(stderr, " %02X%02X", natmem_offset[q], natmem_offset[q + 1]);
        fputc('\n', stderr);
    }
}

static void io_lput(uaecptr a, uae_u32 v)
{
    PROF_IO_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    m68k_write_memory_32(a, v);
    pistorm_buserr(a, v, false, sz_long);
#else
    g_buserr = 0;
    fc_data();
    a &= 0x00FFFFFF;
    stram_memcfg_snoop(a, v, 4);
    st_video_snoop32(a, (uint32_t)v);
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("h", a, v, 4);
        hardware_exception2(a, v, false, false, sz_long);
        return; /* not reached */
    }
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 4);
        return;
    }
    if (DMA_Sound_enabled && dmasnd_owns(a))
    {
        dmasnd_snoop32(a, (uint32_t)v);  /* host owns the STE sound regs */
        return;                          /* don't BERR the real ST bus   */
    }
    ps_bus_lput(a, v);
    pistorm_buserr(a, v, false, sz_long);
    acia_trace("W", a, v, 4);
    blitter_trace("W", a, v, 4);
    if (blitter_addr(a))
        blitter_after_write(a, v, 4);
#endif
}
static void io_wput(uaecptr a, uae_u32 v)
{
    PROF_IO_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    m68k_write_memory_16(a, v);
    pistorm_buserr(a, v, false, sz_word);
#else
    g_buserr = 0;
    fc_data();
    a &= 0x00FFFFFF;
    stram_memcfg_snoop(a, v, 2);
    st_video_snoop16(a, (uint16_t)v);
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("h", a, v, 2);
        hardware_exception2(a, v, false, false, sz_word);
        return; /* not reached */
    }
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 2);
        return;
    }
    mfp_note_eoi_write(a, v, true);
    mfp_hub_write_snoop(a, v, 1);
    if (DMA_Sound_enabled && dmasnd_owns(a))
    {
        dmasnd_snoop16(a, (uint16_t)v);  /* host owns the STE sound regs */
        return;
    }
    ps_write_16(a, (uint16_t)v);
    pistorm_buserr(a, v, false, sz_word);
    acia_trace("W", a, v, 2);
    blitter_trace("W", a, v, 2);
    if (blitter_addr(a))
        blitter_after_write(a, v, 2);
#endif
}
static void io_bput(uaecptr a, uae_u32 v)
{
    PROF_IO_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    fc_data();
    m68k_write_memory_8(a, v);
    pistorm_buserr(a, v, false, sz_byte);
#else
    g_buserr = 0;
    fc_data();
    a &= 0x00FFFFFF;
    stram_memcfg_snoop(a, v, 1);
    st_video_snoop8(a, (uint8_t)v);
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("h", a, v, 1);
        hardware_exception2(a, v, false, false, sz_byte);
        return; /* not reached */
    }
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 1);
        return;
    }
    mfp_note_eoi_write(a, v, false);
    mfp_hub_write_snoop(a, v, 0);
    if (DMA_Sound_enabled && dmasnd_owns(a))
    {
        dmasnd_snoop8(a, (uint8_t)v);    /* host owns the STE sound regs */
        return;
    }
    ps_write_8(a, (uint8_t)v);
    pistorm_buserr(a, v, false, sz_byte);
    acia_trace("W", a, v, 1);
    blitter_trace("W", a, v, 1);
    if (blitter_addr(a))
        blitter_after_write(a, v, 1);
#endif
}

static int io_check(uaecptr a, uae_u32 sz) { return 0; }//return (a >= IO_HW_BASE && a < (IO_HW_BASE + IO_HW_SIZE) - sz); }                 // not directly addressable
static uae_u8 *io_xlate(uaecptr a) { return natmem_offset + a; } // never used (check=0)

static addrbank pistorm_io_bank = {
    io_lget,
    io_wget,
    io_bget,
    io_lput,
    io_wput,
    io_bput,
    io_xlate,
    io_check,
    NULL,
    "pistorm I/O",
    "pistorm I/O",
    io_lget,
    io_wget, // lgeti/wgeti (no code here)
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ,
    S_WRITE, // jit_read_flag/jit_write_flag
};

/* ================================================================== */
/* IDE I/F bank — handler-routed                                      */
/* ================================================================== */

#define IDE_REG_LO 0x00F00000u
#define IDE_REG_HI 0x00F00100u /* IDETOPADDR: 256-byte reg window */

static inline uae_u32 ide_fold(uaecptr a) { return a & 0x00FFFFFFu; }
extern "C" volatile int IDE_boot_hidden;   /* IDE.c: one-shot floppy boot */
/* Hidden for a floppy boot: the window goes to the real bus like the rest
 * of the page, which bus-errors on an ST with no IDE - what TOS expects. */
static inline int ide_in_regs(uae_u32 a) { return a >= IDE_REG_LO && a < IDE_REG_HI && !IDE_boot_hidden; }

/* Reads: emulated controller for the register window, real bus for the rest of
 * the page (matches what the dummy/m68k_read_memory path used to do). */
static uae_u32 ide_lget(uaecptr a)
{
    PROF_IDE_R(a);
    g_buserr = 0;
    a = ide_fold(a);
    if (ide_in_regs(a))
        return readIDEL(a);
    uae_u32 v = ps_read_32(a);
    pistorm_buserr(a, 0, true, sz_long);
    return v;
}
static uae_u32 ide_wget(uaecptr a)
{
    PROF_IDE_R(a);
    g_buserr = 0;
    a = ide_fold(a);
    if (ide_in_regs(a))
        return readIDE(a);
    uae_u32 v = ps_read_16(a);
    pistorm_buserr(a, 0, true, sz_word);
    return v;
}
static uae_u32 ide_bget(uaecptr a)
{
    PROF_IDE_R(a);
    g_buserr = 0;
    a = ide_fold(a);
    if (ide_in_regs(a))
        return readIDEB(a);
    uae_u32 v = ps_read_8(a);
    pistorm_buserr(a, 0, true, sz_byte);
    return v;
}

static void ide_lput(uaecptr a, uae_u32 v)
{
    PROF_IDE_W(a);
    g_buserr = 0;
    a = ide_fold(a);
    if (ide_in_regs(a))
    {
        writeIDEL(a, v);
        return;
    }
    ps_write_32(a, v);
    pistorm_buserr(a, v, false, sz_long);
}
static void ide_wput(uaecptr a, uae_u32 v)
{
    PROF_IDE_W(a);
    g_buserr = 0;
    a = ide_fold(a);
    if (ide_in_regs(a))
    {
        writeIDE(a, (uint16_t)v);
        return;
    }
    ps_write_16(a, (uint16_t)v);
    pistorm_buserr(a, v, false, sz_word);
}
static void ide_bput(uaecptr a, uae_u32 v)
{
    PROF_IDE_W(a);
    g_buserr = 0;
    a = ide_fold(a);
    if (ide_in_regs(a))
    {
        writeIDEB(a, (uint8_t)v);
        return;
    }
    ps_write_8(a, (uint8_t)v);
    pistorm_buserr(a, v, false, sz_byte);
}

static int ide_check(uaecptr a, uae_u32 sz) { return 0; }     /* indirect: no direct host ptr */
static uae_u8 *ide_xlate(uaecptr a) { return natmem_offset; } /* never used (check==0) */

static addrbank pistorm_ide_bank = {
    ide_lget, ide_wget, ide_bget,
    ide_lput, ide_wput, ide_bput,
    ide_xlate, ide_check, NULL, "IDE", "IDE",
    ide_lget, ide_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    /* jit_read_flag, jit_write_flag: force handler calls, no direct access */
    S_READ, S_WRITE};


/* ================================================================== */
/* FDD I/F bank — handler-routed                                      */
/* ================================================================== */

//static inline uae_u32 fdd_fold(uaecptr a) { return a & 0x00FFFFFFu; }
//static inline int fdd_in_regs(uae_u32 a) { return a >= IDE_REG_LO && a < IDE_REG_HI; }

/* Reads: emulated controller for the register window, real bus for the rest of
 * the page (matches what the dummy/m68k_read_memory path used to do). */
static uae_u32 fdd_lget(uaecptr a)
{
    PROF_FDD_R(a);
    g_buserr = 0;
    a &= 0x00FFFFFF;
   // printf ("fdd_lget 0x%X\n", a);
    if (FDD_enabled && fdd_owns_address (a)) { printf ("fdd io rd32 0x%X\n", a);
        return fdd_io_read (a, 4);
    }
    uint32_t v = ps_read_32 (a);
    pistorm_buserr (a, 0, true, sz_long);
    return v;
}
static uae_u32 fdd_wget(uaecptr a)
{
    PROF_FDD_R(a);
    g_buserr = 0;
    a &= 0x00FFFFFF;
   // printf ("fdd_wget 0x%X\n", a);
    if (FDD_enabled && a == MFP_GPIP) { printf ("fdd gpip rd16\n");
        uint8_t gpip = fdd_gpip (mfp_gpip_read (a));
        return gpip;
    }
    if (FDD_enabled && fdd_owns_address (a)) { printf ("fdd io rd16 0x%X\n", a);
        return (uint16_t)fdd_io_read (a, 2);
    }
    uint16_t v = ps_read_16 (a);
    pistorm_buserr (a, 0, true, sz_word);
    return v;
}
static uae_u32 fdd_bget(uaecptr a)
{
    PROF_FDD_R(a);
    g_buserr = 0;
    a &= 0x00FFFFFF;
   // printf ("fdd_bget 0x%X\n", a);
    if (FDD_enabled && a == MFP_GPIP) { printf ("fdd gpip rd8\n");
        uint8_t gpip = fdd_gpip (mfp_gpip_read (a));
        pistorm_buserr (a, 0, true, sz_byte);
        return gpip;
    }
    if (FDD_enabled && fdd_owns_address (a)) { printf ("fdd io rd8 0x%X\n", a);
        return (uint8_t)fdd_io_read (a, 1);
    }
    uint8_t v = ps_read_8 (a);
    pistorm_buserr (a, 0, true, sz_byte);
    return v;
}

static void fdd_lput(uaecptr a, uae_u32 v)
{
    PROF_FDD_W(a);
    g_buserr = 0;
    a &= 0x00FFFFFF;
    //printf ("fdd_lput 0x%X\n", a);
    if (FDD_enabled && fdd_owns_address (a)) { printf ("fdd io wr32 0x%X\n", a);
        fdd_io_write (a, v, 4);
        return;
    }
    ps_write_32 (a, v);
    pistorm_buserr (a, v, false, sz_long);
}
static void fdd_wput(uaecptr a, uae_u32 v)
{
    PROF_FDD_W(a);
    g_buserr = 0;
    a &= 0x00FFFFFF;
   // printf ("fdd_wput 0x%X\n", a);
    if (FDD_enabled && fdd_owns_address (a)) { printf ("fdd io wr16 0x%X\n", a);
        fdd_io_write (a, v, 2);
        return;
    }
    ps_write_16 (a, (uint16_t)v);
    pistorm_buserr (a, v, false, sz_word);
}
static void fdd_bput(uaecptr a, uae_u32 v)
{
    PROF_FDD_W(a);
    g_buserr = 0;
    a &= 0x00FFFFFF;
    //printf ("fdd_bput 0x%X\n", a);
    if (FDD_enabled && fdd_owns_address (a)) { printf ("fdd io wr8 0x%X\n", a);
        fdd_io_write (a, v, 1);
        return;
    }
    ps_write_8 (a, (uint8_t)v);
    pistorm_buserr (a, v, false, sz_byte);
}

static int fdd_check (uaecptr a, uae_u32 sz) { return FDD_enabled && ((a >= 0xFF8600u && a <= 0xFF860Fu) || (a >= 0xFF8800u && a <= 0xFF8803u) || a == MFP_GPIP); }     /* indirect: no direct host ptr */
static uae_u8 *fdd_xlate (uaecptr a) { return natmem_offset + a; } /* never used (check==0) */

static addrbank pistorm_fdd_bank = {
    fdd_lget, fdd_wget, fdd_bget,
    fdd_lput, fdd_wput, fdd_bput,
    fdd_xlate, fdd_check, NULL, "FDD", "FDD",
    fdd_lget, fdd_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    /* jit_read_flag, jit_write_flag: force handler calls, no direct access */
    S_READ, S_WRITE};


/* ================================================================== */
/* Atari hardware I/O bank — one 64KB bank, narrow device dispatch       */
/* ================================================================== */

#define FPU_REG_BASE 0x00FFFA40u
#define FPU_REG_TOP  0x00FFFA60u
#define NOVA_IO_ALIAS_BASE 0x00FF83B0u
#define NOVA_IO_ALIAS_TOP  0x00FF83E0u
#define VGA_PORT_ALIAS_BASE 0x000003B0u
#define HW_PAGE_VIDEO       0x00FF8200u
#define HW_PAGE_FDD_DMA     0x00FF8600u
#define HW_PAGE_PSG         0x00FF8800u
#define HW_PAGE_DMASND      0x00FF8900u
#define HW_PAGE_BLITTER_LO  0x00FF8A00u
#define HW_PAGE_BLITTER_HI  0x00FF8B00u
#define HW_PAGE_JOYPAD      0x00FF9200u   /* STE enhanced joystick ports */
#define HW_PAGE_MFP         0x00FFFA00u
#define HW_PAGE_ACIA        0x00FFFC00u

static inline uaecptr hw_fold_addr(uaecptr a)
{
    return a & 0x00FFFFFFu;
}

static inline uaecptr hw_page_addr(uaecptr a)
{
    return a & 0x00FFFF00u;
}

static inline int fpu_in_regs(uaecptr a)
{
    /* SFP-004 memory-mapped FPU window. Absorbing it unconditionally
     * made EmuTOS's 68000 FPU probe (tst.w $FFFA40 under a temporary
     * bus-error handler) succeed on a machine with NO FPU configured -
     * the guest then set _FPU=0x00010000 and believed an SFP004 was
     * fitted. Real ST hardware bus-errors here; so do we now, unless
     * the cfg enables an FPU. */
    extern bool emulator_config_fpu(void);
    uint32_t folded = hw_fold_addr(a);
    return emulator_config_fpu() &&
           folded >= FPU_REG_BASE && folded < FPU_REG_TOP;
}

static inline int nova_io_alias_addr(uaecptr a)
{
    uint32_t folded = hw_fold_addr(a);
    return emulator_config_et4k_enabled() && et4k_addr_ptr &&
           folded >= NOVA_IO_ALIAS_BASE && folded < NOVA_IO_ALIAS_TOP;
}

static inline uint32_t nova_io_alias_card_addr(uaecptr a)
{
    uint32_t folded = hw_fold_addr(a);
    return et4k_addr_ptr->io_base + VGA_PORT_ALIAS_BASE + (folded - NOVA_IO_ALIAS_BASE);
}

static inline int hw_mfp_addr(uaecptr a)
{
    return a >= HW_PAGE_MFP && a < FPU_REG_BASE;
}

/* CLOCK DIAGNOSTIC (PISTORM_CLOCK_DIAG=1): the first 48 guest accesses to
 * the Mega ST clock chip ($FFFC20-$FFFC3F) and the TT/Falcon NVRAM clock
 * ($FF8960-$FF8963), with the value and whether the bus errored - which
 * clock a TOS reads (19 Dec 2026: EmuTOS's date wrong on a board where
 * $FFFC21 answers but holds nothing). */
extern "C" uint32_t pistorm_cur_pc(void);  /* cpu/newcpu.cpp */
static void clock_diag(uaecptr a, uae_u32 v, int write, int size)
{
    static int on = -1, n;
    a &= 0x00FFFFFFu;
    if (!((a >= 0x00FFFC20u && a <= 0x00FFFC3Fu) || (a >= 0x00FF8960u && a <= 0x00FF8963u)))
        return;
    if (on < 0) { const char *e = getenv("PISTORM_CLOCK_DIAG"); on = e && *e == '1'; }
    if (!on || n >= 48) return;
    n++;
    fprintf(stderr, "[CLOCKDIAG] %s.%c $%06X = $%0*X%s (pc %06X)\n", write ? "W" : "R",
            size == 1 ? 'b' : size == 2 ? 'w' : 'l', (unsigned)a, size * 2, (unsigned)v,
            g_buserr ? " BUS ERROR" : "", (unsigned)pistorm_cur_pc());
}

static inline uae_u32 hw_bus_lget(uaecptr a)
{
    uae_u32 v = ps_bus_lget(a);
    clock_diag(a, v, 0, 4);
    pistorm_buserr(a, 0, true, sz_long);
    return v;
}

static inline uae_u32 hw_bus_wget(uaecptr a)
{
    uae_u16 v = ps_read_16(a);
    clock_diag(a, v, 0, 2);
    pistorm_buserr(a, 0, true, sz_word);
    return v;
}

/* BACK-DATED READS OF THE VIDEO COUNTER (PISTORM_BEAM_BACKDATE=0: off).
 * A border routine waits for the beam by polling the counter's low byte
 * and then pads by what it read. Turrican II's lower border (title, 12 Nov
 * 2026): move.b $8209,d0 / cmp.b #$D0,d0 / bcs, then lsl.l by (~d0 & 31).
 * The loop is 26 cycles on an ST - 13 bytes of counter - so the first
 * value >= $D0 is never above $DF and 5 bits are enough. Here each
 * pass is paced to the same 26 cycles (pistorm_gov_sync), but the bus read
 * itself can start late - the bus was lent to ipl_task, the lock, a host
 * hiccup. Up to ~0.75 us late the routine's own padding absorbs it. More,
 * and the value read can be $E0 or above, the 5-bit count wraps, and both
 * sync writes land 64 cycles (8 us) late: the return to 50 Hz comes after
 * line 200's display start, that line takes 162 bytes, and every line
 * under it - the reflection - is drawn 16 pixels across. Raster trace +
 * IPL timeline of the first capture: all 72 frames whose water colours
 * found the counter 2 bytes on had their 50 Hz write 430-436 us before
 * them; the 1371 good frames, 438-446.
 *
 * So the guest is given the value the counter had when the read was DUE:
 * the time the bus read took beyond the shortest seen is taken off, at the
 * counter's rate (2 bytes per 4 cycles = 1 byte per 250 ns). Only while
 * the counter is seen to be counting - this read and the last one, under
 * 40 us apart, differ by what the time between them predicts - and by at
 * most 24 bytes; the first read of a poll is never changed. Governed
 * 68000 only.
 *
 * A BEAM-TIMED HANDLER's read reached late (cpu/events.cpp: a Timer B
 * handler on the beam's clock, the guest behind real time at the read by
 * pistorm_gov_read_behind_ns): the counter is given as it stood at the
 * guest's time, from the beam clock (beam_clock.c) - the bytes it fetched
 * between then and the read are taken off (bc_counter_advance,
 * nominal display geometry; 0 in the border, where it stands still).
 * Defender's first read is due in the border after line 261, where the
 * counter shows $60; reached in line 262's display it read $70-$92 and
 * shortened the routine's delay. Without a model, or across a counter
 * reload, the read is left as it came. */
extern "C" int64_t pistorm_gov_read_behind_ns, pistorm_gov_read_behind_at;   /* events.cpp */
extern "C" void pistorm_gov_sync_read(void);                                 /* events.cpp */
/* the last 32 reads of the counter's low byte: what the bus gave, what
 * the guest got and why (B = back-dated in a beam-timed handler, P =
 * back-dated in a poll, - = as read). Printed by the CPU_DIAG crash
 * capture (cpu/newcpu.cpp pistorm_crash_capture). */
extern "C" uint32_t pistorm_cur_pc(void);  /* cpu/newcpu.cpp */
struct vcr_e { uint32_t pc; uint8_t raw, given; char why; int32_t behind_ns, dur_ns, adv; };
static vcr_e g_vcr[32];
static unsigned g_vcr_i;
static inline void vcr_add(uint8_t raw, uint8_t given, char why, int64_t behind, int64_t dur, int adv)
{
    vcr_e *e = &g_vcr[g_vcr_i++ & 31];
    e->pc = pistorm_cur_pc(); e->raw = raw; e->given = given; e->why = why;
    e->behind_ns = (int32_t)behind; e->dur_ns = (int32_t)dur; e->adv = adv;
}
extern "C" void pistorm_vcr_dump(void)
{
    unsigned n = g_vcr_i < 32 ? g_vcr_i : 32;
    fprintf(stderr, "[CRASH] last %u video-counter low-byte reads, oldest first "
            "(pc raw->given why behind_ns read_ns advance):\n", n);
    for (unsigned k = 0; k < n; k++) {
        const vcr_e *e = &g_vcr[(g_vcr_i - n + k) & 31];
        fprintf(stderr, "[CRASH]   %06X %02X->%02X %c %d %d %d\n", (unsigned)e->pc,
                e->raw, e->given, e->why, (int)e->behind_ns, (int)e->dur_ns, e->adv);
    }
}
extern int pistorm_gov_running;             /* events.cpp */
/* PISTORM_BEAM_MODEL_READ=0: back-dated reads stay raw - advance */
static int pistorm_beam_model_reads = -1;
static inline int64_t beam_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static uae_u32 beam_lo_read(uaecptr a)
{
    static int on = -1;
    static int64_t dur_min = 0, last_t = 0;
    static uae_u8 last_raw;
    if (on < 0) {
        const char *e = getenv("PISTORM_BEAM_BACKDATE");
        on = !(e && *e == '0');
        e = getenv("PISTORM_BEAM_MODEL_READ");
        pistorm_beam_model_reads = !(e && *e == '0');
    }
    const int64_t t0 = beam_ns();
    const uae_u8 raw = ps_read_8(a);
    const int64_t t1 = beam_ns();
    const int64_t dur = t1 - t0;
    uae_u8 v = raw;

    if (dur_min == 0 || dur < dur_min)
        dur_min = dur;
    else if (dur_min < dur && (t1 & 0x3FF) == 0)
        dur_min++;                          /* creeps up: follows a slower bus */
    const int64_t behind = pistorm_gov_read_behind_ns;
    if (behind > 0) {
        pistorm_gov_read_behind_ns = 0;
    }
    /* set by the sync just before this read (a few us at most); a value
     * left by a read of another register is not this read's */
    if (behind > 0 && t0 - pistorm_gov_read_behind_at < 20000) {
        /* when the bus sampled it (the shortest read's latency into it),
         * and the guest's time, in arch-timer ticks */
        const double hz = bc_tick_hz();
        const uint64_t tk1 = bc_ticks();
        const uint64_t ts = tk1 - (uint64_t)((double)(dur - dur_min) * hz / 1e9);
        const uint64_t tg = ts - (uint64_t)((double)behind * hz / 1e9);
        const int adv = bc_counter_advance(tg, ts);
        if (adv >= 0) {
            v = (uae_u8)(raw - (uae_u8)adv);
            /* raw - adv carries the error of when the bus sampled (ts):
             * +-4 bytes, frame to frame (Defender, 4 Dec 2026: its beam
             * lock's first read, always in line 262's left border where
             * the counter stands at $60, was given $5E-$62; the second
             * $6C-$78; the bottom border opened in some frames only). The
             * counter at the guest's time is the model's value outright -
             * the base's low byte is 0 on an ST - when it agrees with
             * raw - adv within that error; else (an STE base low byte, a
             * line-length trick) raw - adv stays. */
            const int m = bc_counter_lo(tg);
            if (m >= 0 && pistorm_beam_model_reads) {
                const int d = (int)(int8_t)(uae_u8)(m - v);
                if (d >= -12 && d <= 12)
                    v = (uae_u8)m;
            }
            last_t = t1;
            last_raw = raw;
            rt_beam_read(raw, v, (uint32_t)dur);
            rt_beam_where(0, tg, ts);
            vcr_add(raw, v, 'B', behind, dur, adv);
            return v;
        }
    }
    char why = '-';
    if (on && pistorm_gov_running && last_t && t1 - last_t < 40000) {
        const int64_t late = dur - dur_min;
        if (late >= 500) {
            /* is it counting? bytes since the last read against the time */
            const int exp_b = (int)((t1 - last_t) / 250);
            const int got_b = (uae_u8)(raw - last_raw);
            int d = got_b - (exp_b & 0xFF);
            if (d > 127) d -= 256; else if (d < -128) d += 256;
            if (d >= -8 && d <= 8) {
                int back = (int)((late + 125) / 250);
                if (back > 24) back = 24;
                v = (uae_u8)(raw - (back & ~1));   /* the counter steps in words */
                why = 'P';
            }
        }
    }
    last_t = t1;
    last_raw = raw;
    rt_beam_read(raw, v, (uint32_t)dur);
    vcr_add(raw, v, why, behind, dur, -1);
    return v;
}

static inline uae_u32 hw_bus_bget(uaecptr a)
{
    if (__builtin_expect((a & 0x00FFFFFFu) == 0x00FF8209u, 0)) {
        uae_u32 v = beam_lo_read(a);
        pistorm_buserr(a, 0, true, sz_byte);
        return v;
    }
    uae_u8 v = ps_read_8(a);
    clock_diag(a, v, 0, 1);
    pistorm_buserr(a, 0, true, sz_byte);
    return v;
}

/* STE enhanced joypad ports ($FF9200-$FF9203, "usb gamepad"): the real
 * chips answer on an STE/Mega STE and the pads are merged into what came
 * back (active low, so only ever clearing bits - a real pad on the real
 * socket still works). On a plain ST the read bus-errors, g_buserr is
 * set, nothing is merged and the guest gets its bus error exactly as
 * without us: no machine-type switch needed. The rest of the page
 * ($FF9204+, paddles/lightpen) is untouched. */
/* $FF92xx on a plain ST under the Falcon personality (falcon_dsp armed):
 * a Falcon always has the extended joystick ports and its software reads
 * them unguarded (Beats of Rage polls $FF9202 every frame). When the real
 * bus errors, answer as idle ports - pads/fire active low ($FF9200-3 all
 * ones), paddles and light pen zero - and let USB pads merge in below. */
static inline uae_u32 hw_joypad_idle(uaecptr a, int size)
{
    uae_u32 v = 0;
    for (int i = 0; i < size; i++) {
        uae_u32 o = (a + (uae_u32)i) & 0xFFu;
        v = (v << 8) | (o < 4 ? 0xFFu : 0x00u);
    }
    return v;
}

/* `machine ste` on a plain ST board (19 Oct 2026, TOS 1.62): the STE TOS
 * reads $FF9200 unguarded at $E00392 during init - an STE always has the
 * port - took the real board's bus error into whatever vector 2 held, and
 * never booted. The cfg claims an STE, so the port must answer: same
 * idle-ports rule as the Falcon personality below. */
static inline int joypad_port_claimed(void)
{
    const int k = emulator_config_machine_kind();
    return falcon_armed() || k == 1 || k == 3;
}

static inline uae_u32 hw_joypad_get(uaecptr a, int size)
{
    uae_u32 v;
    if (falcon_armed() && emulator_config_machine_kind() != 1) {
        /* the build does not claim an STE, so the board has no port there:
         * the read would only bus-error, and a BERR cycle is a bus timeout
         * every time a game polls (`machine falcon` on an ST included) */
        v = hw_joypad_idle(a, size);
    } else {
        if (size == 4)      v = ps_bus_lget(a);
        else if (size == 2) v = ps_read_16(a);
        else                v = ps_read_8(a);
        if (g_buserr && joypad_port_claimed()) {
            g_buserr = 0;
            v = hw_joypad_idle(a, size);
        }
    }
    if (JOY_USB_enabled && !g_buserr && joy_usb_ste_addr(a))
        v = joy_usb_ste_read(a, size, v);
    pistorm_buserr(a, 0, true, size == 4 ? sz_long : size == 2 ? sz_word : sz_byte);
    return v;
}

static inline void hw_bus_lput(uaecptr a, uae_u32 v)
{
    ps_bus_lput(a, v);
    clock_diag(a, v, 1, 4);
    pistorm_buserr(a, v, false, sz_long);
}

static inline void hw_bus_wput(uaecptr a, uae_u32 v)
{
    ps_write_16(a, (uae_u16)v);
    clock_diag(a, v, 1, 2);
    pistorm_buserr(a, v, false, sz_word);
}

static inline void hw_bus_bput(uaecptr a, uae_u32 v)
{
    ps_write_8(a, (uae_u8)v);
    clock_diag(a, v, 1, 1);
    pistorm_buserr(a, v, false, sz_byte);
}

/* Guest access to the blitter page with BERR retry. While the blitter owns
 * the bus (shared-mode 64-cycle bursts, HOG mode), a PiStorm cycle can time
 * out and come back BERR where a real 68000 would simply be wait-stated until
 * the blitter yields. blitter_after_write()'s own busy-poll already treats
 * BERR as "bus busy"; give guest-visible cycles (EmuTOS VDI's TAS $FF8A3C
 * restart idiom, busy-bit polls) the same tolerance. Only a BERR that
 * persists across every retry - genuinely absent hardware, e.g. the EmuTOS
 * presence probe on a blitterless ST - reaches the guest as exception 2. */
#define BLITTER_BERR_RETRIES 64

static inline uae_u32 hw_blitter_bus_get(uaecptr a, int size)
{
    uae_u32 v = 0;
    for (int t = 0; t < BLITTER_BERR_RETRIES; t++)
    {
        g_buserr = 0;
        v = size == 1 ? (uae_u32)ps_read_8(a)
          : size == 2 ? (uae_u32)ps_read_16(a)
                      : ps_bus_lget(a);
        if (!g_buserr)
            return v;
    }
    pistorm_buserr(a, 0, true, size == 1 ? sz_byte : size == 2 ? sz_word : sz_long);
    return v;
}

static inline void hw_blitter_bus_put(uaecptr a, uae_u32 v, int size)
{
    for (int t = 0; t < BLITTER_BERR_RETRIES; t++)
    {
        g_buserr = 0;
        if (size == 1)
            ps_write_8(a, (uae_u8)v);
        else if (size == 2)
            ps_write_16(a, (uae_u16)v);
        else
            ps_bus_lput(a, v);
        if (!g_buserr)
            return;
    }
    pistorm_buserr(a, v, false, size == 1 ? sz_byte : size == 2 ? sz_word : sz_long);
}

static inline uae_u32 hw_blitter_lget(uaecptr a)
{
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT semantics: raise a guest bus error exactly like a
         * machine with no blitter, so TOS/EmuTOS's presence probe fails and
         * it uses software rendering. Returning a value here (old code) made
         * the probe detect a phantom blitter whose writes were swallowed -
         * desktop with no menus. */
        blitter_trace("H", a, 0, 4);
        hardware_exception2(a, 0, true, false, sz_long);
        return 0xFFFFFFFFu; /* not reached */
    }

    if (blitter_emulated())
    {
        if ((hw_fold_addr(a) - 0x00FF8A00u) >= 0x40u)
        {   /* nothing decodes past $FF8A3D, even in emu mode */
            hardware_exception2(a, 0, true, false, sz_long);
            return 0xFFFFFFFFu; /* not reached */
        }
        uae_u32 v = st_blitter_reg_read(a, 4);
        blitter_trace("R", a, v, 4);
        return v;
    }
    uae_u32 v = hw_blitter_bus_get(a, 4);
    blitter_trace("R", a, v, 4);
    return v;
}

static inline uae_u32 hw_blitter_wget(uaecptr a)
{
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("H", a, 0, 2);
        hardware_exception2(a, 0, true, false, sz_word);
        return 0xFFFFu; /* not reached */
    }

    if (blitter_emulated())
    {
        if ((hw_fold_addr(a) - 0x00FF8A00u) >= 0x40u)
        {
            hardware_exception2(a, 0, true, false, sz_word);
            return 0xFFFFu; /* not reached */
        }
        uae_u32 v = st_blitter_reg_read(a, 2);
        blitter_trace("R", a, v, 2);
        return v;
    }
    uae_u32 v = hw_blitter_bus_get(a, 2);
    blitter_trace("R", a, v, 2);
    return v;
}

static inline uae_u32 hw_blitter_bget(uaecptr a)
{
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("H", a, 0, 1);
        hardware_exception2(a, 0, true, false, sz_byte);
        return 0xFFu; /* not reached */
    }

    if (blitter_emulated())
    {
        if ((hw_fold_addr(a) - 0x00FF8A00u) >= 0x40u)
        {
            hardware_exception2(a, 0, true, false, sz_byte);
            return 0xFFu; /* not reached */
        }
        uae_u32 v = st_blitter_reg_read(a, 1);
        blitter_trace("R", a, v, 1);
        return v;
    }
    uae_u32 v = hw_blitter_bus_get(a, 1);
    blitter_trace("R", a, v, 1);
    return v;
}

static inline void hw_blitter_lput(uaecptr a, uae_u32 v)
{
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("h", a, v, 4);
        hardware_exception2(a, v, false, false, sz_long);
        return; /* not reached */
    }

    if (blitter_emulated())
    {
        if ((hw_fold_addr(a) - 0x00FF8A00u) >= 0x40u)
        {
            hardware_exception2(a, v, false, false, sz_long);
            return; /* not reached */
        }
        blitter_trace("W", a, v, 4);
        st_blitter_reg_write(a, v, 4);   /* runs the blit if BUSY was set */
        return;
    }
    hw_blitter_bus_put(a, v, 4);
    blitter_trace("W", a, v, 4);
    blitter_after_write(a, v, 4);
}

static inline void hw_blitter_wput(uaecptr a, uae_u32 v)
{
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("h", a, v, 2);
        hardware_exception2(a, v, false, false, sz_word);
        return; /* not reached */
    }

    if (blitter_emulated())
    {
        if ((hw_fold_addr(a) - 0x00FF8A00u) >= 0x40u)
        {
            hardware_exception2(a, v, false, false, sz_word);
            return; /* not reached */
        }
        blitter_trace("W", a, v, 2);
        st_blitter_reg_write(a, v, 2);
        return;
    }
    hw_blitter_bus_put(a, v, 2);
    blitter_trace("W", a, v, 2);
    blitter_after_write(a, v, 2);
}

static inline void hw_blitter_bput(uaecptr a, uae_u32 v)
{
    if (blitter_hide_addr(a))
    {
        /* Blitter ABSENT: guest bus error, see lget comment. */
        blitter_trace("h", a, v, 1);
        hardware_exception2(a, v, false, false, sz_byte);
        return; /* not reached */
    }

    if (blitter_emulated())
    {
        if ((hw_fold_addr(a) - 0x00FF8A00u) >= 0x40u)
        {
            hardware_exception2(a, v, false, false, sz_byte);
            return; /* not reached */
        }
        blitter_trace("W", a, v, 1);
        st_blitter_reg_write(a, v, 1);
        return;
    }
    hw_blitter_bus_put(a, v, 1);
    blitter_trace("W", a, v, 1);
    blitter_after_write(a, v, 1);
}

extern "C" uint8_t IDE_intrq_pending(void);
extern "C" void    hdc_trace_gpip_ide(void);   /* fdd/atari_fdd.c */
extern "C" uae_u32 pistorm_guest_pc(void);      /* cpu/newcpu.cpp */

extern "C" int ps_acia_kbd_pending(void);   /* gpio/ps_protocol.c */

static inline uae_u8 mfp_gpip_shim(uae_u8 v)
{
    /* fdd_gpip carries BOTH the emulated-floppy INTRQ and the emulated
     * ACSI target IRQ (shared GPIP5). Gating it on FDD_enabled alone
     * silently discarded ACSI completion IRQs in ACSI-only configs -
     * EmuTOS's probe then timed out after the first CDB byte and no
     * emulated disk was ever seen ("needed to enable fdd" field case). */
    if (fdd_dma_routed())
        v = fdd_gpip(v);
    if (IDE_intrq_pending()) {
        if (v & 0x20)
            hdc_trace_gpip_ide();  /* PISTORM_HDC_TRACE: IDE pulled it */
        v &= (uae_u8)~0x20;      /* GPIP5 low = disk interrupt (active low) */
    }
    /* bytes rescued from the keyboard ACIA are still waiting: its IRQ
     * is, as far as the guest can tell, still asserted (GPIP4 low).
     * Before the USB shim, whose quarantine hides the real ACIA. */
    if (ps_acia_kbd_pending())
        v &= (uae_u8)~0x10;
    if (KBD_USB_enabled)
        v = kbd_usb_gpip_shim(v);  /* GPIP4 low = keyboard irq (active low) */
    if (DMA_Sound_enabled)
        v = dmasnd_gpip_shim(v);   /* GPIP7 ^= virtual XSINT frame parity   */
    /* The Falcon sound DMA (falcon_dsp, once armed it owns $FF8900-43 and
     * the STE shim above sees nothing): same physics as the STE, GPIP7
     * reads inverted for as long as the DMA is playing. EmuTOS's VBL
     * monitor-change check reads $FF8901 bit 0 and NEGATES the GPIP byte
     * to compensate; a DMA that says "playing" while the line stays put
     * therefore reads as a monitor swap and (*swv_vec)() warm-boots the
     * machine one VBL after the first Buffoper(1) - Sonic Falcon's SEGA
     * jingle. Same 0x00 fixed point of NEG as in dmasnd_gpip_shim. */
    if (falcon_dma_playing()) {
        v ^= 0x80u;
        if (v == 0x00u)
            v = 0x40u;
    }

    /* Monitor-type override (cfg `monitor mono|colour`).
     *
     * GPIP bit 7 is the ST's monitor-detect wire: LOW = SM124 mono, HIGH
     * = colour. TOS samples it at boot to pick the startup resolution,
     * and the Shifter will only enter 640x400 when it reads mono. On a
     * PiStorm the bit comes from whatever monitor is physically plugged
     * in, so software that REQUIRES high resolution cannot run on a
     * colour setup - Spectre GCR is the case in point: it presents a
     * 512x342 one-bit Macintosh screen and has nowhere to put it in
     * 320x200 or 640x200.
     *
     * Forcing the bit lets the guest boot mono while the real monitor
     * stays colour; the picture on the real screen is then wrong by
     * definition (the Shifter is genuinely in a mode the monitor cannot
     * display) and `native_hdmi` is the output to watch.
     *
     * Applied LAST so it wins over the DMA-sound XSINT shim above, which
     * toggles the same bit for a completely unrelated purpose on the STE. */
    {
        extern int emulator_config_monitor_force(void);   /* 0 none, 1 mono, 2 colour */
        int m = emulator_config_monitor_force();
        uae_u8 before = v;
        if (m == 1)
            v &= (uae_u8)~0x80;    /* mono monitor present   */
        else if (m == 2)
            v |= (uae_u8)0x80;     /* colour monitor present */

        /* First GPIP reads WITH THE GUEST PC THAT MADE THEM. The PC is
         * the discriminator this trace previously lacked: a read from
         * early ROM (TOS's boot-time monitor check) and a read from the
         * VBL handler (its monitor-swap poll) look identical without it,
         * and "TOS read the forced value and stayed colour" cannot be
         * explained until we know WHICH read we were looking at. */
        {
            static int shown;
            if (shown < 24 && m) {
                shown++;
                fprintf(stderr, "[GPIP] read #%d pc=%08X raw=%02X -> %02X "
                        "(bit7 %s)\n", shown, pistorm_guest_pc(), before, v,
                        (v & 0x80) ? "HIGH=colour" : "LOW=mono");
            }
        }
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* Keyboard ACIA ($FFFC00 status / $FFFC02 data) merge shadow.          */
/* Real IKBD traffic passes through untouched; injected USB/Bluetooth   */
/* bytes are presented only when the real receiver is empty (or when    */
/* finishing an injected packet, so packets never interleave). Logic    */
/* lives in platforms/atari/kbd_usb.c (shared with emulator.c).         */
/* ------------------------------------------------------------------ */

#define KBD_ACIA_CTRL 0x00FFFC00u
#define KBD_ACIA_DATA 0x00FFFC02u

/* Every guest read of the keyboard ACIA goes through these (gpio/
 * ps_protocol.c, "keyboard ACIA receive rescue"): they serve bytes
 * ipl_task took out of the chip while the CPU thread was stuck in a long
 * host call, before the chip itself. A plain bus read of $FFFC00/$FFFC02
 * anywhere on the guest's path would skip them. */
extern "C" uint8_t  ps_acia_kbd_read8(uint32_t addr);
extern "C" uint16_t ps_acia_kbd_read16(uint32_t addr);
/* a 6850 master reset (CR1:CR0 = 11) empties the receiver - the
 * rescued bytes are part of it */
extern "C" void     ps_acia_kbd_ctrl_written(uint8_t cr);
extern "C" void     ps_mfp_ierb_written(uint32_t addr, uint32_t value, int size);
static inline int kbd_acia_reg(uaecptr a)
{
    return a == KBD_ACIA_CTRL || a == KBD_ACIA_DATA;
}

static inline uae_u8 kbd_acia_status_merge(uae_u8 real)
{
    return kbd_usb_acia_status_shim(real);
}

static inline uae_u8 kbd_acia_data_read(void)
{
    if (KBD_USB_enabled)
        return kbd_usb_acia_data_shim();
    /* Native mouse threshold / STBOX divert with USB injection off: read
     * the byte once - reading $FFFC02 clears RDRF - and hand it to the
     * filter, which routes it into the sandbox while that is focused.
     * The hotkeys watch only FRESH bytes (RDRF set before the read: a
     * guest may read the data register twice and get the same byte), so
     * the status is sampled first - a status read clears nothing. */
    int fresh = (kbd_hotkeys_on() || ikbd_clock_on() ||
                 kbd_mouse_debounce_on()) &&
                (ps_acia_kbd_read8(KBD_ACIA_CTRL) & 0x01);
    uae_u8 v = ikbd_clock_rx(ps_acia_kbd_read8(KBD_ACIA_DATA), fresh);
    if (kbd_hotkeys_on())
        kbd_hotkey_ikbd_byte(v, fresh);
    return kbd_native_rx_filter(v, fresh);
}

/* The JIT/natmem banks are the path that actually runs; the equivalent
 * dispatch in emulator.c serves the other one. Both need the hook or the
 * threshold silently never gets sent. With USB off only the DATA register
 * is intercepted - the status register is read straight from the ACIA,
 * because nothing here needs to shadow it. */
static inline int kbd_acia_shadowed(uaecptr a)
{
    if (a != KBD_ACIA_CTRL && a != KBD_ACIA_DATA)
        return 0;
    if (KBD_USB_enabled)
        return 1;
    return a == KBD_ACIA_DATA &&
           (kbd_native_mouse_enabled() || kbd_ikbd_divert_active());
}

/* MFP register-access trace, PISTORM_MFP_DEBUG=1. Defined here, ABOVE
 * every MFP accessor, because it is used by both the read and the write
 * paths and the read path comes first.
 *
 * The mono-detect line is not just the GPIP data bit: GPIP7 is also
 * interrupt channel 15, with its edge polarity in AER ($FFFA03) bit 7
 * and its enable in IERA ($FFFA07) bit 7. TOS programs those at boot,
 * so if it decides monitor type from that path rather than from a plain
 * data read, forcing $FFFA01 alone gets read and ignored - which is
 * exactly what was observed. This shows the whole conversation so the
 * mechanism can be READ OFF rather than guessed at. */
static void mfp_trace(const char *op, uaecptr a, uae_u32 v, int words)
{
    static int shown;
    if (!pst_dbg_mfp || shown >= 64)
        return;
    uae_u32 r = a & 0x00FFFFFFu;
    if (r < 0x00FFFA01u || r > 0x00FFFA0Fu)
        return;                       /* GPIP..ISRA only */
    static const char *nm[8] = { "GPIP", "AER", "DDR", "IERA",
                                 "IERB", "IPRA", "IPRB", "ISRA" };
    unsigned idx = (unsigned)((r - 0x00FFFA01u) >> 1);
    shown++;
    fprintf(stderr, "[MFP] %s %s ($%06X) = %02X%s\n", op,
            idx < 8 ? nm[idx] : "?", r, (unsigned)(v & 0xFF),
            (v & 0x80) ? "   bit7 SET" : "   bit7 clear");
    (void)words;
}

/* The ONE GPIP shim, exported so every read path shares it.
 *
 * emulator.c's legacy dispatcher had grown its own copy - kbd + fdd only
 * - so anything added here (the ACSI IRQ merge, the DMA-sound XSINT
 * toggle, the monitor-detect override) silently did nothing whenever a
 * read took that route. That is the third time today a shim wired into
 * one dispatcher and not the other has cost a debugging session; there
 * is now a single definition and no way to update half of it. */
extern "C" uint8_t pistorm_mfp_gpip_shim(uint8_t v)
{
    return mfp_gpip_shim((uae_u8)v);
}

static inline uae_u32 hw_mfp_wget(uaecptr a)
{
    if (a == MFP_GPIP)
    {
        uae_u16 v = mfp_gpip_shim(mfp_gpip_read(a));
        pistorm_buserr(a, 0, true, sz_word);
        return v;
    }
    if ((a | 1u) == 0x00FFFA21u && (mfp_hub_tbcr() & 0x0Fu) == 8u) {
        pistorm_gov_sync_read();           /* see hw_mfp_bget */
        pistorm_gov_read_behind_ns = 0;
    }
    {
        uae_u16 v = mfp_read16_retry(a);
        pistorm_buserr(a, 0, true, sz_word);
        /* MFP reg is the LOW byte of a word read. A word read at $FFFA00
         * sees GPIP in its low byte but skips the a==MFP_GPIP byte match
         * above - route it through the ONE gpip shim (monitor force, kbd,
         * dmasnd XSINT, acsi - previously it got only dmasnd's partial
         * copy). Everything else: the hub merges the virtual IPRA/IPRB/
         * ISRA/ISRB bits for ALL virtual channels. */
        uint8_t lo = (uint8_t)v;
        lo = ((a | 1u) == MFP_GPIP) ? mfp_gpip_shim(lo)
                                    : mfp_hub_read_shim(a | 1u, lo);
        v = (uae_u16)((v & 0xFF00u) | lo);
        mfp_trace("Rw", a | 1u, v & 0xFFu, 1);
        return v;
    }
}

static inline uae_u32 hw_mfp_bget(uaecptr a)
{
    if (a == MFP_GPIP)
    {
        uae_u8 v = mfp_gpip_shim(mfp_gpip_read(a));
        pistorm_buserr(a, 0, true, sz_byte);
        return v;
    }
    /* Timer B's count in event-count mode is the beam's line count: a
     * handler polling it for a line (BTOS's Timer B: cmpi.b #$C5,$FA21 /
     * bge, then the 60 Hz bottom-border switch) must meet the real beam
     * at each read, as a $FF8209 poll does. Unpaced, the loop ran ~3x
     * fast inside the handler, the guest got ~140 us ahead, and the
     * 60 Hz write after it waited that lead out and landed on line 265,
     * three lines past the GLUE's line-262 decision: no lower border. */
    if (a == 0x00FFFA21u && (mfp_hub_tbcr() & 0x0Fu) == 8u) {
        pistorm_gov_sync_read();
        pistorm_gov_read_behind_ns = 0;    /* back-dating is $FF8209's only */
    }
    {
        uae_u8 v = mfp_read8_retry(a);
        if (a == 0x00FFFA23u)
            hdc_trace_tcdr(v, g_buserr);   /* PISTORM_HDC_TRACE: Timer C */
        pistorm_buserr(a, 0, true, sz_byte);
        v = mfp_hub_read_shim(a, v);
        mfp_trace("R", a, v, 0);
        rt_mfp_read(a, v);                 /* PISTORM_RASTER_TRACE: $FFFA21 */
        return v;
    }
}

static inline void hw_mfp_lput(uaecptr a, uae_u32 v)
{
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 4);
        return;
    }
    /* MFP registers live on odd addresses: a long write covers two */
    pistorm_mfp_ier_note(a, v, 4);         /* newcpu.cpp IACK GUARD */
    mfp_hub_write_snoop(a + 1, (v >> 16) & 0xFF, 0);
    mfp_hub_write_snoop(a + 3, v & 0xFF, 0);
    hw_bus_lput(a, v);
    ps_mfp_ierb_written(a, v, 4);          /* keyboard IRQ re-edge */
}

static inline void hw_mfp_wput(uaecptr a, uae_u32 v)
{
    mfp_trace("W", a, v, 1);
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 2);
        return;
    }
    mfp_note_eoi_write(a, v, true);
    mfp_hub_write_snoop(a, v, 1);
    hw_bus_wput(a, v);
    ps_mfp_ierb_written(a, v, 2);          /* keyboard IRQ re-edge */
}

static inline void hw_mfp_bput(uaecptr a, uae_u32 v)
{
    mfp_trace("W", a, v, 0);
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 1);
        return;
    }
    mfp_note_eoi_write(a, v, false);
    mfp_hub_write_snoop(a, v, 0);
    hw_bus_bput(a, v);
    ps_mfp_ierb_written(a, v, 1);          /* keyboard IRQ re-edge */
}

static inline uae_u32 hw_fdd_lget(uaecptr a)
{
    if (fdd_route_address(a))
        return fdd_io_read(a, 4);
    uae_u32 v = hw_bus_lget(a);
    if (dma_snoop_active() && dma_snoop_owns(a))
        dma_snoop_read(a, v, 4);
    return v;
}

static inline uae_u32 hw_fdd_wget(uaecptr a)
{
    if (fdd_route_address(a))
        return (uae_u16)fdd_io_read(a, 2);
    uae_u32 v = hw_bus_wget(a);
    if (dma_snoop_active() && dma_snoop_owns(a))
        dma_snoop_read(a, v, 2);
    return v;
}

static inline uae_u32 hw_fdd_bget(uaecptr a)
{
    if (fdd_route_address(a))
        return (uae_u8)fdd_io_read(a, 1);
    uae_u32 v = hw_bus_bget(a);
    if (dma_snoop_active() && dma_snoop_owns(a))
        dma_snoop_read(a, v, 1);
    return v;
}

static inline void hw_fdd_lput(uaecptr a, uae_u32 v)
{
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 4);
        return;
    }
    hw_bus_lput(a, v);
    if (dma_snoop_active() && dma_snoop_owns(a))
        dma_snoop_write(a, v, 4);
}

static inline void hw_fdd_wput(uaecptr a, uae_u32 v)
{
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 2);
        return;
    }
    hw_bus_wput(a, v);
    if (dma_snoop_active() && dma_snoop_owns(a))
        dma_snoop_write(a, v, 2);
}

static inline void hw_fdd_bput(uaecptr a, uae_u32 v)
{
    if (fdd_route_address(a))
    {
        fdd_io_write(a, v, 1);
        return;
    }
    hw_bus_bput(a, v);
    if (dma_snoop_active() && dma_snoop_owns(a))
        dma_snoop_write(a, v, 1);
}

/* An STE shifter register PSVIDEL also owns: keep the HDMI mirror and
 * the real chip in step, but swallow a BERR - on a plain ST (or a
 * `shifter ste` mirror over one) the register does not exist, and a
 * Falcon program writing it must not take exception 2 for our copy. */
static void psvidel_ste_mirror(uaecptr a, uae_u32 v, int size)
{
    if (size == 2) {
        st_video_snoop16(a, (uint16_t)v);
        g_buserr = 0;
        ps_write_16(a, (uae_u16)v);
    } else {
        st_video_snoop8(a, (uint8_t)v);
        g_buserr = 0;
        ps_write_8(a, (uae_u8)v);
    }
    g_buserr = 0;
    stram_shadow_video_after(a, size);
}

/* the long handlers split PSVIDEL-touching accesses into word ones */
/* cpu/events.cpp: put the guest on the real clock before a beam-timed
 * access (video counter, sync, resolution) - see pistorm_gov_sync(). */
extern "C" void pistorm_gov_sync(void);
extern "C" void pistorm_gov_sync_read(void);   /* the same, before a read */
/* A PALETTE WRITE IN A BEAM-TIMED HANDLER goes out at the guest's time too
 * (PISTORM_GOV_BEAM_PAL=0: as soon as the CPU thread gets to it). The
 * handler's clock is the beam's (cpu/events.cpp, BEAM-TIMED HANDLERS), so
 * a colour written N cycles into it lands where a real ST's would - the
 * same place every frame. Without this it landed wherever the interpreter
 * got to: No Second Prize (5 Dec 2026, raster trace): 23 Timer B handlers
 * a frame, each 292-296 cycles of work before its two colour writes; the
 * CPU thread got there 25-58 us after the line ended, a different amount
 * each frame - the sky's colour bands jumped up and down by lines. A write
 * the CPU thread reaches after its time still goes at once. */
extern "C" int pistorm_gov_beam_live(void);    /* cpu/events.cpp */
static int g_beam_pal = -1;
extern "C" int emulator_ct60_tos(void);
/* $FF820A under the CT60 TOS: its SuperVidel driver writes $0200 (50 Hz) on
 * every mode change. With a VGA monitor the Falcon's Videl makes 60 Hz
 * whatever that bit says; here it would reach the board's GLUE and the whole
 * machine would run on 50 VBLs a second. The external-sync bit (0) would
 * leave the GLUE with no sync at all. */
static inline uae_u32 ct60_sync(uae_u32 v, int size)
{
    return emulator_ct60_tos() ? v & ~(size == 2 ? 0x0300u : 0x03u) : v;
}

static inline void beam_pal_sync(uaecptr a)
{
    a &= 0x00FFFFFFu;
    if (a < 0x00FF8240u || a >= 0x00FF8260u)
        return;
    if (__builtin_expect(g_beam_pal < 0, 0)) {
        const char *e = getenv("PISTORM_GOV_BEAM_PAL");
        g_beam_pal = !(e && *e == '0');
    }
    if (g_beam_pal && pistorm_gov_beam_live())
        pistorm_gov_sync();
}
static inline int beam_timed_reg(uaecptr a)
{
    a &= 0x00FFFFFFu;
    return a == 0x00FF8205u || a == 0x00FF8207u || a == 0x00FF8209u ||
           a == 0x00FF8204u || a == 0x00FF8206u || a == 0x00FF8208u ||
           a == 0x00FF820Au || a == 0x00FF8260u;
}

static uae_u32 hw_wget(uaecptr a);
static void hw_wput(uaecptr a, uae_u32 v);

/* Falcon TOS: reads of the video base ($FF8201/03/0D, with the unused even
 * bytes $FF8200/02/0C) answered from the Videl's own base - the one the
 * guest last wrote (psvidel_video_snoop). The board's ST Shifter cannot
 * hold it: TOS 4.04 at 14MB puts the screen at $DF8200, the board keeps 22
 * address bits and has no $FF820D. ACE Tracker saves the video registers
 * with move.l $FF8200 / move.w $FF820C and writes them back to leave its
 * own screen (the file selector): the board's truncated value went back and
 * the HDMI showed the wrong memory. Only when the whole access is base
 * bytes; the counters ($FF8205-09) and sync ($FF820A) still go to the bus. */
static int falcon_vbase_read(uaecptr a, int size, uae_u32 *out)
{
    if (!emulator_falcon_tos())
        return 0;
    a &= 0x00FFFFFFu;
    /* The ST shift ($FF8260) too, as the guest last wrote it. EmuTOS
     * reads it back to choose its planes on a Falcon (get_videl_bpp: a
     * 16-colour SPSHIFT is 4 planes only with ST shift 0, 2 with 1,
     * else 1); the board's ST Shifter answered with bits it does not
     * keep, so EmuTOS on machine ct60 drew a 1-plane screen into the
     * 4-plane Videl picture - four squeezed, overlaid copies (28 Dec
     * 2026). Falcon TOS 4.0x does not read it back. */
    if (a == 0x00FF8260u && size <= 2) {
        uae_u32 s = psvidel_st_shift();
        *out = size == 1 ? s : (s << 8);
        static int said;
        if (said++ < 2)
            fprintf(stderr, "[FALCON] ST shift read $FF8260.%d = $%0*X (as last written)\n",
                    size, size * 2, (unsigned)*out);
        return 1;
    }
    if (a < 0x00FF8200u || a + (uaecptr)size > 0x00FF820Eu)
        return 0;
    uint32_t phys = psvidel_getphys();
    uae_u32 v = 0;
    for (int i = 0; i < size; i++) {
        uae_u8 b;
        switch (a + (uaecptr)i) {
        case 0x00FF8200u: case 0x00FF8202u: case 0x00FF820Cu: b = 0; break;
        case 0x00FF8201u: b = (uae_u8)(phys >> 16); break;
        case 0x00FF8203u: b = (uae_u8)(phys >> 8);  break;
        case 0x00FF820Du: b = (uae_u8)phys;         break;
        default: return 0;
        }
        v = (v << 8) | b;
    }
    {
        static int said;
        if (said++ < 4)
            fprintf(stderr, "[FALCON] video base read $%06X.%d = $%0*X (Videl base $%06X)\n",
                    (unsigned)a, size, size * 2, (unsigned)v, (unsigned)phys);
    }
    *out = v;
    return 1;
}

/* PISTORM_WRBEHIND: RAM writes still queued go to the bus before the
 * guest touches the DMA/FDC registers ($FF8600-0F: real DMA reads and
 * writes real RAM, and dma_snoop pulls it back) or WRITES the video base
 * ($FF8200-03, $FF820C-0D: the screen shadow's mapping). One test when
 * none wait.
 * NOT the sync register $FF820A, which the first version included (the
 * whole $FF8200-0F row): Turrican II's lower border, 12 Nov 2026 - the
 * flush of the handler's stack frame and saved registers (~7 words, 5-7
 * us) ran in front of the 60 Hz write, so whenever the routine's own
 * padding was short the 60 and 50 Hz writes landed late (final counter
 * value $D0 -> $DC should bring the write 3 us sooner after the read;
 * measured 0.7), the return to 50 Hz came after line
 * 200's display start and the reflection was drawn 16 pixels across. */
static inline void stram_wb_io(uaecptr a, int wr)
{
    if (__builtin_expect(stram_wb_n != 0, 0)) {
        a &= 0x00FFFFFFu;
        if ((a & 0x00FFFFF0u) == 0x00FF8600u ||
            (wr && ((a >= 0x00FF8200u && a <= 0x00FF8203u) ||
                    (a >= 0x00FF820Cu && a <= 0x00FF820Du))))
            stram_wb_flush_slow();
    }
}

static void hw_bput(uaecptr a, uae_u32 v);   /* tt_hw: $FF8262 -> $FF8260 */
static uae_u32 hw_lget_raw(uaecptr a); static uae_u32 hw_wget_raw(uaecptr a); static uae_u32 hw_bget_raw(uaecptr a);
static void hw_lput_raw(uaecptr a, uae_u32 v); static void hw_wput_raw(uaecptr a, uae_u32 v); static void hw_bput_raw(uaecptr a, uae_u32 v);
static uae_u32 hw_lget_raw(uaecptr a)
{
    PROF_IO_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    return io_lget(a);
#else
    g_buserr = 0;
    fc_data();
    stram_wb_io(a, 0);
    a = hw_fold_addr(a);
    /* TT030 registers (tt_hw.c): a long touching one as two words */
    if (tt_hw_owns(a, 0) || tt_hw_owns(a + 3, 0))
        return (hw_wget(a) << 16) | (hw_wget(a + 2) & 0xFFFFu);

    if (fpu_in_regs(a) || nova_io_alias_addr(a))
        return 0;
    {
        uae_u32 vb;
        if (falcon_vbase_read(a, 4, &vb))
            return vb;
    }
    /* PSVIDEL owns the Falcon-only video registers once armed; a long
     * that touches one is taken as two words so each half goes where it
     * belongs (bus or register file) */
    if (psvidel_hw_owns(a) || psvidel_hw_owns(a + 2))
        return (hw_wget(a) << 16) | (hw_wget(a + 2) & 0xFFFFu);
    /* Falcon DSP host port / sound matrix (cfg falcon_dsp, once armed) */
    if (falcon_hw_owns(a))
        return falcon_hw_read(a, 4);
    if (emulator_falcon_tos() && (a & 0x00FFFFFCu) == 0x00FF8604u)
        return (hw_wget(a) << 16) | (hw_wget(a + 2) & 0xFFFFu);
    if (falcon_tos_owns(a))                 /* Falcon TOS: NVRAM, SCC */
        return falcon_tos_read(a, 4);
    {
        uae_u32 sv;
        if (ste_video_extras_read(a, 4, &sv))
            return sv;
    }

    switch (hw_page_addr(a))
    {
        case HW_PAGE_FDD_DMA:
        case HW_PAGE_PSG:
            return hw_fdd_lget(a);
        case HW_PAGE_BLITTER_LO:
        case HW_PAGE_BLITTER_HI:
            return hw_blitter_lget(a);
        case HW_PAGE_DMASND:
            /* host-emulated STE DMA sound: serve reads from the register
               shadow (the range bus-errors on the real ST bus) */
            if (DMA_Sound_enabled && dmasnd_owns(a))
                return dmasnd_reg_read32(a);
            return hw_bus_lget(a);
        case HW_PAGE_JOYPAD:
            return hw_joypad_get(a, 4);
        case HW_PAGE_ACIA:
        {
            if (a == KBD_ACIA_CTRL &&
                (KBD_USB_enabled || kbd_native_mouse_enabled() ||
                 kbd_ikbd_divert_active()))
            {
                /* long read spans status ($FFFC00) and data ($FFFC02):
                 * evaluate in bus order - status first, then data pop.
                 * Only the USB path merges the status; the native mouse
                 * path takes it raw. */
                uae_u8 s = KBD_USB_enabled
                    ? kbd_acia_status_merge(ps_acia_kbd_read8(KBD_ACIA_CTRL))
                    : ps_acia_kbd_read8(KBD_ACIA_CTRL);
                uae_u8 d = kbd_acia_data_read();
                uae_u32 v = ((uae_u32)s << 24) | 0x00FF0000u |
                            ((uae_u32)d << 8) | 0xFFu;
                pistorm_buserr(a, 0, true, sz_long);
                acia_trace("R", a, v, 4);
                return v;
            }
            if (kbd_acia_reg(a))
            {
                /* $FFFC00: status word + data word; $FFFC02: data word +
                 * the MIDI ACIA's status word, which is not ours */
                uae_u32 hi = ps_acia_kbd_read16(a);
                uae_u32 lo = (a == KBD_ACIA_CTRL)
                    ? ps_acia_kbd_read16(KBD_ACIA_DATA)
                    : ps_read_16(a + 2);
                uae_u32 v = (hi << 16) | (lo & 0xFFFFu);
                pistorm_buserr(a, 0, true, sz_long);
                acia_trace("R", a, v, 4);
                return v;
            }
            uae_u32 v = hw_bus_lget(a);
            acia_trace("R", a, v, 4);
            return v;
        }
        default:
            return hw_bus_lget(a);
    }
#endif
}

static uae_u32 hw_wget_raw(uaecptr a)
{
    PROF_IO_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    return io_wget(a);
#else
    g_buserr = 0;
    fc_data();
    stram_wb_io(a, 0);
    a = hw_fold_addr(a);
    if (tt_hw_owns(a, 0))                   /* TT030 registers (tt_hw.c) */
        return tt_hw_read(a, 2);
    if (__builtin_expect(beam_timed_reg(a), 0))
        pistorm_gov_sync_read();

    if (fpu_in_regs(a))
        return 0;
    if (nova_io_alias_addr(a))
        return et4000_io_read8(g_et4000, nova_io_alias_card_addr(a));
    if (hw_mfp_addr(a))
        return hw_mfp_wget(a);
    if (psvidel_hw_owns(a))
        return psvidel_hw_read(a, 2);
    {
        uae_u32 vb;
        if (falcon_vbase_read(a, 2, &vb))
            return vb;
    }
    if (falcon_hw_owns(a))
        return falcon_hw_read(a, 2);
    if (falcon_tos_owns(a))
        return falcon_tos_read(a, 2);
    {
        uae_u32 sv;
        if (ste_video_extras_read(a, 2, &sv))
            return sv;
    }

    switch (hw_page_addr(a))
    {
        case HW_PAGE_FDD_DMA:
        case HW_PAGE_PSG:
            return hw_fdd_wget(a);
        case HW_PAGE_BLITTER_LO:
        case HW_PAGE_BLITTER_HI:
            return hw_blitter_wget(a);
        case HW_PAGE_DMASND:
            /* host-emulated STE DMA sound: register shadow readback */
            if (DMA_Sound_enabled && dmasnd_owns(a))
                return dmasnd_reg_read16(a);
            return hw_bus_wget(a);
        case HW_PAGE_JOYPAD:
            return hw_joypad_get(a, 2);
        case HW_PAGE_ACIA:
        {
            if (kbd_acia_shadowed(a))
            {
                /* 6850 sits on D8-D15: register byte is the HIGH byte    */
                uae_u16 v;
                if (a == KBD_ACIA_CTRL)
                {
                    v = (uae_u16)ps_acia_kbd_read16(a);
                    v = (uae_u16)((kbd_acia_status_merge((uae_u8)(v >> 8)) << 8) |
                                  (v & 0xFF));
                }
                else
                {
                    v = (uae_u16)((kbd_acia_data_read() << 8) | 0xFF);
                }
                pistorm_buserr(a, 0, true, sz_word);
                acia_trace("R", a, v, 2);
                return v;
            }
            if (kbd_acia_reg(a))
            {
                uae_u16 v = ps_acia_kbd_read16(a);
                pistorm_buserr(a, 0, true, sz_word);
                acia_trace("R", a, v, 2);
                return v;
            }
            uae_u32 v = hw_bus_wget(a);
            acia_trace("R", a, v, 2);
            return v;
        }
        default:
            return hw_bus_wget(a);
    }
#endif
}

static uae_u32 hw_bget_raw(uaecptr a)
{
    PROF_IO_R(a);
#if PISTORM_LEGACY_MEM_HOOKS
    return io_bget(a);
#else
    g_buserr = 0;
    fc_data();
    stram_wb_io(a, 0);
    a = hw_fold_addr(a);
    if (tt_hw_owns(a, 0))                   /* TT030 registers (tt_hw.c) */
        return tt_hw_read(a, 1);
    if (__builtin_expect(beam_timed_reg(a), 0))
        pistorm_gov_sync_read();

    if (fpu_in_regs(a))
        return 0;
    if (nova_io_alias_addr(a))
        return et4000_io_read8(g_et4000, nova_io_alias_card_addr(a));
    if (hw_mfp_addr(a))
        return hw_mfp_bget(a);
    if (psvidel_hw_owns(a))
        return psvidel_hw_read(a, 1);
    {
        uae_u32 vb;
        if (falcon_vbase_read(a, 1, &vb))
            return vb;
    }
    if (falcon_hw_owns(a))
        return falcon_hw_read(a, 1);
    if (falcon_tos_owns(a))
        return falcon_tos_read(a, 1);
    {   /* $FF8001 and the video base: the guest reads back what IT
         * wrote, not what the chip holds - see pistorm_stram_phys_init()
         * and the shadow frame buffer */
        unsigned int mc;
        if (pistorm_stram_memcfg_read_shim(a, 1, &mc))
            return mc;
        if (pistorm_video_base_read_shim(a, 1, &mc))
            return mc;
    }
    {
        uae_u32 sv;
        if (ste_video_extras_read(a, 1, &sv))
            return sv;
    }

    switch (hw_page_addr(a))
    {
        case HW_PAGE_FDD_DMA:
        case HW_PAGE_PSG:
            return hw_fdd_bget(a);
        case HW_PAGE_BLITTER_LO:
        case HW_PAGE_BLITTER_HI:
            return hw_blitter_bget(a);
        case HW_PAGE_DMASND:
            /* host-emulated STE DMA sound: register shadow readback */
            if (DMA_Sound_enabled && dmasnd_owns(a))
                return dmasnd_reg_read8(a);
            return hw_bus_bget(a);
        case HW_PAGE_JOYPAD:
            return hw_joypad_get(a, 1);
        case HW_PAGE_ACIA:
        {
            if (kbd_acia_shadowed(a))
            {
                uae_u8 v = (a == KBD_ACIA_CTRL)
                    ? kbd_acia_status_merge(ps_acia_kbd_read8(a))
                    : kbd_acia_data_read();
                pistorm_buserr(a, 0, true, sz_byte);
                acia_trace("R", a, v, 1);
                return v;
            }
            if (kbd_acia_reg(a))
            {
                uae_u8 v = ps_acia_kbd_read8(a);
                pistorm_buserr(a, 0, true, sz_byte);
                acia_trace("R", a, v, 1);
                return v;
            }
            uae_u32 v = hw_bus_bget(a);
            acia_trace("R", a, v, 1);
            return v;
        }
        default:
            return hw_bus_bget(a);
    }
#endif
}

static void hw_lput_raw(uaecptr a, uae_u32 v)
{
    PROF_IO_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    io_lput(a, v);
#else
    g_buserr = 0;
    fc_data();
    stram_wb_io(a, 1);
    a = hw_fold_addr(a);
    /* memcfg ($FF8001) has no HW_PAGE case of its own and fell through
     * to hw_bus_* unsnooped - the model missed every guest memcfg write
     * on this, the dispatcher that actually runs (1MB Mega ST case) */
    stram_memcfg_snoop(a, v, 4);
    v = pistorm_stram_memcfg_bus_value(a, v, 4);   /* the chip keeps the
                                                      board's own value */
    v = tt_hw_bus_value(a, v, 4);           /* TT: no external sync      */
    /* TT030 registers (tt_hw.c): a long touching one as two words; the
     * ST palette, which the TT shares, is snooped on its way to the chip */
    if (tt_hw_owns(a, 1) || tt_hw_owns(a + 2, 1))
    {
        hw_wput(a, v >> 16);
        hw_wput(a + 2, v & 0xFFFFu);
        return;
    }
    tt_hw_snoop(a, v, 4);
    /* Falcon TOS: a long at $FF8604 is data then mode - as two words,
     * so the data byte reaches the 5380 register the old mode selects
     * and the mode word still goes to the real DMA chip */
    if (emulator_falcon_tos() && (a & 0x00FFFFFCu) == 0x00FF8604u)
    {
        hw_wput(a, v >> 16);
        hw_wput(a + 2, v & 0xFFFFu);
        return;
    }

    if (fpu_in_regs(a) || nova_io_alias_addr(a))
        return;
    if (psvidel_hw_owns(a) || psvidel_hw_owns(a + 2))
    {
        /* see hw_lget: split so each word goes where it belongs */
        hw_wput(a, v >> 16);
        hw_wput(a + 2, v & 0xFFFFu);
        return;
    }
    if (falcon_hw_owns(a)) {
        falcon_hw_write(a, v, 4);
        return;
    }
    if (falcon_tos_owns(a)) {
        falcon_tos_write(a, v, 4);
        return;
    }

    switch (hw_page_addr(a))
    {
        case HW_PAGE_VIDEO:
            /* NOTE: no BERR retry here. Shifter register writes are beam-
             * timed; a retry both delays the CPU and risks double-writing a
             * register whose first attempt actually landed. Games/demos that
             * race the beam need single-shot writes - the shifter output is
             * the reference display for those. */
        {
            beam_pal_sync(a);
            const uint64_t rta = rt_tick();
            st_video_snoop32(a, (uint32_t)v);
            psvidel_video_snoop(a, (uint32_t)v, 4);
            const uint64_t rtb = rt_tick();
            hw_bus_lput(a, v);
            rt_sync(a, (uint32_t)v, 4, rta, rtb); /* PISTORM_RASTER_TRACE */
            shm_io_write(a, (uint32_t)v, 4);   /* stamped as it landed */
        }
            stram_shadow_video_after(a, 4);
            break;
        case HW_PAGE_FDD_DMA:
            hw_fdd_lput(a, v);
            break;
        case HW_PAGE_PSG:
            ym2149_snoop32(a, (uint32_t)v);  /* shadow YM2149 -> HDMI */
            falcon_psg_snoop(a, (uint32_t)v, 4);   /* port A bit 4: DSP reset */
            hw_fdd_lput(a, v);
            break;
        case HW_PAGE_DMASND:
            if (DMA_Sound_enabled && dmasnd_owns(a))
            {
                dmasnd_snoop32(a, (uint32_t)v);  /* host owns the regs -  */
                break;                           /* don't BERR the ST bus */
            }
            hw_bus_lput(a, v);
            break;
        case HW_PAGE_BLITTER_LO:
        case HW_PAGE_BLITTER_HI:
            hw_blitter_lput(a, v);
            break;
        case HW_PAGE_MFP:
            if (hw_mfp_addr(a))
                hw_mfp_lput(a, v);
            else
                hw_bus_lput(a, v);
            break;
        case HW_PAGE_JOYPAD:
            if (JOY_USB_enabled && joy_usb_ste_addr(a))
                joy_usb_ste_write(a, 4, v);   /* column select shadow */
            if (joypad_port_claimed()) {
                /* see hw_joypad_idle: absent ports take the write */
                g_buserr = 0;
                ps_bus_lput(a, v);
                g_buserr = 0;
                break;
            }
            hw_bus_lput(a, v);
            break;
        case HW_PAGE_ACIA:
            if (KBD_USB_enabled && a == KBD_ACIA_CTRL)
            {
                kbd_usb_ctrl_snoop((uae_u8)(v >> 24));   /* $FFFC00      */
                v = (v & 0x00FFFFFFu) |
                    ((uae_u32)kbd_usb_ctrl_filter((uae_u8)(v >> 24)) << 24);
                kbd_usb_tx_snoop((uae_u8)(v >> 8));      /* $FFFC02      */
            }
            else if (a == KBD_ACIA_CTRL && kbd_native_tx_wanted())
                kbd_native_tx_snoop((uae_u8)(v >> 8));   /* $FFFC02      */
            if (a == KBD_ACIA_CTRL)
                ps_acia_kbd_ctrl_written((uint8_t)(v >> 24));
            hw_bus_lput(a, v);
            acia_trace("W", a, v, 4);
            break;
        default:
            hw_bus_lput(a, v);
            break;
    }
#endif
}

static void hw_wput_raw(uaecptr a, uae_u32 v)
{
    PROF_IO_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    io_wput(a, v);
#else
    g_buserr = 0;
    fc_data();
    stram_wb_io(a, 1);
    a = hw_fold_addr(a);
    stram_memcfg_snoop(a, v, 2);   /* see hw_lput */
    v = pistorm_stram_memcfg_bus_value(a, v, 2);
    v = tt_hw_bus_value(a, v, 2);           /* TT: no external sync       */
    falcon_tos_snoop(a, v, 2);
    tt_hw_snoop(a, v, 2);                   /* the ST palette, on a TT    */
    if (tt_hw_owns(a, 1)) {                 /* TT030 registers (tt_hw.c)  */
        int st = tt_hw_write(a, v & 0xFFFFu, 2);
        if (st >= 0)                        /* an ST mode in $FF8262: the */
            hw_bput(0x00FF8260u, (uae_u32)st);   /* ST Shifter shows it  */
        return;
    }

    if (fpu_in_regs(a))
        return;
    if (nova_io_alias_addr(a)) {
        et4000_io_write8(g_et4000, nova_io_alias_card_addr(a), (uae_u8)v);
        return;
    }
    /* PSVIDEL register: absorbed; one the STE also has ($FF820E,
     * $FF8264) is mirrored to the chip best-effort - a plain ST
     * bus-errors there and the guest must not see that */
    if (psvidel_hw_owns(a)) {
        if (psvidel_hw_write(a, v & 0xFFFFu, 2))
            psvidel_ste_mirror(a, v & 0xFFFFu, 2);
        return;
    }
    if (falcon_hw_owns(a)) {
        falcon_hw_write(a, v & 0xFFFFu, 2);
        return;
    }
    if (falcon_tos_owns(a)) {
        falcon_tos_write(a, v & 0xFFFFu, 2);
        return;
    }

    switch (hw_page_addr(a))
    {
        case HW_PAGE_VIDEO:
            if (a == 0x00FF820Au)
                v = ct60_sync(v, 2);
            st_video_snoop16(a, (uint16_t)v);
            psvidel_video_snoop(a, v & 0xFFFFu, 2);
            if (__builtin_expect(beam_timed_reg(a), 0))
                pistorm_gov_sync();
            else
                beam_pal_sync(a);
        {
            const uint64_t rtb = rt_tick();
            hw_bus_wput(a, v);
            rt_sync(a, (uint32_t)v, 2, rtb, rtb); /* PISTORM_RASTER_TRACE */
            shm_io_write(a, (uint32_t)v, 2);   /* stamped as it landed */
        }
            if (__builtin_expect(pistorm_tl_enabled(), 0))
                tl_video_write(a, v, 2);
            stram_shadow_video_after(a, 2);
            break;
        case HW_PAGE_FDD_DMA:
            hw_fdd_wput(a, v);
            break;
        case HW_PAGE_PSG:
            ym2149_snoop16(a, (uint16_t)v);  /* shadow YM2149 -> HDMI */
            falcon_psg_snoop(a, v & 0xFFFFu, 2);
            hw_fdd_wput(a, v);
            break;
        case HW_PAGE_DMASND:
            if (DMA_Sound_enabled && dmasnd_owns(a))
            {
                dmasnd_snoop16(a, (uint16_t)v);  /* host owns the regs */
                break;
            }
            hw_bus_wput(a, v);
            break;
        case HW_PAGE_BLITTER_LO:
        case HW_PAGE_BLITTER_HI:
            hw_blitter_wput(a, v);
            break;
        case HW_PAGE_MFP:
            if (hw_mfp_addr(a))
                hw_mfp_wput(a, v);
            else
                hw_bus_wput(a, v);
            break;
        case HW_PAGE_JOYPAD:
            if (JOY_USB_enabled && joy_usb_ste_addr(a))
                joy_usb_ste_write(a, 2, v);   /* column select shadow */
            if (joypad_port_claimed()) {
                /* see hw_joypad_idle: absent ports take the write */
                g_buserr = 0;
                ps_write_16(a, (uae_u16)v);
                g_buserr = 0;
                break;
            }
            hw_bus_wput(a, v);
            break;
        case HW_PAGE_ACIA:
            if (KBD_USB_enabled)
            {
                /* 6850 sits on D8-D15: the register byte is the HIGH byte */
                if (a == KBD_ACIA_CTRL)
                {
                    kbd_usb_ctrl_snoop((uae_u8)(v >> 8));
                    v = (v & 0x00FFu) |
                        ((uae_u32)kbd_usb_ctrl_filter((uae_u8)(v >> 8)) << 8);
                }
                else if (a == KBD_ACIA_DATA)
                    kbd_usb_tx_snoop((uae_u8)(v >> 8));
            }
            else if (a == KBD_ACIA_DATA && kbd_native_tx_wanted())
                kbd_native_tx_snoop((uae_u8)(v >> 8));
            if (a == KBD_ACIA_CTRL)
                ps_acia_kbd_ctrl_written((uint8_t)(v >> 8));
            hw_bus_wput(a, v);
            acia_trace("W", a, v, 2);
            break;
        default:
            hw_bus_wput(a, v);
            break;
    }
#endif
}

static void hw_bput_raw(uaecptr a, uae_u32 v)
{
    PROF_IO_W(a);
#if PISTORM_LEGACY_MEM_HOOKS
    io_bput(a, v);
#else
    g_buserr = 0;
    fc_data();
    stram_wb_io(a, 1);
    a = hw_fold_addr(a);
    stram_memcfg_snoop(a, v, 1);   /* see hw_lput */
    v = pistorm_stram_memcfg_bus_value(a, v, 1);
    v = tt_hw_bus_value(a, v, 1);           /* TT: no external sync       */
    falcon_tos_snoop(a, v, 1);
    if (tt_hw_owns(a, 1)) {                 /* TT030 registers (tt_hw.c)  */
        int st = tt_hw_write(a, v & 0xFFu, 1);
        if (st >= 0)
            hw_bput(0x00FF8260u, (uae_u32)st);
        return;
    }

    if (fpu_in_regs(a))
        return;
    if (nova_io_alias_addr(a)) {
        et4000_io_write8(g_et4000, nova_io_alias_card_addr(a), (uae_u8)v);
        return;
    }
    if (psvidel_hw_owns(a)) {
        if (psvidel_hw_write(a, v & 0xFFu, 1))
            psvidel_ste_mirror(a, v & 0xFFu, 1);
        return;
    }
    if (falcon_hw_owns(a)) {
        falcon_hw_write(a, v & 0xFFu, 1);
        return;
    }
    if (falcon_tos_owns(a)) {
        falcon_tos_write(a, v & 0xFFu, 1);
        return;
    }

    switch (hw_page_addr(a))
    {
        case HW_PAGE_VIDEO:
            if (a == 0x00FF820Au)
                v = ct60_sync(v, 1);
            st_video_snoop8(a, (uint8_t)v);
            psvidel_video_snoop(a, v & 0xFFu, 1);
            if (__builtin_expect(beam_timed_reg(a), 0))
                pistorm_gov_sync();
            else
                beam_pal_sync(a);
        {
            const uint64_t rtb = rt_tick();
            hw_bus_bput(a, v);
            rt_sync(a, (uint32_t)v, 1, rtb, rtb); /* PISTORM_RASTER_TRACE */
            shm_io_write(a, (uint32_t)v, 1);   /* stamped as it landed */
        }
            if (__builtin_expect(pistorm_tl_enabled(), 0))
                tl_video_write(a, v, 1);
            stram_shadow_video_after(a, 1);
            break;
        case HW_PAGE_FDD_DMA:
            hw_fdd_bput(a, v);
            break;
        case HW_PAGE_PSG:
            ym2149_snoop8(a, (uint8_t)v);    /* shadow YM2149 -> HDMI */
            falcon_psg_snoop(a, v & 0xFFu, 1);
            hw_fdd_bput(a, v);
            break;
        case HW_PAGE_DMASND:
            if (DMA_Sound_enabled && dmasnd_owns(a))
            {
                dmasnd_snoop8(a, (uint8_t)v);    /* host owns the regs */
                break;
            }
            hw_bus_bput(a, v);
            break;
        case HW_PAGE_BLITTER_LO:
        case HW_PAGE_BLITTER_HI:
            hw_blitter_bput(a, v);
            break;
        case HW_PAGE_MFP:
            if (hw_mfp_addr(a))
                hw_mfp_bput(a, v);
            else
                hw_bus_bput(a, v);
            break;
        case HW_PAGE_JOYPAD:
            if (JOY_USB_enabled && joy_usb_ste_addr(a))
                joy_usb_ste_write(a, 1, v);   /* column select shadow */
            if (joypad_port_claimed()) {
                /* see hw_joypad_idle: absent ports take the write */
                g_buserr = 0;
                ps_write_8(a, (uae_u8)v);
                g_buserr = 0;
                break;
            }
            hw_bus_bput(a, v);
            break;
        case HW_PAGE_ACIA:
            if (KBD_USB_enabled)
            {
                if (a == KBD_ACIA_CTRL)
                {
                    kbd_usb_ctrl_snoop((uae_u8)v);
                    v = kbd_usb_ctrl_filter((uae_u8)v);
                }
                else if (a == KBD_ACIA_DATA)
                    kbd_usb_tx_snoop((uae_u8)v);
            }
            else if (a == KBD_ACIA_DATA && kbd_native_tx_wanted())
                kbd_native_tx_snoop((uae_u8)v);
            if (a == KBD_ACIA_CTRL)
                ps_acia_kbd_ctrl_written((uint8_t)v);
            hw_bus_bput(a, v);
            acia_trace("W", a, v, 1);
            break;
        default:
            hw_bus_bput(a, v);
            break;
    }
#endif
}

/* PISTORM_IO_TRACE=<file>: every guest access to $FF8000-$FFFFFF, in
 * Hatari's --trace io_read,io_write format ("IO read.b $ffff8e09 = $01
 * pc=e00086"), so a run can be diffed line by line against Hatari's. The
 * outermost access only (a long split into words logs once, as a long).
 * Stops after PISTORM_IO_TRACE_MAX lines (default 400000). */
static FILE *g_iot;
static long g_iot_left = -1;
static int g_iot_depth;
static uae_u32 g_iot_pc;
static inline int iot_on(void)
{
    if (__builtin_expect(g_iot_left == -1, 0)) {
        const char *e = getenv("PISTORM_IO_TRACE");
        const char *m = getenv("PISTORM_IO_TRACE_MAX");
        g_iot_left = 0;
        if (e && *e && (g_iot = fopen(e, "w")) != NULL) {
            setvbuf(g_iot, NULL, _IOLBF, 0);
            g_iot_left = (m && *m) ? strtol(m, NULL, 0) : 400000;
            fprintf(stderr, "[IOTRACE] I/O accesses to %s (first %ld)\n", e, g_iot_left);
        }
    }
    /* a bus error longjmps out of a hw_*_raw call and leaves the depth
     * up: an access from another instruction is outermost again */
    if (g_iot_depth && regs.instruction_pc != g_iot_pc)
        g_iot_depth = 0;
    return g_iot_left > 0 && g_iot_depth == 0;
}
static void iot_line(int w, int size, uaecptr a, uae_u32 v)
{
    /* identical consecutive lines fold into "N repeats of: <line>", as
     * Hatari's trace does (a polled register would fill any cap); a
     * long run is flushed every 100000 so a hang in a poll still shows */
    static const char *fmt[] = { "", "$%02x", "$%04x", "", "$%08x" };
    static char last[96];
    static unsigned long reps;
    char val[16], line[96];
    snprintf(val, sizeof val, fmt[size], (unsigned)v);
    snprintf(line, sizeof line, "IO %s.%c $%08x = %s pc=%x", w ? "write" : "read",
             size == 1 ? 'b' : size == 2 ? 'w' : 'l',
             (unsigned)(0xFF000000u | (a & 0x00FFFFFFu)), val,
             (unsigned)(regs.instruction_pc & 0x00FFFFFFu));
    if (!strcmp(line, last)) {
        if (++reps >= 100000) { fprintf(g_iot, "%lu repeats of: %s\n", reps, last); reps = 0; }
        return;
    }
    if (reps) { fprintf(g_iot, "%lu repeats of: %s\n", reps, last); reps = 0; }
    strcpy(last, line);
    fprintf(g_iot, "%s\n", line);
    if (--g_iot_left == 0) { fprintf(g_iot, "IOTRACE: limit reached\n"); fclose(g_iot); g_iot = NULL; }
}
#define IOT_GET(n, sz) \
static uae_u32 hw_##n(uaecptr a) \
{ \
    if (!iot_on()) return hw_##n##_raw(a); \
    g_iot_pc = regs.instruction_pc; g_iot_depth++; uae_u32 v = hw_##n##_raw(a); g_iot_depth--; \
    iot_line(0, sz, a, v); return v; \
}
#define IOT_PUT(n, sz) \
static void hw_##n(uaecptr a, uae_u32 v) \
{ \
    if (!iot_on()) { hw_##n##_raw(a, v); return; } \
    iot_line(1, sz, a, v & (sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu)); \
    g_iot_pc = regs.instruction_pc; g_iot_depth++; hw_##n##_raw(a, v); g_iot_depth--; \
}
IOT_GET(lget, 4) IOT_GET(wget, 2) IOT_GET(bget, 1)
IOT_PUT(lput, 4) IOT_PUT(wput, 2) IOT_PUT(bput, 1)

static int hw_check(uaecptr a, uae_u32 sz) { return 0; }
static uae_u8 *hw_xlate(uaecptr a) { return natmem_offset + a; }

static addrbank pistorm_hw_bank = {
    hw_lget, hw_wget, hw_bget,
    hw_lput, hw_wput, hw_bput,
    hw_xlate, hw_check, NULL, "pistorm HW I/O", "pistorm HW I/O",
    hw_lget, hw_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};


/* ====================================================================== *
 * LOW-RAM bank — paste into pistorm_natmem.cpp next to pistorm_stram_bank.
 * --------------------------------------------------------------------- *
 * First 64KB of ST-RAM = exception vectors (0x000-0x3FF) + TOS/OS system
 * variables. Match the working Musashi model: reads come from the mirror,
 * writes update the mirror and write through to the real bus.
 * ====================================================================== */
static uae_u32 lo_lget(uaecptr a) { return do_get_mem_long((uae_u32 *)(natmem_offset + a)); }
static uae_u32 lo_wget(uaecptr a) { return do_get_mem_word((uae_u16 *)(natmem_offset + a)); }
static uae_u32 lo_bget(uaecptr a) { return natmem_offset[a]; }
#if (0)
static void lo_lput(uaecptr a, uae_u32 v)
{
    do_put_mem_long((uae_u32 *)(natmem_offset + a), v);
    if (a >= 8)
    {
        g_buserr = 0;
        fc_data();
        ps_write_32(a & 0x00FFFFFF, v);
        pistorm_buserr(a, v, false, sz_long);
    }
    pistorm_smc(a, 4);
}
static void lo_wput(uaecptr a, uae_u32 v)
{
    do_put_mem_word((uae_u16 *)(natmem_offset + a), (uae_u16)v);
    if (a >= 8)
    {
        g_buserr = 0;
        fc_data();
        ps_write_16(a & 0x00FFFFFF, (uint16_t)v);
        pistorm_buserr(a, v, false, sz_word);
    }
    pistorm_smc(a, 2);
}
static void lo_bput(uaecptr a, uae_u32 v)
{
    natmem_offset[a] = (uae_u8)v;
    if (a >= 8)
    {
        g_buserr = 0;
        fc_data();
        ps_write_8(a & 0x00FFFFFF, (uint8_t)v);
        pistorm_buserr(a, v, false, sz_byte);
    }
    pistorm_smc(a, 1);
}
#else
static void lo_lput(uaecptr a, uae_u32 v)
{
    do_put_mem_long((uae_u32 *)(natmem_offset + a), v);
    pistorm_smc(a, 4);
}
static void lo_wput(uaecptr a, uae_u32 v)
{
    do_put_mem_word((uae_u16 *)(natmem_offset + a), (uae_u16)v);
    pistorm_smc(a, 2);
}
static void lo_bput(uaecptr a, uae_u32 v)
{
    natmem_offset[a] = (uae_u8)v;
    pistorm_smc(a, 1);
}
#endif
static uae_u8 *lo_xlate(uaecptr a) { return natmem_offset + a; }
static int lo_check(uaecptr a, uae_u32 sz) { return 1; }

static addrbank pistorm_lowram_bank = {
    lo_lget, lo_wget, lo_bget,
    lo_lput, lo_wput, lo_bput,
    lo_xlate, lo_check, NULL, "ST-RAM-LOW", "ST-RAM-LOW",
    lo_lget, lo_wget,
    ABFLAG_RAM | ABFLAG_DIRECTACCESS,
    /* jit_read_flag = 0: reads inline via the read-guard (fast, no SMC needed).
     * jit_write_flag = S_WRITE: writes MUST take the handler (lo_?put calls
     * pistorm_smc for software SMC on ST-RAM). This also keeps TT-RAM as the
     * ONLY jit_write_flag==0 bank, which is exactly what the JIT write-guard
     * (jnf_MEM_WRITE_GUARDED_*) inlines - so no ST-RAM store can bypass SMC. */
    0, S_WRITE
};

/* ---- in jit_mem_init(), in the baseaddr block (next to the others): ----
 *
 *     pistorm_lowram_bank.baseaddr = natmem_offset + 0;
 *
 * ---- and in jit_mem_init(), IMMEDIATELY AFTER the ST-RAM map_region: ----
 *
 *     map_region(0, ST_RAM_SIZE, &pistorm_stram_bank);
 *     map_region(0, 0x10000,     &pistorm_lowram_bank);   // overlay low 64KB: mirror-only
 *
 * The low overlay must come AFTER the ST-RAM map so it wins for 0x0-0xFFFF.
 *
 * TUNING: 0x10000 captures 99% of the write-through per the profile. You can
 * raise it (e.g. 0x80000) once you confirm nothing in that span is a live
 * framebuffer or DMA target — re-run the profiler's write-page list and check
 * no high-traffic page sits inside the range you make mirror-only.
 * ---------------------------------------------------------------------- */

/* ================================================================== */
/* ST-RAM bank — read direct from mirror, optional write-through + SMC  */
/* ================================================================== */

/* Longs go word-by-word when the ST fold is live: the folded mapping is
 * discontinuous at every 0x400 boundary, so one flat 4-byte access could
 * span two chip cells that are not adjacent in the backing. */
static uae_u32 sr_lget(uaecptr a)
{
    if (__builtin_expect(g_stram_fold_hook, 0))
        return ((uae_u32)do_get_mem_word((uae_u16 *)sr_ptr(a)) << 16) |
                do_get_mem_word((uae_u16 *)sr_ptr(a + 2));
    return do_get_mem_long((uae_u32 *)(natmem_offset + a));
}
static uae_u32 sr_wget(uaecptr a) { return do_get_mem_word((uae_u16 *)sr_ptr(a)); }
static uae_u32 sr_bget(uaecptr a) { return *sr_ptr(a); }

/*
static uae_u32 sr_lget(uaecptr a){ fc_data(); a &= 0x00FFFFFF; uae_u32 v=ps_read_32(a); pistorm_buserr(a,0,true,sz_long); return v; }
static uae_u32 sr_wget(uaecptr a){ fc_data(); a &= 0x00FFFFFF; uae_u32 v=ps_read_16(a); pistorm_buserr(a,0,true,sz_long); return v; }
static uae_u32 sr_bget(uaecptr a){ fc_data(); a &= 0x00FFFFFF; uae_u32 v=ps_read_8(a); pistorm_buserr(a,0,true,sz_long); return v;}
*/
/* Exact HDMI mirror: a write into the screen being shown is logged with
 * the value it replaces (shifter_mirror.c), before the store. One range
 * test per write when the mirror is off (all lengths 0). */
static inline void shm_ram_w(uaecptr a, int sz, uae_u32 v)
{
    if (__builtin_expect(shm_ram_hit(a) | (sz == 4 && shm_ram_hit(a + 2)), 0)) {
        if (sz == 4) {
            shm_log_ram(a, 2, do_get_mem_word((uae_u16 *)sr_ptr(a)), v >> 16);
            shm_log_ram(a + 2, 2, do_get_mem_word((uae_u16 *)sr_ptr(a + 2)), v & 0xFFFFu);
        } else if (sz == 2)
            shm_log_ram(a, 2, do_get_mem_word((uae_u16 *)sr_ptr(a)), v & 0xFFFFu);
        else
            shm_log_ram(a, 1, *sr_ptr(a), v & 0xFFu);
    }
}

/* The write-through itself. PISTORM_WRBEHIND=1: a write made while an
 * interrupt handler runs waits in a FIFO and reaches the bus when the
 * handler ends (platforms/atari/stram_wb.c - why, and the rules). */
extern int pistorm_handler_running(void);          /* newcpu.cpp */
extern int pistorm_irq_deliverable(void);
extern "C" int stram_wb_irq_due(void) { return pistorm_irq_deliverable(); }
static inline void stram_bus_put(uae_u32 bus_a, uae_u32 v, int size)
{
    fc_data();
    if (__builtin_expect(stram_wb_on, 0)) {
        const int in_h = pistorm_handler_running();
        if (in_h || stram_wb_n) {
            if (size == 4) {
                stram_wb_slow(bus_a, v >> 16, 2, fc, in_h);
                stram_wb_slow(bus_a + 2, v & 0xFFFFu, 2, fc, in_h);
            } else
                stram_wb_slow(bus_a, v, size, fc, in_h);
            return;
        }
    }
    if (size == 4)      ps_write_32(bus_a, v);
    else if (size == 2) ps_write_16(bus_a, (uint16_t)v);
    else                ps_write_8(bus_a, (uint8_t)v);
}

static void sr_lput(uaecptr a, uae_u32 v)
{
    PROF_STRAM_W(a);
    g_buserr = 0;
    shm_ram_w(a, 4, v);
    if (__builtin_expect(g_stram_fold_hook, 0)) {
        do_put_mem_word((uae_u16 *)sr_ptr(a),     (uae_u16)(v >> 16));
        do_put_mem_word((uae_u16 *)sr_ptr(a + 2), (uae_u16)v);
    } else
        do_put_mem_long((uae_u32 *)(natmem_offset + a), v); // update mirror (BE)
    stram_snoop_lowram(a, 4);
    if (stram_needs_bus_write(a, 4)) {
        uae_u32 bus_a = stram_bus_addr(a);   /* screen -> shadow */
        stram_bus_put(bus_a, v, 4);         // write-through to bus
    }
    pistorm_smc(a, 4);
}
static void sr_wput(uaecptr a, uae_u32 v)
{
    PROF_STRAM_W(a);
    g_buserr = 0;
    shm_ram_w(a, 2, v);
    do_put_mem_word((uae_u16 *)sr_ptr(a), (uae_u16)v);
    stram_snoop_lowram(a, 2);
    if (stram_needs_bus_write(a, 2)) {
        uae_u32 bus_a = stram_bus_addr(a);   /* screen -> shadow */
        stram_bus_put(bus_a, v, 2);
    }
    pistorm_smc(a, 2);
}
static void sr_bput(uaecptr a, uae_u32 v)
{
    PROF_STRAM_W(a);
    g_buserr = 0;
    shm_ram_w(a, 1, v);
    *sr_ptr(a) = (uae_u8)v;
    stram_snoop_lowram(a, 1);
    if (stram_needs_bus_write(a, 1)) {
        uae_u32 bus_a = stram_bus_addr(a);   /* screen -> shadow */
        stram_bus_put(bus_a, v, 1);
    }
    pistorm_smc(a, 1);
}
static uae_u8 *sr_xlate(uaecptr a) { return natmem_offset + a; }
static int sr_check(uaecptr a, uae_u32 sz) { return 1; } // return a < ST_RAM_SIZE; }

/* ---- emulated blitter memory hooks (st_blitter.c) ----------------------
 * Reads come from the natmem mirror (coherent: every CPU write updates it).
 * Writes follow the exact CPU ST-RAM write path: mirror + snoop +
 * write-through to the real bus (so the physical shifter displays the
 * result) + JIT SMC invalidation. */
/* TT-RAM: the emulated blitter is given TT-RAM addresses (st_blitter.c) -
 * plain host memory; a store into a TT-RAM code page is caught by the
 * mprotect SMC handler (ttsmc_sigsegv) like any other host store. */
static inline int blit_tt(uint32_t a)
{
    return tt_ram_available && a >= TT_RAM_BASE && a - TT_RAM_BASE < tt_ram_size - 1u;
}

extern "C" uint16_t pistorm_blit_read16(uint32_t a)
{
    if (blit_tt(a))
        return do_get_mem_word((uae_u16 *)(natmem_offset + (a & ~1u)));
    a &= 0x00FFFFFEu;
    return do_get_mem_word((uae_u16 *)(natmem_offset + a));
}

extern "C" void pistorm_blit_write16(uint32_t a, uint16_t v)
{
    if (blit_tt(a)) {
        do_put_mem_word((uae_u16 *)(natmem_offset + (a & ~1u)), v);
        return;
    }
    a &= 0x00FFFFFEu;
    if (a >= g_stram_top)
        return;                       /* the 24-bit blitter only writes ST-RAM */
    if (__builtin_expect(shm_ram_hit(a), 0))
        shm_log_ram(a, 2, do_get_mem_word((uae_u16 *)(natmem_offset + a)), v);
    do_put_mem_word((uae_u16 *)(natmem_offset + a), v);
    stram_snoop_lowram(a, 2);
    if (stram_needs_bus_write(a, 2))
    {
        uint8_t old_fc = fc;
        stram_wb_flush();               /* older handler writes first */
        fc = 5;
        g_buserr = 0;
        ps_write_16(stram_bus_addr(a), v);   /* screen -> shadow */
        g_buserr = 0;
        fc = old_fc;
    }
    pistorm_smc(a, 2);
}

/* ---- DMA (floppy/ACSI) into ST-RAM: the CPU's write rules ---------------
 * A DMA transfer lands in the natmem mirror (the copy the CPU reads) and
 * reaches the real bus only where a CPU write would - low RAM and the
 * screen window (stram_needs_bus_write), through the screen shadow - with
 * the HDMI mirror told of every screen word it overwrites.
 *
 * It used to go out byte by byte with ps_write_8 to every address under
 * 4MB, on the CPU thread, before the command finished. Bad Apple, 6 Nov
 * 2026: EmuTOS's last CDB byte (move.l d0,$FF8604 at $E01C40) then took
 * ~55 ms 484 times in 230 s, no interrupt was taken meanwhile, and three
 * 60 Hz VBLs each time collapsed into one - the clip ran at 54.6 VBLs a
 * second, slow, mirror on or off. The buffer it streams into is outside
 * the screen, so those bytes never needed the bus: the CPU reads its own
 * copy, and nothing else on a plain ST reads that RAM. */
extern "C" void pistorm_dma_write_stram(uint32_t a, const uint8_t *src, uint32_t n)
{
    a &= 0x00FFFFFFu;
    if (a >= g_stram_top)
        return;
    if (n > g_stram_top - a)
        n = g_stram_top - a;
    const uint8_t old_fc = fc;
    int fc_set = 0;
    uint32_t i = 0;
    stram_wb_flush();                   /* older handler writes first */
    while (i < n) {
        const uint32_t ad = a + i;
        if (!(ad & 1u) && i + 1u < n) {                  /* a whole word */
            const uae_u16 v = (uae_u16)((src[i] << 8) | src[i + 1]);
            if (__builtin_expect(shm_ram_hit(ad), 0))
                shm_log_ram(ad, 2, do_get_mem_word((uae_u16 *)(natmem_offset + ad)), v);
            do_put_mem_word((uae_u16 *)(natmem_offset + ad), v);
            if (stram_needs_bus_write(ad, 2)) {
                if (!fc_set) { fc = 5; fc_set = 1; }
                g_buserr = 0;
                ps_write_16(stram_bus_addr(ad), v);
            }
            i += 2;
        } else {                                         /* odd edge */
            const uae_u8 v = src[i];
            if (__builtin_expect(shm_ram_hit(ad), 0))
                shm_log_ram(ad, 1, natmem_offset[ad], v);
            natmem_offset[ad] = v;
            if (stram_needs_bus_write(ad, 1)) {
                if (!fc_set) { fc = 5; fc_set = 1; }
                g_buserr = 0;
                ps_write_8(stram_bus_addr(ad), v);
            }
            i += 1;
        }
    }
    if (fc_set) { g_buserr = 0; fc = old_fc; }
    if (a < 0x452u)
        stram_snoop_lowram(a, (int)(n < 0x452u ? n : 0x452u));
    pistorm_smc(a, n);
}

static addrbank pistorm_stram_bank = {
    sr_lget,
    sr_wget,
    sr_bget,
    sr_lput,
    sr_wput,
    sr_bput,
    sr_xlate,
    sr_check,
    NULL,
    "ST-RAM",
    "ST-RAM",
    sr_lget,
    sr_wget, // opcode fetch = direct read
    ABFLAG_RAM | ABFLAG_DIRECTACCESS,
    0,
    S_WRITE, // reads direct, writes special
};

/* ROM bank — direct read, writes ignored */
static uae_u32 rom_lget(uaecptr a) { return do_get_mem_long((uae_u32 *)(natmem_offset + a)); }
static uae_u32 rom_wget(uaecptr a) { return do_get_mem_word((uae_u16 *)(natmem_offset + a)); }
static uae_u32 rom_bget(uaecptr a) { return natmem_offset[a]; }
static void rom_nop_put(uaecptr, uae_u32) {}
static uae_u8 *rom_xlate(uaecptr a) { return natmem_offset + a; }
static int rom_check(uaecptr a, uae_u32 sz) { return 1; } // return (a >= ROM_BASE && a < ROM_TOP); }

static addrbank pistorm_rom_bank = {
    rom_lget, rom_wget, rom_bget,
    rom_nop_put, rom_nop_put, rom_nop_put,
    rom_xlate, rom_check, NULL, "TOS ROM", "TOS ROM",
    rom_lget, rom_wget,
    ABFLAG_ROM | ABFLAG_DIRECTACCESS | ABFLAG_CACHE_ENABLE_ALL,
    0, S_WRITE // fully direct, no special
};

/* TT-RAM bank — pure host, direct R/W, native (mprotect) SMC like stock fast RAM */
static uae_u32 tt_lget(uaecptr a) { return do_get_mem_long((uae_u32 *)(natmem_offset + a)); }
static uae_u32 tt_wget(uaecptr a) { return do_get_mem_word((uae_u16 *)(natmem_offset + a)); }
static uae_u32 tt_bget(uaecptr a) { return natmem_offset[a]; }
static void tt_lput(uaecptr a, uae_u32 v) { do_put_mem_long((uae_u32 *)(natmem_offset + a), v); }
static void tt_wput(uaecptr a, uae_u32 v) { do_put_mem_word((uae_u16 *)(natmem_offset + a), (uae_u16)v); }
static void tt_bput(uaecptr a, uae_u32 v) { natmem_offset[a] = (uae_u8)v; }
static uae_u8 *tt_xlate(uaecptr a) { return natmem_offset + a; }
static int tt_check(uaecptr a, uae_u32 sz) { return (a >= TT_RAM_BASE) && a < (TT_RAM_BASE + tt_ram_size); }

static addrbank pistorm_ttram_bank = {
    tt_lget, tt_wget, tt_bget,
    tt_lput, tt_wput, tt_bput,
    tt_xlate, tt_check, NULL, "TT-RAM", "TT-RAM",
    tt_lget, tt_wget,
    ABFLAG_RAM | ABFLAG_DIRECTACCESS | ABFLAG_CACHE_ENABLE_ALL,
    0, 0};

extern "C" uint8_t *et4000_engine_vram_ptr(void);

static uint8_t *pistorm_fvdi_fb;
static uint32_t pistorm_fvdi_mode_width = 640;
static uint32_t pistorm_fvdi_mode_height = 480;
static uint32_t pistorm_fvdi_mode_bpp = 32;
static int pistorm_fvdi_active;
static volatile uint64_t pistorm_fvdi_write_count_state;
static volatile uint64_t pistorm_fvdi_write_bytes_state;
static uint32_t pistorm_fvdi_first_write_state = 0xffffffffu;
static uint32_t pistorm_fvdi_last_write_state;

/* 8bpp (indexed) fVDI mode: the hardware palette the guest driver programs
 * through FVDI_SET_COLOR, as host XRGB8888. The render thread converts the
 * chunky index framebuffer through it; the generation count tells it a
 * palette change needs a full-frame re-render even when no pixel moved. */
static uint32_t pistorm_fvdi_pal[256];
static volatile uint32_t pistorm_fvdi_pal_gen_state;

extern "C" uint32_t pistorm_fvdi_fb_base(void)
{
    return FVDI_FB_BASE;
}

extern "C" uint32_t pistorm_fvdi_fb_size(void)
{
    return FVDI_FB_MAX_BYTES;
}

extern "C" uint8_t *pistorm_fvdi_fb_ptr(void)
{
    return pistorm_fvdi_fb;
}

extern "C" uint32_t pistorm_fvdi_width(void)
{
    return pistorm_fvdi_mode_width;
}

extern "C" uint32_t pistorm_fvdi_height(void)
{
    return pistorm_fvdi_mode_height;
}

extern "C" uint32_t pistorm_fvdi_bpp(void)
{
    return pistorm_fvdi_mode_bpp;
}

extern "C" int pistorm_fvdi_is_active(void)
{
    return pistorm_fvdi_active;
}

extern "C" void pistorm_fvdi_set_palette(uint32_t idx, uint32_t r,
                                         uint32_t g, uint32_t b)
{
    if (idx > 255u)
        return;
    pistorm_fvdi_pal[idx] = 0xff000000u | ((r & 0xffu) << 16) |
                            ((g & 0xffu) << 8) | (b & 0xffu);
    __atomic_add_fetch(&pistorm_fvdi_pal_gen_state, 1u, __ATOMIC_RELEASE);
}

extern "C" const uint32_t *pistorm_fvdi_palette(void)
{
    return pistorm_fvdi_pal;
}

extern "C" uint32_t pistorm_fvdi_palette_gen(void)
{
    return __atomic_load_n(&pistorm_fvdi_pal_gen_state, __ATOMIC_ACQUIRE);
}

extern "C" uint64_t pistorm_fvdi_write_count(void)
{
    return pistorm_fvdi_write_count_state;
}

extern "C" uint64_t pistorm_fvdi_write_bytes(void)
{
    return pistorm_fvdi_write_bytes_state;
}

extern "C" uint32_t pistorm_fvdi_first_write(void)
{
    return pistorm_fvdi_first_write_state;
}

extern "C" uint32_t pistorm_fvdi_last_write(void)
{
    return pistorm_fvdi_last_write_state;
}

extern "C" int pistorm_fvdi_set_mode(uint32_t width, uint32_t height, uint32_t bpp)
{
    uint64_t bytes;

    if (!pistorm_fvdi_fb || width == 0 || height == 0)
        return 0;
    if (bpp != 8 && bpp != 16 && bpp != 32)
        return 0;

    bytes = (uint64_t)width * height * (bpp / 8);
    if (bytes == 0 || bytes > FVDI_FB_MAX_BYTES)
        return 0;

    pistorm_fvdi_mode_width = width;
    pistorm_fvdi_mode_height = height;
    pistorm_fvdi_mode_bpp = bpp;
    pistorm_fvdi_active = 1;
    pistorm_fvdi_write_count_state = 0;
    pistorm_fvdi_write_bytes_state = 0;
    pistorm_fvdi_first_write_state = 0xffffffffu;
    pistorm_fvdi_last_write_state = 0;
    memset(pistorm_fvdi_fb, 0, (size_t)bytes);
    return 1;
}

/* Dirty rectangle since the render thread last fetched it. Single writer
 * (CPU thread), single reader (render thread, fetch-and-reset).
 *
 * The whole rect - first and last dirty row, first and one-past-last dirty
 * byte within a row - is ONE 64-bit word (16 bits each), merged with a
 * compare-and-swap and taken with an exchange, so a note and a fetch can
 * never tear: a fetch that lands between the writer's read and its CAS
 * makes the CAS fail, and the retry merges the note into the fresh (empty)
 * rect. The old scheme kept four plain words: the reader took the old max,
 * the writer's compare had already seen that old max and skipped, and the
 * next note then rebuilt a "valid" extent that did not cover the first one
 * - a row lost for good. Four separate atomics would still let the rows of
 * one note pair with the columns of another. Hence one word.
 *
 * A note that stays inside one row yields an exact column span; one that
 * crosses rows means full width. That lets the render convert/copy a dirty
 * RECT instead of full-width bands - dragging a 640px window on a 1920px
 * screen is 3x less traffic. */
#define FVDI_DIRTY_EMPTY 0xffff0000ffff0000ull   /* rmin=ffff rmax=0 xmin=ffff xmax=0 */

static uint64_t pistorm_fvdi_dirty_rect = FVDI_DIRTY_EMPTY;

static inline uint64_t fvdi_dirty_pack(uint32_t rmin, uint32_t rmax,
                                       uint32_t xmin, uint32_t xmax)
{
    return ((uint64_t)rmin << 48) | ((uint64_t)rmax << 32) |
           ((uint64_t)xmin << 16) | (uint64_t)xmax;
}

static inline void fvdi_note_write(uint32_t o, uint32_t bytes)
{
    pistorm_fvdi_write_count_state++;
    pistorm_fvdi_write_bytes_state += bytes;
    if (o < pistorm_fvdi_first_write_state)
        pistorm_fvdi_first_write_state = o;
    pistorm_fvdi_last_write_state = o;

    uint32_t rb = pistorm_fvdi_mode_width * (pistorm_fvdi_mode_bpp / 8);
    if (!rb || !bytes)
        return;
    uint32_t r0 = o / rb, r1 = (o + bytes - 1) / rb;
    uint32_t x0, x1e;                          /* [x0, x1e) within a row */
    if (r0 == r1) { x0 = o - r0 * rb; x1e = x0 + bytes; }
    else          { x0 = 0;           x1e = rb; }
    if (r1 > 0xfffeu) r1 = 0xfffeu;            /* 16-bit fields (no mode is */
    if (r0 > r1) r0 = r1;                      /* anywhere near) */
    if (x1e > 0xffffu) { x0 = 0; x1e = 0xffffu; }

    uint64_t old = __atomic_load_n(&pistorm_fvdi_dirty_rect, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t rmin = (uint32_t)(old >> 48), rmax = (uint32_t)(old >> 32) & 0xffffu;
        uint32_t xmin = (uint32_t)(old >> 16) & 0xffffu, xmax = (uint32_t)old & 0xffffu;
        if (r0 < rmin) rmin = r0;
        if (r1 > rmax) rmax = r1;
        if (x0 < xmin) xmin = x0;
        if (x1e > xmax) xmax = x1e;
        uint64_t nw = fvdi_dirty_pack(rmin, rmax, xmin, xmax);
        if (nw == old)
            return;
        if (__atomic_compare_exchange_n(&pistorm_fvdi_dirty_rect, &old, nw, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
        /* old now holds the current word (the reader reset it): retry */
    }
}

/* Unpack a rect word into the byte extents the render works in:
 * [mn, mx) row bytes, [xmn, xmx) bytes within a row. Empty -> mx <= mn. */
static inline void fvdi_dirty_unpack(uint64_t e, uint32_t *mn, uint32_t *mx,
                                     uint32_t *xmn, uint32_t *xmx)
{
    uint32_t rb = pistorm_fvdi_mode_width * (pistorm_fvdi_mode_bpp / 8);
    uint32_t rmin = (uint32_t)(e >> 48), rmax = (uint32_t)(e >> 32) & 0xffffu;
    if (rmin > rmax || !rb) {
        *mn = 0xffffffffu; *mx = 0;
    } else {
        *mn = rmin * rb; *mx = (rmax + 1u) * rb;
    }
    *xmn = (uint32_t)(e >> 16) & 0xffffu;
    *xmx = (uint32_t)e & 0xffffu;
}

extern "C" void pistorm_fvdi_fetch_dirty(uint32_t *mn, uint32_t *mx)
{
    uint32_t xmn, xmx;
    uint64_t e = __atomic_exchange_n(&pistorm_fvdi_dirty_rect, FVDI_DIRTY_EMPTY, __ATOMIC_ACQ_REL);
    fvdi_dirty_unpack(e, mn, mx, &xmn, &xmx);
}

/* Fetch-and-reset the dirty rect: row byte extent + column byte extent.
 * Taken whole, so (mx <= mn) only ever means "nothing noted" - which the
 * reader still answers with a full render whenever the write count moved. */
extern "C" void pistorm_fvdi_fetch_dirty_rect(uint32_t *mn, uint32_t *mx,
                                              uint32_t *xmn, uint32_t *xmx)
{
    uint64_t e = __atomic_exchange_n(&pistorm_fvdi_dirty_rect, FVDI_DIRTY_EMPTY, __ATOMIC_ACQ_REL);
    fvdi_dirty_unpack(e, mn, mx, xmn, xmx);
}

/* The rect as it stands, in rows and pixels, without taking it (trace). */
extern "C" void pistorm_fvdi_peek_dirty(uint32_t *r0, uint32_t *r1,
                                        uint32_t *px0, uint32_t *px1)
{
    uint64_t e = __atomic_load_n(&pistorm_fvdi_dirty_rect, __ATOMIC_ACQUIRE);
    uint32_t bpp = pistorm_fvdi_mode_bpp / 8;
    if (!bpp) bpp = 1;
    *r0 = (uint32_t)(e >> 48);
    *r1 = (uint32_t)(e >> 32) & 0xffffu;
    *px0 = ((uint32_t)(e >> 16) & 0xffffu) / bpp;
    *px1 = ((uint32_t)e & 0xffffu) / bpp;      /* one past */
}

extern "C" void pistorm_fvdi_note_host_write(uint32_t o, uint32_t bytes)
{
    fvdi_note_write(o, bytes);
}

static inline uint32_t fvdi_off(uaecptr a)
{
    return (uint32_t)(a - FVDI_FB_BASE);
}

static uae_u32 fvdi_lget(uaecptr a)
{
    uint32_t o = fvdi_off(a);
    if (!pistorm_fvdi_fb || o + 3 >= FVDI_FB_MAX_BYTES)
        return 0;
    return ((uae_u32)pistorm_fvdi_fb[o] << 24) |
           ((uae_u32)pistorm_fvdi_fb[o + 1] << 16) |
           ((uae_u32)pistorm_fvdi_fb[o + 2] << 8) |
           pistorm_fvdi_fb[o + 3];
}

static uae_u32 fvdi_wget(uaecptr a)
{
    uint32_t o = fvdi_off(a);
    if (!pistorm_fvdi_fb || o + 1 >= FVDI_FB_MAX_BYTES)
        return 0;
    return ((uae_u32)pistorm_fvdi_fb[o] << 8) | pistorm_fvdi_fb[o + 1];
}

static uae_u32 fvdi_bget(uaecptr a)
{
    uint32_t o = fvdi_off(a);
    if (!pistorm_fvdi_fb || o >= FVDI_FB_MAX_BYTES)
        return 0;
    return pistorm_fvdi_fb[o];
}

static void fvdi_lput(uaecptr a, uae_u32 v)
{
    uint32_t o = fvdi_off(a);
    if (!pistorm_fvdi_fb || o + 3 >= FVDI_FB_MAX_BYTES)
        return;
    pistorm_fvdi_fb[o] = (uae_u8)(v >> 24);
    pistorm_fvdi_fb[o + 1] = (uae_u8)(v >> 16);
    pistorm_fvdi_fb[o + 2] = (uae_u8)(v >> 8);
    pistorm_fvdi_fb[o + 3] = (uae_u8)v;
    fvdi_note_write(o, 4);
}

static void fvdi_wput(uaecptr a, uae_u32 v)
{
    uint32_t o = fvdi_off(a);
    if (!pistorm_fvdi_fb || o + 1 >= FVDI_FB_MAX_BYTES)
        return;
    pistorm_fvdi_fb[o] = (uae_u8)(v >> 8);
    pistorm_fvdi_fb[o + 1] = (uae_u8)v;
    fvdi_note_write(o, 2);
}

static void fvdi_bput(uaecptr a, uae_u32 v)
{
    uint32_t o = fvdi_off(a);
    if (!pistorm_fvdi_fb || o >= FVDI_FB_MAX_BYTES)
        return;
    pistorm_fvdi_fb[o] = (uae_u8)v;
    fvdi_note_write(o, 1);
}

static uae_u8 *fvdi_xlate(uaecptr a)
{
    return pistorm_fvdi_fb ? pistorm_fvdi_fb + fvdi_off(a) : NULL;
}

static int fvdi_check(uaecptr a, uae_u32 sz)
{
    return pistorm_fvdi_fb &&
           a >= FVDI_FB_BASE &&
           sz <= FVDI_FB_MAX_BYTES &&
           a - FVDI_FB_BASE <= FVDI_FB_MAX_BYTES - sz;
}

static addrbank pistorm_fvdi_bank = {
    fvdi_lget, fvdi_wget, fvdi_bget,
    fvdi_lput, fvdi_wput, fvdi_bput,
    fvdi_xlate, fvdi_check, NULL, "fVDI-FB", "fVDI-FB",
    fvdi_lget, fvdi_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};


/* ================================================================== */
/* PSVIDEL banks (32-bit machines, cfg `psvidel`) - see doc/PSVIDEL.md      */
/*   0xA0000000  16MB  alias of the low 16MB: SuperVidel software draws  */
/*                     into Mxalloc(ST)|0xA0000000 and shows it via the  */
/*                     24-bit base registers - the same bytes            */
/*   0xA1000000 112MB  video RAM (ct60_vmalloc / VsetScreen), host RAM   */
/*                     with a page dirty map for the renderer            */
/*   0x80010000  64KB  SuperBlitter + firmware version                   */
/* ================================================================== */
static uint8_t *psv_vram_ptr;

static uae_u32 psvlo_lget(uaecptr a) { a &= 0x00FFFFFFu; return get_mem_bank(a).lget(a); }
static uae_u32 psvlo_wget(uaecptr a) { a &= 0x00FFFFFFu; return get_mem_bank(a).wget(a); }
static uae_u32 psvlo_bget(uaecptr a) { a &= 0x00FFFFFFu; return get_mem_bank(a).bget(a); }
static void psvlo_lput(uaecptr a, uae_u32 v) { a &= 0x00FFFFFFu; get_mem_bank(a).lput(a, v); }
static void psvlo_wput(uaecptr a, uae_u32 v) { a &= 0x00FFFFFFu; get_mem_bank(a).wput(a, v); }
static void psvlo_bput(uaecptr a, uae_u32 v) { a &= 0x00FFFFFFu; get_mem_bank(a).bput(a, v); }
static uae_u8 *psvlo_xlate(uaecptr a)
{
    a &= 0x00FFFFFFu;
    return get_mem_bank(a).xlateaddr(a);
}
static int psvlo_check(uaecptr a, uae_u32 sz)
{
    a &= 0x00FFFFFFu;
    return get_mem_bank(a).check(a, sz);
}

static addrbank pistorm_psvlo_bank = {
    psvlo_lget, psvlo_wget, psvlo_bget,
    psvlo_lput, psvlo_wput, psvlo_bput,
    psvlo_xlate, psvlo_check, NULL, "PSVIDEL ST alias", "PSVIDEL ST alias",
    psvlo_lget, psvlo_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};

static inline uint32_t psvv_off(uaecptr a) { return (uint32_t)(a - PSV_VRAM_BASE); }

static uae_u32 psvv_lget(uaecptr a)
{
    uint32_t o = psvv_off(a);
    if (o > PSV_VRAM_SIZE - 4) return 0;
    const uint8_t *p = psv_vram_ptr + o;
    return ((uae_u32)p[0] << 24) | ((uae_u32)p[1] << 16) |
           ((uae_u32)p[2] << 8) | p[3];
}
static uae_u32 psvv_wget(uaecptr a)
{
    uint32_t o = psvv_off(a);
    if (o > PSV_VRAM_SIZE - 2) return 0;
    return ((uae_u32)psv_vram_ptr[o] << 8) | psv_vram_ptr[o + 1];
}
static uae_u32 psvv_bget(uaecptr a)
{
    uint32_t o = psvv_off(a);
    if (o >= PSV_VRAM_SIZE) return 0;
    return psv_vram_ptr[o];
}
static void psvv_lput(uaecptr a, uae_u32 v)
{
    uint32_t o = psvv_off(a);
    if (o > PSV_VRAM_SIZE - 4) return;
    uint8_t *p = psv_vram_ptr + o;
    p[0] = (uae_u8)(v >> 24); p[1] = (uae_u8)(v >> 16);
    p[2] = (uae_u8)(v >> 8);  p[3] = (uae_u8)v;
    psvidel_vram_dirty(o, 4);
}
static void psvv_wput(uaecptr a, uae_u32 v)
{
    uint32_t o = psvv_off(a);
    if (o > PSV_VRAM_SIZE - 2) return;
    psv_vram_ptr[o] = (uae_u8)(v >> 8);
    psv_vram_ptr[o + 1] = (uae_u8)v;
    psvidel_vram_dirty(o, 2);
}
static void psvv_bput(uaecptr a, uae_u32 v)
{
    uint32_t o = psvv_off(a);
    if (o >= PSV_VRAM_SIZE) return;
    psv_vram_ptr[o] = (uae_u8)v;
    psvidel_vram_dirty(o, 1);
}
static uae_u8 *psvv_xlate(uaecptr a) { return psv_vram_ptr + psvv_off(a); }
/* A direct pointer handed out (Fread into video RAM, NatFeat buffers)
 * bypasses the put handlers, so the range is marked dirty up front. */
static int psvv_check(uaecptr a, uae_u32 sz)
{
    uint32_t o = psvv_off(a);
    if (!psv_vram_ptr || a < PSV_VRAM_BASE || sz > PSV_VRAM_SIZE ||
        o > PSV_VRAM_SIZE - sz)
        return 0;
    psvidel_vram_dirty(o, sz);
    return 1;
}

static addrbank pistorm_psvram_bank = {
    psvv_lget, psvv_wget, psvv_bget,
    psvv_lput, psvv_wput, psvv_bput,
    psvv_xlate, psvv_check, NULL, "PSVIDEL VRAM", "PSVIDEL VRAM",
    psvv_lget, psvv_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};

static uae_u8 psv_reg_scratch[0x10000];
static uae_u32 psvr_lget(uaecptr a) { return psvidel_svreg_read(a, 4); }
static uae_u32 psvr_wget(uaecptr a) { return psvidel_svreg_read(a, 2); }
static uae_u32 psvr_bget(uaecptr a) { return psvidel_svreg_read(a, 1); }
static void psvr_lput(uaecptr a, uae_u32 v) { psvidel_svreg_write(a, v, 4); }
static void psvr_wput(uaecptr a, uae_u32 v) { psvidel_svreg_write(a, v & 0xFFFFu, 2); }
static void psvr_bput(uaecptr a, uae_u32 v) { psvidel_svreg_write(a, v & 0xFFu, 1); }
static uae_u8 *psvr_xlate(uaecptr a) { return psv_reg_scratch + (a & 0xFFFFu); }
static int psvr_check(uaecptr a, uae_u32 sz) { (void)a; (void)sz; return 0; }

static addrbank pistorm_psvreg_bank = {
    psvr_lget, psvr_wget, psvr_bget,
    psvr_lput, psvr_wput, psvr_bput,
    psvr_xlate, psvr_check, NULL, "PSVIDEL SV regs", "PSVIDEL SV regs",
    psvr_lget, psvr_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};

/* ================================================================== */
/* The CT60 card (`machine ct60` with a CT60 TOS) - falcon/ct60_card.c  */
/*   0xFFE00000   1MB  the flash again: parameters read and programmed  */
/*                     here (0x00E00000 is the ROM bank, same bytes)     */
/*   0xF0000000 192MB  card registers                                   */
/*   the rest of the space above the TT-RAM: a bus error, as on the     */
/*   card - the TOS looks for a SuperVidel and a CTPCI that way         */
/* ================================================================== */
extern "C" int emulator_ct60_tos(void);
extern "C" int emulator_ct60_temp(void);
extern "C" volatile uint32_t g_buserr_addr;    /* ps_protocol.c */

static uae_u32 c6f_lget(uaecptr a) { return ct60_flash_read(a & 0xFFFFFu, 4); }
static uae_u32 c6f_wget(uaecptr a) { return ct60_flash_read(a & 0xFFFFFu, 2); }
static uae_u32 c6f_bget(uaecptr a) { return ct60_flash_read(a & 0xFFFFFu, 1); }
static void c6f_lput(uaecptr a, uae_u32 v) { ct60_flash_write(a & 0xFFFFFu, v, 4); }
static void c6f_wput(uaecptr a, uae_u32 v) { ct60_flash_write(a & 0xFFFFFu, v & 0xFFFFu, 2); }
static void c6f_bput(uaecptr a, uae_u32 v) { ct60_flash_write(a & 0xFFFFFu, v & 0xFFu, 1); }
static uae_u8 *c6f_xlate(uaecptr a) { return natmem_offset + (a & 0x00FFFFFFu); }
static int c6_check(uaecptr a, uae_u32 sz) { (void)a; (void)sz; return 0; }
static addrbank pistorm_ct60flash_bank = {
    c6f_lget, c6f_wget, c6f_bget, c6f_lput, c6f_wput, c6f_bput,
    c6f_xlate, c6_check, NULL, "CT60 flash", "CT60 flash",
    c6f_lget, c6f_wget, ABFLAG_IO | ABFLAG_INDIRECT, S_READ, S_WRITE};

static uae_u8 c6_scratch[0x10000 + 16];
static uae_u8 *c6_xlate(uaecptr a) { return c6_scratch + (a & 0xFFFFu); }
static uae_u32 c6r_lget(uaecptr a) { return ct60_reg_read(a, 4); }
static uae_u32 c6r_wget(uaecptr a) { return ct60_reg_read(a, 2); }
static uae_u32 c6r_bget(uaecptr a) { return ct60_reg_read(a, 1); }
static void c6r_lput(uaecptr a, uae_u32 v) { ct60_reg_write(a, v, 4); }
static void c6r_wput(uaecptr a, uae_u32 v) { ct60_reg_write(a, v & 0xFFFFu, 2); }
static void c6r_bput(uaecptr a, uae_u32 v) { ct60_reg_write(a, v & 0xFFu, 1); }
static addrbank pistorm_ct60reg_bank = {
    c6r_lget, c6r_wget, c6r_bget, c6r_lput, c6r_wput, c6r_bput,
    c6_xlate, c6_check, NULL, "CT60 regs", "CT60 regs",
    c6r_lget, c6r_wget, ABFLAG_IO | ABFLAG_INDIRECT, S_READ, S_WRITE};

static void c6v_berr(uaecptr a, uae_u32 v, bool rd, int sz)
{
    static int said;
    if (said < 24) {
        said++;
        fprintf(stderr, "[CT60] nothing at $%08X (%s %c) pc=$%08X - bus error\n", (unsigned)a,
                rd ? "read" : "write", sz == sz_long ? 'l' : sz == sz_word ? 'w' : 'b',
                (unsigned)m68k_getpc());
    }
    fc_data();
    g_buserr = 1;
    g_buserr_addr = a;
    pistorm_buserr(a, v, rd, sz);
}
static uae_u32 c6v_lget(uaecptr a) { c6v_berr(a, 0, true, sz_long); return 0xFFFFFFFFu; }
static uae_u32 c6v_wget(uaecptr a) { c6v_berr(a, 0, true, sz_word); return 0xFFFFu; }
static uae_u32 c6v_bget(uaecptr a) { c6v_berr(a, 0, true, sz_byte); return 0xFFu; }
static void c6v_lput(uaecptr a, uae_u32 v) { c6v_berr(a, v, false, sz_long); }
static void c6v_wput(uaecptr a, uae_u32 v) { c6v_berr(a, v, false, sz_word); }
static void c6v_bput(uaecptr a, uae_u32 v) { c6v_berr(a, v, false, sz_byte); }
static addrbank pistorm_ct60void_bank = {
    c6v_lget, c6v_wget, c6v_bget, c6v_lput, c6v_wput, c6v_bput,
    c6_xlate, c6_check, NULL, "CT60 void", "CT60 void",
    c6v_lget, c6v_wget, ABFLAG_IO | ABFLAG_INDIRECT, S_READ, S_WRITE};

/* the SuperBlitter's way into the low 16MB: the real banks, SMC and all */
static uint32_t psv_mem_rd8(uint32_t a) { return get_mem_bank(a).bget(a); }
static void psv_mem_wr8(uint32_t a, uint32_t v) { get_mem_bank(a).bput(a, v); }

#if (1)
/* ================================================================== */
/* FB-GUARD bank — Amiga-faithful scratch just below the framebuffer.   */
/* On Amiga the RTG framebuffer is plain mapped RAM and never faults.    */
/* The Atari map leaves a hole below the card, so an off-screen cursor or       */
/* window save/restore that under-runs the framebuffer base used to bus-error   */
/* (e.g. 0xBFFFFE, one word below the NOVA 0xC00000 aperture). Back the 1MB      */
/* immediately below the ACTIVE aperture with pure host RAM so those accesses    */
/* are absorbed harmlessly instead of NAKing. The guard sits well above the      */
/* 0x400000 ST-RAM top (0xB00000 for NOVA, 0x900000 for XVDI), so EmuTOS memory  */
/* EmuTOS memory sizing (which stops at the first BERR at 0x400000) is   */
/* unaffected. Pure direct R/W: never reaches the bus, so g_buserr never */
/* fires here and the JIT bus-error recovery path is never entered.      */
/* ================================================================== */
/* GUARD_BASE is derived at run time from the active aperture. This models the
 * scratch/save-under area some Atari SVGA drivers use immediately below the
 * framebuffer aperture. It is intentionally host scratch RAM, not visible VRAM.
 * Observed XVDI access: 0x009DFFFC, four bytes below a 128K guard. */
#define GUARD_SIZE (0x00040000u)
#define GUARD_BASE (et4k_addr_ptr->vram_base - GUARD_SIZE)

static inline uae_u8 gd_read_byte(uaecptr a)
{
    if (a >= et4k_addr_ptr->vram_base && a < et4k_addr_ptr->vram_base + VRAM_SIZE)
        return et4000_engine_vram_read8(a);
    return natmem_offset[a];
}

static inline void gd_write_byte(uaecptr a, uae_u8 v)
{
    if (a >= et4k_addr_ptr->vram_base && a < et4k_addr_ptr->vram_base + VRAM_SIZE) {
        et4000_engine_vram_write8(a, v);
        return;
    }
    natmem_offset[a] = v;
}

static uae_u32 gd_lget(uaecptr a)
{
    return ((uae_u32)gd_read_byte(a) << 24) |
           ((uae_u32)gd_read_byte(a + 1) << 16) |
           ((uae_u32)gd_read_byte(a + 2) << 8) |
           gd_read_byte(a + 3);
}

static uae_u32 gd_wget(uaecptr a)
{
    return ((uae_u32)gd_read_byte(a) << 8) | gd_read_byte(a + 1);
}

static uae_u32 gd_bget(uaecptr a) { return gd_read_byte(a); }

static void gd_lput(uaecptr a, uae_u32 v)
{
    gd_write_byte(a, (uae_u8)(v >> 24));
    gd_write_byte(a + 1, (uae_u8)(v >> 16));
    gd_write_byte(a + 2, (uae_u8)(v >> 8));
    gd_write_byte(a + 3, (uae_u8)v);
}

static void gd_wput(uaecptr a, uae_u32 v)
{
    gd_write_byte(a, (uae_u8)(v >> 8));
    gd_write_byte(a + 1, (uae_u8)v);
}

static void gd_bput(uaecptr a, uae_u32 v) { gd_write_byte(a, (uae_u8)v); }

static uae_u8 *gd_xlate(uaecptr a) { return natmem_offset + a; }
static int gd_check(uaecptr a, uae_u32 sz) { return 0; }

static addrbank pistorm_guard_bank = {
    gd_lget, gd_wget, gd_bget,
    gd_lput, gd_wput, gd_bput,
    gd_xlate, gd_check, NULL, "FB-GUARD", "FB-GUARD",
    gd_lget, gd_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE
};
#endif

/* VGA-VRAM bank — framebuffer style storage.
 *
 * ET4000 register I/O still goes through PCem, but CPU reads/writes to the
 * NOVA/XVDI VRAM aperture are just framebuffer bytes. Calling PCem's
 * svga_*_linear helpers for every byte/word/long adds a lot of hot-path work
 * and is unnecessary for the packed/linear SVGA modes GEM uses here.
 */
#define ET4K_VRAM_MASK 0x000FFFFFu

static inline uae_u8 *vga_vram_ptr(uaecptr a)
{
    return et4000_engine_vram_ptr() + (a & ET4K_VRAM_MASK);
}

static int vga_vram_mode(void)
{
    return 2;
}

static inline int vga_direct_ok(void)
{
    int mode = vga_vram_mode();
    if (mode == 2)
        return 0;
    if (!et4000_engine_vram_ptr())
        return 0;
    if (mode == 1)
        return 1;
    return et4000_engine_direct_vram_ok();
}

/*
static uae_u32 vga_lget(uaecptr a){ uae_u32 v=m68k_read_memory_32(a); return v; }
static uae_u32 vga_wget(uaecptr a){ uae_u32 v=m68k_read_memory_16(a); return v; }
static uae_u32 vga_bget(uaecptr a){ uae_u32 v=m68k_read_memory_8(a); return v; }
static void vga_lput(uaecptr a, uae_u32 v){ m68k_write_memory_32(a, v); }
static void vga_wput(uaecptr a, uae_u32 v){ m68k_write_memory_16(a, (uae_u16)v); }
static void vga_bput(uaecptr a, uae_u32 v){ m68k_write_memory_8(a, (uae_u8)v); }
*/
/*
static uae_u32 vga_lget(uaecptr a){ uae_u32 v=et4000_vram_read32(g_et4000, a); return v; }
static uae_u32 vga_wget(uaecptr a){ uae_u32 v=et4000_vram_read16(g_et4000, a); return v; }
static uae_u32 vga_bget(uaecptr a){ uae_u32 v=et4000_vram_read8(g_et4000, a); return v; }
static void vga_lput(uaecptr a, uae_u32 v){ et4000_vram_write32(g_et4000, a, v); }
static void vga_wput(uaecptr a, uae_u32 v){ et4000_vram_write16(g_et4000, a, (uae_u16)v); }
static void vga_bput(uaecptr a, uae_u32 v){ et4000_vram_write8(g_et4000, a, (uae_u8)v); }
*/

static uae_u32 vga_lget(uaecptr a)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    uae_u32 v;
    if (!vga_direct_ok())
    {
        v = et4000_engine_vram_read32(a);
        if (t0)
            vga_bank_profile_add(VGA_BANK_PROF_VRAM_RD_ENGINE, vga_bank_profile_now_ns() - t0, 4);
        return v;
    }

    uae_u8 *p = vga_vram_ptr(a);
    v = ((uae_u32)p[0] << 24) | ((uae_u32)p[1] << 16) |
        ((uae_u32)p[2] << 8) | p[3];
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_VRAM_RD_DIRECT, vga_bank_profile_now_ns() - t0, 4);
    return v;
}

static uae_u32 vga_wget(uaecptr a)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    uae_u32 v;
    if (!vga_direct_ok())
    {
        v = et4000_engine_vram_read16(a);
        if (t0)
            vga_bank_profile_add(VGA_BANK_PROF_VRAM_RD_ENGINE, vga_bank_profile_now_ns() - t0, 2);
        return v;
    }

    uae_u8 *p = vga_vram_ptr(a);
    v = ((uae_u32)p[0] << 8) | p[1];
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_VRAM_RD_DIRECT, vga_bank_profile_now_ns() - t0, 2);
    return v;
}

static uae_u32 vga_bget(uaecptr a)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    uae_u32 v;
    if (!vga_direct_ok())
    {
        v = et4000_engine_vram_read8(a);
        if (t0)
            vga_bank_profile_add(VGA_BANK_PROF_VRAM_RD_ENGINE, vga_bank_profile_now_ns() - t0, 1);
        return v;
    }

    v = *vga_vram_ptr(a);
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_VRAM_RD_DIRECT, vga_bank_profile_now_ns() - t0, 1);
    return v;
}

static void vga_lput(uaecptr a, uae_u32 v)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    if (!vga_direct_ok())
    {
        et4000_engine_vram_write32(a, v);
        if (t0)
            vga_bank_profile_add(VGA_BANK_PROF_VRAM_WR_ENGINE, vga_bank_profile_now_ns() - t0, 4);
        return;
    }

    uae_u8 *p = vga_vram_ptr(a);
    p[0] = (uae_u8)(v >> 24);
    p[1] = (uae_u8)(v >> 16);
    p[2] = (uae_u8)(v >> 8);
    p[3] = (uae_u8)v;
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_VRAM_WR_DIRECT, vga_bank_profile_now_ns() - t0, 4);
}

static void vga_wput(uaecptr a, uae_u32 v)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    if (!vga_direct_ok())
    {
        et4000_engine_vram_write16(a, (uae_u16)v);
        if (t0)
            vga_bank_profile_add(VGA_BANK_PROF_VRAM_WR_ENGINE, vga_bank_profile_now_ns() - t0, 2);
        return;
    }

    uae_u8 *p = vga_vram_ptr(a);
    p[0] = (uae_u8)(v >> 8);
    p[1] = (uae_u8)v;
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_VRAM_WR_DIRECT, vga_bank_profile_now_ns() - t0, 2);
}

static void vga_bput(uaecptr a, uae_u32 v)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    if (!vga_direct_ok())
    {
        et4000_engine_vram_write8(a, (uae_u8)v);
        if (t0)
            vga_bank_profile_add(VGA_BANK_PROF_VRAM_WR_ENGINE, vga_bank_profile_now_ns() - t0, 1);
        return;
    }

    *vga_vram_ptr(a) = (uae_u8)v;
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_VRAM_WR_DIRECT, vga_bank_profile_now_ns() - t0, 1);
}

// Keep ET4000 VRAM marked as a special bank, but still return a valid pointer:
// ARM64 get_n_addr_old() calls xlateaddr even for special memory. Returning
// NULL makes generated code dereference NULL +/- displacement.
static uae_u8 *vga_xlate(uaecptr a)
{
    return vga_vram_ptr(a);
}
// static uae_u8 *vga_xlate(uaecptr a){ return natmem_offset + a; }
static int vga_check(uaecptr a, uae_u32 sz)
{
    // return (a >= et4k_addr_ptr->vram_base && a < ((et4k_addr_ptr->vram_base + VRAM_SIZE) - sz));
    return 0;
}

static addrbank pistorm_vga_vram = {
    vga_lget, vga_wget, vga_bget,
    vga_lput, vga_wput, vga_bput,
    vga_xlate, vga_check, NULL, "VGA-VRAM", "VGA-VRAM",
    vga_lget, vga_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};

void et4000_engine_io_write(uint16_t port, uint8_t val);
uint8_t et4000_engine_io_read(uint16_t port);

static int vga_io_strict_width(void)
{
    return 0;
}

static uae_u32 vga_io_lget(uaecptr a)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    uae_u32 v;

    if (vga_io_strict_width())
        v = ((uae_u32)et4000_io_read8(g_et4000, a) << 24) |
            ((uae_u32)et4000_io_read8(g_et4000, a + 1) << 16) |
            ((uae_u32)et4000_io_read8(g_et4000, a + 2) << 8) |
            et4000_io_read8(g_et4000, a + 3);
    else
        v = 0;

    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_IO_RD, vga_bank_profile_now_ns() - t0, vga_io_strict_width() ? 4 : 0);
    return v;
}
static uae_u32 vga_io_wget(uaecptr a)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    uae_u32 v;

    if (vga_io_strict_width())
        v = ((uae_u32)et4000_io_read8(g_et4000, a) << 8) |
            et4000_io_read8(g_et4000, a + 1);
    else
        v = et4000_io_read8(g_et4000, a);

    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_IO_RD, vga_bank_profile_now_ns() - t0, vga_io_strict_width() ? 2 : 1);
    return v;
}
static uae_u32 vga_io_bget(uaecptr a)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    uae_u32 v = et4000_io_read8(g_et4000, a);
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_IO_RD, vga_bank_profile_now_ns() - t0, 1);
    return v;
}
static void vga_io_lput(uaecptr a, uae_u32 v)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    if (vga_io_strict_width())
        et4000_io_write32(g_et4000, a, v);
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_IO_WR, vga_bank_profile_now_ns() - t0, vga_io_strict_width() ? 4 : 0);
}
static void vga_io_wput(uaecptr a, uae_u32 v)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    if (vga_io_strict_width())
        et4000_io_write16(g_et4000, a, (uae_u16)v);
    else
        et4000_io_write8(g_et4000, a, (uae_u8)v);
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_IO_WR, vga_bank_profile_now_ns() - t0, vga_io_strict_width() ? 2 : 1);
}
static void vga_io_bput(uaecptr a, uae_u32 v)
{
    uint64_t t0 = vga_bank_profile_enabled() ? vga_bank_profile_now_ns() : 0;
    et4000_io_write8(g_et4000, a, (uae_u8)v);
    if (t0)
        vga_bank_profile_add(VGA_BANK_PROF_IO_WR, vga_bank_profile_now_ns() - t0, 1);
}

/*
static uae_u32 vga_io_lget(uaecptr a){ uae_u32 v=et4000_engine_io_read (a); return v; }
static uae_u32 vga_io_wget(uaecptr a){ uae_u32 v=et4000_engine_io_read (a); return v; }
static uae_u32 vga_io_bget(uaecptr a){ uae_u32 v=et4000_engine_io_read (a); return v; }
static void vga_io_lput(uaecptr a, uae_u32 v){ et4000_engine_io_write (a, v);}
static void vga_io_wput(uaecptr a, uae_u32 v){ et4000_engine_io_write (a, v);}
static void vga_io_bput(uaecptr a, uae_u32 v){ et4000_engine_io_write (a, v); }
*/
// static uae_u8 *vga_io_xlate(uaecptr a){ return natmem_offset + a; }
static uae_u8 *vga_io_xlate(uaecptr a) { return NULL; }
static int vga_io_check(uaecptr a, uae_u32 sz)
{
    return 0; //(a >= (et4k_addr_ptr->io_base + 0x300) && a < ((et4k_addr_ptr->io_base + 0x00000400) - sz));
}

static addrbank pistorm_vga_io = {
    vga_io_lget, vga_io_wget, vga_io_bget,
    vga_io_lput, vga_io_wput, vga_io_bput,
    vga_io_xlate, vga_io_check, NULL, "VGA-IO", "VGA-IO",
    vga_io_lget, vga_io_wget,
    ABFLAG_IO | ABFLAG_INDIRECT,
    S_READ, S_WRITE};

/* ------------------------------------------------------------------ */
/* map one 64KB-aligned region into the bank table (mirrors map_banks) */
/* ------------------------------------------------------------------ */

/* JIT memory-guard table: one byte per 64 KB page, kept in step with
 * mem_banks[] by jit_grd_set() - the only two writers of mem_banks[] are
 * the fill loop in the natmem setup and map_region(). bit0 = the bank's
 * jit_read_flag is non-zero (reads take the handler), bit1 = its
 * jit_write_flag is (writes do). The JIT keeps its base in x26 and tests
 * one bit, instead of loading regs.mem_banks, the bank pointer and the
 * flag. Starts all-handler (0x03) until the map is built. */
extern "C" { uae_u8 jit_grd_tab[65536]; }
__attribute__((constructor)) static void jit_grd_tab_init(void)
{
    memset(jit_grd_tab, 0x03, sizeof jit_grd_tab);
}
/* The JIT tests [jit_fast_base, +jit_fast_len) with sub+cmp before it
 * touches the table: the contiguous run of all-inline pages starting at
 * TT_RAM_BASE, set at the end of jit_mem_init(). Any later map change
 * that puts a handler page in the run drops the run to zero length
 * (the table alone is then used, still correct). */
extern "C" { uae_u32 jit_fast_base = 0, jit_fast_len = 0; }
static inline void jit_grd_set(unsigned page, const addrbank *b)
{
    if (mmujit_grd_set(page, b))      /* translation on: kept for later */
        return;
    uae_u8 v = (uae_u8)((b->jit_read_flag ? 1 : 0) | (b->jit_write_flag ? 2 : 0));
    jit_grd_tab[page] = v;
    if (v && jit_fast_len &&
        (uae_u32)(page << 16) - jit_fast_base < jit_fast_len)
        jit_fast_len = 0;
}
static void jit_fast_run_compute(void)
{
    unsigned p = TT_RAM_BASE >> 16, n = 0;
    while (p + n < 65536 && jit_grd_tab[p + n] == 0)
        n++;
    jit_fast_base = TT_RAM_BASE;
    jit_fast_len = n << 16;
    printf("[JIT] inline run: 0x%08x + 0x%08x (%u KB)\n",
           jit_fast_base, jit_fast_len, jit_fast_len >> 10);
}

static void map_region(uaecptr start, uint32_t len, addrbank *b)
{
    /* 24-BIT MIRRORS. A 68000 has 24 address pins: bits 24-31 of any
     * address do not exist on its bus, so $09000044 and $000044 are THE
     * SAME LOCATION. Macintosh software leans on this constantly - the
     * 24-bit Macs kept flags in the top byte of pointers ("24-bit
     * clean" became a phrase precisely because of it) - and Spectre's
     * Mac world jumped through such a pointer straight into an unmapped
     * bank, because this table only mapped each region at its literal
     * address. WinUAE replicates every mapping across all 256 16MB
     * images of the 32-bit space when address_space_24 is set (its
     * map_banks2 hioffs loop); this restores that. Each mirror gets its
     * own baseaddr so the accessors' baseaddr[page]+addr arithmetic
     * lands on the right host memory without masking anything on the
     * hot path. 32-bit configs (TT-RAM/addr32) are untouched: one
     * mirror, exactly as before. */
    /* pistorm_addr24, NOT currprefs.address_space_24: the bank table is
     * built by jit_mem_init() long before jit_cpu_init() fills currprefs,
     * so the currprefs field is still zero here and the mirrors would
     * silently not be mapped. emulator.c computes the flag from the same
     * inputs before mapping starts.
     *
     * ONLY regions that live inside the 16MB space are mirrored. The
     * table also carries 32-bit-only constructs - the FVDI framebuffer,
     * the guard bank, the 0xFFFFxxxx/0xFFFxxxxx hardware aliases, the
     * GUEST_RESERVE dummy overlay - and replicating those wraps hi+start
     * past 2^32 and TRAMPLES THE LOW PAGES: the first attempt mapped a
     * high bank over page 0, the reset vector then read zeros, and the
     * machine halted at PC=0 with pc_p pointing 3.5GB into natmem. A
     * region at or above 16MB maps once, at its literal address, exactly
     * as before. */
    unsigned mirrors = (pistorm_addr24 &&
                        (uint64_t)start + len <= 0x01000000ull) ? 256 : 1;
    for (unsigned m = 0; m < mirrors; m++)
    {
        uint64_t hi  = (uint64_t)m << 24;
        uint64_t end = hi + (uint64_t)start + len;
        for (uint64_t a = hi + start; a < end; a += 0x10000)
        {
            unsigned page = bankindex((uint32_t)a);
            mem_banks[page] = b;
            jit_grd_set(page, b);
            if (b->baseaddr)
                baseaddr[page] = b->baseaddr - (start + hi); // host = baseaddr[page] + addr
            else
                baseaddr[page] = (uae_u8 *)(((uae_u8 *)b) + 1);
        }
    }
}

/* ST-RAM bank routing for stram_size: the region above a single
 * populated bank is sent to the REAL bus, so TOS's cold-boot memory
 * probe reads the actual machine's open bus there - an absent bank has
 * its own RAS line and no chips, so it answers exactly as real
 * hardware, and the probe concludes "no RAM" just as it would on a
 * stock 512K/2M board. Dual-bank layouts need no routing: the memfd
 * page aliasing already models their wrap. Re-applied on every guest
 * memcfg write (the slot boundaries move with the configured sizes). */
static void stram_alias_apply_banks(void)
{
    if (!g_stram_alias)
        return;
    map_region(0, ST_RAM_SIZE, &pistorm_stram_bank);

    uint32_t decoded = g_stram_act[1]
        ? g_stram_cfgb[0] + g_stram_cfgb[1]    /* both banks present   */
        : g_stram_cfgb[0];                     /* bank 1 absent        */

    if (emulator_config_stram_direct_enabled() && !g_stram_fold_hook) {
        /* (fold_hook: the plain-ST bit-fold lives in the sr_* accessors,
         * so NOTHING may touch natmem raw while it is active - no direct
         * window until TOS programs banks matching the chips)
         *
         * THE DIRECT (UNHOOKED) WINDOW MUST END A TOP-RESERVE SHORT OF
         * THE CONFIGURED RAM, NOT OF THE FLAT 4MB.
         *
         * The direct bank is raw natmem - no write-through hook, so
         * nothing in it ever reaches the REAL bus. That is fine for
         * program RAM, but the frame buffer must reach real DRAM or
         * the real Shifter scans stale memory. On the flat model the
         * screen always sits in the top 512K (0x380000+), which the
         * old fixed STRAM_DIRECT_END left hooked. On a 1MB machine
         * TOS puts the screen at 0xF8000 - INSIDE the fixed direct
         * window - so desktop writes were swallowed by the cache and
         * the monitor showed whatever fragments had landed in real
         * DRAM (field symptom: multiple part-drawn Fuji logos).
         *
         * So: keep the 512K below the top of the CONFIGURED memory
         * hooked, wherever that top is. Recomputed on every guest
         * memcfg write, like the rest of the routing. On a 512K
         * machine this leaves no direct window at all - everything
         * hooked, slower but correct. */
        uint32_t direct_end = STRAM_DIRECT_END;
        if (decoded < ST_RAM_SIZE)
            direct_end = (decoded > STRAM_DIRECT_START + STRAM_DIRECT_TOP_RESERVE)
                       ? decoded - STRAM_DIRECT_TOP_RESERVE
                       : STRAM_DIRECT_START;
        if (direct_end > STRAM_DIRECT_START)
            map_region(STRAM_DIRECT_START, direct_end - STRAM_DIRECT_START,
                       &pistorm_lowram_bank);
    }

    /* Above the configured banks the GLUE asserts no RAS at all: real
     * hardware BUS-ERRORS there, it does not wrap. (Field crash: SysInfo
     * sizes RAM by probing past phystop under a BERR handler; a Pi-side
     * wrap sent its probe write into the vector table instead.) Route
     * the whole range to the REAL bus - the real GLUE runs the same
     * memcfg the guest programmed, so it answers authentically: BERR
     * beyond the banks, open bus in an absent bank's slot, regardless
     * of what chips the board actually carries. */
    if (decoded < ST_RAM_SIZE)
        map_region(decoded, ST_RAM_SIZE - decoded, &pistorm_dummy_bank);
}

/* ------------------------------------------------------------------ */
/* No-spill guarded-read slow path (PISTORM_JIT_GUARD=2).              */
/*                                                                     */
/* The JIT's fast path handles direct RAM/ROM/TT inline. Only true I/O */
/* reaches here. These dispatch helpers do the ordinary bank getter    */
/* call; the naked trampolines below wrap them so that x1-x18 and x30   */
/* are preserved across the call. That lets the JIT emit the slow-path  */
/* call WITHOUT flushing guest registers to memory (no prepare_for_call */
/* / flush_all), which is the whole point of the no-spill variant.     */
/* x0 is arg(adr)->result; x19-x28 (incl the JIT's R_MEMSTART=x27 and   */
/* R_REGSTRUCT=x28) are callee-saved and preserved by the C helper.    */
/* ------------------------------------------------------------------ */
/* shifter_mirror.c: is [a, a+len) all in the stram_direct window (writes
 * neither logged nor on the bus)? Asked on the CPU thread at each VBL. */
extern "C" int pistorm_stram_unhooked(uint32_t a, uint32_t len)
{
    if (!len)
        return 0;
    for (uint32_t p = a & ~0xFFFFu; p < a + len; p += 0x10000u)
        if (mem_banks[bankindex(p)] != &pistorm_lowram_bank)
            return 0;
    return 1;
}

extern "C" uae_u32 pistorm_grd_dispatch_l(uae_u32 adr) { if (mmujit_on) { mmujit_src = 1; return mmujit_lget(adr); } return mem_banks[bankindex(adr)]->lget(adr); }
extern "C" uae_u32 pistorm_grd_dispatch_w(uae_u32 adr) { if (mmujit_on) { mmujit_src = 1; return mmujit_wget(adr); } return mem_banks[bankindex(adr)]->wget(adr); }
extern "C" uae_u32 pistorm_grd_dispatch_b(uae_u32 adr) { if (mmujit_on) { mmujit_src = 1; return mmujit_bget(adr); } return mem_banks[bankindex(adr)]->bget(adr); }

/* PISTORM_JIT_GUARD=3 (Emu68 mode): the same idea for writes and for
 * get_n_addr. Write trampolines preserve x0-x18 and x30 (x0 = adr and
 * x1 = value are still allocated guest registers in the JIT's view, so
 * they must come back intact too). The xlate trampoline is x0-in/x0-out
 * like the read ones. x19-x28 are callee-saved by the C helpers. */
extern "C" void pistorm_grd_wdispatch_l(uae_u32 adr, uae_u32 v) { if (mmujit_on) { mmujit_src = 1; mmujit_lput(adr, v); return; } mem_banks[bankindex(adr)]->lput(adr, v); }
extern "C" void pistorm_grd_wdispatch_w(uae_u32 adr, uae_u32 v) { if (mmujit_on) { mmujit_src = 1; mmujit_wput(adr, v); return; } mem_banks[bankindex(adr)]->wput(adr, v); }
extern "C" void pistorm_grd_wdispatch_b(uae_u32 adr, uae_u32 v) { if (mmujit_on) { mmujit_src = 1; mmujit_bput(adr, v); return; } mem_banks[bankindex(adr)]->bput(adr, v); }
extern "C" uae_u8 *pistorm_grd_dispatch_x(uae_u32 adr) { if (mmujit_on) { mmujit_src = 1; return mmujit_xlate(adr); } return mem_banks[bankindex(adr)]->xlateaddr(adr); }
/* MOVE16's slow copy (jnf_MOVE16): one 16-byte line, four longs through
 * the same dispatchers as any guarded access - handlers, bus errors and
 * cfg `mmu jit` translation included */
extern "C" void pistorm_move16_dispatch(uae_u32 src, uae_u32 dst)
{
    for (int i = 0; i < 16; i += 4)
        pistorm_grd_wdispatch_l(dst + i, pistorm_grd_dispatch_l(src + i));
}

#define PISTORM_GRD_WTRAMP(name, target)        \
    ".global " name "\n"                        \
    name ":\n"                                  \
    "  sub  sp, sp, #160\n"                     \
    "  stp  x0,  x1,  [sp, #0]\n"               \
    "  stp  x2,  x3,  [sp, #16]\n"              \
    "  stp  x4,  x5,  [sp, #32]\n"              \
    "  stp  x6,  x7,  [sp, #48]\n"              \
    "  stp  x8,  x9,  [sp, #64]\n"              \
    "  stp  x10, x11, [sp, #80]\n"              \
    "  stp  x12, x13, [sp, #96]\n"              \
    "  stp  x14, x15, [sp, #112]\n"             \
    "  stp  x16, x17, [sp, #128]\n"             \
    "  stp  x18, x30, [sp, #144]\n"             \
    "  bl   " target "\n"                       \
    "  ldp  x0,  x1,  [sp, #0]\n"               \
    "  ldp  x2,  x3,  [sp, #16]\n"              \
    "  ldp  x4,  x5,  [sp, #32]\n"              \
    "  ldp  x6,  x7,  [sp, #48]\n"              \
    "  ldp  x8,  x9,  [sp, #64]\n"              \
    "  ldp  x10, x11, [sp, #80]\n"              \
    "  ldp  x12, x13, [sp, #96]\n"              \
    "  ldp  x14, x15, [sp, #112]\n"             \
    "  ldp  x16, x17, [sp, #128]\n"             \
    "  ldp  x18, x30, [sp, #144]\n"             \
    "  add  sp, sp, #160\n"                     \
    "  ret\n"

/* PISTORM_JIT_GUARD=4: loads/xlate take the address in x4 and return the
 * result in x4; stores take the address in x3 and the value in x4 (never
 * x2: the JIT's call sequence loads the target address into x2). Every
 * other register, x0 and x1 included, is preserved - guest registers never have to leave
 * their host registers for a slow access. */
#define PISTORM_GRD_RTRAMP2(name, target)       \
    ".global " name "\n"                        \
    name ":\n"                                  \
    "  sub  sp, sp, #160\n"                     \
    "  stp  x0,  x1,  [sp, #0]\n"               \
    "  stp  x2,  x3,  [sp, #16]\n"              \
    "  stp  x5,  x6,  [sp, #32]\n"              \
    "  stp  x7,  x8,  [sp, #48]\n"              \
    "  stp  x9,  x10, [sp, #64]\n"              \
    "  stp  x11, x12, [sp, #80]\n"              \
    "  stp  x13, x14, [sp, #96]\n"              \
    "  stp  x15, x16, [sp, #112]\n"             \
    "  stp  x17, x18, [sp, #128]\n"             \
    "  str  x30,      [sp, #144]\n"             \
    "  mov  w0, w4\n"                           \
    "  bl   " target "\n"                       \
    "  mov  x4, x0\n"                           \
    "  ldp  x0,  x1,  [sp, #0]\n"               \
    "  ldp  x2,  x3,  [sp, #16]\n"              \
    "  ldp  x5,  x6,  [sp, #32]\n"              \
    "  ldp  x7,  x8,  [sp, #48]\n"              \
    "  ldp  x9,  x10, [sp, #64]\n"              \
    "  ldp  x11, x12, [sp, #80]\n"              \
    "  ldp  x13, x14, [sp, #96]\n"              \
    "  ldp  x15, x16, [sp, #112]\n"             \
    "  ldp  x17, x18, [sp, #128]\n"             \
    "  ldr  x30,      [sp, #144]\n"             \
    "  add  sp, sp, #160\n"                     \
    "  ret\n"
#define PISTORM_GRD_WTRAMP2(name, target)       \
    ".global " name "\n"                        \
    name ":\n"                                  \
    "  sub  sp, sp, #160\n"                     \
    "  stp  x0,  x1,  [sp, #0]\n"               \
    "  stp  x2,  x3,  [sp, #16]\n"              \
    "  stp  x4,  x5,  [sp, #32]\n"              \
    "  stp  x6,  x7,  [sp, #48]\n"              \
    "  stp  x8,  x9,  [sp, #64]\n"              \
    "  stp  x10, x11, [sp, #80]\n"              \
    "  stp  x12, x13, [sp, #96]\n"              \
    "  stp  x14, x15, [sp, #112]\n"             \
    "  stp  x16, x17, [sp, #128]\n"             \
    "  stp  x18, x30, [sp, #144]\n"             \
    "  mov  w0, w3\n"                           \
    "  mov  w1, w4\n"                           \
    "  bl   " target "\n"                       \
    "  ldp  x0,  x1,  [sp, #0]\n"               \
    "  ldp  x2,  x3,  [sp, #16]\n"              \
    "  ldp  x4,  x5,  [sp, #32]\n"              \
    "  ldp  x6,  x7,  [sp, #48]\n"              \
    "  ldp  x8,  x9,  [sp, #64]\n"              \
    "  ldp  x10, x11, [sp, #80]\n"              \
    "  ldp  x12, x13, [sp, #96]\n"              \
    "  ldp  x14, x15, [sp, #112]\n"             \
    "  ldp  x16, x17, [sp, #128]\n"             \
    "  ldp  x18, x30, [sp, #144]\n"             \
    "  add  sp, sp, #160\n"                     \
    "  ret\n"

__asm__(
".text\n"
".p2align 2\n"
PISTORM_GRD_WTRAMP("pistorm_grd_wslow_l", "pistorm_grd_wdispatch_l")
PISTORM_GRD_WTRAMP("pistorm_grd_wslow_w", "pistorm_grd_wdispatch_w")
PISTORM_GRD_WTRAMP("pistorm_grd_wslow_b", "pistorm_grd_wdispatch_b")
PISTORM_GRD_RTRAMP2("pistorm_grd_slow2_l", "pistorm_grd_dispatch_l")
PISTORM_GRD_RTRAMP2("pistorm_grd_slow2_w", "pistorm_grd_dispatch_w")
PISTORM_GRD_RTRAMP2("pistorm_grd_slow2_b", "pistorm_grd_dispatch_b")
PISTORM_GRD_RTRAMP2("pistorm_grd_slow2_x", "pistorm_grd_dispatch_x")
PISTORM_GRD_WTRAMP2("pistorm_grd_wslow2_l", "pistorm_grd_wdispatch_l")
PISTORM_GRD_WTRAMP2("pistorm_grd_wslow2_w", "pistorm_grd_wdispatch_w")
PISTORM_GRD_WTRAMP2("pistorm_grd_wslow2_b", "pistorm_grd_wdispatch_b")
PISTORM_GRD_WTRAMP2("pistorm_grd_move16_slow", "pistorm_move16_dispatch")
".global pistorm_grd_slow_x\n"
"pistorm_grd_slow_x:\n"
"  sub  sp, sp, #160\n"
"  stp  x1,  x2,  [sp, #0]\n"
"  stp  x3,  x4,  [sp, #16]\n"
"  stp  x5,  x6,  [sp, #32]\n"
"  stp  x7,  x8,  [sp, #48]\n"
"  stp  x9,  x10, [sp, #64]\n"
"  stp  x11, x12, [sp, #80]\n"
"  stp  x13, x14, [sp, #96]\n"
"  stp  x15, x16, [sp, #112]\n"
"  stp  x17, x18, [sp, #128]\n"
"  str  x30,      [sp, #144]\n"
"  bl   pistorm_grd_dispatch_x\n"
"  ldp  x1,  x2,  [sp, #0]\n"
"  ldp  x3,  x4,  [sp, #16]\n"
"  ldp  x5,  x6,  [sp, #32]\n"
"  ldp  x7,  x8,  [sp, #48]\n"
"  ldp  x9,  x10, [sp, #64]\n"
"  ldp  x11, x12, [sp, #80]\n"
"  ldp  x13, x14, [sp, #96]\n"
"  ldp  x15, x16, [sp, #112]\n"
"  ldp  x17, x18, [sp, #128]\n"
"  ldr  x30,      [sp, #144]\n"
"  add  sp, sp, #160\n"
"  ret\n"
);

__asm__(
".text\n"
".p2align 2\n"
".global pistorm_grd_slow_l\n"
".global pistorm_grd_slow_w\n"
".global pistorm_grd_slow_b\n"
"pistorm_grd_slow_l:\n"
"  sub  sp, sp, #160\n"
"  stp  x1,  x2,  [sp, #0]\n"
"  stp  x3,  x4,  [sp, #16]\n"
"  stp  x5,  x6,  [sp, #32]\n"
"  stp  x7,  x8,  [sp, #48]\n"
"  stp  x9,  x10, [sp, #64]\n"
"  stp  x11, x12, [sp, #80]\n"
"  stp  x13, x14, [sp, #96]\n"
"  stp  x15, x16, [sp, #112]\n"
"  stp  x17, x18, [sp, #128]\n"
"  str  x30,      [sp, #144]\n"
"  bl   pistorm_grd_dispatch_l\n"
"  ldp  x1,  x2,  [sp, #0]\n"
"  ldp  x3,  x4,  [sp, #16]\n"
"  ldp  x5,  x6,  [sp, #32]\n"
"  ldp  x7,  x8,  [sp, #48]\n"
"  ldp  x9,  x10, [sp, #64]\n"
"  ldp  x11, x12, [sp, #80]\n"
"  ldp  x13, x14, [sp, #96]\n"
"  ldp  x15, x16, [sp, #112]\n"
"  ldp  x17, x18, [sp, #128]\n"
"  ldr  x30,      [sp, #144]\n"
"  add  sp, sp, #160\n"
"  ret\n"
"pistorm_grd_slow_w:\n"
"  sub  sp, sp, #160\n"
"  stp  x1,  x2,  [sp, #0]\n"
"  stp  x3,  x4,  [sp, #16]\n"
"  stp  x5,  x6,  [sp, #32]\n"
"  stp  x7,  x8,  [sp, #48]\n"
"  stp  x9,  x10, [sp, #64]\n"
"  stp  x11, x12, [sp, #80]\n"
"  stp  x13, x14, [sp, #96]\n"
"  stp  x15, x16, [sp, #112]\n"
"  stp  x17, x18, [sp, #128]\n"
"  str  x30,      [sp, #144]\n"
"  bl   pistorm_grd_dispatch_w\n"
"  ldp  x1,  x2,  [sp, #0]\n"
"  ldp  x3,  x4,  [sp, #16]\n"
"  ldp  x5,  x6,  [sp, #32]\n"
"  ldp  x7,  x8,  [sp, #48]\n"
"  ldp  x9,  x10, [sp, #64]\n"
"  ldp  x11, x12, [sp, #80]\n"
"  ldp  x13, x14, [sp, #96]\n"
"  ldp  x15, x16, [sp, #112]\n"
"  ldp  x17, x18, [sp, #128]\n"
"  ldr  x30,      [sp, #144]\n"
"  add  sp, sp, #160\n"
"  ret\n"
"pistorm_grd_slow_b:\n"
"  sub  sp, sp, #160\n"
"  stp  x1,  x2,  [sp, #0]\n"
"  stp  x3,  x4,  [sp, #16]\n"
"  stp  x5,  x6,  [sp, #32]\n"
"  stp  x7,  x8,  [sp, #48]\n"
"  stp  x9,  x10, [sp, #64]\n"
"  stp  x11, x12, [sp, #80]\n"
"  stp  x13, x14, [sp, #96]\n"
"  stp  x15, x16, [sp, #112]\n"
"  stp  x17, x18, [sp, #128]\n"
"  str  x30,      [sp, #144]\n"
"  bl   pistorm_grd_dispatch_b\n"
"  ldp  x1,  x2,  [sp, #0]\n"
"  ldp  x3,  x4,  [sp, #16]\n"
"  ldp  x5,  x6,  [sp, #32]\n"
"  ldp  x7,  x8,  [sp, #48]\n"
"  ldp  x9,  x10, [sp, #64]\n"
"  ldp  x11, x12, [sp, #80]\n"
"  ldp  x13, x14, [sp, #96]\n"
"  ldp  x15, x16, [sp, #112]\n"
"  ldp  x17, x18, [sp, #128]\n"
"  ldr  x30,      [sp, #144]\n"
"  add  sp, sp, #160\n"
"  ret\n"
);

/* ------------------------------------------------------------------ */
/* jit_mem_init(): called once from emulator.c before the CPU threads  */
/* ------------------------------------------------------------------ */

extern "C" void jit_mem_init(void)
{
    /* 2 MB pages for the guest mirror (ST space + TT-RAM). Guest code and
     * data live here and the JIT touches it on every emulated access; with
     * 4 KB pages the A72's TLB covers ~4 MB of the 144 MB, so TT-RAM-heavy
     * MiNT/GEM work pays a page-table walk on most misses. See
     * pistorm_hugepage.h for the backends and the PISTORM_HUGEPAGE switch. */
    natmem_offset = (uae_u8 *)pistorm_mmap_huge(GUEST_RESERVE,
                                   PROT_READ | PROT_WRITE,// | PROT_EXEC,
                                   MAP_NORESERVE, "natmem");
    if (natmem_offset == MAP_FAILED)
    {
        perror("natmem mmap");
        abort();
    }

    /* sub-4MB boards: rebuild the first 4MB as aliased bank mappings
     * so TOS memory sizing finds the PHYSICAL amount (native display) */
    stram_alias_init();

    pistorm_fvdi_fb = (uint8_t *)pistorm_mmap_huge(FVDI_FB_MAX_BYTES,
                                      PROT_READ | PROT_WRITE,
                                      MAP_NORESERVE, "fvdi-fb");
    if (pistorm_fvdi_fb == MAP_FAILED)
    {
        perror("fVDI framebuffer mmap");
        abort();
    }

    //printf ("Jit_mem_init: natmem_offset %p\n", natmem_offset);

    /* Safety net: fault loudly if the JIT ever direct-bangs an I/O hole. */
    //mprotect(natmem_offset + IO_IDE_BASE, IO_IDE_SIZE, PROT_NONE);
    //mprotect(natmem_offset + IO_HW_BASE, IO_HW_SIZE, PROT_NONE);

    //printf ("ET4K_enabled %d, vram base %p, vgaio base %p\n", 
     //   ET4K_enabled, 0, 0);//et4k_addr_ptr->vram_base, et4k_addr_ptr->io_base);
//usleep(1000);
    if (emulator_config_et4k_enabled())
    {
        /* Do not blanket-protect the inactive 0xA/0xB apertures here. For NOVA,
         * the FB-GUARD immediately below 0xC00000 lives inside 0xB00000..0xBFFFFF
         * and must stay writable host scratch RAM. The addrbank map below owns
         * routing/protection for the real active aperture and I/O window. */
        mprotect(natmem_offset + et4k_addr_ptr->vram_base, VRAM_SIZE, PROT_NONE);
        mprotect(natmem_offset + et4k_addr_ptr->io_base, VGA_IO_SIZE, PROT_NONE);
        pistorm_vga_vram.baseaddr = NULL;
        pistorm_vga_io.baseaddr = natmem_offset + et4k_addr_ptr->io_base;
    }

    pistorm_lowram_bank.baseaddr = natmem_offset + 0;
    pistorm_dummy_bank.baseaddr = natmem_offset + 0;
    pistorm_stram_bank.baseaddr = natmem_offset + 0;
    //pistorm_fdd_bank.baseaddr = natmem_offset + 0x00FF0000;
    pistorm_rom_bank.baseaddr = natmem_offset + pistorm_rom_start;
    pistorm_ide_bank.baseaddr = natmem_offset + IO_IDE_BASE;
    pistorm_io_bank.baseaddr = natmem_offset + IO_HW_BASE;
    pistorm_hw_bank.baseaddr = natmem_offset + 0x00FF0000;
    pistorm_ttram_bank.baseaddr = natmem_offset + TT_RAM_BASE;
#if (1)
    if (emulator_config_et4k_enabled())
        pistorm_guard_bank.baseaddr = natmem_offset + GUARD_BASE;
#endif

    /* ROM size from the loaded image, rounded up to a 64KB bank and clamped so
     * a 1MB EmuTOS at 0xE00000 abuts IDE at 0xF00000 without overlapping. */
    pistorm_rom_size = pistorm_rom_end - pistorm_rom_start; //(pistorm_tos_image_len + 0xFFFFu) & ~0xFFFFu;
    //if (pistorm_rom_size > ROM_MAX_SIZE)
     //   pistorm_rom_size = ROM_MAX_SIZE;

    if (pistorm_rom_ptr) // && pistorm_tos_image_len <= pistorm_rom_size)
        memcpy(natmem_offset + pistorm_rom_start, pistorm_rom_ptr, pistorm_rom_size);
    if (emulator_ct60_tos())
    {
        const char *pf = getenv("PISTORM_CT60_FLASH");
        const int mb = ct60_card_init(natmem_offset + CT60_FLASH_BASE,
                                      pf && *pf ? pf : "ct60_flash.bin",
                                      tt_ram_available ? tt_ram_size : 0);
        ct60_card_set_temp(emulator_ct60_temp);
        if (mb)
            printf("[CT60] SDRAM module: %d MB of TT-RAM\n", mb);
        else
            printf("[CT60] no SDRAM module: the CT60 TOS needs `ttram` 64M, 128M, 256M or 512M\n");
    }
   // else
    //    printf("[JITINIT] ROM copy failed\n");
    //printf ("rom ptr %p\n", pistorm_rom_ptr);
    //for (int n = 0; n < 0x30; n++) {
    //    printf ("0x%02X ", pistorm_rom_ptr[n]);
    //    if (n % 16 == 0)
    //        printf ("\n");
    //}
    //printf ("\n");
    /* Every mem_banks[] slot MUST be non-NULL: the JIT reads bank->jit_read_flag
     * (offset 0x6c) on every access, so a NULL slot => SIGSEGV at host 0x6c.
     * Fill the ENTIRE 32-bit space (incl. 32-bit Atari I/O at 0xFFFF8xxx, which
     * is above GUEST_RESERVE) with the dummy bus bank first, then overlay. */
    for (uint32_t i = 0; i < MEMORY_BANKS; i++) {
        mem_banks[i] = &pistorm_dummy_bank;
        jit_grd_set(i, &pistorm_dummy_bank);
    }

    /* Default the whole space to the bus (handler) so any UNDECODED access still
     * reaches real hardware and can take a genuine BERR; then overlay the
     * direct-mapped regions. IDE (0xF00000) and HW (0xFF8000) stay on the bus. */
    // map_region(0,           0x01000000,       &pistorm_dummy_bank);
    map_region(0, GUEST_RESERVE, &pistorm_dummy_bank); //&pistorm_io_bank);
    if (emulator_ct60_tos()) {
        const uint32_t top = tt_ram_available ? TT_RAM_BASE + tt_ram_size : TT_RAM_BASE;
        map_region(top, CT60_REG_BASE - top, &pistorm_ct60void_bank);
        map_region(CT60_REG_BASE, CT60_REG_SIZE, &pistorm_ct60reg_bank);
        map_region(CT60_FLASH_ALIAS, CT60_FLASH_SIZE, &pistorm_ct60flash_bank);
    }
    stram_wb_init();                    /* PISTORM_WRBEHIND */
    map_region(0, ST_RAM_SIZE, &pistorm_stram_bank);
    if (emulator_config_stram_direct_enabled()) {
        /* Fast mirror-only RAM is deliberately separate from stram_cache.
         * stram_cache still uses the ST-RAM handler so it can write through
         * the live physical screen area for the real Atari shifter. */
       map_region(STRAM_DIRECT_START, STRAM_DIRECT_END - STRAM_DIRECT_START, &pistorm_lowram_bank);
        //map_region(0, 0x00400000, &pistorm_lowram_bank);
    }
    /* stram_size single-bank boards: absent-bank range -> real bus */
    stram_alias_apply_banks();

    /* Falcon 14MB ST-RAM (cfg falcon_stram 14M): $400000-$DFFFFF is
     * mirror-only Pi memory (the lowram bank: direct reads, writes take
     * the handler for SMC, nothing to the bus). Falcon TOS 4.0x sizes it
     * from $FF8006 (falcon_tos_arm) and puts its screen at the top, so
     * the Videl must be PSVIDEL's (HDMI). Conflicts: the ET4000's
     * NOVA/XVDI windows live at $A00000-$DFFFFF, and stram_size models
     * a smaller board. */
    g_stram_top = ST_RAM_SIZE;
    {
        uint32_t want = emulator_config_falcon_stram();
        if (want > ST_RAM_SIZE) {
            if (emulator_config_machine_kind() != 3)
                printf("[STRAM] falcon_stram %uK ignored: needs `machine falcon`\n", want >> 10);
            else if (emulator_config_et4k_enabled())
                printf("[STRAM] falcon_stram %uK ignored: the ET4000 (`vga`) uses $A00000-$DFFFFF\n", want >> 10);
            else if (emulator_config_stram_size())
                printf("[STRAM] falcon_stram %uK ignored: `stram_size` is set\n", want >> 10);
            else {
                g_stram_top = 0x00E00000u;
                map_region(ST_RAM_SIZE, g_stram_top - ST_RAM_SIZE, &pistorm_lowram_bank);
                printf("[STRAM] Falcon ST-RAM 14MB: $400000-$DFFFFF is Pi memory "
                       "(the real Shifter and board DMA see only the first 4MB)\n");
            }
        }
    }

    if (emulator_config_et4k_enabled()) {
        map_region(GUARD_BASE, GUARD_SIZE, &pistorm_guard_bank);
        map_region(et4k_addr_ptr->vram_base, VRAM_SIZE, &pistorm_vga_vram);
        map_region(et4k_addr_ptr->io_base, VGA_IO_SIZE, &pistorm_vga_io);
    }

    map_region(FVDI_FB_BASE, FVDI_FB_MAX_BYTES, &pistorm_fvdi_bank);

    /* PSVIDEL (cfg `psvidel`): the Videl registers are always emulated;
     * the 0xA0000000 window needs a 32-bit bus */
    /* `machine tt`: the TT Shifter's modes are drawn on HDMI by the PSVIDEL
     * renderer (no Videl, no video RAM window - tt_hw.c feeds it) */
    if (emulator_config_machine_kind() == 4 && !emulator_config_psvidel_enabled())
        psvidel_init_tt(natmem_offset, GUEST_RESERVE);
    if (emulator_config_psvidel_enabled())
    {
        /* a CT60 TOS has the SuperVidel's XBIOS built in and programs the
         * card's registers itself. PISTORM_CT60_SV=0: a CT60 without one */
        const char *sv = getenv("PISTORM_CT60_SV");
        const int no_sv = emulator_ct60_tos() && sv && *sv == '0';
        if (psvidel_init(natmem_offset, GUEST_RESERVE, !pistorm_addr24 && !no_sv))
        {
            psv_vram_ptr = psvidel_vram();
            psvidel_set_mem_hooks(psv_mem_rd8, psv_mem_wr8);
            map_region(PSV_LO_BASE, PSV_LO_SIZE, &pistorm_psvlo_bank);
            map_region(PSV_VRAM_BASE, PSV_VRAM_SIZE, &pistorm_psvram_bank);
            map_region(PSV_SVREG_BASE, PSV_SVREG_SIZE, &pistorm_psvreg_bank);
            if (emulator_ct60_tos())
                psvidel_svhw_enable();
        }
    }

    map_region(pistorm_rom_start, pistorm_rom_size, &pistorm_rom_bank);

    /* Cartridge port $FA0000-$FBFFFF.
     *
     * Field case (18 Oct 2026, TOS 1.04, diagnostic cartridge): TOS found the
     * $FA52235F magic - data reads of $FA0000 fall through to the dummy bank
     * and go to the real bus - and did its `jmp $FA0004`, but the PC ring
     * showed $FC0036 as the very next instruction, forever. Code is FETCHED
     * through the JIT's natmem mirror, and the mirror held nothing at
     * $FA0004. A cartridge is ROM, so do what is done for TOS: if the port
     * answers with either magic, snapshot the 128 KB off the bus once and
     * give it the ROM bank (mirror reads, writes ignored). The cart's own
     * accesses to hardware ($FF8001 etc.) are data cycles and still reach
     * the bus. No cartridge: the range stays on the dummy bank, exactly as
     * before. ~50 ms of bus reads, paid only when a cartridge is present.
     * PISTORM_CART=0 disables the probe (a misbehaving port, A/B). */
    {
        const char *e = getenv("PISTORM_CART");
        if (!(e && *e == '0'))
        {
            const uae_u32 magic = ((uae_u32)ps_read_16(0x00FA0000u) << 16) |
                                  ps_read_16(0x00FA0002u);
            if (magic == 0xFA52235Fu || magic == 0xABCDEF42u)
            {
                uae_u8 *dst = natmem_offset + 0x00FA0000u;
                for (uae_u32 a = 0; a < 0x20000u; a += 2)
                {
                    uae_u16 v = ps_read_16(0x00FA0000u + a);
                    dst[a] = (uae_u8)(v >> 8);
                    dst[a + 1] = (uae_u8)v;
                }
                map_region(0x00FA0000u, 0x20000u, &pistorm_rom_bank);
                printf("[INIT] cartridge at $FA0000 (%s) - 128KB snapshot mapped read-only\n",
                       magic == 0xFA52235Fu ? "DIAGNOSTIC: TOS will run it instead of booting"
                                            : "application");
            }
        }
    }

    map_region(0x00FF0000u, 0x10000, &pistorm_hw_bank); // Atari HW page, FPU probe, NOVA aliases
    map_region(0xFFFF0000u, 0x10000, &pistorm_hw_bank); // 32-bit alias
    /* The emulated IDE controller owns $F00000 only when the cfg says
     * `ide enabled`. With `ide disabled` (or no ide line) the page stays
     * on the dummy bank, which goes to the real bus - so a real IDE
     * interface fitted to the ST answers there, as it would with the
     * 68000 in its socket. Before, the window was always emulated and a
     * real interface never saw a cycle. */
    {
        const struct emulator_config *ec = emulator_config_current();
        if (ec && ec->ide) {
            map_region(0x00F00000u, 0x00100, &pistorm_ide_bank); // IDE 24-bit base
            map_region(0xFFF00000u, 0x00100, &pistorm_ide_bank); // IDE 32-bit alias (the hot one)
        } else
            printf("[IDE] ide disabled: $F00000 goes to the real bus "
                   "(a real IDE interface answers there)\n");
    }

    //map_region(0x00FF0000u, 0x10000, &pistorm_fdd_bank);  // 24-bit HW I/O alias
   // map_region(0xFFFF0000u, 0x10000, &pistorm_fdd_bank);  // 32-bit alias (the hot one)

    if (tt_ram_available)
        map_region(TT_RAM_BASE, tt_ram_size, &pistorm_ttram_bank);
    jit_fast_run_compute();
    // pistorm_bank_profile_init ();

    /* Force full-distrust off for direct regions, on for I/O via the bank
     * jit_*_flag above. special_mem_default mirrors comptrust; the JIT ORs in
     * each bank's jit_read_flag/jit_write_flag when it sets up an access. */
    special_mem_default = 0;
    special_mem = 0;
}

/* Real hardware overlays ROM at 0x0 for the first reads after reset so the CPU
 * fetches SSP@0 / PC@4 from ROM. Reproduce that by copying the ROM's first 8
 * bytes (raw m68k/BE order) into the mirror at 0 before m68k_reset() reads them. */
extern "C" void pistorm_seed_reset_vector(void)
{
    if (natmem_offset)
        memcpy(natmem_offset + 0, natmem_offset + pistorm_rom_start, 8);
}

/* Seed the palette shadow from the real chip, once, before the CPU thread
 * starts. The shadow only ever learnt what the guest wrote; anything never
 * written stayed 000. The Atari field-service cartridge sets colours 0 and
 * 3 and draws its menu in 1 and 2, trusting whatever the chip held (on a
 * real ST too) - the ST monitor showed the menu, HDMI showed black on
 * blue. The beam-exact mirror (shifter_mirror.c) starts its own register
 * state from this shadow too. A plain ST shifter reads back bit 3 of each
 * nibble undefined, so mask to 777 unless the shifter is an STE one. */
extern "C" void st_palette_seed_from_chip(void)
{
    extern bool emulator_config_shifter_ste(void);
    const uint16_t mask = emulator_config_shifter_ste() ? 0x0FFFu : 0x0777u;
    uint8_t old_fc = fc;
    fc = 0x5;
    g_buserr = 0;
    uint16_t v[16];
    for (int i = 0; i < 16; i++)
        v[i] = ps_read_16(0x00FF8240u + 2u * (uint32_t)i) & mask;
    int berr = g_buserr;
    fc = old_fc;
    g_buserr = 0;
    if (berr) {
        fprintf(stderr, "[PAL] seed: bus error reading the palette - shadow left as is\n");
        return;
    }
    for (int i = 0; i < 16; i++)
        st_palette[i] = v[i];
    PS_INFO("[PAL] shadow seeded from the chip:");
    for (int i = 0; i < 16; i++)
        PS_INFO(" %03X", v[i]);
    PS_INFO("\n");
}
