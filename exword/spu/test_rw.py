#!/usr/bin/env python3
import argparse,hashlib,json,os,socket,struct,subprocess,sys,time
from pathlib import Path
from PIL import Image
from pack_high_hh3 import pack
from hh3_probe import QMP
from mirror_fls0 import export,ADDR,SIZE
from repack import E,P

def enable(source,dest):
    raw=Path(source).read_bytes();h=list(E.unpack_from(raw));segs=[]
    for i in range(h[10]):
        p=list(P.unpack_from(raw,h[5]+i*P.size));b=raw[p[1]:p[1]+p[4]]
        if p[2]==0x8cfc0000:b+=struct.pack('>I',0x464c5357);p[4]=p[5]=len(b)
        segs.append((p,b))
    out=bytearray(E.pack(*h)+b'\0'*(P.size*len(segs)))
    for i,(p,b) in enumerate(segs):out+=b'\0'*(-len(out)%4);p[1]=len(out);P.pack_into(out,E.size+i*P.size,*p);out+=b
    Path(dest).write_bytes(out)

def main():
    p=argparse.ArgumentParser();p.add_argument('--firmware',required=True);p.add_argument('--out',type=Path,required=True);p.add_argument('--root',type=Path,default=Path('/mnt/data/hh3-fix/root'));p.add_argument('--app',default='/mnt/data/SPUtr(2).hh3');p.add_argument('--rom',default='/mnt/data/fw3070(1).bin');p.add_argument('--qemu',default='/tmp/exq/bin/qemu-system-sh4eb');p.add_argument('--plugin',default=str(Path(__file__).with_name('spu_plugin.so')));a=p.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=True)
    r=pack(a.app,a.firmware,a.rom,a.root,o/'base.elf');enable(o/'base.elf',o/'app.elf');qpath=o/'qmp';qpath.unlink(missing_ok=True);serial=o/'serial.log';serial.unlink(missing_ok=True)
    cmd=[a.qemu,'-M','classpad,vram=0x0c000000','-kernel',str(o/'app.elf'),'-display','none','-monitor','none','-serial','file:'+str(serial),'-qmp',f'unix:{qpath},server=on,wait=off','-no-reboot','-plugin',f'{a.plugin},path={Path(a.plugin).resolve().parent}']
    proc=subprocess.Popen(cmd,stderr=open(o/'stderr.log','w'))
    try:
        for _ in range(100):
            if qpath.exists():break
            if proc.poll() is not None:raise RuntimeError('QEMU startup failed')
            time.sleep(.05)
        q=QMP(qpath)
        for i in range(160):
            log=serial.read_text(errors='replace') if serial.exists() else ''
            if 'File_Close committed' in log or 'PE: FAULT' in log:break
            time.sleep(.1)
        time.sleep(.5);q.call('stop');q.shot(o/'after.ppm');Image.open(o/'after.ppm').save(o/'after.png')
        r['dsp_words']=[q.hmp('xp /1wx %#x'%v) for v in (0xfe240040,0xfe280040,0xfe2ffd54)];q.call('pmemsave',val=ADDR,size=SIZE,filename=str(o/'overlay.bin'));r['mirror']=export((o/'overlay.bin').read_bytes(),o/'fls0');r['serial_log']=serial.read_text(errors='replace');r['passed']=bool(r['mirror']['files']) and 'File_Close committed' in r['serial_log'] and 'PE: FAULT' not in r['serial_log'];print(json.dumps(r,indent=2))
    except Exception as e:r['error']=repr(e);r['passed']=False;raise
    finally:
        proc.terminate();proc.wait(timeout=5);(o/'report.json').write_text(json.dumps(r,indent=2))
if __name__=='__main__':main()
