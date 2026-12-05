#!/usr/bin/env python3
"""Run exword QEMU for N seconds, run monitor commands, dump pc + screenshot."""
import socket, subprocess, sys, time, os
secs=float(sys.argv[1]) if len(sys.argv)>1 else 5
out=sys.argv[2] if len(sys.argv)>2 else '/tmp/shot.ppm'
extra=sys.argv[3:]
sock='/tmp/qmon.sock'
if os.path.exists(sock): os.unlink(sock)
p=subprocess.Popen(['/home/claude/qemu-src/qemu/b2/qemu-system-sh4eb','-machine','exword,'+os.environ.get('QOPTS','dump=/home/claude/w/cn'),'-display','none',
 '-monitor',f'unix:{sock},server,nowait','-serial','none','-d','unimp,guest_errors','-D','/tmp/q.log']+extra)
for _ in range(50):
    if os.path.exists(sock): break
    time.sleep(.1)
s=socket.socket(socket.AF_UNIX); s.connect(sock); s.settimeout(3)
def cmd(c):
    s.sendall((c+'\n').encode()); time.sleep(.3)
    try: return s.recv(65536).decode(errors='replace')
    except Exception as e: return str(e)
cmd('')
import re
t0=time.time(); pcs=[]
while time.time()-t0<secs:
    time.sleep(0.5)
    r=cmd('info registers')
    m=re.search(r'pc=(0x[0-9a-f]+)',r.split('CPU#0')[-1])
    if m: pcs.append(m.group(1))
print('PCs:',' '.join(pcs))
r=cmd('info registers'); print(r.split('CPU#0')[-1][:700])
print(cmd('screendump '+out))
cmd('quit'); p.wait(5)
