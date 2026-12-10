"""Resumable fetch stream derived from supplied DSP.run.
No end-of-quantum MAC flush; preserves pending jumps, loops and cycle cursor.
"""
import isa
from dsp_emu import DSP

class StreamDSP(DSP):
    def stream(self, pc=0):
        f, i = pc, 0
        pend = {}
        squash_to = -1
        slot_to = -1
        last_br = None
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
                if redir is None or k > i + 1:
                    if redir is not None:
                        self.unknowns['branch-vs-2cycle-end'] += 1
                        self.hazards.append(('branch-vs-2cycle-end', a))
                    nxt = t
            if (i > squash_to and last_br and i == last_br[0] + 1
                    and isa.slot_cancels(last_br[1], word)
                    and last_br[2] in pend):
                del pend[last_br[2]]
            if i <= squash_to:
                self.land_mac()
            if i > squash_to:
                if word >> 24 >= 0x40:
                    self.exec_data_word(a)
                else:
                    r = self.land_mac(lambda: self.exec_ctrl(a))
                    if r and r[0] == 'halt':
                        self.land_mac()
                        return r[1], a
                    if r and r[0] == 'loop':
                        self.loop_issued.append(isa.loop_new(word, r[1], i))
                    if r and r[0] == 'branch':
                        _, t, sh, dl = r
                        if i <= slot_to:
                            self.unknowns['ctrl-in-slot'] += 1
                            self.hazards.append(('ctrl-in-slot', a))
                        pend[i + sh + 1] = t
                        last_br = (i, word, i + sh + 1)
                        if dl:
                            slot_to = max(slot_to, i + sh)
                        else:
                            squash_to = i + sh
            f, i = nxt, nxt_i
            yield ncyc, f
