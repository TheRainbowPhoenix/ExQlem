#include "asm-symbol.h"

    .text
    .global EXW_CSYM(dbh), EXW_CSYM(vtab), EXW_CSYM(vh), EXW_CSYM(hits), EXW_CSYM(spc), EXW_CSYM(seen), EXW_CSYM(side)
    .global EXW_CSYM(t_pre), EXW_CSYM(t_pre_l1), EXW_CSYM(t_post), EXW_CSYM(t_post_l), EXW_CSYM(t_slot), EXW_CSYM(t_slot_br), EXW_CSYM(t_slot_tgt), EXW_CSYM(t_mask)
    .balign 4
EXW_CSYM(dbh):
    mov.l   .L_hits, r0
    mov.l   @r0, r1
    add     #1, r1
    mov.l   r1, @r0
    stc     spc, r1
    mov.l   .L_spc, r2
    mov.l   r1, @r2
    mov.l   .L_side, r2
    mov.l   @r2, r3
    mov.l   .L_seen, r2
    mov.l   r3, @r2
    mov.l   .L_cbr0, r2
    mov     #0, r3
    mov.l   r3, @r2
    mov.l   .L_cbr1, r2
    mov.l   r3, @r2
    rte
    nop
    .balign 4
.L_hits: .long EXW_CSYM(hits)
.L_spc:  .long EXW_CSYM(spc)
.L_side: .long EXW_CSYM(side)
.L_seen: .long EXW_CSYM(seen)
.L_cbr0: .long 0xff200000
.L_cbr1: .long 0xff200020
.L_dbh:  .long EXW_CSYM(dbh)

    .balign 4
EXW_CSYM(t_pre):
    nop
EXW_CSYM(t_pre_l1):
    nop
    rts
    nop

    .balign 4
EXW_CSYM(t_post):
    mov.l   .L_side2, r1
    mov     #0, r3
    mov.l   r3, @r1
    mov     #1, r2
EXW_CSYM(t_post_l):
    mov.l   r2, @r1
    nop
    rts
    nop
    .balign 4
.L_side2: .long EXW_CSYM(side)

    .balign 4
EXW_CSYM(t_slot):
EXW_CSYM(t_slot_br):
    bra     EXW_CSYM(t_slot_tgt)
    nop
    nop
EXW_CSYM(t_slot_tgt):
    nop
    rts
    nop

    .balign 16
EXW_CSYM(t_mask):
    nop
    nop
    nop
    rts
    nop
    nop
    nop
    nop

    .balign 0x200
EXW_CSYM(vtab):
    .space 0x100
EXW_CSYM(vh):
    mov.l   .L_dbh2, r0
    jmp     @r0
    nop
    .balign 4
.L_dbh2: .long EXW_CSYM(dbh)

    .data
    .balign 4
EXW_CSYM(hits): .long 0
EXW_CSYM(spc):  .long 0
EXW_CSYM(seen): .long 0
EXW_CSYM(side): .long 0
