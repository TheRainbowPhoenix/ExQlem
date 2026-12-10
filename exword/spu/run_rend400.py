#!/usr/bin/env python3
"""Run the original spu-tools rend400.spu inside ExQlem over guest USB.
Use a boot ELF packed with PythonExtra and the backend's hello.py fixture.
The host only clears the screen, supplies Q23 input and captures QMP frames.
"""
import argparse,hashlib,json,math,os,socket,struct,subprocess,sys,time
from pathlib import Path

def q23(values):
    return b''.join(struct.pack('>I',(min(max(-0x800000,int(x*(1<<23))),0x7fffff)&0xffffff)<<8) for x in values)
def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--qemu',required=True);p.add_argument('--kernel',required=True);p.add_argument('--spu-tools',type=Path,required=True);p.add_argument('--out',type=Path,required=True);p.add_argument('--backend',type=Path,default=Path(__file__).parent);p.add_argument('--angles',type=float,nargs='+',default=[22.5,0,45,-22.5]);p.add_argument('--timeout',type=float,default=60);p.add_argument('--chunk',type=int,default=1024);a=p.parse_args()
    if a.chunk<4 or a.chunk>4096 or a.chunk%4:p.error('--chunk must be a multiple of 4, 4..4096')
    backend=a.backend.resolve();sys.path.insert(0,str(backend));import usbcomm
    try:from hh3_smoke import QMP
    except ImportError:from hh3_probe import QMP
    o=a.out.resolve();o.mkdir(parents=True,exist_ok=False);up=a.spu_tools.resolve();binary=o/'rend400.bin'
    subprocess.run([sys.executable,str(up/'assembler/main.py'),str(up/'programs/rend400.spu'),str(binary)],check=True)
    code=binary.read_bytes();model=[]
    for line in (up/'data/points.csv').read_text().splitlines()[1:]:
        x,y,z=map(lambda x:float(x)*.125,line.split(','));model.extend((x,z,y))
    n=len(model)//3
    if not n:raise ValueError('empty model')
    model+=model[-3:]*(-n%1024);n2=len(model)//3//1024
    if len(model)+1>0xe000:raise ValueError('model exceeds DSP XRAM')
    report=dict(points=n,padded=n2*1024,program_words=len(code)//4,program_sha256=hashlib.sha256(code).hexdigest(),frames=[])
    qpath=o/'qmp';serial=o/'serial.log';err=o/'stderr.log'
    with socket.socket() as s:s.bind(('127.0.0.1',0));port=s.getsockname()[1]
    os.environ['USB_BRIDGE_PORT']=str(port)
    cmd=[a.qemu,'-M','classpad,vram=0x0c000000,usbbridge=usb0','-kernel',a.kernel,'-display','none','-monitor','none','-serial','file:'+str(serial),'-qmp',f'unix:{qpath},server=on,wait=off','-chardev',f'socket,id=usb0,host=127.0.0.1,port={port},server=on,wait=off,nodelay=on','-no-reboot','-plugin',f'{backend}/spu_plugin.so,path={backend}'];report['command']=cmd
    c=q=None
    with err.open('w') as log:
        proc=subprocess.Popen(cmd,stderr=log)
        try:
            for _ in range(150):
                if qpath.exists():break
                if proc.poll() is not None:raise RuntimeError('QEMU startup failed')
                time.sleep(.05)
            q=QMP(qpath);c=usbcomm.USBComm(timeout=15)
            for _ in range(150):
                if serial.exists() and 'File_FindClose' in serial.read_text(errors='replace'):break
                time.sleep(.1)
            time.sleep(.5);q.key('ret');time.sleep(2);dev,cfg=c.enumerate();report['usb_device']=dev.hex();report['usb_config']=cfg.hex();version,echo=c.ping(b'render');assert version==5 and echo==b'render'
            # Original SPUDriver.full_reset sequence, real USB memory access.
            for addr,mask in ((0xa4150038,0x200),(0xa4150008,0x100),(0xa415003c,0x100)):c.write_value(addr,c.read_value(addr)&~mask)
            for addr,val in ((0xfe2ffc00,0xff),(0xfe2ffc04,0xff00),(0xfe2ffc10,0xff),(0xfe2ffc14,0xff00)):c.write_value(addr,val)
            c.write_value(0xfe2ffc24,c.read_value(0xfe2ffc24)&~1);time.sleep(.1);c.write_value(0xfe2ffc24,c.read_value(0xfe2ffc24)|1)
            for addr in (0xfe2ffd00,0xfe3ffd00):c.write_value(addr,1)
            for addr in (0xfe2ffd04,0xfe3ffd04):c.write_value(addr,1)
            time.sleep(.1)
            for addr in (0xfe2ffd00,0xfe3ffd00):c.write_value(addr,0)
            def write(addr,b):
                for i in range(0,len(b),a.chunk):c.write(addr+i,b[i:i+a.chunk])
            write(0xfe200000,code);write(0xfe240004,q23(model));write(0xfe280000,q23(128/(i+.5) for i in range(1024)))
            report['pram_readback']=c.read(0xfe200000,len(code))==code
            for i,angle in enumerate(a.angles):
                ct=math.cos(math.radians(angle));st=math.sin(math.radians(angle));matrix=[1.,0.,0.,0.,ct,-st,0.,st,ct,0.,0.,.3]
                c.write_value(0xfe240000,n2<<8);write(0xfe281000,q23(matrix));usbcomm.Screen(c).clear().show();c.write_value(0xfe2ffd04,0);t=time.monotonic();j=0
                while True:
                    done=c.read_value(0xfe240000)>>8;elapsed=time.monotonic()-t;q.shot(o/f'frame-{i:02}-{j:03}.ppm');j+=1
                    if done==42 or elapsed>a.timeout or 'disabled by exception' in err.read_text():break
                    time.sleep(.6)
                c.write_value(0xfe2ffd04,1);q.shot(o/f'view-{i:02}.ppm');frame=dict(angle=angle,done=done,elapsed=elapsed,captures=j);report['frames'].append(frame);print(frame,flush=True)
                if done!=42:break
            report['passed']=len(report['frames'])==len(a.angles) and all(f['done']==42 for f in report['frames']) and report['pram_readback']
        except Exception as e:report.update(passed=False,error=repr(e));raise
        finally:
            if c:c.close()
            if q and hasattr(q,'close'):q.close()
            if proc.poll() is None:proc.terminate();proc.wait(timeout=5)
            logtext=err.read_text();report['zero_unknowns']=logtext.count("'unknowns': {}")>=len(report['frames']) and 'disabled by exception' not in logtext;report['passed']=bool(report.get('passed')) and report['zero_unknowns'];(o/'report.json').write_text(json.dumps(report,indent=2));print(json.dumps(report,indent=2))
    return 0 if report['passed'] else 1
if __name__=='__main__':raise SystemExit(main())
