#!/usr/bin/env python3
"""PSSYSINF.PRG from SysInfo (HWAM, 1993), unpacked: sysinfo-unpacked.prg
(the original is HWAM-packed then PFX 1.13; both depackers were run in an
emulator to get it).

usage:  for s in mhz blit type res copy cpu fpu mmu; do
          m68k-linux-gnu-as -m68000 $s.s -o $s.o &&
          m68k-linux-gnu-objcopy -O binary $s.o $s.bin; done
        python3 patch.py sysinfo-unpacked.prg PSSYSINF.PRG

Changes (offsets are into the text segment):
 - FREQUENCY: the 96-byte MHz routine SysInfo pokes from hex DATA lines
   (data offset 0x3664a-0x20100) is mhz.s - SysInfo's own DIVU loop timed
   for 40 ticks (0.2 s), same calibration (an 8 MHz ST reads 8), no
   clamps, up to 65535. The BASIC's overrides of the figure (11-16 -> 16,
   Mega STE, FALCON030, FALCON040) are skipped: beq.s -> bra.s at 0x8a72
   0x8aa6 0x8af2 0x8b1e.
 - TOTAL TT-RAM: from _ramtop whenever _ramvalid holds $1357BD13, not only
   on a TT (the TT test dropped: and.l (sp)+,d0 -> addq.l #4,sp at 0x2696),
   so TOTAL ST & TT RAM includes it.
 - BLITTER: EMULATED / REAL / NOT PRESENT (blit.s): 0x1bc0-0x1c21
   becomes jsr blit + bra past it.
 - TYPE: the machine, then JIT POWER n / INTERPRETER / METAL (type.s):
   0x11a0-0x11af (SysInfo's two machine strings) becomes jsr type + bra.
 - RESOLUTION / COLOURS / VIDEO (res.s): 0x1df8-0x22df (the LONG
   STACKFRAME, RESOLUTION and COLORS rows and SCREENMEMORY) becomes jsr res
   + bra: the size and planes from the VDI, the video from the cookies.
 - The copyright line ends " PISTORM" (copy.s): "moveq #3,d1 / jsr TEXT"
   at 0xdea 0x7822 0x795a becomes jsr copy.
 - Any resolution: the "will not work with this resolution" quit for
   Getrez 0 and 7 is skipped (bne.s -> bra.s at 0x958e 0x95c6), for
   screens that are not ST medium or high (APJ-OS's fVDI).
 - PROCESSOR 68060 (cpu.s): the UNKNOWN case at 0x12b8-0x12c3 becomes jsr
   cpu, which prints 68060 for _CPU 60.
 - CO-PROCESSOR for a 68060 (fpu.s): the last case of the _FPU list
   (0x14bc-0x14c3: 9, 68040 + SFP004) becomes jsr fpu + bra to its end;
   fpu prints that and 68060 INTERNAL FPU (16) / 68060 + SFP004 (17).
 - MMU on the PROCESSOR row (mmu.s): every PROCESSOR value now prints
   without ending the row (jsr -21046 -> -21042 at 0x1204 0x123a 0x127a
   0x1288 0x1296 0x12a4 0x12b2 0x12ee; cpu.s likewise), and 0x12f2, where
   they all go next, becomes jsr mmu: ", MMU OFF / ON / JIT" from PSCTRL
   GETINT 9, ending the row, then the move/jsr it replaced.
 The new routines are appended to the data segment, so the BSS moves up
 by their size and every relocated long pointing into the BSS moves with
 it. The relocation table is rebuilt.
"""
import struct, sys

src, out = sys.argv[1], sys.argv[2]
d = bytearray(open(src, 'rb').read())
t, da, b, s = struct.unpack('>IIII', d[2:18])
assert s == 0
img = bytearray(d[28:28 + t + da])

# relocation table -> list of offsets
o = 28 + t + da
first = struct.unpack('>I', d[o:o + 4])[0]
rel = []
if first:
    pos = first; rel.append(pos); j = o + 4
    while d[j]:
        c = d[j]; j += 1
        if c == 1: pos += 254; continue
        pos += c; rel.append(pos)

def l(p): return struct.unpack('>I', img[p:p + 4])[0]
def setl(p, v): struct.pack_into('>I', img, p, v)

# --- FREQUENCY -------------------------------------------------------------
new = open('mhz.bin', 'rb').read()
new += b'\x4e\x71' * ((96 - len(new)) // 2)
assert len(new) == 96
off = 0x3664a - 0x20100
for i in range(96):
    p = off + 4 * i
    assert img[p] == ord('&') and img[p + 3] == 0
    img[p + 1:p + 3] = b'%02X' % new[i]
for a, old in [(0x8a72, b'\x67\x0e'), (0x8aa6, b'\x67\x2e'),
               (0x8af2, b'\x67\x0e'), (0x8b1e, b'\x67\x0e')]:
    assert bytes(img[a:a + 2]) == old
    img[a] = 0x60

# --- TOTAL TT-RAM ----------------------------------------------------------
assert bytes(img[0x2696:0x2698]) == b'\xc0\x9f'
img[0x2696:0x2698] = b'\x58\x8f'

# --- BLITTER, TYPE: routines appended to the data ---------------------------
blobs = []
names = ('blit.bin', 'type.bin', 'res.bin', 'copy.bin', 'cpu.bin', 'fpu.bin', 'mmu.bin')
for name in names:
    bb = open(name, 'rb').read()
    if len(bb) & 1: bb += b'\0'
    blobs.append(bb)
at = {}
p = t + da
for name, bb in zip(names, blobs):
    at[name] = p
    p += len(bb)
grow = p - (t + da)
newrel = []

def call(lo, hi, to, expect):
    global rel
    assert bytes(img[lo:lo + len(expect)]) == expect, hex(lo)
    rel = [r for r in rel if not (lo <= r < hi)]
    code = b'\x4e\xb9' + struct.pack('>I', to)                    # jsr
    if hi - (lo + 6) > 2:
        g = hi - (lo + 8)
        code += (b'\x60' + bytes([g])) if g < 128 else \
                (b'\x60\x00' + struct.pack('>h', hi - (lo + 8)))   # bra on
    code += b'\x4e\x71' * ((hi - lo - len(code)) // 2)
    assert len(code) == hi - lo
    img[lo:hi] = code
    newrel.append(lo + 2)

call(0x1bc0, 0x1c22, at['blit.bin'], bytes.fromhex('48790040ffff'))
call(0x11a0, 0x11b0, at['type.bin'], bytes.fromhex('41ed83e24eac9c60'))
call(0x1df8, 0x22e0, at['res.bin'], bytes.fromhex('206d80044eac820e'))
for a in (0xdea, 0x7822, 0x795a):
    call(a, a + 6, at['copy.bin'], bytes.fromhex('72034eaca826'))
call(0x12b8, 0x12c4, at['cpu.bin'], bytes.fromhex('45f900017612'))
assert bytes(img[0x14bc:0x14c4]) == bytes.fromhex('0c40000967b2600c')
img[0x14bc:0x14c4] = (b'\x4e\xb9' + struct.pack('>I', at['fpu.bin']) +
                      b'\x60' + bytes([0x14d0 - 0x14c4]))       # bra to the end
newrel.append(0x14be)
for a in (0x1204, 0x123a, 0x127a, 0x1288, 0x1296, 0x12a4, 0x12b2, 0x12ee):
    assert bytes(img[a:a + 4]) == b'\x4e\xac\xad\xca', hex(a)
    img[a + 3] = 0xce                     # print without ending the row
call(0x12f2, 0x12fa, at['mmu.bin'], bytes.fromhex('206d80044eac820e'))
for a in (0x958e, 0x95c6):                # any resolution
    assert bytes(img[a:a + 2]) == b'\x66\x30'
    img[a] = 0x60
for r in rel:                            # the BSS moves up
    if l(r) >= t + da:
        setl(r, l(r) + grow)
rel += newrel                            # the jsrs: added after the move
for bb in blobs:
    img += bb
da += grow

# --- write: header, image, rebuilt relocation table -------------------------
rel.sort()
tab = bytearray(struct.pack('>I', rel[0]))
for p, q in zip(rel, rel[1:]):
    g = q - p
    assert g > 0 and g % 2 == 0
    while g > 254: tab.append(1); g -= 254
    tab.append(g)
tab.append(0)
hdr = bytearray(d[:28]); struct.pack_into('>IIII', hdr, 2, t, da, b, 0)
open(out, 'wb').write(bytes(hdr) + bytes(img) + bytes(tab))
print('PSSYSINF: text %d data %d bss %d, %d relocations' % (t, da, b, len(rel)))
