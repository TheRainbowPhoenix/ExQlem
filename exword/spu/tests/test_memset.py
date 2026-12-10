import time
from pathlib import Path
import usbcomm

def run(c,q,out,count=128):
    if not 1<=count<=1024 or count%2: raise ValueError('count must be even, 2..1024')
    addr=0x0cf00000; target=addr+4; p=0xfe200000; reg=0xfe2ffd00; com=reg+0x38
    before=b'\x11\x22\x33\x44'+b'\x12\x34'*count+b'\x55\x66\x77\x88'
    expected=before[:4]+b'\x5a\xa5'*count+before[-4:]
    ver,echo=c.ping(b'memset');assert ver==5 and echo==b'memset'
    usbcomm.spu_boot(c);c.write_value(0xfe2ffc24,0);c.write_value(0xfe2ffc24,1);c.write_value(reg,0)
    img=bytes.fromhex((Path(__file__).parent / 'fixtures' / 'memset.hex').read_text());c.write(p,img,4);c.write(addr,before,4)
    for i,v in enumerate([target>>24,target&0xffffff,0x5aa5,count,0,0,0,0]):c.write_value(com+4*i,v)
    c.write_value(reg+4,0);c.write_value(com+28,1)
    end=time.monotonic()+15;statuses=[]
    while time.monotonic()<end:
        status=c.read_value(com+28);statuses.append(status)
        if status==0:break
        time.sleep(.05)
    c.write_value(reg+4,1);actual=c.read(addr,len(before),4);readback=c.read(p,len(img),4)==img
    passed=actual==expected and status==0 and readback
    matching=sum(actual[i:i+2]==b'\x5a\xa5' for i in range(4,len(before)-4,2));canaries=actual[:4]==before[:4] and actual[-4:]==before[-4:]
    print('memset: count',count,'COM7',statuses,'matching halfwords',matching,'canaries',canaries,'PRAM',readback,'PASS' if passed else 'FAIL',flush=True)
    (out/'before.bin').write_bytes(before);(out/'actual.bin').write_bytes(actual);(out/'expected.bin').write_bytes(expected)
    usbcomm.Screen(c).clear().text(0,'SPU memset: '+('PASS' if passed else 'FAIL')).text(2,'Halfwords: %d'%count).text(3,'COM7: %d'%status).show()
    return dict(passed=passed,count=count,statuses=statuses,matching=matching,pram=readback,canaries=canaries)
