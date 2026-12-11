#!/usr/bin/env python3
"""Boot the stock ROM to the library, then run the ROM's own SPU2 init and
DSP1 beep start (0x80061334, 0x80061988 -- the same calls RRDMP's 'B' mode
makes) from a RAM stub, with the native FSI sink writing a WAV.

    tools/spu_beep.py --qemu build/qemu-system-sh4eb --plugin build/exword/spu/spu_plugin.so \
        --rom ROM32A.BIN --store STORE --nand nand.img --out beep.wav [--rate 16000] [--secs 20]

Needs gdb-multiarch and binutils-sh4-linux-gnu.  Prints the plugin's SPU log.
Set SPU_ACCEPT_BANKS=1 to let the plugin start DSP0 with the ROM's bank profile.
"""
import argparse, json, os, socket, subprocess, sys, tempfile, time

STUB = bytes.fromhex('d003400b0009d003400b0009affe00098006133480061988')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--qemu', default='build/qemu-system-sh4eb')
    ap.add_argument('--plugin', default='build/exword/spu/spu_plugin.so')
    ap.add_argument('--rom', required=True)
    ap.add_argument('--store', required=True)
    ap.add_argument('--nand', required=True)
    ap.add_argument('--out', default='beep.wav')
    ap.add_argument('--rate', default='16000')
    ap.add_argument('--secs', type=float, default=20)
    a = ap.parse_args()
    tmp = tempfile.mkdtemp()
    sock = tmp + '/qmp'
    open(tmp + '/stub.bin', 'wb').write(STUB)
    open(tmp + '/stub.gdb', 'w').write(f"""set pagination off
set architecture sh4a
set endian big
target remote :1237
restore {tmp}/stub.bin binary 0x8cf00000
set $sr = (($sr & ~0x10000000) | 0xf0)
set $pc = 0x8cf00000
set $r15 = 0x8cf0ff00
detach
""")
    env = dict(os.environ, SPU_FSI_NATIVE='1', SPU_FSI_CHANNELS='2', SPU_FSI_RATE=a.rate,
               SPU_FSI_CLOCK_HZ='117964800', SPU_FSI_IRQ_VECTOR='1', SPU_MAILBOX_IRQ='1',
               SPU_START_MODE='vector')
    opts = (f'exword,rom={a.rom},fsmirror={a.store},fsmirror-overlay={tmp}/ovl,nand={a.nand},'
            f'nand-class=6,nand-spb=1024,nand-id=0x98d7000200,fsi-audiodev=fsi,fsi-sample-rate={a.rate}')
    p = subprocess.Popen([a.qemu, '-machine', opts, '-display', 'none', '-serial', 'null',
                          '-qmp', f'unix:{sock},server,nowait', '-gdb', 'tcp::1237',
                          '-audiodev', f'wav,id=fsi,path={a.out},out.frequency={a.rate},out.channels=2,out.format=s16',
                          '-plugin', a.plugin], env=env)
    try:
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.1)
        s = socket.socket(socket.AF_UNIX)
        s.connect(sock)
        f = s.makefile('rw')
        f.readline()

        def cmd(c, **kw):
            f.write(json.dumps({'execute': c, 'arguments': kw}) + '\n')
            f.flush()
            while True:
                r = json.loads(f.readline())
                if 'return' in r or 'error' in r:
                    return r

        def key(k):
            for d in (True, False):
                cmd('input-send-event', events=[{'type': 'key', 'data': {'down': d, 'key': {'type': 'qcode', 'data': k}}}])
                time.sleep(0.3 if d else 4)

        cmd('qmp_capabilities')
        time.sleep(60)  # first boot wizard + library
        for _ in range(3):
            key('ret')
        cmd('stop')
        subprocess.run(['gdb-multiarch', '-batch', '-nx', '-x', tmp + '/stub.gdb'], check=True)
        cmd('cont')
        time.sleep(a.secs)
        cmd('quit')
    finally:
        try:
            p.wait(5)
        except Exception:
            p.kill()
    print('wav bytes:', os.path.getsize(a.out), '(44 = header only, no audio frames)')


if __name__ == '__main__':
    sys.exit(main())
