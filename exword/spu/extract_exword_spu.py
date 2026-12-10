#!/usr/bin/env python3
"""Extract exact big-endian images from the supplied ROM32A.BIN layout."""
import argparse,hashlib,json
from pathlib import Path
LAYOUT=[[(0x13e144,0x2cc5),(0x149458,0x7729),(0x1670fc,0x794)],[(0x168f4c,0x2a6a),(0x1738f4,0x5f8),(0x1750d4,0x1e68)]]
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('rom',type=Path);p.add_argument('out',type=Path);p.add_argument('--compare',type=Path);a=p.parse_args();b=a.rom.read_bytes();assert len(b)==0x2000000,'expected 32 MiB ROM';rows=[]
 for core,images in enumerate(LAYOUT):
  d=a.out/f'dsp{core}';d.mkdir(parents=True,exist_ok=True)
  for name,(offset,n) in zip(('program.bin','xram32.bin','yram32.bin'),images):
   raw=b[offset:offset+4*n];assert len(raw)==4*n;row=dict(core=core,file=name,offset=hex(offset),words=n,bytes=len(raw),sha256=hashlib.sha256(raw).hexdigest());(d/name).write_bytes(raw)
   if a.compare:row['matches_reference']=raw==(a.compare/f'dsp{core}'/name).read_bytes();assert row['matches_reference']
   rows.append(row)
 print(json.dumps({'rom_sha256':hashlib.sha256(b).hexdigest(),'images':rows},indent=2))
if __name__=='__main__':main()
