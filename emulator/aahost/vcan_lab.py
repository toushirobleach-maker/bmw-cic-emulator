#!/usr/bin/env python3
"""vcan_lab.py -- text monitor/injector for the emulator's virtual CAN bus (guest TCP 10201).

usage:
  vcan_lab.py --unit car65 monitor                  # print every VCAN event (Ctrl-C to leave)
  vcan_lab.py --unit car65 send 6F1 0322F199        # ISO-TP SF request to the virtual DDE
  vcan_lab.py --unit car65 send 123 AABBCCDD        # any 11-bit CAN ID/data, logged + broadcast

The port is the unit's QEMU hostfwd (`ports.vcan`, car65 = 52151) -> guest 10201.
All connected clients are monitors of the text bus; sending a valid ISO-TP single frame on ID 06F1
(0L + KWP/UDS payload) makes the virtual DDE answer with ID 06F9.  IDs 06F1/06F9 are lab-assigned.
The CAN model has no arbitration/ACK/errors/timing and is not wired into the HMI.
"""
import argparse, json, os, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))


def unit_port(unit):
    cic = os.environ.get('CIC_BIN') or os.path.join(ROOT, '.venv', 'bin', 'cic')
    out = subprocess.check_output([cic, 'ctl', '--unit', unit, 'status'], text=True)
    return int(json.loads(out)['ports']['vcan'])


def pump(sock, secs):
    end = time.time() + secs
    while time.time() < end:
        sock.settimeout(max(0.01, min(0.2, end - time.time())))
        try:
            b = sock.recv(4096)
        except socket.timeout:
            continue
        if not b:
            break
        sys.stdout.write(b.decode('utf-8', 'replace'))
        sys.stdout.flush()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--unit', default=os.environ.get('CIC_UNIT') or 'car65')
    ap.add_argument('--port', type=int, help='vcan hostfwd port (else read ports.vcan from the unit status)')
    ap.add_argument('--wait', type=float, default=1.5, help='send: seconds to collect bus events after SEND')
    ap.add_argument('cmd', choices=['monitor', 'send'])
    ap.add_argument('rest', nargs=argparse.REMAINDER)
    a = ap.parse_args(argv)
    port = a.port or unit_port(a.unit)
    if a.cmd == 'send' and not a.rest:
        ap.error('send needs: ID DATA[hex]')
    s = socket.create_connection(('127.0.0.1', port), timeout=5)
    if a.cmd == 'send':
        line = 'SEND ' + ' '.join(a.rest) + '\n'
        s.sendall(line.encode())
        pump(s, a.wait)
    else:
        try:
            pump(s, 10 ** 9)
        except KeyboardInterrupt:
            pass
    s.close()


if __name__ == '__main__':
    main()
