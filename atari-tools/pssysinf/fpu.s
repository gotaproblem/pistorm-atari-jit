/* PSSYSINF: CO-PROCESSOR for a 68060. SysInfo's list stops at _FPU 9
 * (68040 + SFP004) and prints nothing past it; this takes over its last
 * case (d0 = the _FPU cookie's high word) and adds the 68060's own FPU:
 * 16 (bit 4), and 17 with an SFP004 as well. */
	.text
fpu:	cmp.w	#9,%d0
	bne.s	1f
	lea	s_40s(%pc),%a2
	moveq	#14,%d0
	jmp	-21046(%a4)
1:	cmp.w	#16,%d0
	bne.s	2f
	lea	s_60(%pc),%a2
	moveq	#18,%d0
	jmp	-21046(%a4)
2:	cmp.w	#17,%d0
	bne.s	3f
	lea	s_60s(%pc),%a2
	moveq	#14,%d0
	jmp	-21046(%a4)
3:	rts
s_40s:	.ascii	"68040 + SFP004"
s_60:	.ascii	"68060 INTERNAL FPU"
s_60s:	.ascii	"68060 + SFP004"
	.even
