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
* The console shows `[MMUJIT] translation ON: TC=... URP=... SRP=...` when
  the guest turns it on.

## Not yet

* Access-fault exceptions. A missing or protected page is logged
  (`[MMUJIT] fault: ...`, first 16, all with `PISTORM_MMU_JIT_DEBUG=1`);
  the read returns 0 and the write is dropped. Guests that page on demand
  or catch faults (MiNT memory protection, Basilisk II's checks) need
  this.
* Phase 2: a translated inline fast path, so compiled accesses to mapped
  RAM no longer call a function.
* A compiled block is assumed to sit in physically contiguous memory.
* The 68030 MMU (PMOVE, its own table format) - Basilisk II on a 68030.
* PTEST/PLPA do not use the layer.
