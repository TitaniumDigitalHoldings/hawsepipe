#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Development helper, runs inside WSL: copies freshly built QNX binaries into
# the running VM over vsock (no network needed) and restarts them; SLM starts
# each again. The image build (scripts/vm.sh image) is the normal way.
#   bash scripts/hotswap.sh vsockd vsockctl vsock-bench ...
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
H=build/host/vsockhost
CID="${VM_CID:-50}"
for b in "$@"; do
  "$H" put --cid "$CID" "build/qnx/$b" "/system/bin/$b.new"
done
others=""
for b in "$@"; do
  [ "$b" = vsockd ] || others="$others $b"
done
"$H" run --cid "$CID" "for b in $*; do mv /system/bin/\$b.new /system/bin/\$b; chmod 755 /system/bin/\$b; done; for b in $others; do slay -f \$b >/dev/null 2>&1; done; true"
case " $* " in
  *" vsockd "*)
    # the answer cannot come back over the driver being killed
    timeout 3 "$H" run --cid "$CID" 'slay -s KILL vsockd' >/dev/null 2>&1 || true
    sleep 2
    ;;
esac
"$H" wait --cid "$CID" --timeout 60
