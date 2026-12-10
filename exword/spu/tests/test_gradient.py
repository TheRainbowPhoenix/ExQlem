"""Upstream run_memset.py pattern over a configurable ClassPad framebuffer area.
DSP instructions and BTCTRL transactions are unmodified; no host pixel fills
except the initial white background. Verify guest RAM and capture QMP screen.
"""
import time,struct
from pathlib import Path
import usbcomm

def run(c,q,out,rows=32):
    if not 32<=rows<=528:raise ValueError('rows must be 32..528')
    width=320;vram=0x0c000000;base=0xfe200000;reg=0xfe2ffd00;com=reg+0x38
    usbcomm.spu_boot(c);c.write_value(0xfe2ffc24,0);c.write_value(0xfe2ffc24,1);c.write_value(reg,0)
    img=bytes.fromhex((Path(__file__).parent / 'fixtures' / 'memset.hex').read_text());c.write(base,img,4)
    usbcomm.Screen(c).clear().show();c.write_value(com+28,0);c.write_value(reg+4,0)
    expect=bytearray();stripes=[];start=time.monotonic()
    for i in range(32):
        y0=i*rows//32;y1=(i+1)*rows//32;addr=vram+y0*width*2;count=(y1-y0)*width
        r=(31-i)*8;b=i*8;color=((r>>3)<<11)|(b>>3)
        for k,v in enumerate([addr>>24,addr&0xffffff,color,count]):c.write_value(com+4*k,v)
        c.write_value(com+28,1);end=time.monotonic()+15
        while time.monotonic()<end:
            if c.read_value(com+28)==0:break
            time.sleep(.025)
        else:raise RuntimeError('COM7 timeout stripe %d'%i)
        expect+=struct.pack('>H',color)*count;stripes.append({'stripe':i,'pixels':count,'color':color})
        print('stripe %02d %d pixels %04X'%(i,count,color),flush=True)
    c.write_value(reg+4,1);actual=bytearray()
    for pos in range(0,len(expect),2048):actual+=c.read(vram+pos,min(2048,len(expect)-pos),4)
    (out/'expected.bin').write_bytes(expect);(out/'actual.bin').write_bytes(actual)
    pram=c.read(base,len(img),4)==img;match=actual==expect;passed=match and pram
    print('gradient:',rows,'rows',len(expect)//2,'pixels', 'match',match,'PRAM',pram,'elapsed',round(time.monotonic()-start,2),flush=True)
    return dict(passed=passed,rows=rows,pixels=len(expect)//2,stripes=stripes,pram=pram,match=match,elapsed=time.monotonic()-start)
