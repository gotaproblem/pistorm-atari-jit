| Mid-line palette write by MOVE.L: its first word lands a bus cycle
| before its second. Every pixel is colour index 6. Lines alternate:
|   A: colour 6 blue at the line start, MOVE.W of red to colour 6 at 168
|      (lands at 172);
|   B: colour 6 blue at the line start, MOVE.L red:black to colours 6/7
|      at 168: 12 cycles, colour 6 in the first word, at 168 + 4 = 172.
| Real ST: every row blue on the left, red from the same x on.
    .include "common.s"
    lea     SCR,%a0                 | every pixel colour 6: planes 1-2 set
    move.w  #3999,%d0
1:  move.w  #0x0000,(%a0)+
    move.w  #0xffff,(%a0)+
    move.w  #0xffff,(%a0)+
    move.w  #0x0000,(%a0)+
    dbra    %d0,1b
    lea     vbl(%pc),%a0
    move.l  %a0,0x70:w
    move.w  #0x2300,%sr
    lea     VCLO,%a0
    lea     PAL+12,%a2
    move.w  #0x007,%d2
    move.w  #0x700,%d3
    move.l  #0x07000000,%d4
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
    .rept 40
    nop                             | 160
    .endr
    move.l  %d4,(%a2)               | 12: colour 6 lands at 172
    .rept 80
    nop                             | 320
    .endr
    dbra    %d7,2b                  | 10, 12 on the ST bus -> 512
    move.w  #0x2300,%sr
    bra     main
vbl: move.w #0x000,PAL
    move.w  #1,FLAG:w
    rte
