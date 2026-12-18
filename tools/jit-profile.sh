#!/usr/bin/env bash
# jit-profile.sh - where does the JIT core's time go?
#
# Run while the guest is in the middle of a CoreMark run:
#
#   sudo tools/jit-profile.sh [seconds]          (default 10)
#
# Prints, and saves to /home/pistorm/jit-profile.txt:
#   1. which emulator binary is running, and whether it is a jit-emu68 build
#   2. the PISTORM_JIT_GUARD value the running emulator actually received
#   3. a perf profile of CPU 2 (the JIT thread's core) split by DSO:
#        //anon or [unknown]-in-a-JIT-range = translated 68k code
#        emulator                            = C/C++ (interpreter, handlers, dispatch)
#        [kernel.kallsyms]                   = kernel
#   4. the top C/C++ symbols on that core
#
# Needs: sudo apt install linux-perf
set -u
SECS="${1:-10}"
CORE=2
OUT=/home/pistorm/jit-profile.txt
DATA=/tmp/jit-profile.data

PID=$(pidof emulator | awk '{print $1}')
if [ -z "$PID" ]; then
  echo "emulator is not running" >&2; exit 1
fi
PERF=$(command -v perf || ls /usr/bin/perf_* 2>/dev/null | head -1)
if [ -z "$PERF" ]; then
  echo "perf not found: sudo apt install linux-perf" >&2; exit 1
fi

{
echo "== jit-profile $(date '+%F %T')  pid $PID  ${SECS}s on CPU $CORE"
EXE=$(readlink -f /proc/$PID/exe)
echo "binary: $EXE  ($(stat -c '%y' "$EXE" | cut -d. -f1))"
SRC=$(dirname "$EXE")
if git -C "$SRC" rev-parse >/dev/null 2>&1; then
  echo "tree:   $(git -C "$SRC" rev-parse --abbrev-ref HEAD) @ $(git -C "$SRC" log -1 --format='%h %s')"
fi
if grep -aq "no-spill reads+writes+xlate (Emu68)" "$EXE"; then
  echo "build:  has Emu68 mode (PISTORM_JIT_GUARD=3 available)"
else
  echo "build:  NO Emu68 mode in this binary - it was not built from jit-emu68"
fi
G=$(tr '\0' '\n' < /proc/$PID/environ | grep '^PISTORM_JIT_GUARD=' || true)
echo "env:    ${G:-PISTORM_JIT_GUARD not set in the running emulator (mode 1)}"
echo "clock:  $(vcgencmd measure_clock arm 2>/dev/null)"
echo

"$PERF" record -q -C "$CORE" -F 2000 -o "$DATA" -- sleep "$SECS" >/dev/null 2>&1

echo "== time on CPU $CORE by DSO"
"$PERF" report -i "$DATA" --stdio --sort dso 2>/dev/null | grep -v '^#' | grep -v '^$' | head -15
echo
echo "== top symbols on CPU $CORE (all DSOs)"
"$PERF" report -i "$DATA" --stdio --sort dso,sym 2>/dev/null | grep -v '^#' | grep -v '^$' | head -40
} 2>&1 | tee "$OUT"
echo
echo "saved: $OUT"
