#!/usr/bin/env python3
"""Export the opt-in guest FLSW RAM overlay from a stopped ExQlem VM or dump.
No host paths are provided to the guest. Only validated relative paths are
written beneath an explicitly chosen mirror directory; no host deletions.
"""
import argparse,hashlib,json,os,socket,struct,tempfile
from pathlib import Path,PurePosixPath
ADDR=0x0ce80000; SIZE=0x140000; MAGIC=0x464c5357; DATA=4096; MAX=16

def qmp_snapshot(sock,dest):
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(15);s.connect(str(sock));f=s.makefile('rwb');f.readline()
        def call(name,**args):
            f.write(json.dumps({'execute':name,'arguments':args}).encode()+b'\n');f.flush()
            while True:
                line=f.readline()
                if not line:raise EOFError('QMP disconnected')
                r=json.loads(line)
                if 'return' in r:return r['return']
                if 'error' in r:raise RuntimeError(r['error'])
        call('qmp_capabilities');running=call('query-status')['running']
        if running:call('stop')
        try:call('pmemsave',val=ADDR,size=SIZE,filename=str(dest.resolve()))
        finally:
            if running:call('cont')

def parse(raw):
    if len(raw)!=SIZE:raise ValueError('incorrect overlay size')
    magic,version,generation,used=struct.unpack_from('>4I',raw)
    if (magic,version)!=(MAGIC,1) or not DATA<=used<=SIZE:raise ValueError('invalid overlay header')
    if struct.unpack_from('>I',raw,16+144*MAX)[0]:raise ValueError('guest writer active; retry after File_Close')
    entries=[];paths=set();ranges=[]
    for i in range(MAX):
        path=raw[16+144*i:16+144*i+128]
        state,size,off,cap=struct.unpack_from('>4I',raw,16+144*i+128)
        if not state:continue
        if b'\0' not in path:raise ValueError('unterminated name')
        name=path.split(b'\0',1)[0].decode('ascii');parts=name.split('/')
        if not name or any(x in ('','.','..') for x in parts) or any(ord(c)<32 or ord(c)>126 or c in '\\:' for c in name) or name in paths:raise ValueError('invalid path '+repr(name))
        paths.add(name)
        if state not in (1,2,3):raise ValueError('invalid entry state')
        if state==1:
            if size>cap or (cap and (off<DATA or off+cap>used or off%4096 or cap%4096)) or (not cap and (off or size)):raise ValueError('invalid file extent')
            if cap:ranges.append((off,off+cap))
            data=raw[off:off+size]
        else:data=b''
        entries.append((name,state,data))
    for a,b in zip(sorted(ranges),sorted(ranges)[1:]):
        if a[1]>b[0]:raise ValueError('overlapping file extents')
    return generation,entries

def export(raw,root):
    generation,entries=parse(raw);root=Path(root)
    if root.is_symlink():raise ValueError('mirror root symlink')
    root.mkdir(parents=True,exist_ok=True);root=root.resolve();report={'generation':generation,'files':[],'deleted':[]}
    for name,state,data in sorted(entries,key=lambda x:(x[0].count('/'),x[0])):
        p=root
        for component in name.split('/')[:-1]:
            p=p/component
            if p.is_symlink():raise ValueError('symlink in mirror path')
            p.mkdir(exist_ok=True)
        p=p/name.split('/')[-1]
        if p.is_symlink():raise ValueError('symlink destination')
        if state==3:report['deleted'].append(name);continue # never delete preexisting host files
        if state==2:p.mkdir(exist_ok=True);continue
        # New output folder recommended; atomically replace a regular local file.
        with tempfile.NamedTemporaryFile(dir=p.parent,prefix='.flsw-',delete=False) as t:
            tmp=Path(t.name);t.write(data);t.flush();os.fsync(t.fileno())
        try:os.replace(tmp,p)
        finally:tmp.unlink(missing_ok=True)
        report['files'].append(dict(path=name,bytes=len(data),sha256=hashlib.sha256(data).hexdigest()))
    return report

def main():
    p=argparse.ArgumentParser(description=__doc__);g=p.add_mutually_exclusive_group(required=True);g.add_argument('--qmp',type=Path);g.add_argument('--dump',type=Path);p.add_argument('--root',type=Path,required=True);p.add_argument('--snapshot',type=Path);p.add_argument('--report',type=Path);a=p.parse_args()
    if a.qmp:
        if a.snapshot:qmp_snapshot(a.qmp,a.snapshot);raw=a.snapshot.read_bytes()
        else:
            with tempfile.TemporaryDirectory() as d:
                f=Path(d)/'overlay.bin';qmp_snapshot(a.qmp,f);raw=f.read_bytes()
    else:raw=a.dump.read_bytes()
    report=export(raw,a.root);s=json.dumps(report,indent=2);print(s)
    if a.report:a.report.write_text(s+'\n')
if __name__=='__main__':main()
