# SPDX-License-Identifier: Apache-2.0
# Helpers for the test and drill scripts (sourced after env.sh).

PASS=0
FAIL=0
LOGFILE=""

start_log() {
  LOGFILE="$1"
  mkdir -p "$ROOT/build/scratch"
  {
    echo "# $2"
    echo "# date: $(date -u +%Y-%m-%dT%H:%M:%SZ)   commit: $(git -C "$(cygpath -m "$ROOT")" rev-parse --short HEAD)$(git -C "$(cygpath -m "$ROOT")" diff --quiet || echo '+changes')"
    echo "# host: $(wsl_root 'uname -sr' | tr -d '\r'), QEMU $(wsl_root 'qemu-system-x86_64 --version | head -1 | sed "s/.*version //"' | tr -d '\r'), vhost-vsock-pci guest CID $VM_CID"
  } >"$LOGFILE"
  cat "$LOGFILE"
}

say() {
  echo "$*" | tee -a "$LOGFILE"
}

step() {
  say ""
  say "== $*"
}

show() {
  printf '%s\n' "$1" | sed 's/^/    /' | tee -a "$LOGFILE"
}

expect() {
  if printf '%s\n' "$1" | grep -Eq -- "$2"; then
    PASS=$((PASS + 1))
    say "ok    $3"
  else
    FAIL=$((FAIL + 1))
    say "FAIL  $3"
  fi
}

expect_not() {
  if printf '%s\n' "$1" | grep -Eq -- "$2"; then
    FAIL=$((FAIL + 1))
    say "FAIL  $3"
  else
    PASS=$((PASS + 1))
    say "ok    $3"
  fi
}

finish_log() {
  say ""
  say "$PASS passed, $FAIL failed"
  [ "$FAIL" -eq 0 ]
}

# A command in the VM, over vsock (vsock-agent).
vrun() {
  printf '%s' "$*" | wsl.exe -d "$DISTRO" -u root -- "$(wslpath_of "$ROOT")/build/host/vsockhost" run --cid "$VM_CID" - 2>&1 | tr -d '\r'
}

# A command on the Linux host (WSL), from the repository folder.
host() {
  wsl.exe -d "$DISTRO" -u root -- bash -c "cd '$(wslpath_of "$ROOT")' && $*" 2>&1 | tr -d '\r'
}

# A host command in the background, stopped after SECONDS at the latest.
host_bg() {
  local name="$1" secs="$2"
  shift 2
  wsl.exe -d "$DISTRO" -u root -- bash -c "cd '$(wslpath_of "$ROOT")' && exec timeout $secs $*" \
    >"$ROOT/build/scratch/bg-$name.out" 2>&1 &
  echo $! >"$ROOT/build/scratch/bg-$name.pid"
  printf "%s" "$*" >"$ROOT/build/scratch/bg-$name.cmd"
}

host_bg_log() {
  tr -d '\r' <"$ROOT/build/scratch/bg-$1.out"
}

host_bg_stop() {
  local pid
  # stop the Linux process itself (its command line was saved), then the wsl.exe wrapper
  wsl_root "pkill -f -- \"\$(cat '$(wslpath_of "$ROOT")/build/scratch/bg-$1.cmd')\" >/dev/null 2>&1; true" >/dev/null 2>&1
  pid="$(cat "$ROOT/build/scratch/bg-$1.pid" 2>/dev/null || true)"
  [ -n "$pid" ] && kill "$pid" 2>/dev/null
  wait "$pid" 2>/dev/null || true
}
