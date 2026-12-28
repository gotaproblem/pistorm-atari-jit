| FPUJIT.PRG - the JIT's FPU code against the interpreter's, on the Atari.
|
| Each test routine below is called 2000 times. The JIT translates a block
| only after it has run a few times (optcount 4), so the FIRST call runs in
| the interpreter and the LAST one in JIT-compiled code. The 16 longs each
| routine leaves at (a1) are kept from both calls and compared; every long
| that differs is printed, i = interpreter, j = JIT. Results go to the
| screen and to FPUJIT.TXT in the current directory.
|
| The routines copy the instruction forms bench.prg (arasys16) uses and,
| like it, keep variables inside the code (stores into code pages).
| Built by mk.sh. Prg flags 7: loads into TT-RAM, like bench.prg.

	.text
start:
	move.l	4(%sp),%a5
	lea	stack_top,%sp
	move.w	#0,-(%sp)
	pea	fname
	move.w	#0x3c,-(%sp)		| Fcreate
	trap	#1
	addq.l	#8,%sp
	move.w	%d0,fh
	lea	s_title,%a0
	bsr	out_str

	lea	tests,%a4
tloop:
	move.l	(%a4)+,%a3		| name
	tst.l	%a3
	beq	done
	move.l	(%a4)+,%a2		| code
	move.w	#1999,%d6
	moveq	#0,%d5
iter:
	lea	outbuf,%a1
	moveq	#15,%d0
1:	clr.l	(%a1)+
	dbf	%d0,1b
	lea	outbuf,%a1
	movem.l	%d5-%d6/%a2-%a6,-(%sp)
	jsr	(%a2)
	movem.l	(%sp)+,%d5-%d6/%a2-%a6
	tst.w	%d5
	bne	2f
	lea	outbuf,%a0
	lea	first,%a1
	moveq	#15,%d0
3:	move.l	(%a0)+,(%a1)+
	dbf	%d0,3b
	moveq	#1,%d5
2:	dbf	%d6,iter

	move.l	%a3,%a0
	bsr	out_str
	lea	first,%a0
	lea	outbuf,%a1
	moveq	#0,%d4
	moveq	#15,%d0
4:	cmp.l	(%a0)+,(%a1)+
	beq	5f
	addq.l	#1,%d4
5:	dbf	%d0,4b
	tst.l	%d4
	bne	6f
	lea	s_ok,%a0
	bsr	out_str
	bra	tloop
6:	lea	s_diff,%a0
	bsr	out_str
	moveq	#0,%d3
7:	lea	first,%a0
	lea	outbuf,%a1
	move.l	(%a0,%d3.l*4),%d1
	move.l	(%a1,%d3.l*4),%d2
	cmp.l	%d1,%d2
	beq	8f
	lea	line,%a0
	move.b	#' ',(%a0)+
	move.b	#' ',(%a0)+
	move.l	%d3,%d0
	bsr	hex2
	move.b	#':',(%a0)+
	move.b	#' ',(%a0)+
	move.b	#'i',(%a0)+
	move.b	#' ',(%a0)+
	move.l	%d1,%d0
	bsr	hex8
	move.b	#' ',(%a0)+
	move.b	#'j',(%a0)+
	move.b	#' ',(%a0)+
	move.l	%d2,%d0
	bsr	hex8
	move.b	#13,(%a0)+
	move.b	#10,(%a0)+
	clr.b	(%a0)
	lea	line,%a0
	bsr	out_str
8:	addq.l	#1,%d3
	cmp.l	#16,%d3
	blt	7b
	bra	tloop

done:
	lea	s_done,%a0
	bsr	out_str
	move.w	fh,%d0
	bmi	9f
	move.w	%d0,-(%sp)
	move.w	#0x3e,-(%sp)		| Fclose
	trap	#1
	addq.l	#4,%sp
9:	move.w	#1,-(%sp)		| Cconin
	trap	#1
	addq.l	#2,%sp
	clr.w	-(%sp)
	trap	#1

| a0 = string: to the screen and the file
out_str:
	movem.l	%d0-%d2/%a0-%a2,-(%sp)
	move.l	%a0,%a2
	move.l	%a0,-(%sp)
	move.w	#9,-(%sp)		| Cconws
	trap	#1
	addq.l	#6,%sp
	move.w	fh,%d0
	bmi	2f
	move.l	%a2,%a0
	moveq	#0,%d1
1:	tst.b	(%a0)+
	beq	3f
	addq.l	#1,%d1
	bra	1b
3:	move.l	%a2,-(%sp)
	move.l	%d1,-(%sp)
	move.w	%d0,-(%sp)
	move.w	#0x40,-(%sp)		| Fwrite
	trap	#1
	lea	12(%sp),%sp
2:	movem.l	(%sp)+,%d0-%d2/%a0-%a2
	rts

| d0 -> hex digits at (a0)+: hex8 all 8, hex2 the low byte
hex8:	moveq	#7,%d7
	bra	hexn
hex2:	ror.l	#8,%d0
	moveq	#1,%d7
hexn:	move.l	%d1,-(%sp)
1:	rol.l	#4,%d0
	move.l	%d0,%d1
	and.w	#15,%d1
	move.b	hexd(%pc,%d1.w),(%a0)+
	dbf	%d7,1b
	move.l	(%sp)+,%d1
	rts
hexd:	.ascii	"0123456789ABCDEF"

| ---------------------------------------------------------------- tests
| a1 = 16 longs out. Any register but a7 may be used.

| bench.prg's projection loop (its text $1E): x*s/z+cx, y*s/z+cy
t_proj:
	move.l	%a1,%a2
	lea	pin(%pc),%a1
	fmove.s	#0x40000000,%fp3	| 2.0
	fmove.s	#0x43200000,%fp4	| 160.0
	fmove.s	#0x42c80000,%fp5	| 100.0
	moveq	#3,%d7
1:	fmove.s	(%a1)+,%fp0
	fmove.s	(%a1)+,%fp1
	fmove.s	(%a1)+,%fp2
	fmul.x	%fp3,%fp0
	fmul.x	%fp3,%fp1
	fdiv.x	%fp2,%fp0
	fdiv.x	%fp2,%fp1
	fadd.x	%fp4,%fp0
	fadd.x	%fp5,%fp1
	fmove.s	%fp0,(%a2)+
	fmove.s	%fp1,(%a2)+
	fmove.s	%fp2,(%a2)+
	dbf	%d7,1b
	rts

| bench.prg's transform (its text $240-$366): translation into a variable
| in the code, the matrix as singles into D0-D5, then per point
| x' = (x+tx)*m0 + (y+ty)*m1 + (z+tz)*m2 ... through a6
t_xform:
	move.l	%a1,%a4
	fmove.s	mtx+48,%fp5
	fmove.s	mtx+52,%fp6
	fmove.s	mtx+56,%fp7
	fmove.s	toff,%fp0
	fmove.s	toff+4,%fp1
	fmove.s	toff+8,%fp2
	fadd.x	%fp0,%fp5
	fadd.x	%fp1,%fp6
	fadd.x	%fp2,%fp7
	fmove.s	%fp5,xf_tx
	lea	mtx,%a5
	fmove.s	(%a5)+,%fp0
	fmove.s	%fp0,%d0
	fmove.s	(%a5)+,%fp0
	fmove.s	%fp0,%d1
	fmove.s	(%a5)+,%fp0
	fmove.s	%fp0,%d2
	fmove.s	(%a5)+,%fp0
	fmove.s	%fp0,%d3
	movem.l	%d0-%d3,-(%sp)
	lea	pin(%pc),%a1
	lea	xout,%a2
	lea	mtx,%a5
	moveq	#3,%d7
1:	move.l	%a5,%a6
	fmove.s	(%a1)+,%fp0
	fmove.s	(%a1)+,%fp1
	fmove.s	(%a1)+,%fp2
	fadd.x	%fp5,%fp0
	fadd.x	%fp6,%fp1
	fadd.x	%fp7,%fp2
	fmove.s	(%a6)+,%fp3
	fmove.s	(%a6)+,%fp4
	fmove.s	(%a6)+,%fp5
	fmul.x	%fp0,%fp3
	fmul.x	%fp1,%fp4
	fmul.x	%fp2,%fp5
	fadd.x	%fp3,%fp4
	fadd.x	%fp4,%fp5
	fmove.s	%fp5,(%a2)+
	fmove.s	(%a6)+,%fp3
	fmove.s	(%a6)+,%fp4
	fmove.s	(%a6)+,%fp5
	fmul.x	%fp0,%fp3
	fmul.x	%fp1,%fp4
	fmul.x	%fp2,%fp5
	fadd.x	%fp3,%fp4
	fadd.x	%fp4,%fp5
	fmove.s	%fp5,(%a2)+
	fmove.s	(%a6)+,%fp3
	fmove.s	(%a6)+,%fp4
	fmove.s	(%a6)+,%fp5
	fmul.x	%fp0,%fp3
	fmul.x	%fp1,%fp4
	fmul.x	%fp2,%fp5
	fadd.x	%fp3,%fp4
	fadd.x	%fp4,%fp5
	fmove.s	%fp5,(%a2)+
	fmove.s	mtx+48,%fp5
	fmove.s	xf_tx,%fp5
	dbf	%d7,1b
	movem.l	(%sp)+,%d0-%d3
	lea	xout,%a0
	moveq	#11,%d7
2:	move.l	(%a0)+,(%a4)+
	dbf	%d7,2b
	move.l	%d0,(%a4)+
	move.l	%d1,(%a4)+
	move.l	%d2,(%a4)+
	move.l	%d3,(%a4)+
	rts
xf_tx:	.long	0
mtx:	.long	0x3f800000, 0x00000000, 0x3f000000	| 1 0 .5
	.long	0x00000000, 0x3f800000, 0xbf000000	| 0 1 -.5
	.long	0x3e800000, 0x3f400000, 0x3f800000	| .25 .75 1
	.long	0x40000000, 0xc0400000, 0x41200000	| translation 2 -3 10
toff:	.long	0x3f800000, 0x3f800000, 0x3f800000	| 1 1 1

| fmove.l / fmove.w FPn,Dn: rounding to an integer (FPCR nearest)
t_fmovel:
	lea	vals(%pc),%a0
	moveq	#7,%d7
1:	fmove.s	(%a0)+,%fp1
	fmove.l	%fp1,%d0
	move.l	%d0,(%a1)+
	dbf	%d7,1b
	lea	vals(%pc),%a0
	moveq	#7,%d7
2:	fmove.s	(%a0)+,%fp1
	moveq	#-1,%d0
	fmove.w	%fp1,%d0
	move.l	%d0,(%a1)+
	dbf	%d7,2b
	rts

t_fint:
	lea	vals(%pc),%a0
	moveq	#7,%d7
1:	fmove.s	(%a0)+,%fp1
	fint.x	%fp1,%fp2
	fmove.s	%fp2,(%a1)+
	dbf	%d7,1b
	lea	vals(%pc),%a0
	moveq	#7,%d7
2:	fmove.s	(%a0)+,%fp1
	fintrz.x %fp1,%fp2
	fmove.s	%fp2,(%a1)+
	dbf	%d7,2b
	rts

| bench.prg's edge setup (its text $2F1A-$3020), variables in the code
t_raster:
	fmove.s	#0x40400000,%fp7	| 3.0
	fmove.s	#0x3f800000,%fp0	| 1.0
	fmove.s	#0x40000000,%fp6	| 2.0
	fsub.x	%fp0,%fp7
	fadd.s	#0x322bcc77,%fp6	| 1e-8
	fdiv.x	%fp6,%fp7
	fmove.s	%fp7,v_f0
	fmove.s	%fp0,v_c4
	fmove.s	#0x3e99999a,%fp1	| 0.3
	fmove.s	%fp1,v_c8
	fmove.s	v_f0,%fp0
	fcmp.s	v_e8,%fp0
	fbgt	1f
	moveq	#1,%d1
	bra	2f
1:	moveq	#2,%d1
2:	move.l	%d1,(%a1)+
	fmove.s	v_c4,%fp0
	fmove.s	v_c8,%fp3
	fmove.s	#0x3f800000,%fp1
	fsub.x	%fp3,%fp1
	fintrz.x %fp3,%fp2
	fadd.x	%fp2,%fp1
	fmove.s	v_f0,%fp2
	fmul.x	%fp2,%fp1
	fadd.x	%fp1,%fp0
	fmul.s	#0x47800000,%fp0	| 65536.0
	fint.x	%fp0,%fp1
	fmove.l	%fp1,%d0
	fmul.s	#0x47800000,%fp2
	fint.x	%fp2,%fp0
	fmove.l	%fp0,%d2
	move.l	%d0,(%a1)+
	move.l	%d2,(%a1)+
	fmove.s	%fp7,(%a1)+
	fmove.s	%fp1,(%a1)+
	fmove.s	%fp2,(%a1)+
	move.l	v_f0,(%a1)+
	move.l	v_c4,(%a1)+
	move.l	v_c8,(%a1)+
	rts
v_c4:	.long	0
v_c8:	.long	0
v_e8:	.long	0x3e800000		| 0.25
v_f0:	.long	0

| fcmp / ftst + the fbcc bench.prg uses; a long per pair, a bit per branch
t_cmp:
	lea	cmpv(%pc),%a0
	moveq	#5,%d7
1:	fmove.s	(%a0)+,%fp0
	fmove.s	(%a0)+,%fp1
	moveq	#0,%d0
	fcmp.x	%fp1,%fp0
	fbgt	2f
	bra	3f
2:	bset	#0,%d0
3:	fcmp.x	%fp1,%fp0
	fblt	2f
	bra	3f
2:	bset	#1,%d0
3:	fcmp.x	%fp1,%fp0
	fbge	2f
	bra	3f
2:	bset	#2,%d0
3:	fcmp.x	%fp1,%fp0
	fbeq	2f
	bra	3f
2:	bset	#3,%d0
3:	fcmp.s	-4(%a0),%fp0
	fbgt	2f
	bra	3f
2:	bset	#4,%d0
3:	ftst.x	%fp0
	fblt	2f
	bra	3f
2:	bset	#5,%d0
3:	ftst.x	%fp0
	fbeq	2f
	bra	3f
2:	bset	#6,%d0
3:	move.l	%d0,(%a1)+
	dbf	%d7,1b
	rts

| arithmetic forms: immediates, memory singles, one-operand ops
t_arith:
	fmove.s	#0x40490fdb,%fp0	| pi
	fadd.s	#0x3f000000,%fp0	| +0.5
	fmove.s	%fp0,(%a1)+
	fmul.s	#0x40000000,%fp0	| *2
	fmove.s	%fp0,(%a1)+
	lea	vals(%pc),%a0
	fsub.s	(%a0),%fp0		| -2.5
	fmove.s	%fp0,(%a1)+
	fmove.s	#0x40400000,%fp1
	fdiv.x	%fp1,%fp0		| /3
	fmove.s	%fp0,(%a1)+
	fneg.x	%fp0,%fp2
	fmove.s	%fp2,(%a1)+
	fabs.x	%fp2,%fp3
	fmove.s	%fp3,(%a1)+
	fsqrt.x	%fp3,%fp4
	fmove.s	%fp4,(%a1)+
	fmul.s	4(%a0),%fp4		| * -2.5
	fmove.s	%fp4,(%a1)+
	fmove.x	%fp4,xbuf
	fmove.s	#0,%fp4
	fmove.x	xbuf,%fp5
	fmove.s	%fp5,(%a1)+
	fmove.l	#123456,%fp6
	fmove.s	%fp6,(%a1)+
	move.l	#-77,%d0
	fmove.l	%d0,%fp6
	fmove.s	%fp6,(%a1)+
	fmove.w	#-300,%fp6
	fmove.s	%fp6,(%a1)+
	fmove.s	%fp0,%d0
	move.l	%d0,(%a1)+
	fmovem.x %fp0-%fp1,-(%sp)
	fmove.s	#0,%fp0
	fmove.s	#0,%fp1
	fmovem.x (%sp)+,%fp0-%fp1
	fmove.s	%fp0,(%a1)+
	fmove.s	%fp1,(%a1)+
	fsincos.x %fp0,%fp1:%fp2	| the interpreter does these either way
	fmove.s	%fp2,(%a1)+
	rts

| extended-precision immediates (bench.prg: fmul.x #1.1 and friends) and
| the indexed forms (d8,An,Xn*4)
t_ximm:
	fmove.s	#0x40400000,%fp3	| 3.0
	.word	0xf23c, 0x49a3, 0x3fff, 0x0000, 0x8ccc, 0xcccc, 0xcccc, 0xcccd	| fmul.x #1.1,fp3
	fmove.s	%fp3,(%a1)+
	.word	0xf23c, 0x49a0, 0x3ffd, 0x0000, 0x8000, 0x0000, 0x0000, 0x0000	| fdiv.x #0.25,fp3
	fmove.s	%fp3,(%a1)+
	.word	0xf23c, 0x49a2, 0xc005, 0x0000, 0xc900, 0x0000, 0x0000, 0x0000	| fadd.x #-100.5,fp3
	fmove.s	%fp3,(%a1)+
	.word	0xf23c, 0x49a8, 0x4000, 0x0000, 0xb000, 0x0000, 0x0000, 0x0000	| fsub.x #2.75,fp3
	fmove.s	%fp3,(%a1)+
	.word	0xf23c, 0x4a00, 0x400c, 0x0000, 0xc0e6, 0x0000, 0x0000, 0x0000	| fmove.x #12345.5,fp4
	fmove.s	%fp4,(%a1)+
	moveq	#0,%d0
	.word	0xf23c, 0x4a38, 0x4008, 0x0000, 0xfa00, 0x0000, 0x0000, 0x0000	| fcmp.x #1000.0,fp4
	fbgt	1f
	moveq	#1,%d0
1:	move.l	%d0,(%a1)+
	fcmp.s	#0x447a0000,%fp4	| 1000.0
	fblt	2f
	moveq	#2,%d0
2:	move.l	%d0,(%a1)+
	lea	pin(%pc),%a0
	moveq	#1,%d1
	fmove.s	(%a0,%d1.w*4),%fp0
	fmove.s	%fp0,(%a1)+
	fmove.s	8(%a0,%d1.w*4),%fp0
	fmove.s	%fp0,(%a1)+
	fadd.s	8(%a0,%d1.w*4),%fp0
	fmove.s	%fp0,(%a1)+
	moveq	#3,%d1
	fmove.s	4(%a0,%d1.l),%fp0
	fmove.s	%fp0,(%a1)+
	move.w	#-1234,%d2
	fmove.w	%d2,%fp1
	fmove.s	%fp1,(%a1)+
	fmove.l	4(%a0),%fp1
	fmove.s	%fp1,(%a1)+
	rts

| an FP chain in a dbf loop (loop register retention)
t_loop:
	fmove.s	#0x3f800000,%fp0	| 1.0
	fmove.s	#0x3f7ae148,%fp1	| 0.98
	fmove.s	#0x3dcccccd,%fp2	| 0.1
	fmove.s	#0,%fp3
	move.w	#99,%d7
1:	fmul.x	%fp1,%fp0
	fadd.x	%fp2,%fp0
	fadd.x	%fp0,%fp3
	dbf	%d7,1b
	fmove.s	%fp0,(%a1)+
	fmove.s	%fp3,(%a1)+
	fmove.l	%fp3,%d0
	move.l	%d0,(%a1)+
	rts

	.data
	.even
tests:
	.long	n_proj, t_proj
	.long	n_xform, t_xform
	.long	n_fmovel, t_fmovel
	.long	n_fint, t_fint
	.long	n_raster, t_raster
	.long	n_cmp, t_cmp
	.long	n_arith, t_arith
	.long	n_loop, t_loop
	.long	n_ximm, t_ximm
	.long	0, 0
| 4 points x, y, z
pin:	.long	0x41200000, 0x41a00000, 0x40a00000	| 10 20 5
	.long	0xc1200000, 0x41f00000, 0x40000000	| -10 30 2
	.long	0x42c80000, 0xc2480000, 0x41200000	| 100 -50 10
	.long	0x3f000000, 0x3e800000, 0x3f800000	| .5 .25 1
vals:	.long	0x40200000, 0xc0200000, 0x3fc00000, 0xbfc00000	| 2.5 -2.5 1.5 -1.5
	.long	0x3ecccccd, 0xbf19999a, 0x47f12066, 0xc0f00000	| .4 -.6 123456.8 -7.5
| pairs a, b
cmpv:	.long	0x3f800000, 0x40000000		| 1 2
	.long	0x40000000, 0x3f800000		| 2 1
	.long	0x40000000, 0x40000000		| 2 2
	.long	0xbf800000, 0x00000000		| -1 0
	.long	0x00000000, 0x80000000		| 0 -0
	.long	0x3f800000, 0xbf800000		| 1 -1
n_proj:	.asciz	"projection loop"
n_xform: .asciz	"transform"
n_fmovel: .asciz "fmove.l/.w FPn,Dn"
n_fint:	.asciz	"fint/fintrz"
n_raster: .asciz "edge setup"
n_cmp:	.asciz	"fcmp/ftst/fbcc"
n_arith: .asciz	"arithmetic"
n_loop:	.asciz	"FP loop"
n_ximm:	.asciz	"extended immediates, indexed"
fname:	.asciz	"FPUJIT.TXT"
s_title: .asciz	"FPUJIT - the JIT's FPU against the interpreter (i = interpreter, j = JIT)\r\n"
s_ok:	.asciz	": OK\r\n"
s_diff:	.asciz	": DIFFERENT\r\n"
s_done:	.asciz	"done - press a key\r\n"
	.even
fh:	.word	-1

	.bss
	.even
xbuf:	.space	12
xout:	.space	48
outbuf:	.space	64
first:	.space	64
line:	.space	80
	.space	4096
stack_top:
