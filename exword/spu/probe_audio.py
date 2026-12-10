import ctypes as C,struct,sys
from pathlib import Path
import native_backend as n
stock=next(Path('/tmp/stock-spu/firmware-spu').glob('C102*'))/'dsp1'
P=[v for v, in struct.iter_unpack('>I',(stock/'program.bin').read_bytes())];P+= [0]*(0x4000-len(P))+[0x3cd80700]
x={i:v>>8 for i,(v,) in enumerate(struct.iter_unpack('>I',(stock/'xram32.bin').read_bytes()))};y={i:v>>8 for i,(v,) in enumerate(struct.iter_unpack('>I',(stock/'yram32.bin').read_bytes()))}
def make(entry,updates,regs,io={}):
 d=n.NativeCore(1,P,x|updates,y,io); d.set_start(entry)
 for k,v in ({47:0x80,48:0x4000,50:0x800}|regs).items(): n.setcell(d.p,k,v)
 return d
if __name__=='__main__':
 for gain in [0,0x40000,0x20000,0x10000,0x7ffff]:
  st=0x8000;u={0x4b2:st,0x9000:0x100000,0x9001:0xf00000,st+110:0,st+111:gain,st+112:0,st+113:gain,st+114:0,st+115:0,st+116:0,st+117:0,st+118:1,st+119:1}
  d=make(0x29eb,u,{4:0,8:0x9000,9:0x9001});d.grant(1000);print('volume',hex(gain),d.pc,d.stopped,hex(d.x[0x9000]),hex(d.x[0x9001]),[hex(d.x[st+i]) for i in range(110,120)]);d.close()
 # Original inner output loop, full original stock PRAM unchanged
 d=make(0x1317,{0x8001:0x9000,0x9000:0x100000,0x9001:0x200000,0x9002:0xf00000,0x9003:0x123456},{8:0x8000,2:4,4:4,24:0x0009}); events=[]
 for _ in range(100):
  events+=d.grant(1)
  if d.pc==0x131d or d.stopped:break
 print('fsi loop',hex(d.pc),d.stopped,[(hex(a),hex(v)) for s,a,v in events if s=='IO'], 'ptr',hex(n.cell(d.p,10)), 'cycles',d.executed)
