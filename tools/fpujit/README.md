# FPUJIT.PRG - the JIT's FPU code against the interpreter

Runs each test routine 2000 times. The JIT translates a block only after
it has run a few times, so the first call goes through the interpreter and
the last through JIT-compiled code; the 16 result longs of the two are
compared and every one that differs is printed (`i` interpreter, `j` JIT).
Output on screen and in `FPUJIT.TXT` beside the program.

The routines copy the FPU instruction forms bench.prg (arasys16, a Falcon
3D benchmark) uses: its projection and transform loops, its edge setup
with variables kept in the code, fmove.l/.w to Dn, fint/fintrz, fcmp/ftst
with fbcc, immediates and memory singles, an FP loop, extended-precision
immediates and the indexed forms. Program flags 7, so
it loads into TT-RAM like bench.prg. Run it with compfpu on.

Build: `sh mk.sh` (m68k-linux-gnu binutils, python3; mkprg.py writes the
TOS header and relocation table).
