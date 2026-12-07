#!/bin/bash
# Headless STBOX harness (any host). From the repo root:
#   tools/stbox-harness/build.sh <name> [-DSTBOX_NO_TRACE] [-DSTBOX_OLD_FDC_INTRQ] [-DSTBOX_FDC_TRACE]
# -> tools/stbox-harness/harness-<name>
set -e
NAME=$1; shift
R=$(cd "$(dirname "$0")/../.." && pwd)
H=$R/tools/stbox-harness
O=$H/obj-$NAME; mkdir -p "$O"
CF="-O2 -D_GNU_SOURCE -DSTBOX_WATCH_RING=65536 -DSTBOX_HARNESS_UNCAPPED -I$R -I$R/include -I$R/platforms/atari -I$R/platforms/atari/stbox -I$R/third_party/musashi -I$O $*"
gcc $CF -c $R/platforms/atari/stbox/stbox.c -o $O/stbox.o
gcc $CF -c $R/platforms/atari/stbox/stbox_render.c -o $O/stbox_render.o
gcc $CF -c $R/platforms/atari/stbox/stbox_blit.c -o $O/stbox_blit.o
gcc $CF -c $R/platforms/atari/stbox/stbox_diskimg.c -o $O/stbox_diskimg.o   # .ST/.MSA, as metal and STBOX
gcc $CF -c $R/platforms/atari/stbox/stbox_nf.c -o $O/stbox_nf.o             # HOSTDOS NatFeat (--hostfs)
g++ -O2 -std=gnu++17 -I$R -c $R/platforms/atari/stbox/stbox_hostdos.cpp -o $O/stbox_hostdos.o   # the box's own HOSTDOS
gcc $CF -c $R/third_party/musashi/m68kcpu.c -o $O/m68kcpu.o
gcc $CF -c $R/third_party/musashi/m68kops.c -o $O/m68kops.o
gcc $CF -c $R/third_party/musashi/m68kdasm.c -o $O/m68kdasm.o
gcc $CF -I$R/third_party/musashi/softfloat -c $R/third_party/musashi/softfloat/softfloat.c -o $O/softfloat.o
gcc $CF -c $R/platforms/atari/psctrl/psctrl_tunables.c -o $O/psctrl_tunables.o   # the box reads pst_stbox_slice_cyc
gcc $CF -c $R/platforms/atari/audio/emu2149.c -o $O/emu2149.o
gcc $CF -I$R/platforms/atari/audio -c $H/harness.c -o $O/harness.o
g++ -o $H/harness-$NAME $O/*.o -lm -lpthread
echo built $H/harness-$NAME
