#include "exw.h"
/*
 * BTU test: replicates the A5407CA firmware hand-off stub (0x80038000) and its
 * default hand-back path, then runs a small bytecode program through J_JP @R11.
 */
#define BTU(o) (*(volatile u32 *)(0xa4170000 + (o)))
extern u32 btu_run(const u8 *bc, u32 *sp, u32 *locals, int budget);
extern u32 btu_table[256];
extern u32 btu_saved_pc, btu_sp_out;

/* sum = 0; for (n = 10; n > 0; n--) sum += n;  then an invokestatic (software op) */
static const u8 prog1[] = {
    0x10, 0x0a,       /* 00 bipush 10        */
    0x3b,             /* 02 istore_0         */
    0x03,             /* 03 iconst_0         */
    0x3c,             /* 04 istore_1         */
    0x1b,             /* 05 iload_1          */
    0x1a,             /* 06 iload_0          */
    0x60,             /* 07 iadd             */
    0x3c,             /* 08 istore_1         */
    0x84, 0x00, 0xff, /* 09 iinc 0,-1        */
    0x1a,             /* 0c iload_0          */
    0x9d, 0xff, 0xf8, /* 0d ifgt -8 (->05)   */
    0xb8, 0x00, 0x01, /* 10 invokestatic #1  (not native: handed back) */
    0x10, 0x07,       /* 13 bipush 7         */
    0x10, 0x03,       /* 15 bipush 3         */
    0x68,             /* 17 imul             */
    0x3d,             /* 18 istore_2         */
    0x10, 0xf6,       /* 19 bipush -10       */
    0x04,             /* 1b iconst_1         */
    0x7a,             /* 1c ishr             */
    0x3e,             /* 1d istore_3         */
    0xb1,             /* 1e return (assisted in firmware: handed back here) */
};

static u32 locals[8], stack[16];

void _main(void)
{
    u32 *sp = stack;
    scif_init();
    puts_("BTU test\n");

    check("BTU signature register", BTU(0x04) == 0x000edcba);

    for (int i = 0; i < 256; i++) btu_table[i] = 0;   /* filled by asm below */
    u32 pc = btu_run(prog1, sp, locals, 1000);
    check("hand-back at invokestatic", pc == (u32)&prog1[0x10]);
    check("loop result sum(1..10)==55", locals[1] == 55 && locals[0] == 0);
    check("operand stack empty at hand-back", btu_sp_out == (u32)sp);
    check("remaining budget register written", BTU(0x1c) > 1 && BTU(0x1c) < 1000);

    /* software executes invokestatic (3 bytes) and re-enters */
    pc = btu_run((const u8 *)pc + 3, sp, locals, 1000);
    check("re-entry runs imul/ishr", locals[2] == 21 && locals[3] == (u32)-5);
    check("hand-back at return", pc == (u32)&prog1[0x1e]);

    /* budget exhaustion: 5 bytecodes then yield (R0 == 0, pc saved) */
    for (int i = 0; i < 8; i++) locals[i] = 0;
    pc = btu_run(prog1, sp, locals, 5);
    check("budget exhausted yields 0", pc == 0);
    check("saved pc after 5 bytecodes", btu_saved_pc == (u32)&prog1[0x06]);
    pc = btu_run((const u8 *)btu_saved_pc, sp, locals, 1000);
    check("resume completes the loop", pc == (u32)&prog1[0x10] && locals[1] == 55);
    done("BTU");
}
