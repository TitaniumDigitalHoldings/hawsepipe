#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# One screen of evidence: each check, its result, and the log it comes from.
# Reads results/ only; runs on any shell with grep and sed.
cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 1
line() { printf '  %-34s %-34s %s\n' "$1" "$2" "$3"; }
last() { grep -hE "$1" "$2" 2>/dev/null | tail -1 | sed 's/^ *//'; }
sum() {
  local p=0 f=0 a b
  for log in "$@"; do
    a=$(grep -hE "^[0-9]+ passed, [0-9]+ failed" "$log" | tail -1 | sed 's/ passed.*//')
    b=$(grep -hE "^[0-9]+ passed, [0-9]+ failed" "$log" | tail -1 | sed 's/.*passed, //; s/ failed//')
    p=$((p + ${a:-0})); f=$((f + ${b:-0}))
  done
  echo "$p passed, $f failed"
}
echo "QNX OS 8.0 x86_64 in QEMU with KVM; vhost-vsock-pci, guest CID 50"
line "integration, no network card" "$(sum results/integration-nonet.log)" "results/integration-nonet.log"
line "fault drills, traffic flowing" "$(sum results/drills/*.log)" "results/drills/"
line "security policy, enforced" "$(sum results/secpol/enforce.log)" "results/secpol/enforce.log"
line "unit tests on the QNX target" "$(last 'tests, .* checks' results/integration-nonet.log)" "integration-nonet.log, step 3"
line "fuzzing (libFuzzer, ASan, UBSan)" "$(last number_of_executed_units results/fuzz/fuzz_rx.log | sed 's/stat::number_of_executed_units: *//') inputs, $(grep -c '^==[0-9]*==ERROR' results/fuzz/fuzz_rx.log) crashes" "results/fuzz/fuzz_rx.log"
line "64 B round trip p50, vsock / TCP" "$(last 'vsock stream .*p50' results/bench/idle.log | awk '{print $4, $5}') / $(last 'TCP over virtio-net .*p50' results/bench/idle.log | awk '{print $5, $6}')" "results/bench/idle.log"
line "bulk MiB/s to guest, vsock / TCP" "$(last 'vsock stream .*MiB' results/bench/idle.log | awk '{print $4}') / $(last 'TCP over virtio-net .*MiB' results/bench/idle.log | awk '{print $5}')" "results/bench/idle.log"
