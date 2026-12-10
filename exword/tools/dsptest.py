#!/usr/bin/env python3
"""Raw-opcode SH4AL-DSP regression, using RuK sh4cc CPU73050 encodings.
Builds a big-endian ELF directly; no cross compiler or OS ROM needed.
"""
import argparse, json, socket, struct, subprocess, tempfile, time
from pathlib import Path
BASE, OUT, DATA = 0x8c010000, 0x8c020000, 0x8c030000

class Program:
    def __init__(self):
        self.code=[]; self.labels={}; self.refs=[]; self.literals=[]; self.expected=[]
    def op(self,*words): self.code.extend(words)
    def label(self,n): self.labels[n]=len(self.code)*2
    def ld(self,r,v):
        self.literals.append((len(self.code),r,v)); self.op(0)
    def relative(self,prefix,label):
        self.refs.append((len(self.code),prefix,label)); self.op(0)
    def save(self,r,name,value):
        self.op(0x2602|(r<<4),0x7604)
        self.expected.append((name,value&0xffffffff))
    def flush_literals(self):
        if not self.literals: return
        i=len(self.code); self.op(0,0x0009)
        if len(self.code)&1: self.op(0x0009)
        for j,r,v in self.literals:
            d=(len(self.code)*2-((j*2+4)&~3))//4
            assert 0<=d<=255
            self.code[j]=0xd000|(r<<8)|d
            self.op(v>>16,v&65535)
        self.code[i]=0xa000|(((len(self.code)*2-i*2-4)//2)&0xfff)
        self.literals=[]
    def finish(self):
        self.op(0xaffe,0x0009)
        for i,prefix,label in self.refs:
            d=(self.labels[label]-(i*2+4))//2
            assert -128<=d<=127
            self.code[i]=prefix|(d&255)
        self.flush_literals()
        return struct.pack('>%dH'%len(self.code),*self.code)

def make_program():
    p=Program()
    p.ld(6,OUT); p.ld(0,0x400010f0); p.op(0x400e,0x0102)
    p.save(1,'SR.DSP survives LDC',0x400010f0)
    p.op(0xe100); p.relative(0x8c00,'loop1'); p.relative(0x8e00,'end1')
    p.op(0x8a04,0x0009); p.label('loop1'); p.op(0x7101)
    p.label('end1'); p.op(0x7102)
    p.save(1,'LDRC immediate four repeats',12)
    p.op(0x0102); p.save(1,'RC exhausted',0x400010f0)
    p.ld(2,0x1003); p.op(0xe100)
    p.relative(0x8c00,'loop2'); p.relative(0x8e00,'end2')
    p.op(0x4234,0x0009); p.label('loop2'); p.op(0x7104)
    p.label('end2'); p.op(0x7101)
    p.save(1,'LDRC register masks to 12 bits',15); p.flush_literals()
    data=bytearray(0x200); struct.pack_into('>I',data,0,0xa1b2c3d4)
    for mode in range(16):
        size=4 if mode&2 else 2; store=bool(mode&1)
        addr=DATA+0x20+mode*8 if store else DATA
        if store: struct.pack_into('>I',data,addr-DATA,0xfeedface)
        start=addr+size if mode<4 else addr
        end=start-size if mode<4 else start+12 if mode>=12 else start+size if mode>=8 else start
        p.ld(4,start); p.op(0xe80c)
        if store:
            p.ld(0,0x89abcdef); p.op(0x408a) # LDS R0,X0
        p.op(0xf480|mode)
        if store:
            p.ld(7,addr); p.op(0x6072)
            want=0x89abcdef if size==4 else 0x89abface
        else:
            p.op(0x008a) # STS X0,R0
            want=0xa1b2c3d4 if size==4 else 0xa1b20000
        p.save(0,'MOVS mode %x data'%mode,want)
        p.save(4,'MOVS mode %x address'%mode,end)
        if mode%4==3: p.flush_literals()
    p.ld(0,0x44535021); p.save(0,'completion marker',0x44535021)
    return p.finish(),data,p.expected

def elf(path,code,data):
    seg=[(BASE,code,5),(OUT,bytes(0x1000),6),(DATA,data,6)]
    e=struct.pack('>16sHHIIIIIHHHHHH',b'\x7fELF\x01\x02\x01'+bytes(9),2,42,1,BASE,52,0,0,52,32,len(seg),0,0,0)
    o=bytearray(e+bytes(32*len(seg)))
    for i,(a,b,f) in enumerate(seg):
        o+=bytes(-len(o)%4)
        struct.pack_into('>IIIIIIII',o,52+i*32,1,len(o),a,a,len(b),len(b),f,4); o+=b
    path.write_bytes(o)

class QMP:
    def __init__(self,port):
        for _ in range(100):
            try: self.s=socket.create_connection(('127.0.0.1',port),timeout=4); break
            except OSError: time.sleep(.05)
        else: raise RuntimeError('QMP startup timeout')
        self.f=self.s.makefile('rwb'); self.f.readline(); self.cmd('qmp_capabilities')
    def cmd(self,op,**kw):
        self.f.write(json.dumps({'execute':op,'arguments':kw}).encode()+b'\n'); self.f.flush()
        while True:
            l=self.f.readline()
            if not l: raise RuntimeError('QMP closed')
            d=json.loads(l)
            if 'error' in d: raise RuntimeError(d['error'])
            if 'return' in d: return d['return']
    def close(self): self.f.close(); self.s.close()

def main():
    a=argparse.ArgumentParser()
    a.add_argument('--qemu',required=True)
    a.add_argument('--machine',choices=['classpad','exword'],default='classpad')
    a.add_argument('--output',type=Path)
    a=a.parse_args()
    code,data,expected=make_program(); report=[]
    with tempfile.TemporaryDirectory() as td:
        d=Path(td); elf(d/'dsp.elf',code,data)
        with socket.socket() as s:
            s.bind(('127.0.0.1',0)); port=s.getsockname()[1]
        cmd=[a.qemu,'-M',a.machine,'-kernel',str(d/'dsp.elf'),'-display','none','-monitor','none','-serial','null','-qmp',f'tcp:127.0.0.1:{port},server=on,wait=off','-S','-no-reboot']
        proc=subprocess.Popen(cmd,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL); q=None
        try:
            q=QMP(port); q.cmd('cont')
            result=d/'results.bin'; deadline=time.monotonic()+10
            while True:
                time.sleep(.1)
                q.cmd('pmemsave',val=OUT&0x1fffffff,size=len(expected)*4,filename=str(result))
                got=struct.unpack('>%dI'%len(expected),result.read_bytes())
                if got[-1]==0x44535021 or time.monotonic()>=deadline: break
            q.cmd('stop')
            for (name,want),v in zip(expected,got):
                report.append({'test':name,'expected':f'{want:08x}','actual':f'{v:08x}','pass':v==want})
                print(('PASS' if v==want else 'FAIL'),name,f'{v:08x}',f'expected {want:08x}')
            print('DSP DONE',sum(x['pass'] for x in report),'/',len(report))
            if a.output: a.output.write_text(json.dumps({'machine':a.machine,'results':report},indent=2))
        finally:
            if q: q.close()
            proc.terminate(); proc.wait(timeout=5)
    return 0 if all(x['pass'] for x in report) else 1

if __name__=='__main__': raise SystemExit(main())
