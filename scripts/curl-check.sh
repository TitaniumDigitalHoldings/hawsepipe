#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# The unmodified-binary check on its own, from a fresh clone: serves the
# repository's tests/integration/www/ on the host's vsock port 8000 and has the
# QNX image's own curl fetch hello.txt through LD_PRELOAD=libvsock.so.
# Needs the VM running (scripts/vm.sh nonet, or VM_SECPOL=secure ... nonet) and
# the host tools built (scripts/host-build.sh). Log: results/curl-check.log.
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
source "$ROOT/scripts/lib.sh"
mkdir -p "$ROOT/results"
start_log "$ROOT/results/curl-check.log" "the QNX image's own curl, unmodified, over vsock (served from the repository's tests/integration/www/)"
step "the file the host serves comes with the repository"
out="$(host "git log -1 --format='%h %s' -- tests/integration/www/hello.txt; ls -l tests/integration/www/hello.txt")"
show "$out"
expect "$out" "hello.txt" "tests/integration/www/hello.txt is tracked"
wsl_root "pkill -f 'http_vsock_server.py 8000' >/dev/null 2>&1; true" >/dev/null
host_bg http8000 40 "python3 tests/integration/http_vsock_server.py 8000 tests/integration/www"
sleep 2
step "curl in the VM, its connect mapped onto vsock"
out="$(vrun 'ls -l /system/bin/curl; LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -sS -w "\nHTTP %{http_code}\n" http://10.0.2.2:8000/hello.txt 2>&1')"
show "$out"
expect "$out" "HTTP 200" "the host's HTTP server answered 200"
expect "$out" "came from the Linux host over vsock" "the file arrived"
host_bg_stop http8000
show "$(host_bg_log http8000)"
expect "$(host_bg_log http8000)" "CID 50 port [0-9]+ .*GET /hello.txt HTTP/1.1\" 200" "the server saw the request from CID 50"
finish_log
