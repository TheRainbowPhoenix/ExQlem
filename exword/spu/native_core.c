#include <stdio.h>
/* SPDX-License-Identifier: GPL-2.0-or-later
 * ClassPad SPU2 execution core. Fixed cells, RAM and queued effects; no Python
 * calls or global mutable state. Derived from the supplied ClassPad ISA model,
 * not the unrelated PS2 SPU2-X audio ISA. Unsupported encodings fail closed.
 */
#include "native_core.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#if defined(SPU_EXPERIMENT_SSE41)
#include <smmintrin.h>
#endif
#define M24 0xffffffu
#define M48 UINT64_C(0xffffffffffff)
#define M56 UINT64_C(0xffffffffffffff)
#define MAXE 32768
#define NP 0xa000
#define NX 0xe000
#define NY 0x4000
/* move micro-ops: two independent halves or one single operation */
enum { NOP, LD, ST, MOV, IMM, LONG_LD, LONG_ST, LEA, CLR, ACCMOV, ACCIMM, XP_LD, UPDATE };
enum { X, Y, IO, BT_WRITE, BT_READ, FSI_TX, FSI_DAC };
typedef struct {
    unsigned capacity, period, level, frame_words;
    uint64_t accepted, drained, overflow, underrun, next;
    uint32_t fifo[511];
    unsigned head, tail, clocked, threshold, irq_bit, irq_vector, enabled;
    bool register_irq;
    uint32_t hz, rate, phase;
    uint64_t frames, irq_count, silent;
} FsiTx;
typedef struct {
    uint64_t mask;
    uint32_t v[64];
} Writes;
/* Private decoded representation; public Insn/Move ABI stays unchanged.
 * Every decoded field fits int8_t (exhaustive decoder test). */
typedef struct {
    int8_t op, reg, src, sp, ptr, upd, imm, acc;
} CompactMove;
typedef struct {
    uint32_t word;
    CompactMove m[2], opm[2];
} CompactInsn;
_Static_assert(sizeof(CompactInsn) == 36, "compact PRAM entry");
typedef struct {
    int t, rst, steal, sub;
    int64_t p;
} Product;
typedef struct {
    unsigned n;
    Product p[2];
} Products;
typedef struct {
    int kind, t, x, y, op, half;
} Term;
typedef struct {
    int end, count, start, succ, saved, role, live;
    int64_t push, arm;
} Loop;
typedef struct {
    int64_t due;
    unsigned target;
} Branch;
struct SpuCore {
    /* Canonical 24-bit register cells and local Harvard memory spaces. */
    uint32_t c[64], x[NX], y[NY], io[65536];
    CompactInsn prog[NP];
    unsigned pc, steps;
    int64_t cursor, squash, slot, last_cycle, last_due;
    unsigned last_word;
    /* Active and delayed hardware-loop entries, plus delayed branch targets. */
    Loop loops[4], issued[4];
    int nl, ni;
    Branch br[4];
    int nb;
    /* MAC products from the previous issue cycle, not yet committed. */
    Products prod;
    uint32_t xlatch, uf_addr, uf_val, uf_step;
    int uf_valid;
    int stopped, error;
    unsigned fault_word, fault_pc;
    /* In-flight bus-through transaction and scheduling credit. */
    unsigned pending, width, addr, val, ctrl, latency, transfers, offset, credit;
    int64_t bus_due;
    uint64_t unserved;
    /* Ordered effects consumed at a grant boundary by the owning host. */
    unsigned ne;
    Effect e[MAXE];
    uint64_t executed, cycles, granted, reads[3], writes[3];
    unsigned idle;
    FsiTx fsi[2];
    unsigned fsi_base, trace_opcodes, irq_routing;
    uint32_t pending_irq;
    unsigned irq_vectors[24];
    uint64_t irq_entries;
    uint64_t opcode_counts[256];
};
/* Register aliases, normalization and staged register writes. */

static unsigned canonical_cell(unsigned c)
{
    return c < 4 ? 56 + c : c;
}
static uint32_t read_cell(const Core *d, unsigned c)
{
    return c < 64 ? d->c[canonical_cell(c)] : 0;
}
static int64_t sign_extend(uint64_t x, unsigned n)
{
    uint64_t m = UINT64_C(1) << (n - 1);
    return (int64_t)((x & (2 * m - 1)) ^ m) - (int64_t)m;
}
static const uint32_t cell_mask[64] = {
    0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xffffff,
    0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,
    0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,
    0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,   0xffff,
    0x7fff,   0x7fff,   0x7fff,   0x7fff,   0x7fff,   0x7fff,   0x7fff,   0x7fff,
    0x7fff,   0x7fff,   0x7fff,   0x7fff,   0xffff,   0xffff,   0xffff,   0xffff,
    0xffff,   0xffff,   0xffff,   0xffff,   0xffffff, 0xffffff, 0xffffff, 0xffffff,
    0xffffff, 0xffffff, 0xffffff, 0xffffff, 0xff,     0xff,     0xff,     0xff};
static const uint32_t cell_sign[64] = {
    0x800000, 0x800000, 0x800000, 0x800000, 0x800000, 0x800000, 0x800000, 0x800000,
    0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,
    0x8000,   0x8000,   0x8000,   0x8000,   0x8000,   0x8000,   0x8000,   0x8000,
    0x0,      0x0,      0x0,      0x0,      0x8000,   0x8000,   0x8000,   0x8000,
    0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,
    0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,
    0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,      0x0,
    0x800000, 0x800000, 0x800000, 0x800000, 0x80,     0x80,     0x80,     0x80};
static uint32_t normalize_cell(unsigned c, uint32_t v)
{
    uint32_t sign = cell_sign[c];
    return (((v & cell_mask[c]) ^ sign) - sign) & M24;
}
static void queue_cell_write(Writes *w, unsigned c, uint32_t v)
{
    c = canonical_cell(c);
    if (c >= 44 && c < 48) {
        for (c = 44; c < 48; c++) {
            w->mask |= UINT64_C(1) << c;
            w->v[c] = v & 65535;
        }
        return;
    }
    w->mask |= UINT64_C(1) << c;
    w->v[c] = normalize_cell(c, v);
}
static void queue_move_load(Writes *w, unsigned c, uint32_t v, int acc)
{
    if (acc && (c < 4 || (c >= 56 && c < 60))) {
        unsigned k = c & 3;
        queue_cell_write(w, 56 + k, v);
        queue_cell_write(w, 52 + k, 0);
        queue_cell_write(w, 60 + k, v & 0x800000 ? M24 : 0);
    } else
        queue_cell_write(w, c, v);
}
static int64_t read_accumulator(const Core *d, unsigned k)
{
    if (k < 4)
        return sign_extend(((uint64_t)(read_cell(d, 60 + k) & 255) << 48) |
                               ((uint64_t)read_cell(d, 56 + k) << 24) | read_cell(d, 52 + k),
                           56);
    return sign_extend(read_cell(d, k), 24) * INT64_C(16777216);
}
static void queue_accumulator_result(Writes *w, unsigned k, __int128 val)
{
    uint64_t v = (uint64_t)val;
    if (k < 4) {
        w->mask |= (UINT64_C(0x111) << (52 + k));
        w->v[52 + k] = v & M24;
        w->v[56 + k] = (v >> 24) & M24;
        w->v[60 + k] = (uint32_t)sign_extend(v >> 48, 8) & M24;
    } else
        queue_cell_write(w, k, v >> 24);
}
static uint32_t read_move_port(const Core *d, unsigned c)
{
    if (c >= 4)
        return read_cell(d, c);
    int64_t x = read_accumulator(d, c), h = x >> 24;
    uint32_t l = x & M24, f = read_cell(d, 50);
    int up = 0;
    switch (f & 3) {
    case 1:
        up = l >= 0x800000;
        break;
    case 2:
        up = h < 0 && l;
        break;
    case 3:
        up = l > 0x800000 || (l == 0x800000 && h >= 0);
        break;
    }
    h = sign_extend(h + up, 32);
    if (f & 0x800) {
        if (h > 0x7fffff)
            h = 0x7fffff;
        if (h < -0x800000)
            h = -0x800000;
    }
    return h & M24;
}
static uint64_t read_long_accumulator(const Core *d, unsigned k)
{
    uint32_t hi = read_cell(d, 56 + k), lo = read_cell(d, 52 + k), ext = read_cell(d, 60 + k) & 255;
    if ((read_cell(d, 50) & 0x800) && ext != (hi & 0x800000 ? 255 : 0))
        return ext & 128 ? UINT64_C(0x800000000000) : UINT64_C(0x7fffffffffff);
    return ((uint64_t)hi << 24) | lo;
}
static void queue_long_accumulator(Writes *w, unsigned k, uint64_t v)
{
    queue_cell_write(w, 56 + k, v >> 24);
    queue_cell_write(w, 52 + k, v);
    queue_cell_write(w, 60 + k, (v >> 47) & 1 ? M24 : 0);
}
static void commit_write_mask(Core *d, const Writes *w, uint64_t m)
{
    while (m) {
        unsigned c = __builtin_ctzll(m);
        m &= m - 1;
        d->c[c] = w->v[c];
    }
}
/* Commit after operand reads. Colliding writes merge except for the flag cell. */
static void commit_parallel_writes(Core *d, const Writes *a, const Writes *b)
{
    if (!(a->mask & b->mask)) {
        commit_write_mask(d, a, a->mask);
        commit_write_mask(d, b, b->mask);
        return;
    }
    uint64_t m = a->mask | b->mask;
    while (m) {
        unsigned c = __builtin_ctzll(m);
        uint64_t bit = UINT64_C(1) << c;
        m &= m - 1;
        uint32_t v = (b->mask & bit) ? b->v[c] : a->v[c];
        if (c != 50 && (a->mask & b->mask & bit))
            v = normalize_cell(c, v | a->v[c]);
        d->c[c] = v;
    }
}
/* Faults stop execution; effects are ordered and timestamped for the host. */

static void fault_core(Core *d, int e)
{
    d->error = e;
    d->stopped = 3;
    d->fault_pc = d->pc;
    d->fault_word = d->pc < NP ? d->prog[d->pc].word : 0;
}
static void emit_effect(Core *d, unsigned sp, unsigned a, unsigned v, unsigned aux)
{
    if (d->ne == MAXE) {
        fault_core(d, 1);
        return;
    }
    d->e[d->ne++] = (Effect){sp, a, v, aux, (uint64_t)(d->cursor + d->offset)};
}
/* The original DSP1 X:038b table maps output CTL/ST/DT to
 * offsets 01/02/09 and 11/12/19 from a firmware-supplied base.
 * Do NOT use ff00 as base: those are SPU system registers on ClassPad.
 * Default test base zero; hardware mapping is not established. */
static void raise_irq(Core *d, unsigned bit, unsigned vector)
{
    if (bit < 24 && vector >= 1 && vector <= 7) {
        d->pending_irq |= 1u << bit;
        d->irq_vectors[bit] = vector;
        d->io[0xff4b] = d->io[0xff4c] = d->pending_irq;
    }
}
/* The FSI interrupt controller is separate from the DSP mailbox events.
 * INT_ST is write-zero-to-clear; both masks must enable the port. */
static bool fsi_register_irq_mode(Core *d)
{
    return d->fsi[0].register_irq || d->fsi[1].register_irq;
}

static unsigned fsi_pending_vector(Core *d)
{
    unsigned base = d->fsi_base;
    unsigned pending = d->io[base + 0x80] & d->io[base + 0x81] & d->io[base + 0x82];
    for (unsigned port = 0; port < 2; port++) {
        FsiTx *f = &d->fsi[port];
        if (f->register_irq && (pending & (1u << (port * 8))))
            return f->irq_vector;
    }
    return 0;
}

static void schedule_next_frame(FsiTx *f)
{
    uint64_t p = (uint64_t)f->phase + f->hz;
    f->next += p / f->rate;
    f->phase = p % f->rate;
}
static unsigned pop_fifo_word(FsiTx *f)
{
    unsigned v = f->fifo[f->head];
    f->head = (f->head + 1) % f->capacity;
    f->level--;
    f->drained++;
    return v;
}
static void fsi_advance(Core *d, unsigned port, uint64_t now)
{
    FsiTx *f = &d->fsi[port];
    if (!f->capacity)
        return;
    if (f->clocked) {
        if (!f->enabled)
            return;
        while (now >= f->next) {
            if (d->ne + f->frame_words >= MAXE) {
                fault_core(d, 1);
                return;
            }
            unsigned before = f->level / f->frame_words;
            int valid = f->level >= f->frame_words;
            for (unsigned k = 0; k < f->frame_words; k++) {
                unsigned v = valid ? pop_fifo_word(f) : 0;
                d->e[d->ne++] = (Effect){FSI_DAC, port, v, k | (valid ? 0 : 0x100), f->next};
            }
            f->frames++;
            if (!valid) {
                f->silent++;
                f->underrun += f->frame_words;
                d->io[d->fsi_base + 2 + port * 16] |= 1;
            }
            if (f->irq_vector && before > f->threshold &&
                f->level / f->frame_words <= f->threshold) {
                if (f->register_irq)
                    d->io[d->fsi_base + 0x80] |= 1u << (port * 8);
                else
                    raise_irq(d, f->irq_bit, f->irq_vector);
                f->irq_count++;
            }
            schedule_next_frame(f);
        }
        return;
    }
    if (!f->period || now < f->next)
        return;
    uint64_t n = (now - f->next) / f->period + 1;
    f->next += n * f->period;
    unsigned drain = n > f->level ? f->level : (unsigned)n;
    for (unsigned i = 0; i < drain; i++)
        pop_fifo_word(f);
    if (n > drain) {
        f->underrun += n - drain;
        d->io[d->fsi_base + 2 + port * 16] |= 1;
    }
}
static uint32_t fsi_status(Core *d, unsigned port)
{
    FsiTx *f = &d->fsi[port];
    unsigned a = d->fsi_base + 2 + port * 16;
    fsi_advance(d, port, (uint64_t)(d->cursor + d->offset));
    uint32_t status = (d->io[a] & ~0x1ff00u) | ((f->level / f->frame_words) << 8);
    /* Observed TX status bit 21 in a live Exword beep dump. The full
     * upper status field's truth table still needs hardware measurement. */
    if (f->register_irq)
        status = (status & ~0x300000u) | (f->level ? 0x200000u : 0);
    return status;
}
static uint32_t io_read(Core *d, unsigned a)
{
    unsigned off = a - d->fsi_base;
    if ((off == 2 || off == 18) && d->fsi[off >> 4].capacity)
        return fsi_status(d, off >> 4);
    return d->io[a];
}
static void io_write(Core *d, unsigned a, unsigned v)
{
    if (d->irq_routing && a == 0xff4c) {
        d->pending_irq &= v;
        d->io[0xff4b] = d->io[0xff4c] = d->pending_irq;
        return;
    }

    unsigned off = a - d->fsi_base, port = (off >> 4) & 1;
    FsiTx *f = &d->fsi[port];
    if (fsi_register_irq_mode(d) && off >= 0x80 && off <= 0x82) {
        if (off == 0x80)
            d->io[a] &= v & 0x1111u;
        else
            d->io[a] = v & 0x1111u;
        return;
    }
    if (f->capacity && (off == 1 || off == 17 || off == 2 || off == 18 || off == 9 || off == 25)) {
        uint64_t now = (uint64_t)(d->cursor + d->offset);
        fsi_advance(d, port, now);
        if ((off & 15) == 2) {
            d->io[a] &= (v & 0x11) | 0x31ff00;
            return;
        }
        if ((off & 15) == 1 && (v & 1)) {
            f->level = f->head = f->tail = 0;
            d->io[d->fsi_base + 2 + port * 16] &= ~0x11u;
            f->next = now + f->period;
            if (f->clocked) {
                f->next = now;
                f->phase = 0;
                schedule_next_frame(f);
            }
        }
        if ((off & 15) == 9) {
            if (f->level == f->capacity) {
                f->overflow++;
                d->io[d->fsi_base + 2 + port * 16] |= 0x10;
            } else {
                f->fifo[f->tail] = v;
                f->tail = (f->tail + 1) % f->capacity;
                f->level++;
                f->accepted++;
                emit_effect(d, FSI_TX, port, v, 0);
            }
        }
    }
    d->io[a] = v;
}
/* X/Y/IO addressing and memory-side effects. */

int spu_io_trace;
static uint32_t read_memory(Core *d, unsigned sp, unsigned a)
{
    a &= 65535;
    d->reads[sp]++;
    if (sp == IO) {
        uint32_t rv = io_read(d, a);
        if (spu_io_trace > 0 && (a >= 0xff40 || (a >= 0xff10 && a < 0xff12))) {
            spu_io_trace--;
            fprintf(stderr, "SPU: io read %04x = %06x at pc %04x\n", a, rv, d->pc);
        }
        return rv;
    }
    if (sp == Y)
        return d->y[a < NY ? a : NY - 1];
    if (spu_io_trace > 0 && getenv("SPU_XREAD") && a < NX &&
        ((d->pc >= 0x1277 && d->pc < 0x1330) || (d->pc >= 0x2912 && d->pc < 0x2932))) {
        spu_io_trace--;
        fprintf(stderr, "SPU: x read %04x = %06x at pc %04x\n", a, d->x[a], d->pc);
    }
    if (a >= NX)
        return d->uf_valid && d->uf_addr == a && d->steps - d->uf_step <= 1 ? d->uf_val : d->xlatch;
    return d->xlatch = d->x[a];
}
static void write_memory(Core *d, unsigned sp, unsigned a, uint32_t v)
{
    a &= 65535;
    v &= M24;
    d->writes[sp]++;
    if (sp == X) {
        if (a >= NX) {
            d->uf_valid = 1;
            d->uf_addr = a;
            d->uf_val = v;
            d->uf_step = d->steps;
            return;
        }
        d->x[a] = v;
    } else if (sp == Y) {
        if (a >= NY)
            return;
        d->y[a] = v;
    } else {
        io_write(d, a, v);
        if (a == 0xff5c && (v & 0x11)) {
            unsigned sz = (v >> 12) & 3, dir = v & 0x11,
                     addr = ((d->io[0xff56] & 65535) << 16) | (d->io[0xff57] & 65535);
            unsigned width = sz < 3 ? 4 >> sz : 0;
            if (d->pending || !width || (dir != 1 && dir != 16) || addr % width ||
                addr < 0x0c000000 || addr > 0x0d000000 - width) {
                fault_core(d, 2);
                return;
            }
            d->pending = dir;
            d->width = width;
            d->addr = addr;
            d->val = ((d->io[0xff58] & 65535) << 16) | (d->io[0xff59] & 65535);
            d->ctrl = v;
            d->bus_due = d->cursor + d->offset + d->latency;
        }
        if (d->irq_routing && (a == 0xff4b || a == 0xff4c))
            v = d->pending_irq;
    }
    emit_effect(d, sp, a, v, 0);
}
/* Address generators and parallel move micro-operations. */

static unsigned reverse_bits16(unsigned v)
{
    unsigned r = 0;
    for (int i = 0; i < 16; i++) {
        r = (r << 1) | (v & 1);
        v >>= 1;
    }
    return r;
}
static unsigned updated_pointer(const Core *d, unsigned ptr, int mode)
{
    unsigned p = read_cell(d, ptr) & 65535;
    if (mode >= -2 && mode <= 2)
        return (p + mode) & 65535;
    unsigned off = read_cell(d, ptr + ((ptr < 16) ? 8 : 4)) & 65535;
    if (mode == 3)
        return (p + off) & 65535;
    if (mode == 4)
        return (p - off) & 65535;
    unsigned mr = read_cell(d, ptr + (ptr < 16 ? 24 : 16));
    if (!(mr & 0x4000))
        return reverse_bits16(reverse_bits16(p) + reverse_bits16(off));
    int s = (int)sign_extend(off, 16), r = (int)p + s, m = mr & 0x3fff;
    if (m) {
        unsigned mask = 0;
        while (mask < (unsigned)(m - 1))
            mask = (mask << 1) | 1;
        int base = p & ~mask;
        if (s >= 0) {
            if (((r - ((base + m) & 65535)) & 0x1ffff) < 0x10000)
                r -= m;
        } else if (r < base)
            r += m;
    }
    return r & 65535;
}
/* Moves read the pre-word cells. For dual halves, both reads precede
 * either write, with the silicon register-pair collision rule. */
static void execute_moves(Core *d, const CompactMove *m, Writes *w)
{
    if (m[0].op == NOP && m[1].op == NOP)
        return;
    uint32_t values[2] = {0};
    int dest[2] = {-1, -1};
    unsigned addr[2] = {0}, nv[2] = {0};
    int update[2] = {0};
    for (int j = 0; j < 2; j++) {
        const CompactMove *t = &m[j];
        if (t->op == NOP)
            continue;
        if (t->ptr >= 0) {
            addr[j] = (read_cell(d, t->ptr) + t->imm) & 65535;
            update[j] = t->upd != 99;
            if (update[j])
                nv[j] = updated_pointer(d, t->ptr, t->upd);
        }
        switch (t->op) {
        case LD:
        case XP_LD:
            values[j] = read_memory(d, t->sp, addr[j]);
            dest[j] = t->reg;
            if (t->op == XP_LD && t->reg == t->ptr) {
                if (t->upd)
                    values[j] |= nv[j];
                update[j] = 0;
            }
            break;
        case MOV:
            dest[j] = t->reg;
            values[j] = read_move_port(d, t->src);
            break;
        case IMM:
            dest[j] = t->reg;
            values[j] = t->imm;
            break;
        case ST:
            values[j] = read_move_port(d, t->reg);
            break;
        case LONG_LD: {
            uint64_t hi = read_memory(d, Y, addr[j]);
            queue_long_accumulator(w, t->reg, (hi << 24) | read_memory(d, X, addr[j]));
            break;
        }
        case LONG_ST: {
            uint64_t v = read_long_accumulator(d, t->reg);
            write_memory(d, Y, addr[j], v >> 24);
            write_memory(d, X, addr[j], v);
            break;
        }
        case LEA:
            queue_cell_write(
                w, t->reg,
                (read_cell(d, t->src) + t->imm + (t->sp >= 0 ? read_cell(d, t->sp) : 0)) & 65535);
            break;
        case CLR:
        case UPDATE:
            break;
        case ACCMOV:
            queue_long_accumulator(w, t->reg, read_long_accumulator(d, t->src));
            break;
        case ACCIMM:
            queue_long_accumulator(w, t->reg, (uint64_t)(int64_t)t->imm);
            break;
        default:
            fault_core(d, 3);
            return;
        }
    }
    if (dest[0] >= 0 && dest[1] >= 0 && (dest[0] >> 1) == (dest[1] >> 1)) {
        unsigned c = dest[0] | dest[1];
        queue_move_load(w, c, values[(c & 2) ? 0 : 1], 1);
    } else
        for (int j = 0; j < 2; j++)
            if (dest[j] >= 0)
                queue_move_load(w, dest[j], values[j], m[j].acc);
    for (int j = 0; j < 2; j++) {
        if (m[j].op == ST || m[j].op == CLR)
            write_memory(d, m[j].sp, addr[j], values[j]);
        if (update[j])
            queue_cell_write(w, m[j].ptr, nv[j]);
    }
}
/* Condition codes and integer/fixed-point ALU operations. */

static int test_condition(unsigned f, unsigned c)
{
    int z = (f >> 5) & 1, n = (f >> 4) & 1, v = (f >> 6) & 1, lt = n ^ v;
    int r[] = {0, 1, z, !z, lt, !lt, z | lt, !z && !lt};
    return r[c & 7];
}
static unsigned signed_compare_flags(int64_t x, int64_t y)
{
    int64_t t = x - y, r = sign_extend(t, 56);
    return ((x & M56) >= (y & M56)) | ((r < 0) << 1) | ((r == 0) << 2) | ((t != r) << 3);
}
static unsigned unsigned_compare_flags(int64_t x, int64_t y)
{
    uint64_t a = x & M48, b = y & M48;
    return (a >= b) | ((a < b) << 1) | ((a == b) << 2);
}
static int execute_alu(Core *d, uint32_t w, Writes *o)
{
    unsigned op = w >> 24, k = (w >> 21) & 7, s = (w >> 18) & 7, b = (w >> 15) & 7;
    int64_t x = read_accumulator(d, s), y = read_accumulator(d, b), i = sign_extend(b, 3),
            h = i * INT64_C(16777216);
    unsigned cnt = read_cell(d, b) & 63, f = read_cell(d, 50);
    __int128 r = 0;
    int wrap48 = 0;
    switch (op) {
    case 0x80:
    case 0x81:
        r = x + i;
        wrap48 = op == 0x81;
        break;
    case 0x82:
    case 0x83:
    case 0x92:
    case 0x93:
    case 0xa2:
    case 0xa3:
        y = op < 0x90 ? i : op < 0xa0 ? h : y;
        queue_cell_write(
            o, 50,
            (f & ~0x7f8u) |
                ((op & 1 ? unsigned_compare_flags(x, y) : signed_compare_flags(x, y)) << 3));
        return 0;
    case 0x84:
    case 0x85:
    case 0x86:
    case 0x87:
    case 0x8c:
    case 0x8d:
    case 0x8e:
    case 0x8f:
        r = i;
        break;
    case 0x8b:
        r = sign_extend(w >> 15, 6);
        break;
    case 0x9b:
        r = sign_extend(w >> 15, 6) * INT64_C(16777216);
        break;
    case 0x9c:
    case 0x9d:
    case 0x9e:
    case 0x9f:
        r = h;
        break;
    case 0x88:
        r = x & i;
        break;
    case 0x89:
        r = x | i;
        break;
    case 0x8a:
        r = x ^ i;
        break;
    case 0x90:
    case 0x91:
        r = x + h;
        wrap48 = op == 0x91;
        break;
    case 0x94:
    case 0x95:
        r = (__int128)x * ((__int128)1 << b);
        wrap48 = op == 0x95;
        break;
    case 0x96:
        r = x >> b;
        break;
    case 0x97:
        r = (x & M48) >> b;
        wrap48 = 1;
        break;
    case 0x98:
        r = x & h;
        break;
    case 0x99:
        r = x | h;
        break;
    case 0x9a:
        r = x ^ h;
        break;
    case 0xa0:
    case 0xa1:
        r = x + y;
        wrap48 = op == 0xa1;
        break;
    case 0xa4:
    case 0xa5:
        r = (__int128)x * ((__int128)1 << cnt);
        wrap48 = op == 0xa5;
        break;
    case 0xa6:
        r = x >> cnt;
        break;
    case 0xa7:
        r = (x & M48) >> cnt;
        wrap48 = 1;
        break;
    case 0xa8:
    case 0xac:
        r = x & y;
        break;
    case 0xa9:
    case 0xad:
        r = x | y;
        break;
    case 0xaa:
        r = x ^ y;
        break;
    case 0xab:
    case 0xb6:
    case 0xb7:
        r = y;
        break;
    case 0xbb:
        r = y;
        wrap48 = 1;
        break;
    case 0xae:
        r = sign_extend(x + y, 56) >> 1;
        break;
    case 0xaf:
        r = sign_extend(x - y, 56) >> 1;
        break;
    case 0xb0:
    case 0xb1:
        r = x - y;
        wrap48 = op == 0xb1;
        break;
    case 0xb4: {
        int64_t x2 = 2 * x, dv = y & M48, t = (f & 16) ? x2 + dv : x2 - dv;
        uint64_t u = (uint64_t)x2 & ((UINT64_C(1) << 57) - 1);
        int64_t t56 = sign_extend(t, 56);
        unsigned neg = t56 < 0,
                 cy = (f & 16) ? (unsigned)((u + dv) >> 57) : (unsigned)(u >= (uint64_t)dv);
        queue_cell_write(o, 50,
                         (f & ~0x7f8u) |
                             ((cy | (neg << 1) | ((t56 == 0) << 2) | ((t != t56) << 3)) << 3));
        r = k < 4 ? t56 | !neg : t56;
        break;
    }
    case 0xb2:
        r = x > y ? x : y;
        break;
    case 0xb3:
        r = x < y ? x : y;
        break;
    case 0xb8:
        r = -y;
        break;
    case 0xb9: {
        uint64_t q = y >= 0 ? (uint64_t)y : (uint64_t)~y;
        int bl = q ? 64 - __builtin_clzll(q) : 0;
        r = (y ? 47 - bl : 0) * INT64_C(16777216);
        break;
    }
    case 0xba:
        r = y < 0 ? -y : y;
        break;
    case 0xbc:
    case 0xbd:
    case 0xbe:
    case 0xbf:
        if (!test_condition(f, s)) {
            if (k < 4) {
                queue_cell_write(o, 52 + k, read_cell(d, 52 + k));
                queue_cell_write(o, 56 + k, read_cell(d, 56 + k));
                queue_cell_write(o, 60 + k, read_cell(d, 60 + k));
            } else
                queue_cell_write(o, k, read_cell(d, k));
            return 0;
        }
        r = op == 0xbc   ? read_accumulator(d, k) - y
            : op == 0xbd ? y
            : op == 0xbe ? read_accumulator(d, k) + y
                         : -y;
        break;
    default:
        return -1;
    }
    if (wrap48)
        r = sign_extend((uint64_t)r, 48);
    queue_accumulator_result(o, k, r);
    return 0;
}
/* MAC decode: all C/D/E/F rows; products are latched before the move.
 * E and F share the same ALU-path encoding. D8 has two independent products. */
#define BIT(w, k) (((w) >> (k)) & 1u)
static int64_t multiply_operands(const Core *d, unsigned i, unsigned j, unsigned kind)
{
    if (kind == 1)
        return 2 * sign_extend(read_cell(d, i), 24) * (int64_t)read_cell(d, j);
    if (kind == 2)
        return sign_extend(2 * (uint64_t)read_cell(d, i) * read_cell(d, j), 49);
    return 2 * sign_extend(read_cell(d, i), 24) * sign_extend(read_cell(d, j), 24);
}
static void append_product(Products *p, unsigned t, unsigned rst, unsigned sub, int64_t v,
                           int steal)
{
    p->p[p->n++] = (Product){(int)t, (int)rst, steal, (int)sub, sub ? -v : v};
}
static Products decode_products(const Core *d, uint32_t w)
{
    Products p = {0};
    unsigned maj = w >> 24, b27 = BIT(w, 27), cl = (maj >> 4) & 3;
    if (maj < 0xc0)
        return p;
    if (cl == 0 && !b27) {
        append_product(&p, BIT(w, 21), BIT(w, 23), BIT(w, 22),
                       multiply_operands(d, 4 + BIT(w, 25), 4 + 2 * BIT(w, 26) + BIT(w, 24), 0), 1);
    } else if (cl == 0) {
        unsigned i, j;
        if (BIT(w, 20)) {
            i = 4 + BIT(w, 18);
            j = 6 + BIT(w, 19);
        } else {
            i = 6 + BIT(w, 19);
            j = 6 + BIT(w, 18);
        }
        append_product(&p, 2 + BIT(w, 15), BIT(w, 17), BIT(w, 16), multiply_operands(d, i, j, 0),
                       0);
    } else if (cl == 1 && !b27) {
        int64_t v;
        if (BIT(w, 25)) {
            unsigned b20 = BIT(w, 20), b21 = BIT(w, 21), y = 4 + 2 * b21 + BIT(w, 24),
                     x = 4 + BIT(w, 23) + 2 * (b20 & (1 - b21)),
                     z = 6 + BIT(w, 22) - 2 * (b20 & b21);
            v = 2 *
                sign_extend(sign_extend(read_cell(d, x), 24) +
                                (BIT(w, 19) ? -1 : 1) * sign_extend(read_cell(d, z), 24),
                            24) *
                sign_extend(read_cell(d, y), 24);
        } else
            v = multiply_operands(d, 4 + 2 * BIT(w, 22) + BIT(w, 21),
                                  4 + 2 * BIT(w, 20) + BIT(w, 19),
                                  BIT(w, 24)   ? 1
                                  : BIT(w, 23) ? 2
                                               : 0);
        append_product(&p, (w >> 15) & 3, BIT(w, 18), BIT(w, 17), v, 1);
    } else if (cl == 1) {
        unsigned b23 = BIT(w, 23);
#if defined(SPU_EXPERIMENT_SSE41)
        if (!BIT(w, 17)) {
            /* Two signed 24x24 products from the same issue packet. */
            __m128i x = _mm_set_epi32(0, (int)sign_extend(read_cell(d, 6 + BIT(w, 16)), 24), 0,
                                      (int)sign_extend(read_cell(d, 4 + BIT(w, 22)), 24));
            __m128i y =
                _mm_set_epi32(0, (int)sign_extend(read_cell(d, (b23 ? 4 : 6) + BIT(w, 15)), 24), 0,
                              (int)sign_extend(read_cell(d, 4 + 2 * b23 + BIT(w, 21)), 24));
            __m128i v = _mm_slli_epi64(_mm_mul_epi32(x, y), 1);
            append_product(&p, BIT(w, 24), BIT(w, 26), BIT(w, 25), (int64_t)_mm_cvtsi128_si64(v),
                           1);
            append_product(&p, 2 + BIT(w, 18), BIT(w, 20), BIT(w, 19),
                           (int64_t)_mm_extract_epi64(v, 1), 0);
        } else
#else
        if (!BIT(w, 17))
            append_product(&p, BIT(w, 24), BIT(w, 26), BIT(w, 25),
                           multiply_operands(d, 4 + BIT(w, 22), 4 + 2 * b23 + BIT(w, 21), 0), 1);
#endif
            append_product(&p, 2 + BIT(w, 18), BIT(w, 20), BIT(w, 19),
                           multiply_operands(d, 6 + BIT(w, 16), (b23 ? 4 : 6) + BIT(w, 15), 0), 0);
    }
    return p;
}
static unsigned decode_accumulator_terms(uint32_t w, Term t[2])
{
    static const unsigned ealu[8][2] = {{0xa0, 0xa1}, {0xa2, 0xa3}, {0xb0, 0xb1}, {0xb2, 0xb3},
                                        {0xa8, 0xa9}, {0xae, 0xaf}, {0xb8, 0xb9}, {0xba, 0xbb}};
    unsigned maj = w >> 24, cl = (maj >> 4) & 3, b27 = BIT(w, 27), n = 0;
    if (cl == 0 && !b27)
        t[n++] = (Term){0,
                        2 + (int)BIT(w, 18),
                        2 - 2 * (int)BIT(w, 17) + (int)BIT(w, 15),
                        2 + (int)BIT(w, 16),
                        (int)BIT(w, 19),
                        (int)BIT(w, 20)};
    else if (cl == 0)
        t[n++] = (Term){1,
                        (int)BIT(w, 24),
                        (int)BIT(w, 22),
                        2 * (int)BIT(w, 23) + (int)BIT(w, 21),
                        (int)((maj >> 1) & 3),
                        0};
    else if (cl >= 2) {
        t[n++] = (Term){0,
                        2 + (int)BIT(w, 18),
                        2 * (1 - (int)BIT(w, 23)) + (int)BIT(w, 15),
                        2 + (int)BIT(w, 16),
                        (int)BIT(w, 19),
                        (int)BIT(w, 20)};
        t[n++] = (Term){2,
                        (int)BIT(w, 24),
                        (int)BIT(w, 22),
                        2 * (int)BIT(w, 23) + (int)BIT(w, 21),
                        (int)ealu[(maj >> 1) & 7][BIT(w, 17)],
                        0};
    }
    return n;
}
static void land_pending_products(Core *d, Writes *w)
{
    for (unsigned j = 0; j < d->prod.n; j++) {
        Product p = d->prod.p[j];
        queue_accumulator_result(w, p.t, p.p + (p.rst ? 0 : read_accumulator(d, p.t)));
    }
}
/* Instruction cost, hardware-loop bookkeeping and delayed control flow. */

static int instruction_cycles(uint32_t w)
{
    return w >> 24 >= 0x40 && w >> 24 < 0x80 ? 2 : 1;
}
static void remove_loop(Core *d, int j)
{
    memmove(d->issued + j, d->issued + j + 1, (--d->ni - j) * sizeof(Loop));
}
static Loop *current_loop(Core *d)
{
    return d->nl && (d->loops[d->nl - 1].role || d->loops[d->nl - 1].live) ? &d->loops[d->nl - 1]
                                                                           : NULL;
}
static void activate_issued_loops(Core *d)
{
    for (int j = 0; j < d->ni;) {
        Loop e = d->issued[j];
        if (e.saved && e.arm <= d->cursor) {
            remove_loop(d, j);
            for (int k = 0; k < d->nl; k++)
                d->loops[k].live = 0;
            e.role = 1;
            e.start = e.succ;
            if (d->nl == 4 || e.start < 0) {
                fault_core(d, 4);
                return;
            }
            d->loops[d->nl++] = e;
        } else
            j++;
    }
}
static int advance_loop_state(Core *d, unsigned pc, int n)
{
    if (d->ni) {
        for (int j = 0; j < d->ni; j++) {
            Loop *e = &d->issued[j];
            if (e->succ < 0 && d->cursor <= e->arm - 1 && e->arm - 1 < d->cursor + n)
                e->succ = pc + 1;
        }
        activate_issued_loops(d);
        for (int j = 0; j < d->ni;) {
            Loop *e = &d->issued[j];
            if (e->push > d->cursor || e->saved) {
                j++;
                continue;
            }
            e->saved = 1;
            Loop *t = current_loop(d);
            int saved = 0;
            for (int k = 0; k < d->nl; k++)
                saved += !d->loops[k].role;
            int hit = t && t->end == (int)pc;
            if (hit && t->count == 1) {
                remove_loop(d, j);
                if (!saved && t->role) {
                    t->role = 0;
                    return -1;
                }
                continue;
            }
            if (hit && t->role && saved >= 2) {
                fault_core(d, 5);
                return -1;
            }
            if (t && t->role) {
                if (saved >= 3) {
                    remove_loop(d, j);
                    continue;
                }
                t->role = 0;
                t->live = 1;
            }
            j++;
        }
        activate_issued_loops(d);
    }
    Loop *t = current_loop(d);
    if (t && t->end == (int)pc) {
        if (t->count > 1) {
            t->count--;
            return t->start;
        }
        if (t->role) {
            d->nl--;
            if (d->nl)
                d->loops[d->nl - 1].role = 1;
        } else
            t->live = 0;
    }
    return -1;
}
static void issue_loop(Core *d, unsigned end, unsigned count)
{
    if (d->ni == 4) {
        fault_core(d, 6);
        return;
    }
    d->issued[d->ni++] = (Loop){.end = end,
                                .count = (count & 4095) ? count & 4095 : 4096,
                                .start = -1,
                                .succ = -1,
                                .push = d->cursor + 2,
                                .arm = d->cursor + 3};
}
static void schedule_branch(Core *d, unsigned t, unsigned shadow, int delayed)
{
    if (d->cursor <= d->slot || d->nb == 4) {
        fault_core(d, 7);
        return;
    }
    int64_t due = d->cursor + shadow + 1;
    d->br[d->nb++] = (Branch){due, t};
    d->last_cycle = d->cursor;
    d->last_due = due;
    d->last_word = d->prog[d->pc].word;
    if (delayed) {
        if (d->slot < d->cursor + shadow)
            d->slot = d->cursor + shadow;
    } else
        d->squash = d->cursor + shadow;
}
static void execute_control(Core *d, uint32_t w, Writes *o, unsigned next_fetch)
{
    unsigned op = w >> 24, b = (w >> 16) & 255, a = w & 65535, c = (b >> 1) & 63;
    if (op >= 0x3c && op <= 0x3f) {
        op = 0x3c;
        if (b >= 0x80) {
            if (b < 0xc0)
                b = 0x80;
            else {
                b &= ~0x20u;
                if (b >= 0xd0)
                    b &= ~7u;
            }
        }
    }
    switch (op) {
    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
        c = (w >> 20) & 63;
        queue_move_load(o, c, normalize_cell(c, (uint32_t)sign_extend(w, 20)), c < 4);
        return;
    case 0x34:
    case 0x35:
    case 0x36:
        if (op != 0x35)
            write_memory(d, X, a, sign_extend(b, 8));
        if (op != 0x34)
            write_memory(d, Y, a, op == 0x35 ? sign_extend(b, 8) : b & 128 ? M24 : 0);
        return;
    case 0x37:
        write_memory(d, IO, a, sign_extend(b, 8));
        return;
    case 0x38:
        if (b & 1)
            write_memory(d, b & 128 ? Y : X, a, read_move_port(d, c));
        else {
            if (d->uf_valid && d->steps - d->uf_step == 1)
                d->uf_step = d->steps;
            queue_move_load(o, c, read_memory(d, b & 128 ? Y : X, a), c < 4);
        }
        return;
    case 0x39: {
        unsigned k = (b >> 1) & 3;
        if (b & 128) {
            k = (unsigned[]){2, 3, 6, 7}[k];
            if (b & 1)
                write_memory(d, IO, a, read_move_port(d, k));
            else
                queue_move_load(o, k, read_memory(d, IO, a), k < 4);
        } else if (b & 1) {
            uint64_t v = read_long_accumulator(d, k);
            write_memory(d, Y, a, v >> 24);
            write_memory(d, X, a, v);
        } else {
            uint64_t hi = read_memory(d, Y, a);
            queue_long_accumulator(o, k, (hi << 24) | read_memory(d, X, a));
        }
        return;
    }
    case 0x3a:
        if (b & 128) {
            if (w & 0x400000)
                queue_long_accumulator(o, (w >> 20) & 3, (uint64_t)sign_extend(w, 20));
            else
                queue_cell_write(o, 8 + ((w >> 19) & 7), read_cell(d, 8 + ((w >> 16) & 7)) + w);
            return;
        }
        a = (a + read_cell(d, 47)) & 65535;
        if (b & 1)
            write_memory(d, X, a, read_move_port(d, c));
        else
            queue_move_load(o, c, read_memory(d, X, a), c < 4);
        return;
    case 0x3b:
        if ((b & 0xc0) == 0xc0) {
            d->nl = d->ni = 0;
            queue_cell_write(o, 49, d->pc);
            queue_cell_write(o, 51, read_cell(d, 50));
            queue_cell_write(o, 50, read_cell(d, 50) & ~4);
            if (next_fetch >= NP) {
                fault_core(d, 8);
                return;
            } /* S51: operand is next fetched word, including taken branch target. */
            if (d->cursor == d->slot) {
                d->slot = d->cursor - 1;
            }
            schedule_branch(d, d->prog[next_fetch].word & 65535, 1, 0);
        } else if (b & 128) {
            queue_cell_write(o, 48, d->pc + 2);
            schedule_branch(d, a, 1, 1);
        } else if (!(b & 64) || test_condition(read_cell(d, 50), b & 7))
            schedule_branch(d, a, b & 64 ? 2 : 1, !(b & 32));
        return;
    case 0x3c:
        if (b >= 0xc0 && b <= 0xc7) {
            issue_loop(d, a, read_cell(d, b & 7));
            return;
        }
        if (b >= 0xc8 && b <= 0xcf) {
            queue_cell_write(o, 8 + (b & 7), read_cell(d, 47) + a);
            return;
        }
        if (b == 0xd0) {
            queue_cell_write(o, 47, read_cell(d, 47) + a);
            return;
        }
        if (b == 0x80) {
            d->stopped = 2;
            return;
        }
        if (b < 0x40) {
            queue_cell_write(o, 49, d->pc + 1);
            queue_cell_write(o, 51, read_cell(d, 50));
            queue_cell_write(o, 50, read_cell(d, 50) & ~4);
            schedule_branch(d, a & 7, 1, 0);
            return;
        }
        if (b < 0x80) {
            queue_cell_write(o, 49, a);
            d->stopped = 2;
            return;
        }
        if (b == 0xd8) {
            unsigned sub = (a >> 8) & 15, nn = a & 255;
            switch (sub) {
            case 0:
                schedule_branch(d, read_cell(d, 8 + (nn & 7)), 2, 1);
                return;
            case 1:
                if (test_condition(read_cell(d, 50), (nn >> 3) & 7))
                    schedule_branch(d, read_cell(d, 8 + (nn & 7)), 2, 1);
                return;
            case 2:
                queue_cell_write(
                    o, 48,
                    d->pc + (d->pc + 1 < NP && instruction_cycles(d->prog[d->pc + 1].word) == 2
                                 ? 2
                                 : 3));
                schedule_branch(d, read_cell(d, 8 + (nn & 7)), 2, 1);
                return;
            case 3:
                schedule_branch(d, read_cell(d, 48), 2, 1);
                return;
            case 4:
            case 8:
                queue_cell_write(o, 50, read_cell(d, 51));
                schedule_branch(d, read_cell(d, 49), sub == 4 ? 1 : 2, sub == 8);
                return;
            case 5:
            case 6:
                queue_cell_write(o, 50,
                                 sub == 5 ? read_cell(d, 50) | (1u << (nn & 15))
                                          : read_cell(d, 50) & ~(1u << (nn & 15)));
                return;
            case 7:
                d->stopped = 1;
                return;
            default:
                return;
            }
        }
        fault_core(d, 8);
        return;
    default:
        if (op >= 0x20 && op < 0x30)
            issue_loop(d, a, (w >> 16) & 4095);
        else if (op >= 0x20)
            fault_core(d, 8);
    }
}
/* Shared pair ports and MAC landing/steal behavior, from the reference
 * _alu_follow / _mac_follow. Writes are separate until final OR commit. */
/* MAC/ALU overlap and accumulator-port conflicts. */

static unsigned flags_add(int64_t x, int64_t y)
{
    int64_t t = x + y, r = sign_extend(t, 56);
    return (unsigned)(((x & M56) + (y & M56)) >> 56) | ((r < 0) << 1) | ((r == 0) << 2) |
           ((t != r) << 3);
}
static unsigned steal_flags(Core *d, Product p, unsigned tr)
{
    int64_t base = p.rst ? 0 : read_accumulator(d, tr);
    return p.sub ? signed_compare_flags(base, -p.p) : p.rst ? 5 : flags_add(base, p.p);
}
static int same_accumulator_pair(int a, int t)
{
    return a >= 0 && a < 4 && (a >> 1) == (t >> 1);
}
static unsigned paired_landing_target(unsigned t, unsigned r)
{
    return (t & 2) | ((t | r) & 1);
}
static uint64_t accumulator_write_mask(unsigned k)
{
    return (UINT64_C(1) << (52 + k)) | (UINT64_C(1) << (56 + k)) | (UINT64_C(1) << (60 + k));
}
static void merge_writes(Writes *d, const Writes *s, int overwrite)
{
    uint64_t m = overwrite ? s->mask : s->mask & ~d->mask;
    while (m) {
        unsigned c = __builtin_ctzll(m);
        m &= m - 1;
        d->v[c] = s->v[c];
        d->mask |= UINT64_C(1) << c;
    }
}
static void redirect_writes(Writes *w, unsigned a, unsigned b)
{
    if (a == b)
        return;
    uint64_t m = w->mask & accumulator_write_mask(a);
    for (unsigned c = 52 + a; c <= 60 + a; c += 4)
        if (m & (UINT64_C(1) << c)) {
            uint32_t v = w->v[c];
            w->mask &= ~(UINT64_C(1) << c);
            queue_cell_write(w, c - a + b, v);
        }
}
static int is_compare(unsigned op)
{
    return op == 0x82 || op == 0x83 || op == 0x92 || op == 0x93 || op == 0xa2 || op == 0xa3;
}
static int alu_source(uint32_t w)
{
    unsigned op = w >> 24;
    if (op == 0x8b || op == 0x9b || op == 0xbb || op == 0xb8 || op == 0xb9 || op == 0xba)
        return -1;
    return op >= 0xbc ? (w >> 21) & 7 : (w >> 18) & 7;
}
static int execute_alu_with_pending_mac(Core *d, uint32_t w, Writes *o)
{
    unsigned op = w >> 24, k = (w >> 21) & 7, s = (w >> 18) & 7, ob = (w >> 15) & 7, n = d->prod.n;
    int sp = alu_source(w), sj = sp, steal = -1;
    unsigned tr[2];
    int64_t val[2];
    Writes cells, macc;
    cells.mask = macc.mask = 0;
    for (unsigned j = 0; j < n; j++) {
        Product p = d->prod.p[j];
        tr[j] = p.t;
        if (!p.rst && same_accumulator_pair(sp, p.t))
            tr[j] = sj = paired_landing_target(p.t, sp);
        val[j] = p.p + (p.rst ? 0 : read_accumulator(d, tr[j]));
        if (p.steal && steal < 0)
            steal = j;
    }
    if (op >= 0xbc) {
        int64_t x = read_accumulator(d, sj), y = read_accumulator(d, ob);
        queue_accumulator_result(&cells, k,
                                 !test_condition(read_cell(d, 50), s) ? x
                                 : op == 0xbc                         ? x - y
                                 : op == 0xbd                         ? y
                                 : op == 0xbe                         ? x + y
                                                                      : -y);
    } else if (execute_alu(d, sj >= 0 && sj != sp ? (w & ~(7u << 18)) | ((unsigned)sj << 18) : w,
                           &cells))
        return -1;
    if (is_compare(op)) {
        for (unsigned j = 0; j < n; j++) {
            Product p = d->prod.p[j];
            int64_t v = val[j];
            if (p.steal)
                queue_cell_write(&cells, 50,
                                 (read_cell(d, 50) & ~0x7f8u) | (steal_flags(d, p, tr[j]) << 3));
            else if (same_accumulator_pair(k, p.t) && steal >= 0)
                v = val[steal];
            else if (same_accumulator_pair(k, p.t)) {
                int64_t x = read_accumulator(d, sj >= 0 && s == (unsigned)sp ? (unsigned)sj : s),
                        y = read_accumulator(d, sj >= 0 && ob == (unsigned)sp ? (unsigned)sj : ob),
                        i = sign_extend(ob, 3);
                if (op < 0x90)
                    y = i;
                else if (op < 0xa0)
                    y = i * INT64_C(16777216);
                v = op & 1 ? (int64_t)(x & M48) - (int64_t)(y & M48) : x - y;
            }
            queue_accumulator_result(&macc, p.t, v);
        }
    } else {
        if (steal >= 0) {
            if (op == 0xb4)
                queue_cell_write(&cells, 50,
                                 (read_cell(d, 50) & ~0x7f8u) |
                                     (steal_flags(d, d->prod.p[steal], tr[steal]) << 3));
            if (cells.mask & ~(UINT64_C(1) << 50)) {
                cells.mask &= UINT64_C(1) << 50;
                queue_accumulator_result(&cells, k, val[steal]);
            }
        }
        for (unsigned j = 0; j < n; j++) {
            Product p = d->prod.p[j];
            if (k < 4 && same_accumulator_pair(k, p.t) && (cells.mask & accumulator_write_mask(k)))
                redirect_writes(&cells, k, paired_landing_target(p.t, k));
            else
                queue_accumulator_result(&macc, p.t, val[j]);
        }
    }
    merge_writes(&macc, &cells, 1);
    o->mask = 0;
    merge_writes(o, &macc, 1);
    return 0;
}
static int64_t view_acc(Core *d, unsigned k, const unsigned map[4])
{
    return read_accumulator(d, k < 4 ? map[k] : k);
}
static int term_alu(Core *d, Term t, const unsigned map[4], Writes *out)
{
    /* Temporarily overlay only the three physical accumulator cells. The
     * worker owns the state and no outside observer reads during a grant. */
    if (map[0] == 0 && map[1] == 1 && map[2] == 2 && map[3] == 3)
        return execute_alu(d,
                           ((unsigned)t.op << 24) | ((unsigned)t.t << 21) | ((unsigned)t.x << 18) |
                               ((unsigned)t.y << 15),
                           out);
    uint32_t save[12];
    for (unsigned j = 0; j < 4; j++)
        for (unsigned k = 0; k < 3; k++)
            save[k * 4 + j] = d->c[52 + k * 4 + j];
    for (unsigned j = 0; j < 4; j++)
        for (unsigned k = 0; k < 3; k++)
            d->c[52 + k * 4 + j] = save[k * 4 + map[j]];
    int rc = execute_alu(d,
                         ((unsigned)t.op << 24) | ((unsigned)t.t << 21) | ((unsigned)t.x << 18) |
                             ((unsigned)t.y << 15),
                         out);
    for (unsigned j = 0; j < 4; j++)
        for (unsigned k = 0; k < 3; k++)
            d->c[52 + k * 4 + j] = save[k * 4 + j];
    return rc;
}
static int64_t term_value(Core *d, Term t, const unsigned map[4])
{
    int64_t x = view_acc(d, t.x, map), y = view_acc(d, t.y, map);
    if (t.kind == 0) {
        int64_t v = t.op ? y - x : x + y;
        return t.half ? sign_extend(v, 56) >> 1 : v;
    }
    switch (t.op) {
    case 0:
        return x + y;
    case 1:
        return x - y;
    case 2:
        return sign_extend(x + y, 56) >> 1;
    default:
        return sign_extend(x - y, 56) >> 1;
    }
}
static int64_t written_acc(Core *d, const Writes *w, unsigned k)
{
    uint64_t v = 0;
    for (unsigned j = 0; j < 3; j++) {
        unsigned c = 52 + 4 * j + k;
        uint32_t x = (w->mask & (UINT64_C(1) << c)) ? w->v[c] : read_cell(d, c);
        if (j == 2)
            x &= 255;
        v |= (uint64_t)x << (24 * j);
    }
    return sign_extend(v, 56);
}
static int execute_mac_with_pending_products(Core *d, uint32_t w, Writes *out)
{
    Term ts[2];
    unsigned nt = decode_accumulator_terms(w, ts), n = d->prod.n, tr[2], maps[2][4];
    int64_t val[2];
    int steal = -1;
    unsigned landed = 0;
    for (unsigned j = 0; j < n; j++) {
        tr[j] = d->prod.p[j].t;
        if (d->prod.p[j].steal && steal < 0)
            steal = j;
    }
    for (unsigned k = 0; k < nt; k++) {
        for (unsigned i = 0; i < 4; i++)
            maps[k][i] = i;
        int r = ts[k].kind == 0 ? ts[k].y : ts[k].x;
        for (unsigned j = 0; j < n; j++) {
            Product p = d->prod.p[j];
            if (!p.rst && same_accumulator_pair(r, p.t)) {
                unsigned q = paired_landing_target(p.t, r);
                tr[j] = q;
                maps[k][r] = maps[k][q];
            }
        }
    }
    for (unsigned j = 0; j < n; j++) {
        Product p = d->prod.p[j];
        val[j] = p.p + (p.rst ? 0 : read_accumulator(d, tr[j]));
    }
    for (unsigned k = 0; k < nt; k++) {
        Term t = ts[k];
        int64_t v;
        if (t.kind == 2) {
            Writes ov;
            ov.mask = 0;
            if (term_alu(d, t, maps[k], &ov))
                return -1;
            if (!(ov.mask & accumulator_write_mask(t.t))) {
                if (steal >= 0)
                    queue_cell_write(&ov, 50,
                                     (read_cell(d, 50) & ~0x7f8u) |
                                         (steal_flags(d, d->prod.p[steal], tr[steal]) << 3));
                merge_writes(out, &ov, 1);
                continue;
            }
            v = written_acc(d, &ov, t.t);
        } else
            v = term_value(d, t, maps[k]);
        if (steal >= 0 && t.kind != 0)
            v = val[steal];
        int coll = -1;
        for (unsigned j = 0; j < n; j++)
            if (same_accumulator_pair(t.t, d->prod.p[j].t)) {
                coll = j;
                break;
            }
        if (coll >= 0) {
            if (t.kind == 0)
                v = val[coll];
            queue_accumulator_result(out, paired_landing_target(d->prod.p[coll].t, t.t), v);
            landed |= 1u << coll;
        } else
            queue_accumulator_result(out, t.t, v);
    }
    for (unsigned j = 0; j < n; j++)
        if (!(landed & (1u << j))) {
            Writes m;
            m.mask = 0;
            queue_accumulator_result(&m, d->prod.p[j].t, val[j]);
            merge_writes(out, &m, 0);
        }
    return 0;
}
/* Fetch, resolve redirects, read operands, land the previous MAC, then commit. */
static void pc_hit(Core *d)
{
    static const unsigned hits[] = {
        0xc3a,  0xcd0,  0xcda,  0xd03, 0xd09, 0xd14, 0xc97,  0x1394, 0x1492, 0x42f,
        0x634,  0x17c4, 0x9ac,  0xb05, 0xb2b, 0xb85, 0x95a,  0x123e, 0xd39,  0xd61,
        0xd7b,  0xd86,  0xd90,  0xdaa, 0xb99, 0xbf2, 0xc49,  0xca7,  0xd13,  0xba8,
        0xbc7,  0xbec,  0xc47,  0xc03, 0xc11, 0xae6, 0x9de,  0xa0e,  0xa59,  0xaa0,
        0x1af3, 0x282b, 0x18fb, 0x4fc, 0x57a, 0x1e1, 0x2331, 0x6c5,  0x7e3};
    static unsigned char seen[4][0x4000];
    static Core *cores[4];
    unsigned ci = 0;
    while (ci < 3 && cores[ci] && cores[ci] != d)
        ci++;
    cores[ci] = d;
    static int on = -1;
    if (on < 0)
        on = getenv("SPU_PCHITS") != NULL;
    static unsigned long cnt[4][0x4000];
    if (on && d->pc < 0x4000)
        for (unsigned h = 0; h < sizeof hits / sizeof *hits; h++)
            if (hits[h] == d->pc) {
                unsigned long n = ++cnt[ci][d->pc];
                unsigned long p = 1;
                while (p < n)
                    p *= 10;
                if (p != n)
                    break;
                seen[ci][d->pc] = 1;
                fprintf(stderr, "SPU: core#%u (dsp0=%d) hit pc %04x x%lu\n", ci,
                        d->prog[0x1f9c].word == 0x3c800000, d->pc, n);
            }
}

static int execute_instruction(Core *d)
{
    pc_hit(d);
    unsigned pc = d->pc;
    if (pc >= NP) {
        fault_core(d, 9);
        return 0;
    }
    CompactInsn *ins = &d->prog[pc];
    uint32_t w = ins->word;
    unsigned op = w >> 24;
    int n = instruction_cycles(w);
    d->steps++;
    if (d->trace_opcodes && d->cursor > d->squash)
        d->opcode_counts[op]++;
    int redir = (d->nl || d->ni) ? advance_loop_state(d, pc, n) : -1;
    if (d->stopped)
        return 0;
    unsigned next = redir < 0 ? pc + 1 : (unsigned)redir;
    int due = -1;
    for (int j = 0; j < d->nb; j++)
        if (d->br[j].due <= d->cursor + n && (due < 0 || d->br[j].due < d->br[due].due))
            due = j;
    if (due >= 0) {
        Branch b = d->br[due];
        d->br[due] = d->br[--d->nb];
        if (redir < 0 || b.due > d->cursor + 1) {
            if (redir >= 0) {
                fault_core(d, 10);
                return 0;
            }
            next = b.target;
        }
    }
    if (d->cursor > d->squash && d->cursor == d->last_cycle + 1) {
        uint32_t prev = d->last_word;
        unsigned pb = (prev >> 16) & 255, wb = (w >> 16) & 255, ps = (prev >> 8) & 15,
                 ws = (w >> 8) & 15;
        int pctl = prev >> 24 >= 0x3c && prev >> 24 <= 0x3f && (pb & 0xd8) == 0xd8;
        int wctl = w >> 16 == 0x3cd8;
        (void)wb;
        int two = (prev >> 24 == 0x3b && (pb & 0xe0) == 0x40) || (pctl && (ps <= 3 || ps == 8));
        if (two && wctl && (ws == 5 || ws == 6) && (w & 15) == 2) {
            for (int j = 0; j < d->nb; j++)
                if (d->br[j].due == d->last_due) {
                    d->br[j] = d->br[--d->nb];
                    break;
                }
        }
    }
    Writes a, b;
    a.mask = b.mask = 0;
    Products newp = {0};
    if (d->cursor <= d->squash) {
        land_pending_products(d, &a);
        commit_parallel_writes(d, &a, &b);
    } else if (op < 0x40) {
        land_pending_products(d, &a);
        execute_control(d, w, &b, next);
        commit_parallel_writes(d, &a, &b);
    } else if (op < 0x80) {
        land_pending_products(d, &a);
        execute_moves(d, ins->m, &b);
        commit_parallel_writes(d, &a, &b);
        a.mask = b.mask = 0;
        d->offset = 1;
        execute_moves(d, ins->opm, &b);
        commit_parallel_writes(d, &a, &b);
        d->offset = 0;
    } else if (op == 0xb5) {
        land_pending_products(d, &a);
        execute_moves(d, ins->m, &b);
        commit_parallel_writes(d, &a, &b);
    } else if (op >= 0xc0) {
        newp = decode_products(d, w);
        execute_moves(d, ins->m, &b);
        if (execute_mac_with_pending_products(d, w, &a)) {
            fault_core(d, 12);
            return 0;
        }
        commit_parallel_writes(d, &a, &b);
    } else if (op < 0xc0) {
        execute_moves(d, ins->m, &b);
        if ((d->prod.n ? execute_alu_with_pending_mac(d, w, &a) : execute_alu(d, w, &a))) {
            fault_core(d, 12);
            return 0;
        }
        commit_parallel_writes(d, &a, &b);
    } else {
        fault_core(d, 12);
        return 0;
    }
    d->prod = newp;
    if (d->stopped)
        return 0;
    d->pc = next;
    d->cursor += n;
    return n;
}
/* Decode the 15-bit move field once when PRAM is written. Tables match
 * spudis/isa.py, including the two data-side ports and shared S cell. */
static Move make_move(int op, int reg, int src, int sp, int ptr, int mode, int imm, int acc)
{
    return (Move){op, reg, src, sp, ptr, mode, imm, acc};
}
static Move empty_move(void)
{
    return make_move(NOP, 0, 0, -1, -1, 99, 0, 0);
}
static const int upd3[8] = {0, 1, -1, 2, -2, 3, 4, 5}, upd2[4] = {0, 1, 3, 5};
static const int xp_regs[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                56, 57, 58, 59, 52, 53, 54, 55, 24, 25, 26, 27, 60, 61, 62, 63};
static const int xregs[4] = {0, 1, 4, 5}, yregs[4] = {2, 3, 6, 7};
static Move decode_move_half(unsigned h, int y)
{
    const int *regs = y ? yregs : xregs;
    static const int pairs[2][4][2] = {{{4, 0}, {0, 4}, {6, 0}, {2, 4}},
                                       {{6, 2}, {2, 6}, {4, 2}, {0, 6}}};
    if (h >> 5 == 3) {
        if (h & 1) {
            const int *p = pairs[y][(h >> 1) & 3];
            return make_move(MOV, p[0] + ((h >> 4) & 1), p[1] + ((h >> 3) & 1), -1, -1, 99, 0, 1);
        }
        return make_move(IMM, regs[(h >> 3) & 3], 0, -1, -1, 99, sign_extend(h >> 1, 2), 1);
    }
    return make_move(h >> 6 ? ST : LD, regs[(h >> 4) & 3], 0, y ? Y : X,
                     (y ? 24 : 8) + ((h >> 2) & 3), upd2[h & 3], 0, 1);
}
void spu_decode_move(unsigned m, Move out[2])
{
    m &= 0x7fff;
    out[0] = out[1] = empty_move();
    if (m < 0x4000) {
        out[0] = decode_move_half(m >> 7, 0);
        out[1] = decode_move_half(m & 127, 1);
        return;
    }
    unsigned top = (m >> 12) & 3, k;
    Move v = empty_move();
    if (top == 0)
        v = make_move(m & 64 ? ST : XP_LD, xp_regs[(m >> 7) & 31], 0, X, 8 + ((m >> 3) & 7),
                      upd3[m & 7], 0, !(m & 0x800));
    else if (top == 1) {
        k = (m >> 7) & 31;
        k = k < 16 ? k : 48 + (k - 16);
        v = make_move(m & 64 ? ST : LD, k, 0, X, 47, 99, (int)(m & 63) - 64, k < 4);
    } else if (top == 2) {
        k = (m >> 6) & 63;
        v = make_move(MOV, k, m & 63, -1, -1, 99, 0, k < 4);
    } else {
        unsigned sub = (m >> 9) & 7;
        if (sub == 0)
            v = make_move(m & 64 ? LONG_ST : LONG_LD, (m >> 7) & 3, 0, -1, 8 + ((m >> 3) & 7),
                          upd3[m & 7], 0, 0);
        else if (sub == 1)
            v = make_move(m & 32 ? ST : LD, yregs[(m >> 6) & 3], 0, m & 256 ? IO : Y,
                          24 + ((m >> 3) & 3), upd3[m & 7], 0, 1);
        else if (sub == 2)
            v = make_move(LEA, 8 + ((m >> 6) & 7), 47, -1, -1, 99, (int)(m & 63) - 64, 0);
        else if (sub == 3)
            v = make_move(LEA, 8 + ((m >> 6) & 7), 8 + ((m >> 3) & 7), 16 + (m & 7), -1, 99, 0, 0);
        else if (sub == 4)
            v = make_move(LEA, 8 + ((m >> 6) & 7), 8 + ((m >> 3) & 7), -1, -1, 99,
                          sign_extend(m, 3), 0);
        else if (m < 0x7d00) {
            k = ((m >> 5) & 63) - 16;
            if (k >= 20)
                v = make_move(ACCIMM, k - 20, 0, -1, -1, 99, sign_extend(m, 5), 0);
            else {
                k = k < 8 ? k : k < 16 ? 16 + k - 8 : 28 + k - 16;
                v = make_move(IMM, k, 0, -1, -1, 99, sign_extend(m, 5), k < 4);
            }
        } else if (m < 0x7d80)
            v = make_move(LEA, 47, 47, -1, -1, 99, sign_extend(m, 7), 0);
        else if (m < 0x7e00)
            v = make_move(LEA, 24 + ((m >> 5) & 3), 24 + ((m >> 3) & 3), -1, -1, 99,
                          sign_extend(m, 3), 0);
        else {
            unsigned mm = m & 255;
            if (mm < 0x40)
                v = make_move(LEA, 24 + ((mm >> 4) & 3), 24 + ((mm >> 2) & 3), 28 + (mm & 3), -1,
                              99, 0, 0);
            else if (mm < 0x80)
                v = make_move(CLR, 0, 0, X, 8 + ((mm >> 3) & 7), upd3[mm & 7], 0, 0);
            else {
                mm &= 0x9f;
                if (mm < 0x90)
                    v = make_move(ACCMOV, (mm >> 2) & 3, mm & 3, -1, -1, 99, 0, 0);
                else if (mm < 0x98)
                    v = make_move(UPDATE, 0, 0, -1, 8 + (mm & 7), 4, 0, 0);
                else if (mm < 0x9c)
                    v = make_move(UPDATE, 0, 0, -1, 24 + (mm & 3), 4, 0, 0);
            }
        }
    }
    out[0] = v;
}
void spu_decode(uint32_t w, Insn *out)
{
    out->word = w;
    out->m[0] = out->m[1] = out->opm[0] = out->opm[1] = empty_move();
    if (w >> 24 >= 0x40)
        spu_decode_move(w & 0x7fff, out->m);
    if (w >> 24 >= 0x40 && w >> 24 < 0x80)
        spu_decode_move((w >> 15) & 0x7fff, out->opm);
}
/* Public core lifecycle, program upload and architectural state access. */

Core *spu_new(void)
{
    Core *d = calloc(1, sizeof(Core));
    if (d) {
        d->squash = d->slot = d->last_cycle = d->last_due = -100;
        d->latency = 2;
    }
    return d;
}
void spu_free(Core *d)
{
    free(d);
}
void spu_start_pc(Core *d, unsigned pc)
{
    d->pc = pc;
}
int spu_bus_latency(Core *d, unsigned cycles)
{
    if (!cycles || cycles > 65536)
        return -1;
    d->latency = cycles;
    return 0;
}
static CompactMove compact(Move m)
{
    if (m.op < 0 || m.op > UPDATE || m.reg < 0 || m.reg > 63 || m.src < 0 || m.src > 63 ||
        m.sp < -1 || m.sp > 63 || m.ptr < -1 || m.ptr > 63 || m.upd < -128 || m.upd > 127 ||
        m.imm < -128 || m.imm > 127 || m.acc < 0 || m.acc > 1)
        return (CompactMove){127, 0, 0, -1, -1, 99, 0, 0};
    return (CompactMove){m.op, m.reg, m.src, m.sp, m.ptr, m.upd, m.imm, m.acc};
}
void spu_insn(Core *d, unsigned a, const Insn *i)
{
    if (a < NP) {
        CompactInsn *q = &d->prog[a];
        q->word = i->word;
        for (unsigned j = 0; j < 2; j++) {
            q->m[j] = compact(i->m[j]);
            q->opm[j] = compact(i->opm[j]);
        }
    }
    d->idle = 0;
}
void spu_word(Core *d, unsigned a, uint32_t w)
{
    if (a < NP) {
        Insn i;
        spu_decode(w, &i);
        spu_insn(d, a, &i);
    }
    d->idle = 0;
}
int spu_program(Core *d, const uint32_t *p, unsigned n)
{
    if (n > NP)
        return -1;
    for (unsigned i = 0; i < n; i++)
        spu_word(d, i, p[i]);
    return 0;
}
void spu_set(Core *d, unsigned sp, unsigned a, unsigned v)
{
    if (sp == X && a < NX)
        d->x[a] = v & M24;
    else if (sp == Y && a < NY)
        d->y[a] = v & M24;
    else if (sp == IO && a < 65536) {
        if (d->irq_routing && a == 0xff4b) {
            for (unsigned bit = 0; bit < 24; bit++)
                if ((v & (1u << bit)) && d->irq_vectors[bit])
                    raise_irq(d, bit, d->irq_vectors[bit]);
        } else if (d->irq_routing && a == 0xff4c) {
            d->pending_irq &= v;
            d->io[0xff4b] = d->io[0xff4c] = d->pending_irq;
        } else if (fsi_register_irq_mode(d) && a >= d->fsi_base + 0x80 && a <= d->fsi_base + 0x82) {
            io_write(d, a, v);
        } else
            d->io[a] = v & M24;
    }
    d->idle = 0;
}
void spu_load(Core *d, unsigned sp, const uint32_t *p, unsigned n)
{
    unsigned lim = sp == X ? NX : sp == Y ? NY : 65536;
    if (n > lim)
        n = lim;
    uint32_t *q = sp == X ? d->x : sp == Y ? d->y : d->io;
    memcpy(q, p, n * 4);
}
uint32_t spu_get(Core *d, unsigned sp, unsigned a)
{
    return sp == X && a < NX       ? d->x[a]
           : sp == Y && a < NY     ? d->y[a]
           : sp == IO && a < 65536 ? io_read(d, a)
                                   : 0;
}
uint32_t spu_cell(Core *d, unsigned c)
{
    return c < 64 ? read_cell(d, c) : 0;
}
void spu_setcell(Core *d, unsigned c, unsigned v)
{
    if (c < 64) {
        Writes w, z;
        w.mask = z.mask = 0;
        queue_cell_write(&w, c, v);
        commit_parallel_writes(d, &w, &z);
    }
}
void spu_read_done(Core *d, unsigned val, unsigned ctrl)
{
    d->io[0xff5a] = val >> 16;
    d->io[0xff5b] = val & 65535;
    d->io[0xff5c] = ctrl & ~1;
    d->pending = 0;
    d->bus_due = 0;
    d->transfers++;
    d->idle = 0;
}
/* Budget is DSP cycles. Effects are returned in program order. BT writes
 * use a provisional two-cycle delay; reads are a callback boundary. */
unsigned spu_run(Core *d, unsigned budget)
{
    d->ne = 0;
    d->granted += budget;
    d->unserved = 0;
    if (d->stopped && !(d->stopped == 2 && d->irq_routing) && !d->fsi[0].enabled &&
        !d->fsi[1].enabled)
        return 0;
    unsigned available = budget + d->credit;
    d->credit = 0;
    if (d->idle && !d->fsi[0].enabled && !d->fsi[1].enabled && !d->irq_routing) {
        d->cycles += available;
        d->cursor += available;
        return 0;
    }
    unsigned used = 0;
    while (used < available && d->ne < MAXE - 32) {
        for (unsigned j = 0; j < 2; j++)
            if (d->fsi[j].clocked)
                fsi_advance(d, j, d->cursor);
        if (d->stopped == 2 && d->irq_routing) {
            uint32_t ready = d->pending_irq & ~d->io[0xff49] & ~d->io[0xff4a];
            if (ready) {
                unsigned bit = __builtin_ctz(ready);
                if (spu_irq_wake(d, d->irq_vectors[bit]) == 1)
                    d->irq_entries++;
            } else {
                unsigned vector = fsi_pending_vector(d);
                if (vector && spu_irq_wake(d, vector) == 1)
                    d->irq_entries++;
            }
        }
        if (d->stopped || d->idle) {
            if (d->stopped == 3)
                break;
            if (!d->fsi[0].enabled && !d->fsi[1].enabled)
                break;
            uint64_t until = (uint64_t)d->cursor + available - used;
            for (unsigned j = 0; j < 2; j++)
                if (d->fsi[j].enabled && d->fsi[j].next < until)
                    until = d->fsi[j].next;
            unsigned delta = until - d->cursor;
            d->cursor += delta;
            used += delta;
            d->cycles += delta;
            if (!delta) {
                fault_core(d, 1);
                break;
            }
            continue;
        }
        if (d->pending && d->bus_due <= d->cursor) {
            if (d->pending == 1) {
                emit_effect(d, BT_READ, d->addr, d->ctrl, d->width);
                break;
            }
            unsigned mask = d->width == 4 ? UINT32_MAX : (1u << (8 * d->width)) - 1;
            emit_effect(d, BT_WRITE, d->addr, d->val & mask, d->width);
            d->pending = 0;
            d->io[0xff5c] = d->ctrl & ~16;
            emit_effect(d, IO, 0xff5c, d->io[0xff5c], 0);
            d->transfers++;
        }
        if (d->pc < NP && (unsigned)instruction_cycles(d->prog[d->pc].word) > available - used) {
            d->credit = available - used;
            break;
        }
        int n = execute_instruction(d);
        if (!n) {
            if (d->stopped && (d->fsi[0].enabled || d->fsi[1].enabled || d->irq_routing))
                continue;
            break;
        }
        used += n;
        d->executed += n;
        d->cycles += n;
        /* Exact quiescent unconditional self-loop. Host stores wake it. */
        if (d->pc < NP && d->prog[d->pc].word == (0x3b200000u | d->pc) && !d->prod.n && !d->nl &&
            !d->ni && !d->pending && !d->nb && d->cursor > d->squash) {
            d->idle = 1;
            d->uf_valid = 0;
            if (!d->fsi[0].enabled && !d->fsi[1].enabled)
                break;
        }
    }
    if (d->idle && !d->fsi[0].enabled && !d->fsi[1].enabled) {
        d->cycles += available - used;
        d->cursor += available - used;
    } else if (d->stopped != 3 && (!d->stopped || d->fsi[0].enabled || d->fsi[1].enabled) &&
               !d->credit)
        d->unserved = available - used;
    for (unsigned j = 0; j < 2; j++)
        if (d->fsi[j].clocked)
            fsi_advance(d, j, d->cursor);
    return d->ne;
}
/* External configuration of experimental FSI clocks and interrupt routes. */

int spu_fsi_map(Core *d, unsigned base)
{
    if (base > 0xfec0 || (base & 15))
        return -1;
    d->fsi_base = base;
    return 0;
}
int spu_fsi_config(Core *d, unsigned port, unsigned capacity, unsigned period)
{
    if (port > 1 || capacity > 511)
        return -1;
    d->fsi[port] = (FsiTx){.capacity = capacity,
                           .period = period,
                           .frame_words = 1,
                           .next = (uint64_t)d->cursor + period};
    return 0;
}
int spu_fsi_frame_words(Core *d, unsigned port, unsigned words)
{
    if (port > 1 || !words || words > 8 || d->fsi[port].level || d->fsi[port].capacity % words)
        return -1;
    d->fsi[port].frame_words = words;
    return 0;
}
unsigned spu_fsi_drain(Core *d, unsigned port, unsigned words)
{
    if (port > 1)
        return 0;
    FsiTx *f = &d->fsi[port];
    unsigned n = words > f->level ? f->level : words;
    for (unsigned i = 0; i < n; i++)
        pop_fifo_word(f);
    return n;
}
uint64_t spu_fsi_stat(Core *d, unsigned port, unsigned stat)
{
    if (port > 1)
        return 0;
    if (!d->fsi[port].clocked)
        fsi_advance(d, port, (uint64_t)d->cursor);
    FsiTx *f = &d->fsi[port];
    switch (stat) {
    case 0:
        return f->level;
    case 1:
        return f->accepted;
    case 2:
        return f->drained;
    case 3:
        return f->overflow;
    case 4:
        return f->underrun;
    case 5:
        return f->frames;
    case 6:
        return f->silent;
    case 7:
        return f->irq_count;
    default:
        return 0;
    }
}
int spu_fsi_clock(Core *d, unsigned port, unsigned hz, unsigned rate)
{
    if (port > 1 || !rate || hz < rate || !d->fsi[port].capacity)
        return -1;
    FsiTx *f = &d->fsi[port];
    f->clocked = 1;
    f->hz = hz;
    f->rate = rate;
    f->enabled = 0;
    return 0;
}
int spu_fsi_enable(Core *d, unsigned port, int enable)
{
    if (port > 1 || !d->fsi[port].clocked)
        return -1;
    FsiTx *f = &d->fsi[port];
    if (enable && !f->enabled) {
        f->next = d->cursor;
        f->phase = 0;
        schedule_next_frame(f);
    }
    f->enabled = !!enable;
    return 0;
}
int spu_irq_route(Core *d, unsigned bit, unsigned vector)
{
    if (bit >= 24 || !vector || vector > 7)
        return -1;
    d->irq_routing = 1;
    d->irq_vectors[bit] = vector;
    return 0;
}
int spu_fsi_irq(Core *d, unsigned port, unsigned threshold, unsigned bit, unsigned vector)
{
    if (port > 1 || !d->fsi[port].clocked ||
        threshold >= d->fsi[port].capacity / d->fsi[port].frame_words ||
        spu_irq_route(d, bit, vector))
        return -1;
    FsiTx *f = &d->fsi[port];
    f->threshold = threshold;
    f->irq_bit = bit;
    f->irq_vector = vector;
    return 0;
}
int spu_fsi_register_irq(Core *d, unsigned port, unsigned threshold, unsigned vector)
{
    if (port > 1 || !d->fsi[port].clocked ||
        threshold >= d->fsi[port].capacity / d->fsi[port].frame_words || !vector || vector > 7)
        return -1;
    FsiTx *f = &d->fsi[port];
    f->threshold = threshold;
    f->irq_vector = vector;
    f->register_irq = true;
    d->irq_routing = 1;
    return 0;
}
uint64_t spu_irq_entries(Core *d)
{
    return d->irq_entries;
}
uint64_t spu_opcode_count(Core *d, unsigned major)
{
    return major < 256 ? d->opcode_counts[major] : 0;
}
void spu_trace_opcodes(Core *d, int enabled)
{
    d->trace_opcodes = !!enabled;
}
int spu_irq_wake(Core *d, unsigned vector)
{
    if (!vector || vector > 7)
        return -1;
    if (d->stopped != 2 || !(read_cell(d, 50) & 4))
        return 0;
    if (d->pc >= NP || d->prod.n || d->nb || d->ni || d->nl || d->pending || d->credit)
        return -1;
    uint32_t word = d->prog[d->pc].word;
    unsigned op = word >> 24, sub = (word >> 16) & 255;
    if (op < 0x3c || op > 0x3f || sub < 0x40 || sub >= 0xc0)
        return -1;
    unsigned resume = sub < 0x80 ? (word & 65535) : d->pc + 1;
    d->c[49] = resume & 65535;
    d->c[51] = read_cell(d, 50);
    d->c[50] &= ~4u;
    d->pc = vector;
    d->stopped = 0;
    d->idle = 0;
    d->uf_valid = 0;
    return 1;
}
const Effect *spu_effects(Core *d)
{
    return d->e;
}
/* Stable scalar stats API; struct layout remains private. */
uint64_t spu_stat(Core *d, unsigned k)
{
    switch (k) {
    case 0:
        return d->cycles;
    case 1:
        return d->executed;
    case 2:
        return d->granted;
    case 3:
        return d->transfers;
    case 4:
        return d->pc;
    case 5:
        return d->stopped;
    case 6:
        return d->error;
    case 7:
        return d->fault_word;
    case 8:
        return d->steps;
    case 9:
        return d->reads[X];
    case 10:
        return d->reads[Y];
    case 11:
        return d->reads[IO];
    case 12:
        return d->writes[X];
    case 13:
        return d->writes[Y];
    case 14:
        return d->writes[IO];
    case 15:
        return d->idle;
    case 16:
        return d->unserved;
    case 17:
        return d->credit;
    case 18:
        return d->latency;
    default:
        return 0;
    }
}
