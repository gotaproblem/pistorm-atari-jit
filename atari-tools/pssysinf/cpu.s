/* PSSYSINF: PROCESSOR 68060. SysInfo knows _CPU 0, 10, 20, 30 and 40 and
 * prints UNKNOWN for anything else; this replaces that UNKNOWN (d0 still
 * holds the _CPU value) and prints 68060 for 60. GFA's print (no new line: mmu.s ends the row), as the
 * code it replaces. */
	.text
cpu:	lea	s_060(%pc),%a2
	cmp.w	#60,%d0
	beq.s	1f
	lea	s_unk(%pc),%a2
	moveq	#7,%d0
	jmp	-21042(%a4)
1:	moveq	#5,%d0
	jmp	-21042(%a4)
s_060:	.ascii	"68060"
s_unk:	.ascii	"UNKNOWN"
	.even
