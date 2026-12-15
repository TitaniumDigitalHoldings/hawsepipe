# Devpost submission text

Fields in the order the Devpost form asks. Text in [BRACKETS] is filled in before submitting: the URLs exist only once the repository is public.

## Name

Hawsepipe

## Category and bonus prizes

- Main category: **Low-level Software** (a device driver for QNX OS 8.0: the virtio-vsock device, as a QNX resource manager).
- Bonus: Best Use of QNX-specific Technologies (a resource manager with deferred replies, native message passing, interrupts as pulses, priority inheritance, the PCI server with MSI-X, a custom security-policy permission class checked per port, SLM, mkqnximage; each with its file in "Best use of QNX-specific technologies" below).
- Best Codelab/Tutorial: the codelab "vsock on QNX 8.0: talk to your host with no network". Codelab URL: https://titaniumdigitalholdings.github.io/hawsepipe/codelab/ (styled page; the Markdown twin is https://github.com/TitaniumDigitalHoldings/hawsepipe/blob/main/docs/CODELAB.md).

## Links

- Repository: https://github.com/TitaniumDigitalHoldings/hawsepipe
- Demo video (under 3:00): [VIDEO URL]
- Codelab: https://titaniumdigitalholdings.github.io/hawsepipe/codelab/

## Tagline

A virtio-vsock driver for QNX OS 8.0: a QNX VM talks to its host over socket(AF_VSOCK), with no network card, under SLM and a per-port security policy.

## What it does

Cars, robots and industrial machines are consolidating their computers: one board runs a QNX virtual machine for the safety and real-time work next to a Linux or Android one. The two must talk, and the usual way is to give the QNX guest an emulated network card and an IP stack, which brings bridges, addresses, firewall rules and a TCP/IP attack surface into the VM that should be the smallest and the most trusted.

Every major hypervisor (KVM, QEMU, Firecracker, cloud and enclave platforms) offers a standard device for exactly this job, **virtio-vsock**: a socket between a VM and its host, addressed by a context ID and a port, with no network involved. QNX SDP 8.0 has no driver for it in a QNX guest on KVM or QEMU: no `AF_VSOCK` in its headers, no driver, no library. This project is that driver.

- **`vsockd`**, a QNX resource manager, owns the virtio-vsock PCI device (QEMU's `vhost-vsock-pci`) and serves `/dev/vsock`. It speaks the virtio-vsock protocol from the OASIS VIRTIO 1.2 specification: connections, ports, credit-based flow control, shutdown, reset, the transport-reset event, stream and SEQPACKET sockets.
- **`libvsock`** gives programs `socket(AF_VSOCK, SOCK_STREAM or SOCK_SEQPACKET)` and the rest of the socket calls. A Linux vsock program builds for QNX unchanged, and with `LD_PRELOAD` even an unmodified QNX binary uses vsock: the image's own `curl` fetches a file from the host over vsock in the demo.
- **A telemetry demo** streams 100 samples a second from a QNX real-time thread to the host, one SEQPACKET message per sample, and loses nothing when the host side or the driver itself restarts.
- **`vsock-agent`** and the host tool **`vsockhost`** run commands, move files and open a QNX shell over vsock alone, which is how the whole test suite reaches a VM that has no network card.
- **Security per port:** before every `listen()` and `connect()`, `vsockd` asks the system security policy, with its own permission class (`vsock`: `listen`, `connect`) and one object type per port. On the enforcing image, only the telemetry program may reach the host's telemetry port and only the agent may listen on its port; root's commands that try otherwise get `EACCES`.

On the same VM, against TCP over virtio-net with the same protocol and sizes, vsock has the faster median round trip (64 bytes: 95 us against 104 us) and the higher throughput (1222 and 1286 MiB/s against 954 and 926 MiB/s). Under full CPU load, the QNX endpoint at priority 30 answers in 71 us (p50) and 327 us (p99.9) over vsock; the same endpoint at the load's priority takes 2834 us.

## How we built it

- **Clean room, from the specification.** The protocol engine (`src/core/vs_core.c`, `vs_proto.c`) follows section 5.10 of OASIS VIRTIO 1.2; the device side (`src/qnx/virtio_pci.c`) follows sections 4.1 and 2.7 and QNX's PCI server library. No code from any other vsock implementation.
- **A portable engine.** Every protocol rule lives in C with no QNX calls, so two engines run back to back in the unit tests on a Linux host (under AddressSanitizer and UBSan) and on the QNX target, and the same code is fuzzed with libFuzzer.
- **A QNX driver around it.** `vsockd` is a single-threaded resource manager: the MSI-X interrupt arrives as a pulse on its own channel, and every call that must wait (a read with no data, a write with no credit, `connect`, `accept`) is a deferred reply.
- **Measured, then made faster.** The first working version took 189 us per round trip. MSI-X instead of the legacy interrupt, notifications skipped while the device polls, lazily collected transmit completions and fewer credit updates brought it to 95 us and raised throughput by about three quarters (`results/bench/before-msix-idle.log` against `results/bench/idle.log`).
- **Every claim has a script and a log.** `scripts/test-integration.sh`, `drills.sh`, `bench.sh`, `secpol.sh` and `fuzz.sh` write the logs in `results/`; `scripts/evidence.sh` prints them on one screen.

AI disclosure: built with an AI-native process in which every change is reviewed and tested against real use.

## Best use of QNX-specific technologies

Each QNX feature, the file that uses it, and the log that shows it:

- **A resource manager as the driver:** `/dev/vsock`, one socket per open; `read`, `write`, `poll`, `select`, `fcntl` and `close` work on it directly (`src/qnx/vsockd.c`: `io_read`, `io_write`, `io_notify`, `io_close_ocb`).
- **Native message passing with deferred replies:** a blocked call is a remembered receive ID, answered with `MsgReply`/`MsgError` when the packet that completes it arrives; Ctrl-C reaches the unblock handler (`attempt`, `retry`, `io_unblock`). Shown by the credit-window drill: the waiting sender is REPLY-blocked on `vsockd`, no busy loop (`results/drills/credit-window.log`).
- **Custom devctls and `_IO_MSG` messages** carry `bind`, `connect`, `listen`, `accept`, options, and `sendmsg`/`recvmsg` with `MSG_PEEK`, `MSG_TRUNC` and `MSG_EOR`, sent with `MsgSendv` on the file descriptor; Linux's `IOCTL_VM_SOCKETS_GET_LOCAL_CID` maps straight onto devctl (`include/vsock/vm_sockets.h`, `src/lib/libvsock.c`).
- **Interrupts as pulses:** `InterruptAttachEvent` with an MSI-X vector from the PCI server (`cap_msix`), INTx as the fallback (`src/qnx/virtio_pci.c`, `irq_pulse` in `vsockd.c`).
- **Priority inheritance and real-time priorities:** messages are handled at the sender's priority; the interrupt pulse has its own. Measured: 71 us against 2834 us p50 under load (`results/bench/load.log`, `load-prio10.log`). The telemetry sampler is a `SCHED_FIFO` thread on absolute `clock_nanosleep` deadlines (`tools/vsock-telemetry.c`).
- **A security policy with a custom permission class:** `secpol_get_permission("vsock", "listen"/"connect")` and `secpol_check_permission` with one object type per port (`vsock_port_<N>_t`), `secpol_resmgr_attach` for `/dev/vsock`. QNX's `secpolgenerate` recorded the per-port rules itself; the policy also limits `vsockd_t` to its own device registers and interrupt (`qnx/image/hawsepipe.secpol`, `results/secpol/enforce.log`).
- **SLM:** starts the driver, the agent, the benchmark server and the telemetry, each with its own type and user, and restarts the driver when it dies, 18 ms later in the drill (`qnx/image/snippets/slm.hawsepipe`, `results/drills/driver-kill.log`).
- **mkqnximage:** one recipe, two images, the open one and the enforcing one (`scripts/vm.sh`).

## Where QNX is on camera

- **S1** The QNX shell (root's `#` prompt), reached over vsock: `uname -a` prints `QNX ... 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`; `ifconfig` shows loopback only; `vsockctl` shows the driver's state.
- **S3** `pidin` shows `vsockd`'s process ID, `slay -s KILL vsockd` kills it, SLM's log shows the restart, and `pidin` shows the new process ID while the telemetry keeps flowing.
- **S4** The QNX image's own `/system/bin/curl`, not rebuilt, fetches a file from the host over vsock.
- **S5** On the enforcing image, root's commands are refused per port: `Permission denied` twice, and `vsockd`'s own `refused` lines.

## What we learned

- On QNX a driver does not have to be a kernel module or a network-stack plug-in: a resource manager gets permissions, a security policy, supervision and `pidin` visibility for free, and deferred replies make blocking calls cost nothing.
- The tail is the place where QNX shows: the same vsock endpoint, the same load, 71 us at priority 30 and 2834 us at the load's priority.
- QNX's policy generator understands a resource manager's own permission class: it wrote one rule per program and port.
- Nested virtualization makes every trap to the hypervisor expensive, so cutting interrupts and notifications mattered more than any code path.

## What's next

- The virtio-MMIO transport, for Firecracker, QEMU `microvm` and aarch64 guests (the engine is transport-independent).
- Guest to guest through a host back end that routes between VMs.
- Upstreaming the header and `libvsock` so `AF_VSOCK` programs build on QNX without a compatibility include.

## Built with

c, qnx, qnx-sdp-8.0, qcc, resource-manager, message-passing, virtio, vsock, qemu, kvm, slm, secpol, rust, libfuzzer

## Repository facts for judges

- QNX version: QNX OS 8.0 (SDP 8.0). Target: x86_64 in QEMU 8.2.2 with KVM (`-device vhost-vsock-pci,guest-cid=50`, and `-nic none`). Toolchain: `qcc -Vgcc_ntox86_64`, GCC 12.2.0. Build and run steps: the README's "Build and run".
- License: Apache-2.0 (`LICENSE`).
- Created during the submission period, from the OASIS VIRTIO 1.2 specification and QNX's documentation.
