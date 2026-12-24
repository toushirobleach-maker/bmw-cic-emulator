"""MOIP lab: a host MOIP 1.2 client reaches the guest fake-moip, its virtual gateway emits a
synthetic CAN frame to the virtual DDE and the custom UDS DID 22F199 answers into the CIC.
Also checks a repeated session, the F4->DDE negative route and the VCAN log."""
import os, subprocess, sys
from .harness import Test

LAB = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', 'aahost', 'moip_lab.py'))
VCANLAB = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', 'aahost', 'vcan_lab.py'))


def query(unit, tester='F7', ecu='12', *reqs, port=None, wait=300):
    cmd = [sys.executable, LAB, '--unit', unit, '--tester', tester, '--wait', str(wait), ecu] + list(reqs)
    if port is not None:
        cmd += ['--port', str(port)]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=wait + 120)
    return p.stdout + p.stderr

def vcan_send(port, *args, wait=1.5):
    p = subprocess.run([sys.executable, VCANLAB, '--port', str(port), '--wait', str(wait), 'send'] + list(args),
                       capture_output=True, text=True, timeout=wait + 60)
    return p.stdout + p.stderr


def run(t: Test) -> int:
    with t.emu(name='moip', profile='f13-us65') as e:
        ports = e.ctl.status()['ports']
        port = ports['moip']
        vport = ports['vcan']
        out = query(e.name, 'F7', '12', '1A80', '22F150', '22F199', '22F190', port=port)
        t.C('MOIP 1.2 handshake + registry + REG_MODEL F7',
            'handshake ok: protocol 1.2, network 04, registry 06/F7 snapshot, REG_MODEL F7' in out, out[-300:])
        t.C('KWP 1A80 reply through virtual DDE', '1A80 -> 5A80454D55' in out, out[-300:])
        t.C('UDS 22F150 identification reply', '22F150 -> 62F150454D55' in out, out[-300:])
        t.C('custom (non-stock) DID 22F199 -> 62F1994F4B', '22F199 -> 62F1994F4B' in out, out[-300:])
        t.C('long VIN-like DID 22F190 returns 20 bytes',
            '22F190 -> 62F190574241454D553030303030303030303031' in out, out[-300:])
        log = e.ctl.sh('cat /dev/shmem/moip.log')
        t.C('virtual gateway made ISO-TP CAN frames 6F1 -> 6F9',
            'VCAN TX id=6F1' in log and 'VCAN RX id=6F9' in log and 'GW tester=F7 target=12 bus=PT-CAN' in log,
            (log[-400:] if log else 'no moip log'))
        t.C('20-byte reply segmented as ISO-TP FF -> FC -> CF',
            'VCAN RX id=6F9 dlc=8 10 14 62 F1 90 57 42 41' in log and 'VCAN FC id=6F1 dlc=3 30 00 00' in log and '[CF 1]' in log and '[CF 2]' in log, log[-500:])
        e.ctl.sh('/usr/bin/moip-query 12 1A80 22F199 > /dev/shmem/moipq.out 2>&1')
        q = e.ctl.sh('cat /dev/shmem/moipq.out')
        t.C('guest-side moip-query runs inside CIC and gets the custom reply',
            '1A80 -> 5A80454D55' in q and '22F199 -> 62F1994F4B' in q, q[-200:])
        out2 = query(e.name, 'F7', '12', '22F199', port=port)
        t.C('second MOIP session after disconnect still works', '22F199 -> 62F1994F4B' in out2, out2[-200:])
        out4 = query(e.name, 'F4', '12', '1A80', port=port)
        t.C('F4 cannot reach DDE (timeout/no answer) while handshake itself is OK',
            'handshake ok' in out4 and 'timeout/no answer' in out4, out4[-200:])
        vout = vcan_send(vport, '6F1', '0322F199')
        t.C('virtual CAN injector: raw 6F1 SF reaches the virtual DDE and gets 6F9',
            'VCAN INJECT id=6F1 dlc=4 03 22 F1 99' in vout and 'VCAN RX id=6F9' in vout and '05 62 F1 99 4F 4B' in vout,
            vout[-400:])
        raw = vcan_send(vport, '123', 'AABBCC')
        t.C('arbitrary 11-bit CAN ID/data is broadcast on the virtual bus',
            'VCAN INJECT id=123 dlc=3 AA BB CC' in raw, raw[-300:])
        vlong = vcan_send(vport, '6F1', '0322F190')
        t.C('raw CAN request gets the 20-byte segmented response too',
            'VCAN RX id=6F9 dlc=8 10 14' in vlong and 'VCAN FC id=6F1 dlc=3 30 00 00' in vlong and '[CF 2]' in vlong,
            vlong[-400:])
        t.C('fake-moip still alive after all sessions', 'fake-moip' in e.ctl.sh('pidin') and 'MOIP client connected' in log)
    return t.finish()
