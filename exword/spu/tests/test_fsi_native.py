#!/usr/bin/env python3
"""Native QEMU WAV backend smoke test (no SCIF and no ROM required).

Optional --rom uses the original DSP1 image and ROM-style beep command.
The host only loads binaries, sends the SH4 command and validates captures.
"""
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

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from dsptest import Program, elf, OUT
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from qmp import QMP


def store(p, addr, value):
    p.ld(1, addr)
    p.ld(0, value)
    p.op(0x2102)


def poll(p, addr, value, label):
    p.ld(1, addr)
    p.ld(2, value)
    p.label(label)
    p.op(0x6012, 0x3020)
    p.relative(0x8b00, label)


def guest(out, rom, pitch):
    p = Program()
    blobs = []
    if rom:
        raw = rom.read_bytes()
        for addr, offset, size, name in (
            (0xfe300000, 0x168f4c, 43432, 'pram'),
            (0xfe340000, 0x1738f4, 6112, 'xram'),
            (0xfe380000, 0x1750d4, 31136, 'yram'),
        ):
            assert offset + size <= len(raw)
            path = out / (name + '.bin')
            path.write_bytes(raw[offset:offset+size])
            blobs.append((addr, path))
        assert blobs[0][1].read_bytes()[:4] == bytes.fromhex('3b200008')
        frames = 4000
    else:
        # DSP code alone generates +/-0x40000, 96 stereo frames.
        words = [0x3b200008] + [0x3cd80700] * 7
        for i in range(96):
            words += [0x30640000 if i % 4 < 2 else 0x306c0000,
                      0x39850009, 0x39850009]
        words.append(0x3cd80700)
        path = out / 'pram.bin'
        path.write_bytes(struct.pack(f'>{len(words)}I', *words))
        blobs.append((0xfe300000, path))
        frames = 96
    for addr, value in (
        (0xa4150038, 0), (0xa4150008, 0), (0xa415003c, 0),
        (0xfe2ffc00, 0xff), (0xfe2ffc04, 0xff00),
        (0xfe2ffc10, 0xff), (0xfe2ffc14, 0xff00),
        (0xfe2ffc24, 0), (0xfe2ffc24, 0xf1),
        (0xfe2ffd00, 1), (0xfe3ffd00, 1),
        (0xfe2ffd04, 1), (0xfe3ffd04, 1),
        (0xfe2ffd00, 0), (0xfe3ffd00, 0),
        (0xfe3c0214, 0x111), (0xfe3c0000, 0x20),
        (0xfe3c0018, 0x1111), (0xfe3c0210, 1),
    ):
        store(p, addr, value)
    if rom:
        for addr, value in ((0xfe340000, 0x200000), (0xfe340004, 0x200000),
                            (0xfe2ffc28, 0x0cf00000), (0xfe3ffd38, 0x500001)):
            store(p, addr, value)
        store(p, 0xfe3ffd04, 0)
        poll(p, 0xfe3ffd38, 0x600000, 'boot')
        store(p, OUT, 0x600000)
        for i, value in enumerate((0x82000, 0, 0, 10, 0, 3, pitch, 160, 1)):
            store(p, 0xfe340000 + 4*i, value << 8)
        store(p, 0xfe3ffd38, 0x100009)
        store(p, 0xfe3ffd2c, 0x10000)
        poll(p, 0xfe3ffd38, 0x200009, 'start')
        store(p, OUT+4, 0x200009)
        p.ld(1, 0xfe3ffd3c)
        p.ld(2, 0x300000)
        p.ld(3, 0x100000)
        p.ld(4, 0xfe3ffd20)
        p.ld(5, 0xffffefff)
        p.ld(6, 0x200000)
        p.ld(7, 0xfe340080)
        p.ld(8, OUT+8)
        p.label('service')
        p.op(0x6012, 0x2029, 0x3030)
        p.relative(0x8b00, 'service')
        p.op(0x6072, 0x2802, 0x6042, 0x2059, 0x2402, 0x2162)
        i = len(p.code)
        p.op(0xa000 | (((p.labels['service']-(i*2+4))//2)&0xfff), 9)
    else:
        store(p, 0xfe3ffd04, 0)
    path = out / 'guest.elf'
    elf(path, p.finish(), bytes(0x200))
    return path, blobs, frames


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('qemu', 'plugin', 'out'):
        p.add_argument('--'+name, type=Path, required=True)
    p.add_argument('--rom', type=Path)
    p.add_argument('--pitch', type=int, choices=(19, 39), default=39)
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    kernel, blobs, frames = guest(out, a.rom, a.pitch)
    raw, wav = out/'dac.raw', out/'native.wav'
    env = dict(os.environ, SPU_START_MODE='vector', SPU_MAILBOX_IRQ='1',
               SPU_FSI_NATIVE='1', SPU_FSI_CHANNELS='2', SPU_FSI_RATE='16000',
               SPU_FSI_CLOCK_HZ='117964800', SPU_FSI_IRQ_VECTOR='1',
               SPU_FSI_CAPTURE_FRAMES=str(frames), SPU_FSI_CAPACITY='256')
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    command = [str(a.qemu.resolve()), '-M', 'exword,fsi-audiodev=fsi,fsi-sample-rate=16000',
               '-audiodev', f'wav,id=fsi,path={wav},out.frequency=16000,out.channels=2,out.format=s16',
               '-kernel', str(kernel), '-display', 'none', '-monitor', 'none',
               '-serial', 'null', '-qmp', f'tcp:127.0.0.1:{port},server=on,wait=off',
               '-icount', 'shift=4,sleep=on', '-no-reboot',
               '-plugin', str(a.plugin.resolve())]
    for addr, path in blobs:
        command += ['-device', f'loader,file={path},addr={addr:#x},force-raw=on']
    env['SPU_FSI_A_DAC'] = str(raw)
    report = {'command': command, 'stock': bool(a.rom), 'passed': False}
    q = None
    with (out/'stderr.log').open('w') as err:
        proc = subprocess.Popen(command, env=env, stderr=err)
        try:
            deadline = time.monotonic()+60
            while q is None:
                if proc.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('QEMU startup failed')
                try:
                    q = QMP(('127.0.0.1', port))
                except OSError:
                    time.sleep(.1)
            while not (raw.exists() and raw.stat().st_size >= 6*frames and
                       wav.exists() and wav.stat().st_size >= 44+max(8192, 4*frames+4096)):
                if proc.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('native audio capture timed out')
                time.sleep(.1)
            q.call('quit')
        finally:
            if q:
                q.close()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    data = raw.read_bytes()
    assert len(data) == 6*frames
    words = [int.from_bytes(data[i:i+3], 'big', signed=True)
             for i in range(0, len(data), 3)]
    amplitude = 83886 if a.rom else 0x40000
    half_period = (4 if a.pitch == 19 else 2) if a.rom else 2
    expected = [amplitude if (i//2)//half_period % 2 == 0 else -amplitude
                for i in range(2*frames)]
    assert words == expected, 'DSP PCM mismatch'
    with wave.open(str(wav), 'rb') as f:
        assert (f.getframerate(), f.getnchannels(), f.getsampwidth()) == (16000, 2, 2)
        pcm = f.readframes(f.getnframes())
    samples = [v for v, in struct.iter_unpack('<h', pcm)]
    first = next(i for i, v in enumerate(samples) if v)
    assert first % 2 == 0 and len(samples)-first >= len(expected)
    # QEMU's WAV sink uses 16-bit PCM. Allow one LSB for mixer rounding.
    assert all(abs(a-(b>>8)) <= 1 for a,b in zip(samples[first:], expected))
    log = (out/'stderr.log').read_text(errors='replace')
    assert "'unknowns': {}" in log and 'rejected=0' in log, log
    assert proc.returncode == 0, proc.returncode
    report.update(passed=True, frames=frames, pcm_sha256=hashlib.sha256(data).hexdigest(),
                  wav_frames=len(samples)//2, first_audio_frame=first//2,
                  native_wav_matches=True)
    (out/'report.json').write_text(json.dumps(report, indent=2))
    print(report)


if __name__ == '__main__':
    main()
