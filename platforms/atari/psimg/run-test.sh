#!/bin/sh
# PSIMG's GEM .IMG reader on the build host: pictures written by
# test_mkimg.py, decoded by psimg.cpp, compared pixel for pixel; a bad and
# a truncated file must be refused.
set -e
H=$(cd "$(dirname "$0")" && pwd)
R=$H/../../..
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
python3 "$H/test_mkimg.py" "$D"
g++ -O1 -w -I"$R" "$H/test_psimg.cpp" "$R/platforms/atari/psimg/psimg.cpp" -o "$D/t"
"$D/t" "$D/c16.img" "$D/c16.exp"
"$D/t" "$D/mono.img" "$D/mono.exp"
printf 'garbage' > "$D/bad.img"
head -c 200 "$D/c16.img" > "$D/trunc.img"
if "$D/t" "$D/bad.img" "$D/mono.exp" >/dev/null 2>&1; then echo "FAIL: garbage accepted"; exit 1; fi
if "$D/t" "$D/trunc.img" "$D/c16.exp" >/dev/null 2>&1; then echo "FAIL: truncated file accepted"; exit 1; fi
echo "PASSED"
