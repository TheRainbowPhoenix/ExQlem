#!/usr/bin/env python3
"""Separate FSI status, independent mask gates and stock-style acknowledgement."""
import argparse
import json
from pathlib import Path
from test_stock_audio import n, conf, frame, stat, NOP, HALT

clock = n.bind('fsi_clock', n.I, n.P, n.U, n.U, n.U)
enable = n.bind('fsi_enable', n.I, n.P, n.U, n.I)
route = n.bind('fsi_register_irq', n.I, n.P, n.U, n.U, n.U)
entries = n.bind('irq_entries', n.Q, n.P)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    a = parser.parse_args()
    # Four words = two stereo frames. The handler clears FSI INT_ST, not IECLRD.
    pr = [NOP] * 24
    pr[1] = 0x3b200010
    pr[8:14] = [0x37110009, 0x37220009, 0x37110009, 0x37220009,
                0x3c40000c, HALT]
    pr[16:19] = [0x37000080, 0x34010020, 0x3cd80400]
    d = n.NativeCore(1, pr, {}, {}, {})
    try:
        d.set_start(8)
        n.setcell(d.p, 50, 0x804)
        assert conf(d.p, 0, 4, 0) == frame(d.p, 0, 2) == 0
        assert clock(d.p, 0, 1000, 10) == route(d.p, 0, 1, 1) == 0
        d.grant(32)
        assert stat(d.p, 0, 0) == 4
        assert d.io[2] == 0x200200
        assert enable(d.p, 0, 1) == 0
        d.grant(100)
        assert d.io[0x80] == 1 and d.io[0xff4c] == 0
        assert entries(d.p) == 0 and d.x[0x20] == 0
        # Both masks must be enabled. A masked pending event is not discarded.
        d.io[0x81] = 0xffffff
        assert d.io[0x81] == 0x1111
        d.grant(1)
        assert entries(d.p) == 0
        d.io[0x82] = 1
        d.grant(20)
        assert entries(d.p) == 1 and d.x[0x20] == 1
        assert d.io[0x80] == d.io[0xff4c] == 0
        d.grant(20)
        assert entries(d.p) == 1
        assert stat(d.p, 0, 7) == 1
        report = {'passed': True, 'status_latched_while_masked': True,
                  'independent_masks': True, 'write_zero_ack': True,
                  'no_mailbox_event': True, 'irq_entries': entries(d.p)}
        a.out.write_text(json.dumps(report, indent=2))
        print(report)
    finally:
        d.close()


if __name__ == '__main__':
    main()
