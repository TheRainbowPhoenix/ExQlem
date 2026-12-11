#!/usr/bin/env python3
"""mksd.py out.img file[=NAME] ... : 64 MiB SD image, MBR + FAT32 partition at 1 MiB (needs mtools)."""
import struct, subprocess, sys, os
out = sys.argv[1]; size = 64 << 20; first = 2048
with open(out, 'wb') as f: f.truncate(size)
nsec = size // 512 - first
mbr = bytearray(512)
mbr[446:462] = struct.pack('<B3sB3sII', 0x80, b'\x00\x02\x00', 0x0c, b'\xfe\xff\xff', first, nsec)
mbr[510:512] = b'\x55\xaa'
with open(out, 'r+b') as f: f.write(mbr)
img = out + '@@1M'
subprocess.run(['mformat', '-i', img, '-F', '-v', 'EXWORD', '::'], check=True)
for a in sys.argv[2:]:
    src, _, name = a.partition('=')
    subprocess.run(['mcopy', '-i', img, src, '::' + (name or os.path.basename(src))], check=True)
