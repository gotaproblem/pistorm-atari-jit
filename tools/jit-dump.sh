#!/usr/bin/env bash
# jit-dump.sh - snapshot of the JIT's hot code, for offline disassembly.
#
# Run while the guest is in the middle of a CoreMark run:
#
#   sudo bash tools/jit-dump.sh [seconds]          (default 10)
#
# Writes /home/pistorm/jit-dump/ :
#   info.txt        binary/branch/guard mode, /proc/PID/maps, load base,
#                   natmem_offset value, host addresses of the JIT's C helpers
#   perf-addr.txt   every sampled address on CPU 2 with its share (not just top 40)
#   l1d-addr.txt    the same, sampled on L1 data-cache refills (event 0x03)
#   pmu.txt         5 s of cycles, instructions, L1I/L1D refills, TLB refills
#   jitcode.bin     the whole executable anonymous mapping that holds the hot code
#   natmem.sparse   guest memory (ST-RAM + TT-RAM) as 1 MB chunks, all-zero
#                   chunks skipped; each chunk = 8-byte LE guest offset + 1 MB
# Then: tar it up for the Mac share (one file).
#
# Needs: linux-perf, python3, binutils (nm)
set -u
SECS="${1:-10}"
CORE=2
DIR=/home/pistorm/jit-dump
PID=$(pidof emulator | awk '{print $1}')
[ -z "$PID" ] && { echo "emulator is not running" >&2; exit 1; }
PERF=$(command -v perf || ls /usr/bin/perf_* 2>/dev/null | head -1)
[ -z "$PERF" ] && { echo "perf not found: sudo apt install linux-perf" >&2; exit 1; }
command -v nm >/dev/null || { echo "nm not found: sudo apt install binutils" >&2; exit 1; }

rm -rf "$DIR"; mkdir -p "$DIR"
EXE=$(readlink -f /proc/$PID/exe)
SRC=$(dirname "$EXE")

echo "[jit-dump] perf ${SECS}s on CPU $CORE ..."
"$PERF" record -q -C "$CORE" -F 4000 -o "$DIR/perf.data" -- sleep "$SECS" >/dev/null 2>&1
"$PERF" report -i "$DIR/perf.data" --stdio --sort dso,sym 2>/dev/null \
    | grep -v '^#' | grep -v '^$' > "$DIR/perf-addr.txt"
rm -f "$DIR/perf.data"
HOT=$(grep -m1 -o '0x[0-9a-f]*' "$DIR/perf-addr.txt")

# Where the L1 data-cache refills happen (Cortex-A72 raw event 0x03,
# L1D_CACHE_REFILL), by instruction - a load that keeps missing L1 on a
# small, hot variable means another core keeps taking its cache line.
echo "[jit-dump] L1D refill samples ${SECS}s on CPU $CORE ..."
"$PERF" record -q -C "$CORE" -e r03 -c 2000 -o "$DIR/l1d.data" -- sleep "$SECS" >/dev/null 2>&1
"$PERF" report -i "$DIR/l1d.data" --stdio --sort dso,sym 2>/dev/null \
    | grep -v '^#' | grep -v '^$' > "$DIR/l1d-addr.txt"
rm -f "$DIR/l1d.data"
echo "[jit-dump] PMU counts 5s on CPU $CORE ..."
"$PERF" stat -C "$CORE" -x, -e cycles,instructions,r01,r02,r03,r04,r05 -- sleep 5 \
    > "$DIR/pmu.txt" 2>&1

{
  echo "date:   $(date '+%F %T')  pid $PID"
  echo "binary: $EXE ($(stat -c '%y' "$EXE" | cut -d. -f1))"
  git -C "$SRC" log -1 --format='tree:   %h %s' 2>/dev/null
  echo "branch: $(git -C "$SRC" rev-parse --abbrev-ref HEAD 2>/dev/null)"
  echo "env:    $(tr '\0' '\n' < /proc/$PID/environ | grep '^PISTORM_' | tr '\n' ' ')"
  echo "clock:  $(vcgencmd measure_clock arm 2>/dev/null)"
  echo "hot:    $HOT"
  echo "== maps"; cat /proc/$PID/maps
  echo "== neighbours of the JIT's hot globals (nm -n, +-12 lines)"
  nm -n "$EXE" 2>/dev/null | grep -E -B12 -A12 ' (pissoff|jit_grd_tab|regflags|regs)$'
  echo "== symbols (nm, link-time addresses)"
  nm -C "$EXE" 2>/dev/null | grep -E ' (natmem_offset|regs|mem_banks|compiled_code|popall_|pushall_|pistorm_grd_|tt_xlate|tt_[blw](get|put)|sr_[blw](get|put)|cache_tags|do_nothing|execute_normal|exec_nostats|check_checksum|recompile_block|countdown|pissoff)' | head -200
} > "$DIR/info.txt"

echo "[jit-dump] copying JIT code and guest memory ..."
python3 - "$PID" "$EXE" "$HOT" "$DIR" <<'EOF' >> "$DIR/info.txt"
import sys, struct, subprocess
pid, exe, hot, out = sys.argv[1], sys.argv[2], int(sys.argv[3], 16), sys.argv[4]
maps = [l.split() for l in open(f"/proc/{pid}/maps")]
mem = open(f"/proc/{pid}/mem", "rb", 0)
def rd(a, n):
    mem.seek(a); return mem.read(n)
# JIT code mapping = the one holding the hottest sample
for m in maps:
    lo, hi = (int(x, 16) for x in m[0].split('-'))
    if lo <= hot < hi:
        open(f"{out}/jitcode.bin", "wb").write(rd(lo, hi - lo))
        print(f"jitcode: 0x{lo:x}-0x{hi:x} {m[1]} -> jitcode.bin")
        break
else:
    print("jitcode: no mapping holds the hot address")
# load base of the executable (PIE) = lowest mapping of exe with offset 0
base = min(int(m[0].split('-')[0], 16) for m in maps
           if len(m) >= 6 and m[5] == exe and int(m[2], 16) == 0)
print(f"exe load base: 0x{base:x}")
sym = subprocess.run(["nm", exe], capture_output=True, text=True).stdout
nm = {l.split()[2]: int(l.split()[0], 16) for l in sym.splitlines() if len(l.split()) == 3}
def var(name):
    if name not in nm: return None
    a = nm[name]; a = a + base if a < base else a
    return struct.unpack("<Q", rd(a, 8))[0]
nat = var("natmem_offset")
print(f"natmem_offset = 0x{nat:x}" if nat else "natmem_offset: symbol not found")
cc = var("compiled_code")
if cc: print(f"compiled_code = 0x{cc:x}")
if nat:
    region = None
    for m in maps:
        lo, hi = (int(x, 16) for x in m[0].split('-'))
        if lo <= nat < hi: region = (lo, hi)
    end = region[1] if region else nat + (0x01000000 + (256 << 20))
    # also follow on through adjacent mappings (natmem can be split by mprotect)
    for m in sorted(maps, key=lambda m: int(m[0].split('-')[0], 16)):
        lo, hi = (int(x, 16) for x in m[0].split('-'))
        if lo == end and not (len(m) >= 6 and m[5].startswith('/')): end = hi
    size = min(end - nat, 0x40000000)
    kept = 0
    with open(f"{out}/natmem.sparse", "wb") as f:
        for off in range(0, size, 1 << 20):
            try: c = rd(nat + off, 1 << 20)
            except OSError: continue
            if c.strip(b"\0"):
                f.write(struct.pack("<Q", off)); f.write(c); kept += 1
    print(f"natmem: 0x{size:x} bytes scanned, {kept} non-zero MB kept -> natmem.sparse")
EOF

tar -C /home/pistorm -czf /home/pistorm/jit-dump.tgz jit-dump
ls -la /home/pistorm/jit-dump.tgz
echo "[jit-dump] done: /home/pistorm/jit-dump.tgz"
