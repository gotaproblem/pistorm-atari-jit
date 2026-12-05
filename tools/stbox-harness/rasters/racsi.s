| A real ACSI device through stboxmetal's pass-through (harness --racsi:
| a fake device at ID 1 whose sector k byte i is (k * 7 + i) & 255).
| READ(6) of sector 5 to $20000 with the TOS protocol - DMA address,
| FIFO cleared, sector count 1, command bytes with modes $88/$8A, each
| waited for on GPIP5 - then the status, then the 512 bytes checked.
| Then the same READ to ID 2, where nothing answers: it must time out.
| Colour 0: green both right, red the data wrong, blue ID 1 timed out,
| yellow ID 2 answered.
    .include "common.s"
    lea     0x20000,%a0             | the buffer: $AA, so a no-op shows
    move.w  #255,%d0
1:  move.w  #0xAAAA,(%a0)+
    dbra    %d0,1b
    moveq   #0x28,%d6               | ID 1, READ(6)
    bsr     acsi_read
    bne     t_blue
    lea     0x20000,%a0             | (5 * 7 + i) & 255
    moveq   #35,%d1
    move.w  #511,%d0
2:  cmp.b   (%a0)+,%d1
    bne     t_red
    addq.b  #1,%d1
    dbra    %d0,2b
    move.w  #0x48,%d6               | ID 2: nobody there
    bsr     acsi_read
    beq     t_yellow
    move.w  #0x070,%d7              | green
    bra     show
t_red:    move.w #0x700,%d7
    bra     show
t_blue:   move.w #0x007,%d7
    bra     show
t_yellow: move.w #0x770,%d7
show:
    move.w  %d7,PAL
3:  bra     3b

| d6 = first command byte; Z set = command done, status 0
acsi_read:
    move.l  #0x20000,%d0
    move.b  %d0,0xffff860d:w
    lsr.l   #8,%d0
    move.b  %d0,0xffff860b:w
    lsr.l   #8,%d0
    move.b  %d0,0xffff8609:w
    move.w  #0x190,0xffff8606:w     | FIFO cleared, read direction
    move.w  #0x090,0xffff8606:w
    move.w  #1,0xffff8604:w         | one sector
    move.w  #0x088,0xffff8606:w
    move.w  %d6,0xffff8604:w        | byte 0: ID and opcode
    bsr     wirq
    bne     9f
    move.w  #0x08a,0xffff8606:w
    moveq   #0,%d5                  | lba 0, 0, 5; count 1; control 0
    bsr     cbyte
    bne     9f
    bsr     cbyte
    bne     9f
    moveq   #5,%d5
    bsr     cbyte
    bne     9f
    moveq   #1,%d5
    bsr     cbyte
    bne     9f
    moveq   #0,%d5
    move.w  %d5,0xffff8604:w        | the last byte starts the transfer
    bsr     wirq
    bne     9f
    move.w  #0x08a,0xffff8606:w
    move.w  0xffff8604:w,%d0        | status
    and.w   #0xff,%d0
9:  rts
cbyte:
    move.w  %d5,0xffff8604:w
wirq:                               | GPIP5 low, or about 1/4 s: NE
    move.l  #20000,%d1
1:  btst    #5,0xfffffa01:w
    beq.s   2f
    subq.l  #1,%d1
    bne.s   1b
    moveq   #1,%d1
    rts
2:  moveq   #0,%d1
    rts
