"""Native Android Auto (the `aa` app) on the host side: the phone relay behind the emulated USB phone, the video decoder behind the video DSP, the check that
the decoded phone picture is what the CIC window shows, the naa.conf lines `cic run --enable-apps --aa-conf FILE` applies, and the
app's logs pulled out at the end of a run.

hprelay.py (emulator/aahost) connects the USB phone (QEMU 0036) to the phone's head unit server; vidsink.py decodes what the emulated video DSP was fed into an overlay file that QEMU
(patch 0025) shows inside the window where the car shows the AA picture."""
import importlib.util
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time

import paths

from .. import console
from ..qemu import free_ports
from ..screen import read_ppm

DEFAULT = os.path.join(paths.CAR_AA, 'naa.conf')
APP_DIR = '/mnt/hbuser/cicapps/apps/aa'                         # the app's directory on the unit (platform layout)
SCREENS = ('normal', 'centred', 'left', 'right', 'stretched', 'full', 'native')
AA_BOX = (256, 0, 1216, 480)           # AA picture on the 1280x480 panel
AA_RAIL = (256, 120, 352, 480)         # AA's left app rail
AA_GEOM = (0, 0, 720, 360, 256, 0, 960, 480)     # source rectangle -> destination rectangle of the normal screen mode


def _carvideo():
    """emulator/aahost/carvideo.py: the reference model of the car's post-decode video chain (QEMU patch 0026)"""
    if 'carvideo' not in sys.modules:
        sp = importlib.util.spec_from_file_location('carvideo', os.path.join(paths.AA_HOST, 'carvideo.py'))
        m = importlib.util.module_from_spec(sp)
        sys.modules['carvideo'] = m
        sp.loader.exec_module(m)
    return sys.modules['carvideo']


class AaHost:
    """relay + video sink for one run; `qemu_args()` connects the machine to them"""
    def __init__(self, out: str, phone_port: int, record: bool = False):
        self.out = out
        self.procs: list[subprocess.Popen] = []
        self.relay_port, self.video_port = free_ports(2)
        self.relay_log = os.path.join(out, 'hprelay.log')
        self.vid = os.path.join(out, 'aa-video.h264')
        self.vlog = os.path.join(out, 'vidsink.log')
        self.ovl = os.path.join(tempfile.gettempdir(), 'cic-aa-overlay-%d.bin' % self.video_port)     # decoded frames, mapped by QEMU
        for f in (self.relay_log, self.vid, self.vlog, self.vlog + '.ffmpeg', self.ovl):
            if os.path.exists(f):
                os.remove(f)
        self.procs.append(subprocess.Popen([sys.executable, '-I', os.path.join(paths.AA_HOST, 'hprelay.py'), str(self.relay_port), str(phone_port), self.relay_log]))
        self.procs.append(subprocess.Popen([sys.executable, '-I', os.path.join(paths.AA_HOST, 'vidsink.py'), str(self.video_port), self.ovl, self.vlog]
                                           + (['--record', self.vid] if record else [])
                                           + (['--hd-return'] if os.environ.get('CIC_AA_HD_RETURN', '1') != '0' else [])))
        for _ in range(50):
            if os.path.exists(self.ovl):
                break
            time.sleep(0.1)

    def qemu_args(self) -> list[str]:
        # the phone: a USB device on the board's EHCI (QEMU 0036), its bulk pipes relayed to the real phone; the decoder: the video DSP
        # stand-in's pipe (emulator/guest/fakes/dspipc HP_PHYS), in area 1 below the unit's NV windows (QEMU 0034)
        return ['-chardev', 'socket,id=aa,host=127.0.0.1,port=%d,reconnect-ms=100' % self.relay_port, '-device', 'usb-android,chardev=aa,bus=usb-bus.1',
                '-chardev', 'socket,id=vid,host=127.0.0.1,port=%d,reconnect-ms=100' % self.video_port, '-device', 'cic-hostpipe,chardev=vid,addr=0x04B00000',
                '-global', 'sysbus-sm501.host-overlay=' + self.ovl]

    def disconnect_phone(self):
        """drop the phone connection as a USB unplug would (hprelay SIGUSR1)"""
        self.procs[0].send_signal(signal.SIGUSR1)

    def stop(self):
        for p in self.procs:
            try:
                p.terminate()
                p.wait(5)
            except Exception:
                pass
        for p in self.procs:
            if p.poll() is None:
                p.kill()


def files_info(out: str) -> dict:
    """where the AA host writes (what a test needs to read the same files)"""
    return {'relay_log': os.path.join(out, 'hprelay.log'), 'vlog': os.path.join(out, 'vidsink.log')}


def log_time(path: str, key: str):
    """epoch time logged by vidsink ('first frame received' / 'first frame decoded') or hprelay ('session start'); None if not yet"""
    try:
        with open(path) as f:
            for line in f:
                if key in line and '@' in line:
                    return float(line.rsplit('@', 1)[1])
    except OSError:
        pass
    return None


def frames_decoded(ovl: str) -> int:
    """frames decoded into the overlay so far (sequence number in the overlay file header)"""
    try:
        with open(ovl, 'rb') as f:
            h = f.read(12)
        return int.from_bytes(h[8:12], 'little') if h[:4] == b'QOVL' else 0
    except OSError:
        return 0


def ovl_match(ppm: str, ovl: str, geo=AA_GEOM, step: int = 6, tol: int = 40, weave: bool = False) -> float:
    """fraction of sampled pixels of the AA destination rectangle in a CIC screendump that equal (within tol) the newest decoded AA frame
    put through the car's post-decode chain (non-dark pixels only; 0 unless at least 20 % of the samples are non-dark): the picture in
    the window is the phone's picture"""
    cv = _carvideo()
    w, h, a = read_ppm(ppm)
    f = cv.frame(ovl)
    if not f:
        return 0.0
    car = cv.Car(f, geo, mode=cv.WEAVE) if weave else cv.Car(f, geo)
    dx, dy, dw, dh = geo[4:]
    n = ok = tot = 0
    for y in range(dy, min(dy + dh, h), step):
        for x in range(dx, min(dx + dw, w), step):
            r, g, b = car.px(x - dx, y - dy)
            i = (y * w + x) * 3
            tot += 1
            if r + g + b < 90:
                continue                                  # dark frame pixels prove nothing (an empty page is black too)
            n += 1
            if abs(a[i] - r) <= tol and abs(a[i + 1] - g) <= tol and abs(a[i + 2] - b) <= tol:
                ok += 1
    return ok / n if n >= tot // 5 and n else 0.0


def phone_busy(port: int) -> bool:
    """another relay holds the phone's one AA session"""
    t = subprocess.run(['lsof', '-nP', '-iTCP:%d' % port, '-sTCP:ESTABLISHED'], capture_output=True, text=True).stdout
    return any(l.startswith('Python') and '->127.0.0.1:%d' % port in l for l in t.splitlines())


def wait_phone(port: int, cap: int = 2700) -> bool:
    waited = 0
    while phone_busy(port):
        if waited == 0:
            console.warn('waiting: another AA relay has a session with the phone')
        if waited >= cap:
            return False
        time.sleep(20)
        waited += 20
    return True


def port_busy(port: int) -> bool:
    with socket.socket() as t:
        return t.connect_ex(('127.0.0.1', port)) == 0


# ---- naa.conf ----
def active_lines(path: str) -> list[str]:
    """key = value lines of a naa.conf, comments and blank lines dropped"""
    out = []
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            line = line.split('#', 1)[0].strip()
            if line:
                out.append(line)
    return out


def lines_for(conf: str | None) -> list[str] | None:
    """the lines --aa-conf applies (None: nothing applied, the unit keeps its naa.conf)"""
    return active_lines(conf) if conf else None


def conf_text(lines: list[str]) -> str:
    """naa.conf for this boot: the app's commented default, then the given lines (the last value of a key wins)"""
    with open(DEFAULT, encoding='utf-8') as f:
        text = f.read()
    return text.rstrip('\n') + '\n# ---- set by cic run --aa-conf: these lines override the defaults above ----\n' + ''.join(l + '\n' for l in lines)


def value(lines: list[str] | None, key: str, default: str) -> str:
    """the value naad will use for a key: the last line wins; an invalid screen value means the default"""
    v = default
    for line in active_lines(DEFAULT) + list(lines or []):
        k, sep, x = line.partition('=')
        if sep and k.strip().lower() == key:
            v = x.strip().lower()
    if key == 'screen' and v not in SCREENS:
        v = default
    return v


def pull_logs(guest, dest: str, secs: int = 300) -> list[str]:
    """copy the app's logs/* from the running guest to dest (over the serial console); returns the host paths"""
    names = [n for n in guest.gsh('/bin/ls %s/logs 2>/dev/null' % APP_DIR, 60).split() if re.match(r'^[\w.-]+\.log$', n)]
    got = []
    for n in names:
        text = guest.gsh('/bin/cat %s/logs/%s' % (APP_DIR, n), secs)
        os.makedirs(dest, exist_ok=True)
        p = os.path.join(dest, n)
        body = [l for l in text.replace('\r\n', '\n').replace('\r', '\n').split('\n') if 'echo GSH' not in l]   # the wrapped command echo
        while body and not body[0].strip():
            body.pop(0)
        with open(p, 'w') as f:
            f.write('\n'.join(body))
        got.append(p)
    return got
