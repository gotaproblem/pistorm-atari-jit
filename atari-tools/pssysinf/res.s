/* PSSYSINF: RESOLUTION / COLOURS / VIDEO, in place of SysInfo's LONG
 * STACKFRAME, RESOLUTION and COLORS rows (and its SCREENMEMORY figure).
 * From the VDI the program already has open (GFA keeps its workstation
 * handle at 1614(a6)): vq_extnd 0 for the size, 1 for the planes. The
 * video hardware from the cookies: SupV SUPERVIDEL, fVDI FVDI, _VDO 3
 * VIDEL, 2 TT SHIFTER, 1 STE SHIFTER, else ST SHIFTER.
 * GFA's own runtime does the placing and printing (a4/a5/a6 relative,
 * as the code it replaces): -14556 LOCATE(d0 row, d1 col), -23012 next
 * row (a0 = the row variable), -32242 a variable's value (a0), -21042 /
 * -21046 print a2[d0]. */
	.text
res:	movem.l	%d1-%d7/%a0-%a3,-(%sp)
	/* SysInfo's right-hand column, as the replaced code set it */
	move.l	-32760(%a5),%a0
	move.w	#0xac00,(%a0)+
	clr.l	(%a0)+
	move.w	#0x0404,(%a0)+
	/* the VDI: size, then planes */
	lea	contrl(%pc),%a0
	move.w	#102,(%a0)		/* vq_extnd */
	clr.w	2(%a0)
	move.w	#1,6(%a0)
	move.w	1614(%a6),12(%a0)	/* GFA's handle */
	lea	intin(%pc),%a1
	clr.w	(%a1)
	bsr	vdi
	lea	intout(%pc),%a1
	lea	vals(%pc),%a2
	move.w	0(%a1),%d0
	addq.w	#1,%d0
	move.w	%d0,(%a2)		/* width */
	move.w	2(%a1),%d0
	addq.w	#1,%d0
	move.w	%d0,2(%a2)		/* height */
	lea	intin(%pc),%a1
	move.w	#1,(%a1)
	bsr	vdi
	lea	intout(%pc),%a1
	lea	vals(%pc),%a2
	move.w	8(%a1),4(%a2)		/* planes */
	pea	cookies(%pc)
	move.w	#38,-(%sp)
	trap	#14			/* Supexec(cookies): vals+6 = video */
	addq.l	#6,%sp

	/* row 1: RESOLUTION     : W*H */
	bsr	locate
	lea	l_res(%pc),%a2
	moveq	#17,%d0
	jsr	-21042(%a4)
	bsr	nextrow
	move.w	vals(%pc),%d0
	bsr	pnum
	lea	s_x(%pc),%a2
	moveq	#1,%d0
	jsr	-21042(%a4)
	move.w	vals+2(%pc),%d0
	bsr	pnum
	bsr	endl

	/* row 2: COLOURS        : N (B-BIT) */
	bsr	locate
	lea	l_col(%pc),%a2
	moveq	#17,%d0
	jsr	-21042(%a4)
	bsr	nextrow
	moveq	#0,%d1
	move.w	vals+4(%pc),%d1		/* planes */
	move.l	#16777216,%d0
	cmp.w	#16,%d1
	bhi.s	2f
	move.l	#65536,%d0
	cmp.w	#16,%d1
	beq.s	2f
	move.l	#32768,%d0
	cmp.w	#15,%d1
	beq.s	2f
	moveq	#1,%d0
	lsl.l	%d1,%d0
2:	bsr	pnuml
	lea	s_open(%pc),%a2
	moveq	#2,%d0
	jsr	-21042(%a4)
	moveq	#0,%d0
	move.w	vals+4(%pc),%d0
	bsr	pnuml
	lea	s_bit(%pc),%a2
	moveq	#5,%d0
	jsr	-21042(%a4)
	bsr	endl

	/* row 3: VIDEO          : ... */
	bsr	locate
	lea	l_vid(%pc),%a2
	moveq	#17,%d0
	jsr	-21042(%a4)
	bsr	nextrow
	move.w	vals+6(%pc),%d1		/* 0..5 */
	add.w	%d1,%d1
	lea	vnames(%pc),%a2
	move.w	0(%a2,%d1.w),%d0
	moveq	#0,%d2
	move.b	%d0,%d2
	lsr.w	#8,%d0
	add.w	%d0,%a2
	move.l	%d2,%d0
	jsr	-21046(%a4)

	/* SCREENMEMORY, row 4 of the right-hand column, as SysInfo had it */
	move.l	-32760(%a5),%a0
	jsr	-32242(%a4)
	move.l	%d0,%d1
	moveq	#4,%d0
	jsr	-14556(%a4)
	lea	l_scr(%pc),%a2
	moveq	#21,%d0
	jsr	-21042(%a4)
	move.w	vals(%pc),%d0		/* width * height * planes / 8 */
	mulu.w	vals+2(%pc),%d0
	moveq	#0,%d1
	move.w	vals+4(%pc),%d1
	bsr	mul32			/* d0 = d0 * d1 */
	lsr.l	#3,%d0
	moveq	#9,%d1			/* right-aligned in 9 */
	bsr	utoa
	move.l	%d0,%d3
	moveq	#9,%d2
	sub.l	%d3,%d2
	ble.s	4f
	lea	pad(%pc),%a2		/* the spaces first */
	move.l	%d2,%d0
	jsr	-21042(%a4)
4:	lea	numbuf(%pc),%a2
	move.l	%d3,%d0
	jsr	-21042(%a4)
	lea	s_bytes(%pc),%a2
	moveq	#6,%d0
	jsr	-21046(%a4)
	movem.l	(%sp)+,%d1-%d7/%a0-%a3
	rts

locate:	move.l	-32764(%a5),%a0
	jsr	-32242(%a4)
	moveq	#2,%d1
	jmp	-14556(%a4)
nextrow: move.l	-32764(%a5),%a0
	jmp	-23012(%a4)
endl:	lea	s_nl(%pc),%a2
	moveq	#1,%d0
	jmp	-21046(%a4)

/* print d0.w / d0.l as a decimal number */
pnum:	and.l	#0xffff,%d0
pnuml:	bsr	utoa
	lea	numbuf(%pc),%a2
	jmp	-21042(%a4)

/* d0.l -> numbuf, d0 = length */
utoa:	lea	numbuf+12(%pc),%a0
	moveq	#0,%d2
1:	move.l	%d0,%d1			/* d0 / 10 in two halves */
	clr.w	%d1
	swap	%d1
	divu.w	#10,%d1
	move.w	%d1,%d3			/* high quotient */
	move.w	%d0,%d1
	divu.w	#10,%d1			/* (rem:low) / 10 */
	swap	%d1
	move.b	%d1,%d4			/* remainder */
	swap	%d1
	swap	%d3
	move.w	%d1,%d3
	move.l	%d3,%d0			/* quotient */
	add.b	#'0',%d4
	move.b	%d4,-(%a0)
	addq.w	#1,%d2
	tst.l	%d0
	bne.s	1b
	lea	numbuf(%pc),%a1
	move.w	%d2,%d1
	subq.w	#1,%d1
2:	move.b	(%a0)+,(%a1)+
	dbf	%d1,2b
	moveq	#0,%d0
	move.w	%d2,%d0
	rts

/* d0.l * d1.w (d1 small) -> d0.l */
mul32:	move.l	%d0,%d2
	swap	%d2
	mulu.w	%d1,%d2
	swap	%d2
	clr.w	%d2
	mulu.w	%d1,%d0
	add.l	%d2,%d0
	rts

vdi:	lea	vpb(%pc),%a0
	lea	contrl(%pc),%a1
	move.l	%a1,(%a0)
	lea	intin(%pc),%a1
	move.l	%a1,4(%a0)
	lea	ptsin(%pc),%a1
	move.l	%a1,8(%a0)
	lea	intout(%pc),%a1
	move.l	%a1,12(%a0)
	lea	ptsout(%pc),%a1
	move.l	%a1,16(%a0)
	move.l	%a0,%d1
	moveq	#115,%d0
	trap	#2
	rts

/* supervisor: the video hardware from the cookie jar -> vals+6 */
cookies: lea	vals+6(%pc),%a2
	clr.w	(%a2)			/* 0 ST SHIFTER */
	move.l	0x5a0.w,%d0
	beq.s	9f
	move.l	%d0,%a0
	moveq	#0,%d3			/* _VDO */
	moveq	#0,%d4			/* fVDI */
	moveq	#0,%d5			/* SupV */
1:	move.l	(%a0)+,%d0
	beq.s	3f
	move.l	(%a0)+,%d1
	cmp.l	#0x5f56444f,%d0		/* _VDO */
	bne.s	2f
	move.l	%d1,%d3
	swap	%d3
2:	cmp.l	#0x66564449,%d0		/* fVDI */
	bne.s	21f
	moveq	#1,%d4
21:	cmp.l	#0x53757056,%d0		/* SupV */
	bne.s	1b
	moveq	#1,%d5
	bra.s	1b
3:	moveq	#5,%d0			/* SUPERVIDEL */
	tst.w	%d5
	bne.s	8f
	moveq	#4,%d0			/* FVDI */
	tst.w	%d4
	bne.s	8f
	moveq	#3,%d0			/* VIDEL */
	cmp.w	#3,%d3
	beq.s	8f
	moveq	#2,%d0			/* TT */
	cmp.w	#2,%d3
	beq.s	8f
	moveq	#1,%d0			/* STE */
	cmp.w	#1,%d3
	beq.s	8f
	moveq	#0,%d0
8:	move.w	%d0,(%a2)
9:	rts

l_res:	.ascii	"RESOLUTION     : "
l_col:	.ascii	"COLOURS        : "
l_vid:	.ascii	"VIDEO          : "
l_scr:	.ascii	"SCREENMEMORY        :"
s_x:	.ascii	"*"
s_open:	.ascii	" ("
s_bit:	.ascii	"-BIT)"
s_bytes: .ascii	" Bytes"
s_nl:	.ascii	" "
pad:	.ascii	"         "
vnames:	.byte	v0-vnames, 10, v1-vnames, 11, v2-vnames, 10
	.byte	v3-vnames, 5, v4-vnames, 4, v5-vnames, 10
v0:	.ascii	"ST SHIFTER"
v1:	.ascii	"STE SHIFTER"
v2:	.ascii	"TT SHIFTER"
v3:	.ascii	"VIDEL"
v4:	.ascii	"FVDI"
v5:	.ascii	"SUPERVIDEL"
	.even
vals:	.word	0, 0, 0, 0
numbuf:	.space	14
vpb:	.space	20
contrl:	.space	24
intin:	.space	4
ptsin:	.space	4
intout:	.space	114
ptsout:	.space	24
