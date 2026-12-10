import argparse,json,socket,struct,subprocess,time
from pathlib import Path
from repack import E,P

def pack(template,app,out,firmware=None):
    raw=Path(template).read_bytes(); h=list(E.unpack_from(raw)); ar=Path(app).read_bytes(); ah=E.unpack_from(ar); seg=[]
    for i in range(h[10]):
        p=list(P.unpack_from(raw,h[5]+i*P.size)); d=raw[p[1]:p[1]+p[4]]
        if p[2]==0x8c052800: continue
        if p[2]==0x8cfc0000: d=struct.pack('>II128s',0x50454254,ah[4],('\\fls0\\'+Path(app).name).encode());p[4]=p[5]=len(d)
        if p[2]==0x8cfd0000:
            if firmware:
                fr=Path(firmware).read_bytes();fh=E.unpack_from(fr);assert fh[10]==1
                p=list(P.unpack_from(fr,fh[5]));assert p[2]==0x8cfd0000;d=fr[p[1]:p[1]+p[4]]
            # Exact pinned CI firmware literal pool locations; reject mismatch.
            # Reserve [0x8cc80000,0x8ce80000) for high-linked HH3s.
            d=bytearray(d)
            patches=([(0x40c,0x001ad7ff,0x00e2d7ff),(0xb24,0x00bffffc,0x009ffffc),(0xb98,0x00bffffb,0x009ffffb),(0xd08,0x00bffffb,0x009ffffb),(0xd14,0x8ce80000,0x8cc80000)] if firmware else [(0x350,0x001ad7ff,0x00e2d7ff), (0x9f8,0x00bffffc,0x009ffffc), (0xbdc,0x00bffffb,0x009ffffb),(0xbe8,0x8ce80000,0x8cc80000)])
            for off,old,new in patches:
                assert struct.unpack_from('>I',d,off)[0]==old,(hex(off),hex(old))
                struct.pack_into('>I',d,off,new)
        seg.append((p,d))
    for i in range(ah[10]):
        p=list(P.unpack_from(ar,ah[5]+i*P.size))
        if p[0]==1:
            assert 0x8cc80000<=p[2] and p[2]+p[5]<=0x8ce80000
            seg.append((p,ar[p[1]:p[1]+p[4]]))
    seg.sort(key=lambda t:t[0][2]);h[5]=E.size;h[6]=0;h[10]=len(seg);h[11:]=[0,0,0];o=bytearray(E.pack(*h)+b'\0'*(P.size*len(seg)))
    for i,(p,d) in enumerate(seg):
        o+=b'\0'*(-len(o)%4);p[1]=len(o);P.pack_into(o,E.size+i*P.size,*p);o+=d
    Path(out).write_bytes(o)

class QMP:
    def __init__(self,path):
        self.s=socket.socket(socket.AF_UNIX);self.s.settimeout(4);self.s.connect(str(path));self.f=self.s.makefile('rwb');self.f.readline();self.call('qmp_capabilities')
    def call(self,name,**a):
        self.f.write(json.dumps({'execute':name,'arguments':a}).encode()+b'\n');self.f.flush()
        while True:
            r=json.loads(self.f.readline())
            if 'return' in r:return r['return']
            if 'error' in r:raise RuntimeError(r)
    def hmp(self,cmd):return self.call('human-monitor-command',**{'command-line':cmd})
    def shot(self,p):self.call('screendump',filename=str(Path(p).resolve()))
    def key(self,k):
        for down in (True,False):self.call('input-send-event',events=[{'type':'key','data':{'down':down,'key':{'type':'qcode','data':k}}}]);time.sleep(.18)

def main():
    a=argparse.ArgumentParser();a.add_argument('--qemu',required=True);a.add_argument('--kernel',required=True);a.add_argument('--app',required=True);a.add_argument('--firmware');a.add_argument('--out',required=True,type=Path);a=a.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=True);pack(a.kernel,a.app,o/'app.elf',a.firmware);qpath=o/'qmp';qpath.unlink(missing_ok=True)
    sock=socket.socket();sock.bind(('127.0.0.1',0));port=sock.getsockname()[1];sock.close()
    p=subprocess.Popen([a.qemu,'-M','classpad,vram=0x0c000000','-kernel',str(o/'app.elf'),'-display','none','-monitor','none','-serial',f'tcp:127.0.0.1:{port},server=on,wait=off','-qmp',f'unix:{qpath},server=on,wait=off','-no-reboot','-S'],stderr=open(o/'stderr.log','w'))
    report={}
    try:
        for _ in range(100):
            if qpath.exists():break
            time.sleep(.05)
        q=QMP(qpath);h=socket.create_connection(('127.0.0.1',port));h.settimeout(.3);q.call('cont');time.sleep(2);q.shot(o/'boot.ppm');report['registers']=q.hmp('info registers');b=b''
        try:
            while True:
                x=h.recv(8192)
                if not x:break
                b+=x
        except TimeoutError:pass
        (o/'serial-start.bin').write_bytes(b);report['serial_start']=b.decode(errors='replace')
        if 'SPUcomm' in a.app:
            from spucomm import encode_packet,CMD_PING,read_response
            h.settimeout(3);h.sendall(encode_packet(CMD_PING,b'\x04demo'))
            try:
                ty,pl=read_response(lambda:h.recv(1)[0],9);report['ping']={'type':ty,'payload':pl.hex()}
            except Exception as e:report['ping_error']=repr(e)
        else:
            q.key('ret');time.sleep(.6);q.shot(o/'after-enter.ppm');report['after_registers']=q.hmp('info registers')
        report['alive']=p.poll() is None
    except Exception as e:report['error']=repr(e)
    finally:
        (o/'report.json').write_text(json.dumps(report,indent=2));print(json.dumps(report,indent=2));p.terminate();p.wait(timeout=5)
if __name__=='__main__':main()
