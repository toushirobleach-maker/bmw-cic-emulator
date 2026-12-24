#!/usr/bin/env python3
"""moip_lab.py -- a tiny MOIP 1.2 diagnosis client for the CIC emulator's fake-moip service.

usage: moip_lab.py [--unit car65 | --port N] [--tester F7] ECU REQUEST [REQUEST...]
  ECU and REQUEST are hex strings, e.g.  12 1A80 22F150 22F199
It reads the unit's "moip" host-forward port (QEMU hostfwd -> guest 127.0.0.1:10200), does the
handshake the real CFW clients do (offer 1.2, network 04, registry snapshot, REG_MODEL 06/<tester>)
and sends the requests in one session.  Replies are printed as hex bytes.

The virtual CIC gateway / DDE replies are in emulator/guest/fakes/moip/fake-moip.c:
  1A 80       -> 5A 80 45 4D 55             identification
  22 F1 50    -> 62 F1 50 45 4D 55          UDS identification
  22 F1 99    -> 62 F1 99 4F 4B             CUSTOM DID (returns ASCII "OK")
  3E 00/80/1/2-> 7E xx                      tester present
"""
import argparse, json, os, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))


def unit_port(unit):
    cic = os.environ.get('CIC_BIN') or os.path.join(ROOT, '.venv', 'bin', 'cic')
    out = subprocess.check_output([cic, 'ctl', '--unit', unit, 'status'], text=True)
    return int(json.loads(out)['ports']['moip'])


class Moip:
    def __init__(self, host, port, tester):
        self.tester = tester
        self.sock = socket.create_connection((host, port), timeout=5)
        self.sock.settimeout(5)
        self.network = False
        self.snapshot = False

    def close(self):
        try: self.sock.close()
        except OSError: pass

    def recv_exact(self, n):
        b = b''
        while len(b) < n:
            c = self.sock.recv(n - len(b))
            if not c: raise EOFError('MOIP connection closed')
            b += c
        return b

    def frame(self):
        h = self.recv_exact(2)
        n = int.from_bytes(h, 'big')
        if n < 4: raise ValueError('bad MOIP frame length')
        return h + self.recv_exact(n - 2)

    def handshake(self):
        self.sock.sendall(bytes.fromhex('000806DB00010002'))   # protocol offer 1.2
        self.sock.sendall(bytes.fromhex('00040109'))           # devdeviceregready
        end = time.time() + 6.0
        while time.time() < end:
            try: f = self.frame()
            except socket.timeout: break
            if f[2] == 6:                                        # version reply
                vmaj = (f[4] << 8) | f[5]
                if vmaj != 1: raise RuntimeError('MOIP protocol version %d' % vmaj)
            elif f[2] == 3 and len(f) == 4:
                self.network = f[3] == 4
            elif f[2] == 2 and f[3] == 0xdb and f[6] == 2 and f[8] == 10 and f[9] == 1:
                self.snapshot = True
            if self.network and self.snapshot: break
        if not (self.network and self.snapshot):
            raise RuntimeError('MOIP: no network 04 / registry snapshot')
        m = bytearray.fromhex('0008010005060000')
        m[6] = self.tester
        self.sock.sendall(bytes(m))                               # REG_MODEL 06/<tester>

    def query(self, ecu, req, timeout=3.0):
        n = 14 + len(req)
        f = bytearray(n.to_bytes(2, 'big') + bytes.fromhex('02DB0000060000500000') + bytes([self.tester, ecu]) + req)
        f[7] = self.tester
        self.sock.sendall(bytes(f))
        end = time.time() + timeout
        while time.time() < end:
            try: r = self.frame()
            except socket.timeout: break
            if len(r) < 15 or r[2] != 2 or r[3] != 0xdb: continue
            if r[6] != 6 or r[7] != self.tester or r[8] != 0 or r[9] != 0x50: continue
            if r[10] == 0x0c and r[12] == ecu and r[13] == self.tester:
                return r[14:]
            if r[10] == 0x0f:
                return None
        return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--unit', default=os.environ.get('CIC_UNIT') or 'car65')
    ap.add_argument('--port', type=int)
    ap.add_argument('--tester', type=lambda s: int(s, 16), default=0xF7)
    ap.add_argument('--wait', type=float, default=120, help='retry the handshake while the guest network/netinit comes up (seconds)')
    ap.add_argument('ecu', type=lambda s: int(s, 16))
    ap.add_argument('request', nargs='+', help='hex request bytes, e.g. 1A80 22F199')
    a = ap.parse_args(argv)
    port = a.port or unit_port(a.unit)
    print('MOIP 127.0.0.1:%d unit=%s tester=%02X ecu=%02X' % (port, a.unit, a.tester, a.ecu))
    end = time.time() + max(0.0, a.wait)
    waited = False
    while True:
        m = Moip('127.0.0.1', port, a.tester)
        try:
            m.handshake()
            break
        except (OSError, EOFError, RuntimeError) as e:
            m.close()
            if time.time() >= end:
                raise
            if not waited: print('waiting for guest network/netinit (UNIT-INETD-UP): %s' % e); waited = True
            time.sleep(2)
    try:
        print('handshake ok: protocol 1.2, network 04, registry 06/F7 snapshot, REG_MODEL %02X' % a.tester)
        for rs in a.request:
            req = bytes.fromhex(rs.replace(' ', ''))
            r = m.query(a.ecu, req)
            if r is None:
                print('%s -> timeout/no answer' % req.hex().upper())
            else:
                print('%s -> %s' % (req.hex().upper(), r.hex().upper()))
    finally:
        m.close()


if __name__ == '__main__':
    main()
