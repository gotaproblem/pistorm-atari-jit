/* PSSYSINF: the TYPE line - the machine, then JIT / METAL, and the JIT
 * power: "STE, JIT POWER 8", "FALCON, INTERPRETER", "ST, METAL".
 * Called (jsr) after SysInfo prints the TYPE label; prints the rest of the
 * line, new line included, through GFA's print (a4-relative). Without the
 * PiStorm's answers (PSCTRL GETINT 6 power, 7 engine, 8 machine) it prints
 * SysInfo's own two strings, as before. a4/a5 are GFA's: untouched. */
	.text
type:	movem.l	%d1-%d7/%a0-%a3,-(%sp)
	pea	getall(%pc)
	move.w	#38,-(%sp)
	trap	#14			/* Supexec(getall) */
	addq.l	#6,%sp
	lea	vals(%pc),%a3
	moveq	#-1,%d0
	cmp.l	4(%a3),%d0		/* engine unknown: SysInfo's own text */
	bne.s	pistorm
	lea	-31774(%a5),%a0
	jsr	-25504(%a4)
	lea	-31768(%a5),%a0
	jsr	-25508(%a4)
	bra	out
pistorm: move.l	8(%a3),%d1		/* machine */
	cmp.l	#5,%d1
	bhi.s	ownname			/* none given: SysInfo's name */
	add.w	%d1,%d1
	lea	names(%pc),%a2
	move.w	0(%a2,%d1.w),%d0		/* offset.b length.b */
	moveq	#0,%d2
	move.b	%d0,%d2
	lsr.w	#8,%d0
	add.w	%d0,%a2
	move.l	%d2,%d0
	jsr	-21042(%a4)		/* print, no new line */
	bra.s	engine
ownname: lea	-31774(%a5),%a0
	jsr	-25504(%a4)
	lea	-31768(%a5),%a0
	jsr	-25504(%a4)
engine:	lea	s_comma(%pc),%a2
	moveq	#2,%d0
	jsr	-21042(%a4)
	lea	s_metal(%pc),%a2
	moveq	#5,%d0
	cmp.l	#1,4(%a3)
	beq.s	last
	lea	s_interp(%pc),%a2
	moveq	#11,%d0
	move.l	(%a3),%d1		/* JIT power */
	beq.s	last
	cmp.l	#9,%d1
	bcc.s	last
	add.b	#'0',%d1
	lea	s_jit+10(%pc),%a2
	move.b	%d1,(%a2)		/* "JIT POWER n" */
	lea	s_jit(%pc),%a2
	moveq	#11,%d0
last:	jsr	-21046(%a4)		/* print, new line */
out:	movem.l	(%sp)+,%d1-%d7/%a0-%a3
	rts

/* supervisor: vals = PSCTRL GETINT 6, 7, 8; all -1 without NatFeats */
getall:	lea	vals(%pc),%a2
	moveq	#-1,%d0
	move.l	%d0,(%a2)
	move.l	%d0,4(%a2)
	move.l	%d0,8(%a2)
	move.l	0x10.w,%a1
	lea	illh(%pc),%a0
	move.l	%a0,0x10.w
	move.l	%sp,%a3
	pea	nfname(%pc)
	subq.l	#4,%sp
	.word	0x7300			/* NF_ID("PSCTRL") */
	addq.l	#8,%sp
	tst.l	%d0
	beq.s	done
	addq.l	#1,%d0			/* sub-op 1: GETINT */
	move.l	%d0,%d3
	moveq	#6,%d4
1:	move.l	%d4,-(%sp)
	move.l	%d3,-(%sp)
	subq.l	#4,%sp
	.word	0x7301			/* NF_CALL */
	lea	12(%sp),%sp
	move.l	%d0,(%a2)+
	addq.l	#1,%d4
	cmp.w	#9,%d4
	bne.s	1b
done:	move.l	%a1,0x10.w
	rts
illh:	move.l	%a3,%sp			/* no NatFeats: drop the frame */
	bra.s	done

vals:	.long	-1, -1, -1
names:	.byte	n0-names, 2, n1-names, 3, n2-names, 7
	.byte	n3-names, 6, n4-names, 2, n5-names, 4
n0:	.ascii	"ST"
n1:	.ascii	"STE"
n2:	.ascii	"MEGA ST"
n3:	.ascii	"FALCON"
n4:	.ascii	"TT"
n5:	.ascii	"CT60"
nfname:	.asciz	"PSCTRL"
s_comma: .ascii	", "
s_metal: .ascii	"METAL"
s_interp: .ascii "INTERPRETER"
s_jit:	.ascii	"JIT POWER 0"
	.even
