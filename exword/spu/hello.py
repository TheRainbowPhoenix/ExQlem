# PythonExtra guest fixture, launched from its file browser.
import gint, memx, machine, struct

def screen(s):
    gint.dclear(gint.C_WHITE)
    gint.dtext(8, 8, gint.C_BLACK, s)
    gint.dupdate()

def exact(usb, n):
    b = bytearray()
    while len(b) < n:
        x = usb.read(min(1024, n-len(b)))
        if not x: raise EOFError('USB EOF')
        b.extend(x)
    return b

def send(usb, kind, data=b''):
    usb.write(struct.pack('>II', kind, len(data)))
    for i in range(0,len(data),1024): usb.write(data[i:i+1024])
    usb.flush()

def require(ok, code, message):
    if not ok: raise ValueError(code, message)

def run(usb):
    while True:
        kind, n = struct.unpack('>II', exact(usb,8))
        if n > 65536: raise ValueError('oversized frame')
        data = exact(usb,n)
        try:
            if kind == 0x1001: result = struct.pack('>I',5)+data
            elif kind == 0x1002:
                send(usb,kind); return
            elif kind == 0x1004:
                screen(data.decode()); result = b''
            elif kind == 0x1003:
                out = []
                def printer(*a, **k): out.append(k.get('sep',' ').join(str(x) for x in a)+k.get('end','\n'))
                exec(data.decode(), {'print':printer, 'gint':gint, 'memx':memx, 'machine':machine})
                result = ''.join(out).encode()
            elif kind in (0x2001,0x2002,0x2003,0x2011,0x2012,0x2013,0x2021,0x2022,0x2023):
                width = 1 << ((kind & 15)-1)
                op = kind & 0xf0
                require(n >= 4,0xf0000011,'missing address')
                addr = int.from_bytes(data[:4],'big')
                require(addr % width == 0,0xf0000021,'unaligned address')
                if op == 0:
                    require((n-4)%width == 0,0xf0000022,'unaligned size')
                    for i in range(4,n,1024): memx.write(addr+i-4, memoryview(data)[i:i+1024],width)
                    result = b''
                elif op == 0x10:
                    require(n == 8,0xf0000011,'expected address and size')
                    size = int.from_bytes(data[4:],'big')
                    require(size <= 65536,0xf0000011,'read too large')
                    require(size%width == 0,0xf0000022,'unaligned size')
                    result = bytearray(size)
                    for i in range(0,size,1024): memx.read(memoryview(result)[i:i+1024],addr+i,width)
                else:
                    require(n == 12,0xf0000011,'expected address/xor/and')
                    _,xor_,and_ = struct.unpack('>III',data)
                    mem = (machine.mem8,machine.mem16,machine.mem32)[(kind&15)-1]
                    mask = (1 << (width*8))-1
                    mem[addr] = ((mem[addr]&and_)^xor_)&mask
                    result = (mem[addr]&mask).to_bytes(width,'big')
            else: raise ValueError(0xf0000001,'unknown packet')
            send(usb,kind,result)
        except Exception as e:
            if isinstance(e, ValueError) and len(e.args)==2 and isinstance(e.args[0],int): send(usb,e.args[0],e.args[1].encode())
            else: send(usb,0xf0000000,str(e).encode())

try:
    # Explicit initialization also makes this fixture usable once reset gates are modeled.
    for addr, mask in ((0xa4150038,0x200),(0xa4150008,0x100),(0xa415003c,0x100)):
        machine.mem32[addr] = machine.mem32[addr] & ~mask
    for addr,val in ((0xfe2ffc00,0xff),(0xfe2ffc04,0xff00),(0xfe2ffc10,0xff),(0xfe2ffc14,0xff00)):
        machine.mem32[addr] = val
    machine.mem32[0xfe2ffc24] = 0
    machine.mem32[0xfe2ffc24] = 1
    for addr in (0xfe2ffd00,0xfe3ffd00):
        machine.mem32[addr+4] = 1
        machine.mem32[addr] = 0
    # Distinct values across the six RAM windows; check after all writes.
    regions = (0xfe200000,0xfe240000,0xfe280000,0xfe300000,0xfe340000,0xfe380000)
    results = []
    for i, addr in enumerate(regions):
        memx.write(addr,bytes((0x12,0x34,i,0x00)),4)
    for i, addr in enumerate(regions):
        r = bytearray(4)
        memx.read(r,addr,4)
        results.append(r == bytes((0x12,0x34,i,0x00)))
    screen('MEMX %d/6; USB OPEN' % sum(results))
    with gint.USB() as usb:
        screen('USB READY')
        run(usb)
    screen('USB STOPPED')
except Exception as e:
    screen('ERROR: '+str(e))
    while True: pass
