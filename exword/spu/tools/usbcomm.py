"""USB v5 adapter for the supplied XYPRAM host demo. Uses real USB bridge frames.
Set USB_BRIDGE_PORT; otherwise never connects to real hardware implicitly.
"""
import os,socket,struct,time
class USBComm:
    def __init__(self, timeout=10.0):
        self.s=socket.create_connection(('127.0.0.1',int(os.environ['USB_BRIDGE_PORT'])),timeout);self.s.settimeout(timeout);self.s.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1);self.buf=b''
    def send(self,t,b=b''):self.s.sendall(struct.pack('>BH',t,len(b))+b)
    def exact(self,n):
        b=b''
        while len(b)<n:
            x=self.s.recv(n-len(b))
            if not x:raise EOFError('bridge closed')
            b+=x
        return b
    def recv(self):
        t,n=struct.unpack('>BH',self.exact(3));b=self.exact(n);return t,b[0],b[1:]
    def ctrl(self,bm,req,val=0,n=0):
        self.send(2,struct.pack('<BBHHH',bm,req,val,0,n));data=b'';ack=False
        if bm&128 and n:
            while len(data)<n:
                self.send(4,struct.pack('>BH',0,64));t,e,b=self.recv()
                if t==0x83:ack=True;break
                if (t,e)!=(0x81,0):raise RuntimeError(('control',t,e))
                data+=b
                if len(b)<64:break
        if not ack:
            t,e,b=self.recv()
            if (t,e)!=(0x83,0):raise RuntimeError(('ACK',t,e))
        return data[:n]
    def enumerate(self):
        self.send(1);time.sleep(.2);self.ctrl(0,5,7);dev=self.ctrl(128,6,0x100,18);cfg=self.ctrl(128,6,0x200,255);self.ctrl(0,9,1);time.sleep(1);return dev,cfg
    def request(self,k,b=b''):
        raw=struct.pack('>II',k,len(b))+b
        for i in range(0,len(raw),512):self.send(3,b'\x02'+raw[i:i+512]);time.sleep(.012)
        while len(self.buf)<8 or len(self.buf)<8+struct.unpack_from('>I',self.buf,4)[0]:
            self.send(4,struct.pack('>BH',1,512));t,e,x=self.recv()
            if (t,e)!=(0x81,1):raise RuntimeError(('bulk',t,e))
            self.buf+=x
        kind,n=struct.unpack_from('>II',self.buf);b=self.buf[8:8+n];self.buf=self.buf[8+n:]
        if kind!=k:raise RuntimeError((hex(kind),b))
        return b
    def ping(self,b):r=self.request(0x1001,b);return struct.unpack_from('>I',r)[0],r[4:]
    def write(self,a,b,w=4):return self.request(0x2000+{1:1,2:2,4:3}[w],struct.pack('>I',a)+b)
    def read(self,a,n,w=4):return self.request(0x2010+{1:1,2:2,4:3}[w],struct.pack('>II',a,n))
    def write_value(self,a,v,w=4):return self.write(a,v.to_bytes(w,'big'),w)
    def read_value(self,a,w=4):return int.from_bytes(self.read(a,w,w),'big')
    def exec(self,code):return self.request(0x1003,code.encode()).decode()
    def close(self):self.s.close()

def spu_boot(c,log=print):
    for a,m in ((0xa4150038,0x200),(0xa4150008,0x100),(0xa415003c,0x100)):
        c.write_value(a,c.read_value(a)&~m)
    for a,v in ((0xfe2ffc00,0xff),(0xfe2ffc04,0xff00),(0xfe2ffc10,0xff),(0xfe2ffc14,0xff00)):c.write_value(a,v)
    for a in (0xfe2ffd00,0xfe3ffd00):c.write_value(a+4,1);c.write_value(a,0)

class Screen:
    ROWS=24
    COLORS={'dark':'gint.C_BLACK','green':'0x07e0','red':'0xf800','blue':'0x001f'}
    def __init__(self,c):self.c=c;self.cmd=[]
    def clear(self):self.cmd.append('gint.dclear(gint.C_WHITE)');return self
    def blank(self,row,count):self.cmd.append('gint.drect(0,%d,319,%d,gint.C_WHITE)'%(row*20,min(527,(row+count)*20-1)));return self
    def text(self,row,line,color='dark',align=None):self.cmd.append('gint.dtext(%d,%d,%s,%r)'%(max(0,(320-len(line)*8)//2) if align=='center' else 4,row*20,self.COLORS[color],line));return self
    def show(self):self.c.exec('\n'.join(self.cmd+['gint.dupdate()']));self.cmd=[];return self
class Progress:
    def __init__(self,c,n,title,interval=0):self.c=c;self.n=n;self.title=title
    def update(self,i,info,force=False):Screen(self.c).blank(0,3).text(0,self.title).text(1,'%d/%d %s'%(i,self.n,info)).show()
