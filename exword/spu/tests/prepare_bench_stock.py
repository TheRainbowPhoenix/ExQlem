#!/usr/bin/env python3
"""Create raw input fixtures from a locally supplied stock DSP0 image set.
The original PRAM is unchanged, with a HALT return sentinel appended.
No firmware files are redistributed with the benchmark package.
"""
import argparse,math,random,struct
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path);p.add_argument('out',type=Path);a=p.parse_args();d=a.stock/'dsp0';o=a.out;o.mkdir(exist_ok=True,parents=True);pram=(d/'program.bin').read_bytes();assert len(pram)<0x4000*4;(o/'stock.bin').write_bytes(pram.ljust(0x4000*4,b'\0')+struct.pack('>I',0x3cd80700));(o/'y.bin').write_bytes((d/'yram32.bin').read_bytes());x=bytearray((d/'xram32.bin').read_bytes().ljust(0x8200*4,b'\0'))
for j in range(128):
 for addr,v in [(0x8000+j,int(256*math.cos(2*math.pi*j*3/128))),(0x8100+j,int(256*math.sin(2*math.pi*j*3/128)))]:struct.pack_into('>I',x,addr*4,(v&0xffffff)<<8)
(o/'fft.bin').write_bytes(x);x=bytearray((d/'xram32.bin').read_bytes().ljust(0xe000*4,b'\0'));r=random.Random(7305)
for j in range(512):
 v=r.randrange(-65536,65536);struct.pack_into('>II',x,(0x8000+2*j)*4,(v&0xffffff)<<8,((v>>24)&0xffffff)<<8)
(o/'mdct.bin').write_bytes(x)
