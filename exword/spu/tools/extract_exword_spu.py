#!/usr/bin/env python3
"""Extract matching stock SPU images from either known 32 MiB Exword ROM."""
import argparse
import hashlib
import json
from pathlib import Path

LAYOUTS = {
    'ROM32A': [(0x13e144, 0x149458, 0x1670fc), (0x168f4c, 0x1738f4, 0x1750d4)],
    'CY436': [(0x1604cc, 0x16b7e0, 0x189484), (0x18b2d4, 0x195c7c, 0x19745c)],
}
WORDS = [(0x2cc5, 0x7729, 0x794), (0x2a6a, 0x5f8, 0x1e68)]
NAMES = ('program.bin', 'xram32.bin', 'yram32.bin')
HASHES = (
    '77cd21fd32d974e6f4f36d9be4782c4a4351d2f0c9c25dd969f1ec3a9441e68b',
    '09a3603a4ae365edd6d10bbb1b3d32197dd18d2115c065a15c0662d6799fb5d4',
    '008cc7c73e79c51cad4f5d864ecbdde151c9c34062afba76ffe202e308398ecf',
    'd6bd42375c27fdfa0e7b721e9a0aee33fe6cccd2c597e13cae6f2cfe85473d5c',
    'd8ce2053bb7d4be2ce3ef110abba4788c6617c871a2d062c4a7d6808d25d5322',
    'bc78a6762a27b18f75c387b6f7bd7b3adcdaa1978984c99225abd528b60562ad',
)


def extract(rom, layout):
    return [(core, name, offset, rom[offset:offset+4*words])
            for core, offsets in enumerate(LAYOUTS[layout])
            for name, offset, words in zip(NAMES, offsets, WORDS[core])]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('rom', type=Path)
    p.add_argument('out', type=Path)
    p.add_argument('--compare', type=Path)
    p.add_argument('--layout', choices=LAYOUTS, help='Explicit layout for an unknown firmware revision')
    a = p.parse_args()
    rom = a.rom.read_bytes()
    if len(rom) != 0x2000000:
        p.error('expected 32 MiB ROM')
    def known(images):
        return tuple(hashlib.sha256(raw).hexdigest() for _, _, _, raw in images) == HASHES

    candidates = [k for k in LAYOUTS if known(extract(rom, k))]
    layout = a.layout or (candidates[0] if len(candidates) == 1 else None)
    if layout is None:
        p.error('unknown firmware; use --layout only after verifying the offsets')
    images = extract(rom, layout)
    rows = []
    for core, name, offset, raw in images:
        row = dict(core=core, file=name, offset=hex(offset), words=len(raw)//4,
                   bytes=len(raw), sha256=hashlib.sha256(raw).hexdigest())
        if a.compare:
            row['matches_reference'] = raw == (a.compare/f'dsp{core}'/name).read_bytes()
            if not row['matches_reference']:
                p.error(f'reference mismatch: DSP{core}/{name}')
        rows.append(row)
    for core, name, _, raw in images:
        d = a.out/f'dsp{core}'
        d.mkdir(parents=True, exist_ok=True)
        (d/name).write_bytes(raw)
    print(json.dumps({'layout': layout, 'known_firmware': known(images),
                      'rom_sha256': hashlib.sha256(rom).hexdigest(), 'images': rows}, indent=2))


if __name__ == '__main__':
    main()
