#!/bin/sh
# car/apps/aa/build.sh -- native Android Auto, the first platform app (car/apps/aa/notes/native-aa-design.md, car/platform/README.md):
#   naad                 the AA daemon (the same binary in the emulator and in the car)
#   cicaalive, dspload   upstream's DSP feeder and DSP image tool at $LIVE_REV, the last one that shows the picture through the car's
#                        video capture (later ones draw from inside HmiMain), extracted to build/live/.  Two changes: cicaalive counts
#                        the pictures it has taken (ring word frames_done), which libcicaa's flow control reads, and its pause
#                        after a start is at most 1 s
#   naaroute             route module (car/apps/aa/notes/route-module.md)
#                        + naaroute.{imports,dis,strings,relplt} for car/apps/aa/audit_route.py
#   libcicaa.so          libcicaa at $LIB_REV (third_party/bmw-cic-androidauto, PolyForm Noncommercial), extracted to build/lib/, AAP_DIR
#                        re-pointed to the app directory by include/aap_paths.h.  Five changes: its session thread runs at priority 10
#                        at most (CLAUDE.md G2b), usb-reconnect.patch, session-recovery.patch, the UI width in HD, and the USB recovery that kills the car's io-usb is left out (its host-test stubs)
# There is one build of everything: the emulator runs the car's files.
# mbedTLS: the AA repo's own submodule third_party/mbedtls (github.com/Mbed-TLS/mbedtls @ 068ff080); the AA repo's x509
# UTC-offset patch is applied to a copy in build/patched/.  SH-4 QNX 6.3.2 SDK container; sources mounted read-only; link-only stubs
# for the car's libraries.  -lgcc before -lc: the SH-4 helpers with their own register conventions are linked in, never imported
# (car/platform/audit_helpers.py).  The build ends with the audits (audit_helpers.py, audit_route.py) and fails if either does.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../../../emulator/paths.sh"
rm -f "$HERE/build/.ok"      # written again at the end: a successful build (car/platform/apppkg.py)
AA=$AA_SOURCES
MB=$MBEDTLS
B=$HERE/build
mkdir -p "$B/patched/library" "$B/obj"
LIB_REV=dea2e07       # libcicaa: flow control, faster TLS, recovery of a broken session
LIVE_REV=99f1f86e570f1a5f42e5fb23d3b16eecc4daa27a
rm -rf "$B/lib" "$B/live"; mkdir -p "$B/lib" "$B/live"
for v in $LIB_REV $LIVE_REV; do
    git -C "$AA" cat-file -e "$v^{commit}" 2>/dev/null || { echo "AA sources: commit $v is missing in $AA: run  git -C $AA fetch origin"; exit 2; }
done
git -C "$AA" archive $LIB_REV src/libcicaa src/common patches | tar -x -C "$B/lib"
# HD (Screen = HD, hdview.h): the feeder and the DSP image tool of $LIB_REV with hd/host.patch: the picture goes to naad's window, the page the
# DSP writes to is never freed, priority 10.  The decoder itself (h264blob.bin, GPL-3.0) is built by hd/build-decoder.sh
rm -rf "$B/hd"; mkdir -p "$B/hd"
git -C "$AA" archive $LIB_REV src/cicaalive src/cpldspload src/dspload src/common src/libcicaa | tar -x -C "$B/hd"
patch -s -p1 -d "$B/hd" < "$HERE/hd/host.patch"
patch -s -p1 -d "$B/hd" < "$HERE/hd/emu.patch"      # emulator: no Carmine PCI -> graphics paddr passed to the decoder directly
cp "$B/hd/src/libcicaa/aa_core.c" "$B/lib/src/libcicaa/aa_core.c"
[ -f "$B/h264blob.bin" ] || : > "$B/h264blob.bin"
git -C "$AA" archive $LIVE_REV src/cicaalive src/dspload src/common src/libcicaa/aa_aring.h | tar -x -C "$B/live"
cp "$B/lib/src/libcicaa/aa_ring.h" "$B/live/src/libcicaa/aa_ring.h"      # the shared memory between the two, one layout
one() { [ "$(grep -cF "$2" "$1")" = 1 ] || { echo "AA sources: not exactly once in $1: $2"; exit 2; }; }
# a video chip that does not answer Start within 2 s is stuck (it answers in 0.1 s): exit 3 at once, naad restarts the chip (the idea of
# upstream's pull request 167, but found at the Start, not after the 10 s time limit of the first picture)
f=$B/hd/src/cicaalive/cicaalive.c; one $f 'lg("START wait started=%d", d.started);'
sed 's/lg("START wait started=%d", d.started);/& if (!d.started) return -1;/' $f > $f.n && mv $f.n $f
f=$B/hd/src/cicaalive/live.inc; one $f 'if (dsp_open() || dsp_start()) { lg("DSP init failed"); dsp_close(); return 1; }'
sed 's/if (dsp_open() || dsp_start()) { lg("DSP init failed"); dsp_close(); return 1; }/if (dsp_open() || dsp_start()) { int mute = d.start_sent \&\& !d.started; lg("DSP init failed%s", mute ? ": no answer to Start" : ""); dsp_close(); if (mute) d.recovery = -1; return 1; }/' $f > $f.n && mv $f.n $f
f=$B/lib/src/libcicaa/cicaa.c; one $f "sp.sched_priority = 11;"
sed "s/sp.sched_priority = 11;/sp.sched_priority = 10;/" $f > $f.n && mv $f.n $f
patch -s -p1 -d "$B/lib" < "$HERE/usb-reconnect.patch"
patch -s -p1 -d "$B/lib" < "$HERE/session-recovery.patch"
# HD: the width of the phone's UI from video.txt (naad: the window of the screen mode), not always 1280
f=$B/lib/src/libcicaa/aa_core.c; one $f "mw = 0; mh = 240; dpi = 180; vfile = g_video_topleft = 1;"; one $f 'a->lg("AA HD 1280x720/30 UI 1280x480 top 180dpi");'
sed -e 's/mw = 0; mh = 240; dpi = 180; vfile = g_video_topleft = 1;/if (!vfile) { mw = 0; mh = 240; dpi = 180; } vfile = g_video_topleft = 1;/' \
    -e 's/a->lg("AA HD 1280x720.30 UI 1280x480 top 180dpi");/a->lg("AA HD 1280x720\/30 UI %ux%u top %u dpi", 1280u - mw, 720u - mh, dpi);/' $f > $f.n && mv $f.n $f
f=$B/live/src/cicaalive/live.inc; one $f "r->rpos = r->wpos; r->want_idr = 1;"; one $f "r->rpos = (rp + (uint32_t)((sizeof h + h.len + 3) & ~3u)) % r->size;"
sed -e "s/r->rpos = r->wpos; r->want_idr = 1;/& r->frames_done = r->frames_in - r->frames_drop;/" \
    -e "s/r->rpos = r->wpos; waiting_idr = 1;/& r->frames_done = r->frames_in - r->frames_drop;/" \
    -e "s/^\( *\)r->rpos = (rp + (uint32_t).*/&\n\1r->frames_done++;/" $f > $f.n && mv $f.n $f
# after a start (and when the queue has grown) it skips pictures until the queue is empty: at most 1 s, not 2.8
one $f "last_idr_req = now - 200000u;"; sed "s/last_idr_req = now - 200000u;/last_idr_req = now - 2000000u;/" $f > $f.n && mv $f.n $f
g=$B/live/src/cicaalive/cicaalive.c; one $g "now - since >= 2700000u"; sed "s/now - since >= 2700000u/now - since >= 900000u/" $g > $g.n && mv $g.n $g
[ "$(grep -c frames_done $f)" = 3 ] || { echo "AA sources: frames_done not added"; exit 2; }
[ -f "$MB/library/ssl_tls.c" ] || { echo "mbedTLS missing at $MB"; exit 2; }
cp "$MB/library/x509.c" "$B/patched/library/x509.c"
cp "$MB/library/gcm.c" "$B/patched/library/gcm.c"
patch -s "$B/patched/library/x509.c" < "$B/lib/patches/mbedtls-3.6.7-x509-utc-offset.patch"
patch -s "$B/patched/library/gcm.c" < "$B/lib/patches/mbedtls-gcm-aligned.patch"
docker run --rm --platform linux/386 --entrypoint sh \
    -v "$SDK:/sdk:ro" -v "$B/lib/src:/aa:ro" -v "$MB:/mb:ro" -v "$CAR_PLATFORM:/plat:ro" -v "$CAR_APPS/doom:/doom:ro" -v "$HERE:/w" bmw-cic-sh4-sdk:qnx632 -c '
set -eu
sh /usr/local/bin/setup-sdk.sh >/dev/null 2>&1
export PATH="$QNX_HOST/usr/bin:$PATH"
cd /w/build
X=sh-unknown-nto-qnx6.3.0
CC=ntosh-gcc-3.3.5
mk() { { echo ".text"; echo ".align 2"; for n in $2; do printf ".global %s\n.type %s,@function\n%s:\n .long 0\n" $n $n $n; done; } > stub-$1.s
       $X-as -little -o stub-$1.o stub-$1.s; $X-ld -EL -shared -soname $1 -o $1 stub-$1.o; }
# ---- libcicaa (flags as upstream build_libcicaa; /w/include first: AAP_DIR = the app directory) ----
F="-m4 -ml -std=c99 -D_QNX_SOURCE -fPIC -Os -Wall -DMBEDTLS_CONFIG_FILE=<cicaa_config.h> -DAA_HD -I/w/include -I/aa/libcicaa -I/aa/common -I/mb/include -I/mb/library"
objs=""
for f in /mb/library/*.c; do
  n=$(basename $f .c)
  case $n in net_sockets|timing) continue ;; esac
  [ -f /w/build/patched/library/$n.c ] && f=/w/build/patched/library/$n.c
  o=obj/$n.o; O=
  case $n in aes|gcm|block_cipher) O="-O3 -fomit-frame-pointer -fno-strict-aliasing" ;; esac      # per block of video, as upstream
  if [ ! -f $o ] || [ $f -nt $o ] || [ /aa/libcicaa/cicaa_config.h -nt $o ] || [ -n "$O" ]; then $CC $F $O -c $f -o $o 2>>obj/mbedtls-warn.txt; fi
  objs="$objs $o"
done
for n in aa_core aa_usb_qnx cicaa aa_video aa_video_native; do $CC $F -c /aa/libcicaa/$n.c -o obj/naa_$n.o; done
$CC $F -U__QNXNTO__ -c /aa/libcicaa/aa_usb_recover.c -o obj/naa_aa_usb_recover.o
N="obj/naa_aa_core.o obj/naa_cicaa.o obj/naa_aa_video.o obj/naa_aa_video_native.o obj/naa_aa_usb_recover.o"
$CC -m4 -ml -shared -Wl,-z,defs -Wl,-soname,libcicaa.so -o libcicaa.so $objs $N obj/naa_aa_usb_qnx.o -lusbdi -lasound -lgcc -lc
ntosh-strip --strip-unneeded libcicaa.so
echo "mbedTLS warnings (not shown): $(grep -c warning obj/mbedtls-warn.txt || true)"
# ---- naad, naaroute ----
mk libproject_qnxapp_collect_srvlayermanager_client.so "lmgrComponentConnect lmgrShowDisplayables lmgrResizeDisplayable lmgrSetDestinationViewport"
mk libdspipc.so "dspipc_create dspipc_destroy dspipc_alloc dspipc_free dspipc_opencommandchannel_prio dspipc_openstreamchannel_prio dspipc_closechannel dspipc_sendmessage dspipc_senddata dspipc_drain dspipc_reboot"
L="./libproject_qnxapp_collect_srvlayermanager_client.so -L$QNX_TARGET/shle/lib -L$QNX_TARGET/shle/usr/lib"
I="-I/w/include -I/plat -I/aa/libcicaa -I/aa/common"
mk libgf.so.1 "gf_dev_select_zone $(grep -ohE "\bgf_[a-z0-9_]+\b" /doom/qnx_backend.c /w/hdview.c | sort -u | grep -v gf_dev_select_zone | tr "\n" " ")"
mk libproject_qnxapp_collect_srvlayermanager_client.so "$(grep -ohE "\blmgr[A-Z][A-Za-z0-9]+\b" /doom/qnx_backend.c ../naad.c | sort -u | tr "\n" " ")"
$X-gcc -m4 -O2 -Wall $I -I/doom -o naad ../naad.c ../hdview.c /doom/lmgr.c /doom/qnx_backend.c /doom/pixels.c -lgcc ./libgf.so.1 $L
V=/w/build/live/src
U="-m4 -ml -std=gnu99 -D_QNX_SOURCE -Os -I/w/include -I$V/libcicaa -I$V/common"
$CC $U -o cicaalive $V/cicaalive/cicaalive.c ./libdspipc.so -lgcc -lc
$CC $U -o dspload $V/dspload/dspload.c -lgcc -lc
H=/w/build/hd/src
U="-m4 -ml -std=gnu99 -D_QNX_SOURCE -Os -I/w/include -I/w -I$H/libcicaa -I$H/common"
$CC $U -o cicaalive_hd $H/cicaalive/cicaalive.c ./libdspipc.so -lgcc -lc
$CC $U -o cpldspload $H/cpldspload/dspload.c -lgcc -lc
$CC $U -o dspload_hd $H/dspload/dspload.c -lgcc -lc
$X-gcc -m4 -O2 -Wall -I/plat -o naaroute ../naaroute.c
for b in naaroute; do          # audit inputs (car/apps/aa/audit_route.py), from the unstripped binaries
  $X-nm -D -u $b | awk "{print \$NF}" > $b.imports
  $X-objdump -d $b > $b.dis
  $X-strings -a $b > $b.strings
  $X-readelf -r $b > $b.relplt
done
$X-strip naad cicaalive dspload naaroute cicaalive_hd cpldspload dspload_hd
$X-readelf -d naad | grep NEEDED
ls -l naad cicaalive dspload naaroute libcicaa.so
'
python3 -I "$CAR_PLATFORM/audit_helpers.py" "$B"/naad "$B"/cicaalive "$B"/dspload "$B"/naaroute "$B"/libcicaa.so "$B"/cicaalive_hd "$B"/cpldspload "$B"/dspload_hd > "$B/audit_helpers.txt" || { cat "$B/audit_helpers.txt"; exit 1; }
python3 -I "$HERE/audit_route.py" > "$B/audit_route.txt" || { grep -E "^FAIL|^AUDIT" "$B/audit_route.txt"; exit 1; }
echo "aa build ok (audits PASS)"
: > "$HERE/build/.ok"
