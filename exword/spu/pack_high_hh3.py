"""Local-only high-linked HH3 boot ELF packer; preserves HH3 and firmware payloads."""
import hashlib,struct
from pathlib import Path
from repack import E,P

def pefs(root):
    items=[]
    if root:
        for p in sorted(Path(root).rglob('*')):
            items.append((p.relative_to(root).as_posix().encode(),int(p.is_dir()),b'' if p.is_dir() else p.read_bytes()))
    d=bytearray(12+140*len(items))
    for i,(name,dir,raw) in enumerate(items):
        struct.pack_into('>128sIII',d,12+i*140,name,dir,len(raw),len(d));d+=raw
    struct.pack_into('>III',d,0,0x50454653,len(items),len(d));return d

def pack(app,fw,rom,root,out):
    a=Path(app).read_bytes();f=Path(fw).read_bytes();r=Path(rom).read_bytes();assert r[0x14fffe0:0x14fffee]==b'2023.0209.1500';font=r[0x633f50:0x633f50+18432];assert set(struct.unpack('>9216H',font))=={0,65535}
    ah=E.unpack_from(a);fh=E.unpack_from(f);segments=[]
    for d,h,lo,hi in [(a,ah,0x8cc80000,0x8ce80000),(f,fh,0x8cfd0000,0x8cff0000)]:
        for i in range(h[10]):
            p=list(P.unpack_from(d,h[5]+i*P.size))
            if p[0]!=1:continue
            assert lo<=p[2] and p[2]+p[5]<=hi and p[4]<=p[5] and p[1]+p[4]<=len(d)
            segments.append((p,d[p[1]:p[1]+p[4]]))
    extras={0x8cfc0000:struct.pack('>II128s',0x50454254,ah[4],('\\fls0\\'+Path(app).name).encode()),0x82000000:pefs(root),0x814fffe0:b'2023.0209.1500\0',0x80020020:b'02.01.7002.0001\0',0x8c252800:font,0x8c1bea50:struct.pack('>IIII',0x1b8,0x104,0x9e5,0x660),0xa4150000:struct.pack('>I',0x0f011112),0xa4150024:struct.pack('>I',0x5000),0xa4150050:struct.pack('>I',0x4384)}
    for addr,d in extras.items():segments.append(([1,0,addr,addr,len(d),len(d),6,4],d))
    segments.sort(key=lambda t:t[0][2]);h=list(fh);h[5]=E.size;h[6]=0;h[10]=len(segments);h[11:]=[0,0,0];o=bytearray(E.pack(*h)+b'\0'*(P.size*len(segments)))
    for i,(p,d) in enumerate(segments):o+=b'\0'*(-len(o)%4);p[1]=len(o);P.pack_into(o,E.size+i*P.size,*p);o+=d
    out.write_bytes(o)
    return {'app_sha256':hashlib.sha256(a).hexdigest(),'firmware_sha256':hashlib.sha256(f).hexdigest(),'entry':hex(ah[4]),'app_payload_unchanged':True}

