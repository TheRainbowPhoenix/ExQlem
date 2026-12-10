#!/usr/bin/env python3
"""Upload original and randomized-color rend400 through PythonExtra USB.

No raw-memory loader, host projection or host rendering of the point cloud.
The pinned upstream fixture's point mask is a retained regression oracle.
"""
import argparse
import hashlib
import json
import math
import os
import random
import secrets
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from qmp import QMP
import usbcomm

WIDTH, HEIGHT = 320, 528
MASK_HASH = '8202a55fa82dbceba0ea6dbcd28ea1cbfd12d806c3ddc7a66b28887e2e84ef1a'


def q23(values):
    return b''.join(struct.pack('>I', (min(max(-0x800000, int(v * (1 << 23))),
                                         0x7fffff) & 0xffffff) << 8) for v in values)


def assemble(upstream, out, seed):
    rng = random.Random(seed)
    # STI immediate is signed 8-bit. Use a valid nonzero positive color and flag.
    color, flag = rng.randrange(1, 128), rng.randrange(64, 128)
    source = (upstream / 'programs/rend400.spu').read_text()
    modified = source.replace('STI IO[$FF59], #0000', f'STI IO[$FF59], #{color}')
    modified = modified.replace('STI X[$0000], #42', f'STI X[$0000], #{flag}')
    programs = []
    for name, text, expected_color, expected_flag in (
        ('original', source, 0, 42), ('randomized', modified, color, flag)
    ):
        src = out / (name + '.spu')
        binary = src.with_suffix('.bin')
        src.write_text(text)
        subprocess.run([sys.executable, str(upstream / 'assembler/main.py'),
                        str(src), str(binary)], check=True)
        programs.append((name, binary.read_bytes(), expected_color, expected_flag))
    assert len(programs[0][1]) == len(programs[1][1]) == 328
    assert sum(a != b for a, b in zip(struct.iter_unpack('>I', programs[0][1]),
                                      struct.iter_unpack('>I', programs[1][1]))) == 2
    return programs


def input_data(upstream):
    vertices = []
    for line in (upstream / 'data/points.csv').read_text().splitlines()[1:]:
        x, y, z = (float(v) * .125 for v in line.split(','))
        vertices.extend((x, z, y))
    count = len(vertices) // 3
    assert count == 7958
    vertices += vertices[-3:] * (-count % 1024)
    groups = len(vertices) // 3072
    ct, st = math.cos(math.pi / 8), math.sin(math.pi / 8)
    xram = q23(vertices)
    yram = q23([128 / (i + .5) for i in range(1024)] +
               [1, 0, 0, 0, ct, -st, 0, st, ct, 0, 0, .3])
    return groups, xram, yram


def ports():
    with socket.socket() as a, socket.socket() as b:
        a.bind(('127.0.0.1', 0))
        b.bind(('127.0.0.1', 0))
        return a.getsockname()[1], b.getsockname()[1]


def connect(factory, proc, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f'QEMU exited during boot: {proc.returncode}')
        try:
            return factory()
        except OSError:
            time.sleep(.1)
    raise TimeoutError('QEMU connection timed out')


def render(a, out, programs, groups, xram, yram):
    usb_port, qmp_port = ports()
    serial = out / 'serial.log'
    stderr = out / 'stderr.log'
    command = [str(a.qemu.resolve()), '-M', 'classpad,vram=0x0c000000,usbbridge=usb0',
               '-kernel', str(a.kernel.resolve()), '-display', 'none', '-monitor', 'none',
               '-serial', 'file:' + str(serial), '-qmp',
               f'tcp:127.0.0.1:{qmp_port},server=on,wait=off', '-chardev',
               f'socket,id=usb0,host=127.0.0.1,port={usb_port},server=on,wait=off,nodelay=on',
               '-no-reboot', '-plugin', str(a.plugin.resolve())]
    os.environ['USB_BRIDGE_PORT'] = str(usb_port)
    env = dict(os.environ, SPU_START_MODE='legacy')
    report = {'command': command, 'seed': a.seed, 'frames': [], 'passed': False}
    q = c = None
    with stderr.open('w') as err:
        proc = subprocess.Popen(command, stderr=err, env=env)
        try:
            q = connect(lambda: QMP(('127.0.0.1', qmp_port)), proc)
            c = connect(lambda: usbcomm.USBComm(timeout=20), proc)
            deadline = time.monotonic() + 30
            while not (serial.exists() and 'File_FindClose' in serial.read_text(errors='replace')):
                if time.monotonic() >= deadline:
                    raise TimeoutError('PythonExtra file selector did not start')
                time.sleep(.1)
            time.sleep(.5)
            q.key('ret')
            time.sleep(2)
            device, config = c.enumerate()
            report.update(usb_device=device.hex(), usb_config=config.hex())
            assert c.ping(b'render') == (5, b'render')
            usbcomm.spu_boot(c)
            c.write_value(0xfe2ffc24, 0)
            time.sleep(.1)
            c.write_value(0xfe2ffc24, 0xf1)
            for addr in (0xfe2ffd00, 0xfe3ffd00, 0xfe2ffd04, 0xfe3ffd04):
                c.write_value(addr, 1)
            for addr in (0xfe2ffd00, 0xfe3ffd00):
                c.write_value(addr, 0)

            def upload(addr, data):
                # 480 bytes fit in ONE USB bulk packet including the protocol header.
                for offset in range(0, len(data), a.chunk):
                    block = data[offset:offset+a.chunk]
                    assert c.write(addr + offset, block) == b''
                for offset in range(0, len(data), a.chunk):
                    block = data[offset:offset+a.chunk]
                    assert c.read(addr + offset, len(block)) == block, hex(addr + offset)

            upload(0xfe240004, xram)
            upload(0xfe280000, yram)
            report['input_readback'] = True
            for name, code, color, flag in programs:
                upload(0xfe200000, code)
                c.write_value(0xfe240000, groups << 8)
                usbcomm.Screen(c).clear().show()
                c.write_value(0xfe2ffd04, 0)
                start = time.monotonic()
                while c.read_value(0xfe240000) >> 8 != flag:
                    if time.monotonic() - start > a.timeout:
                        raise TimeoutError(f'{name}: DSP did not complete')
                    time.sleep(.1)
                c.write_value(0xfe2ffd04, 1)
                q.shot(out / (name + '.ppm'))
                dump = out / (name + '.rgb565')
                q.call('pmemsave', val=0x0c000000, size=WIDTH*HEIGHT*2, filename=str(dump))
                pixels = struct.unpack(f'>{WIDTH*HEIGHT}H', dump.read_bytes())
                mask = bytes(v == color for v in pixels)
                row = dict(name=name, color=color, flag=flag, pixels=sum(mask),
                           mask_sha256=hashlib.sha256(mask).hexdigest(),
                           program_sha256=hashlib.sha256(code).hexdigest(),
                           unexpected_pixels=sum(v not in (0xffff, color) for v in pixels),
                           elapsed=time.monotonic()-start)
                report['frames'].append(row)
                assert row['pixels'] == 5053 and row['mask_sha256'] == MASK_HASH, row
                assert row['unexpected_pixels'] == 0, row
                print(row, flush=True)
            report['passed'] = True
        except Exception as exc:
            report['error'] = repr(exc)
        finally:
            if c:
                c.close()
            if q:
                try:
                    q.call('quit')
                except (OSError, EOFError):
                    pass
                q.close()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    log = stderr.read_text(errors='replace')
    stats = [line for line in log.splitlines() if "'core': 0" in line and "'cycles': 475188" in line]
    report['zero_unknowns'] = len(stats) >= 2 and all("'unknowns': {}" in line and
                                                     "'transfers': 8192" in line for line in stats)
    report['passed'] = report['passed'] and report['zero_unknowns'] and proc.returncode == 0
    (out / 'report.json').write_text(json.dumps(report, indent=2))
    print(json.dumps(report, indent=2), flush=True)
    return report['passed']


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('qemu', 'kernel', 'spu-tools', 'out', 'plugin'):
        p.add_argument('--' + name, type=Path, required=True)
    p.add_argument('--seed', type=int, default=secrets.randbits(32))
    p.add_argument('--timeout', type=float, default=60)
    p.add_argument('--chunk', type=int, default=480)
    a = p.parse_args()
    if not 4 <= a.chunk <= 480 or a.chunk % 4:
        p.error('--chunk must be a multiple of four, 4..480')
    a.out = a.out.resolve()
    a.out.mkdir(parents=True, exist_ok=False)
    print('rend400 seed:', a.seed, flush=True)
    programs = assemble(a.spu_tools.resolve(), a.out, a.seed)
    return 0 if render(a, a.out, programs, *input_data(a.spu_tools.resolve())) else 1


if __name__ == '__main__':
    raise SystemExit(main())
