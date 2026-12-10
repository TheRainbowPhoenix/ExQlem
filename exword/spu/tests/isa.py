#!/usr/bin/env python3
"""SPU2 24-bit DSP instruction encoding — THE single source of truth.

SYNC RULE (PLAN.md): update everything you touch wherever it
lives.  ISA knowledge lives HERE and in docs/spu/isa.md — silicon-probed or
corrected encodings must update both in the same session (then rerun
coverage + regenerate listings).  Everything
below is silicon-verified on the CP-400 unless marked '?' (open) or
'[fit]' (static-analysis only).  History and probe evidence live in
docs/spu/isa.md and probes/*/LOG.md; do not restate retractions
here — this module only carries the current state.

Word = 32 bits, big-endian.  The layout is ROW-based: the opcode selects
an incompatible field layout.  Machine-readable mirror of docs/spu/isa.md:

  GRP      bits[31:30]  00 control/immediate (20-3F); 00-1F = UNMAPPED:
                        a 1-cycle no-op for every bit 23:0 sampled (S28
                        probes/spu/s28_lowmaj-sweep, silicon; no firmware words)
                        01 40-7F block (OPMOVE: op-slot move field)
                        10 80-BF block (ACCI 8x / IMM 9x / ALU3 Ax / Bx)
                        11 MAC super-class C0-FF (F class = E alias)
  ALU3     A0-BF (not B5)  dst[23:21] src[20:18] op2[17:15] move[14:0]
  ACCI     80-8F        same fields, op2 = i3 immediate at the acc LO end
  IMM      90-9F        same fields, op2 = i3 immediate at the acc HI end
                        (S16 probes/spu/s16_alu-sweep: all 63 majors x all 512 field
                        combos + planted-acc + blind runs, 58 064 cases
                        reproduced by execute_alu; R0-3 operands = full
                        56-bit accumulators; b6r2 = flag/mode register)
  OPMOVE   40-7F        op-slot move: word[29:15] IS a second 15-bit move
                        field, op = execute_move(word[29:15]), run AFTER
                        the word's own move[14:0] commits — 40-5F dual,
                        60-67 xp, 68-6F stack, 70-77 register move, 78-7F
                        the 0x7000 block (7F4E = 7E9C = nop.m).  S19
                        probes/spu/s19_store-sweep (60-6F) + S20 probes/spu/s20_op-sweep
                        (all 32 768 values of bits 29:15)
  MAC      C0-FF        NO 8-bit major; class[29:28], per-row sub-map
                        [27:15] (mac_fields; docs/spu/isa.md §4.1), move[14:0]
  MOVE     B5           pure move carrier, bits 23:15 inert (S15
                        + S16 all 512 values)
  CTRL     20-3F        control/immediate/absolute/SP-relative/IO
                        (S17 branch-sweep: Jcc cc = b1[2:0] on b6r2, CC_NAMES;
                        CALL -> b6r0 = link; RTS/RTI via b6r0/b6r1; delay
                        slots counted in cycles: word_cycles, control_info);
                        3D-3F = 3C aliases, bits 25:24 inert (S37
                        probes/spu/s37_himaj-sweep, ctl_word)

Register file (silicon S5 + S11): 64 cells = 8 banks x 8 regs, all banks
proven distinct; accumulators overlay:
    A0..A3 = [ext: b7r4-7][hi: R0-3 (b0r0-3 dual-mapped)][lo: b6r4-7]
  56-bit (ext8:hi:lo).  Address registers: b1 = P0-7 (X pointers),
  b2 = N0-7 (their offsets), b3r0-3 = B0-3 (Y/IO pointers), b3r4-7 =
  M0-3 (their offsets), b4r0-7 / b5r0-3 = the '+rN' mode registers of
  P0-7 / B0-3 (bit14 0 = reverse-carry, 1 = modulo bits 13:0; S19),
  b5r4-7 = S (stack pointer).  No Y register file: b1 bit7
  of op38/op3A is the X/Y SPACE select; op39 = P=1 I/O space / P=0 LONG
  L:addr (A0-A3), with its own 2-bit register field (op39_reg, S34).  The whole file + accs
  zero-ify at core start.

Data spaces (silicon memmodel 2026-10-15, boot bank config): X = RAM
0x0000-0xDFFF (above: stores dropped, loads return the X-bus latch = last
X load); Y = RAM 0x0000-0x3FFF (above: stores dropped, loads return
Y[0x3FFF]); I/O = separate 64k space reached only by op39 P=1 / OUTI —
the SPU register page at 0xFF00-0xFFA5 (IOREG).

Stack: ONE stack pointer S = b5r4-7 (shared 16-bit cell) = the SP of
3CD0 / op3A and the move field's stack slots X[S-64+k] (S15 p_sp).  The
old "SP2 = 0xFFDC" + "C5 store buffer" were S ~ 0 putting the slots in
unmapped X (generic unmapped-X write forwarding, spu/memory-io.md §3).

Move field = word[14:0] in every row (bit 15 never belongs to it):
decode_move / execute_move / move_text below reproduce all 32768 values
bit-exactly on silicon (S15 probes/spu/s15_mv-sweep).
"""
import struct

# ============================================================================
# constants + register model
# ============================================================================

NO_MOVE = 0x7E9C          # canonical inert move field (byte0 0x7E, byte1 0x9C)
FILLER = 0x95B47E9C       # 95 SHL3 with imm=0 (= mov r2, r2) = inert filler word

# DSP0 I/O space (op39 P=1 / OUTI): a SEPARATE 64k-cell space, not on the
# X or Y bus.  Linear match to the host SPU register page (silicon
# memmodel p2-p8, 2026-10-15): IO cell 0xFFnn <-> host FE2FFC00 + 4*nn
# (host FE2C0000 + 4*cell = the fourth 64k-word window after P/X/Y).
# Names = ghidra/registers.txt.  The DSP sees the low 24 bits of each
# register (SPUADR: bits 31:8).  Full 16-bit decode, undecoded cells read 0.
# S25 (probes/spu/s25_hostio): FF02/FF06 = PBANKC2/XBANKC2 (not in registers.txt);
# FF00-FF3F is the global page (host-mirrored at FE3FFC00), FF40+ the
# per-DSP block — DSP1's own I/O page is host FE3FFC00 (spu/memory-io.md §4).
IOREG = {
    0xFF00: 'PBANKC0', 0xFF01: 'PBANKC1', 0xFF02: 'PBANKC2',
    0xFF04: 'XBANKC0', 0xFF05: 'XBANKC1', 0xFF06: 'XBANKC2',
    0xFF09: 'SPUSRST', 0xFF0A: 'SPUADR', 0xFF0B: 'ENDIAN',
    **{0xFF10 + k: 'GCOM%d' % k for k in range(8)},
    **{0xFF20 + k: 'DMABUF%d' % k for k in range(4)},
    0xFF40: 'DSPRST', 0xFF41: 'DSPCORERST', 0xFF42: 'DSPHOLD',
    0xFF43: 'DSPRESTART', 0xFF46: 'IEMASKC', 0xFF47: 'IMASKC',
    0xFF48: 'IEVENTC', 0xFF49: 'IEMASKD', 0xFF4A: 'IMASKD', 0xFF4B: 'IESETD',
    0xFF4C: 'IECLRD', 0xFF4D: 'DMAOR',
    **{0xFF4E + k: 'COM%d' % k for k in range(8)},
    0xFF56: 'BTADRU', 0xFF57: 'BTADRL', 0xFF58: 'WDATU', 0xFF59: 'WDATL',
    0xFF5A: 'RDATU', 0xFF5B: 'RDATL', 0xFF5C: 'BTCTRL', 0xFF5D: 'SPUSTS',
    **{0xFF80 + 8 * c + i: n + str(c) for c in range(3) for i, n in
       enumerate(('SBAR', 'SAR', 'DBAR', 'DAR', 'TCR', 'SHPRI', 'CHCR'))},
    **{0xFFA0 + 4 * c + i: n + str(c) for c in range(3) for i, n in
       enumerate(('LSA', 'LEA'))},
}

# register-file dump conventions (op38 ST -> X cells 0x400+b*8+n):
# keep LD-vector blocks below 0x400 or they overwrite the file cells.
DUMP_BASE = 0x400
SEED_BASE = 0x300         # host-preloaded seeds: X:0x300+k for R0-R7
PRIME_BASE = 0x308        # bank2 primes
ACC_LO_BASE = 0x310       # acc.lo seeds (4 cells)
ACC_HI_BASE = 0x314       # acc.hi seeds (4 cells)

# ALU-shaped rows 80-BF (minus B5) — silicon-final S16 (probes/spu/s16_alu-sweep:
# every dst/src/op2 combination of every major, 58 064 isolated cases with
# random operands, random b6r2 and planted A.lo/A.ext, reproduced exactly
# by execute_alu below).  Fields dst[23:21] src[20:18] op2[17:15]; in the
# 8x/9x rows op2 is the signed 3-bit immediate i3 = sext(word[17:15]).
#
# Operands: R0-R3 ARE the accumulators — an ALU read of R0-3 is the full
# 56-bit A0-3 (ext8:hi:lo, ext = 8 bits), R4-7 read as sext(R)<<24.
# Results land in A[dst] (dst < 4: ext:hi:lo) or R[dst] := hi (dst >= 4).
# ".48" = result wrapped to 48 bits (ext := sign of bit 47) — the odd twin
# of 80/81, 90/91, A0/A1, A4/A5, B0/B1 and the 95/97/A7/BB forms.
# Shift counts (A4-A7) = raw R[op2].hi & 63.  Flag writers (b6r2[10:3]):
# compares, B4; nothing else touches b6r2.
#
# major -> (mnemonic, form).  forms: rrr dst,src,op2 · cmp src,op2 ·
# rr dst,op2 · ri dst,src,#i3 · ru dst,src,#u3 (shift count 0-7) ·
# ci src,#i3 · li dst,#i3 · l6 dst,#sext(word[20:15]) · cc dst,op2 (cc = src)
ALU_OPS = {
    # 8x: accumulator-width ops, immediate at the LO end (A := X op i3)
    0x80: ('addl', 'ri'), 0x81: ('addl.48', 'ri'),
    0x82: ('cmpl', 'ci'), 0x83: ('cmplu', 'ci'),
    0x84: ('movl', 'li'), 0x85: ('movl', 'li'), 0x86: ('movl', 'li'),
    0x87: ('movl', 'li'), 0x8C: ('movl', 'li'), 0x8D: ('movl', 'li'),
    0x8E: ('movl', 'li'), 0x8F: ('movl', 'li'),
    0x88: ('andl', 'ri'), 0x89: ('orl', 'ri'), 0x8A: ('xorl', 'ri'),
    0x8B: ('movl', 'l6'),
    # 9x: immediate at the HI end (A := X op i3<<24)
    0x90: ('addi', 'ri'), 0x91: ('addi.48', 'ri'),
    0x92: ('cmpi', 'ci'), 0x93: ('cmpiu', 'ci'),
    0x94: ('asli', 'ru'), 0x95: ('asli.48', 'ru'),
    0x96: ('asri', 'ru'), 0x97: ('lsri.48', 'ru'),
    0x98: ('andi', 'ri'), 0x99: ('ori', 'ri'), 0x9A: ('xori', 'ri'),
    0x9B: ('movi', 'l6'),
    0x9C: ('movi', 'li'), 0x9D: ('movi', 'li'), 0x9E: ('movi', 'li'),
    0x9F: ('movi', 'li'),
    # A/B: register-register
    0xA0: ('add', 'rrr'), 0xA1: ('add.48', 'rrr'),
    0xA2: ('cmp', 'cmp'), 0xA3: ('cmpu', 'cmp'),
    0xA4: ('asl', 'rrr'), 0xA5: ('asl.48', 'rrr'),
    0xA6: ('asr', 'rrr'), 0xA7: ('lsr.48', 'rrr'),
    0xA8: ('and', 'rrr'), 0xAC: ('and', 'rrr'),
    0xA9: ('or', 'rrr'), 0xAD: ('or', 'rrr'), 0xAA: ('xor', 'rrr'),
    0xAB: ('mov', 'rr'), 0xB6: ('mov', 'rr'), 0xB7: ('mov', 'rr'),
    0xBB: ('mov.48', 'rr'),
    0xAE: ('avg', 'rrr'), 0xAF: ('hsub', 'rrr'),
    0xB0: ('sub', 'rrr'), 0xB1: ('sub.48', 'rrr'),
    0xB2: ('max', 'rrr'), 0xB3: ('min', 'rrr'),
    0xB4: ('divs', 'rrr'),
    0xB8: ('neg', 'rr'), 0xB9: ('norm', 'rr'), 0xBA: ('abs', 'rr'),
    0xBC: ('sub', 'cc'), 0xBD: ('mov', 'cc'), 0xBE: ('add', 'cc'),
    0xBF: ('neg', 'cc'),
}
ALU_MAJORS = frozenset(ALU_OPS)
CC_NAMES = ('never', 'always', 'eq', 'ne', 'lt', 'ge', 'le', 'gt')
# b6r2 (cell 50) = flag + mode register: bits 1:0 = bank0 readout rounding
# (bank0_view), 3 C (carry / no-borrow), 4 N, 5 Z, 6 V, 11 = readout
# saturation; compares write bits 10:3 (7-10 := 0; V only by the signed
# compares and B4).
B6R2 = 50


# ============================================================================
# helpers
# ============================================================================

def bits(w, hi, lo):
    """field [hi:lo] inclusive of both ends."""
    return (w >> lo) & ((1 << (hi - lo + 1)) - 1)


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def s6(v):
    v &= 0x3F
    return v - 64 if v >= 32 else v


def sext2(v):
    return (-2 if v & 2 else 0) + (v & 1)


def u32(x):
    return x & 0xFFFFFFFF


def row_of(maj):
    """opcode -> row name (the row owns every bit below the opcode)."""
    if 0xA0 <= maj <= 0xBF and maj != 0xB5:
        return 'ALU3'
    if 0x40 <= maj <= 0x7F:
        return 'OPMOVE'         # op-slot move field word[29:15] (execute_opmove)
    if 0x80 <= maj <= 0x8F:
        return 'ACCI'           # acc-width immediate row (i3 at the lo end)
    if 0x90 <= maj <= 0x9F:
        return 'IMM'            # immediate row (i3 at the hi end)
    if 0xC0 <= maj <= 0xFF:
        return 'MAC'
    if maj == 0xB5:
        return 'MOVE'
    if 0x38 <= maj <= 0x3A:
        return 'MEM'            # memory access: ABS (38), IO (39), SREL (3A)
    if maj < 0x20:
        return 'UNMAPPED'       # 00-1F: 1-cycle no-op (S28 lowmaj-sweep)
    return 'CTRL'               # 20-3F


def unpack24(slot):
    """24-bit cell value from a 32-bit host-window slot (byte3 = 0)."""
    return (slot >> 8) & 0xFFFFFF


def bit15_is_operand(op):
    """True where word bit 15 belongs to the op (ALU rows 80-BF: op2/i3's
    LSB; MAC: acc index / acc-op u) rather than the move field.
    OPMOVE (40-7F) owns bits 29:15 and the B5 carrier is move-only."""
    return op in ALU_MAJORS or op >= 0xC0 or 0x40 <= op <= 0x7F


def load_words(path):
    """32-bit big-endian word file (program.bin) -> list of ints."""
    with open(path, 'rb') as f:
        d = f.read()
    return list(struct.unpack('>%dI' % (len(d) // 4), d))


# ============================================================================
# register-file model
# ============================================================================

REGS = 8                    # registers per bank (8 banks x 8 = 64 cells)


def cell_name(c):
    """64-cell register-file index (bank*8 + reg) -> canonical name."""
    b, r = c >> 3, c & 7
    if b == 0:
        return 'r%d' % r
    if b == 1:
        return 'P%d' % r
    if b == 2:
        return 'N%d' % r
    if b == 3:
        return ('B%d' % r) if r < 4 else ('M%d' % (r - 4))
    if b == 5 and r >= 4:
        return 'S'
    if b == 6 and r >= 4:
        return 'a%dlo' % (r - 4)
    if b == 7:
        return ('a%dhi' % r) if r < 4 else ('a%dext' % (r - 4))
    return 'b%dr%d' % (b, r)


# ============================================================================
# MOVE FIELD (word bits 14:0) — silicon-final, S15 (probes/spu/s15_mv-sweep)
# ============================================================================
#
# Exhaustive: all 32768 values swept on the CP-400 (B5 carrier, isolated
# cases, address-tagged memory, cell-tagged registers) and reproduced
# bit-exactly by execute_move() below; re-validated on 3973 values under a
# second anti-coincidence state, and the field decodes identically under
# the ALU / MOV8 / FETCH / MAC / SETCB / 7x / 6x carriers (docs/spu/isa.md §6).
# Word bit 15 is NOT part of the field (B5 with bit15 = 1 identical).
#
# Address registers (all 16-bit):
#   P0-P7 = b1r0-7  X pointers,   N0-N7 = b2r0-7  their offset registers
#   B0-B3 = b3r0-3  Y/IO pointers, M0-M3 = b3r4-7  their offset registers
#   S     = b5r4-7  (one shared cell) the stack pointer: stack accesses
#           address X[S - 64 + k]
# Post-update modes (applied after the access; the access uses the old
# pointer):  3-bit: 0 none, 1 +1, 2 -1, 3 +2, 4 -2, 5 +off, 6 -off,
#   7 +off reverse-carry (bit-reversed add, FFT addressing)
#   2-bit (dual class): 0 none, 1 +1, 2 +off, 3 +off reverse-carry
#   off = N[k] for P[k], M[k] for B[k].

MV_UPD3 = (0, 1, -1, 2, -2, '+', '-', 'r')
MV_UPD2 = (0, 1, '+', 'r')

# 5-bit register index of the X[P] class (0x4000-0x4FFF) and the L/acc forms
MV_REG_P = (list(range(0, 16))                      # r0-r7, P0-P7
            + [56, 57, 58, 59]                       # a0hi-a3hi (hi only)
            + [52, 53, 54, 55]                       # a0lo-a3lo
            + [24, 25, 26, 27]                       # B0-B3
            + [60, 61, 62, 63])                      # a0ext-a3ext
# 5-bit register index of the stack class (0x5000-0x5FFF)
MV_REG_S = list(range(0, 16)) + list(range(48, 64))  # ..., b6r0-7, b7r0-7
# immediate-load index (0x7A00-0x7CFF, m[10:5] - 16)
MV_REG_I = (list(range(0, 8)) + list(range(16, 24))  # r0-r7, N0-N7
            + [28, 29, 30, 31]                       # M0-M3
            + ['A0', 'A1', 'A2', 'A3'])              # whole acc := sext imm
MV_XREG = (0, 1, 4, 5)       # dual X-half data registers
MV_YREG = (2, 3, 6, 7)       # dual Y-half data registers (also the Y/IO[B])
# dual-class register-move ops: (dst pair, src pair) per 2-bit op code
MV_XOPS = (((4, 5), (0, 1)), ((0, 1), (4, 5)), ((6, 7), (0, 1)),
           ((2, 3), (4, 5)))
MV_YOPS = (((6, 7), (2, 3)), ((2, 3), (6, 7)), ((4, 5), (2, 3)),
           ((0, 1), (6, 7)))

S_CELL = 47                  # b5r7 (b5r4-7 are one cell)


def _sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def _ptr_cell(kind, k):
    return (8 + k) if kind == 'P' else (24 + k)


def _off_cell(kind, k):
    return (16 + k) if kind == 'P' else (28 + k)


def _dual_half(h, xside):
    """one 7-bit half of the dual class -> dict."""
    regs = MV_XREG if xside else MV_YREG
    ops = MV_XOPS if xside else MV_YOPS
    if h >> 5 == 3:                                  # 11xxxxx = register op
        if h & 1:
            dp, sp = ops[(h >> 1) & 3]
            return {'k': 'mov', 'dst': dp[(h >> 4) & 1],
                    'src': sp[(h >> 3) & 1]}
        return {'k': 'imm', 'dst': regs[(h >> 3) & 3],
                'imm': _sx((h >> 1) & 3, 2)}
    return {'k': 'st' if h >> 6 else 'ld', 'reg': regs[(h >> 4) & 3],
            'ptr': ('P' if xside else 'B', (h >> 2) & 3),
            'upd': MV_UPD2[h & 3],
            'space': 'X' if xside else 'Y'}


def decode_move(m, alu=False):
    """15-bit move field -> dict {'cls': ..., ...} (no '?' left: every
    value is silicon-decoded).  alu is accepted for compatibility and
    ignored: the field is word[14:0] in every row."""
    m &= 0x7FFF
    if not m >> 14:                                  # 0x0000-0x3FFF
        return {'cls': 'dual', 'x': _dual_half(m >> 7, True),
                'y': _dual_half(m & 0x7F, False)}
    top = (m >> 12) & 3
    if top == 0:                                     # 0x4000-0x4FFF
        return {'cls': 'xp', 'dir': 'st' if m & 0x40 else 'ld',
                'reg': MV_REG_P[(m >> 7) & 0x1F], 'hi_only': bool(m & 0x800),
                'ptr': ('P', (m >> 3) & 7), 'upd': MV_UPD3[m & 7]}
    if top == 1:                                     # 0x5000-0x5FFF
        return {'cls': 'stack', 'dir': 'st' if m & 0x40 else 'ld',
                'reg': MV_REG_S[(m >> 7) & 0x1F], 'off': (m & 0x3F) - 64}
    if top == 2:                                     # 0x6000-0x6FFF
        return {'cls': 'mov', 'dst': (m >> 6) & 0x3F, 'src': m & 0x3F}
    sub = (m >> 9) & 7                               # 0x7000-0x7FFF
    if sub == 0:
        return {'cls': 'long', 'dir': 'st' if m & 0x40 else 'ld',
                'acc': (m >> 7) & 3, 'ptr': ('P', (m >> 3) & 7),
                'upd': MV_UPD3[m & 7]}
    if sub == 1:
        return {'cls': 'yb', 'space': 'IO' if m & 0x100 else 'Y',
                'dir': 'st' if m & 0x20 else 'ld',
                'reg': MV_YREG[(m >> 6) & 3], 'ptr': ('B', (m >> 3) & 3),
                'upd': MV_UPD3[m & 7]}
    if sub == 2:
        return {'cls': 'lea_s', 'dst': ('P', (m >> 6) & 7),
                'off': (m & 0x3F) - 64}
    if sub == 3:
        return {'cls': 'lea_n', 'dst': ('P', (m >> 6) & 7),
                'base': ('P', (m >> 3) & 7), 'n': m & 7}
    if sub == 4:
        return {'cls': 'lea_i', 'dst': ('P', (m >> 6) & 7),
                'base': ('P', (m >> 3) & 7), 'imm': _sx(m, 3)}
    if m < 0x7D00:                                   # 0x7A00-0x7CFF
        return {'cls': 'imm', 'dst': MV_REG_I[((m >> 5) & 0x3F) - 16],
                'imm': _sx(m, 5)}
    if m < 0x7D80:
        return {'cls': 's_add', 'imm': _sx(m, 7)}
    if m < 0x7E00:
        return {'cls': 'lea_i', 'dst': ('B', (m >> 5) & 3),
                'base': ('B', (m >> 3) & 3), 'imm': _sx(m, 3)}
    mm = m & 0xFF                                    # m8 = don't care
    if mm < 0x40:
        return {'cls': 'lea_n', 'dst': ('B', (mm >> 4) & 3),
                'base': ('B', (mm >> 2) & 3), 'n': mm & 3}
    if mm < 0x80:
        return {'cls': 'clr', 'ptr': ('P', (mm >> 3) & 7),
                'upd': MV_UPD3[mm & 7]}
    mm &= 0x9F                                       # m6:5 = don't care
    if mm < 0x90:
        return {'cls': 'accmov', 'dst': (mm >> 2) & 3, 'src': mm & 3}
    if mm < 0x98:
        return {'cls': 'sub_off', 'ptr': ('P', mm & 7)}
    if mm < 0x9C:
        return {'cls': 'sub_off', 'ptr': ('B', mm & 3)}
    return {'cls': 'nop'}


# ---- reference semantics ---------------------------------------------------
#
# execute_move(m, st) runs one move field against a state object st with:
#   st.r(c)            raw 24-bit value of cell c (b7r0-3 = A.hi raw)
#   st.w(c, v, acc)    write cell c with its width; acc=True on r0-r3 =
#                      accumulator load (hi := v, lo := 0, ext := sign)
#   st.acc(k, hi, lo)  48-bit acc write (ext := sign(hi))
#   st.mem(space, a) / st.wmem(space, a, v)   space in 'X', 'Y', 'IO'
# All reads use the pre-word state; register writes, stores and pointer
# updates commit together (results are visible to the next word).  The
# OPMOVE op (40-7F) is the exception: it runs after the move commits
# (execute_opmove).  Register VALUE reads of R0-3 go through the bank0
# port (read_reg), long stores through read_long; '+rN' updates use the
# pointer's mode register (modified_add).


def read_reg(st, c):
    """a register VALUE read by the move field / OPMOVE (store source,
    register-move source): cells 0-3 (R0-R3) read through the bank0 port =
    the rounded, optionally saturated accumulator (bank0_view, the same
    view op38 ST sees); every other cell (b7r0-3 = raw A.hi included) reads
    raw.  Silicon S19 store-sweep p_view (xp / stack / dual X+Y / yb stores,
    6x stores, mv r4,r0-3: 20 random states each)."""
    if c < 4:
        return bank0_view(st.r(56 + c), st.r(52 + c), st.r(60 + c),
                          st.r(50))
    return st.r(c)


def read_long(st, k):
    """(hi, lo) a long store (st L:) writes for accumulator k: the raw
    48-bit hi:lo, clamped to 7FFFFF:FFFFFF / 800000:000000 when b6r2 bit 11
    (saturation) is set and A overflows 48 bits (ext != sign(hi)); no
    rounding.  Silicon S19 p_view (80/80, 43 clamping).  The accumulator
    move (mv aD,aS) copies the same value (S19 v3blind + p_acc)."""
    hi, lo, ext = st.r(56 + k), st.r(52 + k), st.r(60 + k) & 0xFF
    if st.r(50) & 0x800 and ext != (0xFF if hi & 0x800000 else 0):
        return (0x800000, 0) if ext & 0x80 else (0x7FFFFF, 0xFFFFFF)
    return hi, lo


def _mode_cell(kind, k):
    """update-mode register of pointer kind/k: b4r0-7 for P0-7, b5r0-3
    for B0-3 (15-bit cells; S19 store-sweep p_mod)."""
    return (32 + k) if kind == 'P' else (40 + k)


def modified_add(p, n, mr):
    """the '+rN' update (3-bit mode 7 / 2-bit mode 3): p + n under the
    pointer's mode register mr (silicon S19 store-sweep, v1/v2blind/p_mod).
      mr bit14 = 0  reverse-carry add rev(rev(p) + rev(n)) (16-bit), bits
                    13:0 ignored
      mr bit14 = 1  modulo M = mr[13:0] (M = 0: plain linear add): block =
                    p with the low bitlen(M-1) bits cleared; n >= 0 wraps
                    (-M) when the 17-bit sum reaches the block top
                    (base + M) — compared against the 16-bit-truncated
                    bound, so the top block of a power-of-two M wraps on
                    every non-carrying step; n < 0 wraps (+M) below base.
    Modes 1-6 (+-1, +-2, +-N) are never modified."""
    p &= 0xFFFF
    s = (n & 0xFFFF) - (0x10000 if n & 0x8000 else 0)
    if not mr >> 14 & 1:
        rv = lambda x: int('{:016b}'.format(x & 0xFFFF)[::-1], 2)
        return rv(rv(p) + rv(s)) & 0xFFFF
    m = mr & 0x3FFF
    r = p + s
    if m:
        base = p & ~((1 << (m - 1).bit_length()) - 1)
        if s >= 0:
            if ((r - ((base + m) & 0xFFFF)) & 0x1FFFF) < 0x10000:
                r -= m
        elif r < base:
            r += m
    return r & 0xFFFF


def _upd(st, kind, k, mode):
    pc = _ptr_cell(kind, k)
    p = st.r(pc) & 0xFFFF
    if mode in (0, 1, -1, 2, -2):
        v = p + mode
    else:
        n = st.r(_off_cell(kind, k)) & 0xFFFF
        if mode == '+':
            v = p + n
        elif mode == '-':
            v = p - n
        else:                                        # '+rN': mode register
            v = modified_add(p, n, st.r(_mode_cell(kind, k)))
    return pc, v & 0xFFFF


def execute_move(m, st):
    """apply move field m to st (see the interface above)."""
    d = decode_move(m)
    c = d['cls']
    if c == 'dual':
        regw, mems, upds = [], [], []
        for half, h in (('x', d['x']), ('y', d['y'])):
            if h['k'] in ('ld', 'st'):
                kind, k = h['ptr']
                a = st.r(_ptr_cell(kind, k)) & 0xFFFF
                if h['k'] == 'st':
                    mems.append((h['space'], a, read_reg(st, h['reg'])))
                else:
                    regw.append((h['reg'], st.mem(h['space'], a), half))
                upds.append(_upd(st, kind, k, h['upd']))
            elif h['k'] == 'mov':
                regw.append((h['dst'], read_reg(st, h['src']), half))
            else:
                regw.append((h['dst'], h['imm'], half))
        if len(regw) == 2 and regw[0][0] >> 1 == regw[1][0] >> 1:
            # both halves write one register pair: index OR; the value of
            # the half FOREIGN to the pair wins (X-native pairs r0/1, r4/5;
            # Y-native r2/3, r6/7) — i.e. a register move beats a load
            dst = regw[0][0] | regw[1][0]
            yn = (dst >> 1) & 1
            v = [w[1] for w in regw if w[2] == ('x' if yn else 'y')][0]
            regw = [(dst, v, None)]
        for cell, v, _ in regw:
            st.w(cell, v, True)
        for sp, a, v in mems:
            st.wmem(sp, a, v)
        for pc, v in upds:
            st.w(pc, v, False)
        return
    if c in ('xp', 'long', 'clr', 'yb'):
        kind, k = d['ptr']
        a = st.r(_ptr_cell(kind, k)) & 0xFFFF
        pc, nv = _upd(st, kind, k, d['upd'])
        if c == 'clr':
            st.wmem('X', a, 0)
        elif c == 'long':
            if d['dir'] == 'st':
                hi, lo = read_long(st, d['acc'])
                st.wmem('Y', a, hi)
                st.wmem('X', a, lo)
            else:
                st.acc(d['acc'], st.mem('Y', a), st.mem('X', a))
        elif d['dir'] == 'st':
            st.wmem('X' if c == 'xp' else d['space'], a, read_reg(st, d['reg']))
        else:
            v = st.mem('X' if c == 'xp' else d['space'], a)
            if c == 'xp' and d['reg'] == pc:     # load into its own
                if d['upd'] != 0:                    # pointer: the load and
                    v |= nv                          # the update OR; no
                st.w(pc, v & 0xFFFF, False)          # update = plain load
                return                               # (S27 p_ptrld 512/512)
            st.w(d['reg'], v, not d.get('hi_only'))
        st.w(pc, nv, False)
        return
    if c == 'stack':
        a = (st.r(S_CELL) + d['off']) & 0xFFFF
        if d['dir'] == 'st':
            st.wmem('X', a, read_reg(st, d['reg']))
        else:
            st.w(d['reg'], st.mem('X', a), d['reg'] < 4)
        return
    if c == 'mov':
        st.w(d['dst'], read_reg(st, d['src']), d['dst'] < 4)
        return
    if c == 'lea_s':
        st.w(_ptr_cell(*d['dst']), (st.r(S_CELL) + d['off']) & 0xFFFF, False)
        return
    if c == 'lea_n':
        kind = d['dst'][0]
        v = st.r(_ptr_cell(*d['base'])) + st.r(_off_cell(kind, d['n']))
        st.w(_ptr_cell(*d['dst']), v & 0xFFFF, False)
        return
    if c == 'lea_i':
        v = st.r(_ptr_cell(*d['base'])) + d['imm']
        st.w(_ptr_cell(*d['dst']), v & 0xFFFF, False)
        return
    if c == 'imm':
        t, v = d['dst'], d['imm']
        if isinstance(t, str):                       # whole acc := sext imm
            st.acc(int(t[1]), -1 if v < 0 else 0, v)
        else:
            st.w(t, v, t < 4)
        return
    if c == 's_add':
        st.w(S_CELL, (st.r(S_CELL) + d['imm']) & 0xFFFF, False)
        return
    if c == 'accmov':
        st.acc(d['dst'], *read_long(st, d['src']))   # 48-bit clamp (S19)
        return
    if c == 'sub_off':
        kind, k = d['ptr']
        pc, nv = _upd(st, kind, k, '-')
        st.w(pc, nv, False)
        return
    # nop


# ---- rendering -------------------------------------------------------------

def _rn(c):
    return cell_name(c) if isinstance(c, int) else c


def _amode(ptr, upd):
    kind, k = ptr
    p = '%s%d' % (kind, k)
    off = ('N%d' if kind == 'P' else 'M%d') % k
    u = {0: '', 1: '+', -1: '-', 2: '+2', -2: '-2', '+': '+' + off,
         '-': '-' + off, 'r': '+r' + off}[upd]
    return '(%s)%s' % (p, u)


def _half_text(h):
    if h['k'] == 'ld':
        return 'ld %s,%s:%s' % (_rn(h['reg']), h['space'],
                                _amode(h['ptr'], h['upd']))
    if h['k'] == 'st':
        return 'st %s:%s,%s' % (h['space'], _amode(h['ptr'], h['upd']),
                                _rn(h['reg']))
    if h['k'] == 'mov':
        return 'mv %s,%s' % (_rn(h['dst']), _rn(h['src']))
    return 'mv %s,#%d' % (_rn(h['dst']), h['imm'])


def move_text(m, alu=False):
    """render decode_move(m) ('' = no move)."""
    d = decode_move(m)
    c = d['cls']
    if c == 'nop':
        return ''
    if c == 'dual':
        return '%s || %s' % (_half_text(d['x']), _half_text(d['y']))
    if c in ('xp', 'yb'):
        sp = 'X' if c == 'xp' else d['space']
        reg = _rn(d['reg']) + ('(hi)' if d.get('hi_only') and
                                d['reg'] in (56, 57, 58, 59) else '')
        am = _amode(d['ptr'], d['upd'])
        return ('st %s:%s,%s' % (sp, am, reg) if d['dir'] == 'st'
                else 'ld %s,%s:%s' % (reg, sp, am))
    if c == 'stack':
        am = '(S%+d)' % d['off']
        return ('st X:%s,%s' % (am, _rn(d['reg'])) if d['dir'] == 'st'
                else 'ld %s,X:%s' % (_rn(d['reg']), am))
    if c == 'long':
        am = _amode(d['ptr'], d['upd'])
        return ('st L:%s,a%d' % (am, d['acc']) if d['dir'] == 'st'
                else 'ld a%d,L:%s' % (d['acc'], am))
    if c == 'mov':
        return 'mv %s,%s' % (cell_name(d['dst']), cell_name(d['src']))
    if c == 'lea_s':
        return 'lea %s%d,(S%+d)' % (d['dst'][0], d['dst'][1], d['off'])
    if c == 'lea_n':
        kind = d['dst'][0]
        return 'lea %s%d,(%s%d+%s%d)' % (
            kind, d['dst'][1], kind, d['base'][1],
            'N' if kind == 'P' else 'M', d['n'])
    if c == 'lea_i':
        return 'lea %s%d,(%s%d%+d)' % (d['dst'][0], d['dst'][1],
                                       d['base'][0], d['base'][1], d['imm'])
    if c == 'imm':
        t = d['dst']
        return 'mv %s,#%d' % (t if isinstance(t, str) else cell_name(t),
                              d['imm'])
    if c == 's_add':
        return 'add S,#%d' % d['imm']
    if c == 'clr':
        return 'clr X:%s' % _amode(d['ptr'], d['upd'])
    if c == 'accmov':
        return 'mv a%d,a%d' % (d['dst'], d['src'])
    if c == 'sub_off':
        kind, k = d['ptr']
        return 'sub %s%d,%s%d' % (kind, k, 'N' if kind == 'P' else 'M', k)
    return 'move %04X?' % m


# ============================================================================
# ALU rows 80-BF (minus B5) — semantics: execute_alu (silicon-final S16)
# ============================================================================

def alu_decode(major, word):
    """ALU-row word -> dict: dst[23:21] src[20:18] op2[17:15] (i3 = the
    signed 3-bit immediate in the 8x/9x rows), move = [14:0]."""
    return {
        'row': row_of(major),
        'op': ALU_OPS.get(major, ('op%02x' % major, '?'))[0],
        'dst': bits(word, 23, 21),
        'src': bits(word, 20, 18),
        'op2': bits(word, 17, 15),
        'i3': _sx(bits(word, 17, 15), 3),
        'move': word & 0x7FFF,
    }


def alu_text(major, minor, x=0):
    """op text for majors 0x40-0xBF (ALU rows 80-BF, OPMOVE 40-7F).

    minor = word[23:16]; op2 = word[17:15] crosses into bit 15 (taken from x).
    """
    w = (major << 24) | (minor << 16) | (x & 0xFFFF)
    d, s_, o2 = bits(w, 23, 21), bits(w, 20, 18), bits(w, 17, 15)
    if major in ALU_OPS:
        nm, form = ALU_OPS[major]
        i3 = _sx(o2, 3)
        return {
            'rrr': '%s R%d, R%d, R%d' % (nm, d, s_, o2),
            'cmp': '%s R%d, R%d' % (nm, s_, o2),
            'rr': '%s R%d, R%d' % (nm, d, o2),
            'ri': '%s R%d, R%d, #%d' % (nm, d, s_, i3),
            'ru': '%s R%d, R%d, #%d' % (nm, d, s_, o2),
            'ci': '%s R%d, #%d' % (nm, s_, i3),
            'li': '%s R%d, #%d' % (nm, d, i3),
            'l6': '%s R%d, #%d' % (nm, d, _sx(bits(w, 20, 15), 6)),
            'cc': '%s.%s R%d, R%d' % (nm, CC_NAMES[s_], d, o2),
        }[form]
    if 0x40 <= major <= 0x7F:
        return move_text(opmove_field(w)) or 'nop.m'
    return 'op%02x R%d, R%d' % (major, d, s_)


def opmove_field(word):
    """OPMOVE row 40-7F: the op is a second move field m = word[29:15]
    (major bit 30 = 1 is the row; bits 29:15 = m[14:0]): 40-5F dual,
    60-67 xp, 68-6F stack, 70-77 register move, 78-7F the 0x7000 block.
    Silicon S19 probes/spu/s19_store-sweep (60-6F) + S20 probes/spu/s20_op-sweep (40-7F,
    all 32 768 values) (docs/spu/isa.md §5.4)."""
    return (word >> 15) & 0x7FFF


def xp_move(reg5, st, ptr, upd=0):
    """move-field m of the xp class: ld/st MV_REG_P[reg5], X:(P[ptr])upd
    (upd = MV_UPD3 index)."""
    return 0x4000 | (reg5 << 7) | (bool(st) << 6) | (ptr << 3) | upd


def stack_move(reg5, st, k):
    """move-field m of the stack class: ld/st MV_REG_S[reg5], X:(S-64+k)."""
    return 0x5000 | (reg5 << 7) | (bool(st) << 6) | (k & 0x3F)


def opmove(m, pmove=NO_MOVE):
    """OPMOVE word (40-7F) carrying the move field m as its op."""
    assert 0 <= m < 0x8000, hex(m)
    return u32(0x40000000 | (m << 15) | (pmove & 0x7FFF))


def execute_opmove(word, st):
    """OPMOVE row semantics (execute_move interface).  ORDER: the op runs
    AFTER the word's own move field (word[14:0]) has committed — it reads
    the post-move registers, pointers and memory, and its writes land last
    (op wins a register both write).  Call execute_move(word & 0x7FFF, st)
    first, then this.  Silicon S19 p_coll (16 ops x 196 moves, 3122/3122
    observable cases + memory of 13/13 runs) and p_pipe (results visible
    to the next word)."""
    execute_move(opmove_field(word), st)


def bank0_view(hi, lo, ext, b6r2):
    """The value an op38 ST (the bank0 port) reads from R0-3: A = ext:hi:lo
    rounded to its hi per b6r2[1:0] (0 truncate, 1 nearest/tie up,
    2 toward zero, 3 nearest/tie away from zero), then clamped to 24 bits
    when b6r2 bit 11 is set (else the hi wraps).  b7r0-3 read the raw hi.
    Silicon S16 alu-sweep (~6 500 rounding cases incl. ~520 exact ties);
    the round-up wraps at the 56-bit top before the clamp, so A =
    7F:FFFFFF:FFFFFF reads 800000 when rounding up (S18 rdcorner, 192/192)."""
    x = ((ext & 0xFF) << 48) | ((hi & 0xFFFFFF) << 24) | (lo & 0xFFFFFF)
    x -= (1 << 56) if x >> 55 else 0
    h, l = x >> 24, x & 0xFFFFFF
    mode = b6r2 & 3
    if mode == 1:
        up = l >= 0x800000
    elif mode == 2:
        up = h < 0 and l != 0
    elif mode == 3:
        up = l > 0x800000 or (l == 0x800000 and h >= 0)
    else:
        up = False
    v = _wrap(h + int(bool(up)), 32)     # the round-up wraps at the 56-bit
    if b6r2 & 0x800:                     # top before the clamp (S18 rdcorner)
        v = max(-0x800000, min(0x7FFFFF, v))
    return v & 0xFFFFFF


# ---- reference semantics ---------------------------------------------------
#
# execute_alu(word, st) uses the execute_move state interface (st.r(c) raw
# cell, st.w(c, v, acc) cell write).  It reads the pre-word state and
# performs its own writes; a carrier word's move field is separate
# (execute_move; op/move collision policy: docs/spu/isa.md §6.6).

_M24 = 0xFFFFFF
_M48 = (1 << 48) - 1


def _wrap(v, n):
    return ((v + (1 << (n - 1))) & ((1 << n) - 1)) - (1 << (n - 1))


def alu_operand(st, k):
    """ALU read of register k: R0-3 = full A0-3 (signed 56-bit, ext:hi:lo),
    R4-7 = sext(R)<<24."""
    if k < 4:
        x = ((st.r(60 + k) & 0xFF) << 48) | (st.r(56 + k) << 24) \
            | st.r(52 + k)
        return x - (1 << 56) if x >> 55 else x
    v = st.r(k) & _M24
    return (v - (1 << 24) if v >> 23 else v) << 24


def alu_result(st, k, v):
    """write a scaled result v (hi at bit 24): A[k] = ext8:hi:lo for k < 4,
    R[k] := hi for k >= 4."""
    if k < 4:
        st.w(52 + k, v & _M24, False)
        st.w(56 + k, (v >> 24) & _M24, False)
        st.w(60 + k, (v >> 48) & 0xFF, False)
    else:
        st.w(k, (v >> 24) & _M24, False)


def _flags_s(x, y):
    """compare flags of the 56-bit x-y: C (no-borrow, unsigned), N (sign
    of the wrapped difference), Z, V (signed overflow) — lt = N^V."""
    m = (1 << 56) - 1
    t = x - y
    t56 = _wrap(t, 56)
    return (int((x & m) >= (y & m)) | (int(t56 < 0) << 1)
            | (int(t56 == 0) << 2) | (int(t != t56) << 3))


def _flags_u(x, y):
    """unsigned compare on hi:lo (ext ignored): C, N = [x < y], Z."""
    x, y = x & _M48, y & _M48
    return int(x >= y) | (int(x < y) << 1) | (int(x == y) << 2)


def _setflags(st, byte):
    st.w(B6R2, (st.r(B6R2) & ~0x7F8 & 0xFFFF) | (byte << 3), False)


def alu_cond(b6r2, cc):
    """BC-BF condition cc (the src field) on b6r2 {Z bit5, N bit4, V bit6}:
    never, always, eq, ne, lt (N^V), ge, le, gt."""
    z, n, v = b6r2 >> 5 & 1, b6r2 >> 4 & 1, b6r2 >> 6 & 1
    lt = n ^ v
    return bool((0, 1, z, 1 - z, lt, 1 - lt, z | lt,
                 (1 - z) & (1 - lt))[cc])


def execute_alu(word, st):
    """apply the op of an ALU-row word (80-BF minus B5) to st."""
    maj = word >> 24
    nm, form = ALU_OPS[maj]
    d, s, o = bits(word, 23, 21), bits(word, 20, 18), bits(word, 17, 15)
    i3 = _sx(o, 3)
    f = st.r(B6R2)
    if form == 'cc' and not alu_cond(f, s):
        return
    xa = alu_operand(st, s)
    xb = alu_operand(st, o)
    cnt = (st.r(56 + o) if o < 4 else st.r(o)) & 63       # raw hi & 63
    hi_imm = i3 << 24
    w48 = lambda v: _wrap(v, 48)                         # noqa: E731
    r = None
    if maj in (0x80, 0x81):
        r = xa + i3
    elif maj in (0x82, 0x83, 0x92, 0x93, 0xA2, 0xA3):
        y = {0x82: i3, 0x83: i3, 0x92: hi_imm, 0x93: hi_imm}.get(maj, xb)
        _setflags(st, (_flags_u if maj & 1 else _flags_s)(xa, y))
        return
    elif form == 'li':
        r = i3 if maj < 0x90 else hi_imm
    elif form == 'l6':
        v6 = _sx(bits(word, 20, 15), 6)
        r = v6 if maj < 0x90 else v6 << 24
    elif maj == 0x88:
        r = xa & i3
    elif maj == 0x89:
        r = xa | i3
    elif maj == 0x8A:
        r = xa ^ i3
    elif maj in (0x90, 0x91):
        r = xa + hi_imm
    elif maj in (0x94, 0x95):
        r = xa << o
    elif maj == 0x96:
        r = xa >> o
    elif maj == 0x97:
        r = (xa & _M48) >> o
    elif maj == 0x98:
        r = xa & hi_imm
    elif maj == 0x99:
        r = xa | hi_imm
    elif maj == 0x9A:
        r = xa ^ hi_imm
    elif maj in (0xA0, 0xA1):
        r = xa + xb
    elif maj in (0xA4, 0xA5):
        r = xa << cnt
    elif maj == 0xA6:
        r = xa >> cnt
    elif maj == 0xA7:
        r = (xa & _M48) >> cnt
    elif maj in (0xA8, 0xAC):
        r = xa & xb
    elif maj in (0xA9, 0xAD):
        r = xa | xb
    elif maj == 0xAA:
        r = xa ^ xb
    elif maj in (0xAB, 0xB6, 0xB7, 0xBB):
        r = xb
    elif maj == 0xAE:
        r = _wrap(xa + xb, 56) >> 1
    elif maj == 0xAF:
        r = _wrap(xa - xb, 56) >> 1
    elif maj in (0xB0, 0xB1):
        r = xa - xb
    elif maj == 0xB2:
        r = max(xa, xb)
    elif maj == 0xB3:
        r = min(xa, xb)
    elif maj == 0xB4:
        # non-restoring divide step: remainder A[src] (shifted left, lo23
        # into hi0), divisor = A[op2] hi:lo unsigned; b6r2.N picks add/sub
        x2, dv = 2 * xa, xb & _M48
        neg = f >> 4 & 1
        t = x2 + dv if neg else x2 - dv
        u = x2 & ((1 << 57) - 1)                 # 2X kept to 57 bits
        cy = (u + dv) >> 57 if neg else int(u >= dv)
        t56 = _wrap(t, 56)
        n2 = int(t56 < 0)
        _setflags(st, cy | (n2 << 1) | (int(t56 == 0) << 2)
                  | (int(t != t56) << 3))
        r = t56 | (1 - n2) if d < 4 else t56     # quotient bit -> lo bit0
    elif maj in (0xB8, 0xBF):
        r = -xb
    elif maj == 0xBA:
        r = abs(xb)
    elif maj == 0xB9:
        # Y = 0 -> 0 but Y = -1 -> 47 (probes/spu/s16_alu-sweep/p01_norm_m1_calc.py)
        n = 0 if xb == 0 else 47 - (xb if xb >= 0 else ~xb).bit_length()
        r = n << 24
    elif maj == 0xBC:
        r = alu_operand(st, d) - xb
    elif maj == 0xBD:
        r = xb
    elif maj == 0xBE:
        r = alu_operand(st, d) + xb
    if nm.endswith('.48'):
        r = w48(r)
    alu_result(st, d, r)


# ============================================================================
# MAC rows (C0-FF) — NO 8-bit major.  S18 probes/spu/s18_mac-sweep: every value of
# word bits 29:15 swept on silicon (32 768 cases, random operands, planted
# A0-3) and reproduced bit-exactly by execute_mac.  docs/spu/isa.md §4.1/§5.5.
# ============================================================================
#
# Class = bits 29:28 (00 C, 01 D, 10 E, 11 F = E alias); bit 27 splits each
# class in two.  All products are 2*a*b of 24-bit R4-R7 operands into the
# 56-bit accumulators (alu_result: wrap56).  No row writes the same
# accumulator twice, and every operand is read from the pre-word state.

E_ALU = ((0xA0, 0xA1), (0xA2, 0xA3), (0xB0, 0xB1), (0xB2, 0xB3),
         (0xA8, 0xA9), (0xAE, 0xAF), (0xB8, 0xB9), (0xBA, 0xBB))
"""E-row pair-op = the ALU op E_ALU[bits 27:25][bit 17] (bit 17 = the ALU
twin: add/add.48, cmp/cmpu, sub/sub.48, max/min, and/or, avg/hsub,
neg/norm, abs/mov) on dst A[b24], src A[b22], op2 A[2*b23+b21]."""


def _b(w, n):
    return (w >> n) & 1


def mac_class(major):
    c = (major >> 4) & 3
    return 2 if c == 3 else c


def mac_fields(word):
    """decode a MAC word into its parts (a dict of tuples, see execute_mac).
    Products are ('P', kind, i, j) with kind ss (signed), su (s(Ri)*u(Rj)),
    uu (unsigned, 49-bit sign-extended) or ('PRE', y, xa, xb, sub)
    = 2*R[y]*wrap24(R[xa] +- R[xb])."""
    maj = word >> 24
    cls, b27 = mac_class(maj), _b(word, 27)
    f = {'cls': cls, 'b27': b27}
    if cls == 0 and not b27:                       # C0-C7
        f['prod'] = (('P', 'ss', 4 + _b(word, 25),
                      4 + 2 * _b(word, 26) + _b(word, 24)),
                     _b(word, 21), _b(word, 23), _b(word, 22))
        f['accop'] = (2 - 2 * _b(word, 17) + _b(word, 15),
                      2 + _b(word, 16), _b(word, 19), _b(word, 20),
                      2 + _b(word, 18))
    elif cls == 0:                                 # C8-CF
        f['pair'] = ('cadd', 'csub', 'cavg', 'chsub')[(maj >> 1) & 3], \
            _b(word, 24), _b(word, 22), 2 * _b(word, 23) + _b(word, 21)
        if _b(word, 20):
            p = ('P', 'ss', 4 + _b(word, 18), 6 + _b(word, 19))
        else:
            p = ('P', 'ss', 6 + _b(word, 19), 6 + _b(word, 18))
        f['prod'] = (p, 2 + _b(word, 15), _b(word, 17), _b(word, 16))
    elif cls == 1 and not b27:                     # D0-D7 (bit 26 inert)
        if _b(word, 25):                           # pre-adder
            b20, b21 = _b(word, 20), _b(word, 21)
            p = ('PRE', 4 + 2 * b21 + _b(word, 24),
                 4 + _b(word, 23) + 2 * (b20 & (1 - b21)),
                 6 + _b(word, 22) - 2 * (b20 & b21), _b(word, 19))
        else:
            kind = 'su' if _b(word, 24) else ('uu' if _b(word, 23) else 'ss')
            p = ('P', kind, 4 + 2 * _b(word, 22) + _b(word, 21),
                 4 + 2 * _b(word, 20) + _b(word, 19))
        f['prod'] = (p, 2 * _b(word, 16) + _b(word, 15), _b(word, 18),
                     _b(word, 17))
    elif cls == 1:                                 # D8-DF
        b23 = _b(word, 23)
        if not _b(word, 17):
            f['prod'] = (('P', 'ss', 4 + _b(word, 22),
                          4 + 2 * b23 + _b(word, 21)),
                         _b(word, 24), _b(word, 26), _b(word, 25))
        f['prod2'] = (('P', 'ss', 6 + _b(word, 16),
                       (4 if b23 else 6) + _b(word, 15)),
                      2 + _b(word, 18), _b(word, 20), _b(word, 19))
    else:                                          # E0-EF (F = alias)
        f['alu'] = (E_ALU[(maj >> 1) & 7][_b(word, 17)], _b(word, 24),
                    _b(word, 22), 2 * _b(word, 23) + _b(word, 21))
        f['accop'] = (2 * (1 - _b(word, 23)) + _b(word, 15),
                      2 + _b(word, 16), _b(word, 19), _b(word, 20),
                      2 + _b(word, 18))
    return f


def _s24(v):
    v &= _M24
    return v - (1 << 24) if v >> 23 else v


def mac_product(st, p):
    if p[0] == 'PRE':
        _, y, xa, xb, sub = p
        x = _s24(st.r(xa)) + (-1 if sub else 1) * _s24(st.r(xb))
        return 2 * _wrap(x, 24) * _s24(st.r(y))
    _, kind, i, j = p
    if kind == 'ss':
        return 2 * _s24(st.r(i)) * _s24(st.r(j))
    if kind == 'su':
        return 2 * _s24(st.r(i)) * (st.r(j) & _M24)
    return _wrap(2 * (st.r(i) & _M24) * (st.r(j) & _M24), 49)


def execute_mac(word, st, base=None, parts=('prod', 'alu')):
    """apply a MAC-row word (C0-FF) to st (the execute_alu state
    interface).  Silicon S18 (probes/spu/s18_mac-sweep, 32 768/32 768).
    base = the state whose accumulators an accumulating product term
    (A +-= P) adds onto (default st; execute_word passes the post-move
    state, S27).  parts selects the product terms ('prod') and/or the
    ALU-path terms ('alu': acc-op, C8-CF pair op, E-row ALU op)."""
    f = mac_fields(word)
    A = [alu_operand(st, k) for k in range(4)]
    Ab = A if base is None else [alu_operand(base, k) for k in range(4)]
    out = {}
    for key in ('prod', 'prod2'):
        if key in f and 'prod' in parts:
            p, t, rst, sub = f[key]
            v = mac_product(st, p)
            v = -v if sub else v
            out[t] = v if rst else Ab[t] + v
    if 'alu' not in parts:
        for k, v in out.items():
            alu_result(st, k, v)
        return
    if 'accop' in f:
        xi, yi, diff, half, t = f['accop']
        v = A[yi] - A[xi] if diff else A[xi] + A[yi]
        out[t] = _wrap(v, 56) >> 1 if half else v
    if 'pair' in f:
        op, t, xi, yi = f['pair']
        X, Y = A[xi], A[yi]
        out[t] = {'cadd': X + Y, 'csub': X - Y,
                  'cavg': _wrap(X + Y, 56) >> 1,
                  'chsub': _wrap(X - Y, 56) >> 1}[op]
    if 'alu' in f:                       # pre-state: no out[] write yet
        amaj, d, s, o = f['alu']
        execute_alu(alu(amaj, d, s, o), st)
    for k, v in out.items():
        alu_result(st, k, v)


# ---- one whole data word: op + move field (op/move collision policy) -------
#
# Silicon S27 (probes/spu/s27_isa-residue p27: every ALU major x 48 and every MAC
# major x 24 random words whose move field writes a cell the op writes,
# random state incl. A.lo/A.ext, 4 560 cases; docs/spu/isa.md §6.6):
#   ALU rows 80-BF   a cell written by both = op | move (raw 24-bit OR, also
#                    on A.lo and A.ext); b6r2 written by both (compares,
#                    divs flags) = the move's value.  BC-BF with a false
#                    condition still write their destination with its OLD
#                    value (visible only as the OR with a colliding move).
#   MAC rows C0-FF   product terms accumulate (A +-= P) onto the POST-move
#                    accumulator and their result wins; := product terms win;
#                    product operands R4-7 are pre-word.  ALU-path terms
#                    (acc-op, pair op, E-row ALU op) OR like the ALU rows,
#                    b6r2 = the move's value.
#   OPMOVE 40-7F     the op runs after the move commits (S19).
#   B5               move only.


class _Overlay:
    """write-recording view over a base state: reads fall through to the
    base unless written here; cell writes are kept per cell (width-
    normalised, accumulator loads expanded to hi/lo/ext, S = cells 44-47).
    Memory writes are queued in .mems."""

    def __init__(self, base, reads=None):
        self.base = base
        self.reads = reads          # optional state the reads come from
        self.cells = {}
        self.mems = []

    def r(self, c):
        if c < 4:
            c = 56 + c
        if c in self.cells:
            return self.cells[c]
        return (self.reads or self.base).r(c)

    @staticmethod
    def norm(c, v):
        bits_, signed = ldi_cell_width(c)
        v &= (1 << bits_) - 1
        if signed and v >> (bits_ - 1):
            v |= _M24 ^ ((1 << bits_) - 1)
        return v

    def _set(self, c, v):
        if c < 4:
            c = 56 + c
        if 44 <= c < 48:
            for cc in range(44, 48):
                self.cells[cc] = self.norm(cc, v)
            return
        self.cells[c] = self.norm(c, v)

    def w(self, c, v, acc=False):
        if acc and (c < 4 or 56 <= c < 60):
            k = c & 3
            v &= _M24
            self._set(56 + k, v)
            self._set(52 + k, 0)
            self._set(60 + k, _M24 if v & 0x800000 else 0)
            return
        self._set(c, v)

    def acc(self, k, hi, lo):
        hi &= _M24
        self._set(56 + k, hi)
        self._set(52 + k, lo & _M24)
        self._set(60 + k, _M24 if hi & 0x800000 else 0)

    def mem(self, space, a):
        return self.base.mem(space, a)

    def wmem(self, space, a, v):
        self.mems.append((space, a, v))


def _commit(st, cells, mems=()):
    """write raw cells into st (acc cells individually, never acc-loads)."""
    done_s = False
    for c, v in sorted(cells.items()):
        if 44 <= c < 48:
            if done_s:
                continue
            done_s = True
            c = S_CELL
        st.w(c, v, False)
    for sp, a, v in mems:
        st.wmem(sp, a, v)


def _or_merge(op_cells, mv_cells):
    out = dict(mv_cells)
    for c, v in op_cells.items():
        if c not in mv_cells:
            out[c] = v
        elif c != B6R2:
            out[c] = _Overlay.norm(c, v | mv_cells[c])
    return out


# ---- MAC stage 2: products land in the NEXT word's cycle -------------------
#
# Silicon S27 (probes/spu/s27_isa-residue p_lat/p_lat2/p_mm/p_ctlf/p_cc + blind
# p_seq x2, docs/spu/isa.md §5.5a).  A MAC word's product terms ('prod',
# 'prod2') are computed from pre-word operands but are added/written in the
# next word's cycle through the accumulator port of the target's PAIR
# ({A0,A1} or {A2,A3}); the word's ALU-path terms (acc-op, C8-CF pair op,
# E-row ALU op) and its move run in its own cycle.  What the next word sees:
#   - control-row word / B5 move: reads the pre-landing (stale) value; its
#     register writes OR with the landing product (land_products(written=)).
#   - OPMOVE (40-7F): its m1 (word[14:0]) is a B5-type follower -- stale
#     read, writes OR with the landing product; the product has landed
#     before its op m2 (S41 probes/spu/s27_isa-residue/p51_m1_calc).  3 cycles, no stall.
#   - MAC product-only: the product lands first.
#   - ALU row, and a MAC's ALU-path terms: share the pair port.  A read
#     through the shared port while the product accumulates goes to the
#     pair index (t | r) for BOTH (the product's base and the reader); a
#     write into the pair goes to index (t | d) and absorbs the product
#     (ALU rows: the ALU value; acc-op: the product value).  'Stealing'
#     products (every b27 = 0 product and the A0/A1 product of D8-DF)
#     replace the value of an ALU-row op / pair op / E-row ALU op with the
#     product's value.  Compares after a non-stealing product into their d
#     field's pair write the compare difference to A_t.
#   - flags written right after a stealing product (compares, divs, E-row
#     compares; S33 probes/spu/s27_isa-residue/p60_sf_calc): C/N/Z/V = the flags of the
#     product's own accumulate base +- P (base read through the shared
#     port like the landing value): A += P add flags (C = carry out),
#     A -= P compare flags of base - P (C = no borrow), A := -P those of
#     0 - P, A := +P the constant C|Z (as 0 - 0); bits 10:7 := 0 as usual.
#     A non-stealing D8 A2/A3 product next to it whose pair holds the
#     compare's d field gets the stolen value instead of the difference.


def _in_pair(a, t):
    return a is not None and a < 4 and (a >> 1) == (t >> 1)


def _pj(t, r):
    return (t & 2) | ((t | r) & 1)


def _acc3(k):
    return (52 + k, 56 + k, 60 + k)


class _RedirView:
    """read view: accumulator frm reads as to (A.hi/lo/ext and R frm)."""

    def __init__(self, base, frm, to):
        self.b, self.m = base, {}
        for x, y in zip(_acc3(frm), _acc3(to)):
            self.m[x] = y
        self.m[frm] = 56 + to

    def r(self, c):
        return self.b.r(self.m.get(c, c))


def mac_pending(word, st):
    """the product terms of a MAC word as [(t, rst, P, steals)], P from the
    (pre-word) operands in st (signed: -product for a subtracting term);
    steals = False, or the term's sign '+' / '-' for a stealing product
    (it picks the steal flags, _steal_flags).  [] for every other word."""
    if (word >> 24) & 0xFF < 0xC0:
        return []
    f = mac_fields(word)
    out = []
    b27 = (word >> 27) & 1
    for key in ('prod', 'prod2'):
        if key in f:
            p, t, rst, sb = f[key]
            v = mac_product(st, p)
            stl = not (b27 and t >= 2) and ('-' if sb else '+')
            out.append((t, rst, -v if sb else v, stl))
    return out


def _flags_add(x, y):
    """flags of the 56-bit x + y: C = carry out, N, Z, V."""
    m = (1 << 56) - 1
    t = x + y
    t56 = _wrap(t, 56)
    return ((((x & m) + (y & m)) >> 56) | (int(t56 < 0) << 1)
            | (int(t56 == 0) << 2) | (int(t != t56) << 3))


def _steal_flags(st, q, tr):
    """b6r2 C/N/Z/V of a flag writer right after the stealing product q:
    the flags of the product's own accumulate (base = A[tr], the port
    index; 0 for A := P).  S33 p_sf."""
    t, rst, P, s = q
    if s == '-':
        return _flags_s(0 if rst else alu_operand(st, tr), -P)
    return 5 if rst else _flags_add(alu_operand(st, tr), P)


def _set_steal_flags(st, cells, q, tr):
    cells[B6R2] = (st.r(B6R2) & ~0x7F8 & 0xFFFF) | (_steal_flags(st, q, tr) << 3)


def _land_cells(st, pend, tread=None):
    m = _Overlay(st)
    for t, rst, P, s in pend:
        base = 0 if rst else alu_operand(st, (tread or {}).get(t, t))
        alu_result(m, t, P + base)
    return m.cells


def land_cells(st, pend):
    """the cells pending products write when they land on st (raw)."""
    return _land_cells(st, pend)


def or_merge(a, b):
    """cell-wise OR of two concurrent write sets (b6r2: b wins)."""
    return _or_merge(a, b)


def commit_cells(st, cells):
    _commit(st, cells)


def land_products(st, pend, written=None):
    """land pending products onto st.  written = cells a concurrent
    control-row / move write produced in the same cycle (raw values): they
    OR with the product cells."""
    if not pend:
        return
    cells = _land_cells(st, pend)
    _commit(st, _or_merge(cells, written or {}))


def _alu_src_port(word):
    maj = (word >> 24) & 0xFF
    nm, form = ALU_OPS[maj]
    d, s = bits(word, 23, 21), bits(word, 20, 18)
    if form == 'l6':
        return None                     # bits 20:18 are immediate bits
    if form == 'rr':
        return s if maj in (0xAB, 0xB6, 0xB7) else None
    if form == 'cc':
        return d                        # BC-BF: the dest field
    return s


def _alu_follow(word, st, pend, hz):
    maj = (word >> 24) & 0xFF
    nm, form = ALU_OPS[maj]
    d = bits(word, 23, 21)
    sp = _alu_src_port(word)
    tread, sj = {}, sp
    for t, rst, P, s in pend:
        tread[t] = t
        if not rst and _in_pair(sp, t):
            tread[t] = sj = _pj(t, sp)
    mv = _Overlay(st)
    execute_move(word & 0x7FFF, mv)
    o = _Overlay(st)
    if form == 'cc':
        xb = alu_operand(st, bits(word, 17, 15))
        xd = alu_operand(st, sj)
        if not alu_cond(st.r(B6R2), bits(word, 20, 18)):
            r = xd                                   # old value written back
        else:
            r = {0xBC: xd - xb, 0xBD: xb, 0xBE: xd + xb, 0xBF: -xb}[maj]
        alu_result(o, d, r)
    elif sj is not None and sj != sp:
        execute_alu((word & ~(7 << 18)) | (sj << 18), o)
    else:
        execute_alu(word, o)
    view = _RedirView(st, sp, sj) if sj is not None and sj != sp else st
    mval = {t: P + (0 if rst else alu_operand(st, tread[t]))
            for t, rst, P, s in pend}
    cells = dict(o.cells)
    macc = {}
    if form in ('cmp', 'ci'):
        stl = [q for q in pend if q[3]]
        for t, rst, P, s in pend:
            v = mval[t]
            if s:
                _set_steal_flags(st, cells, (t, rst, P, s), tread[t])
            elif _in_pair(d, t) and stl:
                v = mval[stl[0][0]]          # the result path carries the steal
            elif _in_pair(d, t):
                op = bits(word, 17, 15)
                xa, xb = alu_operand(view, bits(word, 20, 18)), alu_operand(view, op)
                i3 = _sx(op, 3)
                y = {0x82: i3, 0x83: i3, 0x92: i3 << 24, 0x93: i3 << 24}.get(maj, xb)
                v = (xa & _M48) - (y & _M48) if maj & 1 else xa - y
            m = _Overlay(st)
            alu_result(m, t, v)
            macc.update(m.cells)
    else:
        stl = [q for q in pend if q[3]]
        if stl and maj == 0xB4:
            _set_steal_flags(st, cells, stl[0], tread[stl[0][0]])
        if stl:
            dc = [c for c in cells if c != B6R2]
            for c in dc:
                del cells[c]
            if dc:
                m = _Overlay(st)
                alu_result(m, d, mval[stl[0][0]])
                cells.update(m.cells)
        for t, rst, P, s in pend:
            if d < 4 and _in_pair(d, t) and any(c in _acc3(d) for c in cells):
                j = _pj(t, d)
                cells = {(_acc3(j)[_acc3(d).index(c)] if c in _acc3(d) else c): v
                         for c, v in cells.items()}
            else:
                m = _Overlay(st)
                alu_result(m, t, mval[t])
                macc.update(m.cells)
    out = dict(macc)
    out.update(cells)
    _commit(st, _or_merge(out, mv.cells), mv.mems)


# ALU-path terms of a MAC follower: (read through the shared port, value on
# a same-pair write, stolen by a stealing product)
_TERM_RULE = {'accop': ('y', 'mac', False), 'pair': ('x', 'term', True),
              'ealu': ('x', 'term', True)}


def _mac_terms(word):
    f = mac_fields(word)
    out = []
    if 'accop' in f:
        xi, yi, diff, half, t = f['accop']

        def fa(A, xi=xi, yi=yi, diff=diff, half=half):
            v = A(yi) - A(xi) if diff else A(xi) + A(yi)
            return _wrap(v, 56) >> 1 if half else v
        out.append(('accop', t, xi, yi, fa))
    if 'pair' in f:
        op, t, xi, yi = f['pair']

        def fp(A, op=op, xi=xi, yi=yi):
            X, Y = A(xi), A(yi)
            return {'cadd': X + Y, 'csub': X - Y, 'cavg': _wrap(X + Y, 56) >> 1,
                    'chsub': _wrap(X - Y, 56) >> 1}[op]
        out.append(('pair', t, xi, yi, fp))
    if 'alu' in f:
        amaj, d, s, o = f['alu']
        out.append(('ealu', d, s, o, ('alu', amaj, d, s, o)))
    return out


def _mac_follow(word, st, pend, hz):
    terms = _mac_terms(word)
    f = mac_fields(word)
    mv = _Overlay(st)
    execute_move(word & 0x7FFF, mv)
    tread = {q[0]: q[0] for q in pend}
    views = []
    for kind, d, x, y, fn in terms:
        v = st
        rf = _TERM_RULE[kind][0]
        for t, rst, P, s in pend:
            if rst:
                continue
            r = x if rf == 'x' else y
            if _in_pair(r, t):
                j = _pj(t, r)
                tread[t] = j
                if r != j:
                    v = _RedirView(v, r, j)
        views.append(v)
    mval = {t: P + (0 if rst else alu_operand(st, tread[t]))
            for t, rst, P, s in pend}
    stl = [q for q in pend if q[3]]
    out, landed = {}, set()
    for (kind, d, x, y, fn), view in zip(terms, views):
        if kind == 'ealu':
            _, amaj, d, s_, o_ = fn
            ov = _Overlay(st, reads=view)
            execute_alu(alu(amaj, d, s_, o_), ov)
            if not any(c in _acc3(d) for c in ov.cells):
                if stl:
                    _set_steal_flags(st, ov.cells, stl[0], tread[stl[0][0]])
                out.update(ov.cells)                 # compare: flags only
                continue
            val = alu_operand(ov, d)
        else:
            val = fn(lambda k, view=view: alu_operand(view, k))
        if stl and _TERM_RULE[kind][2]:
            val = mval[stl[0][0]]
        coll = [q for q in pend if (q[0] >> 1) == (d >> 1)]
        m = _Overlay(st)
        if coll:
            t = coll[0][0]
            if _TERM_RULE[kind][1] == 'mac':
                val = mval[t]
            alu_result(m, _pj(t, d), val)
            landed.add(t)
        else:
            alu_result(m, d, val)
        out.update(m.cells)
    for t, rst, P, s in pend:
        if t not in landed:
            m = _Overlay(st)
            alu_result(m, t, mval[t])
            for c, v in m.cells.items():
                out.setdefault(c, v)
    _commit(st, _or_merge(out, mv.cells), mv.mems)


def execute_word(word, st, pend=None, hz=None):
    """execute one data word (major >= 0x40): op + move field with the
    silicon op/move collision policy (§6.6) and the MAC stage-2 pipeline
    (§5.5a).  pend = the products landing in this word's cycle (from the
    previous data word); returns this word's own pending products.  Called
    without pend (single-word use) the word's products land at its end,
    i.e. as if a control-row word followed.  hz (list) collects
    unmodelled-hazard tags.  st = the execute_move state interface."""
    maj = (word >> 24) & 0xFF
    if maj < 0x40:
        raise ValueError('execute_word: control-row word %08x' % word)
    hz = [] if hz is None else hz
    if pend is None:
        p = execute_word(word, st, [], hz)
        land_products(st, p)
        return None
    newp = mac_pending(word, st)
    if pend and maj in ALU_MAJORS:
        _alu_follow(word, st, pend, hz)
        return newp
    if pend and (maj == 0xB5 or 0x40 <= maj <= 0x7F):
        mv = _Overlay(st)                          # stale read, OR on landing
        execute_move(word & 0x7FFF, mv)
        _commit(st, _or_merge(_land_cells(st, pend), mv.cells), mv.mems)
        if maj != 0xB5:
            execute_opmove(word, st)               # OPMOVE m2: post-landing
        return newp
    if pend and maj >= 0xC0:
        _mac_follow(word, st, pend, hz)
        return newp
    if pend:                                       # MAC product-only
        land_products(st, pend)
    mv = _Overlay(st)
    execute_move(word & 0x7FFF, mv)
    if 0x40 <= maj <= 0x7F:
        _commit(st, mv.cells, mv.mems)
        execute_opmove(word, st)
        return newp
    if maj in ALU_MAJORS:
        op = _Overlay(st)
        nm, form = ALU_OPS[maj]
        if form == 'cc' and not alu_cond(st.r(B6R2), bits(word, 20, 18)):
            d = bits(word, 23, 21)                 # old value written back
            for c in _acc3(d) if d < 4 else (d,):
                op.cells[c] = st.r(c)
        else:
            execute_alu(word, op)
        _commit(st, _or_merge(op.cells, mv.cells), mv.mems)
        return newp
    if maj >= 0xC0:
        pa = _Overlay(st)
        execute_mac(word, pa, parts=('alu',))
        _commit(st, _or_merge(pa.cells, mv.cells), mv.mems)
        return newp                                # products land later
    _commit(st, mv.cells, mv.mems)                 # B5: move only
    return newp


def _ptext(p):
    if p[0] == 'PRE':
        _, y, xa, xb, sub = p
        return '2*R%d*(R%d%sR%d)' % (y, xa, '-' if sub else '+', xb)
    _, kind, i, j = p
    return {'ss': '2*R%d*R%d', 'su': '2*R%d*uR%d',
            'uu': '2*uR%d*uR%d'}[kind] % (i, j)


def _wtext(t, rst, sub, rhs):
    if rst:
        return 'A%d := %s%s' % (t, '-' if sub else '', rhs)
    return 'A%d %s= %s' % (t, '-' if sub else '+', rhs)


def mac_text(major, minor, x=0):
    """C0-FF render from mac_fields (x = the word, or its low 16 bits)."""
    word = (major << 24) | (minor << 16) | (x & 0xFFFF)
    f = mac_fields(word)
    parts = []
    if 'pair' in f:
        op, t, xi, yi = f['pair']
        parts.append('A%d := %s' % (t, {
            'cadd': 'A%d+A%d', 'csub': 'A%d-A%d', 'cavg': '(A%d+A%d)>>1',
            'chsub': '(A%d-A%d)>>1'}[op] % (xi, yi)))
    if 'alu' in f:
        amaj, d, s, o = f['alu']
        nm = ALU_OPS[amaj][0]
        if amaj in (0xA2, 0xA3):
            parts.append('%s A%d, A%d' % (nm, s, o))
        elif amaj in (0xB8, 0xB9, 0xBA, 0xBB):
            parts.append('%s A%d, A%d' % (nm, d, o))
        else:
            parts.append('%s A%d, A%d, A%d' % (nm, d, s, o))
    for key in ('prod', 'prod2'):
        if key in f:
            p, t, rst, sub = f[key]
            parts.append(_wtext(t, rst, sub, _ptext(p)))
    if 'accop' in f:
        xi, yi, diff, half, t = f['accop']
        e = ('A%d-A%d' % (yi, xi)) if diff else ('A%d+A%d' % (xi, yi))
        parts.append('A%d := %s' % (t, '(%s)>>1' % e if half else e))
    return ' | '.join(parts)


# ============================================================================
# CONTROL rows (0x20-0x3F)
# ============================================================================

def ldi_cell_name(cell):
    """register-file cell name for LDI/op38 renders: b0 = R, b1 = P."""
    b, r = cell >> 3, cell & 7
    return {0: 'R%d', 1: 'P%d'}.get(b, 'b%dr%%d' % b) % r


def _bank_reg(b1):
    """op38/39/3A b1 = [7 space][6:4 bank][3:1 reg][0 dir] -> ('X'|'Y', name)."""
    half = 'Y' if b1 & 0x80 else 'X'
    return half, '%sb%dr%d' % (half, (b1 >> 4) & 7, (b1 >> 1) & 7)


def op39_reg(b1):
    """op39 register field (silicon op39-sweep S34, all 256 b1): only
    b1[2:1] counts (b1[6:3] inert).  P = b1[7]: 1 -> I/O space, register
    {R2,R3,R6,R7} (R2/R3 load = acc load, store = bank0 port); 0 -> LONG
    L:addr, accumulator A0-A3 (A := Y:X, ext := sign / Y := A.hi,
    X := A.lo with read_long's 48-bit clamp).  Returns the register or
    accumulator number."""
    k = (b1 >> 1) & 3
    return (2, 3, 6, 7)[k] if b1 & 0x80 else k


# 3B condition codes = b1[2:0] (b1[4:3] inert) — the BC-BF table on b6r2
# (S17 probes/spu/s17_branch-sweep p1/p2, 2048 + 896 cases): see alu_cond.
CC_NAMES = ('nv', 'al', 'eq', 'ne', 'lt', 'ge', 'le', 'gt')


def word_cycles(w):
    """cycles a word takes (S17 branch-sweep p10: delay slots; S27
    probes/spu/s27_isa-residue p33/p33c: measured execution time, majors 40-7F
    2.000 cycles, every other class 1.000; S47 probes/spu/s47_mac-bench: every MAC
    class C0-FF incl. D8 two products 1.000, operand-independent, no
    stall behind a landing product; clock 29.4912 MHz = (PLL/2) /
    (SPUCLKCR+1), S36 probes/spu/s36_clock)."""
    return 2 if 0x40 <= (w >> 24) <= 0x7F else 1


def ctl_class(b1):
    """major 3C subop byte -> class (S35 probes/spu/s35_ctl-sweep, every b1 on
    silicon, docs/spu/isa.md §2.2d).  b1[5] is inert from C0 up (E0-FF = C0-DF)
    and D0-D7 / D8-DF decode as D0 / D8:
      00-3F 'swi'     software interrupt to vector arg[2:0] (b1[5:0], arg[15:3] inert)
      40-7F 'idleto'  IDLE; the waking interrupt returns to arg (b6r1 := arg)
      80-BF 'idle'    IDLE (b1[5:0] and arg inert)
      C0-C7 'do'      DO rK, end        C8-CF 'lea'  P[b1&7] := S + imm16
      D0-D7 'sp'      S += imm16        D8-DF 'ctl'  3CD8 control group"""
    if b1 < 0x40:
        return 'swi'
    if b1 < 0x80:
        return 'idleto'
    if b1 < 0xC0:
        return 'idle'
    return ('do', 'lea', 'sp', 'ctl')[(b1 >> 3) & 3]


def ctl_canon(b1):
    """the canonical subop byte of a 3C word: E0-FF -> C0-DF, D1-D7 -> D0,
    D9-DF -> D8, 81-BF -> 80; 00-7F unchanged (S35 p8 alias diff 436/436,
    p1 dumps 864/864, p9 DO counts 64/64)."""
    if b1 < 0x80:
        return b1
    if b1 < 0xC0:
        return 0x80
    b1 &= ~0x20
    return b1 & ~7 if b1 >= 0xD0 else b1


def ctl_word(x):
    """majors 3D, 3E, 3F = aliases of 3C: word bits 25:24 are inert in the
    3C row (S37 probes/spu/s37_himaj-sweep: control map, landing / SWI-entry and
    register-dump differentials vs the 3C form, timing).  Returns the 3C form
    of a 3C-3F word, any other word unchanged."""
    return x & ~0x03000000 if 0x3D <= (x >> 24) & 0xFF <= 0x3F else x


def control_info(x):
    """control-transfer semantics of a word, or None (S17 branch-sweep,
    S24 jump-sweep).  Returns dict(kind, target | via, cond (cc or None),
    cycles = delay-slot cycles, link = return address offset written to
    b6r0 or None).  via = cell index the target is read from (P[k] = 8+k,
    b6r0 = 48, b6r1 = 49).  3CD8 ssnn: only ss[3:0] decodes (S24 p1hi).
    kind 'trap' = 3B b1[7:6] = 11, a TWO-word instruction: the target is
    the low 16 bits of the FOLLOWING word (via='next'), which is consumed as
    the operand, never executed; b6r1 := pc (the trap word itself), b6r3 :=
    b6r2, b6r2 bit 2 := 0, no delay (S24 p9; operand word S27
    probes/spu/s27_isa-residue p40trap4, 35/35 — S24's 'vector 0x100' was its
    following LDI #0x100).
    kind 'rti' restores b6r2 := b6r3 (S24 p1/p6).  kind 'halt' = 3CD8 x7:
    the core stops at the word (S24 p5).  kind 'swi' = 3C 00-3F (S35
    probes/spu/s35_ctl-sweep p6/p7): one word, jumps to vector arg[2:0] with the
    interrupt-entry sequence b6r1 := pc + 1 (NOT the word itself, unlike
    TRAP), b6r3 := b6r2, b6r2 bit 2 := 0.  3C words go through ctl_canon,
    3D-3F words through ctl_word (S37)."""
    x = ctl_word(x)
    op, b1, lo = x >> 24, (x >> 16) & 0xFF, x & 0xFFFF
    if op == 0x3C:
        b1 = ctl_canon(b1)
        if b1 < 0x40:                       # S35 p6/p7: SWI #arg[2:0]
            return dict(kind='swi', target=lo & 7, cond=None, cycles=0,
                        link=None)
    if op == 0x3B:
        if b1 & 0xC0 == 0xC0:
            return dict(kind='trap', via='next', cond=None, cycles=0,
                        link=None, operand_words=1)
        if b1 & 0x80:                       # CALL: always 1 slot (bit5 inert)
            return dict(kind='call', target=lo, cond=None, cycles=1, link=2)
        if b1 & 0x40:                       # Jcc: .d = 2 cycles when taken
            return dict(kind='jcc', target=lo, cond=b1 & 7,
                        cycles=0 if b1 & 0x20 else 2, link=None)
        return dict(kind='jmp', target=lo, cond=None,
                    cycles=0 if b1 & 0x20 else 1, link=None)
    if op == 0x3C and b1 == 0xD8:
        sub, nn = (lo >> 8) & 0xF, lo & 0xFF
        if sub == 0:
            return dict(kind='jmp', via=8 + (nn & 7), cond=None, cycles=2, link=None)
        if sub == 1:                        # S24: J<cc>.d (P[nn&7]), cc = nn[5:3]
            return dict(kind='jcc', via=8 + (nn & 7), cond=(nn >> 3) & 7,
                        cycles=2, link=None)
        if sub == 2:
            return dict(kind='call', via=8 + (nn & 7), cond=None, cycles=2, link=3)   # see call_link
        if sub == 3:
            return dict(kind='ret', via=48, cond=None, cycles=2, link=None)
        if sub in (4, 8):
            return dict(kind='rti', via=49, cond=None,
                        cycles=0 if sub == 4 else 2, link=None)
        if sub == 7:
            return dict(kind='halt', cond=None, cycles=0, link=None)
    return None



def call_link(ci, slot1):
    """b6r0 offset a call writes, given the word after it (S32
    probes/spu/s24_jump-sweep p11, 10/10 silicon): the return address is the first
    word NOT run in the delay slots.  CALL.d (P) (2 delay cycles) links to
    pc + 3 after two 1-cycle slot words but to pc + 2 when slot 1 is a
    2-cycle (40-7F) word; CALL.d (1 cycle) always pc + 2.  control_info's
    static 'link' is the two-1-cycle-words value."""
    if ci['cycles'] == 2 and word_cycles(slot1) >= 2:
        return 2
    return ci['link']


def trap_target(next_word):
    """TRAP (3B C0-FF) jumps to the low 16 bits of the word after it (S27
    p40trap4); the 3B word's own target field is ignored.  'After it' = the
    next FETCHED word: in the last delay slot of a taken transfer that is
    the transfer target's first word (S51 jump-sweep p12b, 9/9)."""
    return next_word & 0xFFFF

IE_BIT = 2              # b6r2 bit 2: cleared by TRAP, restored by RTI; a
                        # BSET/BCLR of it in slot 1 of a 2-cycle transfer
                        # cancels the transfer (S24 p7/p8)


def slot_cancels(branch_word, slot_word):
    """S24 p7/p8: a 2-delay-cycle transfer (RTS.d, RTI.d, JMP.d/J<cc>.d (P),
    3B J<cc>.d) is cancelled when its FIRST slot word is 3CD8 x5nn/x6nn with
    nn & 15 == 2 (BSET/BCLR b6r2.2); slot 2, LDI b6r2 and other bits do not."""
    ci = control_info(branch_word)
    if not ci or ci['cycles'] != 2:
        return False
    return (slot_word >> 16 == 0x3CD8 and (slot_word >> 8) & 0xF in (5, 6)
            and slot_word & 0xF == IE_BIT)


# ---- hardware loops (S21 probes/spu/s21_loop-sweep, docs/spu/isa.md §2.3) --------------
# REP #n (majors 20-2F, n = word[27:16]) and DO rK (3CC0+k, n = R[k] & 0xFFF,
# r0-3 = the raw accumulator hi, sampled at the DO word): a 12-bit count,
# 0 = 4096.  The loop word is followed by LOOP_DELAY cycles of words that
# run ONCE (counted like branch delay slots, isa.word_cycles); the body is
# the next word through `end` (inclusive), run n times.
# Loop unit (S33 p20-p24, loop_new / loop_cycle): a CURRENT-loop register
# (end, count, start; LF = valid) and a save stack of LOOP_DEPTH - 1
# entries.  A loop word at cycle i saves the current loop at i+2 (save
# stack full -> the loop word is ignored) and loads itself at i+3 (start =
# successor of the last delay fetch).  In one cycle: load, save, then the
# end compare, which runs on every FETCH (squashed ones included) against
# the current register (until the load it still holds the saved loop):
# count > 1 -> count -= 1 and the body start is refetched one cycle after
# the end word's fetch; count = 1 -> restore the top saved loop, or LF := 0
# when none is saved.  Collision (a count-1 end on a young loop's save
# cycle): the young loop is lost; with saved loops the save is dropped and
# the pop is normal; with none the save lands as a dead level and LF := 0
# (it is restored, and so can end, after the next loop).  So a shared end
# pops only the inner loop and leaves the outer one current; a loop left
# by a branch with count > 1 stays current.  A core start clears it.  No
# loop state is visible in the 64-cell file.  Branches: branch_shadow; a
# loop refetch beats a branch redirect due on the same cycle, a later
# redirect wins.  Firmware keeps every branch >= 3 words before an end, has
# no shared ends and no loop words near another loop's delay; there all of
# this reduces to the plain reading.  Not modelled (hazard
# 'loop-full-collision', PLAN 42): an end match with count > 1 on a save
# cycle that fills or overflows the save stack.
LOOP_DELAY = 2
LOOP_DEPTH = 4


def loop_count(raw12):
    raw12 &= 0xFFF
    return raw12 or 4096


def loop_info(x):
    """dict(kind 'rep'|'do', count (rep) | reg (do), end) or None."""
    x = ctl_word(x)
    op, b1, lo = x >> 24, (x >> 16) & 0xFF, x & 0xFFFF
    if 0x20 <= op <= 0x2F:
        return dict(kind='rep', count=loop_count(x >> 16), reg=None, end=lo)
    if op == 0x3C and ctl_class(b1) == 'do':       # C0-C7 / E0-E7 (S35 p9)
        return dict(kind='do', count=None, reg=b1 & 7, end=lo)
    return None


def loop_new(x, count, i):
    """a loop entry for the loop word x executed at fetch-stream cycle i:
    saves the current loop at i + 2 (its 2nd delay cycle), loaded at i + 3
    (S21 p15, S33 loop_cycle)."""
    li = loop_info(x)
    return dict(end=li['end'], count=count, push_at=i + 2,
                arm_at=i + 1 + LOOP_DELAY, start=None, succ=None, armed=False)


def loop_cycle(stack, issued, a, i, ncyc):
    """the loop unit at the fetch of address a (cycle i, ncyc cycles).
    stack = the save stack plus, on top, the current loop (role 'cur'; an
    entry saved this cycle stays the compare target, 'live', until the next
    load); issued = loop words not yet loaded.  Order: note body starts,
    loads due, saves due, the end compare.  Returns (refetch or None,
    hazards).  S33 probes/spu/s21_loop-sweep p20-p24, docs/spu/isa.md §2.3."""
    hz = []

    def tgt():
        if stack and (stack[-1]['role'] == 'cur' or stack[-1].get('live')):
            return stack[-1]
        return None

    def loads():
        for e in [e for e in issued if e.get('saved') and e['arm_at'] <= i]:
            issued.remove(e)
            for x in stack:
                x.pop('live', None)
            e.update(role='cur', armed=True, start=e['succ'])
            stack.append(e)
    for e in issued + stack:
        if e.get('succ') is None and i <= e['arm_at'] - 1 < i + ncyc:
            e['succ'] = a + 1
    loads()
    for e in [e for e in issued if e['push_at'] <= i and not e.get('saved')]:
        e['saved'] = True
        t = tgt()
        nsaved = sum(1 for x in stack if x['role'] == 'saved')
        hit = t is not None and a == t['end']
        if hit and t['count'] == 1:                 # collision: young lost
            issued.remove(e)
            if nsaved == 0 and t['role'] == 'cur':
                t['role'] = 'saved'                 # dead level, LF := 0
                return None, hz
            continue                                # save dropped; pop below
        if hit and t['role'] == 'cur' and nsaved >= LOOP_DEPTH - 2:
            hz.append('loop-full-collision')
        if t is not None and t['role'] == 'cur':
            if nsaved >= LOOP_DEPTH - 1:
                issued.remove(e)                    # full: loop word ignored
                continue
            t['role'] = 'saved'
            t['live'] = True
    loads()                                         # 2-cycle fetch: both due
    t = tgt()
    if t is not None and a == t['end']:
        if t['count'] > 1:
            t['count'] -= 1
            return t['start'], hz
        if t['role'] == 'cur':
            stack.pop()
            if stack:
                stack[-1]['role'] = 'cur'           # restore the saved loop
        else:
            t.pop('live', None)
    return None, hz


def branch_shadow(x):
    """fetch-stream shadow (cycles) of a branch word: the entries between
    the branch and its redirected fetch; delay slots when delayed, squashed
    otherwise.  JMP / CALL = 1, Jcc = 2 (S21 loop-sweep p10/p11: non-delayed
    shadows measured by loop-end collisions); register-indirect = their
    slot count; non-delayed RTI = 1 (S27 loop-sweep p18, 125/125; 2/3
    fail).  TRAP clears the loop stack (S27 p18g/p18h), so its shadow never
    meets a loop end."""
    ci = control_info(x)
    if ci is None:
        return None
    if ci['kind'] == 'jcc':
        return 2
    if 'target' in ci or ci['kind'] in ('rti', 'trap'):
        return ci['cycles'] or 1
    return ci['cycles'] or 2


def loop_body_start(prog, pc):
    """address of the first body word of the loop word at pc."""
    a, cyc = pc + 1, 0
    while cyc < LOOP_DELAY:
        cyc += word_cycles(prog[a])
        a += 1
    return a


def ctrl_text(x):
    op = x >> 24
    b1 = (x >> 16) & 0xFF
    lo = x & 0xFFFF
    if op == 0x3B:
        if b1 & 0xC0 == 0xC0:
            return 'TRAP  #(next word & $FFFF) ; b6r1 := pc, b6r3 := b6r2'
        if b1 & 0x80:
            return 'CALL.d  $%04x' % lo
        delayed = '' if b1 & 0x20 else '.d'
        if b1 & 0x40:
            return 'J%s%s  $%04x' % (CC_NAMES[b1 & 7], delayed, lo)
        return 'JMP%s  $%04x' % (delayed, lo)
    if 0x20 <= op <= 0x2F:                 # S21 loop-sweep: count word[27:16]
        return 'REP  #%d, end=$%04x' % (loop_count((x >> 16) & 0xFFF), lo)
    if 0x3C <= op <= 0x3F:                 # 3D-3F = 3C (S37 himaj-sweep)
        c = ctl_canon(b1)                  # S35 ctl-sweep: every b1 decodes
        alias = '' if c == b1 and op == 0x3C else '  ; =3C%02X' % c
        if c == 0xD8:
            sub, arg = (lo >> 8) & 0xF, lo & 0xFF     # ss[7:4] inert (S24)
            return {0: 'JMP.d  (P%d)' % (arg & 7),
                    1: 'J%s.d  (P%d)' % (CC_NAMES[(arg >> 3) & 7], arg & 7),
                    2: 'CALL.d (P%d)' % (arg & 7),
                    3: 'RTS.d', 4: 'RTI', 8: 'RTI.d',
                    5: 'BSET b6r2.%d' % (arg & 15),
                    6: 'BCLR b6r2.%d' % (arg & 15),
                    7: 'HALT'}.get(sub, 'CTL%x #$%02x  ; no effect' % (sub, arg)) + alias
        if c == 0xD0:
            return 'SP+=#%d' % s16(lo) + alias
        if c == 0x80:                      # S25 hostio p19/p20, S35 p8 any arg
            return 'IDLE' + alias
        if c < 0x40:                       # S35 p6/p7
            return 'SWI  #%d' % (lo & 7) + alias
        if c < 0x80:                       # S35 p4: wake returns to arg
            return 'IDLE  ->$%04x' % lo + alias
        if c <= 0xC7:
            return 'DO  r%d, end=$%04x' % (c & 7, lo) + alias
        return 'lea  P%d,(S%+d)' % (c & 7, s16(lo)) + alias   # C8-CF (S20, S35)
    if 0x30 <= op <= 0x33:                 # LDI cell=word[25:20], imm20
        cell = (x >> 20) & 0x3F
        imm = x & 0xFFFFF
        txt = '#%d' % (imm - 0x100000) if imm & 0x80000 else '#$%04x' % imm
        return 'LDI  %s, %s' % (ldi_cell_name(cell), txt)
    if op == 0x39:                         # P=1 IO / P=0 L (S34 op39-sweep)
        if b1 & 0x80:
            rn = 'R%d' % op39_reg(b1)
            name = IOREG.get(lo, 'IO:$%04x' % lo)
            return (('OUT  %s, %s' % (name, rn)) if b1 & 1
                    else ('IN   %s, %s' % (rn, name)))
        an = 'A%d' % op39_reg(b1)
        return (('ST   L:$%04x, %s' % (lo, an)) if b1 & 1
                else ('LD   %s, L:$%04x' % (an, lo)))
    if op == 0x38:
        half, rn = _bank_reg(b1)
        return (('ST   %s:$%04x, %s' % (half, lo, rn)) if b1 & 1
                else ('LD   %s, %s:$%04x' % (rn, half, lo)))
    if 0x34 <= op <= 0x37:
        if op == 0x37:
            name = IOREG.get(lo, 'IO:$%04x' % lo)
            return 'OUTI %s, #%d' % (name, b1 - 0x100 if b1 & 0x80 else b1)
        return 'STI  %s:$%04x, #%d' % ('XYL'[op - 0x34], lo,  # S22 sti-sweep
                                       b1 - 0x100 if b1 & 0x80 else b1)
    if op == 0x3A:
        if b1 & 0xC0 == 0x80:              # S23 abs-sweep p3: P := P + imm16
            k, j = (b1 >> 3) & 7, b1 & 7
            return 'lea  P%d,(P%d%+d)' % (k, j, s16(lo))
        if b1 & 0xC0 == 0xC0:              # S23 abs-sweep p3: A := sext(imm20)
            imm = x & 0xFFFFF
            return 'ldai A%d, #%d' % ((b1 >> 4) & 3,
                                      imm - 0x100000 if imm & 0x80000 else imm)
        half, rn = _bank_reg(b1)
        return (('ST   X:SP%+d, %s' % (s16(lo), rn)) if b1 & 1
                else 'LD   %s, X:SP%+d' % (rn, s16(lo)))
    return None


# ============================================================================
# whole-word decode / render
# ============================================================================

def decode(word):
    """32-bit word -> {'row', 'text', 'flow'} with flow for the walker:
    flow = ('call'|'jmp'|'jcc'|'ret', target, delayed) or None."""
    op = word >> 24
    if op < 0x20:                                   # S28 lowmaj-sweep
        return {'row': 'UNMAPPED', 'text': 'nop.u', 'flow': None}
    if op < 0x40:
        return {'row': row_of(op), 'text': ctrl_text(word) or
                '.word $%08x' % word, 'flow': _ctrl_flow(word)}
    b1 = (word >> 16) & 0xFF
    t = mac_text(op, b1, word) if op >= 0xC0 else alu_text(op, b1, word)
    mv = move_text(word & 0x7FFF)
    if op == 0xB5:                                  # pure move carrier, bits
        # 23:15 inert (all 512 values silicon-inert, S16)
        t = 'move' if mv else 'nop.m'
    elif row_of(op) == 'OPMOVE' and t == 'nop.m':   # op = m 7E9C (7F4E..)
        t = 'move' if mv else 'nop.m'
    elif row_of(op) == 'OPMOVE' and mv:             # two moves, in execution
        return {'row': 'OPMOVE', 'flow': None,      # order: the word's move
                'text': '%s -> %s' % (mv, t)}       # field, then the op
    return {'row': row_of(op), 'text': ('%-12s %s' % (t, mv)).rstrip(),
            'flow': None}


def _ctrl_flow(word):
    word = ctl_word(word)                          # 3D-3F = 3C (S37)
    op = word >> 24
    b1 = (word >> 16) & 0xFF
    lo = word & 0xFFFF
    if op == 0x3B:
        delayed = not (b1 & 0x20)
        if b1 & 0xC0 == 0xC0:                      # TRAP (S24)
            return ('trap', None, False)          # target = next word (S27)
        if b1 & 0x80:
            return ('call', lo, delayed)
        if b1 & 0x40:
            return ('jcc', lo, delayed)
        return ('jmp', lo, delayed)
    if 0x20 <= op <= 0x2F:
        return ('rep', lo, False)
    if op == 0x3C:
        b1 = ctl_canon(b1)                         # S35 aliases
        if b1 < 0x40:
            return ('swi', lo & 7, False)          # SWI #arg[2:0]
    if op == 0x3C and b1 == 0xD8:
        sub = (lo >> 8) & 0xF                      # ss[7:4] inert (S24)
        if sub in (3, 4, 8):
            return ('ret', None, sub != 4)         # RTS.d / RTI / RTI.d
        if sub == 0:
            return ('jmp', None, True)             # JMP.d (P[nn])
        if sub == 1:
            return ('jcc', None, True)             # J<cc>.d (P[nn]) (S24)
        if sub == 2:
            return ('call', None, True)            # CALL.d (P[nn])
        return None
    if op == 0x3C and 0xC0 <= b1 <= 0xC7:
        return ('do', lo, False)
    return None


# ============================================================================
# probe-program ENCODERS (silicon-proven forms only)
# ============================================================================

def sti_value(b1):
    """STI / OUTI constant: imm8 = word[23:16] sign-extended to 24 bits."""
    return (b1 | 0xFFFF00) if b1 & 0x80 else b1


def sti(space, imm8, addr):
    """STI (silicon S22 probes/spu/s22_sti-sweep, all 3 x 256 b1 values ★):
    space 'X' (34) X[a] := sext(imm8); 'Y' (35) Y[a] := sext(imm8);
    'L' (36) long store of the 48-bit sext(imm8): X[a] := sext(imm8),
    Y[a] := sign (0 / 0xFFFFFF).  addr = full 16 bits, each half follows its
    own space's extent; 1 cycle, no hazard; never reaches I/O."""
    assert -0x80 <= imm8 < 0x100
    return u32(((0x34 + 'XYL'.index(space)) << 24) | ((imm8 & 0xFF) << 16)
               | (addr & 0xFFFF))


def outi(ioaddr, imm8):
    """OUTI: IO[a] := sext(imm8) (memmodel p8, S22 sti-sweep p2: all 256)."""
    assert -0x80 <= imm8 < 0x100
    return u32((0x37 << 24) | ((imm8 & 0xFF) << 16) | (ioaddr & 0xFFFF))


def op38(b1, addr):
    """op38 absolute bank access: b1 = [7 half/Y][6:4 bank][3:1 reg][0 dir]
    (dir: 0 = LD into reg, 1 = ST from reg)."""
    return u32((0x38 << 24) | (b1 << 16) | (addr & 0xFFFF))


def op39(b1, ioaddr):
    """op39: b1 = [7 P][6:3 inert][2:1 reg][0 dir].  P=1: IN/OUT the I/O
    space (reg {R2,R3,R6,R7}); P=0: long LD/ST L:addr of A0-A3 (S34)."""
    return u32((0x39 << 24) | (b1 << 16) | (ioaddr & 0xFFFF))


def op3a(b1, off):
    """op3a, b1 < 0x80: SP-relative X access, b1 = [6:4 bank][3:1 reg]
    [0 dir], cell X[S + off] (16-bit wrap).  b1 >= 0x80 is NOT a Y-space
    form (S23 abs-sweep p3): 80-BF = lea_pp, C0-FF = ldai."""
    return u32((0x3A << 24) | (b1 << 16) | (off & 0xFFFF))


def lea_pp(k, j, imm):
    """3A 10kkkjjj imm16: P[k] := P[j] + imm16 (16-bit wrap)."""
    assert 0 <= k < 8 and 0 <= j < 8
    return u32(0x3A800000 | (k << 19) | (j << 16) | (imm & 0xFFFF))


def ldai(k, imm20):
    """3A 11kk iiii imm16: A[k] := sext(imm20), a lo-end accumulator
    immediate (lo = sext24(imm20), hi = ext = sign)."""
    assert 0 <= k < 4 and -0x80000 <= imm20 < 0x100000
    return u32(0x3AC00000 | (k << 20) | (imm20 & 0xFFFFF))


def execute_op3a_imm(word, st):
    """op3A with word bit 23 = 1 (execute_move state interface).  Silicon
    S23 probes/spu/s23_abs-sweep p3 (128 b1 x 3 random S/offsets; firmware ~750
    words, previously misread as 'Y-side stack' accesses):
      bit 22 = 0: P[word[21:19]] := P[word[18:16]] + imm16, 16-bit wrap
      bit 22 = 1: A[word[21:20]] := sext(word[19:0]) — lo = the 24-bit
                  sign extension, hi = ext = sign; b6r2 untouched."""
    assert word >> 24 == 0x3A and word & 0x800000, hex(word)
    if word & 0x400000:
        imm = word & 0xFFFFF
        v = imm - 0x100000 if imm & 0x80000 else imm
        st.acc((word >> 20) & 3, 0xFFFFFF if v < 0 else 0, v & 0xFFFFFF)
    else:
        k, j = (word >> 19) & 7, (word >> 16) & 7
        st.w(8 + k, (st.r(8 + j) + word) & 0xFFFF, False)


def op3cc8(k, imm):
    """3CC8+k: P[k] := S + imm16 (16-bit wrap), k = 0..7 (4-7 S35 p1)."""
    assert 0 <= k < 8
    return u32(0x3CC80000 | (k << 16) | (imm & 0xFFFF))


def execute_ctl_lea(word, st):
    """3CC8-3CCF / 3CE8-3CEF (execute_move interface): P[b1 & 7] := S +
    imm16, 16-bit wrap; nothing else changes.  Silicon S20 probes/spu/s20_op-sweep
    p_ctl (k 0-3), S35 probes/spu/s35_ctl-sweep p1 (CC-CF, E8-EF; 384/384)."""
    k = (word >> 16) & 7
    word = ctl_word(word)
    assert word >> 24 == 0x3C and ctl_class((word >> 16) & 0xFF) == 'lea', hex(word)
    st.w(8 + k, (st.r(47) + (word & 0xFFFF)) & 0xFFFF, False)


def op3cd0(imm):
    """SP += imm16 (cells)."""
    assert -0x8000 <= imm < 0x10000
    return u32((0x3C << 24) | (0xD0 << 16) | (imm & 0xFFFF))


def op3cd8(sub, arg=0):
    """3C D8 control: 1 = J<cc>.d (P), 2 = ireg-CALL, 3 = RTS.d, 4 = RTI,
    5/6 = BSET/BCLR b6r2.(arg & 15), 7 = HALT (docs/spu/isa.md §2.2)."""
    return u32((0x3C << 24) | (0xD8 << 16) | ((sub << 8) | arg))


def LD_X(reg, addr):
    return op38(reg << 1, addr)


def ST_X(addr, reg):
    return op38((reg << 1) | 1, addr)


def LD_SP(reg, off):
    return op3a(reg << 1, off)


def ST_SP(off, reg):
    return op3a((reg << 1) | 1, off)


def bank_st(bank, reg, addr):
    """ST X:<addr> <- bank reg — the file-dump primitive (cell = addr)."""
    return op38((bank << 4) | (reg << 1) | 1, addr)


def bank_dump(banks=8, base=DUMP_BASE):
    """full op38 ST dump of bank registers to X:base + b*8 + n."""
    return [bank_st(b, n, base + b * 8 + n)
            for b in range(banks) for n in range(REGS)]


def acc_ld(sel_lo=(False,)*4, sel_hi=(False,)*4):
    """accumulator seed preamble: lo cells via b1 0x68+2k (b6r4-7),
    hi via 0x70+2k (b7r0-3 = R0-3)."""
    out = []
    for k in range(4):
        if sel_lo[k]:
            out.append(op38(0x68 + 2 * k, ACC_LO_BASE + k))
    for k in range(4):
        if sel_hi[k]:
            out.append(op38(0x70 + 2 * k, ACC_HI_BASE + k))
    return out


ACC_FULL = dict(sel_lo=(True,)*4, sel_hi=(True,)*4)


def ldi(bank, reg, val):
    """LDI cell <- imm20: [31:26 001100][25:23 bank][22:20 reg][19:0 imm]
    (majors 0x30-0x33; silicon ldi-bank rounds 1-2, all 8 banks).  The
    cell keeps its own width (see ldi_cell_width / docs/spu/isa.md §3.1)."""
    return u32((0x30 << 24) | ((bank & 7) << 23) | ((reg & 7) << 20)
               | (val & 0xFFFFF))


def ldi_cell_width(cell):
    """(bits, signed) a cell keeps after LDI (silicon ldi-bank r1-r3).
    Banks: b0 R 24s, b1 P 16u, b2 16s, b3r0-3 B-pointers 16u / b3r4-7 16s,
    b4 + b5r0-3 15u, b5r4-7 = S 16u (S23 abs-sweep p3: LDI S = 0xd99c
    keeps bit 15), b6r0-3 16u / b6r4-7 A.lo 24,
    b7r0-3 = R0-3 24s / b7r4-7 A.ext 8s.  op38 / op3A loads apply the
    same widths (S23 abs-sweep p1/p3, all 64 cells x random 24-bit data)."""
    b, r = cell >> 3, cell & 7
    hi = r >= 4
    return {0: (24, True), 1: (16, False), 2: (16, True), 3: (16, hi),
            4: (15, False), 5: (16 if hi else 15, False),
            6: (24 if hi else 16, False), 7: (8 if hi else 24, True)}[b]


def ldi_cell_value(cell, imm20):
    """24-bit value the cell reads back after LDI cell, #imm20.
    LDI to R0-R3 (b0r0-3 / b7r0-3) additionally loads the whole
    accumulator: A.lo := 0, A.ext := sign (ldi-bank r2/r3)."""
    v = (imm20 & 0xFFFFF) - (0x100000 if imm20 & 0x80000 else 0)
    bits, signed = ldi_cell_width(cell)
    v &= (1 << bits) - 1
    if signed and v >> (bits - 1):
        v -= 1 << bits
    return v & 0xFFFFFF


def ldi_R(idx, val):
    """LDI R[idx] (= b0r idx) <- val."""
    return ldi(0, idx, val)


def ldi_P(idx, val):
    """LDI P[idx] (= b1r idx) <- val (P cells are 16-bit)."""
    return ldi(1, idx, val)


def alu(major, dst, src, op2=0, pmove=NO_MOVE):
    """ALU3 word: [dst 23:21][src 20:18][op2 17:15] | move[14:0]."""
    return u32((major << 24) | (dst << 21) | (src << 18) | (op2 << 15)
               | (pmove & 0x7FFF))


def mac(major, minor, pmove=NO_MOVE):
    """MAC word: [29:28 class][27:24 nibble]|[minor H:L] | move[14:0]."""
    return u32((major << 24) | (minor << 16) | (pmove & 0xFFFF))


def srset(bit):
    """3C D8 05nn: BSET b6r2.(nn & 15) — sets ONE bit, nn is its number,
    not a mask (docs/spu/isa.md §2.2; firmware 0502 = interrupt enable)."""
    return op3cd8(5, bit)


def srclr(bit):
    """3C D8 06nn: BCLR b6r2.(nn & 15) — clears ONE bit (firmware 0602 =
    interrupt disable, 0604 = clear N before div24)."""
    return op3cd8(6, bit)


def JMP(t):
    """JMP, non-delayed; t = absolute word address (t may == own index:
    the self-loop form is REQUIRED — never JMP+1 into stale PRAM)."""
    return u32((0x3B << 24) | (0x20 << 16) | (t & 0xFFFF))


def J(cc, t, delayed=False):
    """conditional branch; cc = b1[2:0] on b6r2 (CC_NAMES: nv al eq ne lt ge
    le gt — S17 branch-sweep).  Jcc.d = 2 delay cycles when taken."""
    return u32((0x3B << 24) | ((0x40 | (0 if delayed else 0x20) | (cc & 0xF))
                               << 16) | (t & 0xFFFF))


def CALL(t, delayed=True):
    """CALL: b6r0 := pc + 2, always 1 delay slot (b1 bit5 inert, S17)."""
    return u32((0x3B << 24) | ((0x80 | (0x20 if not delayed else 0)) << 16)
               | (t & 0xFFFF))


def REP(count, end):
    """REP #count, end (majors 20-2F): count = word[27:16] (12 bits, 4096
    encodes as 0), end = address of the last body word (S21 loop-sweep)."""
    return u32((0x20 << 24) | ((count & 0xFFF) << 16) | (end & 0xFFFF))


def DO(r, end):
    """DO rK, end (3CC0+k): count = R[k] & 0xFFF (0 = 4096) read at the DO."""
    return u32((0x3C << 24) | ((0xC0 | (r & 7)) << 16) | (end & 0xFFFF))


WARMUP_LOADS = 4


def seeds(*regs, base=SEED_BASE):
    """LD b0r{reg} <- X:base+reg for each reg (bank0 seed pattern)."""
    return [LD_X(r, base + r) for r in regs]


def warmup():
    """the conventional 4-load preamble.  Its first word (38000000) has
    low16 = 0, and that is what matters: core release sets PC := PRAM[0]
    & 0xFFFF (S44 probes/spu/s44_first-load, spu/isa.md §2.2f).  The S2 'first ~2 X
    loads = garbage' rule is retracted: no load is wrong."""
    return [LD_X(0, 0x000 + k) for k in range(WARMUP_LOADS)]


def finish(prog, tail_extra=8):
    """append JMP(self) + self-loop pad; pack big-endian.  The JMP must
    target its OWN index — overshooting must land on padded self-JMPs."""
    n = len(prog)
    tail = [JMP(n)] + [JMP(n + 1 + k) for k in range(tail_extra)]
    return b''.join(struct.pack('>I', u32(w)) for w in prog + tail)


def frame_canaries(reg=1):
    """op3a STs of reg's value into cells 2/3/4 — a hidden store-class or
    pmove write clobbers them (block-B lesson)."""
    return [ST_SP(2, reg), ST_SP(3, reg), ST_SP(4, reg)]


def probe_frame(words, seed_regs=range(8), ptr_base=None, acc=False,
                extra=()):
    """standard probe program skeleton:
    warmup + bank0 seeds + bank2 primes + [acc seed] + [P pointers]
    + canaries + extra + WORDS UNDER TEST + full 64-cell bank dump.
    Plant host-side memory BEFORE runprog (boot never reloads RAM)."""
    prog = warmup()
    prog += seeds(*seed_regs)
    prog += [op38(0x20 | (n << 1), PRIME_BASE + n) for n in range(REGS)]
    if acc:
        prog += acc_ld(**ACC_FULL)
    if ptr_base is not None:
        prog += [ldi_P(k, ptr_base + k) for k in range(REGS)]
    prog += frame_canaries()
    prog += list(extra)
    prog += list(words)
    prog += bank_dump()
    return finish(prog)


# known probe anchors --------------------------------------------------------
AND_CTL = 0xA8507E9C       # AND dst=2 src=4 op2=0 -> R2 = R4&R0


# ============================================================================
# decode coverage — how completely a word decodes against these tables
# ============================================================================

FULL, PARTIAL, UNKNOWN = 2, 1, 0


def _move_status(m, alu):
    return PARTIAL if '?' in move_text(m, alu=alu) else FULL


def decode_status(word):
    """How completely does `word` decode against the encoding tables?

    Returns (status, note) with one of the int constants FULL (2),
    PARTIAL (1), UNKNOWN (0):
      FULL     op semantics + move field both decoded (silicon)
      PARTIAL  row/major known but a semantic corner is open (rendered '?')
      UNKNOWN  row or major with no decode at all
    """
    word = ctl_word(word)            # S37 himaj-sweep: 3D-3F = 3C aliases
    op = word >> 24
    minor = (word >> 16) & 0xFF
    lo = word & 0xFFFF

    def combine(op_s, mv_s, note):
        s = min(op_s, mv_s)
        if s < op_s:                     # the open corner is the move field
            note = 'move field of ' + note
        return (s, note)

    if op < 0x20:          # S28 lowmaj-sweep: unmapped = 1-cycle no-op
        return combine(FULL, FULL, 'unmapped major (no-op)')
    if op < 0x40:
        if 0x30 <= op <= 0x33:                             # LDI
            return combine(FULL, FULL, 'LDI')
        if op in (0x38, 0x3A):                             # op38 / op3A
            return combine(FULL, FULL, 'mem access')
        if op == 0x39:                                     # S34 op39-sweep
            return combine(FULL, FULL, 'op39 IO / L access')
        if op == 0x3B:                                     # S17 branch-sweep
            if (minor & 0xC0) == 0xC0:                     # S24 jump-sweep p9
                return combine(FULL, FULL, 'TRAP')
            return combine(FULL, FULL, 'branch / CALL')
        if 0x20 <= op <= 0x2F:                             # S21 loop-sweep
            return combine(FULL, FULL, 'REP hardware loop')
        if op == 0x3C:                                     # S35 ctl-sweep:
            minor = ctl_canon(minor)                       # every b1 decodes
            if minor == 0xD0:
                return combine(FULL, FULL, 'SP+=')
            if minor == 0xD8:
                sub = (lo >> 8) & 0xF                      # S24: ss[7:4] inert
                if sub == 7:      # S25 hostio p19/p24: only a core reset ends it
                    return combine(FULL, FULL, '3CD8 HALT')
                return combine(FULL, FULL, '3CD8 sub%x' % sub)  # S17 + S24
            if 0xC0 <= minor <= 0xC7:                      # S21 loop-sweep
                return combine(FULL, FULL, 'DO hardware loop')
            if 0xC8 <= minor <= 0xCF:                      # S20 p_ctl, S35 p1
                return combine(FULL, FULL, 'lea P,(S+imm16)')
            if minor == 0x80:     # S25 hostio p19/p20; S35 p8: any arg
                return combine(FULL, FULL, 'IDLE')
            if minor < 0x40:                               # S35 p6/p7
                return combine(FULL, FULL, 'SWI #arg[2:0]')
            return combine(FULL, FULL, 'IDLE -> arg')      # 40-7F, S35 p4
        if op == 0x37:                                     # memmodel p8
            return combine(FULL, FULL, 'OUTI (IO := sext imm8)')
        if 0x34 <= op <= 0x36:                             # S22 sti-sweep
            return combine(FULL, FULL, 'STI (X/Y/L := sext imm8)')
        return combine(UNKNOWN, UNKNOWN, 'op%02x' % op)

    row = row_of(op)
    mv_s = _move_status(lo, bit15_is_operand(op))
    if op in ALU_MAJORS:                 # ALU3 / ACCI / IMM rows (S16 sweep)
        return combine(FULL, mv_s, ALU_OPS[op][0])
    if row == 'MAC':                     # S18 mac-sweep: all 32 768 values
        return combine(FULL, mv_s, 'mac')
    if row == 'OPMOVE':                  # S19 store-sweep + S20 op-sweep
        return combine(FULL, mv_s, 'op-slot move')
    if row == 'MOVE':                    # B5: bits 23:15 inert (S16)
        return combine(FULL, mv_s, 'B5 move carrier')
    return combine(UNKNOWN, UNKNOWN, row)


