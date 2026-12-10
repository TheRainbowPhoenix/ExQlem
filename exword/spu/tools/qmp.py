"""Small QMP client shared by the optional integration tools."""
import json
import socket
import time
from pathlib import Path

class QMP:
    def __init__(self,path):
        self.s = socket.create_connection(path, 10) if isinstance(path, tuple) else socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        if not isinstance(path, tuple):
            self.s.connect(str(path))
        self.f = self.s.makefile('rwb')
        self.f.readline()
        self.call('qmp_capabilities')
    def call(self,name,**a):
        self.f.write(json.dumps({'execute':name,'arguments':a}).encode()+b'\n');self.f.flush()
        while True:
            line=self.f.readline()
            if not line:raise EOFError('QMP closed')
            r=json.loads(line)
            if 'return' in r:return r['return']
            if 'error' in r:raise RuntimeError(r)
    def hmp(self,cmd):return self.call('human-monitor-command',**{'command-line':cmd})
    def shot(self,p):self.call('screendump',filename=str(Path(p).resolve()))
    def key(self,k):
        for down in (True,False):self.call('input-send-event',events=[{'type':'key','data':{'down':down,'key':{'type':'qcode','data':k}}}]);time.sleep(.18)
    def word(self,addr):return int(self.hmp('xp /1wx %#x'%addr).split()[-1],16)
    def close(self):self.f.close();self.s.close()

