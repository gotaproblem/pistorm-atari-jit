/*
 * astos_zip.c - a .zip unpacked into a folder, for the file manager.
 *
 * Reads the central directory at the end of the file, then each entry:
 * stored (method 0) or deflated (method 8, zlib raw inflate). Encrypted
 * entries, ZIP64 and other methods are left out and counted. Names with
 * ".." or a leading "/" are refused, so nothing lands outside dest.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "astos_zip.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

#define ZIP_MAX_TOTAL (512ULL << 20)      /* unpacked, in all            */

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int zip_is(const char *path)
{
    uint8_t m[4];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int ok = pread(fd, m, 4, 0) == 4 && m[0] == 'P' && m[1] == 'K' && m[2] == 3 && m[3] == 4;
    close(fd);
    return ok;
}

static int mkdirs(const char *path)
{
    char b[PATH_MAX];
    snprintf(b, sizeof b, "%s", path);
    for (char *p = b + 1; *p; p++)
        if (*p == '/') {
            *p = '\0';
            mkdir(b, 0755);
            *p = '/';
        }
    return mkdir(b, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static int bad_name(const char *n)
{
    if (!*n || n[0] == '/' || n[0] == '\\') return 1;
    for (const char *p = n; *p; p++)
        if (p[0] == '.' && p[1] == '.' && (p == n || p[-1] == '/') && (!p[2] || p[2] == '/'))
            return 1;
    return 0;
}

static void dos_mtime(const char *path, uint16_t t, uint16_t d)
{
    struct tm tm = { 0 };
    tm.tm_year = ((d >> 9) & 0x7F) + 80;
    tm.tm_mon = ((d >> 5) & 0x0F) - 1;
    tm.tm_mday = d & 0x1F;
    tm.tm_hour = t >> 11;
    tm.tm_min = (t >> 5) & 0x3F;
    tm.tm_sec = (t & 0x1F) * 2;
    tm.tm_isdst = -1;
    if (!tm.tm_mday) return;
    struct timespec ts[2];
    ts[0].tv_sec = ts[1].tv_sec = mktime(&tm);
    ts[0].tv_nsec = ts[1].tv_nsec = 0;
    utimensat(AT_FDCWD, path, ts, 0);
}

int zip_extract(const char *zip, const char *dest, int *files, int *skipped,
                char *why, int why_len)
{
    *files = *skipped = 0;
    int fd = open(zip, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        snprintf(why, (size_t)why_len, "cannot open it");
        if (fd >= 0) close(fd);
        return -1;
    }
    /* the end-of-central-directory record, in the last 64K + 22 bytes */
    long tail = st.st_size < 65557 ? (long)st.st_size : 65557;
    uint8_t *t = malloc((size_t)tail);
    if (!t || pread(fd, t, (size_t)tail, st.st_size - tail) != tail) {
        free(t); close(fd);
        snprintf(why, (size_t)why_len, "cannot read it");
        return -1;
    }
    long e = -1;
    for (long i = tail - 22; i >= 0; i--)
        if (t[i] == 'P' && t[i + 1] == 'K' && t[i + 2] == 5 && t[i + 3] == 6) { e = i; break; }
    if (e < 0) {
        free(t); close(fd);
        snprintf(why, (size_t)why_len, "not a zip (no directory)");
        return -1;
    }
    uint32_t n = le16(t + e + 10), cd_size = le32(t + e + 12), cd_off = le32(t + e + 16);
    free(t);
    if (cd_off == 0xFFFFFFFF || (off_t)cd_off + cd_size > st.st_size) {
        close(fd);
        snprintf(why, (size_t)why_len, "ZIP64 or broken directory");
        return -1;
    }
    uint8_t *cd = malloc(cd_size ? cd_size : 1);
    if (!cd || pread(fd, cd, cd_size, cd_off) != (ssize_t)cd_size) {
        free(cd); close(fd);
        snprintf(why, (size_t)why_len, "cannot read its directory");
        return -1;
    }
    if (mkdirs(dest) != 0) {
        free(cd); close(fd);
        snprintf(why, (size_t)why_len, "cannot make %s", dest);
        return -1;
    }
    uint64_t total = 0;
    int bad = 0;
    uint32_t at = 0;
    for (uint32_t k = 0; k < n && !bad; k++) {
        if (at + 46 > cd_size || le32(cd + at) != 0x02014b50) { bad = 1; break; }
        const uint8_t *c = cd + at;
        uint16_t flags = le16(c + 8), method = le16(c + 10), mt = le16(c + 12), md = le16(c + 14);
        uint32_t csize = le32(c + 20), usize = le32(c + 24);
        uint16_t nlen = le16(c + 28), xlen = le16(c + 30), clen = le16(c + 32);
        uint32_t loff = le32(c + 42);
        char name[512];
        snprintf(name, sizeof name, "%.*s", nlen < 511 ? nlen : 511, (const char *)(c + 46));
        at += 46 + nlen + xlen + clen;
        for (char *p = name; *p; p++) if (*p == '\\') *p = '/';
        char out[PATH_MAX];
        if (bad_name(name)) { (*skipped)++; continue; }
        snprintf(out, sizeof out, "%s/%s", dest, name);
        size_t ol = strlen(out);
        if (ol && out[ol - 1] == '/') {                   /* a folder */
            out[ol - 1] = '\0';
            mkdirs(out);
            continue;
        }
        if ((flags & 1) || (method != 0 && method != 8) || csize == 0xFFFFFFFF ||
            usize == 0xFFFFFFFF || (total += usize) > ZIP_MAX_TOTAL) {
            (*skipped)++;
            continue;
        }
        char *sl = strrchr(out, '/');
        if (sl) { *sl = '\0'; mkdirs(out); *sl = '/'; }
        uint8_t lh[30];
        if (pread(fd, lh, 30, loff) != 30 || le32(lh) != 0x04034b50) { (*skipped)++; continue; }
        off_t data = (off_t)loff + 30 + le16(lh + 26) + le16(lh + 28);
        uint8_t *cbuf = malloc(csize ? csize : 1), *ubuf = malloc(usize ? usize : 1);
        int ok = cbuf && ubuf && pread(fd, cbuf, csize, data) == (ssize_t)csize;
        if (ok && method == 0)
            ok = csize == usize && (memcpy(ubuf, cbuf, usize), 1);
        else if (ok) {
            z_stream z;
            memset(&z, 0, sizeof z);
            ok = inflateInit2(&z, -MAX_WBITS) == Z_OK;
            if (ok) {
                z.next_in = cbuf; z.avail_in = csize;
                z.next_out = ubuf; z.avail_out = usize;
                int r = inflate(&z, Z_FINISH);
                ok = (r == Z_STREAM_END || (r == Z_OK && z.avail_out == 0)) && z.total_out == usize;
                inflateEnd(&z);
            }
        }
        if (ok) {
            int of = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            ok = of >= 0 && write(of, ubuf, usize) == (ssize_t)usize;
            if (of >= 0 && close(of) != 0) ok = 0;
        }
        free(cbuf); free(ubuf);
        if (ok) {
            dos_mtime(out, mt, md);
            (*files)++;
        } else {
            unlink(out);
            (*skipped)++;
        }
    }
    free(cd);
    close(fd);
    if (bad) {
        snprintf(why, (size_t)why_len, "its directory is broken");
        return -1;
    }
    return 0;
}
