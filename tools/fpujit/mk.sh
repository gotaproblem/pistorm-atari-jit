#!/bin/sh
# FPUJIT.PRG from fpujit.s (m68k-linux-gnu binutils, python3)
set -e
d=$(cd "$(dirname "$0")" && pwd)
o=$(mktemp -d)
m68k-linux-gnu-as -m68060 "$d/fpujit.s" -o "$o/f.o"
sz() { m68k-linux-gnu-size -A "$o/f.o" | awk -v s="$1" '$1==s{print $2}'; }
t=$(( ($(sz .text) + 1) / 2 * 2 ))
b=$(( (t + $(sz .data) + 1) / 2 * 2 ))
m68k-linux-gnu-ld -q -e 0 -Ttext=0 -Tdata=$(printf 0x%x $t) -Tbss=$(printf 0x%x $b) -o "$o/f.elf" "$o/f.o" 2>/dev/null
python3 "$d/mkprg.py" "$o/f.elf" "$d/FPUJIT.PRG" 7    # flags 7: TT-RAM, like bench.prg
rm -rf "$o"
