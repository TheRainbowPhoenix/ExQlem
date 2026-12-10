"""Independent expected products and real USB dual-core/clock-gating checks."""
import struct,time
import isa,usbcomm

def run(c,q,out):
    p=isa.warmup()+[isa.LD_X(4,0x320),isa.LD_X(5,0x321),0xd00c7e9c,isa.FILLER,
                     isa.op38(0x71,0x360),isa.op38(0x69,0x361),isa.op38(0x79,0x362),isa.sti('X',0x5a,0x3f0)]
    img=isa.finish(p); inputs=[(0x200000,0x100000),(0x100001,0x080003)];checks={};details={}
    usbcomm.spu_boot(c);c.write_value(0xfe2ffc24,0);c.write_value(0xfe2ffc24,1)
    for i,(a,b) in enumerate(inputs):
        base=0xfe200000+i*0x100000;x=base+0x40000;reg=base+0xffd00
        c.write_value(reg,0);c.write(base,img,4)
        c.write(x+0x320*4,struct.pack('>II',a<<8,b<<8),4);c.write(x+0x360*4,b'\xde\xad\xbe\x00'*3,4);c.write_value(x+0x3f0*4,0)
    mst=0xa4150038;clk=0xa415003c;old=c.read_value(mst)
    c.write_value(mst,old|0x200)
    c.exec('machine.mem32[0xfe2ffd04]=0\nmachine.mem32[0xfe3ffd04]=0')
    time.sleep(.25)
    for i in range(2):checks['gated%d'%i]=c.read_value(0xfe240000+i*0x100000+0x3f0*4)==0
    # Clock now enabled at PLL1/4. Both cores are ready before the same grant.
    c.write_value(clk,3);c.write_value(mst,old&~0x200)
    time.sleep(.5)
    # While the cores are alive change divider, gate, and enable again.
    c.write_value(clk,7);time.sleep(.15);c.write_value(mst,old|0x200);time.sleep(.15);c.write_value(mst,old&~0x200);time.sleep(.15)
    for i,(a,b) in enumerate(inputs):
        x=0xfe240000+i*0x100000;reg=0xfe2ffd00+i*0x100000
        c.write_value(reg+4,1)
        vals=[w>>8 for w in struct.unpack('>III',c.read(x+0x360*4,12,4))];prod=2*a*b;expected=[(prod>>24)&0xffffff,prod&0xffffff,(prod>>48)&0xffffff]
        flag=c.read_value(x+0x3f0*4)>>8;checks['mac%d'%i]=vals==expected and flag==0x5a
        details[str(i)]={'inputs':[a,b],'actual':vals,'expected':expected,'done':flag}
    # Domain reset must preserve P/X/Y; check core hold/reset assertion too.
    c.write_value(0xfe2ffc24,0);c.write_value(0xfe2ffc24,1)
    for i in range(2):
        reg=0xfe2ffd00+i*0x100000;pbase=0xfe200000+i*0x100000
        checks['reset%d'%i]=c.read_value(reg)==1 and c.read_value(reg+4)==1
        c.write_value(reg,0);checks['preserve%d'%i]=c.read(pbase,len(img),4)==img and c.read_value(pbase+0x40000+0x3f0*4)>>8==0x5a
    passed=all(checks.values());print('DUAL',checks,details,'PASS' if passed else 'FAIL',flush=True)
    usbcomm.Screen(c).clear().text(0,'DUAL DSP / MAC '+('PASS' if passed else 'FAIL')).text(2,'DSP0: '+str(details['0']['actual'])).text(3,'DSP1: '+str(details['1']['actual'])).show()
    return dict(passed=passed,checks=checks,details=details)
