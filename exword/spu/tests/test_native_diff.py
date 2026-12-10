#!/usr/bin/env python3
"""Deterministic register and memory differential tests versus Python oracle.
No silicon-accuracy claim beyond the supplied oracle. Native errors fail.
"""
import argparse,ctypes as C,json,random,time
import isa,dsp_emu
import native_backend as n

HALT=0x3cd80700

def compare(words,seed):
    rng=random.Random(seed)
    ref=dsp_emu.DSP(words+[HALT]);p=n.new()
    try:
        for k,w in enumerate(words+[HALT]):
            n.word_c(p,k,w)
        # Equal physical register states. seed via reference normalization.
        for c in range(4,64):
            v=rng.getrandbits(24)
            if 8<=c<16 or 24<=c<28 or 44<=c<48:v=rng.randrange(0x100,0x900)
            ref._w_cell(c,v,False);n.setcell(p,c,v)
        for sp,mem in enumerate((ref.x,ref.y)):
            for k in sorted({k for c in [*range(8,16),*range(24,28),47] for k in range((ref._cell(c>>3,c&7)&65535)-64,(ref._cell(c>>3,c&7)&65535)+5) if 0<=k<65536}):
                v=rng.getrandbits(24);mem[k]=v;n.setmem(p,sp,k,v)
        # Unmapped IO addresses may be sampled; no BTCTRL chosen by these seeds.
        ref.run(maxsteps=len(words)+2)
        ne=n.run(p,100)
        if n.stat(p,5)!=1:return {'stop':n.stat(p,5),'error':n.stat(p,6),'word':hex(n.stat(p,7))}
        cells=[ref._cell(c>>3,c&7) for c in range(64)]
        act=[n.cell(p,c) for c in range(64)]
        if cells!=act:return {'cells':[(i,hex(a),hex(b)) for i,(a,b) in enumerate(zip(cells,act)) if a!=b]}
        eff=n.effects(p)
        actual=[(n.NAMES[eff[i].sp],eff[i].addr,eff[i].value) for i in range(ne)]
        if actual!=ref.mem_writes:return {'writes_ref':ref.mem_writes,'writes_native':actual}
        if ref.unknowns:return {'reference_unknowns':dict(ref.unknowns)}
    finally:n.free(p)
    return None

def main():
    p=argparse.ArgumentParser();p.add_argument('--cases',type=int,default=2000);p.add_argument('--seed',type=int,default=7305);p.add_argument('--out');p.add_argument('--mode',choices=['mac','alu','move','mixed'],default='mixed');a=p.parse_args();rng=random.Random(a.seed);t=time.monotonic();fail=[];skip=0;ok=0
    for i in range(a.cases):
        if a.mode=='mac':words=[rng.randrange(0xc0,0x100)<<24|rng.randrange(512)<<15|isa.NO_MOVE for _ in range(2)]
        elif a.mode=='alu':words=[rng.choice(list(isa.ALU_OPS))<<24|rng.randrange(512)<<15|isa.NO_MOVE]
        elif a.mode=='move':words=[0xb5000000|rng.randrange(32768)]
        else:words=[rng.randrange(0xc0,0x100)<<24|rng.randrange(512)<<15|rng.randrange(32768),rng.choice(list(isa.ALU_OPS)+list(range(0xc0,0x100))+[0xb5])<<24|rng.randrange(512)<<15|rng.randrange(32768)]
        try:err=compare(words,a.seed+i)
        except n.Unsupported:skip+=1;continue
        if err:
            fail.append({'case':i,'seed':a.seed+i,'words':[hex(w) for w in words],**err})
            if len(fail)<=5:print(fail[-1],flush=True)
        else:ok+=1
    report={'mode':a.mode,'cases':a.cases,'passed':ok,'skipped':skip,'failed':len(fail),'elapsed_seconds':time.monotonic()-t,'failures':fail[:50]};print(json.dumps({k:v for k,v in report.items() if k!='failures'},indent=2));
    if a.out:open(a.out,'w').write(json.dumps(report,indent=2))
    return int(bool(fail))
if __name__=='__main__':raise SystemExit(main())
