#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# The security policy, on the second image (build/vm-secure), reached over
# vsock only:
#
#   scripts/secpol.sh generate   on the develop image (VM_SECPOL=develop):
#     QNX's secpolgenerate records what the system does while this script
#     plays the scenario; the result goes to results/secpol/generated.txt.
#     qnx/image/hawsepipe.secpol is made from it; its header lists every
#     change made by hand (the vsock port rules are written by hand).
#
#   scripts/secpol.sh enforce    on the secure image (VM_SECPOL=secure), booted
#     with no network card: checks the policy in force is ours, that the
#     allowed traffic flows, and that what the policy does not grant is
#     refused per port. Log: results/secpol/enforce.log.
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
source "$ROOT/scripts/lib.sh"
MODE="${1:-}"
mkdir -p "$ROOT/results/secpol"
STORE=build/scratch/secpol-telemetry.jsonl

case "$MODE" in
generate)
  start_log "$ROOT/results/secpol/generate.log" "secpol: recording the scenario with secpolgenerate (develop image)"
  host "build/host/vsockhost wait --cid $VM_CID --timeout 120"
  host "rm -f $STORE"
  step "telemetry reaches the host (telemetry_t connects to host port 5000)"
  show "$(host "build/host/vsockhost listen --store $STORE --plain --seconds 5" | tail -2)"
  step "commands through the agent (vsock_agent_t), as the tests and the video use them"
  show "$(vrun 'uname -a; ifconfig | grep -E "^[a-z]"; vsockctl | head -3; pidin -F "%a %N %_" | grep vsock; secpol -Q 2>&1 | head -2; ls /data; cat /data/vsockd.log | tail -1; slog2info | tail -1; tail -1 /data/telemetry.log')"
  show "$(host "build/host/vsockhost bench --cid $VM_CID --count 200 --size 64 --bytes 1048576")"
  step "what the video does on this image (only what is allowed; the refusals are never played here)"
  show "$(printf 'uname -a\nifconfig | grep -E "^[a-z]|inet "\nvsockctl | head -5\nid\ngrep vsockd /data/vsockd.log | tail -2\nexit\n' |
    wsl.exe -d "$DISTRO" -u root -- timeout 20 "$(wslpath_of "$ROOT")/build/host/vsockhost" shell --cid "$VM_CID" 2>&1 | tr -d '\r')"
  host_bg http8000 40 "python3 tests/integration/http_vsock_server.py 8000 tests/integration/www"
  sleep 2
  show "$(vrun 'LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -s http://10.0.2.2:8000/hello.txt')"
  host_bg_stop http8000
  show "$(vrun 'pidin -p vsockd -F "%a %N"')"
  printf 'slay -s KILL vsockd' | wsl.exe -d "$DISTRO" -u root -- timeout 3 \
    "$(wslpath_of "$ROOT")/build/host/vsockhost" run --cid "$VM_CID" - >/dev/null 2>&1
  sleep 3
  host "build/host/vsockhost wait --cid $VM_CID --timeout 30"
  show "$(vrun 'slog2info | grep -E "vsockd.*(signal 9|Spawned)" | tail -2 | sed "s/.*slm: //"; pidin -p vsockd -F "%a %N"')"
  step "the policy the generator wrote"
  vrun 'cat /dev/secpolgenerate/policy' >"$ROOT/results/secpol/generated.txt"
  say "    $(wc -l <"$ROOT/results/secpol/generated.txt") lines in results/secpol/generated.txt"
  grep -n "vsock" "$ROOT/results/secpol/generated.txt" | head -40 | sed 's/^/    /' | tee -a "$LOGFILE"
  finish_log
  ;;
enforce)
  start_log "$ROOT/results/secpol/enforce.log" "secpol: the secure image enforces qnx/image/hawsepipe.secpol; per-port vsock rules (VM booted with no network card)"
  host "build/host/vsockhost wait --cid $VM_CID --timeout 120"
  step "the policy in force, and each program's security type"
  out="$(vrun 'secpol -Q 2>&1 | head -3; echo; pidin -F "%a %N %_" | grep -E "vsock|telemetry"; echo; ifconfig | grep -E "^[a-z]"; echo; tail -1 /data/vsockd.log')"
  show "$out"
  expect "$out" "immutable" "a policy is loaded and cannot be changed"
  expect "$out" "per-port policy on" "vsockd checks every listen and connect against it"
  expect_not "$out" "vtnet0" "no network interface"
  step "allowed: telemetry_t connects to host port 5000, the telemetry flows"
  host "rm -f $STORE"
  out="$(host "build/host/vsockhost listen --store $STORE --plain --seconds 5" | tail -1)"
  show "$out"
  expect "$out" "received [1-9]" "the telemetry arrives"
  step "allowed: vsock_agent_t listens on port 5001 (every command here arrives through it)"
  step "refused: the agent's type connects to the host's telemetry port (5000)"
  out="$(vrun 'vsock-echo client 2 5000 "pretend to be telemetry"; echo "exit status $?"')"
  show "$out"
  expect "$out" "Permission denied" "connect to port 5000 from the wrong type: EACCES"
  step "refused: the agent's type listens on a port it was not given (6000)"
  out="$(vrun 'vsock-echo server 6000; echo "exit status $?"')"
  show "$out"
  expect "$out" "Permission denied" "listen on port 6000 from the wrong type: EACCES"
  step "allowed: what the video does, on this enforcing image"
  host_bg http8000 40 "python3 tests/integration/http_vsock_server.py 8000 tests/integration/www"
  sleep 2
  out="$(vrun 'id; LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -s http://10.0.2.2:8000/hello.txt')"
  show "$out"
  host_bg_stop http8000
  expect "$out" "uid=0\(root\)" "the agent's commands run as root"
  expect "$out" "came from the Linux host over vsock" "curl, unmodified, through libvsock to the host's port 8000 (granted to the agent)"
  step "the driver's own account of it"
  out="$(vrun 'grep refused /data/vsockd.log | tail -2; vsockctl | grep refused')"
  show "$out"
  expect "$out" "by policy [2-9]" "vsockd counted the refusals"
  step "allowed: the operator kills the driver; SLM restarts it under the policy"
  printf 'slay -s KILL vsockd' | wsl.exe -d "$DISTRO" -u root -- timeout 3 \
    "$(wslpath_of "$ROOT")/build/host/vsockhost" run --cid "$VM_CID" - >/dev/null 2>&1
  sleep 3
  host "build/host/vsockhost wait --cid $VM_CID --timeout 30" >/dev/null
  out="$(vrun 'slog2info | grep -E "vsockd.*(signal 9|Spawned)" | tail -2 | sed "s/.*slm: //"; tail -1 /data/vsockd.log')"
  show "$out"
  expect "$out" "Spawned process" "SLM started a new vsockd"
  expect "$out" "per-port policy on" "the new driver enforces the per-port rules too"
  finish_log
  ;;
*)
  echo "usage: scripts/secpol.sh generate|enforce" >&2
  exit 2
  ;;
esac
