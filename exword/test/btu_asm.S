    .text
    .global btu_run, btu_table, btu_saved_pc, btu_sp_out
    .balign 4
! u32 btu_run(const u8 *bc /*r4*/, u32 *sp /*r5*/, u32 *locals /*r6*/, int budget /*r7*/)
! Same register convention as the A5407CA stub at 0x80038000.
btu_run:
    mov.l   r8, @-r15
    mov.l   r9, @-r15
    mov.l   r10, @-r15
    mov.l   r11, @-r15
    mov.l   r12, @-r15
    mov.l   r13, @-r15
    mov.l   r14, @-r15
    sts.l   pr, @-r15
    ! fill the hand-back table (every entry -> default path) on first use
    mov.l   .L_tbl, r12
    mov.l   .L_def, r1
    mov.l   .L_n, r2
1:  mov.l   r1, @r12
    add     #4, r12
    dt      r2
    bf      1b
    mov.l   .L_tbl, r12
    mov     r4, r11
    mov     r5, r13
    mov     r6, r14
    add     #4, r13              ! BTU wants the next free slot
    mov.l   .L_budget, r0
    mov     r7, r1
    add     #1, r1
    mov.l   r1, @r0              ! BTU reg +0x18 = budget + 1
    .word   0x4b3b               ! J_JP @R11
2:  bra     2b                   ! never reached: the unit leaves through the table
    nop
    .balign 4
default_back:
    mov.l   .L_remain, r1
    mov.l   @r1, r0              ! BTU reg +0x1c
    add     #-1, r0
    cmp/pl  r0
    bt      3f
    mov.l   .L_savedpc, r1       ! budget used up: remember pc, return 0
    mov.l   r11, @r1
    bra     4f
    mov     #0, r11
3:  nop
4:  add     #-4, r13
    mov.l   .L_spout, r1
    mov.l   r13, @r1
    mov     r11, r0
    lds.l   @r15+, pr
    mov.l   @r15+, r14
    mov.l   @r15+, r13
    mov.l   @r15+, r12
    mov.l   @r15+, r11
    mov.l   @r15+, r10
    mov.l   @r15+, r9
    rts
    mov.l   @r15+, r8
    .balign 4
.L_tbl:     .long btu_table
.L_def:     .long default_back
.L_n:       .long 256
.L_budget:  .long 0xa4170018
.L_remain:  .long 0xa417001c
.L_savedpc: .long btu_saved_pc
.L_spout:   .long btu_sp_out
    .bss
    .balign 4
btu_table:    .space 1024
btu_saved_pc: .space 4
btu_sp_out:   .space 4
