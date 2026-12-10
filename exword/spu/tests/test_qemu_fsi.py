#!/usr/bin/env python3
"""ROM-free DSP-to-FSI-to-QEMU WAV test, without SCIF or host PCM upload."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import time
import wave

# Reuse the SH4 ELF/literal builder used by the normal bare-metal tests.
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from dsptest import DATA, Program, elf

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from qmp import QMP

RATE = 8000
FRAMES = 128


def make_fixture(path):
    # The DSP computes each sample from an immediate. No X/Y PCM is uploaded.
    words, pcm = [], []
    for i in range(FRAMES):
        for period, amplitude in ((20, 0x40000), (32, 0x60000)):
            value = amplitude if i % period < period // 2 else -amplitude
            words += [0x30600000 | (value & 0xfffff), 0x39850009]
            pcm.append(value >> 8)
    words.append(0x3cd80700)  # HALT; the clocked FIFO must continue to drain.
    data = struct.pack(f'>{len(words)}I', *words)
    p = Program()
    for address, value in ((0xa4150038, 0), (0xa4150008, 0), (0xa415003c, 0),
                           (0xfe2ffc00, 0xff), (0xfe2ffc04, 0xff00),
                           (0xfe2ffc10, 0xff), (0xfe2ffc14, 0xff00),
                           (0xfe2ffc24, 0), (0xfe2ffc24, 0xf1),
                           (0xfe3ffd00, 1), (0xfe3ffd04, 1),
                           (0xfe3ffd00, 0)):
        p.ld(1, address)
        p.ld(0, value)
        p.op(0x2102)  # MOV.L R0,@R1
    p.flush_literals()
    p.ld(1, DATA)
    p.ld(2, 0xfe300000)
    p.ld(3, len(words))
    p.label('upload')
    p.op(0x6016, 0x2202, 0x7204, 0x4310)  # MOV.L @R1+,R0; store; advance; DT R3
    p.relative(0x8b00, 'upload')  # BF
    p.ld(1, 0xfe3ffd04)
    p.op(0xe000, 0x2102)
    elf(path, p.finish(), data)
    return pcm


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('qemu', 'plugin', 'out'):
        p.add_argument('--' + name, type=Path, required=True)
    p.add_argument('--dac-only', action='store_true', help='Test against a pre-speaker QEMU build')
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    expected = make_fixture(out / 'fsi.elf')
    raw = out / 'dac.raw'
    wav = out / 'speaker.wav'
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    env = dict(os.environ, SPU_START_MODE='legacy', SPU_FSI_CORE='1',
               SPU_FSI_CAPACITY=str(FRAMES * 2), SPU_FSI_CHANNELS='2',
               SPU_FSI_A_DAC=str(raw), SPU_FSI_RATE=str(RATE),
               SPU_FSI_CLOCK_HZ='117964800', SPU_FSI_CAPTURE_FRAMES=str(FRAMES),
               SPU_FSI_A_SPEAKER='0' if a.dac_only else '1')
    machine = 'exword' if a.dac_only else 'exword,fsi-audiodev=fsi,fsi-rate=8000,fsi-channels=2'
    cmd = [str(a.qemu.resolve()), '-M', machine, '-kernel', str(out / 'fsi.elf'),
           '-display', 'none', '-monitor', 'none', '-serial', 'null', '-no-reboot',
           '-plugin', str(a.plugin.resolve()), '-qmp',
           f'tcp:127.0.0.1:{port},server=on,wait=off', '-S']
    if not a.dac_only:
        cmd += ['-audiodev', f'wav,id=fsi,path={wav},out.frequency={RATE},'
                'out.channels=2,out.format=s16,out.mixing-engine=off']
    report = {'passed': False, 'command': cmd, 'frames': FRAMES}
    q = None
    with (out / 'stderr.log').open('w') as err:
        proc = subprocess.Popen(cmd, stderr=err, env=env)
        try:
            deadline = time.monotonic() + 30
            while q is None and time.monotonic() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError(f'QEMU exited: {proc.returncode}')
                try:
                    q = QMP(('127.0.0.1', port))
                except OSError:
                    time.sleep(.1)
            if q is None:
                raise TimeoutError('QMP')
            q.call('cont')
            deadline = time.monotonic() + 30
            while not raw.exists() or raw.stat().st_size < FRAMES * 6:
                if proc.poll() is not None or time.monotonic() > deadline:
                    raise TimeoutError('DSP DAC capture')
                time.sleep(.05)
            # Keep virtual time running long enough for the native WAV sink.
            time.sleep(.5)
            try:
                q.call('quit')
            except EOFError:
                pass
        except Exception as exc:
            report['error'] = repr(exc)
        finally:
            if q:
                q.close()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    try:
        actual = raw.read_bytes()
        want = b''.join((v << 8 & 0xffffff).to_bytes(3, 'big') for v in expected)
        assert actual == want, (len(actual), len(want), actual[:24].hex(), want[:24].hex())
        report['dac_sha256'] = hashlib.sha256(actual).hexdigest()
        assert proc.returncode == 0
        if not a.dac_only:
            with wave.open(str(wav), 'rb') as f:
                assert (f.getframerate(), f.getnchannels(), f.getsampwidth()) == (RATE, 2, 2)
                data = f.readframes(f.getnframes())
            want16 = struct.pack(f'<{len(expected)}h', *expected)
            # QEMU can append zero frames as the backend drains its queue,
            # but all DSP-generated frames must occur consecutively and exactly.
            offset = data.find(want16)
            assert offset >= 0 and offset % 4 == 0, (len(data), data[:32].hex())
            assert not any(data[:offset] + data[offset+len(want16):]), 'unexpected nonzero PCM'
            report.update(wav_frames=len(data)//4, matching_frames=FRAMES,
                          wav_sha256=hashlib.sha256(data).hexdigest())
        assert 'overflow=0' in (out / 'stderr.log').read_text(errors='replace')
        report['passed'] = 'error' not in report
    except Exception as exc:
        report['validation_error'] = repr(exc)
    (out / 'report.json').write_text(json.dumps(report, indent=2))
    print(json.dumps(report, indent=2))
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
