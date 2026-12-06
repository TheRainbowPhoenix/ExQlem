#!/usr/bin/env python3
"""Enumerate the bare-metal USB test device through the chardev bridge and echo bulk data."""
import os, socket, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from usbhost import UsbHost, Stall

HERE = os.path.dirname(os.path.abspath(__file__))

def port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

def main(qemu):
    sp, up = port(), port()
    elf = os.path.join(HERE, '..', 'test', 'usb.elf')
    p = subprocess.Popen([qemu, '-machine', 'exword,usbbridge=usb0', '-display', 'none', '-monitor', 'none',
        '-kernel', elf, '-serial', f'tcp:127.0.0.1:{sp},server=on,wait=on',
        '-chardev', f'socket,id=usb0,host=127.0.0.1,port={up},server=on,wait=off'],
        stderr=subprocess.PIPE)
    ser = None
    for _ in range(100):
        try: ser = socket.create_connection(('127.0.0.1', sp)); break
        except OSError: time.sleep(0.1)
    ser.settimeout(0.05)
    log = b''
    def pump():
        nonlocal log
        try:
            while True:
                d = ser.recv(4096)
                if not d: break
                log += d
        except (socket.timeout, OSError): pass
    time.sleep(0.5); pump()
    us = None
    for _ in range(100):
        try: us = socket.create_connection(('127.0.0.1', up)); break
        except OSError: time.sleep(0.1)
    h = UsbHost(us)
    res = []
    def t(name, ok): res.append(ok); print(('PASS ' if ok else 'FAIL ') + name)
    try:
        h.reset()
        h.set_address(7)
        d = h.get_descriptor(1, 0, 18)
        t('device descriptor (18 bytes, VID 07cf)', len(d) == 18 and d[8:10] == b'\xcf\x07')
        d8 = h.get_descriptor(1, 0, 8)
        t('short GET_DESCRIPTOR honours wLength', len(d8) == 8)
        c = h.get_descriptor(2, 0, 255)
        t('configuration descriptor with 2 endpoints', len(c) == 32 and c[27] == 0x81 and c[20] == 0x02)
        s0 = h.get_descriptor(3, 0, 255)
        t('string descriptor 0', s0 == bytes([4, 3, 9, 4]))
        try:
            h.get_descriptor(3, 5, 255); t('unknown string stalls', False)
        except Stall:
            t('unknown string stalls', True)
        h.set_configuration(1)
        h.control(0x40, 0x10, 0, 0, 8, b'ExQlemUS')
        back = h.control(0xc0, 0x11, 0, 0, 8)
        t('vendor control write/read round trip', back == b'ExQlemUS')
        h.bulk_out(2, b'hello exword')
        t('bulk echo 1', h.bulk_in(1) == b'HELLO EXWORD')
        h.bulk_out(2, b'x' * 64)
        t('bulk echo full 64-byte packet', h.bulk_in(1) == b'X' * 64)
        h.bulk_out(2, b'abc')
        t('bulk echo 3', h.bulk_in(1) == b'ABC')
        time.sleep(0.3); pump()
    except Exception as e:
        print('EXCEPTION', repr(e)); res.append(False)
    p.kill(); p.wait()
    print('--- guest serial log:'); print(log.decode(errors='replace').replace('\r', '').strip())
    ok = res and all(res) and b'USB DONE' in log
    print('-> OK' if ok else '-> FAILED'); sys.exit(0 if ok else 1)

main(os.environ.get('QEMU', sys.argv[1] if len(sys.argv) > 1 else 'qemu-system-sh4eb'))
