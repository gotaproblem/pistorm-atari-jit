| Mid-line palette writes by MOVEM (Spectrum-512 / Photochrome style).
| Every pixel is colour index 7. Lines alternate:
|   A: colour 7 blue at the line start, MOVE.W of red to colour 7 at 168
|      (lands at 172);
|   B: colour 7 blue at the line start, MOVEM.L a3-a6 to $FF8240 at 136:
|      colours 0..7 word by word, colour 7 last - 8 + 7*4 = 36 cycles in,
|      also at 172.
| Real ST: every row blue on the left, red from the same x on. A box that
| stamps all of a MOVEM's writes at one cycle draws B rows red 28 pixels
| early.
    .include "common.s"
    lea     SCR,%a0                 | every pixel colour 7: planes 0-2 set
    move.w  #3999,%d0
1:  move.w  #0xffff,(%a0)+
    move.w  #0xffff,(%a0)+
    move.w  #0xffff,(%a0)+
    move.w  #0x0000,(%a0)+
    dbra    %d0,1b
    lea     vbl(%pc),%a0
    move.l  %a0,0x70:w
    move.w  #0x2300,%sr
    lea     VCLO,%a0
    lea     PAL,%a1
    lea     PAL+14,%a2
    move.w  #0x007,%d2
    move.w  #0x700,%d3
    suba.l  %a3,%a3                 | colours 0-5 black, 6 black, 7 red
    suba.l  %a4,%a4
    suba.l  %a5,%a5
    movea.l #0x700,%a6
main:
    tst.w   FLAG:w
    beq.s   main
    clr.w   FLAG:w
    move.w  #0x2700,%sr
    moveq   #0,%d0
1:  move.b  (%a0),%d0
    beq.s   1b
    moveq   #24,%d1
    sub.w   %d0,%d1
    lsl.w   %d1,%d1                 | 6 + 2n cycles: absorbs the jitter
    move.w  #98,%d7
2:  move.w  %d2,(%a2)               | A: 8
    .rept 40
    nop                             | 160
    .endr
    move.w  %d3,(%a2)               | 8: red lands at 172
    .rept 84
    nop                             | 336 -> 512
    .endr
    move.w  %d2,(%a2)               | B: 8
    .rept 32
    nop                             | 128
    .endr
    movem.l %a3-%a6,(%a1)           | 8 + 32: colour 7 lands at 136+36 = 172
    .rept 81
    nop                             | 324
    .endr
    dbra    %d7,2b                  | 10, 12 on the ST bus -> 512
    move.w  #0x2300,%sr
    bra     main
vbl: move.w #0x000,PAL
    move.w  #1,FLAG:w
    rte
