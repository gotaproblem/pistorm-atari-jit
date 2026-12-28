#!/bin/sh
# pad_key host test (no pad, no Pi): builds and runs padkey.c
set -e
d=$(cd "$(dirname "$0")" && pwd)
cc -O1 -Wall -Wno-format-zero-length -Wno-unused-function "$d/padkey.c" -I"$d/../../platforms/atari" -o "$d/padkey-test"
"$d/padkey-test" | grep -v '^\[JOY\] pad [0-9]'
