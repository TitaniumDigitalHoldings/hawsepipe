#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Integration tests between the Linux host (WSL) and the QNX OS 8.0 VM, over
# vsock only: every command reaches the VM through vsock-agent, so the suite
# runs the same with or without a network card (scripts/vm.sh run | nonet).
# Log: results/integration-<mode>.log, where mode is "net" or "nonet".
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
source "$ROOT/scripts/lib.sh"

MODE="${MODE:-$(vrun 'ifconfig vtnet0 >/dev/null 2>&1 && echo net || echo nonet' 2>/dev/null | tr -d '\r')}"
LOG="$ROOT/results/integration-$MODE.log"
mkdir -p "$ROOT/results"
start_log "$LOG" "integration tests, VM booted with $( [ "$MODE" = net ] && echo 'a network card' || echo 'NO network card (-nic none)')"

step "1. the VM is QNX OS 8.0, and what network it has"
out="$(vrun 'uname -a; echo; ifconfig | grep -E "^[a-z]|inet "')"
show "$out"
expect "$out" "QNX .* 8.0.0" "uname reports QNX 8.0.0"
if [ "$MODE" = nonet ]; then
  expect_not "$out" "vtnet0" "no network interface besides loopback"
fi

step "2. the driver: device, features, SLM"
out="$(vrun 'vsockctl; echo; cat /data/vsockd.log | tail -3')"
show "$out"
expect "$out" "guest CID +$VM_CID" "the driver reads guest CID $VM_CID from the device"
expect "$out" "SEQPACKET" "SEQPACKET was negotiated"

step "3. engine unit tests, on the QNX target"
out="$(vrun 'vsock-test_core')"
show "$out"
expect "$out" " 0 failed" "all unit tests pass on QNX"

step "4. same source, both sides: QNX server, Linux client (stream and seqpacket)"
vrun 'slay -f vsock-echo >/dev/null 2>&1; nohup vsock-echo server 7200 > /tmp/echo7200.log 2>&1 & nohup vsock-echo server 7201 seqpacket > /tmp/echo7201.log 2>&1 & sleep 1; echo started' >/dev/null
out="$(host "build/host/vsock-echo client $VM_CID 7200 'stream text from the Linux build of vsock-echo.c'")"
show "$out"
expect "$out" "stream text from the Linux build" "Linux client, QNX server, stream"
out="$(host "build/host/vsock-echo client $VM_CID 7201 'a seqpacket message' seqpacket")"
show "$out"
expect "$out" "a seqpacket message" "Linux client, QNX server, seqpacket"
out="$(vrun 'cat /tmp/echo7200.log /tmp/echo7201.log')"
show "$out"
expect "$out" "connection from CID 2" "the QNX side sees the host as CID 2"

step "5. same source, both sides: Linux server, QNX client"
host_bg echo7300 30 "build/host/vsock-echo server 7300"
sleep 1
out="$(vrun 'vsock-echo client 2 7300 "from the QNX build of the same vsock-echo.c"')"
show "$out"
expect "$out" "from the QNX build of the same" "QNX client, Linux server, stream"
host_bg_stop echo7300

step "6. host to QNX: round trips and bulk data"
out="$(host "build/host/vsockhost bench --cid $VM_CID --count 5000 --size 64 --bytes 268435456")"
show "$out"
expect "$out" "vsock stream .*p50" "round trips measured"
expect "$out" "host->guest .*MiB/s" "bulk data both ways, byte counts checked"

step "7. QNX to host: bulk data and round trips started by the guest"
host_bg serve5200 60 "build/host/vsockhost serve --port 5200"
sleep 1
out="$(vrun 'vsock-bench send 2 5200 268435456; vsock-bench ping 2 5200 5000 64')"
show "$out"
expect "$out" "host counted 268435456" "256 MiB from QNX, counted by the host"
expect "$out" "guest->host round trip" "guest-initiated round trips"
host_bg_stop serve5200

step "8. error paths"
out="$(vrun 'vsock-echo client 2 9 x; echo "status $?"')"
show "$out"
expect "$out" "Connection refused" "QNX connects to a host port nobody listens on: ECONNREFUSED"
out="$(host "build/host/vsock-echo client $VM_CID 9 x")"
show "$out"
expect "$out" "Connection (refused|reset by peer)" "host connects to a QNX port nobody listens on: the driver answers RST (Linux reports a refused vsock connect as ECONNRESET)"
out="$(host "build/host/vsock-echo client $VM_CID 5100 hi seqpacket")"
show "$out"
expect "$out" "Connection (refused|reset by peer)" "SEQPACKET connect to a STREAM listener is refused with RST"
out="$(vrun 'vsock-echo server 5001; echo "status $?"')"
show "$out"
expect "$out" "Address already in use" "binding the agent's port again: EADDRINUSE"
out="$(vrun 'vsock-echo server 7400 > /tmp/e7400.log 2>&1 & p=$!; sleep 1; kill -INT $p; sleep 1; if kill -0 $p 2>/dev/null; then echo "still blocked"; else echo "accept interrupted, process gone"; fi')"
show "$out"
expect "$out" "accept interrupted, process gone" "a signal unblocks a blocked accept (resource manager unblock handler)"

step "9. an unmodified QNX binary on vsock: the stock curl, through LD_PRELOAD"
host_bg http8000 60 "python3 tests/integration/http_vsock_server.py 8000 tests/integration/www"
sleep 2
out="$(vrun 'ls -l /system/bin/curl; LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -sS -v http://10.0.2.2:8000/hello.txt 2>&1')"
show "$out"
expect "$out" "HTTP/1.0 200 OK" "curl's request answered by the host's HTTP server on vsock port 8000"
expect "$out" "came from the Linux host over vsock" "the file arrived"
show "$(host_bg_log http8000)"
host_bg_stop http8000

step "10. files in and out over vsock (vsock-agent)"
head -c 3000000 /dev/urandom >"$ROOT/build/scratch/blob.bin"
host "build/host/vsockhost put --cid $VM_CID build/scratch/blob.bin /tmp/blob.bin && build/host/vsockhost get --cid $VM_CID /tmp/blob.bin build/scratch/blob.back && cmp build/scratch/blob.bin build/scratch/blob.back && echo identical" >"$ROOT/build/scratch/cmp.out" 2>&1
out="$(cat "$ROOT/build/scratch/cmp.out")"
show "$out"
expect "$out" "identical" "3 MB in and back out, byte for byte"

finish_log
