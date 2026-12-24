#!/bin/sh
# emulator/build.sh [--enable-apps] [PROFILE] -- `cic image build`: the boot images, from the tracked sources plus the profile's
# inputs (default profile f13-us).  Needs docker with the SDK container image bmw-cic-sh4-sdk:qnx632 (sdk/).
#   (default)      the stock unit image of PROFILE (f13-us: var/images/cic.ifs); the guest binaries it carries are built when missing or older than their sources
#   --enable-apps  + the app platform, every app of car/apps and the apps image (cic-apps.ifs).  The platform and the status app must
#                  build; any other app that fails or lacks an input is left out with a warning (car/platform/apppkg.py)
# The emulator-only login (emulator/emu.env) is created by `cic image build` before this runs.  Not part of it: QEMU (emulator/qemu/build.sh).
set -e
HERE=$(cd "$(dirname "$0")" && pwd); . "$HERE/paths.sh"
APPS=; PROFILE=
while [ $# -gt 0 ]; do case "$1" in
    --enable-apps) APPS=1;;
    *) PROFILE=$1;;
esac; shift; done
PROFILE=${PROFILE:-$DEFAULT_PROFILE}; export CIC_PROFILE=$PROFILE; . "$HERE/paths.sh"
[ "$PROFILE" != "$DEFAULT_PROFILE" ] || [ -f "$AA_CARFS/io-usb" ] || python3 -I "$FW_TOOLS/extract_aa_carfs.py"
# bin DIR OUTPUT...: DIR/build.sh when one of its outputs is missing or a source in DIR is newer than it
newer() { find "$1" -path "$1/build" -prune -o -type f \( -name '*.[chSs]' -o -name '*.sh' -o -name '*.py' \) -newer "$2" -print; }
bin() { _d=$1; shift; _go=; for _f; do [ -f "$_d/build/$_f" ] && [ -z "$(newer "$_d" "$_d/build/$_f")" ] || _go=1; done
        [ -z "$_go" ] || { echo "== build ${_d#$ROOT/}"; sh "$_d/build.sh" > /dev/null; }; }
bin "$GUEST_STARTUP" startup-qemu-r2d.elf
bin "$GUEST_DRIVERS" devg-qsm501.so qidle
bin "$GUEST_FAKES/mtp" fake-mtp mtp-client
bin "$GUEST_FAKES/moip" fake-moip moip-query
bin "$GUEST_FAKES/ch4" fake-ch4
bin "$GUEST_FAKES/otf" fake-otf
bin "$GUEST_FAKES/eeprom" fake-eeprom
bin "$GUEST_FAKES/root" fake-root vctl
bin "$GUEST_FAKES/dspipc" fake-dspipc
bin "$GUEST_UNIT" unit-trip
bin "$GUEST_TOOLS/p_ch4" p_ch4
bin "$GUEST_MIRROR_RX" mirror-rx
bin "$CAR_MIRROR" p_mirror
sh "$IMAGE_BUILDER/mkimg-unit.sh" "$PROFILE"
[ -n "$APPS" ] || exit 0
# the apps' sources are git submodules; a clone made without --recurse-submodules gets them here.  Offline: the app is left out below
[ ! -e "$ROOT/.git" ] || git -C "$ROOT" submodule status --recursive | sed -n 's/^-[0-9a-f]* \(third_party\/[^ /]*\).*/\1/p' | sort -u | while read -r m; do
    echo "== fetch $m"; git -C "$ROOT" submodule update --init --recursive "$m" > /dev/null || echo "WARNING: could not fetch $m"; done
echo "== build ${CAR_PLATFORM#$ROOT/}"; sh "$CAR_PLATFORM/build.sh" > /dev/null
python3 -I "$CAR_PLATFORM/apppkg.py" build
sh "$IMAGE_BUILDER/mkimg-unit.sh" --apps "$PROFILE"
