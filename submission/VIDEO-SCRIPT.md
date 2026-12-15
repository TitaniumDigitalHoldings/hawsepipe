# Video script: vsock for QNX OS 8.0 (demo cut 2:32)

The demo cut runs 2:32, so cinematic opening and closing scenes can be added around it and the whole video still stays under three minutes. Every shot is a real terminal running real commands: the QNX VM is the **enforcing image** (`VM_SECPOL=secure`), booted with **no network card** (`scripts/vm.sh nonet`). The host shell and the QNX shell are typed by a player at human speed (no edits inside a shot). Every number spoken is in `results/` (table at the end).

**Layout:** "QNX" is a QNX shell reached over vsock (`vsockhost shell --cid 50`, root's `#` prompt). "Host" is bash on the Linux host in the repository (`host:hawsepipe#`), where `vm '...'` runs a command in the VM over vsock (`vsockhost run --cid 50`).

| Time | Shot | Screen | What happens | Narration |
|---|---|---|---|---|
| 0:00 to 0:04 | card | title | "vsock for QNX OS 8.0. A VM and its host, no network." | |
| 0:04 to 0:23 | S1 | QNX, full | `uname -a` (QNX 8.0.0 x86_64); `ifconfig`: loopback only; `vsockctl`: guest CID 50, VERSION_1 and SEQPACKET | N1, N2 |
| 0:23 to 0:44 | S2 | Host, full | `vsockhost listen`: the VM's telemetry, live; what the VM buffered arrives first, then 100 samples a second; wake-up lateness of the QNX real-time thread; `gaps 0` | N3, N4 |
| 0:44 to 1:14 | S3 | Host dashboard left, host right | Right: `vm 'pidin -p vsockd'`, `vm --timeout 2 'slay -s KILL vsockd'` (no answer: the command killed the driver carrying it), the SLM log lines (`terminated by uncaught signal 9`, `Spawned process with pid ...`), the new PID. Left: the connection drops, comes back (`connections 2`), `resent duplicates dropped`, `gaps 0` | N5, N6, N7 |
| 1:14 to 1:33 | S4 | Host, full | `vm 'LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -s http://10.0.2.2:8000/hello.txt'`: the file's text; the host's HTTP log: `CID 50 port ... "GET /hello.txt HTTP/1.1" 200` | N8, N9 |
| 1:33 to 1:55 | S5 | QNX, full | `id`: root; `vsock-echo client 2 5000 ...`: `Permission denied`; `vsock-echo server 6000`: `Permission denied`; `vsockd: refused pid ...: no vsock connect permission for port 5000` and `... listen permission for port 6000` | N10, N11 |
| 1:55 to 2:15 | S6 | Host, full | The round trips from `results/bench/idle.log` and `load.log` (vsock 95.3 us against TCP 104.3 us idle; 71.1 us against 84.9 us under load), then the same endpoint at the load's priority: 2833.6 us | N12, N13 |
| 2:15 to 2:27 | S7 | Host, full | `evidence.sh`: integration with no network card 21 passed; fault drills 13 passed; security policy 11 passed; unit tests 14 tests 153 checks; fuzzing 5127376 inputs, 0 crashes; vsock and TCP side by side | N14 |
| 2:27 to 2:32 | card | end | "Hawsepipe. Built on QNX." | N15 |

## Narration (15 lines)

| Line | Shot | Text |
|---|---|---|
| N1 | S1 | A QNX virtual machine with no network card. No IP address, no network stack in the path. |
| N2 | S1 | Yet the host reaches it, over vsock: a socket between a VM and its host, carried by one virtio device. |
| N3 | S2 | QNX OS 8.0 has no vsock driver for KVM or QEMU guests. So we wrote one, as a QNX resource manager. |
| N4 | S2 | A real-time thread samples a hundred times a second, and streams every sample to the host, one message each. |
| N5 | S3 | Now kill the driver, while the data flows. |
| N6 | S3 | SLM starts a new one in milliseconds. The telemetry reconnects, and resends what the host had not confirmed. |
| N7 | S3 | Gaps: zero. Not one sample lost. |
| N8 | S4 | This is the QNX image's own curl, not rebuilt. Our library moves its connection onto vsock. |
| N9 | S4 | The file comes from the host. The VM still has no network. |
| N10 | S5 | Every listen and connect is checked against the QNX security policy, port by port. |
| N11 | S5 | Root's shell tries to pose as the telemetry program, then to open a port of its own. Both refused. |
| N12 | S6 | Against TCP on the same VM, vsock wins the median round trip, ninety-five microseconds, and moves over twelve hundred megabytes a second. |
| N13 | S6 | Under full CPU load, QNX priorities keep it at seventy-one microseconds. |
| N14 | S7 | Twenty-one tests with no network, thirteen fault drills, over five million fuzz inputs, zero crashes. Every claim has its log. |
| N15 | end card | Hawsepipe. Built on QNX. |

## Where each spoken number comes from

| Spoken | Value | Log |
|---|---|---|
| "a hundred times a second" | `-r 100` in the SLM component | `qnx/image/snippets/slm.hawsepipe` |
| "gaps: zero" | `gaps 0` on screen; also every drill | `results/drills/driver-kill.log`, `host-restart.log` |
| "ninety-five microseconds" | vsock stream p50 95.3 us (TCP 104.3 us) | `results/bench/idle.log` |
| "over twelve hundred megabytes a second" | 1221.9 MiB/s host to guest, 1285.7 MiB/s guest to host | `results/bench/idle.log` |
| "seventy-one microseconds" | vsock stream p50 71.1 us under load, endpoint at priority 30 | `results/bench/load.log` |
| "twenty-one tests with no network" | 21 passed, 0 failed | `results/integration-nonet.log` |
| "thirteen fault drills" | 3 + 5 + 3 + 2 checks passed | `results/drills/*.log` |
| "over five million fuzz inputs, zero crashes" | 5,127,376 inputs, exit status 0 | `results/fuzz/fuzz_rx.log` |

## What must be visible on screen

- QNX: `uname -a` with `QNX ... 8.0.0 ... x86_64` (S1), the `#` prompt of the QNX shell (S1, S5).
- No network: `ifconfig` with loopback only (S1).
- The driver restart: `terminated by uncaught signal 9` and `Spawned process with pid` from SLM, and a new PID (S3).
- The refusals: `Permission denied` twice and vsockd's two `refused` lines (S5).
- No logos, no third-party marks, no music without a license, no personal names, no notifications.
