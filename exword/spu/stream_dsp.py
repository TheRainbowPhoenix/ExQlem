"""Resumable fetch stream derived verbatim from supplied DSP.run.
No end-of-quantum MAC flush; preserves pending jumps, loops and cycle cursor.
"""
import isa
from dsp_emu import DSP

class StreamDSP(DSP):
    def stream(self, pc=0):
        f, i = pc, 0
        pend = {}                       # cycle index -> branch target
        squash_to = -1                  # entries <= this are squashed
        slot_to = -1                    # entries <= this are delay slots
        last_br = None                  # (cycle, word, pend key) of last branch
        while True:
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
            yield ncyc, f

