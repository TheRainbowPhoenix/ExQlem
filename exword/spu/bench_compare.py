#!/usr/bin/env python3
"""Run supplied benchmark executables on raw PRAM/X/Y fixtures. All DSP work
is in the C binary; this script only orchestrates and checks signatures."""
import argparse,json,random,statistics,subprocess
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--bin-dir',type=Path,required=True);p.add_argument('--render-fixture',type=Path,required=True);p.add_argument('--stock-fixture',type=Path,required=True);p.add_argument('--out',type=Path,required=True);p.add_argument('--rounds',type=int,default=3);a=p.parse_args();b=a.bin_dir.resolve();r=a.render_fixture.resolve();s=a.stock_fixture.resolve();variants=['baseline','final','final-sse41','final-simd','final-native','final-pgo'];workloads={'render':[r/'original.bin',r/'x.bin',r/'y.bin',0,15,600000],'fft128':[s/'stock.bin',s/'fft.bin',s/'y.bin','0x23d0',60,100000,'8:0x8000','9:0x8100','47:0x80','48:0x4000','50:0x800'],'mdct512':[s/'stock.bin',s/'mdct.bin',s/'y.bin','0x2265',60,100000,'8:0x8000','9:0x8800','47:0x80','48:0x4000','50:0x800']};report={k:{v:[] for v in variants} for k in workloads};rng=random.Random(7305)
for i in range(a.rounds):
 jobs=[(w,v) for w in workloads for v in variants];rng.shuffle(jobs)
 for w,v in jobs:
  z=json.loads(subprocess.check_output([str(b/v),*map(str,workloads[w])],text=True));report[w][v].append(z);print(i,w,v,z['median_ns'],z['signature'],flush=True)
summary={}
for w,vs in report.items():
 sig={(z['signature'],z['cycles'],z['fetches'],z['transfers'],z['stop']) for rs in vs.values() for z in rs};assert len(sig)==1,(w,sig);base=statistics.median(z['median_ns'] for z in vs['baseline']);summary[w]={v:{'median_ns':statistics.median(z['median_ns'] for z in rs),'speedup':base/statistics.median(z['median_ns'] for z in rs),'signature':rs[0]['signature'],'cycles':rs[0]['cycles'],'fetches':rs[0]['fetches'],'transfers':rs[0]['transfers']} for v,rs in vs.items()}
a.out.write_text(json.dumps({'cpu':'Intel Xeon Platinum 8370C','compiler':'GCC 14.2.0','rounds':a.rounds,'timed':'process CPU time, execution plus ordered-effect hashing and SDRAM bus writes, not setup or final-state hashing','summary':summary,'runs':report,'passed':True},indent=2)+'\n');print(json.dumps(summary,indent=2))
