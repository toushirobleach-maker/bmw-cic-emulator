#!/bin/sh
# emulator/guest/fakes/moip/build.sh -- build fake-moip for QNX 6.3.2 SH4 (SDK container, as fakes/mtp/build.sh).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../../../paths.sh"
docker run --rm --platform linux/386 --entrypoint sh \
    -v "$SDK:/sdk:ro" -v "$HERE:/w" bmw-cic-sh4-sdk:qnx632 -c '
set -eu
sh /usr/local/bin/setup-sdk.sh >/dev/null 2>&1
export PATH="$QNX_HOST/usr/bin:$PATH"
mkdir -p /w/build && cd /w/build
sh-unknown-nto-qnx6.3.0-gcc -m4 -O2 -Wall -o fake-moip ../fake-moip.c -lsocket
sh-unknown-nto-qnx6.3.0-gcc -m4 -O2 -Wall -o moip-query ../moip-query.c -lsocket
sh-unknown-nto-qnx6.3.0-readelf -d fake-moip | grep NEEDED
ls -l fake-moip moip-query
'
