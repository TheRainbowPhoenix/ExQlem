#!/usr/bin/env python3
"""Demo: upload X, Y and P RAM to the SPU over the USB server, run DSP0,
download the results and check them.  USB only — talks to
tools/usbcomm.py (USBComm) directly; no spudev/harness, no serial fallback.

    python3 tools/demo_xypram.py [--n 16] [--seed 1] [--no-display]

What it does (docs/harness.md discipline):

  1. boot            usbcomm.spu_boot: clocks/banks, cores held, DSPRST
                     released (safe to repeat, never reloads RAM)
  2. upload X/Y      X[XA+k] = a[k], Y[YA+k] = b[k] (random signed 24-bit
                     values), output cells pre-filled with a FILL canary
  3. upload P + run  runprog(): spucomm.runprog's sequence over USB —
                     SPUSRST cycle, PRAM push, core runs 2 s, held again
  4. verify P        PRAM read back (core is held) == the image
  5. download        Y[YO+k] and X[XO+k] and the done flag
  6. check           against the formula and tools/dsp_emu.py

The program (silicon-proven encoders from tools/isa.py only), per k:

    LD   R4, X:XA+k
    LD   R5, Y:YA+k
    add  R6, R4, R5        ->  ST Y:YO+k, R6     (sum to Y)
    sub  R7, R4, R5        ->  ST X:XO+k, R7     (difference to X)

then STI X:DONE, #0x5A and the self-JMP tail.  R4-R7 are plain 24-bit
registers (R0-R3 would be the accumulators with their rounded readout).

The calculator screen shows the steps (usbcomm.Progress), a short log under
the bar and finally a result screen (usbcomm.Screen).
"""
import argparse
import random
import struct
import sys
import time

import dsp_emu
import isa
import usbcomm
from usbcomm import Progress, Screen

XRAM, YRAM, PRAM = 0xFE240000, 0xFE280000, 0xFE200000
DSPRST, DSPCORERST = 0xFE2FFD00, 0xFE2FFD04       # DSP0
SPUSRST = 0xFE2FFC24
XA = 0x320          # X input  (harness ADDR_VECTOR block, below 0x400)
YA = 0x320          # Y input
XO = 0x360          # X output: a - b
YO = 0x360          # Y output: a + b
DONE = 0x3F0        # X done flag
DONE_VAL = 0x5A
FILL = 0xDEADBE     # canary in the output cells before the run
MASK24 = 0xFFFFFF
LOG_ROW = 4         # Progress uses rows 0-2


def s24(v):
    v &= MASK24
    return v - (1 << 24) if v & 0x800000 else v


# -- SPU access over USB (big-endian on the wire) -------------------------------

def write_cells(c, base, cell, vals):
    """24-bit cells -> host-window slots (value << 8), one block write."""
    c.write(base + 4 * cell,
            b''.join(struct.pack('>I', (v & MASK24) << 8) for v in vals), 4)


def read_cells(c, base, cell, n):
    raw = c.read(base + 4 * cell, 4 * n, 4)
    return [isa.unpack24(w) for w in struct.unpack('>%dI' % n, raw)]


def runprog(c, img, settle=2.0):
    """spucomm.SpuComm.runprog over USB: SPUSRST cycle (resets the DSP
    domain, does NOT wipe RAM) -> DSPRST release -> PRAM push -> core
    release (PC 0) -> settle -> core held.  DSPRST stays released so the
    results stay readable."""
    cur = c.read_value(SPUSRST, 4)
    c.write_value(SPUSRST, cur & ~1, 4)
    time.sleep(0.5)
    c.write_value(SPUSRST, cur | 1, 4)
    c.write_value(DSPRST, 0, 4)
    time.sleep(0.5)
    c.write(PRAM, img, 4)                   # BE image = BE wire
    c.write_value(DSPCORERST, 0, 4)
    time.sleep(settle)
    c.write_value(DSPCORERST, 1, 4)


# -- the program + its emulated result ------------------------------------------

def build(n):
    prog = isa.warmup()
    for k in range(n):
        prog += [isa.LD_X(4, XA + k),
                 isa.op38(0x80 | (5 << 1), YA + k),          # LD R5, Y:
                 isa.alu(0xA0, 6, 4, 5),                     # add R6,R4,R5
                 isa.alu(0xB0, 7, 4, 5),                     # sub R7,R4,R5
                 isa.op38(0x80 | (6 << 1) | 1, YO + k),      # ST Y:, R6
                 isa.ST_X(XO + k, 7)]                        # ST X:, R7
    prog.append(isa.sti('X', DONE_VAL, DONE))
    return isa.finish(prog)


def emulate(img, a, b, n):
    x = {XA + k: a[k] & MASK24 for k in range(n)}
    x.update({XO + k: FILL for k in range(n)})
    x[DONE] = 0
    y = {YA + k: b[k] & MASK24 for k in range(n)}
    y.update({YO + k: FILL for k in range(n)})
    d = dsp_emu.DSP(img, x, y)
    d.run(0, maxsteps=len(img) // 4 + 64)
    return ([d.y.get(YO + k, 0) for k in range(n)],
            [d.x.get(XO + k, 0) for k in range(n)],
            d.x.get(DONE, 0), sum(d.unknowns.values()))


# -- main -------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--n', type=int, default=16, help='elements (<= 64)')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--no-display', action='store_true')
    args = ap.parse_args()
    n = args.n
    if not 1 <= n <= 64:
        raise SystemExit('--n must be 1..64 (outputs must not overlap '
                         'the inputs)')
    display = not args.no_display

    rng = random.Random(args.seed)
    a = [rng.randrange(-0x400000, 0x400000) for _ in range(n)]
    b = [rng.randrange(-0x400000, 0x400000) for _ in range(n)]
    img = build(n)

    c = usbcomm.USBComm(timeout=10.0)
    log = []

    def say(msg):
        print(msg)
        if display:
            log.append(msg)
            s = Screen(c).blank(LOG_ROW, Screen.ROWS - LOG_ROW)
            for i, line in enumerate(log[-(Screen.ROWS - LOG_ROW):]):
                s.text(LOG_ROW + i, line, color='dark')
            s.show()

    try:
        ver, _ = c.ping(b'demo')
        print('usb server version 0x%08X' % ver)
        p = Progress(c, 6, 'XYPRAM demo  n=%d' % n, interval=0)
        if display:
            Screen(c).clear().show()

        def step(i, info):
            if display:
                p.update(i, info, force=True)

        step(0, 'boot')
        usbcomm.spu_boot(c, log=lambda m: None)
        say('boot ok')

        step(1, 'upload X/Y')
        write_cells(c, XRAM, XA, a)
        write_cells(c, YRAM, YA, b)
        write_cells(c, XRAM, XO, [FILL] * n)
        write_cells(c, YRAM, YO, [FILL] * n)
        write_cells(c, XRAM, DONE, [0])
        say('X/Y: 2x%d inputs + canaries' % n)

        step(2, 'upload P + run')
        nw = len(img) // 4
        runprog(c, img)
        say('P: ran %d words for 2.0 s' % nw)

        step(3, 'verify P')
        pram_ok = c.read(PRAM, len(img), 4) == img
        say('PRAM readback: %s' % ('ok' if pram_ok else 'MISMATCH'))

        step(4, 'download')
        ys = read_cells(c, YRAM, YO, n)
        xd = read_cells(c, XRAM, XO, n)
        done = read_cells(c, XRAM, DONE, 1)[0]
        say('downloaded 2x%d results' % n)

        step(5, 'check')
        ref_s = [(a[k] + b[k]) & MASK24 for k in range(n)]
        ref_d = [(a[k] - b[k]) & MASK24 for k in range(n)]
        es, ed, edone, unk = emulate(img, a, b, n)
        bad = [k for k in range(n) if ys[k] != ref_s[k] or xd[k] != ref_d[k]]
        emu_ok = (es, ed, edone) == (ys, xd, done)
        step(6, 'done')

        print('\n  k         a         b |    Y a+b    X a-b')
        for k in range(n):
            print('%3d %9d %9d | %8d %8d %s'
                  % (k, a[k], b[k], s24(ys[k]), s24(xd[k]),
                     '' if k not in bad else '<- expected %d %d'
                     % (s24(ref_s[k]), s24(ref_d[k]))))
        verdict = ('PASS' if pram_ok and not bad and done == DONE_VAL
                   and emu_ok else 'FAIL')
        summary = ['done flag %02X (want %02X)' % (done, DONE_VAL),
                   'formula: %d/%d match' % (n - len(bad), n),
                   'dsp_emu: %s (%d unknowns)' % ('same' if emu_ok
                                                  else 'DIFFERS', unk),
                   'PRAM readback: %s' % ('ok' if pram_ok else 'MISMATCH')]
        print('\n' + '\n'.join(summary) + '\n' + verdict)

        if display:     # result screen: summary + the first rows
            s = Screen(c).clear()
            s.text(0, 'XYPRAM demo: %s' % verdict, align='center',
                   color='green' if verdict == 'PASS' else 'red')
            for i, line in enumerate(summary):
                s.text(2 + i, line)
            s.text(7, '  k         a         b', color='dark')
            s.text(8, '           Y a+b     X a-b', color='dark')
            row = 9
            for k in range(min(n, (Screen.ROWS - row) // 2)):
                s.text(row, '%3d %9d %9d' % (k, a[k], b[k]))
                s.text(row + 1, '    %11d %9d' % (s24(ys[k]), s24(xd[k])),
                       color='blue' if k not in bad else 'red')
                row += 2
            s.show()
        return 0 if verdict == 'PASS' else 1
    finally:
        c.close()


if __name__ == '__main__':
    sys.exit(main())
