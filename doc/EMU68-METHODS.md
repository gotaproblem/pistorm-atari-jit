# EMU68-METHODS - what Emu68 does that this JIT does not, and the order to take it

Branch `jit-emu68`. Emu68 source read: michalsc/Emu68 @ 61a61f7 (10 Nov 2026).

Emu68 and this tree both turn 68k code into AArch64, but they were built on
opposite assumptions. Emu68 owns the machine (bare metal, big-endian EL1, MMU
traps for chip bus) and treats the 68k register file as *always* living in
host registers. Our JIT is UAE's compemu: it treats the register file as
living in `regs`, caches what it can in caller-saved host registers, and
gives them all back at every call and every block end.

## The methods, side by side

| # | Emu68 method | Emu68 source | This tree today | Portable to Linux? |
|---|---|---|---|---|
| 1 | A 68k load/store is one host load/store; the register file is never spilled around it | `M68k_EA.c`, `RegisterAllocator64.c` | Mode 1 (default): every guarded access runs `prepare_for_call` - all dirty guest regs stored AND every guest reg dropped from its host reg, fast path included | **Yes - done here as `PISTORM_JIT_GUARD=3`** |
| 2 | All 16 68k regs pinned in host regs for the life of the JIT (D0-D7 = x19-x26, A0-A4 = x13-x17, A5-A7 = x27-x29), SR in v19 | `include/M68k.h` 496-516 | Allocator uses x0-x17 only (`N_REGS 18`, x2-x5 work); x19-x26 are unused; everything flushed at each block end (`flush(1)`) and reloaded lazily in the next | Partly: x19-x26 are free and callee-saved; x29/x30 are not usable under Linux |
| 3 | Loops stay inside one translation unit: inner loops are unrolled up to `EMU68_MAX_LOOP_COUNT`, conditional branches become local exits, so a loop back-edge costs no register traffic | `M68k_Translator.c` ~480-545 | A block ends at every Bcc; back-edge = `flush(1)` + countdown + jump + reload | Yes - compile_block only |
| 4 | Flag liveness computed by scanning ahead (`M68K_GetSRMask`) | `M68k_LINE*.c` | Same idea (`liveflags[]`, `prop[op]`); inter-block part is `#if 0` on ARM64 | Already equivalent inside a block |
| 5 | Return stack: JSR pushes the predicted return, RTS jumps straight to it | `M68k_Translator.c` 179-219 | RTS = `endblock_pc_inreg` -> `cache_tags[(pc>>1)&0xffff]` -> jump. Already one indexed load | Little to gain |
| 6 | No byte swap: CPU runs big-endian | build flags | `REV`/`REV16` per access (1 cycle) | No (Linux EL0 is little-endian) - and not worth it |
| 7 | Chip bus by MMU fault (data abort handler does the bus cycle) | `src/pistorm` | Runtime bank test (`jit_read_flag`/`jit_write_flag`) per access | No: a Linux SIGSEGV round trip is 2-5 us per I/O access, Emu68's abort is ~0.1 us |
| 8 | SMC by CACR/CINV/CPUSH, CRC32 only when caches are off | `ExecutionLoop.c` 685 | ST-RAM: software page bitmap in every `sr_?put`; TT-RAM: mprotect | Not for 68000 software (no cache flushes) |

Methods 6-8 are what bare metal buys; they stay out. 4 and 5 are already
covered. **1, 2 and 3 are the real gap, and they are one problem seen three
ways: our guest registers do not survive a call, a block end or a loop.**

## Step 1 (this commit) - registers survive memory accesses

`PISTORM_JIT_GUARD=3`. Changes only `jit/compemu_support.o` and
`pistorm_natmem.o` - no `make clean`, compemu_arm.cpp is not rebuilt.

* Reads: the mode-2 no-spill reads (already in the tree, never default).
* Writes: new `jnf_MEM_WRITE_GUARDED_NS_{b,w,l}`. Same bank test as mode 1;
  TT-RAM stores inline with no spill. Handler banks (ST-RAM, I/O) call a new
  trampoline (`pistorm_grd_wslow_*`) that preserves x0-x18/x30, so the
  guest registers are still in their host registers afterwards.
* `get_n_addr` (MOVEM, MOVE16): new `jnf_MEM_GETADR_GUARDED_NS`.
* Slow path only: dirty guest registers are *stored* to `regs` before the
  handler runs (allocator state unchanged), so a bus error that longjmps out
  of a handler sees the same register file it sees in mode 1. Fast path: no
  stores at all.
* The FP scratch registers (FP_RESULT, FS1) are evicted first, as mode 1's
  `flush_all` does - the C handler may clobber the caller-saved NEON regs.

Modes 0, 1, 2 are byte-for-byte unchanged. Default stays 1.

What it costs on the slow path: 10 stp + 10 ldp in the trampoline instead of
mode 1's register drop and the reloads after it. ST-RAM writes all take the
slow path (software SMC + bus write-through), so 68000-mode gains come from
the reads and from not reloading after each store; 68040/TT-RAM code gets
both reads and writes inline.

## Step 2 - give the allocator x19-x26 (method 2, half of it)

x19-x26 are callee-saved and unused by the JIT. Making them allocatable
(`N_REGS` / `always_used` in codegen_arm64.cpp; `call_saved[]` already
marks them and the pushall stub already saves and restores them -
codegen_arm64.cpp 83-100, 195-215) means interpreter fall-backs
(`cputbl[opcode]` calls) and mode-1/2 calls no longer cost those
registers. 14 -> 22 allocatable registers. Needs the fall-back call path to
spill only the caller-saved ones, which `flush_all` already does via
`call_saved[]`.

## Step 3 - keep registers across a loop back-edge (method 3)

For a block whose taken target is its own start (the case compile_block
already detects for flags at `taken_pc_p == current_block_pc_p`): load the
block's guest registers once at a loop head placed after the countdown,
compile the body, and at the back-edge move registers back into the head's
assignment, decrement the countdown and branch to the loop head without
`flush(1)`. Only the exit edges (fall-through, countdown expiry) flush.
This is what Emu68's in-unit loops buy, without its unrolling.

## How to judge each step

CoreMark in both modes the PERF-TUNING baseline uses (68000 + ST-RAM,
68040 + TT-RAM), same cfg, same clock, mode 1 vs the new mode. The
`[JIT] memory-guard mode = N` line at start-up confirms which one ran.

## Measured (17 Dec 2026, Pi 4 @ 2.1 GHz, 68040 + TT-RAM CoreMark, mode 3)

CoreMark 1434, same as mode 1: removing the spill bought nothing. The
profile (`tools/jit-profile.sh`, `tools/jit-dump.sh`) shows why: 98.7 % of
CPU 2 is translated code, and inside it, by instruction (perf samples
attributed to the instruction that waited):

| what | share of JIT samples |
|---|---|
| memory guard: `regs.mem_banks` -> `mem_banks[page]` -> `bank->jit_*_flag`, three dependent loads | ~30 % |
| block-end countdown (64-bit `&countdown` rebuilt with movz/movk, load/sub/store) | ~15-20 % |
| guest register file loads/stores to `regs` (x28) | ~13 % |
| real guest memory access + rev | ~9 % |
| NZCV saved to `regflags` | ~4 % |
| everything else (the actual ALU work, moves, branches) | ~25 % |

The hottest block is CoreMark's list reversal: 4 68k instructions, ~45
host instructions per iteration, 6 of them loads in the two guards.

## Step 1b (this commit) - the guard is one byte load; countdown pointer pinned

* `jit_grd_tab[65536]` (pistorm_natmem.cpp): one byte per 64 KB page,
  bit0 = reads need the handler, bit1 = writes do. Kept in step with
  `mem_banks[]` at its only two writers (the fill loop and `map_region`).
  Base in x26, loaded on entry. Every guard (modes 1, 2, 3) is now
  `lsr; ldrb [x26, w, uxtw]; tbnz` instead of `ldr; lsr; ldr; ldr; cmp; b.ne`.
  Mode-1 slow paths load the bank pointer themselves, only when taken.
* `&countdown` in x25, loaded on entry: each block exit loses three
  movz/movk. Same variable, so the IPL thread's chain break still works.

Result: CoreMark 1434 -> **1637 (+14.2%)**, same run conditions.

## Step 1c - no load at all for TT-RAM; flags stored next to regs

Second dump (after 1b): the table byte load still carries ~18% of samples -
it sits behind the guest address, which itself was just loaded from `regs`,
so the chain regs -> lsr -> ldrb -> tbnz is what commit waits on. And the
NZCV save still rebuilt `&regflags.nzcv` with movz/movk every time, although
`regflags` sits 6 KB from `regs`.

* x23/x24 = base/length of the one contiguous all-inline run (TT-RAM),
  computed at the end of `jit_mem_init()` (printed as `[JIT] inline run:`).
  Each guard tests it first with `sub; cmp; b.lo` - no load - and only
  falls back to the table outside it. A later map change that puts a
  handler page in the run sets the length to 0.
* `raw_flags_to_reg` stores to `[x28, #off]` when `regflags.nzcv` is in
  range (it is), instead of movz/movk/movk + store.

Result of 1c as first built: **1560**, down from 1637. The disassembly
showed the TT accesses taking the new path as intended - but as
`sub; cmp; b.lo FAST` (taken) over the table test, i.e. one more taken
branch per access, and the table-load version's `tbnz` was predicted
not-taken anyway, so its load latency was mostly hidden. Now built as a
switch, `PISTORM_JIT_TTRANGE` (default 0 = table, as 1b), with the range
version laid out so TT-RAM falls straight through and the table test sits
out of line. The NZCV store via x28 stays in both.

Measured (same CoreMark, mode 3): TTRANGE=0 **1861**, TTRANGE=1 **1818**.
The table guard stays the default. 1434 -> 1861 = +29.8% so far. The jump
from 1637 to 1861 came with only the NZCV-store change (three instructions
per flags save), which is more than the profile predicts for it; until
the run-to-run spread is known, treat single-run differences under ~5% as
noise.

(1637/1560 were measured with perf sampling CPU 2 at 4 kHz during the run;
1861/1818 without. Only compare numbers taken the same way.)

## Step 2 - registers stay put: PISTORM_JIT_GUARD=4 and PISTORM_JIT_LOOP=1

**Mode 4 (memory access that never moves a register).** Modes 2/3 force
the address into x0 and the result into x0 (`readreg_specific(REG_PAR1)`,
`free_nreg(REG_RESULT)`), so each access evicts whatever lived in x0 and
moves the address register out of its own host register; in a loop the
pointer registers bounce through `regs` on every access. Mode 4
(`jnf_MEM_{READ,WRITE}_E68_*`, `jnf_MEM_GETADR_E68`) reads the address
where it is, writes the result wherever the allocator puts it, and talks
to C only through x2/x3 (`pistorm_grd_slow2_*`, `pistorm_grd_wslow2_*`:
every other register, x0/x1 included, comes back intact).

**Loop retention (Emu68's in-unit loops, method 3).** For a block whose
conditional branch goes back to its own start, `compile_block` compiles
the body twice: pass 0 is a trial that records which of D0-A7 the body
leaves in host registers at the back-edge (excluding x0/x1); the code is
discarded (target and data buffer rewound) and pass 1 loads exactly those
into those registers at a loop head after the block entry. The back-edge
stores everything else, moves the chosen registers back to their head
registers if the body moved them, counts down, and branches to the loop
head instead of the block start. Countdown expiry stores them and leaves
like `endblock_pc_isconst`; the loop exit is the original code. Skipped
for blocks with interpreted instructions or `may_raise_exception`.

Measured (no perf running, all "Correct operation validated"):
GUARD=3 **1844** · GUARD=4 **1948** · GUARD=4 LOOP=1 **1973** ·
GUARD=3 LOOP=1 **1856**. Mode 4 is worth ~+5.6%; loop retention adds
~1% on top of it and nothing without it - inside 1-2 % noise, so CoreMark's
hot loops are not where the remaining cost is.

**Clean baseline:** `main` (5a… rebuilt 17 Dec), no perf running: **1467**.
Best so far, GUARD=4 LOOP=1, no perf: **1973 = +34.5%**.

Profile of GUARD=4 LOOP=1 (1931 with perf running): translated code
93.7% of CPU 2. The block-end countdown is now the largest item, ~29% of
JIT samples, 14.6% on the single `ldr w2, [x25]` that reads `countdown`;
the guard's `ldrb [x26]` is ~16%. A load of a hot 4-byte global costing
that much points at its cache line being taken by another core (the IPL
thread reads `pissoff` in `jit_request_cpu_exit`, and whatever shares its
64-byte line); `jit-dump.sh` now samples L1D refills by instruction and
lists the neighbours of `pissoff` to settle it before changing anything.

L1D/PMU capture (17 Dec, GUARD=4 LOOP=1): `pissoff`'s 64-byte line holds
only `pissoff_value`, `pissoff_nojit_value`, `kickmem_bank`'s tail and
`savestate_fname`; the countdown load is 0.3% of L1D-refill samples; L1D
refills ~1 per 24,000 cycles, IPC 2.34. Not a cache-line fight: the cost
is the per-block load -> sub -> store chain on `countdown` itself, which
the next block's load waits on. CoreMark's state machine compiles to many
one- and two-instruction blocks, so that chain sets the floor.

## Step 3 - fewer block ends: PISTORM_JIT_XBRANCH=1

Blocks continue through forward conditional branches (Bcc with positive
displacement, not BRA/BSR), up to 16 per trace, like an Emu68 translation
unit. `execute_normal()` keeps recording past such a Bcc; `compile_block()`
compiles it as a branch to a side-exit stub for the direction the trace
did not take and carries straight on. Stubs sit after the block's end,
flush like a block end, store `regs.pc_p`, count down the cycles of the
trace so far, and dispatch through `cache_tags[]` (the RTS/JMP path, valid
whatever later happens to the target block). Flags stay fully live across
a mid-block Bcc. Backward branches still end blocks. An interpreted Bcc
(no comp handler) ends the block as before.

Measured (no perf, both validated): GUARD=4 LOOP=1 **1980**;
+ XBRANCH=1 **2051** (+3.6%). Against the clean `main` baseline 1467:
**+39.8%**.

## Defaults (from 17 Dec, for merge testing)

| Switch | Default | Off / old behaviour |
|---|---|---|
| `PISTORM_JIT_GUARD` | **4** (registers never moved by memory access) | `=1` (the old default: spill around every access) |
| `PISTORM_JIT_XBRANCH` | **1** (blocks run through forward Bcc) | `=0` |
| `PISTORM_JIT_LOOP` | **1** (loop register retention) | `=0` |
| `PISTORM_JIT_FPLOOP` | **1** (loops also keep FP0-FP7 in d8-d15) | `=0` |
| `PISTORM_JIT_TTRANGE` | 0 | `=1` (TT range check, measured slower) |

The table guard (`jit_grd_tab`, x26), `&countdown` in x25 and the NZCV
store via x28 are unconditional. `PISTORM_JIT_GUARD=1 PISTORM_JIT_XBRANCH=0`
gives back the old code generation apart from those three.

All of this only applies with the JIT on (68020+, `jit_power` > 0). The
games setup and the regression suite run JIT off.

18 Dec, fresh boots, defaults GUARD=4 XBRANCH=1: LOOP=0 **1955**, LOOP=1
**2063** (+5.5%; with forward-branch blocks more loop bodies end in a
branch back to their own start). Loop retention is now on by default.

## FPU loops - PISTORM_JIT_FPLOOP=1 (18 Dec)

After the merge the PSCTRL Bench FPU figure fell from 408 (4d6e902, three
presses, two boots) to 344-374 on main, at stock 1.5 GHz. The Bench FPU
test (apj-os-tools psctrl/psbench_fpu.c) is one register-only loop:
fmul/fadd/fmul/fadd into fp0, subq.l #1,d0, bne. tools/fpuloop/FPULOOP.PRG
runs that exact loop until a key is pressed, so tools/jit-dump.sh can
sample it. Captures on both builds:

| | 4d6e902 | main |
|---|---|---|
| host instructions per pass | 34 | 27 |
| cycles per pass | 20.9 | 23.2 |
| samples on the fp0 reload (`ldr d8,[x28,#264]`) | 62 % | 75 % |

Every pass stored fp0 to regs.fp[0] and loaded it straight back at the
loop head, so the FP chain went through store-to-load forwarding each
pass. Loop retention shortened the back-edge (no countdown address build,
D0 kept in w17), the reload came sooner after the store, and the A72
waited longer on it: fewer instructions, more cycles.

Fix: loop retention now also keeps FP0-FP7 across the back-edge. The FP
mapping is fixed (FPn is always d8+n, callee-saved), so pass 0 records
which FP registers the body leaves in host registers, the loop head loads
them once (DIRTY), the back-edge leaves them where they are, and the
countdown exit stores them. FP_RESULT and FS1 (d6/d7, caller-saved) are
still stored each pass - off the critical chain.

| build | Bench FPU (1.5 GHz, 3 presses) | ALU |
|---|---|---|
| 4d6e902 | 408 / 408 / 408 | 1318-1334 |
| main 75dc289 | 355 / 344 / 353 | 1471-1488 |
| jit-fploop | **548 / 548 / 548** | 1471-1488 |

+34 % over 4d6e902, about +55 % over main. CoreMark validated, psmandel
and psbulb images correct, Kronos FPU results correct.

## Tried and dropped: the countdown in a register (18 Dec)

Branch `jit-cdreg` (3dd9965, deleted): `PISTORM_JIT_CDREG=1` kept the
cycle countdown in w22 while compiled code ran, so block ends no longer
stored it (`sub w22; ldr [countdown]; orr; tbnz` instead of
`ldr; sub; str; tbnz`), still reading the memory word so the IPL thread's
-1 stopped the JIT as before. Fresh boots, defaults otherwise:
CDREG=0 **2068**, CDREG=1 **2041** - no gain. The ~15% of perf samples
that sat on the countdown load was attribution (the A72 overlaps that
load; perf charges the wait to the instruction at the head of the
queue), as with the TT range check in Step 1c. Lesson: on this core only
A/B runs decide; sample placement on a single load does not.
