#!/usr/bin/env python3
"""psg_report.py LOG TAP - summarise a PISTORM_STBOX_PSG_LOG / _TAP capture.

LOG: stbox_psg.c's log (start line, 'W tick reg val late_us' per applied
write, 'S ...' once a second). TAP: the rendered output, S16LE mono 250 kHz.
"""
import struct
import sys

log, tap = sys.argv[1], sys.argv[2]

print("=== log", log)
try:
    lines = open(log).read().splitlines()
except OSError as e:
    print(e)
    lines = []
w = [l.split() for l in lines if l.startswith("W ")]
for l in lines:
    if not l.startswith("W "):
        print(l)
print("applied writes:", len(w))
if w:
    late = sorted(float(x[4]) for x in w)
    n = len(late)
    print("lateness us: min %.0f  p1 %.0f  p50 %.0f  p99 %.0f  max %.0f" %
          (late[0], late[n // 100], late[n // 2], late[n * 99 // 100], late[-1]))
    regs = [0] * 16
    for x in w:
        regs[int(x[2]) & 15] += 1
    print("writes per register:", " ".join("%d:%d" % (i, c) for i, c in enumerate(regs) if c))
    ticks = [int(x[1]) for x in w]
    back = sum(1 for a, b in zip(ticks, ticks[1:]) if b < a)
    print("tick went backwards between applied writes:", back)
    print("first 40 applied writes (tick reg val late_us):")
    for x in w[:40]:
        print("  ", " ".join(x[1:]))
    # the middle of the capture, where the music should be
    m = len(w) // 2
    print("40 applied writes from the middle:")
    for x in w[m:m + 40]:
        print("  ", " ".join(x[1:]))

print("=== tap", tap)
try:
    d = open(tap, "rb").read()
except OSError as e:
    print(e)
    d = b""
s = struct.unpack("<%dh" % (len(d) // 2), d[: len(d) // 2 * 2]) if d else ()
RATE = 250000
print("samples %d = %.1f s" % (len(s), len(s) / RATE))
for i in range(0, len(s), RATE):
    c = s[i:i + RATE]
    if not c:
        break
    pk = max(abs(v) for v in c)
    nz = sum(1 for v in c if abs(v) > 64)
    # runs of near-silence inside the second: how chopped the sound is
    gaps, run = 0, 0
    for v in c[::25]:                       # 10 kHz view
        if abs(v) <= 64:
            run += 1
        else:
            if run >= 20:                   # >= 2 ms quiet
                gaps += 1
            run = 0
    print("  s%3d peak %6d  loud %5.1f %%  quiet gaps >=2ms %d" %
          (i // RATE, pk, 100.0 * nz / len(c), gaps))
