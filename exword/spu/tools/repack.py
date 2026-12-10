"""Replace only PEFS in a combined native-test ELF, preserving app and firmware."""
import struct,sys
from pathlib import Path
E=struct.Struct('>16sHHIIIIIHHHHHH'); P=struct.Struct('>IIIIIIII')
def repack(source,guest,dest):
    return repack_files(source,{'hello.py':Path(guest).read_bytes()},dest)
def repack_files(source,files,dest):
    raw=Path(source).read_bytes(); h=list(E.unpack_from(raw)); table=b''; payload=b''; start=12+140*len(files)
    for name,data in files.items():
        assert len(name.encode())<128
        table+=struct.pack('>128sIII',name.encode(),0,len(data),start+len(payload));payload+=data
    fs=struct.pack('>III',0x50454653,len(files),start+len(payload))+table+payload
    assert h[0][:7]==b'\x7fELF\x01\x02\x01' and h[2]==42
    seg=[]
    for i in range(h[10]):
        p=list(P.unpack_from(raw,h[5]+i*P.size)); d=raw[p[1]:p[1]+p[4]]
        if p[2]==0x82000000: d=fs;p[4]=p[5]=len(d)
        seg.append((p,d))
    assert sum(p[2]==0x82000000 for p,d in seg)==1
    h[5]=E.size;h[6]=0;h[11:]=[0,0,0];out=bytearray(E.pack(*h)+b'\0'*(P.size*len(seg)))
    for i,(p,d) in enumerate(seg):
        out+=b'\0'*(-len(out)%4);p[1]=len(out);P.pack_into(out,E.size+i*P.size,*p);out+=d
    Path(dest).write_bytes(out)
if __name__=='__main__':repack(*sys.argv[1:])
