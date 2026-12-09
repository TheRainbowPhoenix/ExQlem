#!/usr/bin/env python3
"""Build a Casio "Fugue" storage-memory image (\\fls0) from a FAT disk image.

    mkfugue.py disk.img fugue.bin [--sectors 242] [--reserve 10]

disk.img is a plain disk image with an MBR (first partition FAT16, as Casio's
OS expects: LBA 0 = MBR, partition start 29 on the fx-CP400).  The result is
sectors*128 KiB of NOR content: per physical sector a FINFO record, up to 30
4 KiB DATA records and a 4 KiB metadata page of 64-byte records (layout and
ECC/CRC exactly as bsp/classpad50/SRC/INC/classpad_fugue.h and
classpad_fuguewr.h).  A DETAIL record is written so Casio's OS (and the
classpad_fuguewr.h writer) can also write to the volume.  Clusters that are
all 0xFF are left out (they read as 0xFF anyway).

Use it with the machine:   -machine exword,nor-size=64,fls0=fugue.bin
(fls0-offset defaults to 0x1A20000, the volume's place in the NOR), or put it
into a persistent NOR image with mkflash.py.
"""
import argparse, struct, sys

COL = [0x15, 0x16, 0x19, 0x1A, 0x25, 0x26, 0x29, 0x2A]
SECTOR, PAGE, META, REC = 0x20000, 0x1000, 0x1F000, 64

def col_tab():
    ct, ot = [0] * 256, [0] * 256
    for b in range(256):
        c = odd = 0
        for j in range(8):
            if b >> j & 1:
                c ^= COL[j]; odd ^= 1
        ct[b], ot[b] = c, odd
    return ct, ot
CT, OT = col_tab()

def nib(r7, r1, k, order):
    s7 = s1 = 0
    n = 4 * k if order == 0 else 4 * (1 - k)
    for j in range(4):
        if r7 >> (n + j) & 1: s7 |= 1 << (2 * j)
        if r1 >> (n + j) & 1: s1 |= 2 << (2 * j)
    return (0xAA | s7) & (0x55 | s1)

def rec_ecc(m):
    r1 = r4 = r7 = 0xFF
    for i in range(37):
        b = m[i]; r4 ^= CT[b]
        if OT[b]: r1 ^= i; r7 ^= ~i & 0xFF
    return bytes([(r4 | 0xC0) & 0xFF, nib(r7, r1, 0, 0), nib(r7, r1, 1, 0)])

def slice_ecc(p):
    r1 = r7 = 0x1FF; r4 = 0xFF
    for i in range(512):
        b = p[i]; r4 ^= CT[b]
        if OT[b]: r1 ^= i; r7 ^= ~i & 0x1FF
    e0 = ((r4 & 0x3F) << 2) | ((r1 >> 8 & 1) << 1) | (r7 >> 8 & 1)
    return bytes([e0, nib(r7, r1, 0, 1), nib(r7, r1, 1, 1)])

def crc16(p):
    crc = 0xFFFF
    for b in p:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc

CRCT = []
for b in range(256):
    c = b << 8
    for _ in range(8):
        c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    CRCT.append(c)
def crc16(p):
    crc = 0xFFFF
    for b in p: crc = ((crc << 8) ^ CRCT[(crc >> 8) ^ b]) & 0xFFFF
    return crc

def build_record(kind, ver, lc, payload):
    m = bytearray(b'\xff' * REC)
    m[0] = kind; m[1] = 0x0F
    m[2:6] = struct.pack('>I', ver); m[6:8] = struct.pack('>H', lc)
    m[8:10] = struct.pack('>H', crc16(payload))
    for i in range(8): m[10 + 3 * i:13 + 3 * i] = slice_ecc(payload[i * 512:(i + 1) * 512])
    m[34:37] = b'ZZZ'
    m[37:40] = rec_ecc(m)
    return bytes(m)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('disk'); ap.add_argument('out')
    ap.add_argument('--sectors', type=int, default=242)
    ap.add_argument('--reserve', type=int, default=10, help='erased sectors left for the OS to write into')
    a = ap.parse_args()
    d = open(a.disk, 'rb').read()
    if len(d) % PAGE: d += b'\xff' * (PAGE - len(d) % PAGE)
    if d[510:512] != b'\x55\xaa': sys.exit('disk image has no MBR signature at LBA 0')
    clusters = [(i, d[i * PAGE:(i + 1) * PAGE]) for i in range(len(d) // PAGE)]
    clusters = [(i, c) for i, c in clusters if c != b'\xff' * PAGE]
    if clusters[0][0] != 0: sys.exit('LBA 0 must not be blank')
    usable = a.sectors - a.reserve
    need = -(-(len(clusters) + 1) // 30)          # + the DETAIL record
    if need > usable: sys.exit(f'{len(clusters)} clusters need {need} sectors, only {usable} available (--reserve {a.reserve})')
    out = bytearray(b'\xff' * (a.sectors * SECTOR))
    word0 = 0x7FFFFFFF
    detail = bytearray(b'\xff' * PAGE); detail[0:2] = b'\xff\xff'
    for s in range(a.sectors): detail[0x200 + 3 * s:0x203 + 3 * s] = b'\0\0\0'
    items = clusters + [('detail', bytes(detail))]
    for s in range(need):
        base = s * SECTOR
        word = word0 - s                          # later sectors were opened later: lower word
        fp = bytearray(b'\xff' * PAGE)
        for i in range(3):
            fp[8 * i:8 * i + 8] = struct.pack('>II', word, ~word & 0xFFFFFFFF)
        out[base:base + PAGE] = fp
        out[base + META:base + META + REC] = build_record(0x22, 0xFFFFFFFF, 0xFFFF, bytes(fp))
        for slot in range(1, 31):
            if not items: break
            lc, payload = items.pop(0)
            out[base + slot * PAGE:base + (slot + 1) * PAGE] = payload
            rec = build_record(0x88 if lc == 'detail' else 0x11, 0xFFFFFFFE, 0xFFFF if lc == 'detail' else lc, payload)
            out[base + META + slot * REC:base + META + (slot + 1) * REC] = rec
    open(a.out, 'wb').write(out)
    print(f'{a.out}: {a.sectors} sectors, {len(clusters)} clusters in {need} sectors, {a.sectors - need} erased')

main()
