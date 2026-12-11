#!/usr/bin/env python3
"""Smoke test for the host filesystem mirror (machine option fsmirror=).

    tools/fsmirror_test.py --rom ROM32A.BIN --store DIR [--qemu PATH]

DIR holds DRV0/ and DATA0/ extracted from an XD-A8500.  The stock ROM is
booted with a blank NAND and no debugger; the test passes when the firmware
opens its data files through the mirror and the LCD shows more than the
white splash.  Skipped (exit 0) when --rom or --store is missing.
"""
import argparse, json, os, socket, subprocess, sys, tempfile, time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--qemu', default='build/qemu-system-sh4eb')
    ap.add_argument('--rom')
    ap.add_argument('--store')
    ap.add_argument('--nand', help='blank NAND image (4148*1024*528 bytes of 0xff)')
    ap.add_argument('--secs', type=float, default=150)
    a = ap.parse_args()
    if not (a.rom and a.store and os.path.isfile(a.rom) and os.path.isdir(a.store)):
        print('skipped: needs --rom and --store')
        return 0
    tmp = tempfile.mkdtemp()
    sock, log = tmp + '/qmp', tmp + '/log'
    opts = f'exword,rom={a.rom},fsmirror={a.store},fsmirror-overlay={tmp}/ovl'
    if a.nand:
        opts += f',nand={a.nand},nand-class=6,nand-spb=1024,nand-id=0x98d7000200'
    env = dict(os.environ, EXW_FSM_TRACE='1')
    p = subprocess.Popen([a.qemu, '-machine', opts, '-display', 'none', '-serial', 'null',
                          '-qmp', f'unix:{sock},server,nowait', '-d', 'unimp', '-D', log],
                         env=env, stderr=subprocess.DEVNULL)
    try:
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.1)
        s = socket.socket(socket.AF_UNIX)
        s.connect(sock)
        f = s.makefile('rw')
        f.readline()

        def cmd(name, **args):
            f.write(json.dumps({'execute': name, 'arguments': args}) + '\n')
            f.flush()
            while True:
                r = json.loads(f.readline())
                if 'return' in r or 'error' in r:
                    return r

        cmd('qmp_capabilities')
        time.sleep(16)
        for _ in range(2):  # first-boot wizard: panel contrast, battery type
            for down in (True, False):
                cmd('input-send-event', events=[{'type': 'key', 'data': {
                    'down': down, 'key': {'type': 'qcode', 'data': 'ret'}}}])
                time.sleep(0.4)
            time.sleep(4)
        time.sleep(a.secs)
        shot = tmp + '/s.ppm'
        cmd('human-monitor-command', **{'command-line': 'screendump ' + shot})
        data = open(shot, 'rb').read()
        opens = open(log, errors='replace').read().count('fsmirror: OPEN')
        dark = sum(1 for b in data[20:] if b < 128)
        print(f'opens through the mirror: {opens}, dark LCD bytes: {dark}')
        return 0 if opens > 10 and dark > 1000 else 1
    finally:
        p.kill()


sys.exit(main())
