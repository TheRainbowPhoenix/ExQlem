from probe_audio import *
irq=n.bind('irq_wake',n.I,n.P,n.U)
for i in [0,1]:
 p=stock.parent/f'dsp{i}';pwords=[v for v, in struct.iter_unpack('>I',(p/'program.bin').read_bytes())];xx={j:v>>8 for j,(v,) in enumerate(struct.iter_unpack('>I',(p/'xram32.bin').read_bytes()))};yy={j:v>>8 for j,(v,) in enumerate(struct.iter_unpack('>I',(p/'yram32.bin').read_bytes()))}
 for vec in (1,2,3,4):
  d=n.NativeCore(i,pwords,xx|{0:0xe000,1:0x3000},yy,{0xff09:0xf1,0xff0a:0xcf000,0xff4e:0x500000});d.set_start(8);d.grant(10000);print('stock idle',i,vec,hex(d.pc),d.stopped,hex(n.cell(d.p,50)), 'sp',hex(n.cell(d.p,47)), 'wake',irq(d.p,vec));d.grant(100000);print('after',hex(d.pc),d.stopped,d.unknowns,hex(n.cell(d.p,50)),hex(n.cell(d.p,47)),hex(d.io[0xff4e]));d.close()
