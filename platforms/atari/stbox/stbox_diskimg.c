/* SPDX-License-Identifier: MIT
 *
 * stbox_diskimg.c - floppy images for the box ST: .ST is the raw layout
 * the FDC model wants; .MSA is decoded here (big-endian header, per-track
 * RLE with $E5 marker). Shared by APJ-OS's STBOX (stbox_host.c), stboxmetal
 * (stbox_metal.c) and the test harness; none of them depends on another.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <strings.h>
#include <dirent.h>

#include "stbox.h"

/* fopen with case-insensitive fallback: HOSTFS presents names to GEMDOS
 * case-insensitively, so the path the guest hands back may not match the
 * Linux filename's case exactly. If the literal open fails, scan the
 * directory for a case-insensitive match on the basename. */
static FILE *fopen_ci(const char *path, char *resolved, size_t rsz)
{
    FILE *f = fopen(path, "rb");
    if (f) { snprintf(resolved, rsz, "%s", path); return f; }

    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) return NULL;
    char dir[1024];
    size_t dl = (size_t)(slash - path);
    if (dl >= sizeof dir) return NULL;
    memcpy(dir, path, dl); dir[dl] = 0;
    const char *base = slash + 1;

    DIR *d = opendir(dir);
    if (!d) return NULL;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcasecmp(e->d_name, base)) {
            snprintf(resolved, rsz, "%s/%s", dir, e->d_name);
            f = fopen(resolved, "rb");
            break;
        }
    }
    closedir(d);
    return f;
}

uint8_t *stbox_disk_load(const char *path, uint32_t *out_size)
{
    char real[1200];
    FILE *f = fopen_ci(path, real, sizeof real);
    if (!f) { fprintf(stderr, "[DISK] %s: %s (case-insensitive scan "
                      "of the directory also found nothing)\n",
                      path, strerror(errno)); return NULL; }
    path = real;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 1024 || fsz > 2 * 1024 * 1024) {
        fprintf(stderr, "[DISK] %s: size %ld is not a floppy image "
                "(1 KB..2 MB)\n", path, fsz);
        fclose(f);
        return NULL;
    }
    uint8_t *raw = malloc((size_t)fsz);
    size_t got = raw ? fread(raw, 1, (size_t)fsz, f) : 0;
    if (!raw || got != (size_t)fsz) {
        fprintf(stderr, "[DISK] %s: short read (%zu of %ld)%s\n",
                path, got, fsz, raw ? "" : " (alloc failed)");
        fclose(f); free(raw); return NULL;
    }
    fclose(f);

    if (!(raw[0] == 0x0E && raw[1] == 0x0F)) {     /* plain .ST */
        *out_size = (uint32_t)fsz;
        return raw;
    }

    /* MSA */
    uint16_t spt    = (uint16_t)((raw[2] << 8) | raw[3]);
    uint16_t sides  = (uint16_t)(((raw[4] << 8) | raw[5]) + 1);
    uint16_t tstart = (uint16_t)((raw[6] << 8) | raw[7]);
    uint16_t tend   = (uint16_t)((raw[8] << 8) | raw[9]);
    uint32_t tlen   = 512u * spt;
    uint32_t total  = tlen * sides * (uint32_t)(tend - tstart + 1);
    if (!spt || spt > 12 || sides > 2 || tend < tstart || total > 2048u * 1024) {
        fprintf(stderr, "[DISK] %s: bad MSA header\n", path);
        free(raw); return NULL;
    }
    uint8_t *img = calloc(1, total);
    if (!img) { free(raw); return NULL; }
    uint32_t src = 10, dst = 0;
    for (uint32_t t = 0; t < (uint32_t)(tend - tstart + 1) * sides; t++) {
        if (src + 2 > (uint32_t)fsz) goto bad;
        uint32_t dlen = (uint32_t)((raw[src] << 8) | raw[src + 1]);
        src += 2;
        if (src + dlen > (uint32_t)fsz || dst + tlen > total) goto bad;
        if (dlen == tlen) {
            memcpy(img + dst, raw + src, tlen);
        } else {                                    /* RLE */
            uint32_t o = dst, e = src + dlen, i = src;
            while (i < e && o < dst + tlen) {
                uint8_t b = raw[i++];
                if (b != 0xE5) { img[o++] = b; continue; }
                if (i + 3 > e) goto bad;
                uint8_t v = raw[i];
                uint32_t n = (uint32_t)((raw[i + 1] << 8) | raw[i + 2]);
                i += 3;
                while (n-- && o < dst + tlen) img[o++] = v;
            }
        }
        src += dlen;
        dst += tlen;
    }
    free(raw);
    *out_size = total;
    return img;
bad:
    fprintf(stderr, "[DISK] %s: corrupt MSA data\n", path);
    free(raw); free(img);
    return NULL;
}
