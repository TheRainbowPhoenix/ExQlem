#!/usr/bin/env python3
"""Generic USB machine-code loader. No interpretation of PRAM or result data.
Manifest: {start_mode, uploads:[{address,file}], writes:[{address,value}],
release:[0,1], poll:[{address,mask,value}], reads:[{address,size,file}], screenshot:bool}.
Addresses/values may be integers or hex strings. Relative paths refer to manifest.
"""
import argparse,json,os,socket,subprocess,time,hashlib
from pathlib import Path
from usbcomm import USBComm,spu_boot
from qmp import QMP

def num(x):return int(x,0) if isinstance(x,str) else x

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--qemu',required=True);p.add_argument('--kernel',required=True);p.add_argument('--manifest',type=Path,required=True);p.add_argument('--out',type=Path,required=True);p.add_argument('--timeout',type=float,default=30);p.add_argument('--staged',action='store_true',help='Stage raw input files in PEFS, copy via guest memx, verify via QMP');p.add_argument('--preload',action='store_true',help='QEMU generic-loader raw memory preload, USB restores first words and starts core');a=p.parse_args()
 m=json.loads(a.manifest.read_text());o=a.out.resolve();o.mkdir(parents=True,exist_ok=False);b=Path(__file__).resolve().parent;report={'uploads':[],'reads':[],'poll':[]};qpath=o/'qmp';serial=o/'serial.log'
 with socket.socket() as s:s.bind(('127.0.0.1',0));port=s.getsockname()[1]
 env=dict(os.environ,USB_BRIDGE_PORT=str(port),SPU_START_MODE=m.get('start_mode','vector'));os.environ['USB_BRIDGE_PORT']=str(port)
 kernel=a.kernel
 if a.staged:
  from repack import repack_files
  files={'hello.py':(b/'hello.py').read_bytes()}
  for i,u in enumerate(m.get('uploads',[])):files[f'zz{i}.bin']=(a.manifest.parent/u['file']).read_bytes()
  kernel=str(o/'staged.elf');repack_files(a.kernel,files,kernel)
 cmd=[a.qemu,'-M','classpad,vram=0x0c000000,usbbridge=usb0','-kernel',kernel,'-display','none','-monitor','none','-serial',f'file:{serial}','-qmp',f'unix:{qpath},server=on,wait=off','-chardev',f'socket,id=usb0,host=127.0.0.1,port={port},server=on,wait=off,nodelay=on','-no-reboot','-plugin',str(b.parent/'spu_plugin.so')]
 if a.preload:
  assert not a.staged
  for u in m.get('uploads',[]):cmd+=['-device',f"loader,file={(a.manifest.parent/u['file']).resolve()},addr={num(u['address']):#x},force-raw=on"]
 report['command']=cmd
 c=q=None
 with (o/'stderr.log').open('w') as err:
  proc=subprocess.Popen(cmd,stderr=err,env=env)
  try:
   for _ in range(150):
    if qpath.exists():break
    if proc.poll() is not None:raise RuntimeError('QEMU startup failed')
    time.sleep(.05)
   q=QMP(qpath);c=USBComm(timeout=15)
   for _ in range(150):
    if serial.exists() and 'File_FindClose' in serial.read_text(errors='replace'):break
    time.sleep(.1)
   time.sleep(.5);q.key('ret');time.sleep(2);c.enumerate();assert c.ping(b'loader')==(5,b'loader')
   spu_boot(c);c.write_value(0xfe2ffc24,0);time.sleep(.1);c.write_value(0xfe2ffc24,0xf1)
   for addr in (0xfe2ffd00,0xfe3ffd00):c.write_value(addr,1)
   for addr in (0xfe2ffd04,0xfe3ffd04):c.write_value(addr,1)
   time.sleep(.1)
   for addr in (0xfe2ffd00,0xfe3ffd00):c.write_value(addr,0)
   for idx,u in enumerate(m.get('uploads',[])):
    addr=num(u['address']);data=(a.manifest.parent/u['file']).read_bytes();assert len(data)%4==0
    if a.preload:
     # hello.py writes one test word at each aperture; restore it.
     c.write(addr,data[:4]);dump=o/f'check-{idx}.bin';q.call('pmemsave',val=addr,size=len(data),filename=str(dump));rb=dump.read_bytes();dump.unlink()
    elif a.staged:
     code=f"f=open('zz{idx}.bin','rb')\na={addr}\nwhile True:\n b=f.read(1024)\n if not b: break\n memx.write(a,b,4)\n a+=len(b)\nf.close()\nprint(a)"
     assert int(c.exec(code).strip())==addr+len(data)
     dump=o/f'check-{idx}.bin';q.call('pmemsave',val=addr,size=len(data),filename=str(dump));rb=dump.read_bytes();dump.unlink()
    else:
     for i in range(0,len(data),1024):
      if i%16384==0:print('uploading',hex(addr+i),flush=True)
      c.write(addr+i,data[i:i+1024])
     rb=b''.join(c.read(addr+i,min(1024,len(data)-i)) for i in range(0,len(data),1024))
    assert rb==data,hex(addr)
    report['uploads'].append(dict(address=hex(addr),bytes=len(data),sha256=hashlib.sha256(rb).hexdigest()));print('uploaded',hex(addr),len(data),flush=True)
   for u in m.get('writes',[]):c.write_value(num(u['address']),num(u['value']),u.get('width',4))
   # One transport request releases selected cores. No DSP operations on host.
   c.exec('\n'.join(f'machine.mem32[{0xfe2ffd04+i*0x100000:#x}]=0' for i in m.get('release',[0])))
   t=time.monotonic()
   for u in m.get('poll',[]):
    addr,mask,val=map(num,(u['address'],u.get('mask',0xffffffff),u['value']))
    while True:
     v=c.read_value(addr)
     if v&mask==val:break
     if time.monotonic()-t>a.timeout:raise TimeoutError(f'{addr:#x} got {v:#x}, expected {val:#x}')
     time.sleep(.05)
    report['poll'].append(dict(address=hex(addr),actual=hex(v)));print('poll',hex(addr),hex(v),flush=True)
   for u in m.get('reads',[]):
    addr,size=num(u['address']),num(u['size']);data=b''.join(c.read(addr+i,min(1024,size-i),u.get('width',4)) for i in range(0,size,1024));dest=o/Path(u['file']).name;dest.write_bytes(data);report['reads'].append(dict(address=hex(addr),bytes=len(data),file=dest.name,sha256=hashlib.sha256(data).hexdigest()))
   for capture in m.get('capture',[]):
    dest=Path(capture['file']);deadline=time.monotonic()+a.timeout
    while not dest.exists() or dest.stat().st_size<capture['bytes']:
     if time.monotonic()>deadline:raise TimeoutError(f'capture {dest} incomplete')
     time.sleep(.05)
   if m.get('screenshot'):q.shot(o/'result.ppm')
   report['passed']=True
  except Exception as e:report.update(passed=False,error=repr(e));raise
  finally:
   if c:c.close()
   if q and hasattr(q,'close'):q.close()
   if proc.poll() is None:proc.terminate();proc.wait(timeout=5)
   (o/'report.json').write_text(json.dumps(report,indent=2))
 return 0
if __name__=='__main__':raise SystemExit(main())
