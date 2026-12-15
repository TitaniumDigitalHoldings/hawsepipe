#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Runs inside WSL Ubuntu-24.04 (Linux host side). Builds:
#   build/host/vsockhost      the host tool (Rust, standard library only)
#   build/host/test_core      the engine's unit tests, gcc with ASan and UBSan
#   build/host/fuzz_rx        the libFuzzer target (clang)
#   build/host/vsock-echo     the same vsock-echo.c the QNX build uses
# Usage (from Windows): wsl -d Ubuntu-24.04 -u root -- bash scripts/host-build.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export PATH="/root/.cargo/bin:$PATH"
mkdir -p build/host
# Cargo's target folder lives on the Linux side: building on the Windows drive is slow.
export CARGO_TARGET_DIR=/root/hawsepipe-target
(cd host && cargo build --release --quiet)
cp "$CARGO_TARGET_DIR/release/vsockhost" build/host/vsockhost
gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
  -o build/host/test_core tests/unit/test_core.c src/core/vs_core.c src/core/vs_proto.c
clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
  -o build/host/fuzz_rx tests/fuzz/fuzz_rx.c src/core/vs_core.c src/core/vs_proto.c
gcc -std=c11 -Wall -Wextra -Werror -O2 -o build/host/vsock-echo tools/vsock-echo.c
echo "host-build.sh: built vsockhost, test_core, fuzz_rx, vsock-echo in build/host"
