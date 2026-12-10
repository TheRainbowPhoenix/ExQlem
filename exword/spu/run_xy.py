#!/usr/bin/env python3
"""Start a PythonExtra ELF packed with hello.py, then run the original demo."""
import argparse,json,os,socket,subprocess,sys,time
from pathlib import Path
from hh3_smoke import QMP
import usbcomm,demo_xypram

def main():
    p=argparse.ArgumentParser();p.add_argument('--qemu',required=True);p.add_argument('--kernel',required=True);p.add_argument('--out',required=True,type=Path);p.add_argument('--no-display',action='store_true');a=p.parse_args()
    o=a.out.resolve();o.mkdir(parents=True,exist_ok=False);qpath=o/'qmp'
    with socket.socket() as s:s.bind(('127.0.0.1',0));port=s.getsockname()[1]
    os.environ['USB_BRIDGE_PORT']=str(port)
    plugin=Path(__file__).with_name('spu_plugin.so').resolve()
    cmd=[a.qemu,'-M','classpad,vram=0x0c000000,usbbridge=usb0','-kernel',a.kernel,'-display','none','-monitor','none','-serial','file:'+str(o/'serial.log'),'-qmp',f'unix:{qpath},server=on,wait=off','-chardev',f'socket,id=usb0,host=127.0.0.1,port={port},server=on,wait=off,nodelay=on','-no-reboot','-plugin',f'{plugin},path={plugin.parent}']
    report={}
    with (o/'stderr.log').open('w') as err:
        proc=subprocess.Popen(cmd,stderr=err);c=q=None
        try:
            for i in range(150):
                if qpath.exists():break
                if proc.poll() is not None:raise RuntimeError('QEMU exited during boot')
                time.sleep(.05)
            q=QMP(qpath);c=usbcomm.USBComm(timeout=10)
            for i in range(150):
                if (o/'serial.log').exists() and 'File_FindClose' in (o/'serial.log').read_text(errors='replace'):break
                time.sleep(.1)
            time.sleep(.5);q.key('ret');time.sleep(2);dev,cfg=c.enumerate();report['device']=dev.hex();report['config']=cfg.hex()
            usbcomm.USBComm=lambda timeout=10:c
            sys.argv=['demo_xypram.py']+(['--no-display'] if a.no_display else [])
            rc=demo_xypram.main();report['passed']=rc==0;report['demo_exit']=rc
            q.shot(o/'result.ppm')
        except Exception as e:report.update(error=repr(e),passed=False)
        finally:
            if c:c.close()
            if q:q.close()
            if proc.poll() is None:proc.terminate();proc.wait(timeout=5)
    (o/'report.json').write_text(json.dumps(report,indent=2));print(json.dumps(report,indent=2));return 0 if report.get('passed') else 1
if __name__=='__main__':raise SystemExit(main())
