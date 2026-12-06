/*
 * SH7305 Java BTU ("J_JP @Rn", registers at 0xFF280000) -- behavioural model.
 *
 * The contract is the one a working driver uses on a real EX-word
 * (cpjvm-rs btu.rs / exword btu_entry.S + btu.c):
 *
 *   entry   J_JP @R1: R1 = bytecode address; the unit keeps the Java PC in R11
 *           R14 = locals base (32-bit slots, local[i] at R14 + 4*i)
 *           R13 = next free operand slot (ascending 32-bit slots)
 *           R12 = &handler[1]:  trap  -> jump to [R12 + 4*opcode]
 *                               event -> jump to [R12 - 4]
 *           R10 = 0
 *   trap    (opcode not done in hardware) R0 = 0, R11 = address of that opcode,
 *           R13 = operand stack, then jump to [R12 + 4*opcode]
 *   event   (idiv/irem by zero: code 4) R0 = event code, R11 = address of the
 *           faulting opcode, operands left on the stack, jump to [R12 - 4]
 *   long    two slots, high word first (lower address)
 *   regs    +00 control: bit31 enable, bit30 countdown, bit6 jsr/ret to software
 *           +04 0x000EDCBA   +08 0x7198   +0C array payload word offset (2)
 *           +10 array length word offset (1)   +14   +18 countdown (reloads +1C)
 *           +1C countdown left   +44 +48 latched
 *   Without control bit31 the instruction is a no-op (falls through).
 *
 * Not verified on silicon (documented model choices): the countdown expiring
 * traps like an unsupported opcode, and only word arrays (iaload/faload/aaload,
 * iastore/fastore, arraylength) are done natively; byte/char/short/long/double
 * arrays, tableswitch, jsr/ret, invoke, field access, new, ... trap.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "qemu/log.h"

#define BTU_CTL     0
#define BTU_ARRPAY  (0x0c / 4)
#define BTU_ARRLEN  (0x10 / 4)
#define BTU_CNT_ON  (1u << 30)
#define BTU_EN      (1u << 31)
#define BTU_EV_DIV0 4

typedef struct BtuCtx {
    CPUSH4State *env;
    uintptr_t ra;
    uint32_t pc, sp, lp;
    int event;                   /* set by a step that raises an event */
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

static inline void push64(BtuCtx *c, uint64_t v)
{
    push(c, v >> 32);            /* high word first */
    push(c, (uint32_t)v);
}

static inline uint64_t pop64(BtuCtx *c)
{
    uint32_t lo = pop(c);
    uint32_t hi = pop(c);

    return ((uint64_t)hi << 32) | lo;
}

static inline int32_t s16(BtuCtx *c)
{
    return (int16_t)((b(c, 1) << 8) | b(c, 2));
}

static void branch(BtuCtx *c, bool taken)
{
    c->pc = taken ? c->pc + s16(c) : c->pc + 3;
}

/* element address of a word array, or 0 for null / out of range */
static uint32_t arr_slot(BtuCtx *c, uint32_t ref, int32_t idx)
{
    CPUSH4State *env = c->env;
    uint32_t lenoff = 4 * env->btu.ctl[BTU_ARRLEN];
    uint32_t payoff = 4 * env->btu.ctl[BTU_ARRPAY];

    if (!ref || idx < 0 || (uint32_t)idx >= ld(c, ref + lenoff)) {
        return 0;
    }
    return ref + payoff + 4 * (uint32_t)idx;
}

/*
 * Execute one bytecode.  Returns false with the state untouched to trap
 * (software does it), or sets c->event and returns false for an event.
 */
static bool btu_step(BtuCtx *c, uint32_t op)
{
    uint32_t x, y, a;
    uint64_t lx, ly;
    int n;

    switch (op) {
    case 0x00: c->pc += 1; return true;                         /* nop */
    case 0x01: push(c, 0); goto one;                            /* aconst_null */
    case 0x02 ... 0x08: push(c, op - 3); goto one;              /* iconst */
    case 0x09: case 0x0a: push64(c, op - 9); goto one;         /* lconst */
    case 0x0b: push(c, 0); goto one;                            /* fconst */
    case 0x0c: push(c, 0x3f800000); goto one;
    case 0x0d: push(c, 0x40000000); goto one;
    case 0x0e: push64(c, 0); goto one;                          /* dconst */
    case 0x0f: push64(c, 0x3ff0000000000000ull); goto one;
    case 0x10: push(c, (int8_t)b(c, 1)); c->pc += 2; return true;
    case 0x11: push(c, (uint32_t)s16(c)); c->pc += 3; return true;
    case 0x15: case 0x17: case 0x19:                            /* i/f/aload */
        push(c, ld(c, c->lp + 4 * b(c, 1))); c->pc += 2; return true;
    case 0x16: case 0x18:                                       /* l/dload */
        a = c->lp + 4 * b(c, 1);
        push(c, ld(c, a)); push(c, ld(c, a + 4)); c->pc += 2; return true;
    case 0x1a ... 0x1d: push(c, ld(c, c->lp + 4 * (op - 0x1a))); goto one;
    case 0x1e ... 0x21: n = op - 0x1e; goto lload;
    case 0x22 ... 0x25: push(c, ld(c, c->lp + 4 * (op - 0x22))); goto one;
    case 0x26 ... 0x29: n = op - 0x26; goto lload;
    case 0x2a ... 0x2d: push(c, ld(c, c->lp + 4 * (op - 0x2a))); goto one;
    case 0x2e: case 0x30: case 0x32:                            /* i/f/aaload */
        y = pop(c); x = pop(c);
        a = arr_slot(c, x, y);
        if (!a) { c->sp += 8; return false; }
        push(c, ld(c, a)); goto one;
    case 0x36: case 0x38: case 0x3a:                            /* i/f/astore */
        x = pop(c); st(c, c->lp + 4 * b(c, 1), x); c->pc += 2; return true;
    case 0x37: case 0x39:                                       /* l/dstore */
        a = c->lp + 4 * b(c, 1);
        y = pop(c); x = pop(c); st(c, a, x); st(c, a + 4, y);
        c->pc += 2; return true;
    case 0x3b ... 0x3e: x = pop(c); st(c, c->lp + 4 * (op - 0x3b), x); goto one;
    case 0x3f ... 0x42: n = op - 0x3f; goto lstore;
    case 0x43 ... 0x46: x = pop(c); st(c, c->lp + 4 * (op - 0x43), x); goto one;
    case 0x47 ... 0x4a: n = op - 0x47; goto lstore;
    case 0x4b ... 0x4e: x = pop(c); st(c, c->lp + 4 * (op - 0x4b), x); goto one;
    case 0x4f: case 0x51:                                       /* i/fastore */
        x = pop(c); y = pop(c); a = pop(c);
        if (!(n = !!(a = arr_slot(c, a, y)))) { c->sp += 12; return false; }
        st(c, a, x); goto one;
    case 0x57: c->sp -= 4; goto one;                            /* pop */
    case 0x58: c->sp -= 8; goto one;                            /* pop2 */
    case 0x59: push(c, tos(c)); goto one;                       /* dup */
    case 0x5a:                                                  /* dup_x1 */
        x = pop(c); y = pop(c); push(c, x); push(c, y); push(c, x); goto one;
    case 0x5b:                                                  /* dup_x2 */
        x = pop(c); y = pop(c); a = pop(c);
        push(c, x); push(c, a); push(c, y); push(c, x); goto one;
    case 0x5c:                                                  /* dup2 */
        x = ld(c, c->sp - 8); y = ld(c, c->sp - 4);
        push(c, x); push(c, y); goto one;
    case 0x5f:                                                  /* swap */
        x = pop(c); y = pop(c); push(c, x); push(c, y); goto one;
    case 0x60: y = pop(c); x = pop(c); push(c, x + y); goto one;
    case 0x61: ly = pop64(c); lx = pop64(c); push64(c, lx + ly); goto one;
    case 0x64: y = pop(c); x = pop(c); push(c, x - y); goto one;
    case 0x65: ly = pop64(c); lx = pop64(c); push64(c, lx - ly); goto one;
    case 0x68: y = pop(c); x = pop(c); push(c, x * y); goto one;
    case 0x69: ly = pop64(c); lx = pop64(c); push64(c, lx * ly); goto one;
    case 0x6c: case 0x70:                                       /* idiv irem */
        if (tos(c) == 0) {
            c->event = BTU_EV_DIV0;         /* operands stay on the stack */
            return false;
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
    case 0x75: lx = pop64(c); push64(c, -lx); goto one;         /* lneg */
    case 0x78: y = pop(c); x = pop(c); push(c, x << (y & 31)); goto one;
    case 0x79: y = pop(c); lx = pop64(c); push64(c, lx << (y & 63)); goto one;
    case 0x7a: y = pop(c); x = pop(c);
        push(c, (uint32_t)((int32_t)x >> (y & 31))); goto one;
    case 0x7b: y = pop(c); lx = pop64(c);
        push64(c, (uint64_t)((int64_t)lx >> (y & 63))); goto one;
    case 0x7c: y = pop(c); x = pop(c); push(c, x >> (y & 31)); goto one;
    case 0x7d: y = pop(c); lx = pop64(c); push64(c, lx >> (y & 63)); goto one;
    case 0x7e: y = pop(c); x = pop(c); push(c, x & y); goto one;
    case 0x7f: ly = pop64(c); lx = pop64(c); push64(c, lx & ly); goto one;
    case 0x80: y = pop(c); x = pop(c); push(c, x | y); goto one;
    case 0x81: ly = pop64(c); lx = pop64(c); push64(c, lx | ly); goto one;
    case 0x82: y = pop(c); x = pop(c); push(c, x ^ y); goto one;
    case 0x83: ly = pop64(c); lx = pop64(c); push64(c, lx ^ ly); goto one;
    case 0x84:                                                  /* iinc */
        a = c->lp + 4 * b(c, 1);
        st(c, a, ld(c, a) + (uint32_t)(int8_t)b(c, 2));
        c->pc += 3; return true;
    case 0x85: x = pop(c); push64(c, (int64_t)(int32_t)x); goto one;  /* i2l */
    case 0x88: lx = pop64(c); push(c, (uint32_t)lx); goto one;        /* l2i */
    case 0x91: x = pop(c); push(c, (uint32_t)(int8_t)x); goto one;
    case 0x92: x = pop(c); push(c, x & 0xffff); goto one;
    case 0x93: x = pop(c); push(c, (uint32_t)(int16_t)x); goto one;
    case 0x94:                                                  /* lcmp */
        ly = pop64(c); lx = pop64(c);
        push(c, (int64_t)lx < (int64_t)ly ? -1 : (lx != ly));
        goto one;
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
    case 0xbe:                                                  /* arraylength */
        x = tos(c);
        if (!x) { return false; }
        c->sp -= 4;
        push(c, ld(c, x + 4 * c->env->btu.ctl[BTU_ARRLEN]));
        goto one;
    case 0xc6: x = pop(c); branch(c, x == 0); return true;     /* ifnull */
    case 0xc7: x = pop(c); branch(c, x != 0); return true;     /* ifnonnull */
    default:
        return false;
    }
one:
    c->pc += 1;
    return true;
lload:
    a = c->lp + 4 * n;
    push(c, ld(c, a)); push(c, ld(c, a + 4));
    goto one;
lstore:
    a = c->lp + 4 * n;
    y = pop(c); x = pop(c); st(c, a, x); st(c, a + 4, y);
    goto one;
}

void helper_btu_jp(CPUSH4State *env, uint32_t entry)
{
    uint32_t *ctl = env->btu.ctl;
    BtuCtx c = { .env = env, .ra = GETPC(), .pc = entry,
                 .sp = env->gregs[13], .lp = env->gregs[14] };
    uint32_t tbl = env->gregs[12];
    bool cnt = ctl[BTU_CTL] & BTU_CNT_ON;
    uint32_t op;

    if (!(ctl[BTU_CTL] & BTU_EN)) {
        env->pc += 2;                    /* unit off: J_JP falls through */
        return;
    }
    for (;;) {
        uint32_t spsave = c.sp, pcsave = c.pc;

        op = cpu_ldub_data_ra(env, c.pc, c.ra);
        if (cnt && ctl[7] == 0) {
            break;                       /* countdown expired: software step */
        }
        if (!btu_step(&c, op)) {
            c.sp = spsave;
            c.pc = pcsave;
            break;
        }
        env->btu.ninsn++;
        if (cnt) {
            ctl[7]--;
        }
    }
    env->btu.last_op = op;
    env->btu.nhand++;
    env->gregs[11] = c.pc;
    env->gregs[13] = c.sp;
    if (c.event) {
        int rb = ((env->sr & (1u << SR_MD)) && (env->sr & (1u << SR_RB))) ? 16 : 0;
        env->gregs[rb] = c.event;        /* R0 = event code */
        env->pc = cpu_ldl_data_ra(env, tbl - 4, c.ra);
    } else {
        int rb = ((env->sr & (1u << SR_MD)) && (env->sr & (1u << SR_RB))) ? 16 : 0;
        env->gregs[rb] = 0;
        env->pc = cpu_ldl_data_ra(env, tbl + 4 * op, c.ra);
    }
}
