#!/usr/bin/env python3
"""Emulated car units: a profile (the car: image, coding, flash images, HDD layout) plus its state on disk.

A profile (firmware/profiles/<name>/profile.json) describes a car.  A unit's state lives in var/units/<name>/ (ephemeral units, which
tests use, in var/eph/<name>-<pid>-<ms>/):
  unit.json      profile, port slot, factory state
  nv-efs.bin     QEMU NV window 'efs': the car's EFS_RO flash file system (a byte copy of fs0p3 made at creation)
  nv-sys.bin     NV window 'sys': the equalizing, HBpersistence and logistics file systems (copies of fs0p1, fs0p5, fs0p6)
  nv-*.base      the NV contents at the start of the current session (tripwire baseline)
  hdd.img        sparse 80 GB disk, MBR with the six qnx6 partitions (formatted in the guest on the first boot)
  mtp-state.txt  settings the HMI hands to devices outside the head unit (display brightness)
  target.env     while running: how the car tools reach this unit (CIC_TARGET=emu[:NAME]; emulator-only credentials)
  guard/         per-session guard reports (tripwire)
"""
import fcntl
import glob
import json
import os
import secrets
import shutil
import socket
import struct
import subprocess
import tarfile
import time

import paths

from . import console, guard, snapshot

ROOT, UNITS = paths.ROOT, paths.UNITS
PROFILE_CACHE = paths.PROFILE_CACHE     # per profile: hdd-factory.img (formatted + seeded HDD, cloned into new units)
EMU_ENV = paths.EMU_ENV_FILE
GUEST_IP, HOST_IP = '169.254.199.99', '169.254.199.2'
PORT_BASE, SLOTS = 52000, 8          # slot k: 52000+100k + {21 ftp, 22 ssh, 23 telnet, 31 trace 7331, 44 console}


def profile(name):
    d = paths.profile_dir(name)
    if not os.path.isfile(os.path.join(d, 'profile.json')):
        raise SystemExit('no profile %s: `cic firmware list` shows the profiles; make one with `cic car dump` and `cic firmware import`, or `cic usb import`' % name)
    p = json.load(open(os.path.join(d, 'profile.json'))); p['_dir'] = d; return p

def emu_creds(quiet: bool = False) -> tuple[str, str]:
    """the EMULATOR-only account (emulator/emu.env), never the car's; created with a random password when missing.
    The password is baked into the unit image's /etc/shadow, so a new file means `cic image build` has to run again."""
    if not os.path.exists(EMU_ENV):
        with open(EMU_ENV, 'w') as f:
            os.chmod(EMU_ENV, 0o600)
            f.write("# Emulator-only credentials (the unit image's /etc/shadow holds this password). Not the car's.\n"
                    'CIC_USER=root\nCIC_PASS=%s\n' % secrets.token_urlsafe(9))
        if not quiet:
            console.say('[unit] created %s (emulator-only account): rebuild the unit image with `cic image build`' % EMU_ENV)
    with open(EMU_ENV) as f:
        env = dict(l.strip().split('=', 1) for l in f if '=' in l and not l.startswith('#'))
    return env['CIC_USER'], env['CIC_PASS']

def ports_of(slot):
    b = PORT_BASE + 100 * slot
    return {'ftp': b + 21, 'ssh': b + 22, 'telnet': b + 23, 'trace': b + 31, 'console': b + 44,
            'moip': b + 50, 'vcan': b + 51}     # hostfwd -> guest 10200 (MOIP) / 10201 (virtual CAN text bus)

def port_free(p):
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try: s.bind(('127.0.0.1', p)); return True
    except OSError: return False
    finally: s.close()

def pid_alive(pid):
    try: os.kill(pid, 0); return True
    except (OSError, TypeError): return False

def mbr(sectors, parts_gib):
    """MBR + EBR chain: three primary type-77 (0x4D) partitions, the rest as logical type-77 in an extended (0x05) one,
    1 MiB aligned.  QNX names them hd0t77, hd0t77.1, ... in table order (checked in the guest)."""
    al = 2048; tab = {}; lba = al; ent = []
    for g in parts_gib:
        n = g * (1 << 30) // 512; ent.append((lba, n)); lba += n + al
    if lba > sectors: raise SystemExit('HDD partitions larger than the disk')
    def pe(t, start, n): return struct.pack('<B3sB3sII', 0, b'\xfe\xff\xff', t, b'\xfe\xff\xff', start, n)
    prim, logi = ent[:3], ent[3:]
    m = bytearray(512)
    for i, (s, n) in enumerate(prim): m[446 + 16 * i:462 + 16 * i] = pe(0x4D, s, n)
    if logi:
        ext0 = logi[0][0] - al; ext_end = logi[-1][0] + logi[-1][1]
        m[446 + 48:462 + 48] = pe(0x05, ext0, ext_end - ext0)
        for i, (s, n) in enumerate(logi):
            e = bytearray(512); eb = s - al
            e[446:462] = pe(0x4D, al, n)
            if i + 1 < len(logi):
                nb = logi[i + 1][0] - al; e[462:478] = pe(0x05, nb - ext0, logi[i + 1][1] + al)
            e[510:512] = b'\x55\xaa'; tab[eb] = bytes(e)
    m[510:512] = b'\x55\xaa'; tab[0] = bytes(m)
    return tab

class Unit:
    """state of one unit.  ephemeral=True: a throwaway unit under var/eph (automated tests), deleted at close()."""
    def __init__(s, name='car', prof=None, fresh=False, ephemeral=False):
        s.name = name; s.ephemeral = ephemeral
        s.ssh_key = None                    # --enable-apps: the emulator client key the unit's sshd accepts (features/apps.py)
        if ephemeral:
            s.dir = os.path.join(paths.EPHEMERAL, '%s-%d-%d' % (name, os.getpid(), int(time.time() * 1000) % 100000))
        else:
            s.dir = os.path.join(UNITS, name)
        if fresh and os.path.isdir(s.dir):
            s._check_not_running(); shutil.rmtree(s.dir)
        os.makedirs(s.dir, exist_ok=True)
        s.meta_path = os.path.join(s.dir, 'unit.json')
        s.meta = json.load(open(s.meta_path)) if os.path.exists(s.meta_path) else {}
        if s.meta and prof and s.meta.get('profile') != prof: raise SystemExit('unit %s has profile %s, not %s (use --fresh to recreate it)' % (name, s.meta.get('profile'), prof))
        s.meta.setdefault('profile', prof or 'f13-us'); s.meta.setdefault('created', time.strftime('%Y-%m-%d %H:%M:%S'))
        s.meta.setdefault('factory_done', False)
        s.p = profile(s.meta['profile'])
        s.nv = {w: os.path.join(s.dir, 'nv-%s.bin' % w) for w in s.p['flash']['windows']}; s.hdd = os.path.join(s.dir, 'hdd.img'); s.state = os.path.join(s.dir, 'mtp-state.txt')
        s.target_env = os.path.join(s.dir, 'target.env'); s.seed = os.path.join(s.dir, 'seed.tar')
        s._create()
        s.save()
    def save(s):
        json.dump(s.meta, open(s.meta_path + '.tmp', 'w'), indent=1); os.replace(s.meta_path + '.tmp', s.meta_path)
    def _check_not_running(s):
        try: m = json.load(open(os.path.join(s.dir, 'unit.json')))
        except OSError: return
        if pid_alive(m.get('pid')): raise SystemExit('unit %s is running (pid %s); quit it first' % (s.name, m.get('pid')))
    # ---- factory: state files from the profile ----
    def _create(s):
        fl = s.p['flash']
        nv_existed = all(os.path.exists(s.nv[w]) for w in fl['windows'])
        for w, wd in fl['windows'].items():
            if os.path.exists(s.nv[w]): continue
            with open(s.nv[w] + '.tmp', 'wb') as o:
                for img, mp in wd['parts']:
                    d = open(os.path.join(ROOT, fl['dir'], img), 'rb').read()      # private/dumps/ read-only: copied, never written
                    if len(d) % fl['unit_size']: raise SystemExit('%s: not a whole number of %d B units' % (img, fl['unit_size']))
                    o.write(d)
                n = o.tell()
                if n > wd['size']: raise SystemExit('flash window %s: parts larger than the window' % w)
                o.write(b'\xff' * (wd['size'] - n))                                    # erased flash
            os.replace(s.nv[w] + '.tmp', s.nv[w])
        h = s.p['hdd']; tpl = s.hdd_template()
        if not os.path.exists(s.hdd) and os.path.exists(tpl):
            subprocess.run(['cp', '-c', tpl, s.hdd], check=True)                    # APFS clone: instant, sparse
            s.meta['factory_done'] = True; s.meta['hdd_from'] = 'profile factory image'
            s.meta['pristine'] = not nv_existed     # disks exactly as the profile makes them, never booted: a boot snapshot can stand in for the boot
        if not os.path.exists(s.hdd):
            with open(s.hdd + '.tmp', 'wb') as f:
                f.truncate(h['sectors'] * 512)                                       # sparse
                for lba, sec in mbr(h['sectors'], [x[2] for x in h['parts']]).items(): f.seek(lba * 512); f.write(sec)
            os.replace(s.hdd + '.tmp', s.hdd)
            s.meta['factory_done'] = False
    def hdd_template(s): return os.path.join(PROFILE_CACHE, s.meta['profile'], 'hdd-factory.img')
    def factory_finished(s):
        """the guest printed UNIT-FACTORY-DONE (partitions formatted, seed unpacked, synced): keep a clone of the HDD as the profile's
        factory image, so the next new unit of this profile starts from it in a second instead of a ~15 min factory run"""
        s.meta['factory_done'] = True; s.save()
        tpl = s.hdd_template()
        if not os.path.exists(tpl):
            os.makedirs(os.path.dirname(tpl), exist_ok=True)
            subprocess.run(['cp', '-c', s.hdd, tpl + '.tmp'], check=True); os.replace(tpl + '.tmp', tpl)
        try: os.remove(s.seed)
        except OSError: pass
    def build_seed(s):
        """the profile's HDD seed as one tar (top dirs = mount names under /mnt), padded to 512 B, for the slave disk"""
        sd = s.p['hdd']['seed']; src = os.path.join(ROOT, sd['src']); skip = set(sd['skip'])
        def flt(ti):
            rel = ti.name
            if any(rel == k or rel.startswith(k + '/') for k in skip): return None
            ti.uid = ti.gid = 0; ti.uname = ti.gname = 'root'; return ti
        with tarfile.open(s.seed, 'w', format=tarfile.USTAR_FORMAT) as t:
            for d in sd['dirs']: t.add(os.path.join(src, d), arcname=d, filter=flt)
        n = os.path.getsize(s.seed)
        with open(s.seed, 'ab') as f: f.write(b'\0' * ((-n) % 512 + 512 * 20))
        return os.path.getsize(s.seed)
    # ---- one session ----
    def pick_slot(s):
        """first free port slot: not claimed by a running unit (persistent or ephemeral) and its ports free on the host"""
        pref = s.meta.get('slot')
        order = ([pref] if pref is not None else []) + [k for k in range(SLOTS) if k != pref]
        taken = set()
        for base in (UNITS, paths.EPHEMERAL):
            if not os.path.isdir(base):
                continue
            for n in os.listdir(base):
                d = os.path.join(base, n)
                try:
                    with open(os.path.join(d, 'unit.json')) as f:
                        m = json.load(f)
                except (OSError, ValueError):
                    continue
                if d != s.dir and pid_alive(m.get('pid')) and m.get('slot') is not None:
                    taken.add(m['slot'])
        for k in order:
            if k in taken:
                continue
            if all(port_free(p) for p in ports_of(k).values()):
                s.meta['slot'] = k          # ephemeral units record it too: another unit starting at once sees the claim
                return k
        raise SystemExit('no free host port slot (ports %d..%d busy)' % (PORT_BASE, PORT_BASE + 100 * SLOTS))
    def qemu_args(s, factory=False):
        """QEMU arguments of this unit (NV window, HDD, NIC with the host forwards); call start() first"""
        pt = s.ports
        fw = ','.join('hostfwd=tcp:127.0.0.1:%d-%s:%d' % (pt[k], GUEST_IP, g) for k, g in
                      (('ftp', 21), ('ssh', 22), ('telnet', 23), ('trace', 7331), ('moip', 10200), ('vcan', 10201)))
        a = []
        for w, wd in s.p['flash']['windows'].items():
            a += ['-object', 'memory-backend-file,id=%s,size=%d,share=on,mem-path=%s' % (wd['qemu_id'], wd['size'], s.nv[w])]
        a += ['-drive', 'if=ide,index=0,format=raw,file=%s' % s.hdd,
             '-nic', 'user,model=smc91c111,net=169.254.0.0/16,host=%s,dhcpstart=169.254.199.100,%s' % (HOST_IP, fw)]
        if factory: a += ['-drive', 'if=ide,index=1,format=raw,file=%s' % s.seed]
        return a
    # ---- boot snapshots ----
    def snap_inputs(s):
        """what a pristine unit of this profile looks like before its first boot (part of the snapshot key)"""
        fl = s.p['flash']; tpl = s.hdd_template(); st = os.stat(tpl)
        return {'profile': s.meta['profile'], 'profile_json': open(os.path.join(s.p['_dir'], 'profile.json')).read(),
                'flash': {img: snapshot.file_id(os.path.join(ROOT, fl['dir'], img)) for wd in fl['windows'].values() for img, _ in wd['parts']},
                'hdd_factory': [st.st_ino, st.st_size, st.st_mtime_ns], 'factory_done': s.meta['factory_done']}
    def snap_files(s):
        """the unit's disk files captured with a snapshot: NV windows (mmap'ed by QEMU: plain copy), HDD (clone)"""
        return [('nv-%s' % w, p, 'mmap') for w, p in sorted(s.nv.items())] + [('hdd', s.hdd, 'clone')]
    def start(s):
        """claim the unit for this process: port slot, pid, tripwire baseline.  Returns the ports."""
        s._check_not_running()
        s.pristine = bool(s.meta.get('pristine')) and s.meta.get('factory_done') and os.path.exists(s.hdd_template())
        s.meta['pristine'] = False          # this session boots it: from now on its disks are its own
        os.makedirs(paths.VAR, exist_ok=True)
        with open(os.path.join(paths.VAR, '.slots.lock'), 'w') as lock:      # two units starting at once must not pick the same slot
            fcntl.flock(lock, fcntl.LOCK_EX)
            s.ports = ports_of(s.pick_slot())
            s.meta['pid'] = os.getpid()
            s.meta['session_start'] = time.time()
            s.save()
        for w in s.nv: shutil.copyfile(s.nv[w], s.nv[w][:-4] + '.base')
        s.monitor = guard.Monitor(s)
        user, pw = emu_creds()
        with open(s.target_env, 'w') as f:
            os.chmod(s.target_env, 0o600)
            f.write('# EMULATED unit %s (profile %s), written by cic while it runs.  Emulator-only credentials.\n'
                    'CIC_TARGET_KIND=emu\nCIC_HOST=127.0.0.1\nCIC_FTP_PORT=%d\nCIC_SSH_PORT=%d\nCIC_TELNET_PORT=%d\nCIC_TRACE_PORT=%d\n'
                    'CIC_FTP_ADVERTISE=%s\nCIC_USER=%s\nCIC_PASS=%s\nCIC_SSH_KEY=%s\nCIC_KNOWN_HOSTS=%s\nCIC_UNIT_DIR=%s\n'
                    % (s.name, s.meta['profile'], s.ports['ftp'], s.ports['ssh'], s.ports['telnet'], s.ports['trace'], HOST_IP, user, pw,
                       s.ssh_key or os.path.join(s.dir, 'keys', 'client_ed25519'), os.path.join(s.dir, 'keys', 'known_hosts'), s.dir))
        return s.ports
    def stop(s, console_text=''):
        """end of session: guard report, release the unit"""
        rep = None
        try:
            s.monitor.stop(); rep = guard.report(s, console_text, s.monitor)
        except Exception as e:
            console.warn('[unit] guard report failed: %s' % e)
        s.meta['pid'] = None; s.save()
        try: os.remove(s.target_env)
        except OSError: pass
        if s.ephemeral:
            if rep and rep.get('_path'):          # the unit goes, its guard report stays (next to the ephemeral units)
                keep = os.path.join(os.path.dirname(s.dir), 'guard-%s-%s' % (os.path.basename(s.dir), os.path.basename(rep['_path'])))
                shutil.move(rep['_path'], keep); rep['_path'] = keep; console.say('[guard] ephemeral unit: report kept at %s' % keep)
            shutil.rmtree(s.dir, ignore_errors=True)
        return rep
    def banner(s):
        p = s.ports
        return ('unit %s (profile %s, state %s%s)\n  ftp 127.0.0.1:%d  ssh 127.0.0.1:%d  telnet 127.0.0.1:%d  trace(7331) 127.0.0.1:%d  -> %s\n'
                '  car tools: CIC_TARGET=emu%s <tool>   (target file %s)'
                % (s.name, s.meta['profile'], s.dir, ', EPHEMERAL' if s.ephemeral else '', p['ftp'], p['ssh'], p['telnet'], p['trace'], GUEST_IP,
                   '' if s.name == 'car' else ':' + s.name, s.target_env))

def target_env_path(spec):
    """CIC_TARGET=emu[:NAME] -> the running unit's target.env (or SystemExit with a hint)"""
    name = spec.split(':', 1)[1] if ':' in spec else 'car'
    p = os.path.join(UNITS, name, 'target.env')
    if not os.path.exists(p):           # an ephemeral unit: the newest one of that name
        eph = sorted(glob.glob(os.path.join(paths.EPHEMERAL, glob.escape(name) + '-*-*', 'target.env')), key=os.path.getmtime)
        if eph: p = eph[-1]
    if not os.path.exists(p): raise SystemExit('CIC_TARGET=%s: unit %s is not running (start it: cic run %s)' % (spec, name, name))
    return p



# ---- unit management (cic unit ...) ----
def _meta(name: str) -> dict:
    try:
        with open(os.path.join(UNITS, name, 'unit.json')) as f:
            return json.load(f)
    except (OSError, ValueError):
        raise SystemExit('no unit %r (cic unit list)' % name)


def list_units() -> list[dict]:
    """every persistent unit: name, profile, factory state, running pid, ports"""
    out = []
    for n in sorted(os.listdir(UNITS)) if os.path.isdir(UNITS) else []:
        try:
            with open(os.path.join(UNITS, n, 'unit.json')) as f:
                m = json.load(f)
        except (OSError, ValueError):
            continue
        run = pid_alive(m.get('pid'))
        out.append({'name': n, 'profile': m.get('profile'), 'factory_done': m.get('factory_done'), 'running': run, 'pid': m.get('pid') if run else None,
                    'ports': ports_of(m['slot']) if m.get('slot') is not None else {}})
    return out


def info(name: str) -> dict:
    m = _meta(name)
    d = os.path.join(UNITS, name)
    guards = sorted(os.listdir(os.path.join(d, 'guard'))) if os.path.isdir(os.path.join(d, 'guard')) else []
    return dict(m, name=name, dir=d, running=pid_alive(m.get('pid')), ports=ports_of(m['slot']) if m.get('slot') is not None else {},
                last_guard_report=os.path.join(d, 'guard', guards[-1]) if guards else None)


def create(name: str, profile_name: str) -> 'Unit':
    return Unit(name, prof=profile_name)


def reset(name: str) -> 'Unit':
    """back to the factory state of its profile (flash images, factory HDD)"""
    return Unit(name, prof=_meta(name).get('profile'), fresh=True)


def delete(name: str):
    m = _meta(name)
    if pid_alive(m.get('pid')):
        raise SystemExit('unit %s is running (pid %s); quit it first' % (name, m.get('pid')))
    shutil.rmtree(os.path.join(UNITS, name))
