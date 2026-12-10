#!/usr/bin/env python3
"""Prepare input files only. Does not project or draw any vertices."""
import argparse,math,struct,json,subprocess,sys
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('upstream',type=Path);p.add_argument('out',type=Path);a=p.parse_args();a.out.mkdir(exist_ok=True,parents=True)
def q23(v):return (min(max(-0x800000,int(v*(1<<23))),0x7fffff)&0xffffff)<<8
def save(name,vals):(a.out/name).write_bytes(b''.join(struct.pack('>I',v) for v in vals))
model=[]
for line in (a.upstream/'data/points.csv').read_text().splitlines()[1:]:
 x,y,z=map(float,line.split(','));model.extend([x*.125,z*.125,y*.125])
n=len(model)//3;model+=model[-3:]*(-n%1024);ct=math.cos(math.pi/8);st=math.sin(math.pi/8)
save('x.bin',[len(model)//3//1024<<8]+[q23(v) for v in model]);save('y.bin',[q23(128/(i+.5)) for i in range(1024)]+[q23(v) for v in [1,0,0,0,ct,-st,0,st,ct,0,0,.3]])
(a.out/'white.bin').write_bytes(b'\xff'*(320*528*2));src=a.upstream/'programs/rend400.spu';modified=src.read_text().replace('STI IO[$FF59], #0000','STI IO[$FF59], #31').replace('STI X[$0000], #42','STI X[$0000], #73');assert modified!=src.read_text();(a.out/'derivative.spu').write_text(modified)
for name,source in [('original',src),('derivative',a.out/'derivative.spu')]:subprocess.run([sys.executable,str(a.upstream/'assembler/main.py'),str(source),str(a.out/(name+'.bin'))],check=True)
