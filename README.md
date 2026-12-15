# Hawsepipe: vsock for QNX OS 8.0

**Quick Start Guide (PDF):** [docs/QUICK-START-GUIDE.pdf](docs/QUICK-START-GUIDE.pdf), set up and run the demo on QNX OS 8.0, step by step.

**A virtio-vsock driver for QNX OS 8.0 guests.** A QNX virtual machine on KVM or QEMU talks to its host over `socket(AF_VSOCK, ...)`, with no network card, no IP address and no network stack in the path. It ships as a QNX resource manager (`vsockd`), a socket library that gives programs `AF_VSOCK` (`libvsock`), an agent, a telemetry demo, and a host tool, all run under SLM and confined, port by port, by a QNX security policy.

*A hawsepipe is the one sealed passage through a ship's hull: the anchor chain goes through it, the sea does not.*

AI disclosure: built with an AI-native process in which every change is reviewed and tested against real use.

## The problem

Cars, robots and industrial machines are consolidating their computers. One board now runs several virtual machines: a QNX guest for the safety and real-time functions, a Linux or Android guest for everything else. They have to talk, and today the usual way is to give the QNX guest an emulated network card and an IP stack: bridges, addresses, DHCP, firewall rules, and a TCP/IP attack surface inside the very VM that should be the smallest and the most trusted. A serial line is the other choice, and it is slow and has one channel.

Every major hypervisor (KVM, QEMU, Firecracker, cloud and enclave platforms) offers a standard device for exactly this job: **virtio-vsock**, a socket between a VM and its host addressed by a context ID and a port, with no network involved. QNX's own hypervisor has a vsock driver for its guests (`io-vsock`, documented for QNX Hypervisor 7.1), but **QNX SDP 8.0 has none for a QNX guest on KVM or QEMU**: we searched the SDP's target tree; its headers have no `AF_VSOCK` and no driver or library mentions vsock (the only hits are the virtio device-name table in the network driver, a packet-capture constant, and the BSD socket vnode type).

So a QNX 8.0 guest on the hypervisors most of the industry uses cannot use the channel they were built to offer. This project fills that gap.

## What you get

| Part | Runs on | What it is | Source |
|---|---|---|---|
| `vsockd` | QNX OS 8.0 | The driver: a resource manager that owns the virtio-vsock PCI device and serves `/dev/vsock` | [`src/qnx/vsockd.c`](src/qnx/vsockd.c), [`src/qnx/virtio_pci.c`](src/qnx/virtio_pci.c) |
| protocol engine | QNX and Linux | Connections, ports, credit-based flow control, shutdown, reset, timeouts; portable C, unit-tested and fuzzed on the build host | [`src/core/vs_core.c`](src/core/vs_core.c), [`src/core/vs_proto.c`](src/core/vs_proto.c) |
| `libvsock` | QNX OS 8.0 | `socket(AF_VSOCK, SOCK_STREAM or SOCK_SEQPACKET)`, `bind`, `connect`, `listen`, `accept`, `send`, `recv`, `sendmsg`, `recvmsg`, names and options; link it, or `LD_PRELOAD` it into unmodified binaries | [`src/lib/libvsock.c`](src/lib/libvsock.c), [`include/vsock/vm_sockets.h`](include/vsock/vm_sockets.h) |
| `vsock-telemetry` | QNX OS 8.0 | The demo: a 100 Hz real-time sampler streaming to the host over SEQPACKET, losing nothing across restarts | [`tools/vsock-telemetry.c`](tools/vsock-telemetry.c) |
| `vsock-agent` | QNX OS 8.0 | Commands, files and a shell for the host, over one vsock port | [`tools/vsock-agent.c`](tools/vsock-agent.c) |
| `vsock-bench`, `vsockctl`, `vsock-echo` | QNX OS 8.0 | Benchmark server, driver counters, and a plain Linux vsock program that builds unchanged for QNX | [`tools/`](tools) |
| `vsockhost` | Linux host | Telemetry receiver with live view, agent client, benchmarks against TCP; Rust, standard library only | [`host/src/main.rs`](host/src/main.rs) |
| image recipe | QNX OS 8.0 | `mkqnximage` snippets: SLM starts everything at boot, each program under its own security type | [`qnx/image/snippets/`](qnx/image/snippets), [`qnx/image/hawsepipe.secpol`](qnx/image/hawsepipe.secpol) |

## What it does, and the log that proves each claim

Every line links to a log in [`results/`](results), written by a script in [`scripts/`](scripts) on QNX OS 8.0 x86_64 in QEMU 8.2 with KVM.

| Claim | Evidence |
|---|---|
| The VM boots with **no network card at all** (QEMU `-nic none`); `ifconfig` shows only loopback; the whole integration suite still passes, over vsock alone: **21 of 21** | [`results/integration-nonet.log`](results/integration-nonet.log) |
| Stream and SEQPACKET connections both ways (QNX to host, host to QNX), 256 MiB bulk transfers counted byte for byte, 3 MB files in and out identical | same log, steps 4 to 7 and 10 |
| **Source compatibility**: `tools/vsock-echo.c`, an ordinary Linux vsock program, builds unchanged for QNX (`-Iinclude/compat -lvsock`) and the two builds talk to each other in both directions | same log, steps 4 and 5 |
| **An unmodified QNX binary on vsock**: the stock `/system/bin/curl` of the QNX image downloads a file from an HTTP server on the host's vsock port 8000, through `LD_PRELOAD=libvsock.so` and an address mapping; the host logs the request from CID 50 | same log, step 9 |
| The same curl step from a fresh clone of this repository, with the served file tracked in `tests/integration/www/` | [`results/curl-check-fresh-clone.log`](results/curl-check-fresh-clone.log) |
| Error paths: refused connections (ECONNREFUSED; RST to the host), SEQPACKET to a STREAM port refused, `EADDRINUSE`, and a signal interrupting a blocked `accept()` through the resource manager's unblock handler | same log, step 8 |
| **vsock beats TCP over virtio-net** on the same VM: 64-byte round trips p50 **95 us** against 104 us; bulk **1222 / 1286 MiB/s** (host to guest / guest to host) against 954 / 926 MiB/s | [`results/bench/idle.log`](results/bench/idle.log) |
| **Bounded tail under load**: with all 4 CPUs busy (4 round-robin threads at priority 10), the QNX endpoint at priority 30 answers in **71 us** p50, **327 us** p99.9 over vsock (TCP: 85 us, 549 us); the same endpoint at the load's priority: **2834 us** p50, **8042 us** p99.9 | [`results/bench/load.log`](results/bench/load.log), [`results/bench/load-prio10.log`](results/bench/load-prio10.log) |
| **Kill the driver** (`slay -s KILL vsockd`) while telemetry flows: SLM starts a new `vsockd` 18 ms later; the agent and the telemetry reconnect by themselves; **0 samples lost**, the duplicates resent after the reconnect dropped | [`results/drills/driver-kill.log`](results/drills/driver-kill.log) |
| **Restart the host side** while telemetry flows: the VM buffers, then resends from the first unacknowledged sample; the stored sequence is unbroken | [`results/drills/host-restart.log`](results/drills/host-restart.log) |
| **Fill the credit window**: the host stops reading; the VM's sender blocks in `send()` (REPLY-blocked on `vsockd`, no error, no busy loop) and catches up when the host resumes; 0 samples lost | [`results/drills/credit-window.log`](results/drills/credit-window.log) |
| A bulk stream whose host end dies mid-transfer: the blocked QNX writer gets EPIPE at once, and a new transfer works right away | [`results/drills/stream-reset.log`](results/drills/stream-reset.log) |
| **Per-port access control in the QNX security policy**: on the enforcing image, only `telemetry_t` may connect to the host's port 5000 and only `vsock_agent_t` may listen on 5001; root's commands that try either are refused with EACCES; `vsockd` logs and counts each refusal | [`results/secpol/enforce.log`](results/secpol/enforce.log), the policy [`qnx/image/hawsepipe.secpol`](qnx/image/hawsepipe.secpol) |
| QNX's `secpolgenerate` recorded those per-port rules itself, because `vsockd` asks the policy about every listen and connect | [`results/secpol/generated.txt`](results/secpol/generated.txt), [`results/secpol/generate.log`](results/secpol/generate.log) |
| Protocol engine unit tests: **14 tests, 153 checks**, on the host under AddressSanitizer and UBSan and on the QNX target | [`tests/unit/test_core.c`](tests/unit/test_core.c); target run in [`results/integration-nonet.log`](results/integration-nonet.log) step 3 |
| **Fuzzing** the header parser, the credit arithmetic and the whole engine fed with hostile packets: **5,127,376 inputs in 15 minutes, 0 crashes, 0 leaks, 0 sanitizer reports**; corpus of 985 inputs kept | [`results/fuzz/fuzz_rx.log`](results/fuzz/fuzz_rx.log), [`results/fuzz/corpus/`](results/fuzz/corpus), [`tests/fuzz/fuzz_rx.c`](tests/fuzz/fuzz_rx.c) |
| The same suite with a network card present: 20 of 20 | [`results/integration-net.log`](results/integration-net.log) |

All numbers come from QEMU with KVM inside WSL 2 on a Windows laptop, which is nested virtualization: absolute latencies on a bare-metal KVM host would be lower. The comparison with TCP is like for like: same VM, same protocol, same message sizes, same QNX endpoint.

## Best use of QNX-specific technologies

| QNX technology | How the driver uses it | Where |
|---|---|---|
| **Resource manager** | `/dev/vsock` is the driver: each open is one socket; `read`, `write`, `poll`, `select`, `fcntl` and `close` work on it directly | `src/qnx/vsockd.c` (`io_read`, `io_write`, `io_notify`, `io_close_ocb`) |
| **Native message passing, deferred replies** | A call that must wait (read with no data, write with no credit, connect, accept) is not answered: the handler keeps the receive ID and replies when the packet that completes it arrives. The client is REPLY-blocked and costs nothing; Ctrl-C reaches the unblock handler (EINTR) | `src/qnx/vsockd.c` (`attempt`, `retry`, `io_unblock`) |
| **Custom devctl and `_IO_MSG` messages** | `bind`, `connect`, `listen`, `accept`, names and options are devctls; `sendmsg`/`recvmsg` with flags (`MSG_PEEK`, `MSG_TRUNC`, `MSG_EOR`) are `_IO_MSG` messages sent with `MsgSendv` on the file descriptor; Linux's `IOCTL_VM_SOCKETS_GET_LOCAL_CID` maps straight onto devctl | `include/vsock/vm_sockets.h`, `src/lib/libvsock.c` |
| **Interrupts as pulses** | `InterruptAttachEvent` delivers the MSI-X interrupt as a pulse to the resource manager's own channel, next to client messages: one thread, no locks | `src/qnx/vsockd.c` (`irq_pulse`) |
| **Priorities and priority inheritance** | Messages are handled at the priority of the client that sent them; the interrupt pulse has its own priority (`-i`, default 21). The measured effect: 71 us against 2834 us p50 under load | `results/bench/load.log`, `load-prio10.log` |
| **PCI server (libpci)** | Device discovery, BARs, capabilities, MSI-X (`cap_msix`) with INTx as the fallback | `src/qnx/virtio_pci.c` |
| **Security policy, custom permission class** | `secpol_get_permission("vsock", "listen"/"connect")` and `secpol_check_permission` with one object type per port (`vsock_port_<N>_t`); `secpol_resmgr_attach` for `/dev/vsock`; `vsockd_t` may map only its own device registers and attach only its own interrupt | `src/qnx/vsockd.c` (`port_allowed`), `qnx/image/hawsepipe.secpol` |
| **SLM** | Starts `vsockd`, the agent, the benchmark server and the telemetry at boot, each as its own type and user; restarts the driver if it dies, while the others reconnect by themselves | `qnx/image/snippets/slm.hawsepipe` |
| **mkqnximage** | Two images from one recipe: the open development image and the enforcing one | `scripts/vm.sh`, `qnx/image/snippets/` |
| **Real-time periodic thread** | The telemetry sampler runs at `SCHED_FIFO` priority 40 on absolute `clock_nanosleep` deadlines and reports how late each wake-up was | `tools/vsock-telemetry.c` |
| **Physically contiguous DMA memory** | Virtqueues and buffers from `mmap(MAP_PHYS | MAP_ANON)` and `mem_offset64` | `src/qnx/virtio_pci.c` (`dma_alloc`) |

## Build and run

**Tested with:** QNX OS 8.0 (QNX SDP 8.0, kernel 8.0.0 build 2026/10/30) on **x86_64 in QEMU 8.2.2 with KVM**, under WSL 2 Ubuntu 24.04 (Linux 6.6) on Windows 11. **Toolchain:** `qcc -Vgcc_ntox86_64` (GCC 12.2.0) from QNX SDP 8.0 for everything that runs on QNX; Rust stable (standard library only) and GCC 13 or Clang 18 on the Linux host. **Host device:** QEMU's `vhost-vsock-pci`, which needs the `vhost_vsock` kernel module (`modprobe vhost_vsock`; WSL 2's kernel has it).

```sh
# QNX side (Git Bash on Windows, where the SDP is installed; QNX_SDP defaults to ~/qnx800)
scripts/build.sh                 # vsockd, libvsock.so/.a, tools, unit tests: build/qnx/
scripts/vm.sh image              # mkqnximage: SLM starts vsockd and the programs at boot
scripts/vm.sh nonet              # boot with NO network card (keep it running)

# Host side (in WSL / Linux)
bash scripts/host-build.sh       # vsockhost, unit tests, fuzzer, the Linux vsock-echo
build/host/vsockhost wait --cid 50
build/host/vsockhost run --cid 50 'uname -a; ifconfig; vsockctl'
build/host/vsockhost listen      # the VM's telemetry, live
build/host/vsockhost shell --cid 50   # a QNX shell, over vsock

# Checks (from Git Bash; each writes its log in results/)
scripts/test-integration.sh      # 21 steps, over vsock only
scripts/drills.sh                # four fault drills while traffic flows
scripts/vm.sh run                # boot WITH a network card instead (another terminal), then:
scripts/bench.sh                 # vsock against TCP
VM_SECPOL=develop scripts/vm.sh image ... scripts/secpol.sh generate
VM_SECPOL=secure  scripts/vm.sh image ... scripts/secpol.sh enforce
FUZZ_SECONDS=900 bash scripts/fuzz.sh            # in WSL
```

The VM's QEMU line is in `scripts/vm.sh`: `-device vhost-vsock-pci,guest-cid=50` and either a virtio-net card or `-nic none`. To use the driver in your own image: put `vsockd` and `libvsock.so` in it, start `vsockd` (from SLM, as here, or a startup script), and add the `vhost-vsock-pci` device to QEMU. Programs link `-lvsock` before `-lsocket`, or run with `LD_PRELOAD=/system/lib/libvsock.so`.

## How it works

```
  QNX OS 8.0 guest                                         Linux host
 +------------------------------------------------+       +---------------------------+
 | vsock-telemetry  vsock-agent  curl (unmodified) |       | vsockhost listen / run    |
 |        |  socket(AF_VSOCK) via libvsock          |       | python, socat, any        |
 |        v  devctl, _IO_MSG, read, write           |       | AF_VSOCK program          |
 |   /dev/vsock  <-- QNX messages -->  vsockd        |       +-------------^-------------+
 |   (resource manager: one socket per open,        |                     |
 |    deferred replies, notify for poll)            |                vhost_vsock
 |        |  vs_core: ports, connections, credit     |                     |
 |        |  virtio_pci: split virtqueues rx/tx/event|     QEMU vhost-vsock-pci
 |        +------ MSI-X pulse / notify --------------+-----> (CID 50)
 +------------------------------------------------+
```

Design choices, and why:

- **A resource manager, not an io-sock module.** io-sock in QNX OS 8.0 has no `AF_VSOCK` family, and its documented extension points are network drivers and modules, not new socket families; we found no supported way to add one. A resource manager is the QNX way to put a service in the pathname space: `/dev/vsock` gets QNX permissions, security-policy mount rules, SLM supervision, and `pidin` visibility for free, and a crash restarts the driver without touching the network stack. `libvsock` then gives programs the socket calls.
- **One thread, interrupts as pulses.** The device interrupt and every client message arrive on the same channel, so the protocol engine never runs concurrently with itself and needs no locks; priority inheritance still serves a real-time client first.
- **Deferred replies instead of polling.** A blocked reader is a remembered receive ID, not a sleeping thread inside the driver. This is how `accept()`, `connect()` and a writer waiting for credit cost nothing while they wait.
- **A portable engine.** All protocol rules live in `src/core/` with no QNX calls, so the same code runs back to back on a Linux host in the unit tests (two engines through an in-memory transport) and under libFuzzer with AddressSanitizer.
- **MSI-X, few notifications.** One MSI-X vector for all queues (no status-register read on each interrupt), transmit completions collected lazily, notifications skipped while the device says it is polling, and credit updates only when the peer's view of the buffer gets tight. In request/response traffic every answer carries the credit anyway. These changes took the 64-byte round trip from 189 us to 95 us p50 and bulk transfers from about 700 to over 1200 MiB/s ([`results/bench/before-msix-idle.log`](results/bench/before-msix-idle.log) against [`results/bench/idle.log`](results/bench/idle.log)).
- **accept() as two steps.** A devctl cannot create a file descriptor in the caller, so `accept` returns a one-time token bound to the caller's process ID, and `libvsock` opens `/dev/vsock` again and adopts the connection with it; an unclaimed connection is reset after 5 s.
- **Telemetry that survives restarts at the application level.** vsock, like TCP, loses what is in flight when a connection resets. The demo program therefore keeps every sample until the host acknowledges it, resends from the first unacknowledged one after a reconnect, and the host drops duplicates by sequence number.

## What each socket type guarantees

- **SOCK_STREAM**: in order, no loss, no duplicates, for the life of the connection; flow-controlled by credit, so a fast sender blocks instead of overrunning the receiver. When a connection resets (peer gone, driver restarted, transport reset event), data in flight is lost and both ends get an error (ECONNRESET or EPIPE). Reconnecting is the program's job.
- **SOCK_SEQPACKET**: the same, plus message boundaries: a reader gets one whole message per call, never half of one; a message longer than the reader's buffer is cut and flagged `MSG_TRUNC`; `MSG_EOR` passes through. Messages are limited to 64 KiB.
- **Across restarts**: nothing below the application keeps data. The zero-loss results above come from the telemetry program's own acknowledgements, as described.
- **Host side**: a Linux program that only reads learns that the QNX driver restarted when it next sends (its next packet is answered with RST); the telemetry receiver sends an acknowledgement every 100 ms, so it notices within that.

## Limits

- x86_64 with the PCI transport. Firecracker and QEMU `microvm` use the virtio-MMIO transport, and aarch64 guests usually do: not written yet (the engine is transport-independent, so it is a new `virtio_mmio.c` next to `virtio_pci.c`).
- `socket(AF_VSOCK)` works through `libvsock` (linked or preloaded), not through io-sock itself. `AF_VSOCK` is `AF_VENDOR00` (39) on QNX, because io-sock assigns Linux's number (40) to `AF_INET_SDP`; source code that says `AF_VSOCK` does not notice.
- Guest to guest needs a host back end that routes between VMs (the kernel's `vhost-vsock` only connects a guest with its host). Loopback inside one guest is not offered.
- The enforcing security policy allows what one scenario did, on the image booted without a network card. Nothing here is certified.

## Repository map

```
include/vsock/vm_sockets.h     AF_VSOCK, sockaddr_vm, options, the vsockd protocol
include/compat/linux/          lets Linux vsock sources compile unchanged
src/core/                      protocol engine (portable C)
src/qnx/                       vsockd and the virtio PCI transport
src/lib/libvsock.c             the socket library
tools/                         programs that run on QNX
host/                          vsockhost (Rust)
tests/unit, tests/fuzz         unit tests and the libFuzzer target
tests/integration              host-side helpers for the suite
qnx/image/                     mkqnximage snippets and the security policy
scripts/                       build, VM, tests, drills, benchmarks, policy
results/                       every log quoted above
submission/                    the hackathon text and video script
```

## Sources

Written from the specification and QNX's documentation, without code from any other vsock implementation:

- OASIS, *Virtual I/O Device (VIRTIO) Version 1.2*: section 5.10 (Socket Device), 4.1 (Virtio over PCI Bus), 2.7 (Split Virtqueues), 3.1 (Device Initialization).
- QNX OS 8.0 documentation: resource managers and the `iofunc` layer, `devctl()`, `MsgReply()`/`MsgError()`, `InterruptAttachEvent()`, the PCI server library (`pci_device_*`, `cap_msix_*`), `mmap()` and `mem_offset64()`, security policies (`secpol_get_permission()`, `secpol_check_permission()`, `secpol_resmgr_attach()`, `secpolgenerate`, custom permission classes), SLM, and `mkqnximage`.

## License

Apache License 2.0; see [`LICENSE`](LICENSE).
