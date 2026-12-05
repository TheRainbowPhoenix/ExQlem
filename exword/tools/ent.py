import gdb, struct, os
gdb.execute('set pagination off'); gdb.execute('set architecture sh4a'); gdb.execute('set endian big'); gdb.execute('target remote :1234')
class B(gdb.Breakpoint):
    def stop(s):
        g=lambda r:int(gdb.parse_and_eval('$'+r))&0xffffffff
        print('BP %s pc=%08x pr=%08x r4=%08x r5=%08x r15=%08x'%(s.location,g('pc'),g('pr'),g('r4'),g('r5'),g('r15')),flush=True)
        return False
for a in os.environ['BPS'].split(','): B('*'+a)
gdb.execute('continue')
