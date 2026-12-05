import gdb, sys, struct
gdb.execute('set pagination off'); gdb.execute('set architecture sh4a'); gdb.execute('set endian big'); gdb.execute('target remote :1234')
class B(gdb.Breakpoint):
    def stop(s):
        pc=int(gdb.parse_and_eval('$pc'))&0xffffffff
        inf=gdb.selected_inferior()
        sp=int(gdb.parse_and_eval('$r15'))&0xffffffff
        pr=int(gdb.parse_and_eval('$pr'))&0xffffffff
        spc=int(gdb.parse_and_eval('$spc'))&0xffffffff
        print('STOP pc=%08x pr=%08x spc=%08x sp=%08x'%(pc,pr,spc,sp))
        m=inf.read_memory(sp,0x100); w=struct.unpack('>64I',bytes(m))
        print(' '.join('%08x'%x for x in w if 0x80000000<=x<0x80300000))
        return True
for a in sys.argv_addrs if hasattr(sys,'argv_addrs') else []: pass
import os
for a in os.environ['BPS'].split(','): B('*'+a)
gdb.execute('continue')
