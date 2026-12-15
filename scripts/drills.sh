#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Fault drills while traffic flows, each with its own log in results/drills/:
#   host-restart     the host's telemetry receiver stops and starts again
#   driver-kill      vsockd is killed with SIGKILL; SLM starts it again
#   credit-window    the host stops reading; the VM runs out of credit and waits
#   stream-reset     the host end of a bulk transfer dies mid-transfer
# The telemetry runs the whole time: 100 samples a second from the QNX VM,
# one SEQPACKET message each, acknowledged by the host.
#   scripts/drills.sh [drill...]     (default: all four)
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
source "$ROOT/scripts/lib.sh"
mkdir -p "$ROOT/results/drills"
STORE=build/scratch/drill-telemetry.jsonl

# Every stored sample number follows the one before it: no gap, no repeat.
continuity() {
  host "python3 tests/integration/check_sequence.py $STORE"
}

listen_bg() {
  host_bg listen "$(( $1 + 5 ))" "build/host/vsockhost listen --store $STORE --plain --seconds $1 ${2:-}"
}

listen_wait() {
  local pid
  pid="$(cat "$ROOT/build/scratch/bg-listen.pid")"
  wait "$pid" 2>/dev/null || true
}

drill_host_restart() {
  start_log "$ROOT/results/drills/host-restart.log" "drill: the host's receiver restarts while the QNX VM streams telemetry"
  host "rm -f $STORE"
  step "receiver runs 8 s"
  listen_bg 8
  listen_wait
  out="$(host_bg_log listen)"
  show "$out"
  step "receiver is gone for 5 s; the VM keeps sampling and buffers"
  sleep 5
  out="$(vrun 'tail -2 /data/telemetry.log')"
  show "$out"
  expect "$out" "host away, buffering|connection lost|waiting" "the VM notices and buffers"
  step "receiver starts again for 8 s, from what it had stored"
  listen_bg 8
  listen_wait
  out="$(host_bg_log listen)"
  show "$out"
  expect "$out" "gaps 0" "no sample missing after the restart"
  out="$(continuity)"
  show "$out"
  expect "$out" " 0 breaks" "the stored sequence is unbroken across the restart"
  out="$(vrun 'grep -E "connected to host|connection lost" /data/telemetry.log | tail -4')"
  show "$out"
  finish_log
}

drill_driver_kill() {
  start_log "$ROOT/results/drills/driver-kill.log" "drill: vsockd is killed (SIGKILL) while the QNX VM streams telemetry; SLM restarts it"
  host "rm -f $STORE"
  listen_bg 24
  sleep 6
  step "before: the driver's process"
  out="$(vrun 'pidin -p vsockd -F "%a %N %J"; vsockctl | head -2')"
  show "$out"
  before="$(printf '%s\n' "$out" | awk '$2=="vsockd"{print $1; exit}')"
  step "kill -9 vsockd (this very command travels over the driver it kills)"
  # The answer cannot come back (the driver carrying it is gone), and a host
  # program that only reads learns of that when it next sends: give up after 4 s.
  printf 'slay -s KILL vsockd' | wsl.exe -d "$DISTRO" -u root -- timeout 4 \
    "$(wslpath_of "$ROOT")/build/host/vsockhost" run --cid "$VM_CID" - >/dev/null 2>&1
  say "    (sent; no answer, as expected)"
  step "after: SLM has started a new vsockd; the agent and the telemetry reconnected by themselves"
  out="$(vrun 'pidin -p vsockd -F "%a %N %J"; vsockctl | head -2; echo; slog2info | grep -E "vsockd" | grep -E "died|signal|repair|Spawned" | tail -4; echo; grep -E "connected to host|connection lost" /data/telemetry.log | tail -3')"
  show "$out"
  after="$(printf '%s\n' "$out" | awk '$2=="vsockd"{print $1; exit}')"
  say "    vsockd pid before $before, after $after"
  if [ -n "$before" ] && [ -n "$after" ] && [ "$before" != "$after" ]; then
    PASS=$((PASS + 1)); say "ok    a new vsockd process is running"
  else
    FAIL=$((FAIL + 1)); say "FAIL  a new vsockd process is running"
  fi
  expect "$out" "uncaught signal 9|terminated by" "SLM saw the driver die"
  expect "$out" "repair restart|Spawned" "SLM started it again"
  step "the receiver's view"
  listen_wait
  out="$(host_bg_log listen)"
  show "$out"
  expect "$out" "gaps 0" "no telemetry sample lost across the driver restart"
  out="$(continuity)"
  show "$out"
  expect "$out" " 0 breaks" "the stored sequence is unbroken"
  finish_log
}

drill_credit_window() {
  start_log "$ROOT/results/drills/credit-window.log" "drill: the host stops reading; the VM's sender runs out of credit and waits, then catches up"
  host "rm -f $STORE"
  listen_bg 26 "--buffer 8192"
  sleep 5
  step "before the pause"
  out="$(vrun 'vsockctl | grep -E "credit|payload"; tail -1 /data/telemetry.log')"
  show "$out"
  step "the host receiver is stopped (SIGSTOP) for 8 s: it reads nothing and acknowledges nothing"
  wsl_root "pkill -STOP -f 'vsockhost listen'" >/dev/null
  sleep 8
  out="$(vrun 'vsockctl | grep -E "credit|payload"; tail -2 /data/telemetry.log; echo; echo "threads of vsock-telemetry (a writer waiting for credit is REPLY-blocked on vsockd):"; pidin -p vsock-telemetry -F "%I %J %B"')"
  show "$out"
  expect "$out" "REPLY" "the sender is blocked in send(), waiting for credit, with no error and no busy loop"
  wsl_root "pkill -CONT -f 'vsockhost listen'" >/dev/null
  step "the receiver resumes"
  sleep 4
  out="$(vrun 'tail -1 /data/telemetry.log')"
  show "$out"
  listen_wait
  out="$(host_bg_log listen)"
  show "$out"
  expect "$out" "gaps 0" "every sample arrived after the stall"
  out="$(continuity)"
  show "$out"
  expect "$out" " 0 breaks" "the stored sequence is unbroken"
  finish_log
}

drill_stream_reset() {
  start_log "$ROOT/results/drills/stream-reset.log" "drill: the host end of a bulk stream dies mid-transfer; the QNX writer gets an error, then a new transfer works"
  host_bg serve 60 "build/host/vsockhost serve --port 5200"
  sleep 1
  step "the VM sends 4 GiB to the host; the host receiver is killed after 2 s"
  (sleep 2; wsl_root "pkill -KILL -f 'vsockhost serve --port 5200'" >/dev/null) &
  out="$(vrun 'time vsock-bench send 2 5200 4294967296; echo "exit status $?"' 2>&1)"
  show "$out"
  expect "$out" "vsock-bench send: (Connection reset by peer|Broken pipe)" "the blocked writer is told at once (ECONNRESET or EPIPE), it does not hang"
  wait
  step "a new receiver; the VM sends again"
  host_bg serve 60 "build/host/vsockhost serve --port 5200"
  sleep 1
  out="$(vrun 'vsock-bench send 2 5200 104857600')"
  show "$out"
  expect "$out" "host counted 104857600" "a new connection works right away"
  host_bg_stop serve
  out="$(vrun 'vsockctl | grep -E "resets|refused"')"
  show "$out"
  finish_log
}

drills="${*:-host_restart driver_kill credit_window stream_reset}"
rc=0
for d in $drills; do
  PASS=0
  FAIL=0
  "drill_${d//-/_}" || rc=1
done
exit $rc
