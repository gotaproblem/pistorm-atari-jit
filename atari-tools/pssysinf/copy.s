/* PSSYSINF: " PISTORM" on the end of the copyright line. Called (jsr) in
 * place of SysInfo's "moveq #3,d1 / jsr TEXT(-22490)": a0 is the line's
 * string, d2 its x. GFA's own string calls make the new one (-19530 a
 * temporary from a2[d0], -25492 a1 + a0), then TEXT prints it at y 3. */
	.text
copy:	move.l	%d2,-(%sp)
	move.l	%a0,-(%sp)
	lea	s_ps(%pc),%a2
	moveq	#8,%d0
	jsr	-19530(%a4)		/* a0 = " PISTORM" */
	move.l	(%sp)+,%a1
	jsr	-25492(%a4)		/* a0 = a1 + a0: line + " PISTORM" */
	move.l	(%sp)+,%d2
	moveq	#3,%d1
	jmp	-22490(%a4)		/* TEXT, returns to SysInfo */
s_ps:	.ascii	" PISTORM"
	.even
