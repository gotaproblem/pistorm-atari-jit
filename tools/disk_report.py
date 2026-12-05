#!/usr/bin/env python3
"""disk_report.py CFG SECTION... - what is on each hard disk image a build uses.

For every `hdd N:image` and `acsi N:image` line of the named psctrl.cfg
sections: the image's partition tables (DOS MBR and Atari AHDI, both read),
and for each partition its boot sector (BPB) and its root directory - the
files a desktop would show for that drive. Read only; nothing is written.

Paths follow the emulator's rules: disk_path from anywhere in the file
(the last wins), a bare image name under it, / or ~ as given.
"""
import os
import struct
import sys


def home():
    u = os.environ.get("SUDO_USER")
    if u:
        try:
            import pwd
            return pwd.getpwnam(u).pw_dir
        except KeyError:
            pass
    return os.path.expanduser("~")


def expand(p):
    if p == "~" or p.startswith("~/"):
        return home() + p[1:]
    return p


def load(cfg):
    secs, cur, disk_path = {}, "", ""
    for raw in open(cfg, errors="replace"):
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith("/"):
            continue
        if line.startswith("[") and "]" in line:
            cur = line[1:line.index("]")].strip().lower()
            secs.setdefault(cur, [])
            continue
        parts = line.split(None, 1)
        key, val = parts[0].lower(), (parts[1].strip() if len(parts) > 1 else "")
        if key == "disk_path":
            disk_path = val
        secs.setdefault(cur, []).append((key, val))
    return secs, disk_path


def resolve(base, f):
    f = f.strip()
    if f.startswith("~") or f.startswith("/") or not base:
        return expand(f)
    return os.path.join(expand(base), f)


class Img:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.size = os.path.getsize(path)
        s0 = self.raw(0, 512)
        # stored word-swapped (the other IDE byte order): 55AA reads AA55
        self.swap = len(s0) == 512 and s0[510:512] == b"\xaa\x55"

    def raw(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    def read(self, off, n):
        d = self.raw(off, n)
        if self.swap:
            b = bytearray(d)
            b[0::2], b[1::2] = d[1::2], d[0::2]
            d = bytes(b)
        return d


def name83(e):
    n = e[0:8].decode("latin-1").rstrip()
    x = e[8:11].decode("latin-1").rstrip()
    return n + ("." + x if x else "")


def partition(img, start, label):
    bs = img.read(start * 512, 512)
    if len(bs) < 512:
        print("    %s: boot sector beyond the end of the image" % label)
        return
    bps, spc, res, nf, nd, ns, media, spf = struct.unpack_from("<HBHBHHBH", bs, 11)
    big = struct.unpack_from("<I", bs, 32)[0]
    total = ns if ns else big
    print("    %s at sector %d: bytes/sector %d, sectors/cluster %d, reserved %d, FATs %d,"
          " root entries %d, sectors %d, media $%02X, sectors/FAT %d, boot sector ends %s"
          % (label, start, bps, spc, res, nf, nd, total, media, spf, bs[510:512].hex().upper()))
    if bps not in (512, 1024, 2048, 4096, 8192, 16384) or not spc or not nf or not nd:
        print("      no usable BPB here - a desktop would show this drive empty or unreadable")
        return
    root = start * 512 + (res + nf * spf) * bps
    data_start = res + nf * spf + (nd * 32 + bps - 1) // bps
    clusters = (total - data_start) // spc if total > data_start else 0
    print("      root directory at byte %d, data from logical sector %d, %d clusters (FAT%s)"
          % (root, data_start, clusters, "12" if clusters < 4085 else "16"))
    d = img.read(root, nd * 32)
    shown, used, deleted = 0, 0, 0
    for i in range(0, len(d) - 31, 32):
        e = d[i:i + 32]
        if e[0] == 0:
            break
        if e[0] == 0xE5:
            deleted += 1
            continue
        attr = e[11]
        if attr == 0x0F:                       # a long-name piece
            continue
        used += 1
        if shown < 25:
            kind = "label" if attr & 8 else "dir" if attr & 0x10 else "file"
            print("      %-12s %-5s %10d bytes, cluster %d, attr $%02X"
                  % (name83(e), kind, struct.unpack_from("<I", e, 28)[0],
                     struct.unpack_from("<H", e, 26)[0], attr))
            shown += 1
    print("      root: %d entries in use%s%s" % (used, ", %d deleted" % deleted if deleted else "",
                                                 " (first 25 shown)" if used > shown else ""))


def report(path):
    print("  file %s" % path)
    if not os.path.exists(path):
        print("    NOT FOUND")
        return
    img = Img(path)
    print("    %d bytes = %d sectors%s" % (img.size, img.size // 512,
                                           ", stored word-swapped" if img.swap else ""))
    s0 = img.read(0, 512)
    print("    sector 0 ends %s" % s0[510:512].hex().upper())
    found = []
    # DOS MBR
    for i in range(4):
        e = s0[0x1BE + i * 16: 0x1BE + i * 16 + 16]
        typ = e[4]
        start, n = struct.unpack_from("<II", e, 8)
        if typ and n:
            print("    DOS partition %d: type $%02X, start %d, %d sectors" % (i, typ, start, n))
            found.append(("DOS %d" % i, start))
    # AHDI root sector (big-endian)
    hd_siz = struct.unpack_from(">I", s0, 0x1C2)[0]
    for i in range(4):
        e = s0[0x1C6 + i * 12: 0x1C6 + i * 12 + 12]
        flag, pid = e[0], e[1:4]
        start, n = struct.unpack_from(">II", e, 4)
        if flag & 1 and pid.isalpha():
            print("    AHDI partition %d: %s, flag $%02X, start %d, %d sectors (disk size field %d)"
                  % (i, pid.decode("latin-1"), flag, start, n, hd_siz))
            found.append(("AHDI %d %s" % (i, pid.decode("latin-1")), start))
    if not found:
        print("    no partition table: reading sector 0 as a boot sector")
        found.append(("whole image", 0))
    seen = set()
    for label, start in found:
        if start in seen:
            print("    %s at sector %d: same partition as above" % (label, start))
            continue
        seen.add(start)
        partition(img, start, label)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cfg = sys.argv[1]
    secs, disk_path = load(cfg)
    print("disk_path %r" % disk_path)
    for sec in sys.argv[2:]:
        s = sec.lower()
        print("=== [%s]" % s)
        if s not in secs:
            print("  no such section")
            continue
        for k, v in secs[s]:
            print("  %s %s" % (k, v))
        print("  ---")
        for k, v in secs[s]:
            if k not in ("hdd", "acsi") or ":" not in v:
                continue
            slot, img = v.split(":", 1)
            print(" %s %s" % (k, slot))
            report(resolve(disk_path, img))
    return 0


if __name__ == "__main__":
    sys.exit(main())
