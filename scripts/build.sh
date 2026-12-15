#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Cross-builds everything that runs on QNX OS 8.0 x86_64 with qcc (QNX SDP 8.0,
# gcc 12.2.0, target gcc_ntox86_64) into build/qnx:
#   vsockd           the driver (resource manager)
#   libvsock.so/.a   the socket library (link it, or LD_PRELOAD it)
#   vsock-*          the tools and demo programs
#   test_core        the unit tests, to run on the target
# VARIANT=ubsan adds UndefinedBehaviorSanitizer.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

VARIANT="${VARIANT:-release}"
case "$VARIANT" in
  release) SAN="" SANLIB="" ;;
  ubsan) SAN="-fsanitize=undefined -fno-sanitize-recover=undefined" SANLIB="-lubsan" ;;
  *) echo "build.sh: unknown VARIANT $VARIANT" >&2; exit 2 ;;
esac
cd "$ROOT"
B="build/qnx"
[ "$VARIANT" = release ] || B="build/qnx-$VARIANT"
mkdir -p "$B/obj"

CC="qcc -Vgcc_ntox86_64"
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -D_QNX_SOURCE -Iinclude $SAN"
LOG="$B/build.log"
: >"$LOG"

run() {
  echo "+ $*" >>"$LOG"
  "$@" >>"$LOG" 2>&1 || { tail -30 "$LOG"; echo "build.sh: failed: $*" >&2; exit 1; }
}

# The driver
run $CC $CFLAGS -o "$B/vsockd" src/qnx/vsockd.c src/qnx/virtio_pci.c src/core/vs_core.c src/core/vs_proto.c \
  -lpci -lsecpol $SANLIB
# The library, shared (for LD_PRELOAD) and static
run $CC $CFLAGS -shared -fPIC -o "$B/libvsock.so" src/lib/libvsock.c -lsocket $SANLIB
run $CC $CFLAGS -fPIC -c -o "$B/obj/libvsock.o" src/lib/libvsock.c
rm -f "$B/libvsock.a"
run ntox86_64-ar rcs "$B/libvsock.a" "$B/obj/libvsock.o"
# Tools: linked with libvsock before libsocket
for t in vsockctl vsock-agent vsock-bench vsock-telemetry; do
  run $CC $CFLAGS -o "$B/$t" "tools/$t.c" "$B/libvsock.a" -lsocket -lm $SANLIB
done
# The same source that builds on Linux, built unchanged for QNX
run $CC $CFLAGS -Iinclude/compat -o "$B/vsock-echo" tools/vsock-echo.c "$B/libvsock.a" -lsocket $SANLIB
# Unit tests on the target
run $CC $CFLAGS -o "$B/test_core" tests/unit/test_core.c src/core/vs_core.c src/core/vs_proto.c $SANLIB

ls -l "$B" | grep -v '^total' | grep -v ' obj$' >>"$LOG"
echo "build.sh: built into $B"
