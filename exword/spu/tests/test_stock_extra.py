#!/usr/bin/env python3
"""Exercise additional ORIGINAL DSP0 stock subroutines through spu-run.
Only a HALT return sentinel is appended beyond stock PRAM. Python supplies
ABI inputs and independently checks outputs; it does not execute DSP code.
MDCT/IMDCT are additionally compared to independent sine-windowed transforms
with the returned block-floating exponent; not a claim of silicon validation.
"""
import argparse, hashlib, json, math, random, struct, subprocess, tempfile
from pathlib import Path

def hash_(raw): return hashlib.sha256(raw).hexdigest()
def words(raw): return [v[0] for v in struct.iter_unpack('>I',raw)]
def signed24(v): return v-(1<<24) if v&(1<<23) else v
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path);p.add_argument('--core',type=int,choices=(0,1),default=0);p.add_argument('--runner',type=Path,default=Path(__file__).resolve().parents[1]/'spu-run');p.add_argument('--baseline',type=Path,help='Optional independently built comparison executable; defaults to current runner');p.add_argument('--out',type=Path,required=True);a=p.parse_args();d=a.stock/f'dsp{a.core}';raw=(d/'program.bin').read_bytes();assert len(raw)<0x4000*4
 x_orig=(d/'xram32.bin').read_bytes();y=d/'yram32.bin';report={'core':a.core,'pram_sha256':hash_(raw),'copy':[],'fill':[],'bits':[],'transforms':[],'quantums':[1,7,1024,32768]}
 with tempfile.TemporaryDirectory() as td:
  t=Path(td);pram=t/'pram.bin';pram.write_bytes(raw.ljust(0x4000*4,b'\0')+struct.pack('>I',0x3cd80700));xf=t/'in.bin';xo=t/'out.bin';yo=t/'y.bin';ro=t/'regs.bin'
  def make(updates):
   x=bytearray(x_orig.ljust(0xe000*4,b'\0'))
   for addr,val in updates.items():struct.pack_into('>I',x,addr*4,(val&0xffffff)<<8)
   return bytes(x)
  def run(runner,entry,regs,x,quantum):
   xf.write_bytes(x);args=[str(runner.resolve()),'--pram',str(pram),'--xram',str(xf),'--yram',str(y),'--start',hex(entry),'--reg','47:0x80','--reg','48:0x4000','--reg','50:0x800','--cycles','300000','--quantum',str(quantum),'--out-x',str(xo),'--out-y',str(yo),'--out-regs',str(ro)]
   for k,v in regs.items():args+=['--reg',f'{k}:{v}']
   z=json.loads(subprocess.check_output(args,text=True));assert z['stop']==1 and z['pc']==0x4000 and not z['error'],z
   data=xo.read_bytes();rr=ro.read_bytes();sig=(z['cycles'],z['fetches'],z['transfers'],hash_(data),hash_(yo.read_bytes()),hash_(rr));return z,data,words(rr),sig
  def check(entry,regs,x):
   base=run(a.baseline or a.runner,entry,regs,x,1024);rs=[]
   for q in report['quantums']:
    cur=run(a.runner,entry,regs,x,q);assert cur[3]==base[3],(hex(entry),q,cur[3],base[3]);rs.append(dict(quantum=q,cycles=cur[0]['cycles'],fetches=cur[0]['fetches'],xram_sha256=cur[3][3],yram_sha256=cur[3][4],register_sha256=cur[3][5]))
   return cur,rs
  copy_entry,fill_entry=(0x15a2,0x15b1) if a.core==0 else (0x08a6,0x08b5)
  for count in (0,1,7,2048,2049,4097):
   data=[(i*8723+3)&0xffffff for i in range(count)];up={0x8000+i:v for i,v in enumerate(data)}|{0xa000+i:0xabcdef for i in range(count+2)};x=make(up)
   for name,entry,regs,expected in [('copy',copy_entry,{4:count,8:0xa001,9:0x8000},data),('fill',fill_entry,{4:0x654321,5:count,8:0xa001},[0x654321]*count)]:
    cur,rs=check(entry,regs,x);z,b,r,_=cur;w=[v>>8 for v in words(b)];assert w[0xa000:0xa002+count]==[0xabcdef,*expected,0xabcdef];assert w[0x8000:0x8000+count]==data
    report[name].append(dict(count=count,cycles=z['cycles'],guards=True,baseline_and_quantums_match=True,runs=rs))
  if a.core==1:
   report['passed']=True;a.out.write_text(json.dumps(report,indent=2)+'\n');print('PASS: DSP1 stock copy/fill tests');return
  # Stock bitstream reader stores state in X:46fc..4702. Fresh call frames
  # preserve that memory but do not assume volatile registers survive calls.
  data=bytes.fromhex('a5d36e01');x=make({0x8000+i:v for i,v in enumerate(data)});cur,rs=check(0x2932,{8:0x8000,52:len(data)},x);x=cur[1];report['bits'].append(dict(operation='init',runs=rs));bits=''.join(f'{v:08b}' for v in data);offset=0
  for n in (1,3,7,5,8,8,1):
   cur,rs=check(0x293b if n==1 else 0x2964,{53:n},x);x=cur[1];actual=(signed24(cur[2][56])<<24)|cur[2][52];expected=int(bits[offset:offset+n],2) if offset+n<=len(bits) else -104;assert actual==expected,(n,offset,actual,expected);report['bits'].append(dict(width=n,offset=offset,value=actual,expected=expected,cycles=cur[0]['cycles'],runs=rs));offset+=n
  # 48-bit samples use two 24-bit XRAM cells, low first. The stock routines
  # use a sine window and block-floating exponent; test against a direct
  # mathematical transform, entirely outside the emulator.
  for name,entry,n,m in [('imdct256',0x20a3,128,256),('imdct512',0x2331,256,512),('mdct512',0x2265,512,256)]:
   for kind in ('zero','impulse','random','tone'):
    rng=random.Random(7305);data=[0]*n if kind=='zero' else [65536]+[0]*(n-1) if kind=='impulse' else [rng.randrange(-65536,65536) for _ in range(n)] if kind=='random' else [round(30000*math.sin(2*math.pi*j*7/n)) for j in range(n)];up={0x87ff:0xabc123,0x8800+2*m:0xdef456};up.update({0x8800+j:0xaabbcc for j in range(2*m)})
    for j,v in enumerate(data):up[0x8000+2*j]=v&0xffffff;up[0x8001+2*j]=(v>>24)&0xffffff
    cur,rs=check(entry,{8:0x8000,9:0x8800},make(up));w=[v>>8 for v in words(cur[1])];assert w[0x87ff]==0xabc123 and w[0x8800+2*m]==0xdef456
    out=[(signed24(w[0x8801+2*j])<<24)|w[0x8800+2*j] for j in range(m)];assert (not any(out)) if kind=='zero' else any(out)
    exponent=signed24(cur[2][52]);scale=2.0**exponent
    if name.startswith('imdct'):
     ref=[2/n*sum(v*math.cos(math.pi/n*(j+.5+n/2)*(k+.5)) for k,v in enumerate(data))*math.sin(math.pi/(2*n)*(j+.5))/scale for j in range(m)]
    else:
     ref=[sum(v*math.sin(math.pi/n*(j+.5))*math.cos(math.pi/m*(j+.5+m/2)*(k+.5)) for j,v in enumerate(data))/scale for k in range(m)]
    errors=[abs(v-r) for v,r in zip(out,ref)];peak=max(map(abs,ref));maxerr=max(errors);rms=math.sqrt(sum(e*e for e in errors)/m);assert maxerr<(2 if name.startswith('imdct') else 12),(name,kind,maxerr)
    report['transforms'].append(dict(name=name,entry=hex(entry),input=kind,cycles=cur[0]['cycles'],fetches=cur[0]['fetches'],exponent=exponent,nonzero=sum(v!=0 for v in out),minimum=min(out),maximum=max(out),first_samples=out[:16],reference_peak=peak,max_absolute_error=maxerr,rms_error=rms,guards=True,baseline_and_quantums_match=True,runs=rs));print(name,kind,cur[0]['cycles'],exponent,'maxerr',maxerr,'rms',rms,flush=True)
 report['passed']=True;a.out.write_text(json.dumps(report,indent=2)+'\n');print('PASS: copy/fill, bitstream and MDCT/IMDCT numerical and differential tests')
if __name__=='__main__':main()
