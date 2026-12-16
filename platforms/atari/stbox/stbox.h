/* SPDX-License-Identifier: MIT
 *
 * stbox.h - a sandboxed plain-ST machine (Musashi 68000) inside the emulator.
 *
 * WHAT THIS IS. The JIT'd 68040 + FreeMiNT is the main machine; games that
 * need a real 8 MHz 68000 with ST timing run in here instead: a second,
 * fully private Atari ST - its own ST-RAM, its own TOS ROM, its own Shifter/
 * MFP/PSG/ACIA/FDC models - executed by Musashi and displayed on a DRM
 * overlay plane positioned over a GEM window (the vidplay pattern).
 *
 * WHERE IT RUNS. stbox_slice() is called from the ipl_task loop on the
 * isolated core 3, under that loop's admission rule: NO syscalls, NO locks,
 * bounded sub-microsecond work per call. Everything in the slice path is
 * memory-only; file I/O, DRM and SDL live in stbox_host.c on the normal
 * cores, talking to the core through lock-free rings and plain flags.
 *
 * ISOLATION INVARIANT. Nothing in this module may ever call the real bus
 * accessors (m68k_read_memory_* in emulator.c) or touch GPIO. Musashi's bus
 * interface is renamed to stbox_bus_* in third_party/musashi/m68kconf.h
 * precisely so the link fails if the two worlds meet.
 */
#ifndef PISTORM_STBOX_H
#define PISTORM_STBOX_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* configuration (set before start; read-only while running)          */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t ram_kb;          /* 512, 1024, 2048, 4096                  */
    char     tos_path[256];   /* host path to TOS ROM image             */
    char     floppy_a[256];   /* .ST/.MSA image, empty = no disk        */
    uint8_t  machine_ste;     /* 0 = plain ST, 1 = STE (blitter, DMA
                                 sound, STE shifter, joypad ports)      */
    uint8_t  accuracy;        /* 0 = frame tier (v1), 1 = scanline      */
    uint8_t  cpu_16mhz;       /* 0 = 8 MHz 68000, 1 = 16 MHz (the rest
                                 of the box stays at ST bus time)       */
    uint8_t  machine_explicit;/* STBOX.PRG named st/ste: machine_ste is
                                 fixed; else PSCTRL / the cfg decide at
                                 every box start and reset              */
} stbox_cfg_t;

/* ------------------------------------------------------------------ */
/* host-side control (any thread EXCEPT core 3)                       */
/* ------------------------------------------------------------------ */
int  stbox_host_init(void);               /* once, at emulator startup      */
void stbox_host_shutdown(void);

/* Load ROM (and floppy image if any) on the calling thread, then arm the
 * core-3 slice engine. 0 on success. */
int  stbox_start(const stbox_cfg_t *cfg);
void stbox_stop(void);                    /* park the box, release plane    */
void stbox_reset(void);                   /* guest cold reset               */
int  stbox_running(void);

/* Load a .ST or .MSA image (host path) and insert it as drive A. Safe
 * while the box runs; a following stbox_reset() boots it. */
int  stbox_disk_insert_path(const char *path);
/* stbox_diskimg.c: a .ST / .MSA file (name matched case-insensitively if
 * the exact one is missing) as a raw image, malloc'd; NULL on error */
uint8_t *stbox_disk_load(const char *path, uint32_t *out_size);

/* GEM front-end geometry in GUEST DESKTOP pixels (what a GEM app knows);
 * the render thread maps them through the presenter's integer-scaled,
 * centred geometry (drmpres_dst_x/y/w/h and drmpres_src_w/h) each frame.
 * NatFeat STBOX subops call these; they forward to the render side, never
 * core 3. */
void stbox_set_rect(int x, int y, int w, int h);
void stbox_set_clip(int x, int y, int w, int h);
void stbox_set_focus(int focused);
int  stbox_get_focus(void);

/* CONSOLE OUTPUT. By default the box says only what a user needs: that it
 * started and stopped, which disk went in, errors, and a short report when a
 * guest program crashes. Everything a developer wants - the 5-second health
 * lines, plane/zpos/commit details, input routing, full crash dumps with
 * disassembly - is behind PISTORM_STBOX_DBG=1 (which also turns on the PC
 * telemetry the health line shows). Read once; cheap to call anywhere. */
int stbox_log_verbose(void);
#define STBOX_DBG(...) \
    do { if (stbox_log_verbose()) fprintf(stderr, __VA_ARGS__); } while (0)

/* stats for PSMON/NatFeat: guest MIPS-ish, frames, slice overruns */
void stbox_get_stats(uint32_t out[4]);

/* Screen capture: the box is an overlay plane, so it is not in the Atari
 * framebuffer that screendumps and the recorder read. stbox_capture_blend()
 * draws what the plane is showing - same rect, same clip - into a COPY of
 * that framebuffer (ARGB8888, dst_stride in BYTES). Returns 1 if it drew,
 * 0 if there was nothing to draw (not running, hidden, fully covered).
 * stbox_capture_pending() is the cheap check, so a caller can skip the
 * framebuffer copy entirely when it is 0. Any thread except core 3. */
int  stbox_capture_pending(void);
int  stbox_capture_blend(void *dst, int dst_stride, int dst_w, int dst_h);
/* As above, and on a return of 1 also reports the rect written (x0, y0,
 * x1, y1 inclusive, framebuffer pixels). rect may be NULL. */
int  stbox_capture_blend_rect(void *dst, int dst_stride, int dst_w, int dst_h,
                              int rect[4]);

/* ------------------------------------------------------------------ */
/* sandbox PSG audio (stbox_psg.c renders; stbox.c produces)          */
/* ------------------------------------------------------------------ */
typedef struct { uint64_t ticks; uint8_t reg, val; } stbox_psg_ev;
#define STBOX_PSG_RING 16384   /* sample players: ~10k writes/s, 30 ms lag */
int  stbox_psg_start(void);               /* bind to the SDL device         */
/* the clock the ring's ticks are in: NULL = the Pi's arch timer (the
 * emulator); METAL arms the box on its own cycle count, so it sets
 * these before stbox_psg_start() */
extern uint64_t (*stbox_psg_clock)(void);
extern uint64_t stbox_psg_clock_hz;
void stbox_psg_stop(void);

/* ------------------------------------------------------------------ */
/* real-FDC bridge: the sandbox's drive A on the REAL WD1772 (Gotek). */
/*                                                                    */
/* Core 3 posts one errand at a time and kicks the CPU thread; the    */
/* errand pump (stbox_realfdc.c) runs in m68k_run_jit's spcflags      */
/* window - the only place host code may drive the bus - stepping a   */
/* small state machine: flock, PSG drive/side select (latch restored  */
/* after, see ym2149_selected_reg), real DMA setup, real FDC command, */
/* status polls, buffer drain into staging. Core 3 finishes the       */
/* sandbox side: staging -> sandbox RAM, status, INTRQ.               */
/* ------------------------------------------------------------------ */
#define STBOX_RFDC_MAXSEC 16
typedef struct {
    /* core 3 -> pump */
    volatile uint8_t req;         /* errand posted                     */
    volatile uint8_t kick;        /* pump attention wanted (poll)      */
    uint8_t  cmd;                 /* WD1772 command byte to forward    */
    uint8_t  arg_track;           /* FDC data reg for type I           */
    uint8_t  sector;              /* start sector for type II          */
    uint8_t  side;                /* from the sandbox PSG port A       */
    uint16_t count;               /* sectors to transfer               */
    /* pump -> core 3 */
    volatile uint8_t done;
    volatile uint8_t status;      /* real FDC status at completion     */
    volatile uint16_t xferred;    /* sectors actually drained          */
    uint8_t  staging[STBOX_RFDC_MAXSEC * 512];
    /* config (host writes while core parked or between ops) */
    volatile uint32_t dmabuf;     /* guest ST-RAM phys addr, 0 = none  */
    volatile uint32_t buflen;
    volatile int enabled;
} stbox_rfdc_t;
extern stbox_rfdc_t stbox_rfdc;

void stbox_errand_pump(void);             /* CPU thread, spcflags window    */
/* Hot-path gate. stbox_errand_pump() sits in m68k_run_jit's post-block
 * window AND its STOPped spin loop; as an out-of-line call it measured 3.3%
 * of all samples on an idle desktop (perf, no box running). This flag is
 * 1 whenever an errand is posted or in flight, 0 otherwise, so the caller
 * does one inline load and skips the call. Set by the poster AFTER req
 * (release fence in between); cleared by the pump only when it retires
 * an errand to ST_IDLE, so a spurious 1 costs one harmless call and a
 * posted errand can never be lost. */
extern volatile int stbox_errand_active;
static inline void stbox_errand_pump_if_active(void)
{
    if (stbox_errand_active)
        stbox_errand_pump();
}
void stbox_rfdc_abort(void);              /* refuse new errands (teardown)  */
void stbox_rfdc_set_buffer(uint32_t guest_addr, uint32_t len);
void stbox_rfdc_enable(int on);
/* core 3 -> CPU thread wake; host installs jit_request_cpu_exit here */
extern void (*stbox_cpu_kick)(void);

/* ------------------------------------------------------------------ */
/* input (called from the emulator's input paths; lock-free)          */
/* ------------------------------------------------------------------ */
void stbox_key_event(uint8_t st_scancode, int down);
/* One raw IKBD-protocol byte (device->host direction) straight into the
 * sandbox keyboard fifo - the real IKBD's output is forwarded through
 * here while the box has focus; no translation, no scaling. */
void stbox_ikbd_byte(uint8_t b);
void stbox_mouse_rel(int dx, int dy, int buttons);   /* buttons: bit1 L, bit0 R */
void stbox_joy_event(int joy, uint8_t state);        /* ST joystick bits       */
/* joy: 0 = mouse port, 1 = game port; state = ST joystick byte (bits 0-3
 * directions, bit 7 fire); pad_buttons = STE joypad extras (bit 0 A,
 * 1 B, 2 C, 3 OPTION, 4 PAUSE) for the STE tier's $FF9200/$FF9202. */
void stbox_joypad_event(int joy, uint8_t state, uint8_t pad_buttons);
/* kbd_usb.c tells the host when its ESC toggle changes routing, so the
 * health line can show it (the host never sees the flag otherwise). */
void stbox_note_route(int on);
/* pushes by type (key, mouse, joy, raw), ring-full drops, ACIA bytes
 * delivered to the guest - for the health line */
void stbox_input_stats(uint32_t out[6]);
void stbox_input_snapshot(uint32_t out[14]);   /* the IKBD joystick side */

/* ------------------------------------------------------------------ */
/* core-3 slice entry (ipl_task housekeeping slot ONLY)               */
/* ------------------------------------------------------------------ */
/* now = CNTVCT_EL0. Executes a bounded burst of guest cycles when the
 * 8 MHz pace owes any; returns immediately when idle or stopped. */
void stbox_slice(uint64_t now);
int  stbox_core_armed(void);              /* plain load, safe every pass    */
/* Same idea for the ipl_task spin loop: test the armed flag inline. */
extern volatile int stbox_core_armed_flag;

/* ------------------------------------------------------------------ */
/* core <-> host glue (stbox_host.c only)                             */
/* ------------------------------------------------------------------ */
int  stbox_core_setup(uint8_t *ram, uint32_t ram_size,
                      const uint8_t *rom, uint32_t rom_size);
void stbox_core_set_machine(int ste);     /* before setup/reset             */
void stbox_core_set_cpu_16mhz(int on);    /* 68000 at 16 MHz, bus at 8: before arm */
void stbox_core_set_blitter(int on);      /* after set_machine: Mega ST etc */
void stbox_core_set_dmasnd(int on);       /* 0: the STE without DMA sound   */

/* ---- STE tier ---------------------------------------------------- */
/* BLiTTER (stbox_blit.c): a resumable copy of st_blitter.c's engine,
 * stepped from stbox_slice() a bounded number of bus accesses at a time.
 * All core 3. Memory hooks below are implemented in stbox.c. */
uint32_t stbox_blit_reg_read(uint32_t addr, int size);
void     stbox_blit_reg_write(uint32_t addr, uint32_t val, int size);
int      stbox_blit_busy(void);
int      stbox_blit_hog(void);
int      stbox_blit_step(int max_accesses);    /* -> accesses made       */
void     stbox_blit_reset(void);
uint16_t stbox_blit_mem_r16(uint32_t a);
void     stbox_blit_mem_w16(uint32_t a, uint16_t v);

/* DMA sound: core 3 pushes S16 stereo frames at 50066 Hz into the ring;
 * stbox_dmasnd.c (normal core, SDL) drains it. LMC1992 volume indexes
 * are published raw; the host turns them into gains. */
#define STBOX_DMA_RING 32768                    /* stereo frames (~650 ms) */
extern volatile int16_t  stbox_dma_ring[STBOX_DMA_RING * 2];
extern volatile unsigned stbox_dma_head, stbox_dma_tail;
extern volatile unsigned stbox_dma_playing;
extern volatile int stbox_dma_lmc_master, stbox_dma_lmc_left, stbox_dma_lmc_right;
int  stbox_dmasnd_start(void);
void stbox_dmasnd_stop(void);

void stbox_core_arm(uint64_t now, uint64_t cntfrq);
void stbox_core_disarm(void);
void stbox_request_reset(void);           /* cold reset on next slice       */
uint8_t *stbox_core_disk_insert(uint8_t *buf, uint32_t size);
uint32_t stbox_core_cps(void);
int  stbox_core_take_halt_report(void);   /* 1 once per double-fault halt   */
int  stbox_core_halted(void);            /* the guest is halted            */
typedef struct {
    uint32_t fault1;      /* address of the ORIGINAL bus error - if a real
                             ST would not fault here, the decode is the bug */
    uint32_t fault2;      /* the fault during exception processing (~SSP)   */
    uint32_t pc, ppc, sr, sp;
} stbox_halt_info_t;
extern stbox_halt_info_t stbox_halt_info;

/* A GUEST REBOOT: the box's CPU arrived at the TOS reset entry (the ROM's
 * reset PC) other than straight after a cold reset - a program or TOS
 * jumped there (reboot, Ctrl+Alt+Del, a crash handler). Snapshot taken
 * on core 3 at that instruction, reported once by the render thread:
 * the road there (PCs, and the bytes at the last ones, since the reboot
 * will overwrite RAM), the registers, and the DMA-sound and MFP state. */
#define STBOX_RB_PCS   256
#define STBOX_RB_CODE  48
typedef struct {
    uint64_t cycles;
    uint32_t pcs[STBOX_RB_PCS];          /* oldest first                 */
    uint32_t code_pc[STBOX_RB_CODE];     /* the last distinct PCs...     */
    uint8_t  code[STBOX_RB_CODE][10];    /* ...and their first 10 bytes  */
    int      ncode;
    uint32_t d[8], a[8], sr, usp, ssp;
    uint8_t  dma_ctrl, dma_mode;
    uint32_t dma_start, dma_end, dma_cur, dma_cur_end;
    uint8_t  iera, ierb, ipra, iprb, isra, isrb, imra, imrb, vr;
    uint8_t  tacr, tadr, tamain, gpip, aer;
} stbox_reboot_info_t;
extern stbox_reboot_info_t stbox_reboot_info;
int stbox_core_take_reboot_report(void);  /* 1 once per guest reboot     */
/* last group-0/illegal/privilege exception taken (2/3 bombs etc.) */
typedef struct {
    uint32_t vector, ppc, pc, sr, sp, a0, a1, a6, d0;
    uint32_t addr;                   /* vector 2: the faulting address */
    uint64_t cycles;
    uint32_t stack[8];               /* longs from sp at the fault    */
} stbox_exc_info_t;
#define STBOX_EXC_RING 8
extern stbox_exc_info_t stbox_exc_ring[STBOX_EXC_RING];
/* the head of the latest burst of exceptions (first after >1 s quiet):
 * its first STBOX_HEAD_EXC entries and the STBOX_HEAD_PCS instructions
 * before the first one (oldest first) */
#define STBOX_HEAD_EXC 32
#define STBOX_HEAD_PCS 512
extern stbox_exc_info_t stbox_exc_head[STBOX_HEAD_EXC];
extern volatile unsigned stbox_exc_head_n, stbox_exc_head_seq, stbox_exc_head_at;
extern uint32_t stbox_exc_head_pcs[STBOX_HEAD_PCS];
extern volatile unsigned stbox_exc_count;      /* total taken; ring index */
extern volatile unsigned stbox_trace_count;
extern volatile uint32_t stbox_trace_first_ppc, stbox_trace_first_pc, stbox_trace_vec;
extern volatile uint32_t stbox_trace_first_sp, stbox_trace_first_a0, stbox_trace_first_sr;
extern volatile uint32_t stbox_trace_first_stack[6];
typedef struct { uint32_t pc, addr, val, frame, rep; uint8_t size; char kind; } stbox_accw_t;
#define STBOX_ACCW_RING 16384
extern stbox_accw_t stbox_accw_ring[STBOX_ACCW_RING];
extern volatile unsigned stbox_accw_n;    /* entries kept (<= RING)  */
extern volatile unsigned stbox_accw_total; /* all, kept or not       */
#define STBOX_SNAP_PCS 1024
typedef struct {
    volatile int taken;
    uint32_t pcs[STBOX_SNAP_PCS];
    uint32_t d[8], a[8], sr, usp, frame, base, len;
    uint8_t ram[65536];
} stbox_snap_t;
extern stbox_snap_t stbox_snap;            /* at the first Maddalt      */
extern int stbox_dasm_snap;                /* 1: disassemble from it    */
extern int stbox_accw_on;                 /* 0: nothing is logged    */
void stbox_accw_log(int kind, unsigned int addr, int size, unsigned int val);
#define STBOX_PC_RING 65536
extern uint32_t stbox_pc_ring[STBOX_PC_RING];
typedef struct { uint32_t addr, val, pc; } stbox_watch_ev;
#ifndef STBOX_WATCH_RING
#define STBOX_WATCH_RING 256          /* harness builds override */
#endif
extern uint32_t stbox_watch_lo, stbox_watch_hi;   /* hi=0: off */
extern stbox_watch_ev stbox_watch_ring[STBOX_WATCH_RING];
extern volatile unsigned stbox_watch_idx;
extern volatile unsigned stbox_pc_ring_idx;
uint32_t stbox_core_overruns(void);
void stbox_core_sched_stats(uint32_t out[5]); /* calls/s slices/s capstops debtstops mean_ns */
/* debug: guest PC telemetry (written by core 3, read by the host) */
extern volatile uint32_t stbox_dbg_pc;
extern volatile uint32_t stbox_dbg_pc_lo, stbox_dbg_pc_hi;
extern volatile uint32_t stbox_dbg_last_hwr, stbox_dbg_last_hwr_pc;
unsigned int stbox_dasm_r16(unsigned int a);   /* for the host disassembler */

/* ------------------------------------------------------------------ */
/* shared state the renderer reads (racy by design, frame tier)       */
/* ------------------------------------------------------------------ */
typedef struct {
    volatile uint32_t frame;         /* VBL counter                     */
    volatile uint32_t video_base;    /* guest phys addr of screen       */
    volatile uint8_t  shift_res;     /* 0 low, 1 med, 2 high            */
    volatile uint16_t palette[16];   /* raw palette words (ST 3-bit or
                                        STE 4-bit per gun, see ste)      */
    volatile uint8_t  ste;           /* 1: STE palette/linewidth/hscroll */
    volatile uint8_t  linewidth;     /* $FF820F words added per line    */
    volatile uint8_t  hscroll;       /* $FF8265 0-15                    */
    volatile uint16_t vis_lines;     /* visible low/med lines this frame:
                                        200, or more when a game opens the
                                        bottom border (Defender: 232)     */
    uint8_t          *ram;           /* sandbox ST-RAM (stable pointer) */
    uint32_t          ram_size;
    volatile uint32_t cap_idx;       /* newest complete stbox_cap[] frame,
                                        STBOX_CAP_NONE until the first     */
} stbox_shared_t;
extern stbox_shared_t stbox_shared;

/* SCANLINE CAPTURE, beam exact. Core 3 runs the GLUE line by line (the
 * Hatari STF decision table the HDMI mirror uses, shifter_mirror.c): line
 * length, display-enable start/end, left/right/top/bottom border removal,
 * from the sync/resolution writes at the cycle they landed. At each line's
 * end it copies the bytes that line fetched out of the box's RAM, with the
 * resolution, fine scroll and first pixel cycle of that line, the palette
 * at the line's start and every palette write made during it (cycle,
 * index, value). The renderer (stbox_render.c) draws each row from that,
 * so raster splits land on the right line, mid-line colour changes
 * (Spectrum 512 style) land at their pixel, mixed low/medium frames and
 * overscan draw as the Shifter drew them, and a frame is never read from
 * live RAM while the box draws the next one. Rows are the lines with
 * vertical display enable: 200 normally, up to 276 with the top and bottom
 * borders open, 400 in high resolution. Three buffers: the renderer reads
 * the newest while core 3 fills another. */
#define STBOX_CAP_ROWS   400         /* 71 Hz mono; 276 max in colour     */
#define STBOX_CAP_PITCH  264         /* 160 +26 left +44 right +22 +8 hs  */
#define STBOX_CAP_PALEV  56          /* palette writes kept per line      */
#define STBOX_CAP_BUFS   3
#define STBOX_CAP_NONE   0xFFFFFFFFu
/* palette event: cycle in line << 16 | index << 12 | 12-bit colour */
#define STBOX_PEV(c, i, v) (((uint32_t)(c) << 16) | ((uint32_t)((i) & 15) << 12) | ((v) & 0xFFFu))
typedef struct {
    int16_t  pstart;                 /* cycle of the line's first pixel   */
    uint16_t bytes;                  /* fetched and shown (0: no DE)      */
    uint8_t  extra;                  /* STE fine-scroll prefetch bytes    */
    uint8_t  rez;                    /* 0 low, 1 medium, 2 high           */
    uint8_t  hs;                     /* STE fine scroll 0-15              */
    uint8_t  npev;                   /* palette writes in pev[]           */
} stbox_cap_line_t;
typedef struct {
    uint8_t  pix[STBOX_CAP_ROWS * STBOX_CAP_PITCH];
    uint16_t pal[STBOX_CAP_ROWS][16];        /* palette at the line start */
    uint32_t pev[STBOX_CAP_ROWS][STBOX_CAP_PALEV];
    stbox_cap_line_t ln[STBOX_CAP_ROWS];
    uint16_t rows;                   /* lines with vertical DE            */
    uint16_t first_line;             /* frame line of row 0               */
    uint8_t  mono;                   /* 71 Hz frame                       */
    uint8_t  any_med;                /* a medium-res row: draw 640 wide   */
    uint8_t  res;                    /* resolution at the first row       */
    uint8_t  hscroll;                /* STE fine scroll at the first row  */
} stbox_cap_t;
extern stbox_cap_t stbox_cap[STBOX_CAP_BUFS];

/* ------------------------------------------------------------------ */
/* METAL: the box drives the real ST (stbox_metal.c, its own binary). */
/* All NULL in the emulator.                                          */
/* ------------------------------------------------------------------ */
/* abs = box cycle (stbox_core_total_cyc() units) the access lands at;
 * every guest write to $FF8200-$FF82FF and $FF8800-$FF88FF, as made */
extern void (*stbox_metal_hw)(uint64_t abs, uint32_t a, uint32_t v, int size,
                              unsigned line, int lcyc);
/* every displayed line as the box's GLUE decided it: where it began, its
 * first fetch cycle, bytes fetched, video counter at the first fetch */
extern void (*stbox_metal_line)(uint64_t abs_line, unsigned line, int fstart,
                                unsigned bytes, uint32_t vcnt);
/* every complete guest -> IKBD command */
extern void (*stbox_metal_ikbd)(const uint8_t *cmd, int len);
/* Illegal-instruction hook, installed at each box start (after m68k_init):
 * NULL = a plain 68000 (APJ-OS STBOX never sets it). stboxmetal points it
 * at stbox_nf_illg when the build has `hostfs` drives, so PSHOSTFS.PRG
 * finds the HOSTDOS NatFeat (stbox_nf.c). 1 = handled, 0 = take the
 * exception. */
extern int (*stbox_illg_fn)(int opcode);
/* RAM written by the guest or the box's DMA: bit per long, word per 256
 * bytes; byte per 16 KB block set when any of its bits is */
extern uint64_t *stbox_metal_dirty;
extern uint8_t  *stbox_metal_blk;
extern volatile uint8_t stbox_metal_any;
uint64_t stbox_core_total_cyc(void);

/* METAL hard disks: IDE at $F00000 and emulated ACSI on the DMA port.
 * In the emulator stbox_disks.c sets the IDE/ACSI ones when the box has
 * disks (stbox_ide0/1, stbox_acsi0/1); stbox_racsi stays NULL there.
 * stbox_disk_irq is the disks' GPIP5 level. */
#include <stdbool.h>
typedef struct {
    bool     (*cmd)(uint8_t v, bool first_byte);
    uint8_t  (*status)(void);
    bool     (*owns)(void);
    uint16_t (*residual)(void);
    void     (*release)(void);
    void     (*fifo_reset)(void);
} stbox_acsi_ops_t;
/* METAL: real ACSI devices on the ST's own DMA port (an UltraSatan,
 * ACSI2STM, a real drive). A command whose first byte is for an ID with no
 * image is passed to the real DMA chip: begin() programs it with the
 * box's DMA address, direction and sector count (and puts a write's data
 * into real RAM first); from then on the DMA registers are the real ones
 * (w / r) until a command goes to an image or the floppy is used; sync()
 * copies what the real DMA has read into the box's RAM and returns the
 * real DMA address; irq() is the real GPIP5 (1 = asserted). NULL in the
 * emulator. */
typedef struct {
    void     (*begin)(uint16_t mode, uint32_t addr, uint16_t count);
    void     (*w)(uint32_t a, uint32_t v, int size);
    uint32_t (*r)(uint32_t a, int size);
    uint32_t (*sync)(void);
    int      (*irq)(void);
    /* a write's data into the real RAM, before the guest's sector count
     * reaches the real DMA chip - the count is what starts its FIFO
     * reading ahead (mode: the box's DMA mode, write direction) */
    void     (*prep)(uint16_t mode, uint32_t addr, uint16_t count);
} stbox_racsi_ops_t;
extern uint32_t (*stbox_ide_read)(uint32_t a, int size);
extern void     (*stbox_ide_write)(uint32_t a, uint32_t v, int size);
extern const stbox_acsi_ops_t *stbox_acsi;
extern const stbox_racsi_ops_t *stbox_racsi;
extern int      (*stbox_disk_irq)(void);
/* METAL real floppy (a build with no `fdd` images): the real ST's WD1772 and drives. Every
 * FDC register access, the sector count and the DMA registers go to the
 * real chips through stbox_racsi; a DMA command (read/write sector,
 * read address, read/write track) is begin()'d like a real ACSI command,
 * so RAM is synced around it; GPIP5 follows the real INTRQ. Drive and
 * side select are the guest's own PSG port A writes, which reach the real
 * YM through the metal write queue: stbox_psg_flush() plays the queued YM
 * writes now, so a select always lands before the command it is for. */
extern int      stbox_real_fdd;
extern void     (*stbox_psg_flush)(void);
/* PISTORM_FDD_DEBUG: each real FDC command with the guest's PSG mixer
 * (reg 7: bit 6 = port A output) and port A (reg 14: bit 0 side, bits
 * 1/2 drive A/B select, active low), as the guest last wrote them */
extern void     (*stbox_fdd_trace)(uint8_t cmd, uint8_t psg7, uint8_t psg14);
/* PISTORM_FDD_DEBUG: every GPIP5 interrupt the box raises (src: 1 a hard
 * disk image, 2 a real ACSI device, 4 the real FDC's latch; or the value
 * written for an IERB/IMRB write that switches channel 7), and each time
 * the CPU takes it, with the MFP's channel-7 state */
extern void     (*stbox_fdd_irq_trace)(const char *what, int src, uint8_t ierb, uint8_t imrb,
                                       uint8_t iprb, uint8_t isrb, uint32_t pc);
/* the box's DMA chip, for acsi.c */
uint32_t stbox_dma_addr(void);
void     stbox_dma_advance(uint32_t n);
int      stbox_dma_write_dir(void);
void     stbox_dma_count_zero(int zero);
void     stbox_dma_to_ram(uint32_t a, const uint8_t *b, uint32_t n);
void     stbox_dma_from_ram(uint32_t a, uint8_t *b, uint32_t n);
void stbox_core_cold_reset_now(void);   /* METAL: engine disarmed */

#ifdef STBOX_LINE_LOG
/* harness builds only (-DSTBOX_LINE_LOG): the GLUE's decision per line */
typedef struct {
    uint8_t  vde, f0, r0, left_in, rez, extra, npev, nch;
    uint16_t len, bytes;
    int16_t  fstart, pstart;
    uint32_t vcnt;
    uint16_t ch_c[8]; uint8_t ch_f[8], ch_r[8];   /* sync/rez writes */
} stbox_linelog_t;
extern stbox_linelog_t stbox_linelog[2][512];
extern volatile unsigned stbox_linelog_frame;
#endif

#ifdef __cplusplus
}
#endif
#endif /* PISTORM_STBOX_H */
