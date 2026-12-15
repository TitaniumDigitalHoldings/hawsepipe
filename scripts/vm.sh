#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Builds, boots and stops this entry's QNX OS 8.0 x86_64 VM (QEMU 8.2 under
# KVM in WSL Ubuntu-24.04) with a virtio-vsock device, guest CID 50.
#
#   scripts/vm.sh image    build the image (mkqnximage, Windows side): SLM
#                          starts vsockd, vsock-agent, vsock-bench and
#                          vsock-telemetry at boot
#   scripts/vm.sh run      boot with a network card too (address .50), for
#                          ssh and for the TCP comparison
#   scripts/vm.sh nonet    boot with NO network card at all (QEMU -nic none):
#                          vsock is the only way in or out
#   scripts/vm.sh stop     stop this VM only (found by its vsock CID)
#   scripts/vm.sh status
# QEMU stays in the foreground: start run/nonet as a background task (WSL
# stops the distribution about a minute after its last wsl.exe session ends).
#
# VM_SECPOL=secure builds and boots a second image, build/vm-secure, that
# enforces qnx/image/hawsepipe.secpol, with vsockd's per-port checks on (-p).
# VM_SECPOL=develop builds it with QNX's policy generator running instead.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

VM_SECPOL="${VM_SECPOL:-no}"
case "$VM_SECPOL" in
  no) VM="$ROOT/build/vm"; POLICY_OPTS="--secpol=no" ;;
  develop) VM="$ROOT/build/vm-secure"; POLICY_OPTS="--secpol=develop --policy=none" ;;
  secure) VM="$ROOT/build/vm-secure"; POLICY_OPTS="--secpol=secure --policy=hawsepipe.secpol" ;;
  *) echo "vm.sh: VM_SECPOL must be no, develop or secure" >&2; exit 2 ;;
esac
WSL_VM="$(wslpath_of "$VM")"
WSL_KEY=/root/.ssh/qnx_vm_ed25519
VM_RAM="${VM_RAM:-2G}"

die() { echo "vm.sh: $*" >&2; exit 1; }

qemu_pid() {
  # "[q]emu" keeps the pattern from matching the shell running pgrep.
  wsl_root "pgrep -f '[q]emu-system-x86_64 .*guest-cid=$VM_CID' || true" | tr -d '\r'
}

cmd_image() {
  [ -z "$(qemu_pid)" ] || die "the VM is running; stop it first"
  mkdir -p "$VM/local/misc_files"
  wsl_root "cat $WSL_KEY.pub" >"$VM/ssh-ident.pub"
  # mkqnximage cannot run ssh-keygen with the Windows-hosted SDP: make the
  # VM's ssh host keys here, once.
  for t in rsa ed25519; do
    [ -f "$VM/local/misc_files/ssh_host_${t}_key" ] ||
      ssh-keygen -q -t "$t" -N '' -C '' -f "$VM/local/misc_files/ssh_host_${t}_key"
  done
  if [ "$VM_SECPOL" = secure ]; then
    cp "$ROOT/qnx/image/hawsepipe.secpol" "$VM/hawsepipe.secpol"
  fi
  rm -rf "$VM/output" "$VM/local/options"
  cat >"$VM/make-image.bat" <<EOF
@echo off
call $(cygpath -aw "$QNX_SDP")\\qnxsdp-env.bat >nul
cd /d $(cygpath -aw "$VM")
mkqnximage --noprompt --force --type=qemu --arch=x86_64 --cpu=4 --ram=$VM_RAM --hostname=qnxvm-v --ip=$VM_IP --ssh-ident=ssh-ident.pub --data-size=256 --valgrind=no --sanitizers=yes --slm=yes $POLICY_OPTS --extra-dirs=../../qnx/image
EOF
  cmd.exe /c "$(cygpath -aw "$VM/make-image.bat")" >"$VM/make-image.log" 2>&1 ||
    { tail -20 "$VM/make-image.log"; die "mkqnximage failed, see $VM/make-image.log"; }
  [ -f "$VM/output/ifs.bin" ] && [ -f "$VM/output/disk-qemu.vmdk" ] || die "image files missing"
  echo "vm.sh: image ready in $VM/output"
}

boot() {
  local net="$1" mac
  [ -f "$VM/output/ifs.bin" ] || die "no image; run: scripts/vm.sh image"
  [ -z "$(qemu_pid)" ] || die "this VM is already running"
  if [ "$net" = net ]; then
    mac="$(sed -n "s/^OPT_MACADDR='\(.*\)'\$/\1/p" "$VM/local/options")"
    [ -n "$mac" ] || die "no OPT_MACADDR in $VM/local/options"
    NETOPTS="-netdev bridge,br=virbr0,id=net0 -device virtio-net-pci,netdev=net0,mac=$mac"
    NETUP="ip link show virbr0 >/dev/null 2>&1 || virsh -c qemu:///system net-start default"
  else
    NETOPTS="-nic none"
    NETUP="true"
  fi
  wsl_root "set -e
modprobe vhost_vsock
cd '$WSL_VM'
$NETUP
exec qemu-system-x86_64 -enable-kvm -cpu host,host-phys-bits-limit=39 -smp 4 -m $VM_RAM \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  $NETOPTS \
  -device vhost-vsock-pci,guest-cid=$VM_CID \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -display none -monitor none \
  -serial file:output/console.log"
}

cmd_stop() {
  local pid
  pid="$(qemu_pid)"
  if [ -n "$pid" ]; then
    wsl_root "kill $pid"
    echo "vm.sh: stopped QEMU pid $pid"
  else
    echo "vm.sh: not running"
  fi
}

cmd_status() {
  local pid
  pid="$(qemu_pid)"
  if [ -n "$pid" ]; then echo "vm.sh: running, QEMU pid $pid"; else echo "vm.sh: not running"; fi
}

case "${1:-}" in
  image) cmd_image ;;
  run) boot net ;;
  nonet) boot nonet ;;
  stop) cmd_stop ;;
  status) cmd_status ;;
  *) die "usage: scripts/vm.sh image|run|nonet|stop|status" ;;
esac
