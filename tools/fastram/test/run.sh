#!/bin/sh
# FASTRAM.PRG host bench (no Pi): builds Musashi with the 68030 on and runs
# the real PRG as a 68000 ST, a 68030 with nothing at $01000000, and a TT.
# From the repo root:  sh tools/fastram/test/run.sh
set -e
R=$(cd "$(dirname "$0")/../../.." && pwd)
O=/tmp/fastram-bench; rm -rf $O; mkdir -p $O
cp -r $R/third_party/musashi $O/musashi
M=$O/musashi
sed -i '/STBOX is a plain-ST 68000/,/M68K_EMULATE_EC040 *M68K_OPT_OFF/s/M68K_OPT_OFF/M68K_OPT_ON/' $M/m68kconf.h
CF="-O1 -w -I$M -DM68K_ILLG_HAS_CALLBACK=M68K_OPT_SPECIFY_HANDLER -DM68K_ILLG_CALLBACK=bench_illg"
for f in m68kcpu m68kops m68kdasm; do gcc $CF -c $M/$f.c -o $O/$f.o; done
gcc $CF -I$M/softfloat -c $M/softfloat/softfloat.c -o $O/softfloat.o
gcc $CF -c $R/tools/fastram/test/bench.c -o $O/bench.o
gcc -o $O/bench $O/*.o -lm
rc=0
for m in st falcon tt; do $O/bench $R/tools/fastram/FASTRAM.PRG $m || rc=1; done
[ $rc = 0 ] && echo "ALL PASS" || echo "FAILED"
exit $rc
