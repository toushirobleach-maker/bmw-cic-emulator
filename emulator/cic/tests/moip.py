"""MOIP lab: a host MOIP 1.2 client reaches the guest fake-moip, its virtual gateway emits a
synthetic CAN frame to the virtual DDE and the custom UDS DID 22F199 answers into the CIC.
Also checks a repeated session, the F4->DDE negative route and the VCAN log."""
import os, subprocess, sys
from .harness import Test

LAB = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', 'aahost', 'moip_lab.py'))


def query(unit, tester='F7', ecu='12', *reqs, wait=300):
    p = subprocess.run([sys.executable, LAB, '--unit', unit, '--tester', tester, '--wait', str(wait),
                        ecu] + list(reqs), capture_output=True, text=True, timeout=wait + 120)
    return p.stdout + p.stderr


def run(t: Test) -> int:
    with t.emu(name='moip', profile='f13-us65') as e:
        out = query(e.name, 'F7', '12', '1A80', '22F150', '22F199')
        t.C('MOIP 1.2 handshake + registry + REG_MODEL F7',
            'handshake ok: protocol 1.2, network 04, registry 06/F7 snapshot, REG_MODEL F7' in out, out[-300:])
        t.C('KWP 1A80 reply through virtual DDE', '1A80 -> 5A80454D55' in out, out[-300:])
        t.C('UDS 22F150 identification reply', '22F150 -> 62F150454D55' in out, out[-300:])
        t.C('custom (non-stock) DID 22F199 -> 62F1994F4B', '22F199 -> 62F1994F4B' in out, out[-300:])
        log = e.ctl.sh('cat /dev/shmem/moip.log')
        t.C('virtual gateway made ISO-TP CAN frames 6F1 -> 6F9',
            'VCAN TX id=6F1' in log and 'VCAN RX id=6F9' in log and 'GW tester=F7 target=12 bus=PT-CAN' in log,
            (log[-400:] if log else 'no moip log'))
        e.ctl.sh('/usr/bin/moip-query 12 1A80 22F199 > /dev/shmem/moipq.out 2>&1')
        q = e.ctl.sh('cat /dev/shmem/moipq.out')
        t.C('guest-side moip-query runs inside CIC and gets the custom reply',
            '1A80 -> 5A80454D55' in q and '22F199 -> 62F1994F4B' in q, q[-200:])
        out2 = query(e.name, 'F7', '12', '22F199')
        t.C('second MOIP session after disconnect still works', '22F199 -> 62F1994F4B' in out2, out2[-200:])
        out4 = query(e.name, 'F4', '12', '1A80')
        t.C('F4 cannot reach DDE (timeout/no answer) while handshake itself is OK',
            'handshake ok' in out4 and 'timeout/no answer' in out4, out4[-200:])
        t.C('fake-moip still alive after all sessions', 'fake-moip' in e.ctl.sh('pidin') and 'MOIP client connected' in log)
    return t.finish()
