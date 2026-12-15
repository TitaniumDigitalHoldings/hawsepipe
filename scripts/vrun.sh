#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Runs a shell command in the QNX VM over vsock alone (no network needed),
# through vsock-agent and the host tool. From Git Bash:
#   scripts/vrun.sh 'uname -a; vsockctl'
# Exit status is the command's.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
printf '%s' "$*" | wsl.exe -d "$DISTRO" -u root -- "$(wslpath_of "$ROOT")/build/host/vsockhost" run --cid "$VM_CID" -
