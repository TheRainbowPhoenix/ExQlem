#!/usr/bin/env python3
"""Stock-code conformance tests. Host generates inputs, then independently checks
results after pure C execution; no host FFT in the guest or emulator."""
import argparse,binascii,cmath,hashlib,json,math,struct,subprocess,tempfile
from pathlib import Path

def words(b):return struct.unpack('>%dI'%(len(b)//4),b)
def signed(v):v>>=8;return v-(1<<24) if v&(1<<23) else v
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('stock',type=Path,help='directory containing dsp0 and dsp1 extracted images');p.add_argument('--out',type=Path,required=True);a=p.parse_args();b=Path(__file__).parent.resolve();r=a.stock.resolve();report={'boot':[],'fft':[],'crc':[],'division':[],'quantums':[1,2,7,64,1024,32768]}
 def run(args):return json.loads(subprocess.check_output([str(b.parent/'spu-run'),*map(str,args)],text=True))
 with tempfile.TemporaryDirectory() as td:
  t=Path(td)
  for i in [0,1]:
   d=r/f'dsp{i}';args=['--pram',d/'program.bin','--xram',d/'xram32.bin','--yram',d/'yram32.bin','--io','0xff09:0xf1','--io','0xff0a:0xcf000','--io','0xff4e:0x500000','--x','0:0xe000','--x','1:0x3000']
   z=run(args);assert z['stop']==2 and z['com0']==0x600000 and z['error']==0;report['boot'].append(z)
  d=r/'dsp0';pram=bytearray((d/'program.bin').read_bytes());pram+=bytes(0x4000*4-len(pram))+struct.pack('>I',0x3cd80700);(t/'test-pram.bin').write_bytes(pram)
  for n,pc in [(64,0x2142),(128,0x23d0)]:
   for typ in ['impulse','constant','tone']:
    vals=[complex(256 if typ=='constant' or typ=='impulse' and j==0 else int(256*math.cos(2*math.pi*j*3/n)) if typ=='tone' else 0,int(256*math.sin(2*math.pi*j*3/n)) if typ=='tone' else 0) for j in range(n)]
    x=bytearray((d/'xram32.bin').read_bytes());x.extend(bytes(0x8200*4-len(x)))
    for j,v in enumerate(vals):struct.pack_into('>I',x,(0x8000+j)*4,(int(v.real)&0xffffff)<<8);struct.pack_into('>I',x,(0x8100+j)*4,(int(v.imag)&0xffffff)<<8)
    (t/'x.bin').write_bytes(x);results=[]
    for q in report['quantums']:
     z=run(['--pram',t/'test-pram.bin','--xram',t/'x.bin','--yram',d/'yram32.bin','--start',hex(pc),'--reg','8:0x8000','--reg','9:0x8100','--reg','47:0x80','--reg','48:0x4000','--reg','50:0x800','--quantum',q,'--out-x',t/'out.bin']);assert z['stop']==1 and z['pc']==0x4000 and z['error']==0,z
     raw=(t/'out.bin').read_bytes();w=words(raw);out=[complex(signed(w[0x8000+j]),signed(w[0x8100+j])) for j in range(n)];e=z['r4'];exp=[sum(v*cmath.exp(-2j*math.pi*j*k/n) for j,v in enumerate(vals)) for k in range(n)];err=max(abs(v*(1<<e)-a) for v,a in zip(out,exp));assert err< (100 if typ=='tone' else 1e-6),(typ,n,err)
     results.append(dict(quantum=q,cycles=z['cycles'],fetches=z['fetches'],exponent=e,hash=hashlib.sha256(raw).hexdigest(),max_dft_error=err,peak_bin=max(range(n),key=lambda j:abs(out[j])),dc=[out[0].real,out[0].imag],tone3=[out[3].real,out[3].imag]))
    assert len({(z['hash'],z['cycles'],z['fetches'],z['exponent']) for z in results})==1,results
    report['fft'].append(dict(n=n,entry=hex(pc),input=typ,results=results));print(n,typ,results[0],flush=True)
  base=['--pram',t/'test-pram.bin','--xram',d/'xram32.bin','--yram',d/'yram32.bin','--reg','48:0x4000','--reg','47:0x80','--reg','50:0']
  for entry in [0x19df,0x224a]:
   data=b'123456789';args=base+['--start',hex(entry),'--reg','52:9','--reg','8:0x8000','--reg','5:0']
   for j,v in enumerate(data):args+=['--x',f'{0x8000+j}:{v}']
   z=run(args);crc=binascii.crc_hqx(data,0);assert z['stop']==1 and z['error']==0 and z['r4']==((crc>>8)^(crc&255));report['crc'].append(dict(entry=hex(entry),crc=hex(crc),folded_crc=z['r4'],cycles=z['cycles']))
  for aa,bb in [(100,7),(123456,123),(5,17),(0,7),(8388607,257)]:
   z=run(base+['--start','0xb','--reg',f'53:{aa}','--reg',f'54:{bb}','--out-regs',t/'regs.bin']);v=words((t/'regs.bin').read_bytes());actual=(v[52],v[55]);assert z['stop']==1 and z['error']==0 and v[56]==v[59]==0 and actual==divmod(aa,bb);report['division'].append(dict(dividend=aa,divisor=bb,quotient=actual[0],remainder=actual[1],cycles=z['cycles']))
 report['passed']=True;a.out.write_text(json.dumps(report,indent=2))
if __name__=='__main__':main()
