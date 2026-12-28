#!/bin/sh
# FPUJIT.PRG from fpujit.s (m68k-linux-gnu binutils, python3)
set -e
d=$(cd "$(dirname "$0")" && pwd)
o=$(mktemp -d)
m68k-linux-gnu-as -m68060 "$d/fpujit.s" -o "$o/f.o"
# text at 0, then data, then bss, each straight after the last
printf 'SECTIONS { .text 0 : { *(.text) } .data . : { *(.data) } .bss . : { *(.bss) } }\n' > "$o/l.ld"
m68k-linux-gnu-ld -q -e 0 -T "$o/l.ld" -o "$o/f.elf" "$o/f.o"
python3 "$d/mkprg.py" "$o/f.elf" "$d/FPUJIT.PRG" 7    # flags 7: TT-RAM, like bench.prg
rm -rf "$o"
