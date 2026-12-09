#include "asm-symbol.h"

    .section .text.start
    .global _start
_start:
    mov.l   stack_addr, r15
    mov.l   main_addr, r0
    jsr     @r0
    nop
1:  bra 1b
    nop
    .align 2
stack_addr: .long 0x8c0ffff0
main_addr:  .long EXW_CSYM(_main)
