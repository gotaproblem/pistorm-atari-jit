// SPDX-License-Identifier: MIT
//
// PSIMG host-side implementation. See psimg.h.

#include "platforms/atari/psimg/psimg.h"
#include "platforms/atari/psctrl/psctrl_tunables.h"   /* PS_INFO */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "third_party/stb/stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "third_party/stb/stb_image_resize2.h"

/* ---- GEM bit images (.IMG, and XIMG with its palette) ------------------
 *
 * stb_image reads PNG and JPEG; the Atari's own picture format is GEM's
 * .IMG, so it is decoded here into the same 24-bit RGB stb hands back.
 *
 * Header, big-endian words: version, header length in words (>= 8),
 * planes, pattern length (bytes), pixel width/height (microns - unused),
 * width in pixels, height in lines. An XIMG header follows with "XIMG",
 * a colour model word (0 = RGB) and 2^planes entries of three words,
 * 0..1000 each. Without one: 1 plane is black on white, 2/4/8 planes use
 * the ST's/VDI's standard colours.
 *
 * Each scan line holds plane 0's bytes, then plane 1's, ...; each plane
 * row is (width + 7) / 8 bytes, written as runs:
 *   00 00 FF n      the next scan line is repeated n times (vertical run)
 *   00 n  <pat>     n copies of a pattern-length pattern
 *   80 n  <n bytes> literal bytes
 *   b               (b & 7F) bytes of 00 (bit 7 clear) or FF (set)
 * Pixel value = bit k from plane k; it indexes the palette directly. */
static unsigned be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

struct gemimg {
  int w, h, planes, hdrwords, patlen;
  uint8_t pal[256][3];
};

static int gemimg_header(const uint8_t *d, size_t n, struct gemimg *g)
{
  if (n < 16)
    return -1;
  g->hdrwords = (int)be16(d + 2);
  g->planes = (int)be16(d + 4);
  g->patlen = (int)be16(d + 6);
  g->w = (int)be16(d + 12);
  g->h = (int)be16(d + 14);
  if (be16(d) > 3 || g->hdrwords < 8 || (size_t)g->hdrwords * 2 > n)
    return -1;
  if (g->planes < 1 || g->planes > 8 || g->patlen < 1 || g->patlen > 8)
    return -1;
  if (g->w < 1 || g->h < 1 || g->w > 8192 || g->h > 8192)
    return -1;

  const int ncol = 1 << g->planes;
  /* no XIMG palette: 1 plane black on white; otherwise the ST's colours by
   * pixel value (0 white ... the last one black), greys past 16 */
  static const uint8_t st16[16][3] = {
    {255,255,255},{255,0,0},{0,255,0},{255,255,0},{0,0,255},{255,0,255},
    {0,255,255},{170,170,170},{85,85,85},{255,85,85},{85,255,85},
    {255,255,85},{85,85,255},{255,85,255},{85,255,255},{0,0,0}
  };
  for (int i = 0; i < 256; i++) {
    if (i < 16)
      memcpy(g->pal[i], st16[i], 3);
    else
      memset(g->pal[i], 255 - i, 3);
  }
  memset(g->pal[ncol - 1], 0, 3);                   /* the last is black */
  if (g->planes == 1)
    memset(g->pal[0], 255, 3);

  /* XIMG: words 8.. "XIMG", model 0, then ncol x (r, g, b) in 0..1000 */
  if (g->hdrwords >= 11 + 3 * ncol && !memcmp(d + 16, "XIMG", 4) && be16(d + 20) == 0) {
    const uint8_t *p = d + 22;
    for (int i = 0; i < ncol; i++, p += 6)
      for (int c = 0; c < 3; c++) {
        unsigned v = be16(p + 2 * c);
        g->pal[i][c] = (uint8_t)((v > 1000 ? 1000 : v) * 255 / 1000);
      }
  }
  return 0;
}

/* -> malloc'd w*h*3 RGB, or NULL */
static unsigned char *gemimg_decode(const uint8_t *d, size_t n, int *ow, int *oh)
{
  struct gemimg g;
  if (gemimg_header(d, n, &g) != 0)
    return NULL;
  const int rowb = (g.w + 7) / 8, lineb = rowb * g.planes;
  uint8_t *line = (uint8_t *)calloc((size_t)lineb, 1);
  unsigned char *rgb = (unsigned char *)malloc((size_t)g.w * g.h * 3);
  if (!line || !rgb) { free(line); free(rgb); return NULL; }

  size_t pos = (size_t)g.hdrwords * 2;
  int y = 0;
  while (y < g.h) {
    int rep = 1;
    if (pos + 4 <= n && d[pos] == 0 && d[pos + 1] == 0 && d[pos + 2] == 0xFF) {
      rep = d[pos + 3];
      pos += 4;
    }
    /* one scan line, every plane */
    int o = 0;
    while (o < lineb) {
      if (pos >= n) goto bad;
      uint8_t b = d[pos++];
      if (b == 0x00) {                                  /* pattern run */
        if (pos >= n) goto bad;
        int cnt = d[pos++];
        if (pos + (size_t)g.patlen > n) goto bad;
        for (int k = 0; k < cnt; k++)
          for (int j = 0; j < g.patlen && o < lineb; j++)
            line[o++] = d[pos + j];
        pos += g.patlen;
      } else if (b == 0x80) {                           /* literal */
        if (pos >= n) goto bad;
        int cnt = d[pos++];
        if (pos + (size_t)cnt > n) goto bad;
        for (int k = 0; k < cnt && o < lineb; k++)
          line[o++] = d[pos + k];
        pos += cnt;
      } else {                                          /* solid run */
        const uint8_t v = (b & 0x80) ? 0xFF : 0x00;
        for (int k = 0; k < (b & 0x7F) && o < lineb; k++)
          line[o++] = v;
      }
    }
    for (; rep > 0 && y < g.h; rep--, y++) {
      unsigned char *px = rgb + (size_t)y * g.w * 3;
      for (int x = 0; x < g.w; x++) {
        const int byte = x >> 3, bit = 7 - (x & 7);
        int v = 0;
        for (int pl = 0; pl < g.planes; pl++)
          v |= ((line[pl * rowb + byte] >> bit) & 1) << pl;
        memcpy(px + 3 * x, g.pal[v], 3);
      }
    }
  }
  free(line);
  *ow = g.w;
  *oh = g.h;
  return rgb;
bad:
  free(line);
  free(rgb);
  return NULL;
}

static int is_img_name(const char *path)
{
  const char *dot = strrchr(path, '.');
  return dot && !strcasecmp(dot, ".img");
}

static uint8_t *read_file(const char *path, size_t *len)
{
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  uint8_t *b = NULL;
  if (fseek(f, 0, SEEK_END) == 0) {
    long l = ftell(f);
    if (l > 0 && l < (64L << 20) && fseek(f, 0, SEEK_SET) == 0 &&
        (b = (uint8_t *)malloc((size_t)l)) != NULL &&
        fread(b, 1, (size_t)l, f) != (size_t)l) {
      free(b);
      b = NULL;
    }
    if (b)
      *len = (size_t)l;
  }
  fclose(f);
  return b;
}

int psimg_probe(const char *host_path, int *w, int *h)
{
  int comp;

  if (is_img_name(host_path)) {
    uint8_t hd[16];
    struct gemimg g;
    FILE *f = fopen(host_path, "rb");
    size_t n = f ? fread(hd, 1, sizeof hd, f) : 0;
    if (f)
      fclose(f);
    /* the XIMG palette lies past these 16 bytes; only the size matters */
    if (n == sizeof hd) {
      uint8_t tmp[16];
      memcpy(tmp, hd, 16);
      tmp[2] = 0; tmp[3] = 8;                   /* header length: just these */
      if (gemimg_header(tmp, 16, &g) == 0) {
        *w = g.w;
        *h = g.h;
        return 0;
      }
    }
    return -1;
  }
  if (!stbi_info(host_path, w, h, &comp))
    return -1;

  return 0;
}

/* Everything after the decode is the same whether the pixels came from a
 * file or from memory: scale into a dw x dh box, then convert to the guest
 * pixel format. Takes ownership of src (frees it). */
static int psimg_finish(unsigned char *src, int sw, int sh, int dw, int dh,
                        int bpp, int mode, uint8_t **out, size_t *out_len)
{
  unsigned char *rgb;
  uint8_t *dst;
  size_t npix, len, i;
  int bw, bh, ox, oy;

  /* target box inside dw x dh */

  if (mode == PSIMG_MODE_FIT) {
    /* preserve aspect ratio, letterbox with black */
    double sx = (double)dw / (double)sw;
    double sy = (double)dh / (double)sh;
    double s = (sx < sy) ? sx : sy;

    bw = (int)((double)sw * s + 0.5);
    bh = (int)((double)sh * s + 0.5);
    if (bw < 1) bw = 1;
    if (bw > dw) bw = dw;
    if (bh < 1) bh = 1;
    if (bh > dh) bh = dh;
    ox = (dw - bw) / 2;
    oy = (dh - bh) / 2;
  } else {
    bw = dw;
    bh = dh;
    ox = 0;
    oy = 0;
  }

  rgb = (unsigned char *)calloc((size_t)dw * (size_t)dh, 3);
  if (!rgb) {
    stbi_image_free(src);
    return -1;
  }

  if (!stbir_resize_uint8_srgb(src, sw, sh, 0,
                               rgb + ((size_t)oy * (size_t)dw + (size_t)ox) * 3,
                               bw, bh, dw * 3, STBIR_RGB)) {
    stbi_image_free(src);
    free(rgb);
    return -1;
  }

  stbi_image_free(src);

  /* convert to guest pixel bytes */

  npix = (size_t)dw * (size_t)dh;
  len = npix * (bpp / 8);
  dst = (uint8_t *)malloc(len);
  if (!dst) {
    free(rgb);
    return -1;
  }

  if (bpp == 32) {
    /* fVDI 32bpp: 00 RR GG BB, big-endian in guest memory */
    for (i = 0; i < npix; i++) {
      dst[i * 4 + 0] = 0;
      dst[i * 4 + 1] = rgb[i * 3 + 0];
      dst[i * 4 + 2] = rgb[i * 3 + 1];
      dst[i * 4 + 3] = rgb[i * 3 + 2];
    }
  } else {
    /* fVDI 16bpp: big-endian RGB565 */
    for (i = 0; i < npix; i++) {
      unsigned r = rgb[i * 3 + 0];
      unsigned g = rgb[i * 3 + 1];
      unsigned b = rgb[i * 3 + 2];
      unsigned p = ((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3);

      dst[i * 2 + 0] = (uint8_t)(p >> 8);
      dst[i * 2 + 1] = (uint8_t)(p & 0xFF);
    }
  }

  free(rgb);

  *out = dst;
  *out_len = len;
  return 0;
}

int psimg_load_scaled(const char *host_path, int dw, int dh, int bpp,
                      int mode, uint8_t **out, size_t *out_len)
{
  int sw, sh, comp;
  unsigned char *src;

  if (dw <= 0 || dh <= 0 || dw > 8192 || dh > 8192)
    return -1;
  if (bpp != 16 && bpp != 32)
    return -1;

  if (is_img_name(host_path)) {
    size_t n = 0;
    uint8_t *file = read_file(host_path, &n);
    src = file ? gemimg_decode(file, n, &sw, &sh) : NULL;
    free(file);
    if (!src) {
      PS_INFO("[PSIMG] cannot decode %s: not a GEM .IMG this reader knows "
              "(1-8 planes)\n", host_path);
      return -1;
    }
    return psimg_finish(src, sw, sh, dw, dh, bpp, mode, out, out_len);
  }
  src = stbi_load(host_path, &sw, &sh, &comp, 3);
  if (!src) {
    /* the guest probes candidate names (a .P before the .PNG), so a miss
     * is normal traffic - the caller gets the error code either way */
    PS_INFO("[PSIMG] cannot decode %s: %s\n", host_path, stbi_failure_reason());
    return -1;
  }
  return psimg_finish(src, sw, sh, dw, dh, bpp, mode, out, out_len);
}

int psimg_load_scaled_mem(const uint8_t *data, size_t len, int dw, int dh,
                          int bpp, int mode, uint8_t **out, size_t *out_len)
{
  int sw, sh, comp;
  unsigned char *src;

  if (!data || len == 0)
    return -1;
  if (dw <= 0 || dh <= 0 || dw > 8192 || dh > 8192)
    return -1;
  if (bpp != 16 && bpp != 32)
    return -1;

  src = stbi_load_from_memory(data, (int)len, &sw, &sh, &comp, 3);
  if (!src) {
    printf("[PSIMG] cannot decode embedded image: %s\n", stbi_failure_reason());
    return -1;
  }
  return psimg_finish(src, sw, sh, dw, dh, bpp, mode, out, out_len);
}

void psimg_free(uint8_t *buf)
{
  free(buf);
}
