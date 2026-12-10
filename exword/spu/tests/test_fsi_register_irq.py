#!/usr/bin/env python3
"""FSI status/mask semantics using only DSP machine code, no ROM required."""
import argparse
import json
from pathlib import Path

import native_backend as n


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    configure = n.bind('fsi_config', n.I, n.P, n.U, n.U, n.U)
    clock = n.bind('fsi_clock', n.I, n.P, n.U, n.U, n.U)
    enable = n.bind('fsi_enable', n.I, n.P, n.U, n.I)
    route = n.bind('fsi_register_irq', n.I, n.P, n.U, n.U, n.U)
    entries = n.bind('irq_entries', n.Q, n.P)
    # Write four distinct samples then wait. ISR acknowledges only its own
    # FSI status bit, increments a sentinel and returns to IDLETO.
    pram = [0x7f4e7e9c] * 32
    pram[1] = 0x3b200018
    pram[8:16] = [0x37010081, 0x37010082, 0x37110009, 0x37220009,
                  0x37330009, 0x37440009, 0x33200804, 0x3c40000f]
    pram[24:27] = [0x37fe0080, 0x345a0020, 0x3cd80400]
    results = []
    for mask in (0, 1):
        code = pram.copy()
        code[9] = 0x37000082 | (mask << 16)
        d = n.NativeCore(1, code, {}, {}, {})
        d.set_start(8)
        assert configure(d.p, 0, 4, 0) == 0
        assert clock(d.p, 0, 100, 10) == 0
        assert route(d.p, 0, 2, 1) == 0
        d.grant(128)
        assert d.stopped[0] == 'idle'
        assert enable(d.p, 0, 1) == 0
        out = [e[2] for e in d.grant(40) if e[0] == 'FSI_DAC']
        assert out == [17, 34, 51, 68], out
        assert entries(d.p) == mask, entries(d.p)
        assert d.x[32] == (0x5a if mask else 0)
        assert d.io[0x80] == (0 if mask else 1), d.io[0x80]
        results.append({'mask': mask, 'samples': out, 'irq_entries': entries(d.p),
                        'status': d.io[0x80]})
        d.close()
    a.out.write_text(json.dumps({'passed': True, 'cases': results}, indent=2))
    print(results)


if __name__ == '__main__':
    main()
