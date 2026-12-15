#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# vsock against TCP over virtio-net, same VM, same tiny protocol, same sizes
# (scripts/vm.sh run: the VM needs its network card for the TCP side).
# Logs in results/bench/:
#   idle.log       round trips (histogram, p50/p99/p99.9/max) and throughput
#   load.log       the same while 4 round-robin threads spin at priority 10
#                  on the VM's 4 CPUs; the QNX endpoint runs at priority 30
#   load-prio10.log the same load, the QNX endpoint at priority 10 (equal to
#                  the load): what the priority buys
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
source "$ROOT/scripts/lib.sh"
mkdir -p "$ROOT/results/bench"
COUNT="${COUNT:-20000}"
BYTES="${BYTES:-536870912}"
B="build/host/vsockhost bench --cid $VM_CID --count $COUNT --size 64 --histogram"

vm_facts() {
  vrun 'uname -a; echo "CPUs: $(pidin info | grep -c "Processor")"; pidin -p vsockd -F "%N %p"; pidin -p vsock-bench -F "%N %I %p" | head -6'
}

start_log "$ROOT/results/bench/idle.log" "bench: vsock against TCP over virtio-net, idle VM"
show "$(vm_facts)"
step "round trips of 64 bytes, then $((BYTES / 1048576)) MiB each way; QNX endpoint threads at priority 30"
out="$(host "$B --tcp $VM_IP:5100 --bytes $BYTES")"
show "$out"
expect "$out" "TCP over virtio-net" "both transports measured"
finish_log

start_log "$ROOT/results/bench/load.log" "bench: vsock against TCP under CPU load (4 round-robin threads at priority 10); QNX endpoint at priority 30"
vrun 'nohup vsock-bench hog 4 10 900 > /tmp/hog.log 2>&1 & sleep 1; cat /tmp/hog.log' >/dev/null
show "$(vrun 'cat /tmp/hog.log; pidin -p vsock-bench -F "%N %I %p %J" | head -12')"
step "round trips of 64 bytes while the load runs"
out="$(host "$B --tcp $VM_IP:5100 --bytes 0")"
show "$out"
expect "$out" "vsock stream" "measured under load"
finish_log

start_log "$ROOT/results/bench/load-prio10.log" "bench: the same load; QNX endpoint at priority 10, equal to the load"
vrun 'nohup vsock-bench serve -p 10 -v 5300 -t 5300 > /tmp/bench10.log 2>&1 & sleep 1; cat /tmp/bench10.log' >/dev/null
show "$(vrun 'cat /tmp/bench10.log')"
step "round trips of 64 bytes while the load runs, endpoint at priority 10"
out="$(host "$B --vport 5300 --tcp $VM_IP:5300 --bytes 0")"
show "$out"
expect "$out" "vsock stream" "measured under load at equal priority"
vrun 'slay -f vsock-bench >/dev/null 2>&1; true' >/dev/null
finish_log
