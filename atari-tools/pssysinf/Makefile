# PSSYSINF.PRG - HWAM SysInfo (1993, freeware) patched for the PiStorm.
# Needs binutils-m68k-linux-gnu and python3. See patch.py for every change.

S = mhz blit type res copy cpu fpu mmu

PSSYSINF.PRG: sysinfo-unpacked.prg patch.py $(S:%=%.s)
	for s in $(S); do m68k-linux-gnu-as -m68000 $$s.s -o $$s.o && m68k-linux-gnu-objcopy -O binary $$s.o $$s.bin || exit 1; done
	python3 patch.py sysinfo-unpacked.prg $@
	rm -f $(S:%=%.o) $(S:%=%.bin)

clean:
	rm -f $(S:%=%.o) $(S:%=%.bin)

.PHONY: clean
