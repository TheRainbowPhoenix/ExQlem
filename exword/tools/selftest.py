#!/usr/bin/env python3
"""Run the bare-metal self-tests on the exword machine and check their serial output.

    tools/selftest.py [--qemu path/to/qemu-system-sh4eb] [serial] [ubc] [btu]
"""
import argparse, os, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
TEST = os.path.join(HERE, '..', 'test')

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

def run(qemu, name, machine_opts='', send=None, timeout=60):
    port = free_port()
    cmd = [qemu, '-machine', 'exword' + machine_opts, '-display', 'none', '-monitor', 'none',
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
        if b'DONE' in out:
            time.sleep(0.2)
            try: out += sock.recv(4096)
            except OSError: pass
            break
    p.kill(); p.wait()
    return out.decode(errors='replace').replace('\r', '')

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--qemu', default=os.environ.get('QEMU', 'qemu-system-sh4eb'))
    ap.add_argument('tests', nargs='*', default=['serial', 'ubc', 'btu', 'usb'])
    a = ap.parse_args()
    bad = 0
    for t in a.tests:
        if t == 'usb':
            r = subprocess.run([sys.executable, os.path.join(HERE, 'usbtest.py'), a.qemu],
                               capture_output=True, text=True)
            print('===== usb'); print(r.stdout.strip()); bad += r.returncode != 0
            continue
        opts = ',btu=on' if t == 'btu' else ''
        out = run(a.qemu, t, opts, send=b'abcd' if t == 'serial' else None)
        print(f'===== {t}'); print(out.strip())
        ok = 'DONE' in out
        if t == 'serial':
            ok = ok and 'SCIF READY' in out and 'bcde' in out
        else:
            ok = ok and 'FAIL' not in out and 'fail=0x00000000' in out
        print(f'-> {"OK" if ok else "FAILED"}'); bad += not ok
    sys.exit(1 if bad else 0)

main()
