#!/usr/bin/env python3
"""Exercise the unmodified stock DSP1 ROM command dispatcher via routed IRQ 3."""
from test_stock_audio import *
route=n.bind('irq_route',n.I,n.P,n.U,n.U);entries=n.bind('irq_entries',n.Q,n.P)
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path);p.add_argument('rom',type=Path);p.add_argument('--out',type=Path,required=True);a=p.parse_args();pr,x,y=image(a.stock,1);rows=[];eq=struct.unpack_from('>25I',a.rom.read_bytes(),0x137d34)
 for enabled in (False,True):
  d=n.NativeCore(1,pr,x|{0:0x2000,1:0x2000},y,{0xff09:0xf1,0xff0a:0xcf000,0xff4e:0x500001});d.set_start(8);assert route(d.p,16,3)==0;run(d);assert d.stopped[0]=='idle' and d.io[0xff4e]==0x600000
  def cmd(words,expected=None):
   for i,v in enumerate(words):d.x[i]=v
   d.io[0xff4e]=0x100000|len(words);d.io[0xff4b]=0x10000;d.stopped=None;es=run(d);c0,c1=d.io[0xff4e],d.io[0xff4f];assert c0==0x200000|len(words),(words,c0,c1);reply=[d.x[0x20+i] for i in range(c1&0xffff)] if c1>>20==1 else [];rc=signed(reply[1]) if len(reply)>1 else None
   if expected is not None:assert rc==expected,(words,reply,rc)
   row=dict(preset_enabled=enabled,command=[hex(w) for w in words],reply=[hex(w) for w in reply],result=rc,com0=hex(c0),com1=hex(c1),event=hex(d.io[0xff48]),irq_entries=entries(d.p),pc=hex(d.pc));rows.append(row);d.io[0xff48]=d.io[0xff48]&~0x1000;d.io[0xff4f]=0x200000;return es
  cmd([0x81000,0x1002,0,3,0,1,1,int(enabled),int(enabled),1,0,1],0);st=d.x[0x4b2];assert st
  cmd([0x81006,0x100,0x40000,0],0);cmd([0x81001,0x20000],0);cmd([0x81002,0x30],0)
  for i in range(5):cmd([0x81004,i,*eq[i*5:i*5+5]],0 if enabled else -2)
  pending=d.x[st+51];active=d.x[st+50];cmd([0x8100a],0 if enabled else -2)
  if enabled:
   assert [d.y[active+i] for i in range(25)]==[v&MASK for j in range(5) for v in eq[j*5:j*5+5][::-1]],(hex(active),[hex(d.y[active+i]) for i in range(25)])
   rows[-1].update(coefficients_verified=25,active=hex(active),pending=hex(pending))
  es=cmd([0x10008,0,0xc0000,0,512]);rows[-1]['dma_registers']={hex(i):hex(d.io[i]) for i in range(0xff80,0xff97)};rows[-1]['note']='DMA completion not modeled; no final response claimed';d.close()
 a.out.write_text(json.dumps(rows,indent=2));print(json.dumps(rows[-2:],indent=2))
if __name__=='__main__':main()
