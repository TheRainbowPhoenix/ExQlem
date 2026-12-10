"""ctypes adapter for the native DSP worker; CDLL calls release the GIL.
Decode once at upload/start using the existing silicon-derived ISA tables.
Unsupported static program words select the reference backend before execution.
No automatic mid-run restart or silently substituted result is allowed.
"""
import ctypes as C
import functools
import os
from pathlib import Path
import threading
import time
import isa

U=C.c_uint32; I=C.c_int32; Q=C.c_uint64; P=C.c_void_p
SP={'X':0,'Y':1,'IO':2}; NAMES=('X','Y','IO','BT_WRITE','BT_READ','FSI_TX','FSI_DAC')
NOP,LD,ST,MOV,IMM,LONG_LD,LONG_ST,LEA,CLR,ACCMOV,ACCIMM,XP_LD,UPDATE=range(13)
class Move(C.Structure):
    _fields_=[(s,I) for s in ('op','reg','src','sp','ptr','upd','imm','acc')]
class Insn(C.Structure):
    _fields_=[('word',U),('m',Move*2),('opm',Move*2)]
class Effect(C.Structure):
    _fields_=[(s,U) for s in ('sp','addr','value','aux')]+[('cycle',Q)]
library = os.environ.get('SPU_CORE_LIBRARY')
if library is None:
    library = Path(__file__).resolve().parents[1] / ('native_core.dll' if os.name == 'nt' else 'native_core.so')
lib = C.CDLL(str(Path(library).resolve()))
def bind(name,ret,*args):
    f=getattr(lib,'spu_'+name);f.argtypes=args;f.restype=ret;return f
new=bind('new',P);free=bind('free',None,P);insn=bind('insn',None,P,U,C.POINTER(Insn));load=bind('load',None,P,U,C.POINTER(U),U)
setmem=bind('set',None,P,U,U,U);getmem=bind('get',U,P,U,U);cell=bind('cell',U,P,U);setcell=bind('setcell',None,P,U,U)
decode_c=bind('decode',None,U,C.POINTER(Insn));decode_move_c=bind('decode_move',None,U,C.POINTER(Move));program_c=bind('program',I,P,C.POINTER(U),U);word_c=bind('word',None,P,U,U);start_pc=bind('start_pc',None,P,U);bus_latency=bind('bus_latency',I,P,U);
run=bind('run',U,P,U);effects=bind('effects',C.POINTER(Effect),P);stat=bind('stat',Q,P,U);read_done=bind('read_done',None,P,U,U)
class Unsupported(ValueError): pass
MODES={0:0,1:1,-1:-1,2:2,-2:-2,'+':3,'-':4,'r':5}
def mv(op=NOP,reg=0,src=0,sp=-1,ptr=-1,upd=99,imm=0,acc=0):return Move(op,reg,src,sp,ptr,upd,imm,acc)
def addr(p):return isa._ptr_cell(*p)
def half(h):
    k=h['k']
    if k=='mov':return mv(MOV,h['dst'],h['src'],acc=1)
    if k=='imm':return mv(IMM,h['dst'],imm=h['imm'],acc=1)
    return mv(LD if k=='ld' else ST,h['reg'],sp=SP[h['space']],ptr=addr(h['ptr']),upd=MODES[h['upd']],acc=1)
@functools.lru_cache(maxsize=32768)
def moves(m):
    d=isa.decode_move(m);k=d['cls']
    if k=='dual':return (half(d['x']),half(d['y']))
    if k in ('xp','yb','long','clr'):
        ptr=addr(d['ptr']);upd=MODES[d['upd']]
        if k=='clr':v=mv(CLR,sp=0,ptr=ptr,upd=upd)
        elif k=='long':v=mv(LONG_LD if d['dir']=='ld' else LONG_ST,d['acc'],ptr=ptr,upd=upd)
        else:v=mv((XP_LD if k=='xp' else LD) if d['dir']=='ld' else ST,d['reg'],sp=0 if k=='xp' else SP[d['space']],ptr=ptr,upd=upd,acc=not d.get('hi_only'))
    elif k=='stack':v=mv(LD if d['dir']=='ld' else ST,d['reg'],sp=0,ptr=47,imm=d['off'],acc=d['reg']<4)
    elif k=='mov':v=mv(MOV,d['dst'],d['src'],acc=d['dst']<4)
    elif k=='lea_s':v=mv(LEA,addr(d['dst']),47,imm=d['off'])
    elif k=='lea_i':v=mv(LEA,addr(d['dst']),addr(d['base']),imm=d['imm'])
    elif k=='lea_n':v=mv(LEA,addr(d['dst']),addr(d['base']),sp=isa._off_cell(d['dst'][0],d['n']))
    elif k=='imm':
        t=d['dst'];v=mv(ACCIMM,int(t[1]),imm=d['imm']) if isinstance(t,str) else mv(IMM,t,imm=d['imm'],acc=t<4)
    elif k=='s_add':v=mv(LEA,47,47,imm=d['imm'])
    elif k=='accmov':v=mv(ACCMOV,d['dst'],d['src'])
    elif k=='sub_off':v=mv(UPDATE,ptr=addr(d['ptr']),upd=4)
    elif k=='nop':v=mv()
    else:raise Unsupported(k)
    return (v,mv())
ALU=set(isa.ALU_OPS)
@functools.lru_cache(maxsize=65536)
def decode(w):
    op=w>>24;b=(w>>16)&255
    z=(mv(),mv());m=z;opm=z
    if op>=0x40:
        if not (op<0x80 or op==0xb5 or op in ALU or 0xc0<=op<=0xff):raise Unsupported('opcode %02x'%op)
        m=moves(w&0x7fff)
        if op<0x80:opm=moves(isa.opmove_field(w))
    return Insn(w,(Move*2)(*m),(Move*2)(*opm))
class Memory:
    def __init__(self,owner,space):self.d=owner;self.sp=space
    def __getitem__(self,k):return getmem(self.d.p,self.sp,k)
    def __setitem__(self,k,v):setmem(self.d.p,self.sp,k,v)
    def get(self,k,default=0):return self[k] if 0<=k<65536 else default
class Program:
    def __init__(self,d,words):self.d=d;self.words=list(words)
    def __getitem__(self,k):return self.words[k]
    def __setitem__(self,k,v):
        self.words[k]=v
        # No unsafe migration from an in-flight native state. A later
        # unsupported self-modification is an explicit fault, not a restart.
        word_c(self.d.p,k,v)
class NativeCore:
    backend='native-c'
    def __init__(self,index,prog,x,y,io):
        self.p=new()
        if not self.p:raise MemoryError('native DSP state')
        words=(U*len(prog))(*prog)
        if program_c(self.p,words,len(words)):raise Unsupported('PRAM image too large')
        for sp,data in enumerate((x,y,io)):
            if sp<2 and data:
                a=(U*(max(data)+1))()
                for k,v in data.items():a[k]=v&0xffffff
                load(self.p,sp,a,len(a))
            else:
                for k,v in data.items():setmem(self.p,sp,k,v)
        self.index=index;self.prog=Program(self,prog);self.x=Memory(self,0);self.y=Memory(self,1);self.io=Memory(self,2);self.thread=None;self.unknowns={};self.stopped=None
        self.quantum=int(os.getenv('SPU_NATIVE_QUANTUM','32768'))
        if not 1<=self.quantum<=65536:raise ValueError('SPU_NATIVE_QUANTUM out of range')
        if bus_latency(self.p,int(os.getenv('SPU_BUS_CYCLES','2'))):raise ValueError('SPU_BUS_CYCLES out of range')
        self.unserved=0;self.requested=0;self.wall_ns=0;self.cpu_ns=0;self.effect_cycles=[]
    def set_start(self,pc):start_pc(self.p,pc)
    def close(self):
        if getattr(self,'p',None):free(self.p);self.p=None
    def __del__(self):self.close()
    @property
    def cycles(self):return stat(self.p,0)
    @property
    def executed(self):return stat(self.p,1)
    @property
    def granted(self):return self.requested
    @property
    def transfers(self):return stat(self.p,3)
    @property
    def pc(self):return stat(self.p,4)
    @property
    def idle(self):return bool(stat(self.p,15))
    @idle.setter
    def idle(self,v):pass # host memory/PRAM setter wakes C core
    def external_io(self,a,v):setmem(self.p,2,a,v)
    def finish_read(self,val,ctrl):read_done(self.p,val,ctrl)
    def grant(self,budget,resume=False):
        self.thread=threading.current_thread().name
        actual=min(budget,self.quantum)
        if not resume:self.requested+=budget
        begin=time.perf_counter_ns();cpu=time.thread_time_ns()
        n=run(self.p,actual)
        self.wall_ns+=time.perf_counter_ns()-begin;self.cpu_ns+=time.thread_time_ns()-cpu
        self.unserved=budget-actual+stat(self.p,16)
        state=stat(self.p,5)
        self.stopped=None
        if state:
            self.stopped=('halt' if state==1 else 'idle' if state==2 else 'native-fault',self.pc)
            if state==3:self.unknowns={'native-error-%d-word-%08x'%(stat(self.p,6),stat(self.p,7)):1}
        p=effects(self.p);out=[];self.effect_cycles=[]
        for j in range(n):
            e=p[j];name=NAMES[e.sp];self.effect_cycles.append(e.cycle)
            if e.sp==3:out.append((name,e.addr,e.aux,e.value))
            elif e.sp==4:out.append((name,e.addr,e.aux,e.value))
            else:out.append((name,e.addr,e.value))
        return out
    def native_stats(self):return dict(backend=self.backend,fetches=stat(self.p,8),xreads=stat(self.p,9),yreads=stat(self.p,10),ioreads=stat(self.p,11),xwrites=stat(self.p,12),ywrites=stat(self.p,13),iowrites=stat(self.p,14),native_wall_ns=self.wall_ns,native_cpu_ns=self.cpu_ns,bus_latency=stat(self.p,18),unserved_last=self.unserved)
