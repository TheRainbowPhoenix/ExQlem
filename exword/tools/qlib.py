"""Helper to drive the exword QEMU machine: screenshots, touch, memory dumps."""
import socket, subprocess, time, os, re, json
QEMU='/home/claude/qemu-src/qemu/b2/qemu-system-sh4eb'
W,H=528,320
class Q:
    def __init__(self, machine_opts='dump=/home/claude/w/cn', extra=(), log='/tmp/qlib.log'):
        self.mon='/tmp/qlib-mon.sock'; self.qmp='/tmp/qlib-qmp.sock'
        for p in (self.mon,self.qmp):
            if os.path.exists(p): os.unlink(p)
        self.p=subprocess.Popen([QEMU,'-machine','exword,'+machine_opts,'-display','none','-serial','none',
            '-monitor','unix:%s,server,nowait'%self.mon,'-qmp','unix:%s,server,nowait'%self.qmp,
            '-d','unimp,guest_errors','-D',log,*extra])
        for _ in range(100):
            if os.path.exists(self.mon) and os.path.exists(self.qmp): break
            time.sleep(.1)
        self.m=socket.socket(socket.AF_UNIX); self.m.connect(self.mon); self.m.settimeout(3)
        self.q=socket.socket(socket.AF_UNIX); self.q.connect(self.qmp); self.q.settimeout(3)
        self.q.recv(4096); self.q.sendall(b'{"execute":"qmp_capabilities"}\n'); self.q.recv(4096)
        self.hmp('')
    def hmp(self,c):
        self.m.sendall((c+'\n').encode()); time.sleep(.25)
        try: return re.sub(r'\x1b\[[0-9;]*[A-Za-z]','',self.m.recv(65536).decode(errors='replace'))
        except Exception as e: return str(e)
    def qmpcmd(self,name,args=None):
        self.q.sendall(json.dumps({'execute':name,'arguments':args or {}}).encode()+b'\n'); time.sleep(.2)
        return self.q.recv(65536).decode(errors='replace')
    def touch(self,sx,sy,down):
        """sx,sy in screenshot (as shown) coordinates."""
        vx=int(sx*0x8000/W); vy=int(sy*0x8000/H)
        ev=[{'type':'abs','data':{'axis':'x','value':vx}},{'type':'abs','data':{'axis':'y','value':vy}},
            {'type':'btn','data':{'down':down,'button':'left'}}]
        return self.qmpcmd('input-send-event',{'events':ev})
    def tap(self,sx,sy,hold=1.0):
        self.touch(sx,sy,True); time.sleep(hold); self.touch(sx,sy,False); time.sleep(.3)
    def shot(self,path='/tmp/shot.png'):
        self.hmp('screendump /tmp/_qlib.ppm')
        from PIL import Image
        Image.open('/tmp/_qlib.ppm').save(path); return path
    def pc(self):
        r=self.hmp('info registers').split('CPU#0')[-1]
        m=re.search(r'pc=(0x[0-9a-f]+)',r); return m.group(1) if m else None
    def close(self):
        try: self.hmp('quit')
        except Exception: pass
        try: self.p.wait(5)
        except Exception: self.p.kill()
