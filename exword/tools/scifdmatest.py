#!/usr/bin/env python3
"""Bare-metal SCIF DMA regression: no OS or cross compiler."""
import argparse, json, socket, struct, subprocess, tempfile, time
from pathlib import Path
from dsptest import Program as BaseProgram, elf, QMP, OUT, DATA

class Program(BaseProgram):
    def write(self,addr,value,size=4):
        self.ld(1,addr); self.ld(0,value); self.op(0x2100|{1:0,2:1,4:2}[size])
    def read(self,addr,size=4):
        self.ld(1,addr); self.op(0x6010|{1:0,2:1,4:2}[size])
        if size==2: self.op(0x600d)
    def check(self,addr,name,value,size=4):
        self.read(addr,size); self.save(0,name,value)
    def wait_flag(self,addr,mask,label,clear=False,size=4):
        self.ld(1,addr); self.ld(2,mask); self.label(label)
        self.op(0x6010|{1:0,2:1,4:2}[size],0x2028)
        self.relative(0x8b00 if clear else 0x8900,label)

def make():
    p=Program(); p.ld(6,OUT)
    for a,v in [(0xa4150000,0x0f011112),(0xa4150024,0x5000),(0xa4150050,0x4384)]: p.write(a,v)
    p.write(0xa4410000,0x80,2); p.write(0xa4410004,255,1); p.write(0xa4410008,0x20,2)
    ch=0xfe008040; bk=0xfe008140; c=0x02041805
    for a,v in [(ch,DATA&0x1fffffff),(ch+4,0x0441000c),(ch+8,64),(bk,DATA&0x1fffffff),(bk+4,0x0441000c),(bk+8,64)]: p.write(a,v)
    p.write(0xfe009004,0x21,2); p.write(0xfe008060,1,2); p.write(ch+12,c)
    p.check(ch+8,'no TIE: no DMA request',64); p.check(0xa441001c,'FIFO empty before request',0,2); p.flush_literals()
    p.write(0xa4410008,0xa0,2); p.check(ch+8,'initial request fills only 16-byte FIFO',48); p.check(0xa441001c,'FIFO count',0x1000,2)
    for i in range(2):
        p.wait_flag(ch+12,1<<19,'half'+str(i)); p.check(ch+8,'half count '+str(i),32); p.write(ch+12,c)
        p.wait_flag(ch+12,2,'end'+str(i)); p.check(ch+8,'repeat reload count '+str(i),64)
        p.check(ch,'repeat reload SAR '+str(i),DATA&0x1fffffff)
        p.write(ch+12,c if i==0 else 0); p.flush_literals()
    p.wait_flag(0xa441001c,0x1f00,'drained',True,2)
    p.check(ch+8,'stop retains TCR',64); p.check(0xa441001c,'FIFO drained',0,2)
    p.ld(0,0x53434946); p.save(0,'complete',0x53434946)
    return p.finish(),bytes(range(64)),p.expected

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--qemu',required=True)
    p.add_argument('--machine',choices=['classpad','exword'],default='classpad')
    p.add_argument('--output',type=Path); a=p.parse_args()
    code,data,expected=make()
    with tempfile.TemporaryDirectory() as td:
        d=Path(td); elf(d/'scif.elf',code,data); audio=d/'capture.bin'; audio.touch()
        with socket.socket() as reserve:
            reserve.bind(('127.0.0.1',0)); port=reserve.getsockname()[1]
        cmd=[a.qemu,'-M',a.machine,'-kernel',str(d/'scif.elf'),'-display','none','-monitor','none','-serial','null','-serial',f'file:{audio}','-qmp',f'tcp:127.0.0.1:{port},server=on,wait=off','-S','-no-reboot']
        proc=subprocess.Popen(cmd,stderr=subprocess.DEVNULL); q=None
        try:
            q=QMP(port); q.cmd('cont'); deadline=time.monotonic()+10
            result=d/'result.bin'
            while True:
                time.sleep(.1)
                q.cmd('pmemsave',val=OUT&0x1fffffff,size=len(expected)*4,filename=str(result))
                got=struct.unpack('>%dI'%len(expected),result.read_bytes())
                if got[-1]==0x53434946 or time.monotonic()>deadline: break
            q.cmd('stop')
            report={'machine':a.machine,'checks':[{'name':name,'expected':f'{want:08x}','actual':f'{v:08x}','pass':v==want} for (name,want),v in zip(expected,got)],'capture_bytes':audio.stat().st_size,'capture_matches':audio.read_bytes()==data*2}
            report['passed']=all(x['pass'] for x in report['checks']) and report['capture_matches']
            print(json.dumps(report,indent=2))
            if a.output: a.output.write_text(json.dumps(report,indent=2))
        finally:
            if q: q.close()
            proc.terminate(); proc.wait(timeout=5)
    return 0 if report['passed'] else 1

if __name__=='__main__': raise SystemExit(main())
