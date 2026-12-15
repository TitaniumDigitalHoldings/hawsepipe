# Video script: Hawsepipe, vsock for QNX OS 8.0 (recorded cut 2:33.5)

The recorded cut runs 2:33.5 (a 3 s title card, the 2:27 demo body and a 3.5 s end card), so cinematic opening and closing scenes can be added around it and the whole video still stays under three minutes. Times below count from the start of this cut. Every shot is a real terminal running real commands: the QNX VM is the **enforcing image** (`VM_SECPOL=secure`), booted with **no network card** (`scripts/vm.sh nonet`). The host shell and the QNX shell are typed by a player at human speed (no edits inside a shot). Every number spoken is in `results/` (table at the end).

**Layout:** "QNX" is a QNX shell reached over vsock (`vsockhost shell --cid 50`, root's `#` prompt). "Host" is bash on the Linux host in the repository (`host:hawsepipe#`), where `vm '...'` runs a command in the VM over vsock (`vsockhost run --cid 50`).

| Time | Shot | Screen | What happens | Narration |
|---|---|---|---|---|
| 0:00.0 to 0:03.0 | card | title | "Hawsepipe", "vsock for QNX OS 8.0: a VM and its host, no network" | |
| 0:03.0 to 0:26.0 | S1 | QNX, full | `uname -a` (QNX 8.0.0 x86_64); `ifconfig`: loopback only; `vsockctl`: guest CID 50, VERSION_1 and SEQPACKET | N1, N2 |
| 0:26.0 to 0:47.0 | S2 | Host, full | `vsockhost listen`: the VM's telemetry, live; what the VM buffered arrives first, then 100 samples a second; wake-up lateness of the QNX real-time thread; `gaps 0` | N3, N4 |
| 0:47.0 to 1:19.0 | S3 | Host dashboard left, host right | Right: `vm 'pidin -p vsockd'`, `vm --timeout 2 'slay -s KILL vsockd'` (no answer: the command killed the driver carrying it), the SLM log lines (`terminated by uncaught signal 9`, `Spawned process with pid ...`), the new PID. Left: the connection drops, comes back (`connections 2`), `resent duplicates dropped`, `gaps 0` | N5, N6, N7 |
| 1:19.0 to 1:39.0 | S4 | Host, full | `vm 'ls -l /system/bin/curl'` (the image's own binary, dated 2026-12-11); `vm 'LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -s http://10.0.2.2:8000/hello.txt'`: the file's text; the host's HTTP log: `CID 50 port ... "GET /hello.txt HTTP/1.1" 200` | N8, N9 |
| 1:39.0 to 2:00.0 | S5 | QNX, full | `id`: root; `vsock-echo client 2 5000 ...`: `Permission denied`; `vsock-echo server 6000`: `Permission denied`; `vsockd: refused pid ...: no vsock connect permission for port 5000` and `... listen permission for port 6000` | N10, N11 |
| 2:00.0 to 2:19.0 | S6 | Host, full | The round trips from `results/bench/idle.log` and `load.log` (vsock 95.3 us against TCP 104.3 us idle; 71.1 us against 84.9 us under load), then the same endpoint at the load's priority: 2833.6 us | N12, N13 |
| 2:19.0 to 2:30.0 | S7 | Host, full | `evidence.sh`: integration with no network card 21 passed; fault drills 13 passed; security policy 11 passed; unit tests 14 tests 153 checks; fuzzing 5127376 inputs, 0 crashes; vsock and TCP side by side | N14 |
| 2:30.0 to 2:33.5 | card | end | "Hawsepipe. Built on QNX." | N15 |

## Narration (15 lines, as recorded)

| Line | Plays | Text |
|---|---|---|
| N1 | 0:09.3 to 0:17.0 | A QNX virtual machine with no network card. No IP address, no network stack in the path. |
| N2 | 0:17.3 to 0:25.9 | Yet the host reaches it, over vsock: a socket between a VM and its host, carried by one virtio device. |
| N3 | 0:26.4 to 0:35.0 | QNX OS 8.0 has no vsock driver for KVM or QEMU guests. So we wrote one, as a QNX resource manager. |
| N4 | 0:35.4 to 0:46.5 | A real-time thread samples a hundred times a second, and streams every sample to the host, one message each. |
| N5 | 0:55.8 to 0:59.8 | Now kill the driver, while the data flows. |
| N6 | 1:00.8 to 1:07.8 | The telemetry reconnects, and resends what the host had not confirmed. |
| N7 | 1:08.8 to 1:18.5 | SLM has already started a new driver. Gaps: zero. Not one sample lost. |
| N8 | 1:19.8 to 1:28.0 | This is the QNX image's own curl, not rebuilt. Our library moves its connection onto vsock. |
| N9 | 1:29.9 to 1:36.0 | The file comes from the host. The VM still has no network. |
| N10 | 1:41.3 to 1:47.9 | Every listen and connect is checked against the QNX security policy, port by port. |
| N11 | 1:48.2 to 1:59.0 | Root's shell tries to pose as the telemetry program, then to open a port of its own. Both refused. |
| N12 | 2:02.2 to 2:10.4 | Against TCP on the same VM, vsock wins the median round trip: ninety-five microseconds against a hundred and four. |
| N13 | 2:10.7 to 2:19.0 | Under full CPU load, QNX priorities keep it at seventy-one microseconds. At the load's priority, it takes almost three milliseconds. |
| N14 | 2:20.0 to 2:29.9 | Twenty-one tests with no network, thirteen fault drills, over five million fuzz inputs, zero crashes. Every claim has its log. |
| N15 | 2:30.5 to 2:33.4 | Hawsepipe. Built on QNX. |

## Where each spoken number comes from

| Spoken | Value | Log |
|---|---|---|
| "a hundred times a second" | `-r 100` in the SLM component | `qnx/image/snippets/slm.hawsepipe` |
| "gaps: zero" | `gaps 0` on screen; also every drill | `results/drills/driver-kill.log`, `host-restart.log` |
| "ninety-five microseconds against a hundred and four" | vsock stream p50 95.3 us, TCP 104.3 us | `results/bench/idle.log` |
| "seventy-one microseconds" | vsock stream p50 71.1 us under load, endpoint at priority 30 | `results/bench/load.log` |
| "almost three milliseconds" | vsock stream p50 2833.6 us, endpoint at the load's priority | `results/bench/load-prio10.log` |
| "twenty-one tests with no network" | 21 passed, 0 failed | `results/integration-nonet.log` |
| "thirteen fault drills" | 3 + 5 + 3 + 2 checks passed | `results/drills/*.log` |
| "over five million fuzz inputs, zero crashes" | 5,127,376 inputs, exit status 0 | `results/fuzz/fuzz_rx.log` |

## What must be visible on screen

- QNX: `uname -a` with `QNX ... 8.0.0 ... x86_64` (S1), the `#` prompt of the QNX shell (S1, S5).
- No network: `ifconfig` with loopback only (S1).
- The driver restart: `terminated by uncaught signal 9` and `Spawned process with pid` from SLM, and a new PID (S3).
- The refusals: `Permission denied` twice and vsockd's two `refused` lines (S5).
- No logos, no third-party marks, no music without a license, no personal names, no notifications.
