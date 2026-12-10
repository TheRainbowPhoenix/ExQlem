#!/usr/bin/env python3
"""Run original HH3s packed by pythonextra-nativetest/tools/pack.py.
SPUtr fixture: python hh3_smoke.py --fixture-root ROOT
Pass ROOT to pack.py --root, then use --kind tr. No proprietary inputs included.
"""
import argparse,json,os,socket,struct,subprocess,time,sys
from pathlib import Path
WORDS=(0x342a0010,0x35ff0010,0x374dff55,0x3cd80700)
EXPECTED=[0x2a00,0xffffff00,0x4d]
from qmp import QMP
from verify_spu_container import fixture, verify

def checksum(b):
    a=c=0
    for x in b:a=(a+x)%255;c=(c+a)%255
    return bytes([a,c])
class Serial:
    def __init__(self,s):self.s=s
    def exact(self,n):
        b=b''
        while len(b)<n:
            x=self.s.recv(n-len(b))
            if not x:raise EOFError('serial closed')
            b+=x
        return b
    def xact(self,k,p,n):
        b=bytes([k])+p;self.s.sendall(b'\x5a'+b+checksum(b))
        deadline=time.monotonic()+4
        while self.exact(1)!=b'\x5a':
            if time.monotonic()>deadline:raise TimeoutError('sync')
        t=self.exact(1);p=self.exact(1 if t==b'\xff' else n)
        if self.exact(2)!=checksum(t+p) or t!=bytes([k]):raise RuntimeError(('serial response',t,p))
        return p
    def read(self,a):return struct.unpack('<I',self.xact(2,struct.pack('<BI',4,a),4))[0]
    def write(self,a,v):
        if self.xact(3,struct.pack('<BII',4,a,v),1)!=b'\0':raise RuntimeError('write status')
    def boot(self):
        for a,m in ((0xa4150038,0x200),(0xa4150008,0x100),(0xa415003c,0x100)):self.write(a,self.read(a)&~m)
        for a,v in ((0xfe2ffc00,0xff),(0xfe2ffc04,0xff00),(0xfe2ffc10,0xff),(0xfe2ffc14,0xff00)):self.write(a,v)
        if self.xact(0,b'\0',1)!=b'\0':raise RuntimeError('reset status')
        for a in (0xfe2ffd00,0xfe3ffd00):self.write(a,0)
    def run(self,i):
        base=0xfe200000+i*0x100000;reg=base+0xffd00
        self.write(reg,0);self.write(base+0x40040,0);self.write(base+0x80040,0)
        a=0xfe2ffc24;v=self.read(a);self.write(a,v&~1);time.sleep(.5);self.write(a,v|1);self.write(reg,0);time.sleep(.5)
        p=struct.pack('<IHB4I',base,4,4,*WORDS)
        if self.xact(5,p,1)!=b'\0':raise RuntimeError('write block status')
        self.write(reg+4,0);time.sleep(.2);self.write(reg+4,1)
        return [self.read(base+0x40040),self.read(base+0x80040),self.read(reg+0x54)]
def main():
    p=argparse.ArgumentParser();p.add_argument('--fixture-root',type=Path);p.add_argument('--kind',choices=['comm','tr']);p.add_argument('--qemu');p.add_argument('--kernel');p.add_argument('--plugin',type=Path,default=Path(__file__).resolve().parents[1] / 'spu_plugin.so');p.add_argument('--out',type=Path);p.add_argument('--mirror-tool',type=Path,help='Optional pythonextra-nativetest/tools/mirror_fls0.py for verifying writable SPUtr output');a=p.parse_args()
    if a.fixture_root:
        print(fixture(a.fixture_root));return 0
    if not all((a.kind,a.qemu,a.kernel,a.out)):p.error('kind, qemu, kernel and out required')
    o=a.out.resolve();o.mkdir(parents=True,exist_ok=False);path=o/'qmp';report={'kind':a.kind,'expected':EXPECTED}
    with socket.socket() as reserve:reserve.bind(('127.0.0.1',0));port=reserve.getsockname()[1]
    cmd=[a.qemu,'-M','classpad,vram=0x0c000000','-kernel',a.kernel,'-display','none','-monitor','none','-serial',(f'tcp:127.0.0.1:{port},server=on,wait=off,nodelay=on' if a.kind=='comm' else f'file:{o / "serial.log"}'),'-qmp',f'unix:{path},server=on,wait=off','-no-reboot','-S','-plugin',f'{a.plugin.resolve()},path={a.plugin.resolve().parent}']
    q=h=None
    with (o/'stderr.log').open('w') as err:
        proc=subprocess.Popen(cmd,stderr=err)
        try:
            for _ in range(100):
                if path.exists():break
                if proc.poll() is not None:raise RuntimeError('QEMU startup failed')
                time.sleep(.05)
            q=QMP(path)
            if a.kind=='comm':
                h=socket.create_connection(('127.0.0.1',port),4);h.settimeout(.25)
            q.call('cont');time.sleep(1)
            if a.kind=='comm':
                b=b''
                try:
                    while True:
                        x=h.recv(8192)
                        if not x:break
                        b+=x
                except TimeoutError:pass
                (o/'serial-start.bin').write_bytes(b);h.settimeout(4);c=Serial(h)
                r=c.xact(1,b'\x04demo',9);report['ping']=r.hex();assert r==b'\0\x01\0\0\x04demo'
                c.boot();report['actual']=[c.run(i) for i in range(2)];report['passed']=report['actual']==[EXPECTED,EXPECTED]
            else:
                time.sleep(6);report['actual']=[q.word(a) for a in (0xfe240040,0xfe280040,0xfe2ffd54)];report['passed']=report['actual']==EXPECTED
                report['scope']='DSP execution only; output file save not tested'
                if a.mirror_tool:
                    deadline=time.monotonic()+15
                    while 'File_Close committed' not in (o/'serial.log').read_text(errors='replace'):
                        if time.monotonic()>deadline:raise TimeoutError('SPUtr did not close the output file')
                        time.sleep(.1)
                    q.close();q=None
                    subprocess.run([sys.executable,str(a.mirror_tool.resolve()),'--qmp',str(path),'--root',str(o/'fls0'),'--report',str(o/'export.json')],check=True,timeout=20)
                    q=QMP(path)
                    report['saved_container']=verify(o/'fls0/spu/out/smoke.container.bin')
                    report['passed']=report['passed'] and report['saved_container']['passed']
                    report['scope']='DSP execution and actual writable fls0 export'
            q.shot(o/'after.ppm');report['registers']=q.hmp('info registers')
        except Exception as e:report.update(passed=False,error=repr(e))
        finally:
            if h:h.close()
            if q:q.close()
            if proc.poll() is None:proc.terminate();proc.wait(timeout=5)
    report['passed']=bool(report.get('passed')) and "'unknowns': {}" in (o/'stderr.log').read_text();(o/'report.json').write_text(json.dumps(report,indent=2));print(json.dumps(report,indent=2));return 0 if report['passed'] else 1
if __name__=='__main__':raise SystemExit(main())
