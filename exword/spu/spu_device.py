"""Experimental in-process ExQlem SPU device, driven by TCG plugin callbacks.
Reference ISA is supplied by the user. QEMU access stays in callback context;
workers consume cycle grants and return ordered memory/bus effects. Not a full
silicon board model: post-store hooks cannot enforce host read gating, bank
remaps, DMA visibility or VM migration. Standard observed bank profile only.
"""
import os,struct,sys,threading
from concurrent.futures import ThreadPoolExecutor
from stream_dsp import StreamDSP
import isa
import qemu_phys as bus
try:
    from native_backend import NativeCore, Unsupported
except (ImportError, OSError):
    NativeCore = None

M=0xffffff; GLOBAL=0xfe2ffc00; CPG=0x04150000
SIZES=(0x28000,0x38000,0xc000)
BANKS={0:0xff,4:0xff00,0x10:0xff,0x14:0xff00}

def log(*a):print('SPU:',*a,file=sys.stderr,flush=True)
def get32(a):return struct.unpack('>I',bus.read(a,4))[0]
def put32(a,v):bus.write(a,struct.pack('>I',v&0xffffffff))
def unpack(b):return list(struct.unpack('>%dI'%(len(b)//4),b))

class Core(StreamDSP):
    def __init__(self,index,prog,x,y,io):
        super().__init__(prog,x,y);self.index=index;self.io=io;self.fetch=self.stream();self.effects=[];self.pending=None;self.bus_wait=0;self.stopped=None;self.idle=False;self.cycles=0;self.granted=0;self.executed=0;self.transfers=0;self.thread=None;self.pc=0
    def wmem(self,space,a,v):
        a&=0xffff;v&=M
        super().wmem(space,a,v)
        if space in ('X','Y'):
            if a<(self.X_END if space=='X' else self.Y_END):self.effects.append((space,a,v))
        elif space=='IO':
            if a==0xff5c and v&0x11:
                if self.pending is not None:raise RuntimeError('BTCTRL start while busy')
                width={0:4,1:2,2:1}.get((v>>12)&3);direction=v&0x11
                if not width or direction not in (1,16):raise RuntimeError('unsupported BTCTRL %06x'%v)
                addr=((self.io.get(0xff56,0)&0xffff)<<16)|(self.io.get(0xff57,0)&0xffff)
                if addr%width or not 0x0c000000<=addr<=0x0d000000-width:raise RuntimeError('unsupported bus target %08x'%addr)
                val=((self.io.get(0xff58,0)&0xffff)<<16)|(self.io.get(0xff59,0)&0xffff)
                self.pending=(addr,width,direction,val,v);self.bus_wait=2
            self.effects.append(('IO',a,v))
    def external_io(self,a,v):self.io[a]=v&M;self.idle=False
    def signature(self):
        f=self.fetch.gi_frame
        if f is None:return None
        l=f.f_locals;i=l.get('i',0)
        # Only optimize quiescent loops without loop stack, pending MAC,
        # pending bus transfer or branch-delay hazards. Relative branch state.
        if self.loops or self.loop_issued or self.mpend or self.pending or self.ufwd:return None
        if l.get('slot_to',-1)>=i:return None
        return (self.pc,tuple(tuple(r) for r in self.bank),tuple(self.acc),self.xlatch,
                tuple(sorted((k-i,v) for k,v in l.get('pend',{}).items())),max(-1,l.get('squash_to',-1)-i))
    def grant(self,budget):
        self.thread=threading.current_thread().name;self.granted+=budget
        if self.stopped or self.idle:
            if self.idle:self.cycles+=budget
            return []
        # Bound worker latency. Excess grant is reported rather than silently
        # claiming all requested instructions were executed in real time.
        left=budget;seen=set();self.effects=[]
        while left>0 and (self.pending is None or self.pending[2]==16):
            if self.executed and self.executed%8192==0 and len(self.mem_reads)>8192:self.mem_reads.clear();self.mem_writes.clear()
            if len(self.effects)>8192:break
            if self.bus_wait:
                self.bus_wait-=1
                if not self.bus_wait and self.pending and self.pending[2]==16:
                    addr,w,_,val,ctrl=self.pending;self.effects.append(('BT_WRITE',addr,w,val&((1<<(8*w))-1)))
                    self.pending=None;self.io[0xff5c]=ctrl&~16;self.effects.append(('IO',0xff5c,ctrl&~16));self.transfers+=1
            try:n,self.pc=next(self.fetch)
            except StopIteration as e:self.stopped=e.value;break
            self.cycles+=n;self.executed+=n;left-=n
            if self.unknowns:self.stopped=('unknown',dict(self.unknowns),self.pc);break
            if self.pending and self.pending[2]==1:break
            if not self.effects and self.executed%4==0:
                sig=self.signature()
                if sig is not None and sig in seen:
                    self.idle=True;self.cycles+=max(0,left);break
                if sig is not None:seen.add(sig)
            if budget-left>=2048:break
        if self.pending and self.pending[2]==1:
            addr,w,_,val,ctrl=self.pending;self.effects.append(('BT_READ',addr,w,ctrl))
        out=self.effects;self.effects=[];return out
    def finish_read(self,val,ctrl):
        self.io[0xff5a]=(val>>16)&0xffff;self.io[0xff5b]=val&0xffff;self.io[0xff5c]=ctrl&~1;self.pending=None;self.bus_wait=0;self.transfers+=1

class Controller:
    def __init__(self):
        self.cores=[None,None];self.pool=[ThreadPoolExecutor(1,thread_name_prefix='DSP%d'%i) for i in range(2)]
        self.rst=[1,1];self.hold=[1,1];self.started=[False,False];self.banks={};self.global_reset=0;self.cpg={};self.remainder=[0,0];self.stats=[]
        self.cpu_default=int(os.getenv('SPU_CPU_HZ','58982400'));self.pll1_default=int(os.getenv('SPU_PLL1_HZ','117964800'));self.pll2=int(os.getenv('SPU_PLL2_HZ','0'))
        self.active_rate=None;log('TCG integration loaded, 2 workers, standard bank profile only')
    def rate(self):
        fll=self.cpg.get(0x50,0);frq=self.cpg.get(0,0);clk=self.cpg.get(0x3c,0);mst=self.cpg.get(0x38,0)
        fllmul=fll&0x7ff
        if (fll>>14)&3==1:fllmul//=2
        pll=32768*fllmul*(((frq>>24)&63)+1) if fllmul and frq else self.pll1_default
        cpu=pll>>(((frq>>20)&15)+1) if fllmul and frq else self.cpu_default
        spu=(pll//2 if fllmul and frq else pll,self.pll2,0,0)[(clk>>7)&3]//((clk&63)+1) if not mst&0x200 else 0
        return cpu,spu
    def reset_core(self,i):
        if self.cores[i] is not None:
            self.record(i)
            if hasattr(self.cores[i],"close"):self.cores[i].close()
            self.cores[i]=None
        self.started[i]=False;self.remainder[i]=0
    def start(self,i):
        if not self.global_reset or self.rst[i] or self.hold[i]:return
        if any(self.banks.get(k)!=v for k,v in BANKS.items()):log('DSP%d refused: unsupported bank profile'%i,self.banks);return
        if self.started[i]:return
        base=0xfe200000+i*0x100000
        p,x,y=[unpack(bus.read(base+off,n)) for off,n in zip((0,0x40000,0x80000),SIZES)]
        io={a:get32((GLOBAL if a<0xff40 else GLOBAL+i*0x100000)+4*(a-0xff00))&M for a in isa.IOREG}
        args=(i,p,{j:w>>8 for j,w in enumerate(x)},{j:w>>8 for j,w in enumerate(y)},io)
        mode=os.getenv("SPU_BACKEND","auto")
        if mode not in ("auto","native","reference"):raise ValueError("SPU_BACKEND must be auto/native/reference")
        if mode!="reference" and NativeCore is not None:
            try:self.cores[i]=NativeCore(*args)
            except Unsupported as e:
                if mode=="native":raise
                log("DSP%d native fallback:"%i,e);self.cores[i]=Core(*args)
        elif mode=="native":raise RuntimeError("native_core.so missing")
        else:self.cores[i]=Core(*args)
        if os.getenv('SPU_START_MODE','legacy')=='vector':
            pc=p[0]&0xffff
            if hasattr(self.cores[i],'set_start'):self.cores[i].set_start(pc)
            else:self.cores[i].fetch=self.cores[i].stream(pc)
        self.started[i]=True
        log("DSP%d backend"%i,getattr(self.cores[i],"backend","python-reference"))
        log('DSP%d started'%i,'PRAM',','.join('%08x'%w for w in p[:4]))
    def store(self,a,n,v):
        if n!=4:
            # RAM sub-word writes while running: read merged host cell.
            if a>=0xfe200000 and (a&0xfffff)<0x90000:a&=~3;v=get32(a)
            else:return
        if CPG<=a<CPG+0x100:
            if a-CPG in (0,8,0x24,0x38,0x3c,0x50):self.cpg[a-CPG]=v
            return
        i=(a>>20)&1;off=a&0xfffff;core=self.cores[i]
        if 0xffc00<=off<0xffd00:
            reg=off-0xffc00
            if reg in BANKS:self.banks[reg]=v
            if reg==0x24:
                self.global_reset=v&1
                if not self.global_reset:
                    for j in (0,1):
                        self.reset_core(j);self.rst[j]=self.hold[j]=1
                        put32(GLOBAL+j*0x100000+0x100,1);put32(GLOBAL+j*0x100000+0x104,1)
            for d in self.cores:
                if d:d.external_io(0xff00+reg//4,v)
            return
        if 0xffd00<=off<0x100000:
            reg=off-0xffd00
            if reg==0:
                self.rst[i]=v&1
                if self.rst[i]:self.reset_core(i)
            elif reg==4:
                self.hold[i]=v&1
                if self.hold[i]:self.reset_core(i) # observed restart PC0; hold/resume nuance needs probe
                else:self.start(i)
            elif core:core.external_io(0xff40+reg//4,v)
            return
        if core and self.started[i]:
            if 0<=off<SIZES[0]:core.prog[off//4]=v;core.idle=False
            elif 0x40000<=off<0x40000+SIZES[1]:core.x[(off-0x40000)//4]=v>>8;core.idle=False
            elif 0x80000<=off<0x80000+SIZES[2]:core.y[(off-0x80000)//4]=v>>8;core.idle=False
    def record(self,i):
        d=self.cores[i]
        if d:
            rec=dict(core=i,thread=d.thread,cycles=d.cycles,executed=d.executed,granted=d.granted,transfers=d.transfers,stop=d.stopped,unknowns=dict(d.unknowns),pc=d.pc)
            rec.update(d.native_stats() if hasattr(d,"native_stats") else {"backend":"python-reference"})
            self.stats.append(rec);log('stats',rec)
    def flush(self,i,d,effects):
        base=0xfe200000+i*0x100000
        for effect in effects:
            sp,a,*v=effect
            if sp in ('X','Y'):
                region=1 if sp=='X' else 2
                if a<SIZES[region]//4:put32(base+(0x40000 if sp=='X' else 0x80000)+a*4,v[0]<<8)
            elif sp=='IO':
                if a in isa.IOREG:put32((GLOBAL if a<0xff40 else GLOBAL+i*0x100000)+4*(a-0xff00),v[0])
            elif sp=='BT_WRITE':bus.write(a,v[1].to_bytes(v[0],'big'))
            elif sp=='BT_READ':
                val=int.from_bytes(bus.read(a,v[0]),'big');d.finish_read(val,v[1])
                for r in (0xff5a,0xff5b,0xff5c):put32(GLOBAL+i*0x100000+4*(r-0xff00),d.io[r])
    def tick(self,n):
        cpu,spu=self.rate()
        if self.active_rate!=(cpu,spu):self.active_rate=(cpu,spu);log('clock CPU=%d SPU=%d'%(cpu,spu))
        if not spu or not cpu:return
        jobs=[]
        for i,d in enumerate(self.cores):
            if d is None or self.hold[i] or self.rst[i] or d.stopped:continue
            grant,self.remainder[i]=divmod(n*spu+self.remainder[i],cpu)
            if grant:jobs.append((i,d,self.pool[i].submit(d.grant,grant)))
        for _ in range(64):
            if not jobs:break
            completed=[]
            for i,d,f in jobs:
                self.flush(i,d,f.result())
                remaining=getattr(d,'unserved',0)
                if remaining and not d.stopped:completed.append((i,d,remaining))
            jobs=[(i,d,self.pool[i].submit(d.grant,n,True)) for i,d,n in completed]
        if jobs:
            for i,d,f in jobs:self.flush(i,d,f.result())
            log('native grant backpressure: callback round limit')
    def close(self):
        for i in (0,1):
            self.pool[i].shutdown();self.reset_core(i)
