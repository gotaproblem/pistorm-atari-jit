/* PSSYSINF: the MMU on the PROCESSOR row - ", MMU OFF", ", MMU ON" (full
 * emulation) or ", MMU JIT" - from PSCTRL GETINT 9 (PS_CFG_MMU). Every
 * PROCESSOR value now prints without ending the row; this ends it. It
 * runs where SysInfo goes next (0x12f2), and does the first thing that
 * code did - fetch the row variable's value - as its tail call. Without
 * the PiStorm's answer the row just ends. */
	.text
mmu:	movem.l	%d1-%d7/%a0-%a3,-(%sp)
	pea	getmmu(%pc)
	move.w	#38,-(%sp)
	trap	#14			/* Supexec(getmmu) -> d0 */
	addq.l	#6,%sp
	lea	s_none(%pc),%a2
	moveq	#1,%d1
	cmp.l	#2,%d0
	bhi.s	1f			/* no answer (or -1) */
	add.w	%d0,%d0
	lea	tab(%pc),%a2
	move.w	0(%a2,%d0.w),%d0
	moveq	#0,%d1
	move.b	%d0,%d1
	lsr.w	#8,%d0
	add.w	%d0,%a2
1:	move.l	%d1,%d0
	jsr	-21046(%a4)		/* print, end of row */
	movem.l	(%sp)+,%d1-%d7/%a0-%a3
	move.l	-32764(%a5),%a0		/* what 0x12f2 did */
	jmp	-32242(%a4)

/* supervisor: PSCTRL GETINT 9, -1 without NatFeats */
getmmu:	move.l	0x10.w,%a1
	lea	illh(%pc),%a0
	move.l	%a0,0x10.w
	move.l	%sp,%a3
	moveq	#-1,%d5
	pea	nfname(%pc)
	subq.l	#4,%sp
	.word	0x7300			/* NF_ID("PSCTRL") */
	addq.l	#8,%sp
	tst.l	%d0
	beq.s	2f
	pea	9.w			/* PS_CFG_MMU */
	addq.l	#1,%d0			/* sub-op 1: GETINT */
	move.l	%d0,-(%sp)
	subq.l	#4,%sp
	.word	0x7301
	lea	12(%sp),%sp
	move.l	%d0,%d5
2:	move.l	%a1,0x10.w
	move.l	%d5,%d0
	rts
illh:	move.l	%a3,%sp
	bra.s	2b

tab:	.byte	m0-tab, 9, m1-tab, 8, m2-tab, 9
m0:	.ascii	", MMU OFF"
m1:	.ascii	", MMU ON"
m2:	.ascii	", MMU JIT"
nfname:	.asciz	"PSCTRL"
s_none:	.ascii	" "
	.even
