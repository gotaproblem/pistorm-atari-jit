/*
 * dmasnd_hdmi.c — STE DMA sound -> HDMI via SDL3 audio.
 *
 * Built as C. Compile with -DPISTORM_REAL_SDL3 and `pkg-config sdl3 --cflags`
 * (so include/SDL3/SDL.h forwards to the real SDL3 header), link with
 * `pkg-config sdl3 --libs`.
 *
 * Only the audio subsystem is used (SDL_INIT_AUDIO) - no SDL video, the DRM
 * display path is untouched. SDL owns one output device and does the format /
 * rate conversion, so we just hand it the raw signed-8-bit STE samples at the
 * current STE rate and it plays them on the HDMI sink. This replaces the whole
 * hand-rolled ALSA ring / resample / drift / mixer machinery.
 *
 * Capture side (dmasnd_capture.c) is unchanged: it calls dmasnd_set_mode() when
 * the ST changes DMA rate/stereo, then dmasnd_write_bytes() with the samples.
 */

#include <SDL3/SDL.h>
#include <mpg123.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "platforms/atari/psctrl/psctrl_tunables.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>

#include <math.h>

#include "dmasnd.h"
#include "ym2149.h"
#include "../avrecord.h"

/* One SDL audio stream carrying the STE sound. src format is set to match the
 * current STE mode (signed 8-bit, mono/stereo, STE rate); SDL converts to the
 * device format. */
static SDL_AudioDeviceID g_dev = 0;      /* opened plain so we can bind >1 stream */
static SDL_AudioSpec     g_devspec;      /* actual device format (stream dst)     */
static SDL_AudioStream *g_ste = NULL;
static atomic_uint  cur_rate   = 0;
static atomic_int   cur_stereo = -1;

/* MP3 host-offload: a second stream bound to the same device, decoded
 * IN-PROCESS with libmpg123 inside the SDL get-callback, auto-mixed by SDL3
 * with the STE stream. No subprocess, no pipes - nothing to starve or wire. */
static SDL_AudioStream *g_mp3 = NULL;
static mpg123_handle   *g_mh  = NULL;
static atomic_int       mp3_on = 0;
static atomic_int       mp3_paused = 0;
static long             mp3_rate_hz = 0;    /* track sample rate (frames/s)   */
static long             mp3_len_s = 0;      /* track length in seconds        */
static char             mp3_meta[3][128];   /* 0=title 1=artist 2=album       */

/* Stream facts and the cover image, captured once at open so the GEM app can
 * read them lock-free afterwards - same rule as mp3_meta. */
static long             mp3_bitrate = 0;    /* kbps                           */
static long             mp3_channels = 0;
static long             mp3_layer = 0;
static long             mp3_vbr = 0;        /* 1 = VBR or ABR                 */
static unsigned char   *mp3_art = NULL;     /* ID3 APIC bytes, as stored      */
static long             mp3_art_len = 0;
static atomic_int       mp3_gain = 100;     /* percent, applied on the way out */

/* ---------------------------------------------------- lifecycle --------- */

static void SDLCALL dmasnd_postmix(void *ud, const SDL_AudioSpec *spec,
                                   float *buffer, int buflen);

/* libasound prints "snd_pcm_recover: underrun occurred" straight to stderr
 * (bypassing SDL's log system entirely), which floods the console thousands
 * of times under heavy guest load (DOSBox). Install a silent error handler.
 * libasound is loaded dynamically by SDL, so resolve the setter at runtime -
 * no link dependency on -lasound. */
static void alsa_quiet_handler(const char *file, int line, const char *func,
                               int err, const char *fmt, ...)
{
    (void)file; (void)line; (void)func; (void)err; (void)fmt;
}

static void alsa_silence_errors(void)
{
    typedef void (*alsa_err_h)(const char *, int, const char *, int, const char *, ...);
    typedef int (*set_h)(alsa_err_h);
    void *h = dlopen("libasound.so.2", RTLD_LAZY | RTLD_GLOBAL);
    if (!h)
        return;
    set_h set = (set_h)dlsym(h, "snd_lib_error_set_handler");
    if (set)
        set(alsa_quiet_handler);
    /* keep the handle open: the handler must outlive us anyway */
}

/* Which ALSA device to play on. ALSA's "default" is whatever the user's
 * .asoundrc or the system says - and run under sudo that may not be the
 * screen's HDMI port: a tester's Pi (20 Dec 2026) failed with "Unknown
 * error 524", which is the vc4 HDMI port with nothing on it (vc4hdmi1;
 * the TV was on HDMI 0). So:
 *   PISTORM_AUDIO_DEV=<alsa name>  only that device (e.g. sysdefault:CARD=vc4hdmi0)
 *   otherwise each HDMI port that has a screen connected first
 *   (/sys/class/drm/card*-HDMI-A-<n> status, n-1 = vc4hdmi card index),
 *   then "default", then the headphone jack. "default" is not first:
 *   under sudo HOME is /root, so a user's ~/.asoundrc is not read and
 *   ALSA's default is card 0 - on a Pi 4 the headphone jack, which opens
 *   fine and plays to nothing (the same tester, 20 Dec 2026).
 * The device opened is printed. Names go to SDL through its ALSA default
 * device hint, which it reads at each open. */
static SDL_AudioDeviceID try_playback(const char *name, const SDL_AudioSpec *want,
                                      const char *why)
{
    SDL_SetHint(SDL_HINT_AUDIO_ALSA_DEFAULT_PLAYBACK_DEVICE, name);
    SDL_AudioDeviceID d = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, want);
    if (d)
        fprintf(stderr, "[dmasnd] playing on ALSA '%s'%s\n", name, why);
    else
        fprintf(stderr, "[dmasnd] ALSA '%s' would not open: %s\n", name, SDL_GetError());
    return d;
}

static int hdmi_connected(int port)          /* port 1 or 2 */
{
    char path[96], st[16];
    for (int card = 0; card < 4; card++) {
        snprintf(path, sizeof path, "/sys/class/drm/card%d-HDMI-A-%d/status", card, port);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        const int ok = fgets(st, sizeof st, f) && !strncmp(st, "connected", 9);
        fclose(f);
        return ok;
    }
    return 0;
}

static SDL_AudioDeviceID open_playback(const SDL_AudioSpec *want)
{
    const char *force = getenv("PISTORM_AUDIO_DEV");
    if (force && *force)
        return try_playback(force, want, " (PISTORM_AUDIO_DEV)");
    SDL_AudioDeviceID d = 0;
    for (int port = 1; port <= 2 && !d; port++) {
        if (!hdmi_connected(port))
            continue;
        char name[48];
        snprintf(name, sizeof name, "sysdefault:CARD=vc4hdmi%d", port - 1);
        d = try_playback(name, want, " (the HDMI port with a screen on it)");
    }
    if (!d)
        d = try_playback("default", want, "");
    if (!d)
        d = try_playback("sysdefault:CARD=Headphones", want, " (the headphone jack)");
    return d;
}

int dmasnd_init(const char *device)
{
    (void)device;
    /* Go straight to the ALSA backend: running as root there is no PipeWire
     * session, so SDL's PipeWire probe just spams pw.conf warnings before
     * falling back to ALSA anyway. Overridable via SDL_AUDIO_DRIVER env. */
    if (!getenv("SDL_AUDIO_DRIVER"))
        SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "alsa");
    /* And silence SDL's chatty audio-category log (it reports the ALSA period
     * geometry at ERROR level even when everything is fine). */
    SDL_SetLogPriority(SDL_LOG_CATEGORY_AUDIO, SDL_LOG_PRIORITY_CRITICAL);
    alsa_silence_errors();
    /* Deeper device buffer (task: underruns under heavy JIT load, e.g.
     * DOSBox): default 2048 frames (~43ms at 48k) instead of SDL's 1024, so
     * a late audio-thread wakeup no longer drains the device. Latency cost
     * is inaudible for this use. PISTORM_AUDIO_FRAMES overrides (512-8192). */
    {
        /* SDL reads this at device open, so it is a boot-class setting
         * however it is spelled - the accessory says "restart". */
        int n = pst_audio_frames;
        char buf[16];

        if (n < 512 || n > 8192) n = 2048;
        snprintf(buf, sizeof(buf), "%d", n);
        SDL_SetHint("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", buf);
    }
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        fprintf(stderr, "[dmasnd] SDL_Init(AUDIO) failed: %s\n", SDL_GetError());
        return -1;
    }
    /* Open the device "plain" (not OpenAudioDeviceStream) so we can bind both
     * the STE stream and, later, the MP3 stream to it and let SDL3 mix them. */
    SDL_AudioSpec want;
    want.format   = SDL_AUDIO_S16LE;
    want.channels = 2;
    want.freq     = 48000;
    g_dev = open_playback(&want);
    if (!g_dev)
        return -1;
    if (!SDL_GetAudioDeviceFormat(g_dev, &g_devspec, NULL)) {
        g_devspec.format = SDL_AUDIO_S16LE; g_devspec.channels = 2; g_devspec.freq = 48000;
    }
    /* STE stream: signed 8-bit at the STE rate (updated by dmasnd_set_mode). */
    SDL_AudioSpec ste_src;
    ste_src.format   = SDL_AUDIO_S8;
    ste_src.channels = 2;
    ste_src.freq     = 25033;
    g_ste = SDL_CreateAudioStream(&ste_src, &g_devspec);
    if (!g_ste || !SDL_BindAudioStream(g_dev, g_ste)) {
        fprintf(stderr, "[dmasnd] STE stream bind failed: %s\n", SDL_GetError());
        return -1;
    }
    SDL_ResumeAudioDevice(g_dev);
    SDL_SetAudioPostmixCallback(g_dev, dmasnd_postmix, NULL);
    PS_INFO("[dmasnd] SDL3 audio ready\n");
    return 0;
}

/* Final-mix tap: SDL hands us the mixed float output (STE + MP3, exactly what
 * is heard) right before the device. Used by the A/V screen recorder. */
static void SDLCALL dmasnd_postmix(void *ud, const SDL_AudioSpec *spec,
                                   float *buffer, int buflen)
{
    (void)ud; (void)spec;
    if (avrecord_active())
        avrecord_audio_push_f32(buffer, buflen / (int)sizeof(float));
}

/* ------------------------------------------------------- LMC1992 -------- *
 * The STE routes YM2149 and DMA sound through an LMC1992 volume/tone chip,
 * programmed over the Microwire interface at $FF8922/$FF8924. The real chip
 * still does its job for the shifter/monitor audio path; this shadows the
 * same commands onto the HDMI streams so both outputs track the guest's
 * volume - otherwise game fade-outs, volume settings and mutes are simply
 * inaudible on HDMI while the real output obeys them.
 *
 * Command word (11 bits): 10 CCC DDDDDD
 *   CCC = 0  mixing   (bits 1-0: 01/10 route YM, 00/11 DMA only)
 *         1  bass     ) tone controls - NOT modelled here: they need real
 *         2  treble   ) filtering, and only shape the sound rather than
 *                       gate it, so the HDMI copy just stays flat
 *         3  master volume  (0-63, 2 dB steps, 0 = -80 dB, >=40 = 0 dB)
 *         4  right volume   (0-31, 2 dB steps, 0 = -40 dB, >=20 = 0 dB)
 *         5  left volume
 *
 * Defaults are deliberately WIDE OPEN rather than the chip's real power-on
 * state (which is near-muted and relies on TOS to open it up). This shadow
 * must fail open: if we ever miss the guest's setup writes, the worst case
 * is HDMI ignoring a volume change, not HDMI going silent.
 * PISTORM_LMC=0 disables the shadow entirely. */
#define LMC_MASTER_MAX 40
#define LMC_LR_MAX     20
static int lmc_master = LMC_MASTER_MAX;
static int lmc_left   = LMC_LR_MAX;
static int lmc_right  = LMC_LR_MAX;
static int lmc_mixing = 1;              /* 1 = DMA + YM (what TOS programs) */

static int lmc_enabled(void)
{
    return pst_lmc;                 /* live; see psctrl_tunables.h */
}

static float lmc_gain_db(float db) { return powf(10.0f, db / 20.0f); }

static float lmc_master_gain(int idx)
{
    if (idx >= LMC_MASTER_MAX) return 1.0f;
    if (idx < 0) idx = 0;
    return lmc_gain_db(-80.0f + 2.0f * (float)idx);
}

static float lmc_lr_gain(int idx)
{
    if (idx >= LMC_LR_MAX) return 1.0f;
    if (idx < 0) idx = 0;
    return lmc_gain_db(-40.0f + 2.0f * (float)idx);
}

static void lmc_apply(void)
{
    /* SDL stream gain is scalar, so left/right are folded to their mean.
     * Software almost always sets them equal; true L/R balance would need
     * per-channel scaling in the postmix. */
    float g = lmc_master_gain(lmc_master) *
              0.5f * (lmc_lr_gain(lmc_left) + lmc_lr_gain(lmc_right));

    if (g_ste)
        SDL_SetAudioStreamGain(g_ste, g);
    /* mixing 01 = YM full range, 10 = YM via low-pass (audible either way;
     * we don't model the filter). 00/11 leave the YM input unrouted. */
    ym2149_set_gain((lmc_mixing == 1 || lmc_mixing == 2) ? g : 0.0f);
    /* NOTE: the MP3 stream is deliberately untouched - it is a host-side
     * player, not something the guest's volume chip is wired to. */
}

void dmasnd_lmc_reset(void)
{
    lmc_master = LMC_MASTER_MAX;
    lmc_left = lmc_right = LMC_LR_MAX;
    lmc_mixing = 1;
    lmc_apply();
}

void dmasnd_microwire_write(uint16_t data)
{
    if (!lmc_enabled())
        return;
    if (((data >> 9) & 0x3) != 0x2)     /* not addressed to the LMC1992 */
        return;

    switch ((data >> 6) & 0x7) {
        case 0: lmc_mixing = data & 0x3;  break;
        case 3: lmc_master = data & 0x3F; break;
        case 4: lmc_right  = data & 0x1F; break;
        case 5: lmc_left   = data & 0x1F; break;
        default: return;                  /* bass/treble: not modelled */
    }
    lmc_apply();
}

/* Device format accessors for the recorder's ffmpeg arguments. */
int dmasnd_out_freq(void)     { return g_devspec.freq; }
int dmasnd_out_channels(void) { return g_devspec.channels; }

/* Device id for other audio sources (ym2149.c) to bind their own stream to.
 * SDL_AudioDeviceID is a Uint32, so a plain unsigned keeps SDL types out of
 * dmasnd.h. 0 until dmasnd_init() has opened the device. */
unsigned dmasnd_device_id(void) { return (unsigned)g_dev; }

void dmasnd_ext_close(void);
void dmasnd_close(void)
{
    dmasnd_mp3_stop();
    dmasnd_ext_close();
    if (g_ste) { SDL_DestroyAudioStream(g_ste); g_ste = NULL; }
    if (g_dev) { SDL_CloseAudioDevice(g_dev); g_dev = 0; }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

/* ---------------------------------------------------- producer API ------ */

void dmasnd_set_mode(unsigned rate_hz, int stereo)
{
    if (!g_ste || rate_hz == 0)
        return;
    if (rate_hz == atomic_load(&cur_rate) && stereo == atomic_load(&cur_stereo))
        return;
    atomic_store(&cur_rate, rate_hz);
    atomic_store(&cur_stereo, stereo);

    SDL_AudioSpec spec;
    spec.format   = SDL_AUDIO_S8;
    spec.channels = stereo ? 2 : 1;
    spec.freq     = (int)rate_hz;
    SDL_SetAudioStreamFormat(g_ste, &spec, NULL);   /* NULL dst = keep device fmt */
}

/* The STE stream is unbounded: SDL3 grows it for as long as data is put.
 * Real-time capture can never legitimately run more than a fraction of a
 * second ahead of the device (the consumer pre-roll is ~0.5 s), so anything
 * beyond DMASND_QUEUE_MAX_S seconds is a producer gone wrong - and before
 * this cap it was an emulator killed by the kernel: DOSBox (SDL 1.2 MiNT
 * audio) drove the capture at ~32 MB/s into this stream, 1.5 GB in under a
 * minute, OOM, exit 137 with nothing on the console. Over the cap the new
 * data is dropped (audible as a gap, not a dead machine) and the first
 * overflow is reported once, with what the producer was doing.
 *
 * The test is on what is ALREADY queued, not queued + this write. One DMA
 * frame is captured whole at its boundary, and a frame can be far longer
 * than the cap: FastBobs loops its 345 KB soundtrack as ONE repeat frame
 * (14 s at 25 kHz mono). With "queued + n > cap" the first loop went in
 * (queue empty) and the second was dropped at its boundary with 941 bytes
 * still queued - sound stopped after one pass. A producer that is really
 * running ahead still trips this: its queue grows past the cap, and the
 * most it can hold is the cap plus one frame (MAX_FRAME, 1 MB). */
#define DMASND_QUEUE_MAX_S 2u

static atomic_uint g_drops;          /* writes dropped at the cap */

void dmasnd_write_bytes(const void *src, unsigned n)
{
    if (!g_ste || !src || n == 0)
        return;

    unsigned rate = atomic_load(&cur_rate);
    int      st   = atomic_load(&cur_stereo);
    unsigned bps  = (rate ? rate : 50066u) * (st == 0 ? 1u : 2u);  /* S8 */
    unsigned cap  = bps * DMASND_QUEUE_MAX_S;
    int      q    = SDL_GetAudioStreamQueued(g_ste);

    if (q > 0 && (unsigned)q > cap) {
        unsigned d = atomic_fetch_add(&g_drops, 1u);
        if (d == 0 || (d & 0xFFFFu) == 0)
            fprintf(stderr, "[dmasnd] STE stream overflow: %d bytes queued "
                    "(cap %u = %us at %u Hz %s), dropping a %u-byte write "
                    "- the producer is running ahead of real time "
                    "(drops so far %u)\n",
                    q, cap, DMASND_QUEUE_MAX_S, rate,
                    st == 0 ? "mono" : "stereo", n, d + 1u);
        return;
    }
    SDL_PutAudioStreamData(g_ste, src, (int)n);
}

unsigned dmasnd_ring_used(void)
{
    return g_ste ? (unsigned)SDL_GetAudioStreamQueued(g_ste) : 0;
}

/* dropped writes at the queue cap (was a constant 0: there was no ring
 * to overrun, only an unbounded SDL stream) */
unsigned dmasnd_xruns(void) { return atomic_load(&g_drops); }

void dmasnd_note_frame_len(unsigned bytes) { (void)bytes; }

void dmasnd_output_reset(void)
{
    if (g_ste)
        SDL_ClearAudioStream(g_ste);
    atomic_store(&cur_rate, 0);
    atomic_store(&cur_stereo, -1);
}

/* ---------------------------------------------------- MP3 (SDL3 mix) ---- */
/* Two SDL3 streams on one device: STE sound + MP3; SDL mixes. The MP3 is
 * decoded IN-PROCESS by libmpg123 inside SDL's get-callback - the subprocess
 * approach (ffmpeg + pipes) was abandoned because children spawned from the
 * emulator's CPU thread inherit its core-2 pinning and SCHED_FIFO class and
 * starve behind the JIT loop (state R, ~0.5% CPU, zero output). In-process
 * decode has no scheduling, no pipes, no external binary: the SDL audio thread
 * decodes ~21ms of MP3 per callback (sub-millisecond of CPU) straight from the
 * file. */

static void SDLCALL mp3_feed_cb(void *ud, SDL_AudioStream *stream,
                                int additional, int total)
{
    (void)ud; (void)total;
    if (!g_mh || additional <= 0)
        return;
    if (atomic_load(&mp3_paused))
        return;                         /* paused: decode nothing, hold position */
    static int announced = 0;
    unsigned char buf[16384];
    int need = additional;
    while (need > 0) {
        size_t want = need < (int)sizeof(buf) ? (size_t)need : sizeof(buf);
        size_t done = 0;
        int rc = mpg123_read(g_mh, buf, want, &done);
        if (done > 0) {
            int g = atomic_load(&mp3_gain);
            if (!announced) { announced = 1;
                fprintf(stderr, "[NF] MP3: decoding (first %zu bytes)\n", done); }
            if (g != 100) {
                int16_t *sm = (int16_t *)buf;
                size_t n = done / sizeof(int16_t), k;
                for (k = 0; k < n; k++)
                    sm[k] = (int16_t)((int32_t)sm[k] * g / 100);
            }
            SDL_PutAudioStreamData(stream, buf, (int)done);
            need -= (int)done;
        }
        if (rc == MPG123_DONE) {            /* track finished */
            atomic_store(&mp3_on, 0);
            return;
        }
        if (rc != MPG123_OK && rc != MPG123_NEW_FORMAT && done == 0) {
            fprintf(stderr, "[NF] MP3 decode error: %s\n", mpg123_strerror(g_mh));
            atomic_store(&mp3_on, 0);
            return;
        }
    }
}

int dmasnd_mp3_active(void) { return atomic_load(&mp3_on); }

void dmasnd_mp3_stop(void)
{
    atomic_store(&mp3_on, 0);
    if (g_mp3) {
        /* Unbind first: takes the device lock, so no callback is running when
         * we tear down the decoder underneath it. */
        SDL_UnbindAudioStream(g_mp3);
        SDL_DestroyAudioStream(g_mp3);
        g_mp3 = NULL;
    }
    if (mp3_art) {
        free(mp3_art);
        mp3_art = NULL;
    }
    mp3_art_len = 0;
    mp3_bitrate = mp3_channels = mp3_layer = mp3_vbr = 0;
    if (g_mh) {
        mpg123_close(g_mh);
        mpg123_delete(g_mh);
        g_mh = NULL;
    }
}

int dmasnd_mp3_play(const char *host_path)
{
    if (!host_path || !*host_path || !g_dev)
        return -1;
    dmasnd_mp3_stop();                          /* one track at a time */

    static int mpg_ready = 0;
    if (!mpg_ready) {
        mpg123_init();                          /* no-op on modern libmpg123 */
        mpg_ready = 1;
    }

    int err = 0;
    mpg123_handle *mh = mpg123_new(NULL, &err);
    if (!mh) {
        fprintf(stderr, "[NF] MP3 mpg123_new: %s\n", mpg123_plain_strerror(err));
        return -1;
    }
    /* ID3v2 APIC frames are not parsed unless this flag is set, and it has
     * to be set before the file is opened. */
    mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_PICTURE, 0.0);
    if (mpg123_open(mh, host_path) != MPG123_OK) {
        fprintf(stderr, "[NF] MP3 open '%s': %s\n", host_path, mpg123_strerror(mh));
        mpg123_delete(mh);
        return -1;
    }
    long rate = 0; int channels = 0, enc = 0;
    if (mpg123_getformat(mh, &rate, &channels, &enc) != MPG123_OK || rate <= 0) {
        fprintf(stderr, "[NF] MP3 format: %s\n", mpg123_strerror(mh));
        mpg123_close(mh); mpg123_delete(mh);
        return -1;
    }
    /* Lock the decoder's output to S16 at the track's native rate/channels;
     * SDL converts from there to the device format. */
    mpg123_format_none(mh);
    mpg123_format(mh, rate, channels, MPG123_ENC_SIGNED_16);

    /* Full scan for an accurate length, then grab ID3 metadata (v2 preferred,
     * v1 fallback, filename as last resort). Done here, before the stream is
     * bound, so the GEM app can read it lock-free afterwards. */
    mpg123_scan(mh);
    {
        off_t frames = mpg123_length(mh);
        mp3_rate_hz = rate;
        mp3_len_s = (frames > 0) ? (long)(frames / rate) : 0;

        mpg123_id3v1 *v1 = NULL; mpg123_id3v2 *v2 = NULL;
        memset(mp3_meta, 0, sizeof(mp3_meta));
        mpg123_id3(mh, &v1, &v2);
        if (v2 && v2->title  && v2->title->p  && v2->title->p[0])
            snprintf(mp3_meta[0], sizeof(mp3_meta[0]), "%s", v2->title->p);
        else if (v1 && v1->title[0])
            snprintf(mp3_meta[0], sizeof(mp3_meta[0]), "%.30s", v1->title);
        if (v2 && v2->artist && v2->artist->p && v2->artist->p[0])
            snprintf(mp3_meta[1], sizeof(mp3_meta[1]), "%s", v2->artist->p);
        else if (v1 && v1->artist[0])
            snprintf(mp3_meta[1], sizeof(mp3_meta[1]), "%.30s", v1->artist);
        if (v2 && v2->album  && v2->album->p  && v2->album->p[0])
            snprintf(mp3_meta[2], sizeof(mp3_meta[2]), "%s", v2->album->p);
        else if (v1 && v1->album[0])
            snprintf(mp3_meta[2], sizeof(mp3_meta[2]), "%.30s", v1->album);
        if (!mp3_meta[0][0]) {
            const char *b = strrchr(host_path, '/');
            snprintf(mp3_meta[0], sizeof(mp3_meta[0]), "%s", b ? b + 1 : host_path);
        }

        /* what the stream actually is */
        {
            struct mpg123_frameinfo fi;

            memset(&fi, 0, sizeof(fi));
            if (mpg123_info(mh, &fi) == MPG123_OK) {
                mp3_bitrate  = fi.bitrate;
                mp3_layer    = fi.layer;
                mp3_vbr      = (fi.vbr != MPG123_CBR) ? 1 : 0;
            } else {
                mp3_bitrate = mp3_layer = mp3_vbr = 0;
            }
            mp3_channels = channels;
        }

        /* the cover, kept as the encoded bytes - the Pi decodes it only if
         * the front-end actually asks for it */
        if (v2 && v2->pictures > 0 && v2->picture) {
            size_t pick = 0, i;

            for (i = 0; i < v2->pictures; i++)
                if (v2->picture[i].type == mpg123_id3_pic_front_cover) {
                    pick = i;
                    break;
                }
            if (v2->picture[pick].size > 0 && v2->picture[pick].data) {
                mp3_art = (unsigned char *)malloc(v2->picture[pick].size);
                if (mp3_art) {
                    memcpy(mp3_art, v2->picture[pick].data, v2->picture[pick].size);
                    mp3_art_len = (long)v2->picture[pick].size;
                }
            }
        }
    }

    SDL_AudioSpec src;
    src.format   = SDL_AUDIO_S16LE;
    src.channels = channels;
    src.freq     = (int)rate;
    g_mp3 = SDL_CreateAudioStream(&src, &g_devspec);
    if (!g_mp3) {
        fprintf(stderr, "[NF] MP3 CreateAudioStream: %s\n", SDL_GetError());
        mpg123_close(mh); mpg123_delete(mh);
        return -1;
    }
    g_mh = mh;                                   /* set before callback can run */
    SDL_SetAudioStreamGetCallback(g_mp3, mp3_feed_cb, NULL);
    if (!SDL_BindAudioStream(g_dev, g_mp3)) {
        fprintf(stderr, "[NF] MP3 BindAudioStream: %s\n", SDL_GetError());
        dmasnd_mp3_stop();
        return -1;
    }

    atomic_store(&mp3_paused, 0);
    atomic_store(&mp3_on, 1);
    fprintf(stderr, "[NF] MP3 play (%ldHz %dch): %s\n", rate, channels, host_path);
    return 0;
}

/* ---- transport controls (GEM app) --------------------------------------- */

void dmasnd_mp3_pause(int on)
{
    atomic_store(&mp3_paused, on ? 1 : 0);
}

int dmasnd_mp3_is_paused(void) { return atomic_load(&mp3_paused); }

long dmasnd_mp3_len_s(void) { return mp3_len_s; }

/* 0 = bitrate kbps, 1 = channels, 2 = layer, 3 = 1 if VBR/ABR. -1 if the
 * track did not say. Sample rate is deliberately not exposed. */
long dmasnd_mp3_info(int which)
{
    if (!atomic_load(&mp3_on) && !g_mh)
        return -1;
    switch (which) {
        case 0: return mp3_bitrate  ? mp3_bitrate  : -1;
        case 1: return mp3_channels ? mp3_channels : -1;
        case 2: return mp3_layer    ? mp3_layer    : -1;
        case 3: return mp3_vbr;
    }
    return -1;
}

/* The cover image exactly as ID3 stored it (JPEG or PNG). NULL if none. */
const void *dmasnd_mp3_art(long *len)
{
    if (len)
        *len = mp3_art_len;
    return mp3_art;
}

/*
 * How long a file is, without disturbing the track that is playing.
 * libmpg123 handles are independent, so this opens its own. Synchronous;
 * only ever called from the worker below - see dmasnd_mp3_filelen().
 */
static long filelen_sync(const char *host_path)
{
    static int ready = 0;
    mpg123_handle *mh;
    int err = 0, channels = 0, enc = 0;
    long rate = 0, secs = -1;

    if (!host_path || !*host_path)
        return -1;
    if (!ready) {
        mpg123_init();
        ready = 1;
    }
    mh = mpg123_new(NULL, &err);
    if (!mh)
        return -1;
    if (mpg123_open(mh, host_path) == MPG123_OK &&
        mpg123_getformat(mh, &rate, &channels, &enc) == MPG123_OK && rate > 0) {
        off_t frames;

        /* A Xing/Info header or a CBR file answers from the first frame;
         * only a VBR file with no header needs the whole thing read. This
         * runs inside the guest's event loop, one file per tick, so the
         * cheap path matters. */
        frames = mpg123_length(mh);
        if (frames > 0) {
            secs = (long)(frames / rate);
        } else {
            /* No Xing/Info header and libmpg123 would not estimate: the
             * only exact answer is mpg123_scan(), which reads the whole
             * file - on a share, seconds per file, and MP3GEM's list took
             * minutes to fill. Estimate from the file size and the first
             * frame's bit rate instead: exact for CBR, near enough for a
             * playlist column on VBR. */
            struct mpg123_frameinfo fi;
            struct stat st;

            secs = 0;
            if (mpg123_info(mh, &fi) == MPG123_OK && fi.bitrate > 0 &&
                stat(host_path, &st) == 0 && st.st_size > 0)
                secs = (long)((st.st_size * 8LL) / ((long long)fi.bitrate * 1000LL));
        }
        mpg123_close(mh);
    }
    mpg123_delete(mh);
    return secs;
}

/*
 * The asynchronous face of filelen_sync(), which is what the NatFeat uses.
 *
 * A NatFeat handler runs inline on the emulated CPU: for as long as it
 * takes, the 68k is stalled. mpg123_scan() on a five-minute VBR file is a
 * second or more, and a stall that long inside a trap took the guest's
 * timer interrupts down with it - MP3GEM's clock stopped, and only IKBD
 * traffic from moving the mouse nudged it along. So nothing here may
 * block. The guest asks, gets -2 (pending) straight away, and asks again
 * next tick; a worker thread does the reading and the answer is waiting
 * the next time round. A small cache means a folder is only read once.
 */
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>

#define FL_SLOTS 64
#define FL_PATH  528                        /* HOSTFS_HOST_PATH_MAX + 16 */

static struct {
    char path[FL_PATH];
    long secs;
    int  state;                         /* 0 free, 1 queued, 2 done */
    unsigned long age;
} fl[FL_SLOTS];
static pthread_mutex_t fl_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  fl_cv = PTHREAD_COND_INITIALIZER;
static pthread_t       fl_thr;
static int             fl_started = 0;
static unsigned long   fl_clock = 0;

static void *fl_worker(void *arg)
{
    (void)arg;

    /* Created on the JIT CPU thread (core 2, SCHED_FIFO 99) and inherits
     * both - it only ran when the JIT blocked. Escape, as avrecord does. */
    {
        cpu_set_t set; struct sched_param sp;
        long n = sysconf(_SC_NPROCESSORS_CONF), i;
        CPU_ZERO(&set);
        if (n < 1) n = 4;
        for (i = 0; i < n && i < CPU_SETSIZE; i++)
            if (i != 2 && !(n >= 4 && (i == 0 || i == 3)))
                CPU_SET((int)i, &set);
        if (CPU_COUNT(&set) == 0) CPU_SET(0, &set);
        sched_setaffinity(0, sizeof(set), &set);
        memset(&sp, 0, sizeof(sp));
        sched_setscheduler(0, SCHED_OTHER, &sp);
        setpriority(PRIO_PROCESS, 0, 10);
    }
    for (;;) {
        char path[FL_PATH];
        int i, pick = -1;
        long secs;

        pthread_mutex_lock(&fl_mx);
        for (;;) {
            for (i = 0; i < FL_SLOTS; i++)
                if (fl[i].state == 1) { pick = i; break; }
            if (pick >= 0)
                break;
            pthread_cond_wait(&fl_cv, &fl_mx);
        }
        strcpy(path, fl[pick].path);
        pthread_mutex_unlock(&fl_mx);

        secs = filelen_sync(path);          /* the slow part, no lock held */

        pthread_mutex_lock(&fl_mx);
        if (fl[pick].state == 1 && strcmp(fl[pick].path, path) == 0) {
            fl[pick].secs = secs;
            fl[pick].state = 2;
        }
        pthread_mutex_unlock(&fl_mx);
    }
    return NULL;
}

long dmasnd_mp3_filelen(const char *host_path)
{
    int i, slot = -1;
    long ret = -2;
    unsigned long oldest = ~0UL;

    if (!host_path || !*host_path)
        return -1;
    if (strlen(host_path) >= sizeof(fl[0].path))
        return -1;

    pthread_mutex_lock(&fl_mx);
    if (!fl_started) {
        /* Born free, not escaped later: a thread created with default
         * attributes starts on the creator's core (2) in its class (FIFO
         * 99) and cannot run even its first instruction until the JIT
         * thread blocks - which it does only for an interrupt, i.e. when
         * the mouse moves. Explicit attributes put it on a normal core in
         * the normal class from the start. */
        pthread_attr_t at;
        struct sched_param sp;
        cpu_set_t set;
        long n = sysconf(_SC_NPROCESSORS_CONF), i;

        pthread_attr_init(&at);
        pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&at, SCHED_OTHER);
        memset(&sp, 0, sizeof(sp));
        pthread_attr_setschedparam(&at, &sp);
        CPU_ZERO(&set);
        if (n < 1) n = 4;
        for (i = 0; i < n && i < CPU_SETSIZE; i++)
            if (i != 2 && !(n >= 4 && (i == 0 || i == 3)))
                CPU_SET((int)i, &set);
        if (CPU_COUNT(&set) == 0) CPU_SET(0, &set);
        pthread_attr_setaffinity_np(&at, sizeof(set), &set);
        if (pthread_create(&fl_thr, &at, fl_worker, NULL) == 0) {
            pthread_detach(fl_thr);
            fl_started = 1;
        } else {
            pthread_mutex_unlock(&fl_mx);
            return -1;
        }
    }
    fl_clock++;
    for (i = 0; i < FL_SLOTS; i++) {
        if (fl[i].state && strcmp(fl[i].path, host_path) == 0) {
            fl[i].age = fl_clock;
            ret = (fl[i].state == 2) ? fl[i].secs : -2;
            pthread_mutex_unlock(&fl_mx);
            return ret;
        }
        /* remember the best slot to evict: free first, then the oldest
         * finished one; never a queued one, the worker owns those */
        if (fl[i].state == 0) {
            if (slot < 0 || fl[slot].state != 0) { slot = i; oldest = 0; }
        } else if (fl[i].state == 2 && (slot < 0 || fl[slot].state != 0) &&
                   fl[i].age < oldest) {
            slot = i; oldest = fl[i].age;
        }
    }
    if (slot < 0) {                     /* everything queued: try later */
        pthread_mutex_unlock(&fl_mx);
        return -2;
    }
    strcpy(fl[slot].path, host_path);
    fl[slot].secs = 0;
    fl[slot].state = 1;
    fl[slot].age = fl_clock;
    pthread_cond_signal(&fl_cv);
    pthread_mutex_unlock(&fl_mx);
    return -2;
}

/* -1 queries. Applied in the decode callback, so it survives a track change
 * and costs nothing at 100. */
int dmasnd_mp3_volume(int percent)
{
    if (percent >= 0) {
        if (percent > 200)
            percent = 200;
        atomic_store(&mp3_gain, percent);
    }
    return atomic_load(&mp3_gain);
}

long dmasnd_mp3_pos_s(void)
{
    if (!g_mp3 || !g_mh || mp3_rate_hz <= 0)
        return -1;
    SDL_LockAudioStream(g_mp3);          /* serialize with the decode callback */
    off_t f = mpg123_tell(g_mh);
    SDL_UnlockAudioStream(g_mp3);
    return f >= 0 ? (long)(f / mp3_rate_hz) : -1;
}

void dmasnd_mp3_seek_rel(long delta_s)
{
    if (!g_mp3 || !g_mh || mp3_rate_hz <= 0)
        return;
    SDL_LockAudioStream(g_mp3);
    off_t cur = mpg123_tell(g_mh);
    off_t tgt = cur + (off_t)delta_s * mp3_rate_hz;
    if (tgt < 0) tgt = 0;
    mpg123_seek(g_mh, tgt, SEEK_SET);
    SDL_UnlockAudioStream(g_mp3);
    SDL_ClearAudioStream(g_mp3);         /* drop already-buffered PCM */
}

const char *dmasnd_mp3_meta(int which)
{
    if (which < 0 || which > 2)
        return "";
    return mp3_meta[which];
}

/* ---------------------------------------- external PCM: psdos (DOS) ---- *
 * psdos (platforms/atari/dos/psdos_client.c) produces int16 stereo at the
 * DOS machine's rate; its connector thread drains it here every 10 ms. One
 * more stream bound to the same device, mixed by SDL3 with the STE and MP3
 * streams. The device is brought up on first use when no Atari sound
 * hardware asked for it at boot (an ST config with no YM line still gets
 * DOS sound). Capped at DMASND_EXT_MAX_MS queued: past that the write is
 * dropped - a gap, never growth (the dmasnd-queue-cap lesson). */
#define DMASND_EXT_MAX_MS 150u

static SDL_AudioStream *g_ext = NULL;
static unsigned         g_ext_rate;
static atomic_uint      g_ext_drops;

int dmasnd_ext_open(unsigned rate_hz)
{
    if (rate_hz < 4000 || rate_hz > 192000)
        return -1;
    if (!g_dev && dmasnd_init(NULL) != 0)
        return -1;
    SDL_AudioSpec src;
    src.format   = SDL_AUDIO_S16LE;
    src.channels = 2;
    src.freq     = (int)rate_hz;
    if (g_ext) {
        if (rate_hz != g_ext_rate)
            SDL_SetAudioStreamFormat(g_ext, &src, NULL);
        g_ext_rate = rate_hz;
        return 0;
    }
    g_ext = SDL_CreateAudioStream(&src, &g_devspec);
    if (!g_ext || !SDL_BindAudioStream(g_dev, g_ext)) {
        fprintf(stderr, "[dmasnd] DOS stream bind failed: %s\n", SDL_GetError());
        if (g_ext) { SDL_DestroyAudioStream(g_ext); g_ext = NULL; }
        return -1;
    }
    g_ext_rate = rate_hz;
    PS_INFO("[dmasnd] DOS sound stream %u Hz\n", rate_hz);
    return 0;
}

void dmasnd_ext_write(const int16_t *pcm, unsigned frames)
{
    if (!g_ext || !pcm || !frames)
        return;
    unsigned cap = g_ext_rate * 4u * DMASND_EXT_MAX_MS / 1000u;   /* bytes */
    int q = SDL_GetAudioStreamQueued(g_ext);
    if (q > 0 && (unsigned)q + frames * 4u > cap) {
        atomic_fetch_add(&g_ext_drops, 1u);
        return;
    }
    SDL_PutAudioStreamData(g_ext, pcm, (int)(frames * 4u));
}

void dmasnd_ext_close(void)
{
    if (g_ext) {
        SDL_UnbindAudioStream(g_ext);
        SDL_DestroyAudioStream(g_ext);
        g_ext = NULL;
    }
    g_ext_rate = 0;
}

unsigned dmasnd_ext_drops(void) { return atomic_load(&g_ext_drops); }
