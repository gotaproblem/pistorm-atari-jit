# FPULOOP.PRG - the PSCTRL Bench FPU loop, forever

The exact loop body of apj-os-tools psctrl/psbench_fpu.c
(fmul/fadd/fmul/fadd fp1-fp4 into fp0, subq.l #1,d0, bne), run in
batches of 1,000,000 until a key is pressed. Lets tools/jit-dump.sh
sample the compiled FPU loop for as long as it likes (the Bench run
itself is only ~0.4 s).

Built by mk.py (hand-assembled, no m68k toolchain needed; 82-byte
text, PC-independent, no relocations).
