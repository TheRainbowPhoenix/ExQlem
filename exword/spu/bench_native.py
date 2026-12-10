#!/usr/bin/env python3
"""Compare worker execution including effect marshalling, excluding QEMU/USB."""
import argparse,hashlib,json,math,struct,sys,time,types
from pathlib import Path
sys.modules.setdefault('qemu_phys',types.SimpleNamespace())
from spu_device import Core
from native_backend import NativeCore
from run_rend400 import q23

def cells(vals):
    b=q23(vals);return {i:v[0]>>8 for i,v in enumerate(struct.iter_unpack('>I',b))}
def main():
    p=argparse.ArgumentParser();p.add_argument('--program',type=Path,required=True);p.add_argument('--points',type=Path,required=True);p.add_argument('--out',type=Path,required=True);a=p.parse_args()
    prog=[w[0] for w in struct.iter_unpack('>I',a.program.read_bytes())];model=[]
    for line in a.points.read_text().splitlines()[1:]:
        x,y,z=map(lambda x:float(x)*.125,line.split(','));model.extend((x,z,y))
    model+=model[-3:]*(-(len(model)//3)%1024);x={k+1:v for k,v in cells(model).items()};x[0]=len(model)//3072
    t=math.pi/8;c=math.cos(t);s=math.sin(t);y=cells([128/(i+.5) for i in range(1024)]+[1.,0.,0.,0.,c,-s,0.,s,c,0.,0.,.3]);report={}
    for cls in (Core,NativeCore):
        d=cls(0,prog.copy(),x.copy(),y.copy(),{});h=hashlib.sha256();start=time.perf_counter();count=0
        while not d.stopped and d.x[0]!=42:
            for e in d.grant(2048):
                if e[0]=='BT_WRITE':h.update(struct.pack('>III',*e[1:]));count+=1
            if time.perf_counter()-start>120:raise RuntimeError('timeout')
        dur=time.perf_counter()-start;report[cls.__name__]=dict(seconds=dur,cycles=d.executed,bus_writes=count,done=d.x[0],digest=h.hexdigest(),unknowns=dict(d.unknowns),stats=d.native_stats() if hasattr(d,'native_stats') else {})
        if hasattr(d,'close'):d.close()
    r,n=report['Core'],report['NativeCore'];report['speedup']=r['seconds']/n['seconds'];report['passed']=all(r[k]==n[k] for k in ('cycles','bus_writes','done','digest','unknowns')) and r['done']==42 and not r['unknowns'];a.out.write_text(json.dumps(report,indent=2));print(json.dumps(report,indent=2));return not report['passed']
if __name__=='__main__':raise SystemExit(main())
