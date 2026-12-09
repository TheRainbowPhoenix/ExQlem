#!/usr/bin/env python3
"""Compose a NOR image for  -machine exword,nor=<image>[,nor-size=64].

    mkflash.py out.nor --size 32 --rom ROM32A.BIN [--fls0 fugue.bin --fls0-offset 0x1A20000]
    mkflash.py out.nor --size 64 --rom OS_02_01_7002.bin --fls0 fugue.bin

Everything not covered is 0xFF (erased NOR).  The result is a plain raw file
of exactly --size MiB; the machine programs and erases it in place.
"""
import argparse, sys

ap = argparse.ArgumentParser()
ap.add_argument('out')
ap.add_argument('--size', type=int, choices=(32, 64), default=32, help='NOR size in MiB')
ap.add_argument('--rom'); ap.add_argument('--rom-offset', type=lambda x: int(x, 0), default=0)
ap.add_argument('--fls0'); ap.add_argument('--fls0-offset', type=lambda x: int(x, 0), default=0x1A20000)
a = ap.parse_args()
img = bytearray(b'\xff' * (a.size << 20))
for path, off in ((a.rom, a.rom_offset), (a.fls0, a.fls0_offset)):
    if not path: continue
    d = open(path, 'rb').read()
    if off + len(d) > len(img): sys.exit(f'{path} ({len(d)} bytes at {off:#x}) does not fit {a.size} MiB')
    img[off:off + len(d)] = d
open(a.out, 'wb').write(img)
print(f'{a.out}: {a.size} MiB')
