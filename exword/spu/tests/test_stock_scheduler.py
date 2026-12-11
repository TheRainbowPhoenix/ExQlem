#!/usr/bin/env python3
"""Exercise original DSP1 scheduler, without forced IRQs or modified PRAM.

Use stock images extracted with tools/extract_exword_spu.py.
PCM mode tests continuity only, not numerical resampling/packing fidelity.
"""
import argparse
import ctypes as C
import json
import math
from pathlib import Path

import native_backend as n
from test_stock_audio import image, run, conf, frame, stat, raw24, wav_from_raw
from test_stock_mailbox import route
from test_clocked import clock, enable, register_route
from test_dma import READ, WRITE, Bus, service


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stock', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--pcm', action='store_true')
    parser.add_argument('--frames', type=int, default=8000)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    pr, x, y = image(args.stock, 1)
    d = n.NativeCore(1, pr, x | {0: 0x2000, 1: 0x2000}, y,
                     {0xff09: 0xf1, 0xff0a: 0xfe2000, 0xff4e: 0x500001})
    d.set_start(8)
    for bit in (0, 4, 8, 16):
        assert route(d.p, bit, 3) == 0
    run(d)
    assert d.stopped[0] == 'idle' and d.io[0xff4e] == 0x600000
    for port in (0, 1):
        assert conf(d.p, port, 256, 0) == 0
        assert frame(d.p, port, 2) == 0
        assert clock(d.p, port, 29491200, 16000) == 0
    assert register_route(d.p, 0, 64, 1) == 0
    source = 0x0cf00000
    data = {source + i * 4: (round(12000 * math.sin(2 * math.pi * 400 * i / 8000))
                             & 0xffff) * 0x10001 for i in range(8192)} if args.pcm else {}
    transfers = []

    @READ
    def read(_, address, result):
        if address in data:
            result[0] = data[address]
        elif address in (0xfe2ffc28, 0xfe3ffc28):
            result[0] = d.io[0xff0a] << 8
        elif 0xfe340000 <= address < 0xfe378000:
            result[0] = d.x[(address - 0xfe340000) // 4] << 8
        elif 0xfe380000 <= address < 0xfe38c000:
            result[0] = d.y[(address - 0xfe380000) // 4] << 8
        else:
            return False
        return True

    @WRITE
    def write(_, address, value):
        if address in (0xfe2ffc28, 0xfe3ffc28):
            return value == d.io[0xff0a] << 8
        if 0xfe340000 <= address < 0xfe378000:
            d.x[(address - 0xfe340000) // 4] = value >> 8
            transfers.append((address, value))
        elif 0xfe380000 <= address < 0xfe38c000:
            d.y[(address - 0xfe380000) // 4] = value >> 8
        else:
            return False
        return True

    bus = Bus(None, read, write)
    replies = []

    def acknowledge():
        c1 = d.io[0xff4f]
        if c1 >> 20 == 1:
            replies.append([d.x[0x20+i] for i in range(c1 & 0xffff)])
            d.io[0xff48] = 0
            d.io[0xff4f] = 0x200000

    def send(words, wait=False):
        for i, value in enumerate(words):
            d.x[i] = value
        d.io[0xff4e] = 0x100000 | len(words)
        d.io[0xff4b] = 0x10000
        d.stopped = None
        if wait:
            run(d)
            acknowledge()

    if args.pcm:
        send([0x81000, 2, 0, 2, 0, 1, 1, 0, 0, 1, 0, 1], True)
        send([0x81001, 0x40000], True)
        send([0x10008, 0, 0xcf000, 0xf00000, 16384], True)
    else:
        send([0x82000, 0, 0, 0xa, 0, 3, 0x27, 0xa0, 1])

    samples = []
    started = False
    quantum = 256 if args.pcm else 1024
    for _ in range(250000):
        assert service(d.p, C.byref(bus), quantum) >= 0
        effects = d.grant(quantum)
        samples.extend(e[2] for e in effects if e[0] == 'FSI_DAC')
        if not started and stat(d.p, 0, 0) >= 128:
            assert enable(d.p, 0, 1) == 0
            started = True
        acknowledge()
        assert not d.unknowns, d.unknowns
        if len(samples) >= args.frames * 2:
            break

    stats = [stat(d.p, 0, i) for i in range(8)]
    assert len(samples) >= args.frames * 2
    assert stats[3] == stats[4] == 0 and stats[7] > 0, stats
    assert any(samples)
    if args.pcm:
        assert transfers
    else:
        assert all(samples[:args.frames * 2])
    raw = raw24(samples[:args.frames * 2])
    (args.out / 'dac.raw').write_bytes(raw)
    wav_from_raw(raw, args.out / 'dac.wav', 16000, 2)
    report = dict(passed=True, frames=args.frames, pcm=args.pcm,
                  nonzero=sum(bool(s) for s in samples[:args.frames * 2]),
                  dma_writes=len(transfers), fsi_stats=stats, replies=replies,
                  numerical_pcm_validated=False)
    (args.out / 'report.json').write_text(json.dumps(report, indent=2))
    print(report)
    d.close()


if __name__ == '__main__':
    main()
