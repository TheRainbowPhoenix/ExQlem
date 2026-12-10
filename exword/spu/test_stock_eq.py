#!/usr/bin/env python3
"""Numerical tests for original stock 5-stage filter; no host DSP calculation in runtime."""
from test_stock_audio import *
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path);p.add_argument('--out',type=Path,required=True);a=p.parse_args();pr,x,y=image(a.stock,1);rows=[];identity=[0,0,0x100000,0,0]
 for name,coef,inputs,expected in [('identity',identity*5,[0,64,100000,0x100000,-0x100000],[0,64,100000,0x100000,-0x100000]),('two_tap',[0,0x80000,0x80000,0,0]+identity*4,[0x100000,0,0,-0x100000,0,0],[0x80000,0x80000,0,-0x80000,-0x80000,0])]:
  for quantum in (1,7,1024):
   hist={0x9100+j:0 for j in range(20)}|{0x9200+j:0 for j in range(20)};got=[];cycles=[]
   for v in inputs:
    d=call((pr,x,y|{0x3000+j:w for j,w in enumerate(coef)}),1,0x27e7,{0x9000:v&MASK}|hist,{8:0x9000,9:0x9100,10:0x9200,24:0x3000});run(d,quantum=quantum);got.append(signed(n.cell(d.p,0)&MASK));cycles.append(d.executed);hist={j:d.x[j] for j in hist};d.close()
   assert got==expected,(name,quantum,got,expected);rows.append(dict(test=name,quantum=quantum,input=inputs,expected=expected,output=got,cycles=cycles))
 a.out.write_text(json.dumps(rows,indent=2));print('stock EQ',len(rows),'cases passed')
if __name__=='__main__':main()
