#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Reaches the VM over ssh when it was booted with a network card (scripts/vm.sh
# run). Over vsock alone, use the host tool instead (host/, "harbor run").
#   scripts/target.sh run 'COMMAND'
#   scripts/target.sh push DEST FILE...
#   scripts/target.sh wait
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

SSH_OPTS="-i /root/.ssh/qnx_vm_ed25519 -o UserKnownHostsFile=/root/.ssh/known_hosts_qnxvm_v -o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=5 -o LogLevel=ERROR"

case "${1:-}" in
  run)
    shift
    printf '%s\n' "$*" | wsl.exe -d "$DISTRO" -u root -- ssh $SSH_OPTS "root@$VM_IP" sh
    ;;
  push)
    shift
    dest="$1"
    shift
    files=()
    for f in "$@"; do files+=("$(wslpath_of "$f")"); done
    wsl.exe -d "$DISTRO" -u root -- scp -q $SSH_OPTS "${files[@]}" "root@$VM_IP:$dest"
    ;;
  wait)
    for i in $(seq 1 60); do
      if wsl.exe -d "$DISTRO" -u root -- ssh $SSH_OPTS "root@$VM_IP" true 2>/dev/null; then
        echo "target.sh: ssh answers on $VM_IP"
        exit 0
      fi
      sleep 2
    done
    echo "target.sh: ssh did not answer" >&2
    exit 1
    ;;
  *)
    echo "usage: scripts/target.sh run 'COMMAND' | push DEST FILE... | wait" >&2
    exit 2
    ;;
esac
