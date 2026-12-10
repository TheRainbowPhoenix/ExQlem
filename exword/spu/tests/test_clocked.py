#!/usr/bin/env python3
"""Clocked FSI: stock transfer routine with a small guest IRQ wrapper.
Host supplies test PCM and checks captured DAC frames; no host DSP calculation.
"""
from test_stock_audio import *
clock=n.bind('fsi_clock',n.I,n.P,n.U,n.U,n.U);enable=n.bind('fsi_enable',n.I,n.P,n.U,n.I);route=n.bind('fsi_irq',n.I,n.P,n.U,n.U,n.U,n.U);register_route=n.bind('fsi_register_irq',n.I,n.P,n.U,n.U,n.U);entries=n.bind('irq_entries',n.Q,n.P)
HZ=29491200; RATE=8000; FRAMES=8000

def fixture(img,data):
 pr,x,y=img;pr=pr+[0]*(0x3020-len(pr));pr[0]=0x3b203000;pr[4]=0x3b203010
 # vector 4 test wrapper, all original transfer routine instructions untouched
 pr[0x3000:0x3005]=[0x32f00080,0x30806000,0x3b8012cb,NOP,0x33200804]
 pr[0x3005]=0x3c403005
 pr[0x3010:0x3015]=[0x30806000,0x3b8012cb,NOP,0x37feff4c,0x3cd80400]
 return pr,x|ring_fixture(data,2,256,0,0,16384),y

def test(img,quantum,out,register_irq=False):
 data=tone(FRAMES);pr,x,y=fixture(img,data);d=n.NativeCore(1,pr,x,y,{});d.set_start(0x3000)
 if register_irq:
  d.prog[1]=0x3b203010
  d.prog[0x3005]=0x37010081
  d.prog[0x3006]=0x37010082
  d.prog[0x3007]=0x3c403007
  d.prog[0x3013]=0x37fe0080
 assert conf(d.p,0,256,0)==frame(d.p,0,2)==clock(d.p,0,HZ,RATE)==0
 assert (register_route(d.p,0,32,1) if register_irq else route(d.p,0,32,0,4))==0
 es=run(d);assert d.stopped[0]=='idle' and stat(d.p,0,0)==256,(d.stopped,stat(d.p,0,0));start=n.stat(d.p,0);assert enable(d.p,0,1)==0
 got=[];ts=[];silent=0
 while n.stat(d.p,0)-start<HZ:
  grant=min(quantum,HZ-(n.stat(d.p,0)-start));num=n.run(d.p,grant);e=n.effects(d.p)
  for i in range(num):
   v=e[i]
   if v.sp==6:got.append(v.value);ts.append(v.cycle-start);silent+=bool(v.aux&0x100)
  assert not n.stat(d.p,6), (hex(n.stat(d.p,4)),n.stat(d.p,6))
  assert not n.stat(d.p,16),n.stat(d.p,16)
 assert got==data,(len(got),len(data),next((i for i,(a,b) in enumerate(zip(got,data)) if a!=b),None),silent,entries(d.p),d.x[0x6103],hex(n.stat(d.p,4)))
 assert ts==[k*HZ//RATE for k in range(1,FRAMES+1) for _ in range(2)]
 assert silent==stat(d.p,0,3)==stat(d.p,0,6)==0
 raw=raw24(got);r=dict(register_irq=register_irq,quantum=quantum,frames=FRAMES,words=len(got),clock_hz=HZ,rate=RATE,elapsed_cycles=HZ,executed=n.stat(d.p,1),irq_entries=entries(d.p),fifo_irqs=stat(d.p,0,7),underrun=stat(d.p,0,4),overflow=stat(d.p,0,3),sha256=hashlib.sha256(raw).hexdigest(),first_cycle=ts[0],last_cycle=ts[-1],remaining=d.x[0x6103]);d.close()
 (out/'clocked.raw').write_bytes(raw);wav_from_raw(raw,out/'clocked.wav',RATE);return r

def main():
 p=argparse.ArgumentParser();p.add_argument('stock',type=Path);p.add_argument('--out',type=Path,required=True);p.add_argument('--fixture',type=Path);a=p.parse_args();a.out.mkdir(parents=True,exist_ok=True);img=image(a.stock,1);rows=[]
 for mode in (False,True):
  for q in (1024,8191,32768):
   r=test(img,q,a.out,mode);rows.append(r);print(r,flush=True)
 (a.out/'clocked.json').write_text(json.dumps(rows,indent=2))
 if a.fixture:
  a.fixture.mkdir(parents=True,exist_ok=True);pr,x,y=fixture(img,tone(FRAMES));uploads=[]
  for name,addr,values in [('pram',0xfe300000,pr),('xram',0xfe340000,[(x.get(i,0)&MASK)<<8 for i in range(0xe000)]),('yram',0xfe380000,[(y.get(i,0)&MASK)<<8 for i in range(0x3000)])]:
   f=a.fixture/(name+'.bin');f.write_bytes(b''.join(struct.pack('>I',v) for v in values));uploads.append({'address':hex(addr),'file':f.name})
  (a.fixture/'manifest.json').write_text(json.dumps({'start_mode':'vector','uploads':uploads,'release':[1],'poll':[{'address':'0xfe35840c','value':'0'}]},indent=2))
if __name__=='__main__':main()
