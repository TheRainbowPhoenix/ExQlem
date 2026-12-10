"""Exercise all bus-through widths via actual DSP instructions, not host fills."""
import struct,time
import isa,usbcomm

def run(c,q,out):
    p=isa.warmup();dest=0x0cf00000;com=0xfe2ffd38;x=0xfe240000;pram=0xfe200000
    def setio(a,v):p.extend([isa.ldi_R(2,v),isa.op39(0x81,a)])
    def wait():
        k=len(p);p.extend([isa.op39(0x80,0xff5c),isa.alu(0xa8,2,2,3),isa.alu(0x93,0,2,0),isa.J(3,k)])
    p.append(isa.ldi_R(3,0x11));setio(0xff56,dest>>16)
    tests=[(0,4,0x89abcdef),(4,2,0x1234),(6,1,0xa5)]
    for i,(off,w,v) in enumerate(tests):
        setio(0xff57,off);setio(0xff58,v>>16);setio(0xff59,v&65535);setio(0xff5c,{4:0,2:0x1000,1:0x2000}[w]|16);wait()
        setio(0xff5c,{4:0,2:0x1000,1:0x2000}[w]|1);wait()
        p.extend([isa.op39(0x80,0xff5a),isa.ST_X(0x360+2*i,2),isa.op39(0x80,0xff5b),isa.ST_X(0x361+2*i,2)])
    p.append(isa.sti('X',0x5a,0x3f0));img=isa.finish(p)
    usbcomm.spu_boot(c);c.write_value(0xfe2ffc24,0);c.write_value(0xfe2ffc24,1);c.write_value(0xfe2ffd00,0)
    c.write(pram,img,4);c.write(dest,b'\x11'*16,4);c.write_value(x+0x3f0*4,0);c.write_value(0xfe2ffd04,0)
    end=time.monotonic()+10
    while time.monotonic()<end:
        if c.read_value(x+0x3f0*4)>>8==0x5a:break
        time.sleep(.025)
    c.write_value(0xfe2ffd04,1);actual=c.read(dest,16,4);expected=bytes.fromhex('89abcdef1234a5')+b'\x11'*9
    vals=[v>>8 for v in struct.unpack('>6I',c.read(x+0x360*4,24,4))];ref=[0x89ab,0xcdef,0,0x1234,0,0xa5];flag=c.read_value(x+0x3f0*4)>>8
    passed=actual==expected and vals==ref and flag==0x5a
    print('BUS',actual.hex(),expected.hex(),vals,ref,flag,'PASS' if passed else 'FAIL',flush=True)
    return dict(passed=passed,actual=actual.hex(),expected=expected.hex(),reads=vals,expected_reads=ref,done=flag)
