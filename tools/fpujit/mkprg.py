#!/usr/bin/env python3
"""ELF linked at 0 with -q (relocations kept) -> TOS .PRG: text+data, bss
size, the fixup table from the R_68K_32 relocations.
usage: mkprg.py in.elf out.prg flags"""
import re, struct, subprocess, sys
elf, out, flags = sys.argv[1], sys.argv[2], int(sys.argv[3], 0)
def run(*a):
    return subprocess.run(a, capture_output=True, check=True)
def sect(name):
    return run('m68k-linux-gnu-objcopy', '-O', 'binary', '-j', name, elf, '/dev/stdout').stdout
info = {}
for l in run('m68k-linux-gnu-readelf', '-SW', elf).stdout.decode().splitlines():
    m = re.match(r'\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)', l)
    if m:
        info[m.group(1)] = (int(m.group(2), 16), int(m.group(3), 16))
t0, tl = info['.text']
d0, dl = info['.data']
b0, bl = info.get('.bss', (d0 + dl, 0))
assert t0 == 0 and d0 == tl and b0 == d0 + dl, info
text, data = sect('.text'), sect('.data')
offs, cur = [], None
for l in run('m68k-linux-gnu-readelf', '-rW', elf).stdout.decode().splitlines():
    m = re.match(r"Relocation section '\.rela(\.\w+)'", l)
    if m:
        cur = m.group(1)
        continue
    m = re.match(r'\s*([0-9a-f]+)\s+[0-9a-f]+\s+(R_68K_\w+)', l)
    if m and cur in ('.text', '.data'):
        if m.group(2) == 'R_68K_32':
            offs.append(int(m.group(1), 16))   # linked: already the address
        elif not m.group(2).startswith('R_68K_PC'):
            sys.exit('unexpected relocation: ' + l)
offs = sorted(set(offs))
if offs:
    fix, p = struct.pack('>I', offs[0]), offs[0]
    for o in offs[1:]:
        d = o - p
        while d > 254:
            fix += b'\x01'
            d -= 254
        fix += bytes([d])
        p = o
    fix += b'\x00'
else:
    fix = struct.pack('>I', 0)
hdr = struct.pack('>HIIIIIIH', 0x601A, len(text), len(data), bl, 0, 0, flags, 0)
open(out, 'wb').write(hdr + text + data + fix)
print(f'{out}: text {len(text)} data {len(data)} bss {bl} fixups {len(offs)}')
