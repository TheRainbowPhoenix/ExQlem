#!/usr/bin/env python3
"""Prepare stock boot and FFT inputs/manifests, without executing DSP instructions.
Needs user-provided extracted stock images. Stock boot uses unmodified images;
FFT test wrappers change only reset vector and append a call harness.
"""
import argparse,json,struct
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path);p.add_argument('out',type=Path);a=p.parse_args();r=a.stock.resolve();d=a.out.resolve();d.mkdir(parents=True,exist_ok=True)
def upload(addr,path):return {'address':hex(addr),'file':str(path)}
def wr(addr,value):return {'address':hex(addr),'value':hex(value)}
m={'start_mode':'vector','uploads':[],'writes':[],'release':[0,1],'poll':[]}
for i in [0,1]:
 base=0xfe200000+i*0x100000
 for name,off in [('program.bin',0),('xram32.bin',0x40000),('yram32.bin',0x80000)]:m['uploads'].append(upload(base+off,r/f'dsp{i}'/name))
 for off,v in [(0x40000,0xe00000),(0x40004,0x300000),(0xffd38,0x500000)]:m['writes'].append(wr(base+off,v))
 m['poll'].append(wr(base+0xffd38,0x600000))
m['writes'].append(wr(0xfe2ffc28,0x0cf00000));(d/'boot.json').write_text(json.dumps(m,indent=2))
r=r/'dsp0'
for n,pc in [(64,0x2142),(128,0x23d0)]:
 code=bytearray((r/'program.bin').read_bytes());assert len(code)<0x3000*4;code.extend(bytes(0x3000*4-len(code)));struct.pack_into('>I',code,0,0x3b203000)
 # LDI P0/P1/SP/FL; CALL.D stock routine; NOP; store R4; COM7=90; HALT.
 code+=struct.pack('>9I',0x30808000,0x30908100,0x32c00080,0x33200800,0x3b800000|pc,0xb5007e9c,0x38098200,0x375aff55,0x3cd80700);pp=d/f'pram{n}.bin';pp.write_bytes(code)
 x=bytearray((r/'xram32.bin').read_bytes());x.extend(bytes(0x8201*4-len(x)))
 for i in range(n):struct.pack_into('>I',x,(0x8000+i)*4,256<<8)
 xp=d/f'x{n}.bin';xp.write_bytes(x)
 m={'start_mode':'vector','uploads':[upload(0xfe200000,pp),upload(0xfe240000,xp),upload(0xfe280000,r/'yram32.bin')],'release':[0],'poll':[wr(0xfe2ffd54,0x5a)],'reads':[{'address':'0xfe260000','size':n*4,'file':'real.bin'},{'address':'0xfe260400','size':n*4,'file':'imag.bin'},{'address':'0xfe260800','size':4,'file':'exponent.bin'}]};(d/f'fft{n}.json').write_text(json.dumps(m,indent=2))
