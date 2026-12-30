/* PSSYSINF: the BLITTER line - EMULATED, REAL or NOT PRESENT.
 * Called (jsr) from SysInfo's blitter code after its label is printed;
 * prints the value and a new line through GFA's own print (a4-relative),
 * as the code it replaces did. a4/a5 are GFA's and stay untouched.
 * The PiStorm tells emulated from real: PSCTRL GETINT 5 (PS_CFG_BLITTER,
 * 0 none, 1 real, 2 emulated). Elsewhere (no NatFeats, an emulator too
 * old to know index 5) Blitmode(-1) bit 1 decides REAL / NOT PRESENT. */
	.text
blit:	movem.l	%d1-%d7/%a0-%a3,-(%sp)
	move.w	#-1,-(%sp)
	move.w	#64,-(%sp)
	trap	#14			/* Blitmode(-1) */
	addq.l	#4,%sp
	move.w	%d0,%d6
	pea	nfmode(%pc)
	move.w	#38,-(%sp)
	trap	#14			/* Supexec(nfmode) -> d0 */
	addq.l	#6,%sp
	lea	s_emu(%pc),%a2
	moveq	#8,%d1
	cmp.l	#2,%d0
	beq.s	pr
	lea	s_none(%pc),%a2
	moveq	#11,%d1
	tst.l	%d0
	beq.s	pr			/* the PiStorm hides the page */
	btst	#1,%d6
	beq.s	pr
	lea	s_real(%pc),%a2
	moveq	#4,%d1
pr:	move.l	%d1,%d0
	jsr	-21046(%a4)		/* GFA: print a2[d0], new line */
	movem.l	(%sp)+,%d1-%d7/%a0-%a3
	rts

/* supervisor: PSCTRL GETINT 5, -1 when there is no answer. An illegal
 * instruction handler catches the NatFeat opcodes on a machine without
 * them. */
nfmode:	move.l	0x10.w,%a1
	lea	illh(%pc),%a0
	move.l	%a0,0x10.w
	move.l	%sp,%a3
	moveq	#-1,%d5
	pea	nfname(%pc)
	subq.l	#4,%sp
	.word	0x7300			/* NF_ID("PSCTRL") */
	addq.l	#8,%sp
	tst.l	%d0
	beq.s	nfdone
	pea	5.w			/* PS_CFG_BLITTER */
	addq.l	#1,%d0			/* sub-op 1: GETINT */
	move.l	%d0,-(%sp)
	subq.l	#4,%sp
	.word	0x7301			/* NF_CALL */
	lea	12(%sp),%sp
	move.l	%d0,%d5
nfdone:	move.l	%a1,0x10.w
	move.l	%d5,%d0
	rts
illh:	move.l	%a3,%sp			/* drop the frame: no NatFeats */
	bra.s	nfdone

nfname:	.asciz	"PSCTRL"
s_emu:	.ascii	"EMULATED"
s_none:	.ascii	"NOT PRESENT"
s_real:	.ascii	"REAL"
	.even
