#!/usr/bin/env python3
"""classpad machine test: LCD controller, vram= scan-out, touch chip, keys.

    tools/cptest.py [--qemu path/to/qemu-system-sh4eb]
Runs test/cp.elf twice (LCD path, then vram=0x0c100000) and checks QMP screendumps.
"""
import argparse, json, os, re, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ELF = os.path.join(HERE, '..', 'test', 'cp.elf')

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

class Qmp:
    def __init__(self, path):
        for _ in range(100):
            try:
                self.s = socket.socket(socket.AF_UNIX); self.s.connect(path); break
            except OSError:
                self.s.close(); time.sleep(0.1)
        self.f = self.s.makefile('rwb'); self.f.readline(); self.cmd('qmp_capabilities')
    def cmd(self, name, **args):
        self.f.write(json.dumps({'execute': name, 'arguments': args}).encode() + b'\n'); self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if 'return' in r or 'error' in r: return r

def ppm(path):
    d = open(path, 'rb').read()
    parts = d.split(b'\n', 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]

DONE = re.compile(rb'(?m)^CP DONE pass=0x[0-9a-f]{8} fail=0x[0-9a-f]{8}\r?\n')

def passed(log):
    return re.search(r'(?m)^CP DONE pass=0x00000008 fail=0x00000000
    tmp = tempfile.mkdtemp(); sock = os.path.join(tmp, 'q'); port = free_port()
    p = subprocess.Popen([qemu, '-machine', 'classpad' + opts, '-display', 'none', '-monitor', 'none',
                          '-kernel', ELF, '-qmp', f'unix:{sock},server=on,wait=off',
                          '-serial', f'tcp:127.0.0.1:{port},server=on,wait=on'], stderr=subprocess.PIPE)
    ser = None
    for _ in range(100):
        try: ser = socket.create_connection(('127.0.0.1', port)); break
        except OSError: time.sleep(0.1)
    ser.settimeout(0.2)
    q = Qmp(sock); out = b''; stage = 0; t0 = time.time()
    while time.time() - t0 < 60:
        try:
            d = ser.recv(4096)
            if not d: break
            out += d
        except socket.timeout: pass
        if stage == 0 and b'CP READY' in out:
            q.cmd('input-send-event', events=[
                {'type': 'abs', 'data': {'axis': 'x', 'value': 0x4000}},
                {'type': 'abs', 'data': {'axis': 'y', 'value': 0x4000}},
                {'type': 'btn', 'data': {'button': 'left', 'down': True}}])
            stage = 1
        if stage == 1 and b'CP KEYWAIT' in out:
            q.cmd('input-send-event', events=[
                {'type': 'btn', 'data': {'button': 'left', 'down': False}},
                {'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': 'ret'}}}])
            stage = 2
        if DONE.search(out):
            time.sleep(0.3); break
    shot = os.path.join(tmp, 's.ppm')
    q.cmd('screendump', filename=shot)
    time.sleep(0.3)
    p.kill(); p.wait()
    return out.decode(errors='replace').replace('\r', ''), ppm(shot)

def px(img, x, y):
    w, h, d = img; i = (y * w + x) * 3
    return tuple(d[i:i + 3])

def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--qemu', default=os.environ.get('QEMU', 'qemu-system-sh4eb'))
    a = ap.parse_args(); bad = 0
    log, img = run(a.qemu, '')
    print('===== classpad (LCD controller)'); print(log.strip())
    ok = passed(log)
    ok &= img[:2] == (320, 528)
    red, blue = px(img, 10, 10), px(img, 10, 500)
    print('screen', img[:2], 'top', red, 'bottom', blue)
    ok &= red[0] > 200 and red[1] < 40 and blue[2] > 200 and blue[0] < 40
    print('-> OK' if ok else '-> FAILED'); bad += not ok
    log, img = run(a.qemu, ',vram=0x0c100000')
    print('===== classpad (vram=0x0c100000)')
    g, y = px(img, 10, 10), px(img, 300, 500)
    print('screen', img[:2], 'left', g, 'right', y)
    ok = passed(log) and img[:2] == (320, 528) and g[1] > 200 and g[0] < 40 and y[0] > 200 and y[1] > 200 and y[2] < 40
    print('-> OK' if ok else '-> FAILED'); bad += not ok
    sys.exit(1 if bad else 0)

if __name__ == "__main__":
    main()
, log) is not None and 'FAIL' not in log

def run(qemu, opts):
    tmp = tempfile.mkdtemp(); sock = os.path.join(tmp, 'q'); port = free_port()
    p = subprocess.Popen([qemu, '-machine', 'classpad' + opts, '-display', 'none', '-monitor', 'none',
                          '-kernel', ELF, '-qmp', f'unix:{sock},server=on,wait=off',
                          '-serial', f'tcp:127.0.0.1:{port},server=on,wait=on'], stderr=subprocess.PIPE)
    ser = None
    for _ in range(100):
        try: ser = socket.create_connection(('127.0.0.1', port)); break
        except OSError: time.sleep(0.1)
    ser.settimeout(0.2)
    q = Qmp(sock); out = b''; stage = 0; t0 = time.time()
    while time.time() - t0 < 60:
        try:
            d = ser.recv(4096)
            if not d: break
            out += d
        except socket.timeout: pass
        if stage == 0 and b'CP READY' in out:
            q.cmd('input-send-event', events=[
                {'type': 'abs', 'data': {'axis': 'x', 'value': 0x4000}},
                {'type': 'abs', 'data': {'axis': 'y', 'value': 0x4000}},
                {'type': 'btn', 'data': {'button': 'left', 'down': True}}])
            stage = 1
        if stage == 1 and b'CP KEYWAIT' in out:
            q.cmd('input-send-event', events=[
                {'type': 'btn', 'data': {'button': 'left', 'down': False}},
                {'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': 'ret'}}}])
            stage = 2
        if b'CP DONE' in out:
            time.sleep(0.3); break
    shot = os.path.join(tmp, 's.ppm')
    q.cmd('screendump', filename=shot)
    time.sleep(0.3)
    p.kill(); p.wait()
    return out.decode(errors='replace').replace('\r', ''), ppm(shot)

def px(img, x, y):
    w, h, d = img; i = (y * w + x) * 3
    return tuple(d[i:i + 3])

def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--qemu', default=os.environ.get('QEMU', 'qemu-system-sh4eb'))
    a = ap.parse_args(); bad = 0
    log, img = run(a.qemu, '')
    print('===== classpad (LCD controller)'); print(log.strip())
    ok = 'fail=0x00000000' in log and 'FAIL' not in log
    ok &= img[:2] == (320, 528)
    red, blue = px(img, 10, 10), px(img, 10, 500)
    print('screen', img[:2], 'top', red, 'bottom', blue)
    ok &= red[0] > 200 and red[1] < 40 and blue[2] > 200 and blue[0] < 40
    print('-> OK' if ok else '-> FAILED'); bad += not ok
    log, img = run(a.qemu, ',vram=0x0c100000')
    print('===== classpad (vram=0x0c100000)')
    g, y = px(img, 10, 10), px(img, 300, 500)
    print('screen', img[:2], 'left', g, 'right', y)
    ok = img[:2] == (320, 528) and g[1] > 200 and g[0] < 40 and y[0] > 200 and y[1] > 200 and y[2] < 40
    print('-> OK' if ok else '-> FAILED'); bad += not ok
    sys.exit(1 if bad else 0)

main()
