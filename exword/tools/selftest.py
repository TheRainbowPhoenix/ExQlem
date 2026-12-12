#!/usr/bin/env python3
"""Run the bare-metal self-tests on the exword machine and check their serial output.

    tools/selftest.py [--qemu path/to/qemu-system-sh4eb] [serial] [ubc] [btu]
"""
import argparse, os, re, socket, subprocess, sys, tempfile, time
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
TEST = os.path.join(HERE, '..', 'test')

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

def run(qemu, name, machine_opts='', send=None, timeout=60, machine='exword'):
    port = free_port()
    cmd = [qemu, '-machine', machine + machine_opts, '-display', 'none', '-monitor', 'none',
           '-kernel', os.path.join(TEST, name + '.elf'),
           '-serial', f'tcp:127.0.0.1:{port},server=on,wait=on']
    p = subprocess.Popen(cmd, stderr=subprocess.PIPE)
    sock = None
    for _ in range(100):
        try:
            sock = socket.create_connection(('127.0.0.1', port)); break
        except OSError:
            time.sleep(0.1)
    if not sock:
        p.kill(); raise SystemExit('cannot connect to serial: ' + p.stderr.read().decode())
    sock.settimeout(0.2)
    out = b''; sent = False; t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            d = sock.recv(4096)
            if not d: break
            out += d
        except socket.timeout:
            pass
        if send and not sent and b'READY' in out:
            for ch in send:
                sock.sendall(bytes([ch])); time.sleep(0.05)
            sent = True
        # A TCP recv may split the DONE line at any byte. Keep receiving
        # until the full result (including counters) and newline arrive.
        if name == 'serial':
            complete = b'SCIF DONE\r\n' in out or b'SCIF DONE\n' in out
        else:
            complete = re.search(rb'(?m)^[^\r\n]+ DONE pass=0x[0-9a-f]{8} fail=0x[0-9a-f]{8}\r?\n', out)
        if complete:
            break
    p.kill(); p.wait()
    return out.decode(errors='replace').replace('\r', '')

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--qemu', default=os.environ.get('QEMU', 'qemu-system-sh4eb'))
    ap.add_argument('--machine', default='exword', choices=['exword', 'classpad'],
                    help='machine to test; classpad runs the machine-independent subset')
    ap.add_argument('tests', nargs='*')
    a = ap.parse_args()
    if os.path.isfile(a.qemu): a.qemu = os.path.abspath(a.qemu)
    if not a.tests:
        a.tests = (['serial', 'ubc', 'btu', 'sd', 'fat', 'norfl'] if a.machine == 'classpad' else
                   ['serial', 'ubc', 'btu', 'usb', 'sd', 'nor', 'fat', 'norfl', 'nand', 'rtc'])
    bad = 0
    temp = tempfile.TemporaryDirectory(prefix='exqlem-selftest-')
    root = Path(temp.name)
    for t in a.tests:
        if t == 'usb':
            r = subprocess.run([sys.executable, os.path.join(HERE, 'usbtest.py'), a.qemu],
                               capture_output=True, text=True)
            print('===== usb'); print(r.stdout.strip()); bad += r.returncode != 0
            continue
        opts = ',btu=on' if t == 'btu' else ''
        if t == 'nor':
            img = (root / 'exword-nortest.img').as_posix()
            with open(img, 'wb') as f:
                f.write(b'\xff' * 0x1000 + b'\x12\x34' + b'\xff' * (32 * 1024 * 1024 - 0x1002))
            opts = f',nor={img},nor-size=32'
        if t == 'norfl':
            img = (root / 'exword-norfl.img').as_posix()
            with open(img, 'wb') as f:
                f.write(b'\xff' * (64 * 1024 * 1024))
            opts = f',nor={img},nor-size=64'
        if t == 'nand':
            import struct
            img = (root / 'exword-nand.img').as_posix()
            buf = bytearray(b'\xff' * (64 * 64 * 2112))
            main = struct.pack('>128I', *[(0x05060708 if i == 0 else 0xa5a5a5a5 - 5 if i == 127 else 0x01010101 * i % 2**32) for i in range(128)])
            spare = struct.pack('>4I', 0xdeadbe05, 0x11111111, 0x22222222, 0x0badf00d)
            buf[5 * 528:5 * 528 + 528] = main + spare
            open(img, 'wb').write(buf)
            opts = f',nand={img},nand-class=5,nand-spb=256'
        if t == 'sd':
            img = (root / 'exword-sdtest.img').as_posix()
            with open(img, 'wb') as f:
                for lba in range(16384):
                    blk = bytearray([lba & 0xff] * 256 + [(lba & 0xff) ^ 0xff] * 256)
                    if lba == 0: blk[510:512] = b'\x55\xaa'
                    f.write(blk)
            opts = f',sd={img}'
        if t == 'fat':
            import shutil, random
            if not (shutil.which('mkfs.fat') and shutil.which('mcopy')):
                print('===== fat\nskipped (needs dosfstools + mtools)'); continue
            img = (root / 'exword-fat.img').as_posix()
            rnd = random.Random(7)
            payload = bytes(rnd.randrange(256) for _ in range(150000))
            for n, d in (('UPDADN3.BIN', payload), ('T.TXT', b'hello\n')):
                (root / n).write_bytes(d)
            with open(img, 'wb') as f: f.truncate(32 * 1024 * 1024)
            subprocess.run(['mkfs.fat', '-F', '16', '-n', 'EXWORD', img], check=True, capture_output=True)
            subprocess.run(['mcopy', '-i', img, str(root / 'UPDADN3.BIN'), str(root / 'T.TXT'), '::'], check=True)
            opts = f',sd={img},sd-ro=on'
            h = 0
            for b in payload: h = (((h << 5) | (h >> 27)) & 0xffffffff) ^ b
            want = 'sum=%08x' % h
        out = run(a.qemu, t, opts, send=b'abcd' if t == 'serial' else None, machine=a.machine)
        print(f'===== {t}'); print(out.strip())
        ok = 'DONE' in out
        if t == 'serial':
            ok = ok and 'SCIF READY' in out and 'bcde' in out
        else:
            ok = ok and 'FAIL' not in out and 'fail=0x00000000' in out
        if t == 'fat' and ok:
            ok = want in out.replace('0x', '')
            print('file checksum matches' if ok else 'file checksum MISMATCH (want ' + want + ')')
        if t == 'nor' and ok:
            d = open(img, 'rb').read()
            ok = d[0x1a20002:0x1a20004] == b'\x13\x57' and d[0x1a20000:0x1a20002] == b'\xff\xff' and d[0x1000:0x1002] == b'\x12\x34'
            print('nor image persisted' if ok else 'nor image NOT persisted')
        if t == 'nand' and ok:
            d = open(img, 'rb').read()
            ok = d[256 * 528:256 * 528 + 528] == b'\xff' * 528 and d[5 * 528:5 * 528 + 4] == b'\x05\x06\x07\x08'
            print('nand image erased/preserved' if ok else 'nand image state WRONG')
        if t == 'sd' and ok:
            d = open(img, 'rb').read()
            ok = d[20*512] == 7 and d[30*512] == 0xa0 and d[31*512] == 0xa0 ^ (512 & 0xff)
            print('image written back' if ok else 'image NOT updated')
        print(f'-> {"OK" if ok else "FAILED"}'); bad += not ok
    temp.cleanup()
    sys.exit(1 if bad else 0)

main()
