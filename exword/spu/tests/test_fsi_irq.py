#!/usr/bin/env python3
"""ROM-free regression for separately latched FSI IRQs."""
import argparse
import json
from pathlib import Path
import struct

import native_backend as n

RATE, HZ, FRAMES = 16000, 117964800, 4000


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    args = p.parse_args()
    program = bytes.fromhex((Path(__file__).parent / 'fixtures/fsi_stream.hex').read_text())
    pram = [v for v, in struct.iter_unpack('>I', program)]
    conf = n.bind('fsi_config', n.I, n.P, n.U, n.U, n.U)
    frame = n.bind('fsi_frame_words', n.I, n.P, n.U, n.U)
    clock = n.bind('fsi_clock', n.I, n.P, n.U, n.U, n.U)
    route = n.bind('fsi_irq', n.I, n.P, n.U, n.U, n.U, n.U)
    enable = n.bind('fsi_enable', n.I, n.P, n.U, n.I)
    stat = n.bind('fsi_stat', n.Q, n.P, n.U, n.U)
    entries = n.bind('irq_entries', n.Q, n.P)
    expected = [v & 0xffffff for v in (0x12300, -0x23400, -0x12300, 0x23400)] * (FRAMES//2)
    rows = []
    for quantum in (1024, 8191, 32768):
        d = n.NativeCore(1, pram, {}, {}, {})
        d.set_start(8)
        assert conf(d.p, 0, 256, 0) == frame(d.p, 0, 2) == clock(d.p, 0, HZ, RATE) == 0
        assert route(d.p, 0, 32, 0, 1) == 0
        d.grant(1024)
        assert stat(d.p, 0, 0) == 256 and d.stopped[0] == 'idle'
        assert enable(d.p, 0, 1) == 0
        start = n.stat(d.p, 0)
        got, timestamps = [], []
        while n.stat(d.p, 0) - start < HZ * FRAMES // RATE:
            budget = min(quantum, HZ * FRAMES // RATE - (n.stat(d.p, 0) - start))
            count = n.run(d.p, budget)
            effects = n.effects(d.p)
            for i in range(count):
                event = effects[i]
                if event.sp == 6:
                    got.append(event.value)
                    timestamps.append(event.cycle - start)
                    assert not event.aux & 0x100
            assert not n.stat(d.p, 6)
        assert got == expected
        assert timestamps == [i * HZ // RATE for i in range(1, FRAMES+1) for _ in range(2)]
        assert stat(d.p, 0, 3) == stat(d.p, 0, 4) == 0
        assert d.io[0xff4b] == d.io[0xff4c] == 0
        assert entries(d.p) == stat(d.p, 0, 7) == 41
        rows.append(dict(quantum=quantum, frames=FRAMES, irq_entries=entries(d.p),
                         underrun=stat(d.p, 0, 4), overflow=stat(d.p, 0, 3)))
        d.close()
    result = dict(passed=True, results=rows)
    args.out.write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
