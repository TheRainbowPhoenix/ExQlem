#!/usr/bin/env python3
"""Exercise the experimental DMA engine with a bounded physical bus."""
import argparse
import ctypes as C
import json
from pathlib import Path
import native_backend as n

READ = C.CFUNCTYPE(C.c_bool, C.c_void_p, n.U, C.POINTER(n.U))
WRITE = C.CFUNCTYPE(C.c_bool, C.c_void_p, n.U, n.U)


class Bus(C.Structure):
    _fields_ = [('opaque', C.c_void_p), ('read', READ), ('write', WRITE)]


service = n.bind('dma_service', n.I, n.P, C.POINTER(Bus), n.U)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    d = n.NativeCore(0, [0x3cd80700], {}, {}, {})
    memory = {}
    accepted = set(range(0x0cf00000, 0x0cf00100, 4)) | set(range(0xfe240000, 0xfe240100, 4))

    @READ
    def read(_, addr, result):
        if addr not in accepted:
            return False
        result[0] = memory.get(addr, 0)
        return True

    @WRITE
    def write(_, addr, value):
        if addr not in accepted:
            return False
        memory[addr] = value
        return True

    bus = Bus(None, read, write)
    results = []
    def configure(src, dst, count, control, lsa=0, lea=0):
        for reg, value in [(0xff4d, 1), (0xff48, 0), (0xff4b, 0), (0xff80, (src & 0xff800000) >> 8),
                           (0xff81, src & 0x7fffff), (0xff82, (dst & 0xff800000) >> 8),
                           (0xff83, dst & 0x7fffff), (0xff84, count), (0xff86, control),
                           (0xffa0, lsa), (0xffa1, lea)]:
            d.io[reg] = value

    source = 0x0cf00000
    target = 0xfe240000
    words = [0x11223300, 0x89abcd00, 0xaaff5500, 0xdeadbe00]
    memory.update({source + 4*i: v for i, v in enumerate(words)})
    configure(source, target, 4, 1)
    assert service(d.p, C.byref(bus), 2) == 2
    assert d.io[0xff84] == 2 and not d.io[0xff86] & 16
    assert service(d.p, C.byref(bus), 2) == 2
    assert [memory[target+4*i] for i in range(4)] == words
    assert d.io[0xff84] == 0 and d.io[0xff86] & 16 and d.io[0xff48] == 1
    assert service(d.p, C.byref(bus), 8) == 0
    results.append('incremental transfer and completion')
    configure(source, target, 4, 0x100001)
    assert service(d.p, C.byref(bus), 4) == 4
    assert [memory[target+4*i] for i in range(4)] == [words[0]]*4
    assert d.io[0xff81] == source & 0x7fffff
    results.append('fixed source')
    configure(source, target, 4, 0x201)
    d.io[0xffa0], d.io[0xffa1] = 0, 8
    assert service(d.p, C.byref(bus), 4) == 4
    assert [memory[target+4*i] for i in range(4)] == words[:2]*2
    results.append('circular source')
    configure(source, target, 4, 0x301, 0, 8)
    assert service(d.p, C.byref(bus), 4) == 4
    assert [memory[target+4*i] for i in range(2)] == words[2:]
    results.append('circular destination')
    configure(source, target, 4, 0xc06301, 0, 16)
    assert service(d.p, C.byref(bus), 4) == 4
    expected = [int.from_bytes(v.to_bytes(4, 'big')[1::-1], 'big') << 16 for v in words]
    assert [memory[target+4*i] for i in range(4)] == expected
    results.append('provisional PCM16 byte/half swap')
    configure(source, target, 1, 0x7001)
    assert service(d.p, C.byref(bus), 1) == -1 and d.io[0xff84] == 1 and not d.io[0xff86] & 16
    results.append('unsupported packed mode rejected')
    configure(source, target+0x100, 1, 1)
    assert service(d.p, C.byref(bus), 1) == -1 and d.io[0xff84] == 1 and not d.io[0xff86] & 16
    results.append('bus fault does not complete')
    d.close()
    report = {'passed': len(results), 'cases': results}
    if args.out:
        args.out.write_text(json.dumps(report, indent=2))
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
