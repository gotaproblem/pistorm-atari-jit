#!/bin/sh
# tt_hw host test - no Pi needed. From the repo root:
#   sh platforms/atari/tt/tests/run.sh
set -e
R=$(cd "$(dirname "$0")/../../../.." && pwd)
O=/tmp/tt-hw-test; mkdir -p $O
gcc -O1 -Wall -Wextra -D_GNU_SOURCE -I$R -I$R/include \
    $R/platforms/atari/tt/tests/tt_hw_test.c $R/platforms/atari/tt/tt_hw.c \
    $R/platforms/atari/psvidel/psvidel.c -o $O/tt_hw_test
$O/tt_hw_test
