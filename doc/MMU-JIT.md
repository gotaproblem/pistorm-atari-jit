# MMU with the JIT on (`mmu jit`)

Branch `mmu-jit`. Experimental.

`mmu enabled` uses UAE's MMU cores, which exist only in the interpreter, so
the JIT is forced off and a guest runs about 10x slower. `mmu jit` instead
puts a translation layer (`mmu_jit.cpp`) in front of the CPU's memory
accesses and leaves the JIT compiling.

```
cpu 68060
machine ct60
mmu jit
```

## 68030

With `cpu 68030` (the Falcon) the layer reads the 68030's own registers
and tables instead: TC, CRP, SRP, TT0 and TT1 from PMOVE, short and long
descriptors with limits, early-termination and indirect descriptors,
function code lookup, pages of 4 to 32 KB. PMOVE to any of them, PFLUSH
and reset drop the cached translations. TOS 4.04 turns translation on
itself at boot, so on a Falcon it is on all the time.

Two things keep that free of charge:

* Tables that map every address to itself (TOS 4.04's) need no
  translation. They are checked on every PMOVE and PFLUSH, and while they
  do, the layer stays off: `[MMUJIT] guest MMU on, its tables map every
  address to itself`. `PISTORM_MMU_JIT_FAST=0` disables the check.
* With other tables, each 64 KB block that maps to itself gets its normal
  `jit_grd_tab` byte back, and compiled code reaches it exactly as
  without an MMU. Only the rest goes through the translated inline path.
  Bad Mood maps everything to itself except $0E000000-$0EFFFFFF, its
  second view of ST-RAM.

Bad Mood (Doom for the Falcon) needs it: it installs its own page tables
and uses addresses that exist nowhere else.

The walker was compared with UAE's interpreter MMU (`cpummu30.cpp`) over
180,000 lookups in random tables: same result, same physical address and
same used/modified bits every time.
`PISTORM_MMU_JIT_DEBUG=1` also prints what the guest's tables map.

Not done on the 68030: pages under 4 KB (translation then stays off, with
a console line), PTEST (always answers 0), PLOAD (does nothing). A program
with function code lookup or separate roots gets no inline path.

## What it does now (phase 1)

* 68040/68060 table format: 4 KB and 8 KB pages, indirect page
  descriptors, ITT0/1 and DTT0/1, supervisor-only and write-protect
  bits. The used and modified bits are written back to the guest's
  descriptors as the hardware does.
* A lazily filled flat table per mode (supervisor, user) caches each 4 KB
  logical page. It is emptied on a write to TC, URP, SRP or a TT register,
  on PFLUSH and at reset; the JIT's code cache is flushed at the same
  time.
* While translation is on (TC bit 15) every CPU access goes through the
  layer: the interpreter's accessors, the JIT's bank calls (all compiled
  memory accesses use the bank path while it is on), and the PC's host
  pointer. FPU and MOVE16 instructions fall back to the interpreter then.
* DMA, the blitter, the video renderers and the PSVIDEL renderer keep
  using physical addresses.
* The console shows `[MMUJIT] translation ON (inline): TC=... URP=...
  SRP=...` when the guest turns it on, and any access fault.
* STL: Machine tab, `mmu` = disabled / enabled / jit.

## Phase 2: translated inline path

While translation is on, the JIT compiles its normal (E68) memory
accesses as an inline lookup instead of a call:

```
[add w2, adr, #size-1 ; eor w2, w2, adr ; tbnz w2, #12, SLOW]   word/long
lsr w2, adr, #12 ; mov x3, #rtab ; ldr x2, [x3, x2, lsl #3]
tbnz w2, #0, SLOW ; ldr w, [x2, adr, uxtw]
```

The tables (`mmujit_rtab` / `mmujit_wtab`, 8 MB each, allocated on
first use and never moved, so their address is a constant in the code) hold, per logical 4 KB page, the host address of its physical
page minus the logical page, or 1 for "slow". An entry is filled when the
slow path walks a page that translates the same way for supervisor and
user (URP = SRP, no supervisor-only bit, the same TT register in both
modes) and whose physical bank the JIT may access inline. The write table
has an entry only once the page's M bit is set and it is not
write-protected. Slow accesses go through the handlers as in phase 1.

Compiled code stays correct when translation goes off or the mapping
changes: the tables go back to 1 and every access takes the slow path.

While it is on, the banks' JIT flags are zeroed: the JIT's trace loop
marks an instruction "special" from the bank behind the *logical*
address, so a guest that maps ST-RAM's addresses onto FastRAM (Rayman)
would otherwise compile its whole working set to the bank-call path. The
inline path tests the translated page itself, so ST-RAM and I/O still
go to the handlers. The flags come back when translation goes off, and
the JIT cache is hard-flushed (at the next block boundary) on every
on/off, since the lazy flush would bring back blocks compiled for the
other state.

Rayman (ct60, Pi 4): 6 fps with `mmu enabled`; 60 fps with `mmu jit`.
Slow-path accesses went from ~5 M/s (handlers only) to ~0.25 M/s with the
inline path, ~92% of those ST-RAM (its screens) as without an MMU.

`PISTORM_MMU_JIT_DEBUG=1` prints a line per 4M slow accesses: why they
were slow (hw = ST-RAM/I/O, cross = split at a page, nofill = no inline
entry, filled = from code not using the inline path, split into interp /
jitslow / jitbank), the number of inline accessors compiled, and the
busiest ST-RAM/I/O banks; also the hard flushes and the first inline
entry.

The console says `translation ON (inline)` when this path is in use, or
`(handlers)` when the JIT's accessors are not the E68 set
(`PISTORM_JIT_GUARD` other than 4), which falls back to phase 1.
`PISTORM_MMU_JIT_FAST=0` forces phase 1 for an A/B test.

FPU extended/double memory forms, FMOVEM and MOVE16 are still left to the
interpreter while translation is on (they address natmem directly).

## Not yet

* Access-fault exceptions. A missing or protected page is logged
  (`[MMUJIT] fault: ...`, first 16, all with `PISTORM_MMU_JIT_DEBUG=1`);
  the read returns 0 and the write is dropped. Guests that page on demand
  or catch faults (MiNT memory protection, Basilisk II's checks) need
  this.
* Inline FPU extended/double, FMOVEM and MOVE16 under translation.
* Guests with separate supervisor and user roots (URP != SRP) get no
  inline entries.
* A compiled block is assumed to sit in physically contiguous memory.
* PTEST (68040) does not use the layer. PLPA (68060) does.
