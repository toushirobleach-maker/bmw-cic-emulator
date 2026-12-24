#!/usr/bin/env python3
"""emulator/aahost/vidsink.py LISTEN_PORT OVERLAY_FILE LOG [--record OUT_H264] -- the decoder behind the emulated video DSP (emulator/guest/fakes/dspipc).

QEMU's video cic-hostpipe chardev connects here (and reconnects); everything received is the phone's Android Auto projection as
an H.264 Annex-B stream (SPS/PPS + frames).  It is decoded on the host (one low-latency ffmpeg) into OVERLAY_FILE, which QEMU
maps as the SM501 host video overlay (emulator/qemu/patches/0025/0026, -global sysbus-sm501.host-overlay=OVERLAY_FILE): the guest tap
places and enables it, so the picture appears INSIDE the CIC window.

Car fidelity (docs/research/emulator/aa-notes/aa-video-fidelity.md): this process stands in for the DM642 DSP only up to its decoder output.
  - frames go to the overlay as decoded YCbCr 4:2:0 (no host scaling, no colour conversion: QEMU 0026 does the car's DM642 video
    port -> Carmine capture/scaler -> L1 colour matrix);
  - the DSP image's picture size limit is applied in the guest (emulator/guest/fakes/dspipc): what arrives here may be decoded;
  - pacing: the DSP shows pictures on its PAL video port, a new picture only at a frame boundary (25 Hz), each one at
    arrival + vlead (CIC_VLEAD_MS, default 50 = AAP_VLEAD_MS of the AA stack); when several are due at one boundary only the
    newest is shown (the others are "skip frame at output").

Robustness (docs/research/emulator/aa-notes/aa-inwindow.md): the socket reader never waits for the decoder (QEMU's chardev write is synchronous,
so a stalled reader would freeze the whole emulator).  If the decoder falls behind (> 2 MiB queued) or dies, queued data is
dropped, the decoder is restarted, and the connection is closed once so that QEMU reconnects: the tap then resends SPS/PPS and
asks the phone for a fresh IDR.  Logs connection events, frame counts, stream parameters and first-frame times (no payload)."""
import collections, mmap, os, socket, struct, subprocess, sys, threading, time

lp, ovl_path, logf = int(sys.argv[1]), sys.argv[2], sys.argv[3]
rec = sys.argv[sys.argv.index('--record') + 1] if '--record' in sys.argv else None
NBUF, HDR = 2, 4096
CAP = (1920 * 1088 * 3 // 2 + 4095) & ~4095            # one frame slot (largest stream the overlay file can hold)
VLEAD = int(os.environ.get('CIC_VLEAD_MS', '50')) / 1000.0
PAL_FRAME = 0.040                                      # DM642 video port: PAL, 25 frames (50 fields) per second
FF = '/opt/homebrew/bin/ffmpeg'
HD_RETURN = '--hd-return' in sys.argv         # c64avc HD: send RGB5551 pictures back through the same hostpipe
HD_MAGIC = 0x31464448                          # "HDF1" little-endian: u32 magic, seq, w, h
hd_ones = None
conn = None                                    # current hostpipe socket (set by reader)
t0 = time.time()
lk = threading.Lock()
def log(m):
    with lk, open(logf, 'a') as f:
        f.write('[%8.2f] %s\n' % (time.time() - t0, m))

# ---- overlay file: header {magic 'QOVL', version 2, seq, cur, width, height, stride, nbuf, 'I420', slot bytes}, slots at 4096 ----
size = HDR + NBUF * CAP
fd = os.open(ovl_path, os.O_RDWR | os.O_CREAT, 0o600)
if os.fstat(fd).st_size != size: os.ftruncate(fd, size)       # same size: keep the inode/mapping QEMU may already hold
mm = mmap.mmap(fd, size)
seq = struct.unpack_from('<I', mm, 8)[0] if mm[:4] == b'QOVL' else 0
cur = 0
struct.pack_into('<10I', mm, 0, 0x4c564f51, 2, seq, cur, 0, 0, 0, NBUF, 0x30323449, CAP)

# ---- socket -> queue (never blocks on the decoder) ----
q = collections.deque(); qbytes = 0; cv = threading.Condition()
st = {'bytes': 0, 'au': 0, 'idr': 0, 'sps': 0, 'drops': 0, 'dec_frames': 0, 'restarts': 0, 'shown': 0, 'skipped': 0}
spspps = b''                  # last SPS+PPS seen (a restarted decoder needs them before the next IDR)
drop = False                  # dropping until an SPS or IDR start code
want_reconnect = threading.Event()
want_restart = threading.Event()             # picture size changed: the raw decoder output must be re-framed
QMAX = 2 << 20

class Bits:
    def __init__(s, b): s.b, s.i = b, 0
    def u(s, n):
        v = 0
        for _ in range(n): v = v << 1 | (s.b[s.i >> 3] >> (7 - (s.i & 7))) & 1; s.i += 1
        return v
    def ue(s):
        z = 0
        while not s.u(1): z += 1
        return (1 << z) - 1 + s.u(z)
    def se(s):
        v = s.ue(); return (v + 1) // 2 if v & 1 else -(v // 2)
def rbsp(nal):
    return nal.replace(b'\x00\x00\x03', b'\x00\x00')
def parse_sps(nal):
    """(width, height, profile_idc, level_idc, macroblocks) of an SPS NAL (header byte included)"""
    r = Bits(rbsp(nal[1:])); prof = r.u(8); r.u(8); lvl = r.u(8); r.ue(); cf = 1
    if prof in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        cf = r.ue()
        if cf == 3: r.u(1)
        r.ue(); r.ue(); r.u(1)
        if r.u(1):
            for i in range(8 if cf != 3 else 12):
                if r.u(1):
                    last = nxt = 8
                    for _ in range(16 if i < 6 else 64):
                        if nxt: nxt = (last + r.se()) % 256
                        last = nxt or last
    r.ue(); poc = r.ue()
    if poc == 0: r.ue()
    elif poc == 1:
        r.u(1); r.se(); r.se()
        for _ in range(r.ue()): r.se()
    r.ue(); r.u(1); wm = r.ue() + 1; hm = r.ue() + 1; fmo = r.u(1)
    if not fmo: r.u(1)
    r.u(1); w, h = wm * 16, hm * 16 * (2 - fmo)
    if r.u(1):
        cl, cr, ct, cb = r.ue(), r.ue(), r.ue(), r.ue(); cx = 2 if cf in (1, 2) else 1; cy = (2 if cf == 1 else 1) * (2 - fmo)
        w -= (cl + cr) * cx; h -= (ct + cb) * cy
    return w, h, prof, lvl, wm * hm * (2 - fmo)
stream = {'size': None, 'info': None}

def scan(b, carry):
    """count pictures / IDRs / SPS in a chunk; returns (offset of the first SPS-or-IDR start code or -1, new carry)"""
    global spspps
    s = carry + b; base = len(carry); first = -1
    i = s.find(b'\x00\x00\x00\x01')
    while i >= 0:
        if i + 5 >= len(s): return first, s[i:]
        t = s[i + 4] & 31
        if t in (1, 5) and s[i + 5] & 0x80:
            st['au'] += 1
            if st['au'] == 1: log('first frame received (nal %d) @%.3f' % (t, time.time()))
            if t == 5: st['idr'] += 1
        if t == 7:
            st['sps'] += 1; j = i
            while True:                      # SPS, PPS (and nothing else) as sent by the tap in one piece
                k = s.find(b'\x00\x00\x00\x01', j + 4)
                if k < 0 or k + 4 >= len(s) or s[k + 4] & 31 not in (7, 8): spspps = s[i:k if k >= 0 else len(s)]; break
                j = k
            stream_params(spspps)
        if (t in (5, 7)) and first < 0 and i >= base: first = i - base
        i = s.find(b'\x00\x00\x00\x01', i + 4)
    return first, s[-4:]

def stream_params(ps):
    """SPS/PPS -> picture size for the decoder, the DSP decode limits, a log line (profile/level/entropy coder)"""
    nals = [n for n in ps.split(b'\x00\x00\x00\x01') if n]
    try:
        w, h, prof, lvl, mbs = parse_sps(next(n for n in nals if n[0] & 31 == 7))
        pps = next((n for n in nals if n[0] & 31 == 8), None); ent = None
        if pps: r = Bits(rbsp(pps[1:])); r.ue(); r.ue(); ent = 'CABAC' if r.u(1) else 'CAVLC'
    except Exception as e:
        log('SPS not parsed (%s)' % e); return
    info = (w, h, prof, lvl, ent)
    if info != stream['info']:
        stream['info'] = info
        log('stream %dx%d profile %d level %d.%d %s, %d MBs' % (w, h, prof, lvl // 10, lvl % 10, ent, mbs))
    if stream['size'] != (w, h):
        stream['size'] = (w, h); want_restart.set()

def push(b):
    global qbytes, drop
    with cv:
        if qbytes + len(b) > QMAX and not drop:
            q.clear(); qbytes = 0; drop = True; st['drops'] += 1
            log('decoder behind (> %d B queued): dropped, asking for a new IDR' % QMAX); want_reconnect.set()
        q.append(b); qbytes += len(b); cv.notify()

def reader():
    global drop, conn
    srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', lp)); srv.listen(1)
    fo = open(rec, 'ab') if rec else None; n = 0
    while True:
        c, _ = srv.accept(); n += 1; c.settimeout(0.5); carry = b''; conn = c
        log('#%d connected' % n); want_reconnect.clear(); win_t = time.time(); win_au = st['au']
        while True:
            if want_reconnect.is_set():
                log('#%d closing to get SPS/PPS + IDR again' % n); want_reconnect.clear(); break
            try: b = c.recv(262144)
            except socket.timeout: b = None
            except OSError: b = b''
            if b == b'': break
            now = time.time()
            if b:
                st['bytes'] += len(b)
                if fo: fo.write(b); fo.flush()
                first, carry = scan(b, carry)
                if drop:
                    if first < 0: continue
                    b = b[first:]; drop = False
                push(b)
            if now - win_t >= 5:
                log('fps in %.1f out %.1f shown %.1f  frames %d idr %d sps %d bytes %d decoded %d shown %d skipped %d drops %d restarts %d' % (
                    (st['au'] - win_au) / (now - win_t), (st['dec_frames'] - dec_win[0]) / (now - win_t),
                    (st['shown'] - dec_win[1]) / (now - win_t), st['au'], st['idr'], st['sps'], st['bytes'], st['dec_frames'],
                    st['shown'], st['skipped'], st['drops'], st['restarts']))
                win_t = now; win_au = st['au']; dec_win[0] = st['dec_frames']; dec_win[1] = st['shown']
        if conn is c: conn = None
        c.close(); log('#%d closed: frames %d decoded %d' % (n, st['au'], st['dec_frames']))
dec_win = [0, 0]

# ---- decoder: queue -> ffmpeg (YCbCr 4:2:0 as decoded) -> pending -> pacer (DSP PAL frame clock) -> overlay file ----
pend = collections.deque(); plk = threading.Lock()     # (due time, w, h, frame bytes)

def decoder_out(p, w, h):
    global hd_ones
    oh = h if not HD_RETURN else min(h, 480)
    n = w * oh * 2 if HD_RETURN else w * h + 2 * ((w + 1) // 2) * ((h + 1) // 2)
    if HD_RETURN and hd_ones is None:
        hd_ones = int.from_bytes(b'\x01\x00' * (w * oh), 'little')
    while True:
        b = bytearray(n); view = memoryview(b); got = 0
        while got < n:                                   # the pipe is unbuffered: reads return partial frames
            k = p.stdout.readinto(view[got:])
            if not k: return
            got += k
        b = bytes(b)
        st['dec_frames'] += 1
        if st['dec_frames'] == 1: log('first frame decoded @%.3f' % time.time())
        if HD_RETURN:
            # rgb555le from ffmpeg is 0rrrrrgggggbbbbb; c64avc-argb1555 writes rrrrrgggggbbbbba (A last).
            out = ((int.from_bytes(b, 'little') << 1) | hd_ones).to_bytes(len(b), 'little')
            c = conn
            if c is not None:
                hdr = struct.pack('<4I', HD_MAGIC, st['dec_frames'], w, oh)
                mv = memoryview(hdr + out); off = 0
                while off < len(mv):
                    try: k = c.send(mv[off:])
                    except socket.timeout: continue
                    except OSError: break
                    if not k: break
                    off += k
                if off == len(mv): st['shown'] += 1
            continue
        with plk:
            pend.append((time.time() + VLEAD, w, h, b))
            while len(pend) > 64: pend.popleft()

def pacer():
    """the DM642 video port: at each PAL frame boundary show the newest picture whose time has come"""
    global cur, seq
    t0p = time.time(); k = 0; shown = 0
    while True:
        k += 1; t = t0p + k * PAL_FRAME; d = t - time.time()
        if d > 0: time.sleep(d)
        else: k += int(-d / PAL_FRAME)                   # host stall: keep the boundary grid
        f = None
        with plk:
            while pend and pend[0][0] <= t:
                if f: st['skipped'] += 1
                f = pend.popleft()
        if not f: continue
        _, w, h, b = f
        nxt = (cur + 1) % NBUF
        mm[HDR + nxt * CAP: HDR + nxt * CAP + len(b)] = b
        struct.pack_into('<3I', mm, 16, w, h, w)         # width, height, stride (header words 4..6)
        cur = nxt; struct.pack_into('<I', mm, 12, cur)
        seq = (seq + 1) & 0xffffffff; struct.pack_into('<I', mm, 8, seq)
        st['shown'] += 1

def decoder():
    global qbytes, drop
    while True:
        while not stream['size']: time.sleep(0.05)
        w, h = stream['size']; want_restart.clear()
        # low latency (measured, docs/research/emulator/aa-notes/aa-inwindow.md): no probing, one thread (frame threads hold frames back), no
        # reordering; the tap ends every picture with an access unit delimiter so the parser emits it at once.  NOT -fflags
        # nobuffer: with ffmpeg 8.1 on a pipe it produces no output at all (measured).  No scaling and no colour conversion:
        # the pictures leave as the decoder made them (QEMU 0026 models the car from there)
        args = [FF, '-hide_banner', '-loglevel', 'error', '-flags', 'low_delay',
                '-probesize', '32', '-analyzeduration', '0', '-threads', '1', '-f', 'h264', '-i', 'pipe:0']
        if HD_RETURN:
            args += ['-vf', 'crop=%d:%d:0:0' % (w, min(h, 480)), '-pix_fmt', 'rgb555le']
        else:
            args += ['-pix_fmt', 'yuv420p']
        args += ['-f', 'rawvideo', '-fps_mode', 'passthrough', 'pipe:1']
        p = subprocess.Popen(args,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open(logf + '.ffmpeg', 'a'), bufsize=0)
        log('decoder pid %d (%dx%d)' % (p.pid, w, h))
        th = threading.Thread(target=decoder_out, args=(p, w, h), daemon=True); th.start()
        if spspps:
            try: p.stdin.write(spspps)
            except OSError: pass
        while p.poll() is None and not want_restart.is_set():
            with cv:
                while not q and p.poll() is None and not want_restart.is_set(): cv.wait(0.5)
                b = q.popleft() if q else b''; qbytes -= len(b)
            if not b: continue
            try: p.stdin.write(b)
            except OSError: break
        resized = want_restart.is_set()
        try: p.kill()
        except OSError: pass
        p.wait(); st['restarts'] += 1
        log('decoder %s: restarting, waiting for a new IDR' % ('re-framed for a new picture size' if resized else 'exited (rc %s)' % p.returncode))
        with cv: q.clear(); qbytes = 0; drop = True
        want_reconnect.set(); time.sleep(0.2)

threading.Thread(target=pacer, daemon=True).start()
threading.Thread(target=decoder, daemon=True).start()
reader()
