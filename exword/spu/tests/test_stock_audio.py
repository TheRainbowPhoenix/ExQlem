#!/usr/bin/env python3
"""Stock subroutine tests. Host prepares inputs and checks results; C executes PRAM."""
import argparse,ctypes as C,hashlib,json,random,struct,math,wave
from pathlib import Path
import native_backend as n
HALT=0x3cd80700; NOP=0x7f4e7e9c; MASK=0xffffff
conf=n.bind('fsi_config',n.I,n.P,n.U,n.U,n.U)
stat=n.bind('fsi_stat',C.c_uint64,n.P,n.U,n.U)
frame=n.bind('fsi_frame_words',n.I,n.P,n.U,n.U)
drain=n.bind('fsi_drain',n.U,n.P,n.U,n.U)
irq=n.bind('irq_wake',n.I,n.P,n.U)
trace=n.bind('trace_opcodes',None,n.P,n.I)
count=n.bind('opcode_count',C.c_uint64,n.P,n.U)
def image(root,i):
 p=root/f'dsp{i}';raw=(p/'program.bin').read_bytes();pr=[v for v, in struct.iter_unpack('>I',raw)];xy=[{j:v>>8 for j,(v,) in enumerate(struct.iter_unpack('>I',(p/f'{s}ram32.bin').read_bytes()))} for s in ('x','y')];return pr,*xy

def signed(v):return (v^0x800000)-0x800000

def run(d,limit=300000,quantum=1024):
 events=[]
 for _ in range((limit+quantum-1)//quantum):
  es=d.grant(quantum);events.extend(zip(d.effect_cycles,es))
  if d.stopped:break
 assert d.stopped and not d.unknowns,(d.pc,d.stopped,d.unknowns)
 return events

def call(img,i,entry,up,regs):
 p,x,y=img;pr=p+[0]*(0x4000-len(p))+[HALT];d=n.NativeCore(i,pr,x|up,y,{});d.set_start(entry);trace(d.p,1)
 for k,v in ({47:0x80,48:0x4000,50:0x800}|regs).items():n.setcell(d.p,k,v)
 return d

def ring_fixture(data,channels=2,capacity=64,offset=0,port=0,ringlen=64):
 D,R,S=0x6000,0x6100,0x8000;start=S+offset
 return {D+4:channels,D+5:0,D+6:capacity//channels,D+17:R,D+26:2+port*16,D+27:9+port*16,D+28:1+port*16,R+1:start,R+2:S+(offset+len(data))%ringlen,R+3:len(data),R+4:ringlen,R+5:0,R+13:0xffffff,R+14:0xffffff}|{S+(offset+i)%ringlen:v for i,v in enumerate(data)}

def raw24(data):return b''.join((v&MASK).to_bytes(3,'big') for v in data)
def wav_from_raw(raw,path,rate=8000,channels=2):
 assert len(raw)%(3*channels)==0
 with wave.open(str(path),'wb') as w:w.setparams((channels,3,rate,0,'NONE','not compressed'));w.writeframes(b''.join(raw[i:i+3][::-1] for i in range(0,len(raw),3)))
def tone(frames=8000):return [round(0x280000*math.sin(2*math.pi*f*j/8000))&MASK for j in range(frames) for f in (440,660)]

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path);p.add_argument('--out',type=Path,required=True);p.add_argument('--fixture',type=Path);a=p.parse_args();a.out.mkdir(parents=True,exist_ok=True);imgs=[image(a.stock,i) for i in (0,1)];r={'volume':[],'fifo':[],'irq':[],'trap':[],'ola':[],'opcodes':{}};coverage={}
 def finish(d):
  for op in range(256):
   v=count(d.p,op)
   if v:coverage[f'{op:02x}']=coverage.get(f'{op:02x}',0)+v
  d.close()
 rng=random.Random(7305)
 for gain in (0,0x10000,0x20000,0x40000,0x7ffff):
  for pair in [(0x100000,-0x100000)]+[(rng.randrange(-0x700000,0x700000),rng.randrange(-0x700000,0x700000)) for _ in range(4)]:
   st=0x6000;u={0x4b2:st,0x9000:pair[0]&MASK,0x9001:pair[1]&MASK,st+110:0,st+111:gain,st+112:0,st+113:gain,st+114:0,st+115:0,st+116:0,st+117:0,st+118:1,st+119:1}
   d=call(imgs[1],1,0x29eb,u,{4:0,8:0x9000,9:0x9001});run(d);got=[signed(d.x[0x9000+i]) for i in range(2)];expected=[v*gain>>19 for v in pair];assert got==expected,(pair,gain,got,expected);r['volume'].append(dict(gain_q19=gain,input=pair,output=got,cycles=d.executed));finish(d)
 # Seven successive calls to the original gain routine, retaining its gain state.
 st=0x6000;u={0x4b2:st,st+110:0,st+111:0,st+112:0,st+113:0x40000,st+114:0,st+115:0x10000,st+116:0,st+117:0x10000,st+118:1,st+119:1};r['gain_ramp']=[]
 for i in range(7):
  u|={0x9000:0x100000,0x9001:0xf00000};d=call(imgs[1],1,0x29eb,u,{4:0,8:0x9000,9:0x9001});run(d);g=min(i,4)*0x10000;got=[signed(d.x[0x9000+j]) for j in range(2)];assert got==[g*2,-g*2] and d.x[st+111]==min(i+1,4)*0x10000;u|={st+j:d.x[st+j] for j in range(110,120)};r['gain_ramp'].append(dict(frame=i,gain=g,output=got,next_gain=d.x[st+111]));finish(d)
 # Boot the original firmware, then call its port-open routine in a fresh call frame.
 pr,x,y=imgs[1];d=n.NativeCore(1,pr,x|{0:0xe000,1:0x3000},y,{0xff09:0xf1,0xff0a:0xcf000,0xff4e:0x500000});d.set_start(8);trace(d.p,1);run(d);assert d.stopped[0]=='idle';booted=(pr,{j:d.x[j] for j in range(0xe000)},{j:d.y[j] for j in range(0x4000)});finish(d);r['port_open']=[]
 for port in range(8):
  d=call(booted,1,0x1183,{}, {5:port,8:0xc000});run(d);rc=signed(n.cell(d.p,4));assert rc==(0 if port<4 else -2);item={'index':port,'result':rc}
  if port<4:
   desc=d.x[0x468+port];expected=(2,9,1) if port%2==0 else (5,8,4);expected=tuple(v+(port//2)*16 for v in expected);assert desc and tuple(d.x[desc+j] for j in (26,27,28))==expected;item.update(descriptor=hex(desc),status=hex(expected[0]),data=hex(expected[1]),control=hex(expected[2]),direction=d.x[desc+5])
  r['port_open'].append(item);finish(d)
 # Original stock FSI transfer entry, not a copied inner loop. Tests include
 # FIFO backpressure, stereo queue and frame-aligned capacity, circular wrap, both transmit ports.
 for port in (0,1):
  for channels,cap,size,offset in ((1,64,8,0),(2,64,8,60),(2,4,8,62),(2,4,0,0),(1,3,8,63)):
   data=[(0x100000+i*12345)&MASK for i in range(size)];u=ring_fixture(data,channels,cap,offset,port);d=call(imgs[1],1,0x12cb,u,{8:0x6000});assert conf(d.p,port,cap,0)==0 and frame(d.p,port,channels)==0;es=run(d);got=[e[2] for c,e in es if e[:2]==('FSI_TX',port)];num=min(size//channels,cap//channels)*channels;assert got==data[:num],(port,channels,cap,size,got);assert d.x[0x6103]==size-num and d.x[0x6101]==0x8000+(offset+num)%64,(port,channels,cap,size,offset,num,d.x[0x6103],hex(d.x[0x6101]));assert stat(d.p,port,0)==num and stat(d.p,port,1)==num and stat(d.p,port,3)==0;assert drain(d.p,port,999)==num and stat(d.p,port,0)==0;r['fifo'].append(dict(port=port,channels=channels,capacity=cap,queued=size,accepted=num,remaining=size-num,wrap_offset=offset,cycles=d.executed,words=got));finish(d)
 # Overlap-add and clear, actual decoder routines.
 for quantum in (1,7,1024,32768):
  data=[(i*1327-100000)&MASK for i in range(512)];prev=[(i*67-5000)&MASK for i in range(256)];d=call(imgs[0],0,0x2451,{0x8000+i:v for i,v in enumerate(data)}|{0x45fc+i:v for i,v in enumerate(prev)}|{0x8fff:0x123456,0x9100:0x654321},{8:0x8000,9:0x9000});run(d,quantum=quantum);assert all(d.x[0x9000+i]==(data[i]+prev[i])&MASK and d.x[0x45fc+i]==data[256+i] for i in range(256));assert d.x[0x8fff]==0x123456 and d.x[0x9100]==0x654321;r['ola'].append(dict(quantum=quantum,cycles=d.executed,output_words=256,history_words=256,guards=True));finish(d)
 d=call(imgs[0],0,0x245d,{0x45fc+i:0xaaaaaa for i in range(256)},{ });run(d);assert all(d.x[0x45fc+i]==0 for i in range(256));r['ola_clear']=True;finish(d)
 for i,img in enumerate(imgs):
  for vec in (1,2,3,4):
   pr,x,y=img;d=n.NativeCore(i,pr,x|{0:0xe000,1:0x3000},y,{0xff09:0xf1,0xff0a:0xcf000,0xff4e:0x500000});d.set_start(8);trace(d.p,1);run(d);before=(d.pc,n.cell(d.p,47),n.cell(d.p,50));assert d.stopped[0]=='idle' and d.io[0xff4e]==0x600000;assert irq(d.p,vec)==1;d.stopped=None;run(d);assert d.stopped[0]=='idle' and before==(d.pc,n.cell(d.p,47),n.cell(d.p,50)) and d.io[0xff4e]==0x600000;r['irq'].append(dict(core=i,vector=vec,idle_pc=hex(d.pc),stack=hex(before[1]),flags=hex(before[2]),cycles=d.executed));finish(d)
 for delayed in (False,True):
  pr=[NOP]*0x22
  if delayed:pr[0]=0x3b000010;pr[1]=0x3bc00000;pr[2]=0x34120021;pr[0x10]=0x34110020
  else:pr[0]=0x3bc00000;pr[1]=0x34110020
  pr[0x20]=0x34420030;pr[0x21]=HALT;d=n.NativeCore(0,pr,{},{},{});n.setcell(d.p,50,0x804);trace(d.p,1);run(d);assert d.x[0x30]==0x42 and d.x[0x20]==0 and d.x[0x21]==0 and n.cell(d.p,49)==int(delayed) and n.cell(d.p,51)==0x804 and n.cell(d.p,50)==0x800;r['trap'].append(dict(branch_delay_slot=delayed,cycles=d.executed,operand_not_executed=True));finish(d)
 # FIFO overflow, manual drain and status/reset, generic new code.
 d=n.NativeCore(1,[0x37110009,0x37220009,0x37330009,0x39840002,HALT],{},{},{});assert conf(d.p,0,2,0)==0;es=run(d);assert [e[2] for c,e in es if e[:2]==('FSI_TX',0)]==[17,34] and stat(d.p,0,3)==1 and d.io[2]&0x1ff00==0x200 and d.io[2]&0x10;assert drain(d.p,0,1)==1 and d.io[2]&0x1ff00==0x100;r['overflow_status']=True;finish(d)
 # Audio input is a host-provided test PCM, not computed by the emulator.
 # Original stock transfer routine is called from a generic guest wrapper.
 # 1-second stereo PCM at 8 kHz; raw capture is accepted TX words, not timed DAC.
 data=tone();pr,x,y=imgs[1];pr=pr+[0]*(0x3000-len(pr));pr[0]=0x3b200000|0x3000;pr += [0x32f00080,0x33200800]
 for _ in range((len(data)+255)//256):pr += [0x30806000,0x3b8012cb,NOP]
 pr += [0x375aff55,HALT];up=ring_fixture(data,2,256,0,0,16384)
 d=n.NativeCore(1,pr,x|up,y,{});d.set_start(0x3000);trace(d.p,1);assert conf(d.p,0,256,1)==0 and frame(d.p,0,2)==0;es=run(d,limit=200000,quantum=1024);got=[e[2] for c,e in es if e[:2]==('FSI_TX',0)];assert got==data,(len(got),len(data),d.pc,d.x[0x6103],stat(d.p,0,3));assert d.io[0xff55]==0x5a and d.x[0x6103]==0;raw=raw24(got);(a.out/'stock-fsi.raw').write_bytes(raw);wav_from_raw(raw,a.out/'stock-fsi.wav');r['audio']={'frames':len(got)//2,'sample_rate_metadata':8000,'channels':2,'raw_sha256':hashlib.sha256(raw).hexdigest(),'cycles':d.executed,'accepted':stat(d.p,0,1),'overflow':stat(d.p,0,3),'underrun_unpaced':stat(d.p,0,4),'stock_subroutine':'0x12cb'};finish(d)
 if a.fixture:
  a.fixture.mkdir(parents=True,exist_ok=True);uploads=[]
  for name,addr,values in [('pram',0xfe300000,pr),('xram',0xfe340000,[((x|up).get(i,0)&MASK)<<8 for i in range(0xe000)]) ,('yram',0xfe380000,[(y.get(i,0)&MASK)<<8 for i in range(0x3000)])]:
   f=a.fixture/(name+'.bin');f.write_bytes(b''.join(struct.pack('>I',v) for v in values));uploads.append({'address':hex(addr),'file':f.name})
  (a.fixture/'manifest.json').write_text(json.dumps({'start_mode':'vector','uploads':uploads,'release':[1],'poll':[{'address':'0xfe3ffd54','value':'0x5a'}]},indent=2))
 r['opcodes']=coverage;r['passed']=True;(a.out/'stock-audio.json').write_text(json.dumps(r,indent=2)+'\n');print('PASS', {k:len(r[k]) for k in ('volume','fifo','irq','trap','ola','opcodes')},r['audio'])
if __name__=='__main__':main()
