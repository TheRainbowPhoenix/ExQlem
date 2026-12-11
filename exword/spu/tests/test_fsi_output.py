#!/usr/bin/env python3
"""Exercise the actual Exword FSI -> native QEMU WAV backend.

Default input is a ROM-free DSP instruction fixture; optionally load the stock
DSP1 image and replay the ROM's beep mailbox command. The host checks captured
samples only, and never generates audio for the emulated peripheral.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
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

RATE = 16000
FRAMES = 4000
MASK = 0xffffff


def store(p, address, value):
    p.ld(1, address)
    p.ld(0, value)
    p.op(0x2102)


def poll(p, address, value, label):
    p.ld(1, address)
    p.ld(2, value)
    p.label(label)
    p.op(0x6012, 0x3020)
    p.relative(0x8b00, label)


def make_guest(out, stock, pitch):
    p = Program()
    # Existing verified SPU firmware-loading bank/reset profile.
    for address, value in (
        (0xa4150038, 0), (0xa4150008, 0), (0xa415003c, 0),
        (0xfe2ffc00, 0xff), (0xfe2ffc04, 0xff00),
        (0xfe2ffc10, 0xff), (0xfe2ffc14, 0xff00),
        (0xfe2ffc24, 0), (0xfe2ffc24, 0xf1),
        (0xfe2ffd00, 1), (0xfe3ffd00, 1),
        (0xfe2ffd04, 1), (0xfe3ffd04, 1),
        (0xfe2ffd00, 0), (0xfe3ffd00, 0),
    ):
        store(p, address, value)
    if stock:
        store(p, 0xfe340000, 0x200000)
        store(p, 0xfe340004, 0x200000)
        store(p, 0xfe2ffc28, 0x0cf00000)
        store(p, 0xfe3ffd38, 0x500001)
    store(p, 0xfe3ffd04, 0)
    if stock:
        poll(p, 0xfe3ffd38, 0x600000, 'boot')
        store(p, OUT, 0x600000)
        for i, value in enumerate((0x82000, 0, 0, 10, 0, 3, pitch, 160, 1)):
            store(p, 0xfe340000 + 4*i, value << 8)
        store(p, 0xfe3ffd38, 0x100009)
        store(p, 0xfe3ffd2c, 0x10000)
        poll(p, 0xfe3ffd38, 0x200009, 'start')
        store(p, OUT+4, 0x200009)
        # ROM-style reply acknowledgement; continue servicing mailbox replies.
        for reg, value in enumerate((0xfe3ffd3c, 0x300000, 0x100000,
                                     0xfe3ffd20, 0xffffefff, 0x200000,
                                     0xfe340080, OUT+8), 1):
            p.ld(reg, value)
        p.label('service')
        p.op(0x6012, 0x2029, 0x3030)
        p.relative(0x8b00, 'service')
        p.op(0x6072, 0x2802, 0x6042, 0x2059, 0x2402, 0x2162)
        i = len(p.code)
        p.op(0xa000 | (((p.labels['service'] - (i*2+4)) // 2) & 0xfff), 9)
    else:
        store(p, OUT, 0x46534921)
    guest = out / 'guest.elf'
    elf(guest, p.finish(), bytes(4))
    return guest


def expected_words(stock, pitch):
    if not stock:
        return [v & MASK for v in (0x12300, -0x23400, -0x12300, 0x23400)] * (FRAMES//2)
    half = 4 if pitch == 19 else 2
    return [v & MASK for i in range(FRAMES)
            for v in ([83886] * 2 if (i // half) % 2 == 0 else [-83886] * 2)]


def wait_for(predicate, process, timeout, message):
    deadline = time.monotonic() + timeout
    while not predicate():
        if process.poll() is not None:
            raise RuntimeError(f'QEMU exited early: {process.returncode}')
        if time.monotonic() >= deadline:
            raise TimeoutError(message)
        time.sleep(.05)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('qemu', 'plugin', 'out'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--stock', type=Path, help='Local extracted stock DSP1 directory')
    parser.add_argument('--pitch', type=int, choices=(19, 39), default=39)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    guest = make_guest(out, args.stock, args.pitch)
    if args.stock:
        images = [(0xfe300000, args.stock / 'program.bin'),
                  (0xfe340000, args.stock / 'xram32.bin'),
                  (0xfe380000, args.stock / 'yram32.bin')]
    else:
        fixture = Path(__file__).parent / 'fixtures/fsi_stream.hex'
        binary = out / 'fsi_stream.bin'
        binary.write_bytes(bytes.fromhex(fixture.read_text()))
        images = [(0xfe300000, binary)]
    with socket.socket() as reserve:
        reserve.bind(('127.0.0.1', 0))
        port = reserve.getsockname()[1]
    raw = out / 'fsi-dac.raw'
    wav = out / 'native.wav'
    env = dict(os.environ, SPU_START_MODE='vector', SPU_FSI_AUDIO='fsi',
               SPU_FSI_A_DAC=str(raw), SPU_FSI_AUDIO_FRAMES=str(FRAMES),
               SPU_FSI_CAPTURE_FRAMES=str(FRAMES), SPU_FSI_CHANNELS='2',
               SPU_FSI_RATE=str(RATE), SPU_FSI_IRQ_BIT='0',
               SPU_FSI_IRQ_VECTOR='1', SPU_FSI_THRESHOLD='32',
               SPU_FSI_CAPACITY='256', SPU_MAILBOX_IRQ='1',
               SPU_CPU_HZ='58982400', SPU_PLL1_HZ='117964800',
               SPU_FSI_CLOCK_HZ='117964800')
    command = [str(args.qemu.resolve()), '-M', 'exword', '-kernel', str(guest),
               '-display', 'none', '-monitor', 'none', '-serial', 'null',
               '-qmp', f'tcp:127.0.0.1:{port},server=on,wait=off', '-no-reboot',
               '-audiodev', f'wav,id=fsi,path={wav},out.frequency={RATE},out.channels=2,out.format=s16',
               '-plugin', str(args.plugin.resolve())]
    for address, filename in images:
        command += ['-device', f'loader,file={filename.resolve()},addr={address:#x},force-raw=on']
    report = dict(machine='exword', stock=bool(args.stock), pitch=args.pitch,
                  command=command, passed=False)
    q = None
    with (out / 'stderr.log').open('w') as err:
        proc = subprocess.Popen(command, env=env, stderr=err)
        try:
            deadline = time.monotonic() + 30
            while q is None:
                try:
                    q = QMP(('127.0.0.1', port))
                except OSError:
                    if proc.poll() is not None or time.monotonic() >= deadline:
                        raise
                    time.sleep(.05)
            wait_for(lambda: raw.exists() and raw.stat().st_size == FRAMES*6,
                     proc, 60, 'FSI DAC capture did not complete')
            # WAV is QEMU's own backend; its stdio buffer may retain the last block.
            wait_for(lambda: wav.exists() and wav.stat().st_size >= FRAMES*4-4096,
                     proc, 20, 'native audio backend did not receive data')
            time.sleep(.8)
            q.call('pmemsave', val=OUT & 0x1fffffff, size=12,
                   filename=str(out / 'mailbox.bin'))
            report['guest_mailbox'] = [hex(v) for v, in struct.iter_unpack(
                '>I', (out / 'mailbox.bin').read_bytes())]
            if args.stock:
                assert report['guest_mailbox'][:2] == ['0x600000', '0x200009']
            else:
                assert report['guest_mailbox'][0] == '0x46534921'
        except Exception as exc:
            report['error'] = repr(exc)
        finally:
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
    try:
        log = (out / 'stderr.log').read_text(errors='replace')
        data = raw.read_bytes()
        expected = expected_words(args.stock, args.pitch)
        expect_raw = b''.join(v.to_bytes(3, 'big') for v in expected)
        expect_pcm = b''.join((v >> 8).to_bytes(2, 'little') for v in expected)
        with wave.open(str(wav), 'rb') as stream:
            report['wav_format'] = [stream.getframerate(), stream.getnchannels(),
                                    stream.getsampwidth(), stream.getnframes()]
            pcm = stream.readframes(stream.getnframes())
        report.update(raw_sha256=hashlib.sha256(data).hexdigest(),
                      native_sha256=hashlib.sha256(pcm).hexdigest(),
                      raw_exact=data == expect_raw, native_exact=pcm == expect_pcm)
        match = re.search(r'SPU: native audio frames=(\d+) dropped=(\d+)', log)
        report['native_frames'] = int(match[1]) if match else -1
        report['native_dropped'] = int(match[2]) if match else -1
        match = re.search(r'SPU: DAC0 frames=\d+ silent=\d+ irqs=(\d+) entries=(\d+)', log)
        report['fifo_irqs'] = int(match[1]) if match else -1
        report['irq_entries'] = int(match[2]) if match else -1
        report['passed'] = ('error' not in report and proc.returncode == 0 and
                            report['raw_exact'] and report['native_exact'] and
                            report['wav_format'] == [RATE, 2, 2, FRAMES] and
                            report['native_frames'] == FRAMES and report['native_dropped'] == 0 and
                            0 < report['irq_entries'] < 2000 and
                            'captured_silent_words=0' in log and "'unknowns': {}" in log)
    except Exception as exc:
        report['validation_error'] = repr(exc)
    (out / 'report.json').write_text(json.dumps(report, indent=2))
    print(json.dumps(report, indent=2))
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
