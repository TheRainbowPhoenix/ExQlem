#!/usr/bin/env python3
"""In-memory DSP emulator for the silicon-verified ISA subset.

Built on tools/isa.py (single encoding source of truth).  Only
silicon-proven semantics are implemented; everything else lands in the
`unknowns` counter instead of guessing (trust hierarchy: never emulate
a guess).  Provisional by design — a differential-testing tool, not
ground truth.

Implemented (silicon):
  - control flow (S17 probes/branch-sweep, S24 probes/jump-sweep: TRAP,
    HALT, J<cc>.d (P), RTI flag restore, slot-1 b6r2.2 cancel;
    isa.control_info / isa.slot_cancels): 3B JMP/
    Jcc (cc = b1[2:0] on b6r2 via isa.alu_cond) / CALL (b6r0 := link),
    3CD8 00/02 jump/call via P[nn], 03 RTS via b6r0, 04/08 RTI via b6r1,
    05/06 BSET/BCLR b6r2 bit; delay slots counted in cycles
    (isa.word_cycles: majors 40-7F = 2); 3CD0 SP+=, 3CC8-CB lea Pk,(S+imm16),
    IDLE
  - hardware loops REP (20-2F) / DO (3CC0+k) (S21 probes/loop-sweep,
    isa.loop_info / loop_cycle / branch_shadow): 12-bit count (0 = 4096),
    2 delay cycles run once, body through `end` inclusive; S33 p20-p26:
    a current-loop register + 3-deep save stack (lost young loops, dead
    levels, restores, loop words in each other's delay), the current end
    checked on every FETCH (squashed fetches included; a loop refetch
    beats a branch redirect on the same fetch).
    run() is a fetch stream: one entry per cycle, branch shadows squashed
    (non-delayed) or executed (delay slots)
  - the 64-cell file with the accumulator overlay (A.ext = b7r4-7,
    A.hi = R0-3 = b7r0-3, A.lo = b6r4-7; P = bank1, B-pointers = b3r0-3);
    op38 LD/ST (per-cell load width; R0-3 = acc load, b7r0-3 = hi only),
    op3A b1<0x80 X[S+off] (ST via the bank0 port), op3A b1>=0x80 =
    lea Pk,(Pj+imm16) / ldai A,#imm20 (S23 abs-sweep), LDI 30-33 (any
    cell, per-cell width)
  - ALU rows 80-BF (minus B5): every major via isa.execute_alu (S16
    probes/alu-sweep, silicon-final); A0/A1/A8/A9/AA/AC/AD results set
    the branch-tested Z (shift-class results do not)
  - OPMOVE row 40-7F (S19 probes/store-sweep + S20 probes/op-sweep,
    silicon-final): the op is a second move field m = word[29:15]
    (isa.execute_opmove) that runs AFTER the
    word's own move field has committed (it sees the move's results)
  - MAC rows C0-FF: every word via isa.execute_mac (S18 probes/mac-sweep,
    silicon-final; signed/mixed/unsigned-49 products, pre-adder, acc-ops,
    E pair-op = ALU op on the accumulators)
  - move field: all 32768 values via isa.execute_move (silicon-final,
    probes/mv-sweep); op + move of one word via isa.execute_word: the
    silicon op/move collision policy (S27 probes/isa-residue p27: ALU
    cells OR, b6r2 = move, MAC products accumulate onto the post-move
    accumulator and win); register reads of R0-3 and long stores go
    through isa.read_reg / read_long (bank0 view, S19); MAC products land
    in the NEXT word's cycle (isa.execute_word pend / land_products, S27
    probes/isa-residue: pair-port sharing, stealing products, control-word
    and B5 followers read stale and OR) - self.mpend carries them

  - op38 LD into R0-3 = accumulator load; op38 ST from R0-3 = the
    b6r2-rounded/saturated bank0 view (isa.bank0_view, S16)
  - op38 P=1 = Y space; op39 (P=1 I/O space dict / P=0 Y space, 2-bit
    register field isa.op39_reg); OUTI (memmodel 2026-10-15); STI 34/35/36
    = X / Y / long := sext(imm8) (S22 sti-sweep)

Not modeled (unknowns): interrupts/events, DMA, I/O register side
effects (the X/Y extents incl. the X-bus latch ARE modeled, S27 p36),
a branch inside another branch's delay slots ('ctrl-in-slot'), an end
match with count > 1 on a loop save that fills or overflows the loop
stack ('loop-full-collision', isa.md §2.3), and every '?' in isa.py.  (S33: the steal flags of isa.md §5.5a are modelled
by isa.execute_word; non-delayed RTI's shadow = 1, isa.branch_shadow.)
"""
import os
import struct
import sys
from collections import Counter

import isa

MASK24 = (1 << 24) - 1
MASK72 = (1 << 72) - 1


def s24(v):
    v &= MASK24
    return v - (1 << 24) if v & 0x800000 else v


class DSP:
    def __init__(self, prog, xdata=None, ydata=None):
        if isinstance(prog, (bytes, bytearray)):
            prog = list(struct.unpack('>%dI' % (len(prog) // 4), prog))
        self.prog = list(prog)
        self.x = dict(xdata or {})
        self.y = dict(ydata or {})
        self.io = {}                    # I/O space (op39 P=1 / OUTI)
        self.bank = [[0] * 8 for _ in range(8)]   # 64 cells, zero-ified
        self.acc = [0] * 4                        # 72-bit A0..A3
        self.P = self.bank[1]                     # pointer file = bank1
        self.b3r = self.bank[3]                   # B-pointers = b3r0-3
        self.unknowns = Counter()
        self.mem_reads = []
        self.mem_writes = []
        self.steps = 0
        self.loops = []                 # save stack + current loop (isa.loop_cycle)
        self.loop_issued = []           # loop words not yet pushed (isa.loop_new)
        self.hazards = []               # (kind, pc): outside the regular model
        self.mpend = []                 # MAC products landing next cycle (S27)
        self.xlatch = 0                 # X-bus load latch (S27 p36)
        self.ufwd = None                # unmapped-X store forward (S14 §1c)
        self._wrec = None               # cell writes of the current ctrl word

    # ---- register file with the acc overlay ------------------------------
    def _cell(self, b, r):
        # A.hi = R0-3 (bank0, dual-mapped with b7r0-3); A.lo = b6r4-7;
        # A.ext = b7r4-7 (sign-extension cells)
        if b == 7 and r < 4:
            b = 0
        if b == 0 and r < 4:
            return (self.acc[r] >> 24) & MASK24
        if b == 6 and r >= 4:
            return self.acc[r - 4] & MASK24
        if b == 7 and r >= 4:
            return (self.acc[r - 4] >> 48) & MASK24
        return self.bank[b][r]

    def _read_port(self, b, r):
        """op38 ST source: bank0 r0-3 = the rounded/saturated A view
        (isa.bank0_view, b6r2 modes); every other cell reads raw."""
        if b == 0 and r < 4:
            a = self.acc[r]
            return isa.bank0_view((a >> 24) & MASK24, a & MASK24,
                                  (a >> 48) & 0xFF, self.bank[6][2])
        return self._cell(b, r)

    def file_set(self, b, r, v):
        v &= MASK24
        if self._wrec is not None:      # control-word writes (MAC stage 2)
            self._wrec[56 + r if b in (0, 7) and r < 4 else 8 * b + r] = v
        if b == 5 and r >= 4:                 # S = b5r4-7: one shared cell
            self.SP = v
            return
        if b == 7 and r < 4:
            b = 0
        if b == 0 and r < 4:
            self.acc[r] = (self.acc[r] & ~(MASK24 << 24)) | (v << 24)
            self.bank[0][r] = v
        elif b == 6 and r >= 4:
            self.acc[r - 4] = (self.acc[r - 4] & ~MASK24) | v
            self.bank[6][r] = v
        elif b == 7 and r >= 4:
            self.acc[r - 4] = (self.acc[r - 4] & ((1 << 48) - 1)) | (v << 48)
            self.bank[7][r] = v
        else:
            self.bank[b][r] = v

    # the system stack pointer IS the move field's S = b5r4-7 (one shared
    # 16-bit cell; silicon p_sp: 3CD0 and op3A use it, S2 does not exist)
    @property
    def SP(self):
        return self.bank[5][7] & 0xFFFF

    @SP.setter
    def SP(self, v):
        for rr in range(4, 8):
            self.bank[5][rr] = v & 0xFFFF

    def Rw(self, k):
        return self._cell(0, k & 7)

    def Rw_set(self, k, v):
        self.file_set(0, k & 7, v)

    # ---- memory ----------------------------------------------------------
    # silicon extents (memmodel S14, S27 p36): X RAM 0-0xDFFF, Y RAM
    # 0-0x3FFF; an X load beyond returns the X-bus latch = the last value
    # loaded from X RAM (stores, Y loads and unmapped stores leave it),
    # a Y load beyond returns Y[0x3FFF]; stores beyond are dropped.
    X_END, Y_END = 0xE000, 0x4000

    def mem(self, space, a):
        self.mem_reads.append((space, a))
        a &= 0xFFFF
        if space == 'Y':
            return self.y.get(a if a < self.Y_END else self.Y_END - 1, 0)
        if a >= self.X_END:
            f = self.ufwd                   # unmapped store -> next-word load
            if f and f[0] == a and self.steps - f[2] <= 1:   # forwards (§1c)
                return f[1]
            return self.xlatch
        v = self.x.get(a, 0)
        self.xlatch = v
        return v

    def wmem(self, space, a, v):
        a &= 0xFFFF
        if space == 'X' and a >= self.X_END:
            self.ufwd = (a, v & MASK24, self.steps)       # memory-and-io §1c
            return
        if space == 'Y' and a >= self.Y_END:
            return
        {'X': self.x, 'Y': self.y, 'IO': self.io}[space][a] = v & MASK24
        self.mem_writes.append((space, a, v & MASK24))

    def ior(self, a):
        self.mem_reads.append(('IO', a))
        return self.io.get(a, 0)

    # ---- named-register helpers -----------------------------------------
    def _rd(self, name):
        if name.startswith('r'):
            k = int(name[1:])
            if k > 7:
                self.unknowns['rd-oob'] += 1
                return 0
            return self.Rw(k)
        if name.endswith('lo') and name[0] == 'a':
            return self.acc[int(name[1:-2])] & MASK24
        if name.startswith('b3r'):
            return self.bank[3][int(name[3:])]
        if name.startswith('P'):
            return self.P[int(name[1:])]
        self.unknowns['rd:%s' % name] += 1
        return 0

    def _wr(self, name, v):
        v &= MASK24
        if name.startswith('r'):
            k = int(name[1:])
            if k > 7:
                self.unknowns['wr-oob'] += 1
                return
            self.Rw_set(k, v)
        elif name.endswith('lo') and name[0] == 'a':
            self.file_set(6, 4 + int(name[1:-2]), v)
        elif name.startswith('b3r'):
            self.bank[3][int(name[3:])] = v
        elif name.startswith('P'):
            self.P[int(name[1:])] = v & 0xFFFF
        else:
            self.unknowns['wr:%s' % name] += 1

    # ---- cell writes (isa.execute_word / execute_move state interface) ---

    def _w_cell(self, c, v, acc):
        b, r = c >> 3, c & 7
        if acc and (c < 4 or 56 <= c < 60):
            k = c & 3
            self.acc[k] = (s24(v) << 24) & MASK72      # hi=v, lo=0, ext=sign
            self.bank[0][k] = v & MASK24
            if self._wrec is not None:
                self._wrec.update({56 + k: v & MASK24, 52 + k: 0,
                                   60 + k: MASK24 if v & 0x800000 else 0})
            return
        if 44 <= c < 48:                               # S: one 16-bit cell
            for rr in range(4, 8):
                self.bank[5][rr] = v & 0xFFFF
            if self._wrec is not None:
                self._wrec[47] = v & 0xFFFF
            return
        bits, signed = isa.ldi_cell_width(c)
        v &= (1 << bits) - 1
        if signed and v >> (bits - 1):
            v |= MASK24 ^ ((1 << bits) - 1)
        self.file_set(b, r, v)

    # ---- MAC rows C0-FF (isa.execute_mac = silicon-final S18) ---------------
    def exec_mac(self, word):
        isa.execute_mac(word, self._Cells(self))

    # ---- ALU rows 80-BF (isa.execute_alu = silicon-final S16) -------------
    class _Cells:
        """execute_alu state adapter (direct cell reads/writes)."""
        def __init__(self, dsp):
            self.d = dsp

        def r(self, c):
            return self.d._cell(c >> 3, c & 7)

        def w(self, c, v, acc):
            self.d._w_cell(c, v, acc)

        def acc(self, k, hi, lo):
            self.d.file_set(7,k,hi)
            self.d.file_set(6,4+k,lo)
            self.d.file_set(7,4+k,MASK24 if hi & 0x800000 else 0)

        def mem(self, sp, a):
            return self.d.ior(a) if sp == 'IO' else self.d.mem(sp, a)

        def wmem(self, sp, a, v):
            self.d.wmem(sp, a, v)

    # the branch-tested Z: arithmetic/logic results set it, shift-class
    # results do not (a4z/a5z_j5); other writers unprobed -> untouched

    def exec_alu(self, word):
        isa.execute_alu(word, self._Cells(self))

    def exec_data_word(self, pc):
        """one data word (major >= 0x40): op + move field through
        isa.execute_word (op/move collision policy + the MAC stage-2
        pipeline: this word's products land in the next word's cycle, S27)."""
        word = self.prog[pc]
        if (word >> 24) < 0x40:
            self.unknowns['op%02x' % (word >> 24)] += 1
            return
        hz = []
        self.mpend = isa.execute_word(word, self._Cells(self), self.mpend, hz)
        for h in hz:
            self.unknowns['mac-' + h] += 1
            self.hazards.append(('mac-' + h, pc))

    def land_mac(self, ctrl=None):
        """land pending MAC products during a non-data cycle; ctrl = a
        control-row word executing in that cycle (stale reads, its register
        writes OR with the products, S27 p_ctlf)."""
        if not self.mpend:
            return ctrl() if ctrl else None
        cells = self._Cells(self)
        prod = isa.land_cells(cells, self.mpend)        # pre-word base
        self.mpend = []
        self._wrec = {}
        try:
            r = ctrl() if ctrl else None
        finally:
            written, self._wrec = self._wrec, None
        isa.commit_cells(cells, isa.or_merge(prod, written))
        return r

    # ---- one control-row word (op < 0x40) -------------------------------
    def exec_ctrl(self, pc):
        """execute a control-row word; returns None, ('branch', target,
        shadow, delayed), ('loop', record) or ('halt', reason)."""
        word = isa.ctl_word(self.prog[pc])
        op = word >> 24
        b1 = (word >> 16) & 0xFF
        if op == 0x3C: b1 = isa.ctl_canon(b1)
        lo = word & 0xFFFF
        if op == 0x38:
            b, r, dir_ = (b1 >> 4) & 7, (b1 >> 1) & 7, b1 & 1
            sp = 'Y' if b1 & 0x80 else 'X'  # P = X/Y space (memmodel)
            if dir_:
                self.wmem(sp, lo, self._read_port(b, r))
            else:                           # R0-3: acc load; b7r0-3: hi
                if self.ufwd and self.steps - self.ufwd[2] == 1:
                    self.ufwd = (self.ufwd[0], self.ufwd[1], self.steps)
                c = 8 * b + r               # only; else per-cell width
                self._w_cell(c, self.mem(sp, lo), c < 4)          # (S23)
        elif op == 0x3A:
            off = isa.s16(lo)
            b, r, dir_ = (b1 >> 4) & 7, (b1 >> 1) & 7, b1 & 1
            if b1 & 0x80:                   # lea Pk,(Pj+imm) / ldai (S23)
                isa.execute_op3a_imm(word, self._Cells(self))
            elif dir_:
                self.wmem('X', (self.SP + off) & 0xFFFF,
                          self._read_port(b, r))     # bank0 port (S23)
            else:
                self._w_cell(8 * b + r,
                             self.mem('X', (self.SP + off) & 0xFFFF),
                             8 * b + r < 4)
        elif 0x30 <= op <= 0x33:            # LDI cell=word[25:20]
            cell = (word >> 20) & 0x3F
            b, r = cell >> 3, cell & 7
            v = isa.ldi_cell_value(cell, word)
            if b == 0 and r < 4:            # R0-3: acc load (lo := 0, ext :=
                self._w_cell(cell, v, True)  # sign); b7r0-3 = A.hi only (S27)
            else:
                self.file_set(b, r, v)
        elif op == 0x39:                    # S34: I/O or long Y:X
            r = isa.op39_reg(b1)
            if b1 & 0x80:
                if b1 & 1:
                    self.wmem('IO', lo, self._read_port(0,r))
                else:
                    self._w_cell(r,self.ior(lo),r<4)
            elif b1 & 1:
                hi, low = isa.read_long(self._Cells(self),r)
                self.wmem('Y',lo,hi);self.wmem('X',lo,low)
            else:
                self._Cells(self).acc(r,self.mem('Y',lo),self.mem('X',lo))
        elif op == 0x37:                    # OUTI: IO := sext(imm8)
            self.wmem('IO', lo, b1 | (0xFFFF00 if b1 & 0x80 else 0))
        elif 0x34 <= op <= 0x36:            # STI (S22 sti-sweep): sext(imm8)
            v = isa.sti_value(b1)           # 34 X, 35 Y, 36 long (X lo, Y sign)
            if op != 0x35:
                self.wmem('X', lo, v)
            if op != 0x34:
                self.wmem('Y', lo, v if op == 0x35 else
                          (0xFFFFFF if b1 & 0x80 else 0))
        elif op == 0x3B or (op == 0x3C and isa.control_info(word)):
            ci = isa.control_info(word)
            if ci['kind'] == 'halt':            # 3CD8 x7 (S24 p5)
                return ('halt', 'halt')
            if ci['kind'] == 'trap':            # 3B C0-FF (S24 p9, S27)
                self.loops.clear()              # S27 p18g/p18h: TRAP clears
                self.loop_issued.clear()        # the whole loop stack
                self.bank[6][1] = pc & 0xFFFF
                self.bank[6][3] = self.bank[6][2]
                self.bank[6][2] &= ~(1 << isa.IE_BIT)
            if ci['kind'] == 'swi':
                self.bank[6][1] = (pc+1)&0xffff
                self.bank[6][3] = self.bank[6][2]
                self.bank[6][2] &= ~(1 << isa.IE_BIT)
            if ci['kind'] == 'rti':             # RTI restores b6r2 (S24 p6)
                self.bank[6][2] = self.bank[6][3]
            if ci['cond'] is not None and not isa.alu_cond(
                    self.bank[6][2], ci['cond']):
                return None
            if ci.get('via') == 'next':          # TRAP #addr16 (S27)
                tgt = isa.trap_target(self.prog[pc + 1])
            else:
                tgt = (ci['target'] if 'target' in ci
                       else self.bank[ci['via'] >> 3][ci['via'] & 7] & 0xFFFF)
            if ci['link'] is not None:
                nxt = self.prog[pc + 1] if pc + 1 < len(self.prog) else 0
                self.bank[6][0] = (pc + isa.call_link(ci, nxt)) & 0xFFFF
            return ('branch', tgt, isa.branch_shadow(word), ci['cycles'] > 0)
        elif isa.loop_info(word):               # REP / DO (S21 loop-sweep)
            li = isa.loop_info(word)
            n = (li['count'] if li['kind'] == 'rep'
                 else isa.loop_count(self._cell(0, li['reg'])))
            return ('loop', n)
        elif op == 0x3C:
            if b1 == 0xD0:
                self.SP = (self.SP + isa.s16(lo)) & 0xFFFF
            elif 0xC8 <= b1 <= 0xCF:            # lea Pk,(S+imm16) (S20)
                isa.execute_ctl_lea(word, self._Cells(self))
            elif b1 == 0xD8:
                sub, nn = (lo >> 8) & 0xF, lo & 0xFF   # ss[7:4] inert (S24)
                if sub in (5, 6):               # BSET / BCLR b6r2 bit nn&15
                    bit = 1 << (nn & 15)
                    f = self.bank[6][2]
                    self.bank[6][2] = f | bit if sub == 5 else f & ~bit
                else: pass # S35 inert aliases
            elif b1 == 0x80:
                return ('halt', 'idle')
            elif 0x40 <= b1 < 0x80:
                self.bank[6][1]=lo
                return ('halt','idle')
            else:
                self.unknowns['ctl:%02x' % b1] += 1
        elif op < 0x20:                          # unmapped = 1-cycle no-op
            pass                                 # (S28 lowmaj-sweep)
        else:
            self.unknowns['op%02x' % op] += 1
        return None

    # ---- main interpreter: the fetch stream (S21 loop-sweep) -------------
    # One stream entry per fetched word, indexed in cycles (isa.word_cycles).
    # The loop unit sees every fetch, squashed ones included (isa.loop_cycle);
    # a taken branch at entry i redirects entry i + shadow + 1 unless the
    # loop unit redirected that same fetch (the loop wins, the branch is
    # lost); non-delayed branches squash their shadow, delayed ones run it
    # (= the delay slots).  Without loops near branches this is exactly the
    # S17 delay-slot semantics.
    def run(self, pc=0, maxsteps=100000):
        f, i = pc, 0
        pend = {}                       # cycle index -> branch target
        squash_to = -1                  # entries <= this are squashed
        slot_to = -1                    # entries <= this are delay slots
        last_br = None                  # (cycle, word, pend key) of last branch
        while self.steps < maxsteps:
            self.steps += 1
            if f >= len(self.prog):
                self.land_mac()
                return 'oob', f
            a = f
            word = self.prog[a]
            ncyc = isa.word_cycles(word)
            nxt_i = i + ncyc
            redir, hz = isa.loop_cycle(self.loops, self.loop_issued, a, i, ncyc)
            for h in hz:
                self.unknowns[h] += 1
                self.hazards.append((h, a))
            nxt = a + 1 if redir is None else redir
            due = sorted(k for k in pend if k <= nxt_i)
            if due:
                k = due[0]
                t = pend.pop(k)
                if redir is None or k > i + 1:  # loop refetch due at i + 1
                    if redir is not None:
                        self.unknowns['branch-vs-2cycle-end'] += 1
                        self.hazards.append(('branch-vs-2cycle-end', a))
                    nxt = t
            if (i > squash_to and last_br and i == last_br[0] + 1
                    and isa.slot_cancels(last_br[1], word)
                    and last_br[2] in pend):     # S24 p7/p8: BSET/BCLR
                del pend[last_br[2]]             # b6r2.2 in slot 1 cancels
            if i <= squash_to:
                self.land_mac()                 # squashed slot: products land
            if i > squash_to:
                if word >> 24 >= 0x40:
                    self.exec_data_word(a)
                else:
                    r = self.land_mac(lambda: self.exec_ctrl(a))
                    if r and r[0] == 'halt':
                        self.land_mac()
                        return r[1], a
                    if r and r[0] == 'loop':      # chains in delays: S33 p25
                        self.loop_issued.append(isa.loop_new(word, r[1], i))
                    if r and r[0] == 'branch':
                        _, t, sh, dl = r
                        if i <= slot_to:        # a branch in a delay slot also
                            self.unknowns['ctrl-in-slot'] += 1   # redirects
                            self.hazards.append(('ctrl-in-slot', a))   # (S21 p11)
                        pend[i + sh + 1] = t
                        last_br = (i, word, i + sh + 1)
                        if dl:
                            slot_to = max(slot_to, i + sh)
                        else:
                            squash_to = i + sh
            f, i = nxt, nxt_i
        self.land_mac()
        return 'maxsteps', f


def load_mem24(path):
    with open(path, 'rb') as f:
        d = f.read()
    return {i: int.from_bytes(d[i * 3:i * 3 + 3], 'big')
            for i in range(len(d) // 3)}


def main():
    img = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..', 'firmware-spu',
        'dsp0')
    prog = isa.load_words(os.path.join(img, 'program.bin'))
    x = load_mem24(os.path.join(img, 'xram24.bin'))
    y = load_mem24(os.path.join(img, 'yram24.bin'))
    dsp = DSP(prog, x, y)
    dsp.P[0] = 0x02F5
    halt = dsp.run(0x2142, maxsteps=200000)
    print('halt:', halt, 'steps:', dsp.steps)
    print('unknowns (dynamic top 20):')
    for k, n in dsp.unknowns.most_common(20):
        print('  ', k, n)
    print('mem reads:', len(dsp.mem_reads), 'writes:', len(dsp.mem_writes))


if __name__ == '__main__':
    main()