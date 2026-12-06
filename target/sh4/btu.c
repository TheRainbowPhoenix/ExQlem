/*
 * SH-Mobile Java BTU ("J_JP @Rn" bytecode hand-off) -- behavioural model.
 *
 * Source of the ABI: the A5407CA (SH3-DSP, JBlend) firmware, see
 * docs/BTU.md.  The hand-off stub at 0x80038000 loads
 *     R11 = bytecode pointer     R12 = per-bytecode hand-back table
 *     R13 = next free operand slot (ascending, 32-bit slots)
 *     R14 = locals base (32-bit slots)
 * writes (budget + 1) to BTU reg +0x18 and executes J_JP @R11.  The unit then
 * runs bytecodes itself until one is not natively supported; it then jumps to
 * the word at R12 + 4 * opcode with R11 pointing at that bytecode (the
 * firmware handler finishes it in software and may re-enter with J_JP).
 * BTU reg +0x1C holds the budget that is left.  When the budget runs out the
 * unit leaves through table entry 0.
 *
 * This is NOT a model of the silicon: only a subset of the 144 opcodes that
 * the firmware table marks "native" is executed here (int/ref/float-bit
 * moves, int ALU, compares, branches).  Everything else is handed back,
 * which the real protocol always allows.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "qemu/log.h"

#define BTU_BUDGET  (0x18 / 4)
#define BTU_REMAIN  (0x1c / 4)

typedef struct BtuCtx {
    CPUSH4State *env;
    uintptr_t ra;
    uint32_t pc, sp, lp;
} BtuCtx;

static inline uint32_t ld(BtuCtx *c, uint32_t a)
{
    return cpu_ldl_data_ra(c->env, a, c->ra);
}

static inline void st(BtuCtx *c, uint32_t a, uint32_t v)
{
    cpu_stl_data_ra(c->env, a, v, c->ra);
}

static inline uint32_t b(BtuCtx *c, int n)
{
    return cpu_ldub_data_ra(c->env, c->pc + n, c->ra);
}

static inline void push(BtuCtx *c, uint32_t v)
{
    st(c, c->sp, v);
    c->sp += 4;
}

static inline uint32_t pop(BtuCtx *c)
{
    c->sp -= 4;
    return ld(c, c->sp);
}

static inline uint32_t tos(BtuCtx *c)
{
    return ld(c, c->sp - 4);
}

static inline int32_t s16(BtuCtx *c)
{
    return (int16_t)((b(c, 1) << 8) | b(c, 2));
}

static void branch(BtuCtx *c, bool taken)
{
    c->pc = taken ? c->pc + s16(c) : c->pc + 3;
}

/* Execute one bytecode.  Returns false (state untouched) to hand it back. */
static bool btu_step(BtuCtx *c, uint32_t op)
{
    uint32_t x, y;

    switch (op) {
    case 0x00: c->pc += 1; return true;                         /* nop */
    case 0x01: push(c, 0); c->pc += 1; return true;             /* aconst_null */
    case 0x02 ... 0x08: push(c, op - 3); c->pc += 1; return true; /* iconst */
    case 0x0b: push(c, 0); c->pc += 1; return true;             /* fconst_0 */
    case 0x0c: push(c, 0x3f800000); c->pc += 1; return true;
    case 0x0d: push(c, 0x40000000); c->pc += 1; return true;
    case 0x10: push(c, (int8_t)b(c, 1)); c->pc += 2; return true; /* bipush */
    case 0x11: push(c, (uint32_t)s16(c)); c->pc += 3; return true; /* sipush */
    case 0x15: case 0x17: case 0x19:                            /* i/f/aload */
        push(c, ld(c, c->lp + 4 * b(c, 1))); c->pc += 2; return true;
    case 0x1a ... 0x1d: push(c, ld(c, c->lp + 4 * (op - 0x1a))); goto one;
    case 0x22 ... 0x25: push(c, ld(c, c->lp + 4 * (op - 0x22))); goto one;
    case 0x2a ... 0x2d: push(c, ld(c, c->lp + 4 * (op - 0x2a))); goto one;
    case 0x36: case 0x38: case 0x3a:                            /* i/f/astore */
        x = pop(c); st(c, c->lp + 4 * b(c, 1), x); c->pc += 2; return true;
    case 0x3b ... 0x3e: x = pop(c); st(c, c->lp + 4 * (op - 0x3b), x); goto one;
    case 0x43 ... 0x46: x = pop(c); st(c, c->lp + 4 * (op - 0x43), x); goto one;
    case 0x4b ... 0x4e: x = pop(c); st(c, c->lp + 4 * (op - 0x4b), x); goto one;
    case 0x57: c->sp -= 4; goto one;                            /* pop */
    case 0x59: push(c, tos(c)); goto one;                       /* dup */
    case 0x5a:                                                  /* dup_x1 */
        x = pop(c); y = pop(c); push(c, x); push(c, y); push(c, x); goto one;
    case 0x5f:                                                  /* swap */
        x = pop(c); y = pop(c); push(c, x); push(c, y); goto one;
    case 0x60: y = pop(c); x = pop(c); push(c, x + y); goto one;
    case 0x64: y = pop(c); x = pop(c); push(c, x - y); goto one;
    case 0x68: y = pop(c); x = pop(c); push(c, x * y); goto one;
    case 0x6c: case 0x70:                                       /* idiv irem */
        y = ld(c, c->sp - 4);
        if (y == 0) {
            return false;                   /* ArithmeticException: software */
        }
        y = pop(c); x = pop(c);
        if ((int32_t)y == -1) {
            push(c, op == 0x6c ? -x : 0);
        } else {
            push(c, op == 0x6c ? (uint32_t)((int32_t)x / (int32_t)y)
                               : (uint32_t)((int32_t)x % (int32_t)y));
        }
        goto one;
    case 0x74: x = pop(c); push(c, -x); goto one;               /* ineg */
    case 0x78: y = pop(c); x = pop(c); push(c, x << (y & 31)); goto one;
    case 0x7a: y = pop(c); x = pop(c);
        push(c, (uint32_t)((int32_t)x >> (y & 31))); goto one;
    case 0x7c: y = pop(c); x = pop(c); push(c, x >> (y & 31)); goto one;
    case 0x7e: y = pop(c); x = pop(c); push(c, x & y); goto one;
    case 0x80: y = pop(c); x = pop(c); push(c, x | y); goto one;
    case 0x82: y = pop(c); x = pop(c); push(c, x ^ y); goto one;
    case 0x84:                                                  /* iinc */
        x = c->lp + 4 * b(c, 1);
        st(c, x, ld(c, x) + (uint32_t)(int8_t)b(c, 2));
        c->pc += 3; return true;
    case 0x91: x = pop(c); push(c, (uint32_t)(int8_t)x); goto one;   /* i2b */
    case 0x92: x = pop(c); push(c, x & 0xffff); goto one;            /* i2c */
    case 0x93: x = pop(c); push(c, (uint32_t)(int16_t)x); goto one;  /* i2s */
    case 0x99 ... 0x9e:                                         /* if<cond> */
        x = pop(c);
        switch (op) {
        case 0x99: branch(c, x == 0); break;
        case 0x9a: branch(c, x != 0); break;
        case 0x9b: branch(c, (int32_t)x < 0); break;
        case 0x9c: branch(c, (int32_t)x >= 0); break;
        case 0x9d: branch(c, (int32_t)x > 0); break;
        default:   branch(c, (int32_t)x <= 0); break;
        }
        return true;
    case 0x9f ... 0xa6:                                         /* if_icmp/acmp */
        y = pop(c); x = pop(c);
        switch (op) {
        case 0x9f: case 0xa5: branch(c, x == y); break;
        case 0xa0: case 0xa6: branch(c, x != y); break;
        case 0xa1: branch(c, (int32_t)x < (int32_t)y); break;
        case 0xa2: branch(c, (int32_t)x >= (int32_t)y); break;
        case 0xa3: branch(c, (int32_t)x > (int32_t)y); break;
        default:   branch(c, (int32_t)x <= (int32_t)y); break;
        }
        return true;
    case 0xa7: c->pc += s16(c); return true;                    /* goto */
    case 0xc6: x = pop(c); branch(c, x == 0); return true;     /* ifnull */
    case 0xc7: x = pop(c); branch(c, x != 0); return true;     /* ifnonnull */
    default:
        return false;
    }
one:
    c->pc += 1;
    return true;
}

uint32_t helper_btu_jp(CPUSH4State *env, uint32_t pc)
{
    BtuCtx c = { .env = env, .ra = GETPC(), .pc = pc,
                 .sp = env->gregs[13], .lp = env->gregs[14] };
    uint32_t tbl = env->gregs[12];
    uint32_t remain = env->btu.ctl[BTU_BUDGET];
    uint32_t op = 0;

    /*
     * Budget N+1 in the register means N bytecodes may be retired; the last
     * one is left to the firmware, which computes (remain - 1).
     */
    while (remain > 1) {
        uint32_t spsave = c.sp, pcsave = c.pc;

        op = cpu_ldub_data_ra(env, c.pc, c.ra);
        if (!btu_step(&c, op)) {
            c.sp = spsave;
            c.pc = pcsave;
            goto handback;
        }
        remain--;
        env->btu.ninsn++;
    }
    op = 0;                         /* budget used up: leave through entry 0 */
handback:
    env->btu.last_op = op;
    env->btu.nhand++;
    env->btu.ctl[BTU_REMAIN] = remain;
    env->gregs[13] = c.sp;
    env->pc = cpu_ldl_data_ra(env, tbl + 4 * op, c.ra);
    return c.pc;
}
