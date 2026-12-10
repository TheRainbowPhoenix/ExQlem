#!/usr/bin/env python3
"""Generate and validate the original SPUtr smoke program/readback container."""
import argparse,hashlib,json,struct
from pathlib import Path
WORDS=(0x342a0010,0x35ff0010,0x374dff55,0x3cd80700)
EXPECTED=[(2,0x40,bytes.fromhex('00002a00')),(3,0x40,bytes.fromhex('ffffff00'))]
def fixture(root):
    p=Path(root)/'spu';(p/'out').mkdir(parents=True,exist_ok=True)
    raw=b'SPU2CTNR'+struct.pack('>I3I4I6I',3,1,0,16,*WORDS,0x12,0x40,4,0x13,0x40,4)
    f=p/'smoke.container.bin';f.write_bytes(raw);return f

def parse(raw):
    if len(raw)<12 or raw[:8]!=b'SPU2CTNR':raise ValueError('bad magic')
    n,=struct.unpack_from('>I',raw,8);pos=12;out=[]
    if n>(len(raw)-12)//12:raise ValueError('bad count')
    for _ in range(n):
        kind,offset,length=struct.unpack_from('>3I',raw,pos);pos+=12
        if kind not in (1,2,3) or offset%4 or length%4 or pos+length>len(raw):raise ValueError('bad record')
        out.append((kind,offset,raw[pos:pos+length]));pos+=length
    if pos!=len(raw):raise ValueError('trailing bytes')
    return out

def verify(path):
    b=Path(path).read_bytes();records=parse(b)
    return {'path':str(path),'bytes':len(b),'sha256':hashlib.sha256(b).hexdigest(),'records':[{'kind':k,'offset':hex(o),'data':d.hex()} for k,o,d in records],'passed':records==EXPECTED}

def main():
    p=argparse.ArgumentParser(description=__doc__);g=p.add_mutually_exclusive_group(required=True);g.add_argument('--fixture-root',type=Path);g.add_argument('--verify',type=Path);a=p.parse_args()
    if a.fixture_root:print(fixture(a.fixture_root));return 0
    r=verify(a.verify);print(json.dumps(r,indent=2));return 0 if r['passed'] else 1
if __name__=='__main__':raise SystemExit(main())
