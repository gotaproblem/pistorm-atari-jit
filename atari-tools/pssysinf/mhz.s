	.text
start:	movem.l	%d1-%a6,-(%sp)
	pea	sup(%pc)
	move.w	#38,-(%sp)
	trap	#14			/* Supexec */
	addq.l	#6,%sp
	movem.l	(%sp)+,%d1-%a6
	rts
sup:	move.l	0x4ba.w,%d2
1:	cmp.l	0x4ba.w,%d2		/* start on a tick edge */
	beq.s	1b
	moveq	#41,%d3
	add.l	%d3,%d2			/* 40 ticks from the edge: 0.2 s */
	moveq	#0,%d3			/* blocks of 256 loops */
2:	move.w	#255,%d0
3:	moveq	#-86,%d1		/* SysInfo's own loop body */
	divu.w	#4369,%d1
	dbf	%d0,3b
	addq.l	#1,%d3
	cmp.l	0x4ba.w,%d2
	bhi.s	2b
	move.l	%d3,%d0			/* MHz = 3 * blocks / 80 */
	add.l	%d3,%d0
	add.l	%d3,%d0
	moveq	#40,%d1
	add.l	%d1,%d0			/* round */
	divu.w	#80,%d0
	bvc.s	4f
	moveq	#-1,%d0			/* over 65535: 65535 */
4:
	move.w	%d0,%d1
	swap	%d0
	move.w	%d1,%d0			/* high word and low word: MHz */
	rts
