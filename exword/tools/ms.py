import gdb, time
gdb.execute('set pagination off')
gdb.execute('set architecture sh4a')
gdb.execute('set endian big')
gdb.execute('target remote :1234')
M={0xa00002ae:'Hardware initialization',0x80035ce2:'EXWord OS initialization',0x800617ec:'Audio DSP initialization',
0x80035c38:'LCD startup logo',0x8004b6fc:'NAND storage detection',0x80040dd2:'Mounting internal storage',
0x80054374:'Touch panels released check',0x80053f8c:'Setup handwriting contrast',0x8005424c:'Setup battery type',
0x80051a98:'Setup touch calibration',0x80053f44:'NAND unavailable error',0x80260080:'Dictionary application',0x80070dfc:'Firmware test menu'}
class B(gdb.Breakpoint):
    def __init__(s,a,n): super().__init__('*0x%x'%a); s.n=n; s.silent=True
    def stop(s):
        print('HIT %s' % s.n, flush=True); return False
for a,n in M.items(): B(a,n)
gdb.execute('continue')
