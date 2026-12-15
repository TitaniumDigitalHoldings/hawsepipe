# SPDX-License-Identifier: Apache-2.0
# Sourced by the other scripts (Git Bash on Windows, where the QNX SDP 8.0 is
# installed). QNX_SDP points at the SDP's folder; by default qnx800 in the
# user's home folder, where QNX's installer puts it.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
QNX_HOST="$(cygpath -am "$QNX_SDP/host/win64/x86_64")"
QNX_TARGET="$(cygpath -am "$QNX_SDP/target/qnx")"
QNX_CONFIGURATION_EXCLUSIVE="$(cygpath -am "$HOME/.qnx")"
QNX_CONFIGURATION="$QNX_CONFIGURATION_EXCLUSIVE"
# The SDP's bin folder goes last: it carries its own mkdir, rm and sed,
# which must not shadow Git Bash's.
PATH="$PATH:$(cygpath -au "$QNX_HOST")/usr/bin:$(cygpath -au "$QNX_SDP")/host/common/bin"
export ROOT QNX_SDP QNX_HOST QNX_TARGET QNX_CONFIGURATION QNX_CONFIGURATION_EXCLUSIVE PATH
export MSYS_NO_PATHCONV=1

OUT="$ROOT/build/qnx"
DISTRO=Ubuntu-24.04
# This entry's VM: its own CID, address and MAC, apart from the other rooms'
# (192.168.122.20, .30 and .40).
VM_CID=50
VM_IP=192.168.122.50
VM_MAC=52:54:00:76:73:50
export OUT DISTRO VM_CID VM_IP VM_MAC

wsl_root() {
  wsl.exe -d "$DISTRO" -u root -- bash -c "$1"
}

# A Windows path as WSL sees it.
wslpath_of() {
  printf '/mnt/c%s' "$(cygpath -au "$1" | sed 's#^/c##')"
}
