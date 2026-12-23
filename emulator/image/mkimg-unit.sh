#!/bin/sh
# emulator/image/mkimg-unit.sh [PROFILE] [--apps] [--shim CicAppsCrash.so|CicAppsCrashHook.so] -> the profile's image (f13-us: var/images/cic.ifs), the emulator's DEFAULT image
#   (docs/research/emulator/unit-notes/unit.md): the stock car.  --apps: the same plus the app platform's shim (cic-apps.ifs, see below).
#   = the cic image (mk-cic-spec.py) with the profile's coding, PLUS what makes it a car you can reach:
#     - the car's network + login stack (io-net, npm-tcpip-v4, ifconfig, route, if_up, dhcp.client, nfm-autoip.so, inetd, telnetd,
#       ftpd, login, devc-pty and the car's inetd.conf/ftpd.conf/ftpusers/hosts), the SDK's devn-smc9000.so (QEMU patch 0033 NIC),
#       an EMULATOR-ONLY passwd/shadow (password in emulator/emu.env; never the car's);
#     - the car's HDD stack at the car's paths (/usr/lib/io-blk.so, cam-disk.so, fs-qnx6.so, /lib/libcam.so.2) under the SDK's
#       devb-eide (QEMU patch 0034 ATA channel), mkqnx6fs/fdisk for the factory step;
#     - the car's tools at the car's paths (installer and guard procedures use exactly these);
#     - the SDK's devf-ram, which runs the car's four flash file systems from QEMU's host-backed NV window (patch 0034);
#     - unit-trip (tripwires on the flash and the coding store); cic.sh with CIC_UNIT=1 brings the platform up as the car's starter does it;
#     - shadow mode's guest end and the car-side tap (car/tools/mirror/notes/mirror.md): usr/bin/mirror-rx (host pipe -> fake-mtp /
#       fake-ch4 inject files), usr/bin/p_mirror (the READ-ONLY car tap, run here against fake-ch4 only), usr/bin/p_ch4 (ch4 framing
#       reader the shadow test runs).  Nothing starts them unless `cic run --shadow` asks (it types mirror-rx's start before cic.sh).
#   No Plugins tree and no EFS_RO content beyond the HMI's ro data: the real EFS_RO is the unit's flash.  No sshd: the installer brings it.
# --apps (var/images/cic-apps.ifs, `cic run --enable-apps`): + the platform shim Plugins/APP/CicApps.{manifest,xml,so} (the emulator build
#   with its RAM log) in the IFS under /mnt/EFS_RO, where it shows through underneath the unit's flash (union): the unit's flash itself
#   is not written.  The platform's HDD files, every app and sshd come at boot from the host
#   payload disk (emulator/cic/features/apps.py), not from this image.
# --shim F: the same with a fault-injection build of the shim (cic-apps-cicappscrash.ifs, cic-apps-cicappscrashhook.ifs): only the
#   watchdog test's crash/late modes build and use these (not part of `cic image build --enable-apps`).
set -e
HERE=$(cd "$(dirname "$0")" && pwd); . "$HERE/../paths.sh"; . "$HERE/common.sh"
APPS=; SHIM=CicApps-emu.so; PROFILE=
while [ $# -gt 0 ]; do case "$1" in
    --apps) APPS=1;;
    --shim) SHIM=$2; APPS=1; shift;;      # fault-injection images of the watchdog test: CicAppsCrash.so / CicAppsCrashHook.so
    *) PROFILE=$1;;
esac; shift; done
case "$SHIM" in CicApps-emu.so|CicAppsCrash.so|CicAppsCrashHook.so) ;; *) echo "--shim: CicApps-emu.so, CicAppsCrash.so or CicAppsCrashHook.so"; exit 2;; esac
PROFILE=${PROFILE:-$DEFAULT_PROFILE}; PD=$(profile_dir "$PROFILE"); PJ=$PD/profile.json
[ -f "$PJ" ] || { echo "no profile $PROFILE (firmware/profiles/$PROFILE or firmware/local/$PROFILE): import a dump first (docs/firmware.md)"; exit 2; }
export CIC_PROFILE=$PROFILE; . "$HERE/../paths.sh"      # the inputs below (CARFS, AA_CARFS ...) are this profile's
B=$IMAGE_WORK/$PROFILE; mkdir -p "$B" "$SPECS"
val() { python3 -I -c "import json,sys; d=json.load(open(sys.argv[1])); exec('print(d' + sys.argv[2] + ')')" "$PJ" "$1"; }
IMG=$(val "['image']")
FR=$(val "['firmware']['root']"); FU=$(val "['firmware']['usr']"); FE=$(val "['firmware']['efs']"); IC=$(val "['firmware']['installer_carfs']")
C=$B/coding; mkcoding "$C" "$PROFILE"
# emulator-only accounts (DES crypt as QNX 6.3 login/ftpd expect); the car's /etc/shadow is never read or copied
PW=$(sed -n 's/^CIC_PASS=//p' "$EMU_ENV_FILE")
printf 'root:x:0:0:Superuser:/:/bin/ksh\nnobody:x:99:99:nobody:/:\n' > "$B/passwd"
printf 'root:%s:0:0:0\n' "$(perl -e 'print crypt($ARGV[0],"em")' "$PW")" > "$B/shadow"
printf 'root:x:0:root\nnobody:x:99:\n' > "$B/group"
R=$ROOT/$IC/root; E=$ROOT/$IC/efs; S=$SDK/target/qnx6/shle
DR=$ROOT/$FR; DU=$ROOT/$FU; DE=$ROOT/$FE; BB=$B; G=$GUEST_UNIT
X=""
add() { X="$X${X:+,}$1=$2"; }
for f in sbin/io-net lib/dll/npm-tcpip-v4.so sbin/ifconfig usr/bin/inetd usr/sbin/telnetd usr/sbin/ftpd bin/login sbin/devc-pty \
         lib/libsocket.so.2; do add "$f" "$R/$f"; done
add lib/dll/devn-smc9000.so "$S/lib/dll/devn-smc9000.so"
for f in etc/inetd.conf etc/ftpd.conf etc/ftpusers etc/hosts bin/mount bin/umount bin/sync \
         usr/bin/rm usr/bin/touch bin/cp bin/mv bin/mkdir bin/cat sbin/pipe bin/slay sbin/route; do add "$f" "$R/$f"; done
add usr/bin/flashctl-car "$R/usr/bin/flashctl"
add usr/sbin/if_up "$DU/sbin/if_up"; add usr/bin/dhcp.client "$DU/bin/dhcp.client"; add lib/dll/nfm-autoip.so "$DR/lib/dll/nfm-autoip.so"
for f in io-blk.so cam-disk.so fs-qnx6.so; do add "usr/lib/$f" "$DU/lib/$f"; done
add lib/libcam.so.2 "$DR/lib/libcam.so.2"; add sbin/devb-eide "$S/sbin/devb-eide"; add sbin/chkqnx6fs "$DR/sbin/chkqnx6fs"
for f in ls sleep ln; do add "mnt/EFS_RO/bin/$f" "$E/bin/$f"; done
for f in chmod cmp df grep netstat find tar touch uname du nicinfo mkqnx6fs fdisk; do add "mnt/EFS_RO/opt/bin/$f" "$DE/opt/bin/$f"; done
add etc/passwd "$BB/passwd"; add etc/shadow "$BB/shadow"; add etc/group "$BB/group"
add usr/sbin/unit-trip "$G/build/unit-trip"; add etc/hddmgr.conf "$DR/etc/hddmgr.conf"
add usr/bin/mirror-rx "$GUEST_MIRROR_RX/build/mirror-rx"; add usr/bin/p_mirror "$CAR_MIRROR/build/p_mirror"; add usr/bin/p_ch4 "$GUEST_TOOLS/p_ch4/build/p_ch4"
# the car's own dev-videoctrl (/dev/videoctrl) with its configuration; what CicHighEceUsaRoot registers for video comes from fake-root
add usr/bin/dev-videoctrl "$CARFS/ifs/dev-videoctrl"; add etc/videoctrl-L6.cfg "$CARFS/ifs/videoctrl-L6.cfg"
add usr/bin/fake-root "$GUEST_FAKES/root/build/fake-root"; add usr/bin/vctl "$GUEST_FAKES/root/build/vctl"
# the car's USB host stack (io-usb with devu-ohci.so and devu-ehci.so), on the board's OHCI and EHCI (QEMU 0036)
add sbin/io-usb "$AA_CARFS/io-usb"; add lib/dll/devu-ohci.so "$AA_CARFS/devu-ohci.so"; add lib/dll/devu-ehci.so "$AA_CARFS/devu-ehci.so"
# the car's /dev/dspipc (dev-dspipc and the DM642 video DSP behind it): emulator stand-in, used through the car's own libdspipc.so
add usr/bin/dev-dspipc "$GUEST_FAKES/dspipc/build/fake-dspipc"
# the car's /lib USB, audio and video-DSP libraries (in the car's boot IFS, fs0p2): the programs of an installed native-AA app link them
for f in libusbdi.so.2 libasound.so.2 libdspipc.so; do [ -f "$AA_CARFS/$f" ] || { echo "missing $AA_CARFS/$f (run: python3 firmware/tools/extract_aa_carfs.py)"; exit 2; }; add lib/$f "$AA_CARFS/$f"; done
if [ -n "$APPS" ]; then
    PB=$CAR_PLATFORM/build; P=mnt/EFS_RO/Hmi/data/ro/Plugins/APP
    for f in $SHIM cicsup cicprobe; do [ -f "$PB/$f" ] || { echo "missing $PB/$f (sh car/platform/build.sh)"; exit 2; }; done
    APPX="$P/CicApps.manifest=$CAR_PLATFORM/CicApps.manifest,$P/CicApps.xml=$CAR_PLATFORM/CicApps.xml,$P/CicApps.so=$PB/$SHIM"
fi
mkspec "$C" "$X" "$B/cic.json"
# A profile may bring its own display driver configuration, next to profile.json
# (a 6.5" panel: display.conf with xres=800, for DISPLAY_VARIANTE=schmales_display).
# The HMI takes its displayable size from the mode io-display reports, so the
# emulator's default 1280x480 display.conf must be replaced for that profile.
if [ -f "$PD/display.conf" ]; then
    python3 -I - "$B/cic.json" "$PD/display.conf" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
for f in s['files']:
    if f['path'] == 'etc/system/config/display.conf': f['src'] = sys.argv[2]
json.dump(s, open(sys.argv[1], 'w'), indent=1)
PY
fi
python3 -I - "$B/cic.json" "${APPX:-}" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
# the unit's EFS_RO is its flash (the car's partition): only the HMI's ro data stays in the IFS underneath (union mount)
s['files'] = [f for f in s['files'] if not f['path'].startswith('mnt/EFS_RO/Hmi/data/ro/Plugins/')]
for e in filter(None, sys.argv[2].split(',')):          # --apps: the platform shim, underneath the flash's Plugins tree
    d, src = e.split('=', 1)
    s['files'].append({'path': d, 'src': src, 'mode': '0o555' if d.endswith('.so') else '0o444', **({'align': 4096} if d.endswith('.so') else {})})
seen = {}
for i, f in enumerate(s['files']): seen[f['path']] = i          # car tools override SDK ones at the same path (last one wins)
s['files'] = [f for i, f in enumerate(s['files']) if seen[f['path']] == i]
ex = ('sbin/', 'bin/', 'usr/bin/', 'usr/sbin/', 'mnt/EFS_RO/bin/', 'mnt/EFS_RO/opt/bin/')
for f in s['files']:
    p = f['path']
    if p.startswith(ex) or p.endswith('.so') or '.so.' in p or p.endswith('.sh'): f['mode'] = '0o555'
    if f.get('mode') == '0o555' and not p.endswith('.sh'): f['align'] = 4096    # car IFS carves must be page aligned (exec EINVAL otherwise)
s['links'] = [l for l in s['links'] if l['path'] not in ('bin/sh', 'EFS_RO', 'tmp')] + [
    {'path': 'bin/sh', 'target': '/bin/ksh'},
    {'path': 'EFS_RO', 'target': '/mnt/EFS_RO'},        # the car's starter runs /EFS_RO/netinit.sh (archive/analysis/boot/starter.cfg); inferred link
    {'path': 'tmp', 'target': '/dev/shmem'}]           # car IFS: tmp -> /dev/shmem (archive/analysis/boot/ifs-directory-listing.txt)
json.dump(s, open(sys.argv[1], 'w'), indent=1)
PY
mkdir -p "$IMAGES"; OUT=$IMAGES/$IMG; SPEC=$SPECS/unit-$PROFILE.json
[ -n "$APPS" ] && { OUT=$IMAGES/${IMG%.ifs}-apps.ifs; SPEC=$SPECS/unit-$PROFILE-apps.json; }
[ "$SHIM" != CicApps-emu.so ] && { V=$(echo "${SHIM%.so}" | tr 'A-Z' 'a-z'); OUT=$IMAGES/${IMG%.ifs}-apps-$V.ifs; SPEC=$SPECS/unit-$PROFILE-apps-$V.json; }
cp "$B/cic.json" "$SPEC"
python3 -I "$HERE/mkifs.py" "$SPEC" "$OUT.tmp.$$" > /dev/null
mv -f "$OUT.tmp.$$" "$OUT"   # atomic: running QEMUs may be reading it
echo "image ${OUT#$ROOT/} ($(wc -c < "$OUT") B), profile $PROFILE"
