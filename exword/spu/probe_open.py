from probe_audio import *
d=n.NativeCore(1,P,x|{0:0xe000,1:0x3000},y,{0xff09:0xf1,0xff0a:0xcf000,0xff4e:0x500000});d.set_start(8);d.grant(10000);print('boot',d.stopped,hex(d.pc));xx={i:d.x[i] for i in range(0xe000)};yy={i:d.y[i] for i in range(0x4000)};d.close()
for port in (0,1,2,3,4,5,6,7):
 d=n.NativeCore(1,P,xx,yy,{});d.set_start(0x1183)
 for k,v in {47:0x80,48:0x4000,50:0x800,5:port,8:0xc000}.items():n.setcell(d.p,k,v)
 for _ in range(100):
  d.grant(1000)
  if d.stopped or d.idle:break
 a=d.x[0x468+port];print('port',port,'return',hex(n.cell(d.p,4)),hex(a),d.stopped,d.unknowns,'pc',hex(d.pc),'cycles',d.executed)
 if a:
  print('descriptor',[(i,hex(d.x[a+i])) for i in range(29)])
 print('setup',[(hex(i),hex(d.x[i])) for i in range(0x470,0x487)]);d.close()
