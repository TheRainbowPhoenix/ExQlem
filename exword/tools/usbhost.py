"""Host side of the exword USB bridge (see hw/sh4/exword.c, "USB function controller").

Frames on the wire: type:u8 len:u16be payload, len counts the payload.
  host->dev  01 RESET | 02 SETUP[8] | 03 OUT[ep, data] | 04 INREQ[ep, max:u16be]
  dev->host  81 IN[ep, data] | 82 STALL[ep] | 83 ACK[ep]
"""
import socket, struct, time


class Stall(Exception):
    pass


class UsbHost:
    def __init__(self, sock, timeout=5.0):
        self.s = sock
        self.s.settimeout(timeout)
        self.buf = b''

    def _send(self, typ, payload=b''):
        self.s.sendall(bytes([typ]) + struct.pack('>H', len(payload)) + payload)

    def _recv(self):
        while True:
            if len(self.buf) >= 3:
                n = struct.unpack('>H', self.buf[1:3])[0]
                if len(self.buf) >= 3 + n:
                    typ, body = self.buf[0], self.buf[3:3 + n]
                    self.buf = self.buf[3 + n:]
                    return typ, body[0], body[1:]
            d = self.s.recv(4096)
            if not d:
                raise EOFError('device closed the bridge')
            self.buf += d

    def reset(self):
        self._send(0x01)
        time.sleep(0.1)

    def control(self, bm, req, val=0, idx=0, length=0, data=b''):
        """One control transfer.  Returns the IN data (b'' for OUT / no-data)."""
        self._send(0x02, struct.pack('<BBHHH', bm, req, val, idx, length))
        out = b''
        if not (bm & 0x80) and data:
            for i in range(0, len(data), 64):
                self._send(0x03, bytes([0]) + data[i:i + 64])
        got_ack = False
        if (bm & 0x80) and length:
            while len(out) < length:
                self._send(0x04, struct.pack('>BH', 0, 64))
                while True:
                    typ, ep, d = self._recv()
                    if typ == 0x81:
                        out += d
                        break
                    if typ == 0x82:
                        raise Stall('control %02x/%02x' % (bm, req))
                    if typ == 0x83:
                        got_ack = True
                        break
                if got_ack or len(d) < 64:
                    break
        while not got_ack:
            typ, ep, d = self._recv()
            if typ == 0x83:
                got_ack = True
            elif typ == 0x82:
                raise Stall('control %02x/%02x' % (bm, req))
        return out[:length]

    def bulk_out(self, ep, data):
        for i in range(0, max(len(data), 1), 64):
            self._send(0x03, bytes([ep]) + data[i:i + 64])

    def bulk_in(self, ep, maxlen=64):
        self._send(0x04, struct.pack('>BH', ep, maxlen))
        while True:
            typ, e, d = self._recv()
            if typ == 0x81:
                return d
            if typ == 0x82:
                raise Stall('bulk ep %d' % ep)

    # --- standard requests -------------------------------------------------
    def get_descriptor(self, typ, idx=0, length=255):
        return self.control(0x80, 6, (typ << 8) | idx, 0, length)

    def set_address(self, a):
        self.control(0x00, 5, a)

    def set_configuration(self, c):
        self.control(0x00, 9, c)
