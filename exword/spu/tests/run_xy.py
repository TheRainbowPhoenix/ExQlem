import argparse,contextlib,json,os,socket,subprocess,sys,time,traceback
from pathlib import Path
from qmp import QMP
from repack import repack
import usbcomm,demo_xypram

def main():
    p=argparse.ArgumentParser();p.add_argument('--qemu',required=True);p.add_argument('--kernel',required=True);p.add_argument('--out',required=True,type=Path);p.add_argument('--plugin',action='store_true');p.add_argument('--no-display',action='store_true');p.add_argument('--memset',action='store_true');p.add_argument('--dual',action='store_true');p.add_argument('--gradient',type=int);p.add_argument('--bus',action='store_true');p.add_argument('--count',type=int,default=128);a=p.parse_args();o=a.out.resolve();o.mkdir(parents=True,exist_ok=True);repack(a.kernel,Path(__file__).resolve().parents[1]/'tools'/'hello.py',o/'demo.elf');qpath=o/'qmp';qpath.unlink(missing_ok=True)
    with socket.socket() as s:s.bind(('127.0.0.1',0));port=s.getsockname()[1]
    os.environ['USB_BRIDGE_PORT']=str(port)
    cmd=[a.qemu,'-M','classpad,vram=0x0c000000,usbbridge=usb0','-kernel',str(o/'demo.elf'),'-display','none','-monitor','none','-serial','file:'+str(o/'serial.log'),'-qmp',f'unix:{qpath},server=on,wait=off','-chardev',f'socket,id=usb0,host=127.0.0.1,port={port},server=on,wait=off,nodelay=on','-no-reboot']
    if a.plugin:cmd+=['-plugin',f'{Path(__file__).resolve().parents[1]/"spu_plugin.so"},path={Path(__file__).resolve().parents[1]}']
    report={'command':cmd,'plugin':a.plugin}
    with (o/'stderr.log').open('w') as err:
        proc=subprocess.Popen(cmd,stderr=err);c=None
        try:
            for i in range(150):
                if qpath.exists():break
                if proc.poll() is not None:raise RuntimeError('QEMU exited during boot')
                time.sleep(.05)
            q=QMP(qpath);c=usbcomm.USBComm(timeout=10)
            for i in range(150):
                if (o/'serial.log').exists() and 'File_FindClose' in (o/'serial.log').read_text(errors='replace'):break
                time.sleep(.1)
            time.sleep(.5);q.key('ret');time.sleep(2);q.shot(o/'before-usb.ppm');dev,cfg=c.enumerate();report['device']=dev.hex();report['config']=cfg.hex();print('USB enumerated',dev.hex(),flush=True)
            # Adapt only transport creation: the test source and its oracle remain unchanged.
            usbcomm.USBComm=lambda timeout=10:c
            if a.bus:
                from test_bus import run
                report.update(run(c,q,o));rc=0 if report['passed'] else 1
            elif a.gradient:
                from test_gradient import run
                report.update(run(c,q,o,a.gradient));rc=0 if report['passed'] else 1
            elif a.dual:
                from test_dual import run
                report.update(run(c,q,o));rc=0 if report['passed'] else 1
            elif a.memset:
                from test_memset import run
                report.update(run(c,q,o,a.count));rc=0 if report['passed'] else 1
            else:
                sys.argv=['demo_xypram.py']+(['--no-display'] if a.no_display else [])
                rc=demo_xypram.main();report['passed']=rc==0
            q.shot(o/'result.ppm');report['demo_exit']=rc
        except Exception as e:
            report['error']=repr(e);report['passed']=False;traceback.print_exc()
            try:q.shot(o/'error.ppm')
            except Exception:pass
        finally:
            if c:
                try:c.close()
                except Exception:pass
            if proc.poll() is None:proc.terminate();proc.wait(timeout=5)
            report['qemu_exit']=proc.returncode;(o/'report.json').write_text(json.dumps(report,indent=2));print(json.dumps(report,indent=2),flush=True)
    return 0 if report.get('passed') else 1
if __name__=='__main__':raise SystemExit(main())
