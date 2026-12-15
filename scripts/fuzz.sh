#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Runs inside WSL: fuzzes the header parser, credit arithmetic and connection
# engine (tests/fuzz/fuzz_rx.c) with libFuzzer, AddressSanitizer and UBSan.
# The corpus grows in tests/fuzz/corpus; the log goes to results/fuzz/.
#   FUZZ_SECONDS=600 bash scripts/fuzz.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
SECS="${FUZZ_SECONDS:-600}"
mkdir -p tests/fuzz/corpus results/fuzz
LOG=results/fuzz/fuzz_rx.log
{
  echo "# fuzz_rx: libFuzzer + ASan + UBSan on $(uname -sr), clang $(clang --version | head -1 | sed 's/.*version //')"
  echo "# started $(date -u +%Y-%m-%dT%H:%M:%SZ), budget ${SECS} s, corpus tests/fuzz/corpus"
} >"$LOG"
set +e
build/host/fuzz_rx -max_total_time="$SECS" -print_final_stats=1 -max_len=4096 -timeout=10 \
  -artifact_prefix=results/fuzz/ tests/fuzz/corpus >>"$LOG" 2>&1
rc=$?
set -e
echo "# finished $(date -u +%Y-%m-%dT%H:%M:%SZ), exit status $rc (0 = no crash, no leak, no sanitizer report)" >>"$LOG"
grep -E "^stat::number_of_executed_units|^stat::peak_rss_mb|^#[0-9]+ +DONE" "$LOG" | tail -3
echo "corpus files: $(ls tests/fuzz/corpus | wc -l)"
ls results/fuzz/crash-* results/fuzz/leak-* 2>/dev/null && echo "CRASHES FOUND" || echo "no crash or leak artifacts"
exit $rc
