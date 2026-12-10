#!/usr/bin/env python3
"""Synthetic opcode and TX peripheral tests; no stock image required."""
import argparse,json
from pathlib import Path
from test_stock_audio import *
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--out',type=Path,required=True);a=p.parse_args();r={}
 for idle,expected,pc in ((0x3c800000,0x21,10),(0x3c40000c,0x42,13)):
  pr=[NOP]*16;pr[1]=0x3cd80400;pr[8]=idle;pr[9]=0x34210010;pr[10]=HALT;pr[12]=0x34420010;pr[13]=HALT;d=n.NativeCore(0,pr,{},{},{});d.set_start(8);n.setcell(d.p,50,0x800);run(d);assert irq(d.p,1)==0;assert irq(d.p,0)==-1;n.setcell(d.p,50,0x804);assert irq(d.p,1)==1;d.stopped=None;run(d);assert d.stopped==('halt',pc) and d.x[16]==expected and n.cell(d.p,50)==0x804 and irq(d.p,1)==0;r['idle' if idle==0x3c800000 else 'idleto']={'masked_irq_rejected':True,'halt_not_wakeable':True,'resume_pc':pc,'flags_restored':True};d.close()
 pr=[NOP]*16;pr[1]=0x3cd80400;pr[8]=0x3c000001;pr[9]=0x34210010;pr[10]=HALT;d=n.NativeCore(0,pr,{},{},{});d.set_start(8);n.setcell(d.p,50,0x804);run(d);assert d.x[16]==0x21 and n.cell(d.p,50)==0x804;r['swi_rti']={'cycles':d.executed,'flags_restored':True};d.close()
 # FSI drain period in cycles per word, including error latch and reset.
 # No hardware-clock claim is made for this artificial period.
 pr=[0x37110009,0x37220009,NOP,NOP,NOP,NOP,NOP,NOP,NOP,0x37000002,0x37010001,HALT];d=n.NativeCore(1,pr,{},{},{});assert conf(d.p,0,4,4)==0 and frame(d.p,0,2)==0;es=[]
 for i in range(2):es+=d.grant(1)
 assert stat(d.p,0,0)==2 and d.io[2]&0x1ff00==0x100
 d.grant(3);assert stat(d.p,0,2)==1 and stat(d.p,0,0)==1
 d.grant(4);assert stat(d.p,0,2)==2 and stat(d.p,0,0)==0
 run(d);assert stat(d.p,0,1)==2 and stat(d.p,0,3)==0 and d.io[2]&0x1ff11==0;r['fsi_period_and_reset']={'period':4,'accepted':2,'drained':2,'status_cleared':True};d.close();r['passed']=True;a.out.write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))
if __name__=='__main__':main()
