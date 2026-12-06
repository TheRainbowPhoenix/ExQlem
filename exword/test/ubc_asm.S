    .text
    .global dbh, vtab, vh, hits, spc, seen, side
    .global t_pre, t_pre_l1, t_post, t_post_l, t_slot, t_slot_br, t_slot_tgt, t_mask
    .balign 4
dbh:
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
.L_hits: .long hits
.L_spc:  .long spc
.L_side: .long side
.L_seen: .long seen
.L_cbr0: .long 0xff200000
.L_cbr1: .long 0xff200020
.L_dbh:  .long dbh

    .balign 4
t_pre:
    nop
t_pre_l1:
    nop
    rts
    nop

    .balign 4
t_post:
    mov.l   .L_side2, r1
    mov     #0, r3
    mov.l   r3, @r1
    mov     #1, r2
t_post_l:
    mov.l   r2, @r1
    nop
    rts
    nop
    .balign 4
.L_side2: .long side

    .balign 4
t_slot:
t_slot_br:
    bra     t_slot_tgt
    nop
    nop
t_slot_tgt:
    nop
    rts
    nop

    .balign 16
t_mask:
    nop
    nop
    nop
    rts
    nop
    nop
    nop
    nop

    .balign 0x200
vtab:
    .space 0x100
vh:
    mov.l   .L_dbh2, r0
    jmp     @r0
    nop
    .balign 4
.L_dbh2: .long dbh

    .data
    .balign 4
hits: .long 0
spc:  .long 0
seen: .long 0
side: .long 0
