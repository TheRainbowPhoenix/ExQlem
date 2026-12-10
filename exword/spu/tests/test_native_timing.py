#!/usr/bin/env python3
"""Deterministic cycle-accounting tests. These check the model, not silicon latency."""
import argparse,ctypes as C,json,os
from pathlib import Path
import native_backend as n
import isa
HALT=0x3cd80700

def main():
    p=argparse.ArgumentParser();p.add_argument('--out',type=Path,required=True);a=p.parse_args();checks={};detail={}
    # Compare independent pure-C move decoder with Python for the entire field.
    for i in range(32768):
        c=(n.Move*2)();n.decode_move_c(i,c)
        assert bytes(c)==bytes((n.Move*2)(*n.moves(i))),hex(i)
    checks['all_32768_move_fields']=True
    # Two independent MAC products plus two memory reads in ONE issue cycle.
    d=n.NativeCore(0,[0xdd140000|0x1020,isa.FILLER,HALT],{0:0x100000},{0:0x080000},{})
    n.setcell(d.p,4,0x200000);n.setcell(d.p,6,0x300000)
    d.grant(1);checks['dual_mac_and_xy_one_cycle']=d.executed==1 and d.native_stats()['xreads']==1 and d.native_stats()['yreads']==1 and n.cell(d.p,4)==0x100000 and n.cell(d.p,6)==0x080000
    d.grant(1);d.grant(1)
    # MAC operands must be the pre-move values, not the values just loaded.
    def acc(k):return (n.cell(d.p,60+k)&255)<<48|n.cell(d.p,56+k)<<24|n.cell(d.p,52+k)
    detail['dual_products']=[hex(acc(1)),hex(acc(3))];checks['parallel_reads_old_operands']=acc(1)==2*0x200000**2 and acc(3)==2*0x300000**2
    d.close()
    d=n.NativeCore(0,[isa.opmove(isa.NO_MOVE),HALT],{},{},{})
    d.grant(1);checks['two_cycle_opmove_not_split']=d.executed==0 and n.stat(d.p,17)==1
    d.grant(1);checks['two_cycle_opmove_completed']=d.executed==2 and d.pc==1;d.close()
    for latency in (2,4,8):
        d=n.NativeCore(0,[0x3710ff5c]+[isa.FILLER]*12+[HALT],{},{},{0xff56:0x0cf0,0xff57:0,0xff58:0x89ab,0xff59:0xcdef})
        assert n.bus_latency(d.p,latency)==0;events=[]
        for _ in range(15):
            es=d.grant(1);events+=list(zip(d.effect_cycles,es))
        start=next(c for c,e in events if e[:2]==('IO',0xff5c) and e[2]&16);end=next(c for c,e in events if e[0]=='BT_WRITE')
        detail['latency_%d'%latency]={'issue':start,'completion':end,'delta':end-start};checks['bus_write_delay_%d'%latency]=end-start==latency;d.close()
    d=n.NativeCore(0,[0x3b200008]+[0]*7+[0x342a0010,HALT],{},{},{})
    d.set_start(8);d.grant(8);checks['vector_start']=d.x[16]==42 and d.executed==1;d.close()
    # 0x39 long Y:X and IO accumulator load/store (new spudis evidence).
    d=n.NativeCore(0,[0x39000020,0x39010021,HALT],{0x20:0x123456},{0x20:0xabcdef},{})
    d.grant(8);checks['long_xy_39']=d.x[0x21]==0x123456 and d.y[0x21]==0xabcdef;d.close()
    r={'checks':checks,'detail':detail,'passed':all(checks.values())};a.out.write_text(json.dumps(r,indent=2));print(json.dumps(r,indent=2));return not r['passed']
if __name__=='__main__':raise SystemExit(main())
