<p align="center"><img src="img/header.png" alt="Codelab: vsock on QNX OS 8.0. Talk to your host with no network: a virtio-vsock driver as a QNX resource manager, sockets with AF_VSOCK, SLM and a per-port security policy." width="100%"></p>

**[Open the styled, step-by-step version of this codelab](https://titaniumdigitalholdings.github.io/hawsepipe/codelab/)**

<p align="center"><img src="img/hero.png" alt="A QNX OS 8.0 VM with no network card: ifconfig shows only loopback, yet the host runs commands in it, the stock curl fetches a file from the host, and the security policy refuses a port, all over vsock." width="100%"></p>

# Codelab: vsock on QNX 8.0, talk to your host with no network

> - **Time to complete:** about 45 minutes once the QNX SDP is installed; most of it is building and booting.
> - **Level:** some C and some shell; no QNX experience needed.
> - **Tested on:** QNX OS 8.0 x86_64 (kernel build 2026/10/30) in QEMU 8.2.2 with KVM, under WSL 2 Ubuntu 24.04; QNX SDP 8.0, `qcc` with GCC 12.2.0.
> - **Source:** this repository, Hawsepipe, a virtio-vsock driver for QNX OS 8.0 guests.

## What you will build

A QNX OS 8.0 virtual machine that has **no network card at all**, and still talks to its host:

1. You build `vsockd`, a QNX **resource manager** that drives QEMU's `vhost-vsock-pci` device and serves `/dev/vsock`, and `libvsock`, which gives programs `socket(AF_VSOCK, ...)`.
2. You put them in an image where **SLM** starts the driver at boot, and boot it with QEMU's `-nic none`.
3. From the host, you run commands in the VM, move files, and open a shell, all over vsock.
4. You build one ordinary vsock program for Linux and for QNX from the same file, and the two talk.
5. You run the QNX image's own, unmodified `curl` over vsock.
6. You lock vsock ports with a QNX **security policy**, and watch a connection get refused.
7. You kill the driver and watch SLM bring it back while data keeps flowing.

## What you will learn

- What vsock is: a socket between a VM and its host, addressed by a context ID (CID) and a port, carried by a virtio device instead of a network.
- How a QNX driver can be a resource manager: one open of `/dev/vsock` per socket, blocking calls answered later with deferred replies, interrupts delivered as pulses.
- How a library can give programs a new socket family on QNX, and how `LD_PRELOAD` brings it to binaries you cannot rebuild.
- How QNX's `secpolgenerate` records a policy, and how a resource manager defines its own permission class and checks it per object.
- How SLM restarts a driver, and what each side must do to survive it.

## Prerequisites

- **QNX SDP 8.0** (the free non-commercial license is enough). In this codelab, `<SDP>` is the folder it is installed in, by default `~/qnx800`.
- **A Linux host, or WSL 2** (tested: WSL 2 Ubuntu 24.04), with QEMU (tested: 8.2.2), KVM, `python3`, GCC or Clang, and Rust stable for the host tool.
- **The `vhost_vsock` kernel module** on that host. Check it now:

  ```console
  $ sudo modprobe vhost_vsock
  $ ls -l /dev/vhost-vsock
  ```

  ```text
  crw-rw---- 1 root kvm 10, 241 Dec 14 20:50 /dev/vhost-vsock
  ```

  WSL 2's kernel and the usual distribution kernels have it.
- **This repository:**

  ```console
  $ git clone https://github.com/TitaniumDigitalHoldings/hawsepipe.git
  $ cd hawsepipe
  ```

## How this codelab was tested

You run the repository's own scripts, and so did we. Every expected output below is copied from one of their logs in [`results/`](../results):

- Steps 3 to 6 are [`scripts/test-integration.sh`](../scripts/test-integration.sh); its log with no network card is [`results/integration-nonet.log`](../results/integration-nonet.log).
- Step 7 is [`scripts/secpol.sh`](../scripts/secpol.sh); its logs are in [`results/secpol/`](../results/secpol).
- Step 8 is [`scripts/drills.sh`](../scripts/drills.sh); its logs are in [`results/drills/`](../results/drills).
- Step 9 is [`scripts/bench.sh`](../scripts/bench.sh); its logs are in [`results/bench/`](../results/bench).

All ran on QNX OS 8.0 x86_64 under QEMU with KVM, in WSL 2 Ubuntu 24.04, with the Windows-hosted SDP. Process IDs, ports and timings change from run to run; the results do not.

## The design in one picture

<p align="center"><img src="img/diagram-1.png" alt="On QNX: programs call socket(AF_VSOCK) through libvsock; libvsock sends QNX messages to /dev/vsock; vsockd, a resource manager, runs the protocol and the virtqueues; QEMU's vhost-vsock-pci carries the packets to the host's AF_VSOCK sockets." width="100%"></p>

A program on QNX never touches the device. It opens `/dev/vsock`, and every socket call becomes a QNX message to `vsockd`. That one process owns the PCI device, the three virtqueues (receive, transmit, events) and every connection's state. On the host, the Linux kernel's `vhost_vsock` does the same job for host programs, which use the standard `AF_VSOCK` sockets.

## Step 1: Build the driver, the library and the tools

On the machine where the SDP is installed (Git Bash on Windows here), the build script runs `qcc` for QNX OS 8.0 x86_64:

```console
$ scripts/build.sh
```

```text
build.sh: built into build/qnx
```

You now have, in `build/qnx/`:

| File | What it is |
|---|---|
| `vsockd` | the driver, a resource manager |
| `libvsock.so`, `libvsock.a` | `socket(AF_VSOCK, ...)` for programs: link it before `-lsocket`, or preload it |
| `vsockctl` | prints the driver's state and counters |
| `vsock-agent` | lets the host run commands and move files |
| `vsock-telemetry`, `vsock-bench`, `vsock-echo` | the demo, the benchmark server, and a plain vsock program |

The interesting files are short enough to read: [`src/qnx/vsockd.c`](../src/qnx/vsockd.c) (the resource manager), [`src/qnx/virtio_pci.c`](../src/qnx/virtio_pci.c) (the device), and [`src/core/vs_core.c`](../src/core/vs_core.c) (the protocol, in portable C).

## Step 2: Put the driver in an image under SLM, and boot it with no network card

The image recipe is a few `mkqnximage` snippets in [`qnx/image/snippets/`](../qnx/image/snippets). This one tells SLM to start the driver, to wait until `/dev/vsock` exists, and to restart it if it dies:

```xml
  <SLM:component name="vsockd">
    <SLM:depend>root-fs</SLM:depend>
    <SLM:command>/system/bin/vsockd</SLM:command>
    <SLM:args>SUBST_P(-p)</SLM:args>
    <SLM:stderr iomode="a">/data/vsockd.log</SLM:stderr>
    <SLM:waitfor wait="pathname">/dev/vsock</SLM:waitfor>
    <SLM:repair>restart</SLM:repair>
    SLMTYPE_P(vsockd_t)
  </SLM:component>
```

`SLMTYPE_P(vsockd_t)` gives the driver its own security type, and `SUBST_P(-p)` turns on the per-port checks only on images that have a policy (Step 7). The agent, the benchmark server and the telemetry program are components too, each with `<SLM:depend state="stateless">vsockd</SLM:depend>`: if the driver restarts, they are not restarted with it; they reconnect by themselves (Step 8).

Build the image and boot it. The QEMU line that matters is in [`scripts/vm.sh`](../scripts/vm.sh):

```console
$ scripts/vm.sh image
$ scripts/vm.sh nonet
```

```sh
# from scripts/vm.sh, the no-network boot:
exec qemu-system-x86_64 -enable-kvm -cpu host,host-phys-bits-limit=39 -smp 4 -m $VM_RAM \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -nic none \
  -device vhost-vsock-pci,guest-cid=$VM_CID \
  ...
```

`-nic none` means the VM has no network card. `vhost-vsock-pci,guest-cid=50` gives it a vsock device and the address 50. The host is always CID 2.

## Step 3: Reach the VM over vsock alone

Build the host tool and wait for the agent inside the VM to answer (in WSL or Linux):

```console
$ bash scripts/host-build.sh
$ build/host/vsockhost wait --cid 50
```

```text
vsockhost: agent answers: PONG 50
```

Now run commands in the VM. Nothing here goes over a network:

```console
$ build/host/vsockhost run --cid 50 'uname -a; echo; ifconfig | grep -E "^[a-z]|inet "'
```

```text
QNX localhost 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64

enc0: flags=0 metric 0 mtu 1536
lo0: flags=8049<UP,LOOPBACK,RUNNING,MULTICAST> metric 0 mtu 16384
	inet 127.0.0.1 netmask 0xff000000
pflog0: flags=0 metric 0 mtu 33152
pfsync0: flags=0 metric 0 mtu 1500
```

Only loopback. Ask the driver what it found:

```console
$ build/host/vsockhost run --cid 50 'vsockctl; tail -1 /data/vsockd.log'
```

```text
vsockd pid 81933, up 1.508 s, interrupt pulse priority 21
guest CID          50
features           0x100000002 (VERSION_1, SEQPACKET)
queues             rx 128, tx 64 descriptors
sockets            4 (1 connected, 3 listening)
packets            rx 34, tx 38
payload bytes      rx 172, tx 290
resets             rx 7, tx 2, transport 0
credit             updates sent 0, requests sent 0
refused            by policy 0, no listener 0
interrupts         29 (MSI-X), tx ring full 0, rx dropped 0

vsockd: virtio-vsock at PCI 0:3.0, MSI-X irq 256, guest CID 50, features 0x100000002 (stream + seqpacket), /dev/vsock ready
```

The driver read its CID (50) from the device, agreed on stream and SEQPACKET sockets with it, and takes its interrupt through MSI-X. `build/host/vsockhost shell --cid 50` gives you an interactive QNX shell the same way, and `put` and `get` move files.

**How the agent works:** [`tools/vsock-agent.c`](../tools/vsock-agent.c) listens on vsock port 5001 and runs what the host asks. It is an ordinary QNX program: `socket(AF_VSOCK, SOCK_STREAM, 0)`, `bind`, `listen`, `accept`, `read`, `write`.

## Step 4: One vsock program, built for Linux and for QNX

[`tools/vsock-echo.c`](../tools/vsock-echo.c) is a plain Linux vsock program. It includes `<linux/vm_sockets.h>` and fills a `struct sockaddr_vm`:

```c
struct sockaddr_vm addr;
int fd = socket(AF_VSOCK, type, 0);
memset(&addr, 0, sizeof(addr));
addr.svm_family = AF_VSOCK;
addr.svm_cid = cid;
addr.svm_port = port;
connect(fd, (struct sockaddr *)&addr, sizeof(addr));
```

It has no `#ifdef`. For QNX, the build adds one include folder and one library: `qcc ... -Iinclude/compat tools/vsock-echo.c build/qnx/libvsock.a -lsocket`. `include/compat/linux/vm_sockets.h` brings in [`include/vsock/vm_sockets.h`](../include/vsock/vm_sockets.h), and `libvsock` supplies `socket()` for the new family.

Start the QNX build as a server, and talk to it with the Linux build of the same file:

```console
$ build/host/vsockhost run --cid 50 'nohup vsock-echo server 7200 > /tmp/echo7200.log 2>&1 &'
$ build/host/vsock-echo client 50 7200 'stream text from the Linux build of vsock-echo.c'
```

```text
stream text from the Linux build of vsock-echo.c
```

And the other way round, a Linux server and the QNX client:

```console
$ build/host/vsock-echo server 7300 &
$ build/host/vsockhost run --cid 50 'vsock-echo client 2 7300 "from the QNX build of the same vsock-echo.c"'
```

```text
from the QNX build of the same vsock-echo.c
```

**Why a library and not the network stack:** io-sock, QNX OS 8.0's network stack, has no `AF_VSOCK` family. `libvsock` defines `socket()`, `connect()` and the rest: for `AF_VSOCK` it opens `/dev/vsock` and sends `vsockd` a devctl; for every other family it calls `libsocket`, untouched. On QNX `AF_VSOCK` is `AF_VENDOR00` (39), the first number QNX keeps for families added from outside the stack; code that says `AF_VSOCK` never notices.

## Step 5: Run an unmodified QNX binary over vsock

The QNX image ships `curl`. It only knows TCP. With `libvsock` preloaded and one address mapped, it talks to the host over vsock without being rebuilt. On the host, start the small HTTP server that listens on vsock port 8000:

```console
$ mkdir -p build/www && echo 'Hello, QNX. This file came from the Linux host over vsock, with no IP network.' > build/www/hello.txt
$ python3 tests/integration/http_vsock_server.py 8000 build/www &
```

In the VM, `VSOCK_CONNECT` says: a TCP connect to 10.0.2.2:8000 goes to vsock CID 2, port 8000 instead:

```console
$ build/host/vsockhost run --cid 50 'LD_PRELOAD=/system/lib/libvsock.so VSOCK_CONNECT=10.0.2.2:8000=2:8000 curl -sS -v http://10.0.2.2:8000/hello.txt 2>&1'
```

```text
*   Trying 10.0.2.2:8000...
* Connected to 10.0.2.2 (10.0.2.2) port 8000
> GET /hello.txt HTTP/1.1
> Host: 10.0.2.2:8000
> User-Agent: curl/8.8.0
> Accept: */*
> 
* Request completely sent off
* HTTP 1.0, assume close after body
< HTTP/1.0 200 OK
< Server: SimpleHTTP/0.6 Python/3.12.3
< Date: Tue, 15 Dec 2026 03:54:49 GMT
< Content-type: text/plain
< Content-Length: 79
< Last-Modified: Tue, 15 Dec 2026 03:26:15 GMT
< 
{ [79 bytes data]
* Closing connection
Hello, QNX. This file came from the Linux host over vsock, with no IP network.
```

The server's own log names the caller: `CID 50 port 49169 - - [14/Dec/2026 21:54:49] "GET /hello.txt HTTP/1.1" 200 -`. The VM has no network card, so there was no other way for that request to arrive.

**How:** `libvsock`'s `connect()` sees an address it should map, opens a vsock socket, puts it at the same file descriptor number with `dup2()`, and connects that. `getpeername()` keeps answering with the TCP address curl asked for, so curl never notices.

## Step 6: Stream data from QNX to the host, and lose nothing

[`tools/vsock-telemetry.c`](../tools/vsock-telemetry.c) is the demo program. A real-time thread at `SCHED_FIFO` priority 40 samples a simulated machine 100 times a second on absolute `clock_nanosleep` deadlines; a sender streams every sample to the host's port 5000 over one **SEQPACKET** connection, one sample per message, so the receiver never has to find where a sample ends. SLM starts it at boot, as user 70, so it has been sampling (and buffering) since the VM came up. Receive it:

```console
$ build/host/vsockhost listen --store telemetry.jsonl
```

The host acknowledges what it stored (`ACK <seq>` messages on the same connection); the VM keeps every sample until then. Stop the receiver for a while and start it again: the VM buffers, reconnects, and sends from the first unacknowledged sample, and the receiver drops the few it already had. From [`results/drills/host-restart.log`](../results/drills/host-restart.log):

```text
vsockhost: summary: received 1348 new samples, last stored 4486, resumed after 3138, duplicates dropped 7, gaps 0, connections 1, wake-up late max 1587 us
store: 4486 samples, 1 to 4486, 0 breaks in the sequence
```

**What the socket types promise, and what they do not:** a stream or SEQPACKET connection delivers in order, without loss, while it lives, and the sender blocks when the receiver's buffer is full (credit-based flow control). When a connection breaks, what was in flight is gone, as with TCP. The zero-loss result comes from the program's own acknowledgements, which is where it belongs.

## Step 7: Lock vsock ports with a security policy

`vsockd` asks the system security policy before every `listen()` and `connect()`. It defines its own permission class, `vsock` with `listen` and `connect`, and passes one object type per port, `vsock_port_<N>_t` ([`src/qnx/vsockd.c`](../src/qnx/vsockd.c), `port_allowed`):

```c
G.perm_listen = secpol_get_permission(NULL, "vsock", "listen", 0);
...
snprintf(name, sizeof(name), "vsock_port_%u_t", port);
t = secpol_get_type_id(NULL, name);
...
if (perm && secpol_check_permission(&ctp->info, t, perm) == 0)
	return 1;
```

You do not write the rules by hand. Build the image with QNX's policy generator running, use the system, and read what it recorded:

```console
$ VM_SECPOL=develop scripts/vm.sh image
$ VM_SECPOL=develop scripts/vm.sh nonet
$ scripts/secpol.sh generate
```

The generator wrote one type per port and exactly the permissions each program used ([`results/secpol/generated.txt`](../results/secpol/generated.txt)):

```text
allow telemetry_t vsock_port_5000_t:vsock {
    connect
};
allow vsock_agent_t vsock_port_5001_t:vsock {
    listen
};
```

Save it as the policy ([`qnx/image/hawsepipe.secpol`](../qnx/image/hawsepipe.secpol)), build the enforcing image, and try what the policy does not grant. The agent runs as root, as type `vsock_agent_t`:

```console
$ VM_SECPOL=secure scripts/vm.sh image
$ VM_SECPOL=secure scripts/vm.sh nonet
$ build/host/vsockhost run --cid 50 'vsock-echo client 2 5000 "pretend to be telemetry"'
$ build/host/vsockhost run --cid 50 'vsock-echo server 6000'
$ build/host/vsockhost run --cid 50 'grep refused /data/vsockd.log'
```

```text
connect to CID 2 port 5000: Permission denied
bind/listen: Permission denied
vsockd: refused pid 172055: no vsock connect permission for port 5000
vsockd: refused pid 184343: no vsock listen permission for port 6000
```

Only `telemetry_t` may reach the host's telemetry port, root or not; only the agent may listen on its port; any other port is closed to everyone. The same policy lets `vsockd_t` map only its own device's registers and attach only its own interrupt.

## Step 8: Kill the driver while data flows

`vsockd` is one process. Kill it with the telemetry streaming, from [`results/drills/driver-kill.log`](../results/drills/driver-kill.log):

```console
$ build/host/vsockhost run --cid 50 'slay -s KILL vsockd'
```

That command travels over the driver it kills, so its answer never comes back. A few seconds later:

```text
Dec 15 03:55:24.844                      slm.16386                 high*     0  slm: Component 'vsockd' (pid 81933) terminated by uncaught signal 9
Dec 15 03:55:24.861                      slm.16386                  low      0  slm: Component 'vsockd': repair restart
Dec 15 03:55:24.862                      slm.16386                  low      0  slm: Component 'vsockd': Spawned process with pid 528397

telemetry: connection lost (Bad file descriptor); buffering and reconnecting
telemetry: connected to host, sending from sample 5237
```

SLM started a new driver 18 ms after the old one died. The new `vsockd` resets the device and starts clean; the agent and the benchmark server listen again, the telemetry reconnects and resends, and the receiver's summary shows `gaps 0`.

## Step 9: Measure it against TCP

With the VM booted with a network card too (`scripts/vm.sh run`), [`scripts/bench.sh`](../scripts/bench.sh) runs the same tiny protocol over vsock and over TCP on virtio-net: 20,000 round trips of 64 bytes, then 512 MiB each way. From [`results/bench/idle.log`](../results/bench/idle.log):

```text
vsock stream           p50     95.3 us   p99    292.1 us   p99.9    824.8 us   max    1755.0 us   (20000 round trips)
vsock seqpacket        p50     94.5 us   p99    240.9 us   p99.9    590.5 us   max     763.0 us   (20000 round trips)
TCP over virtio-net    p50    104.3 us   p99    287.9 us   p99.9    572.6 us   max    1650.8 us   (20000 round trips)
vsock stream           host->guest   1221.9 MiB/s   guest->host   1285.7 MiB/s
TCP over virtio-net    host->guest    953.6 MiB/s   guest->host    925.5 MiB/s
```

Then with four threads spinning on all four CPUs at priority 10, and the QNX endpoint at priority 30 ([`results/bench/load.log`](../results/bench/load.log)):

```text
vsock stream           p50     71.1 us   p99    198.7 us   p99.9    327.1 us   max     837.7 us   (20000 round trips)
TCP over virtio-net    p50     84.9 us   p99    239.7 us   p99.9    549.4 us   max     920.0 us   (20000 round trips)
```

and the same endpoint at priority 10, equal to the load ([`results/bench/load-prio10.log`](../results/bench/load-prio10.log)):

```text
vsock stream           p50   2833.6 us   p99   4537.3 us   p99.9   8041.6 us   max    9926.7 us   (20000 round trips)
```

The priority is the difference between 71 microseconds and 2.8 milliseconds. QNX handles each message at the priority of the thread that sent it, so `vsockd` serves the priority-30 client ahead of the load without being told to. (These numbers are from QEMU inside WSL 2, nested virtualization; a bare-metal KVM host would be faster.)

## Troubleshooting

- **`/dev/vhost-vsock` is missing:** `sudo modprobe vhost_vsock`. QEMU needs read and write access to it (we run QEMU as root in WSL).
- **QEMU says the CID is in use:** another VM on the host has `guest-cid=50`. Every VM needs its own CID.
- **`socket(AF_VSOCK)` fails with "Address family not supported":** the program was not linked with `libvsock` (or `vsockd` is not running: `ls /dev/vsock`).
- **A host program that only reads does not notice that `vsockd` restarted:** it learns when it next sends. Send something periodically, as the telemetry receiver does with its acknowledgements.
- **`vsockd` logs "MSI-X not used":** it falls back to the legacy INTx interrupt and works, a little slower. `VSOCKD_NO_MSIX=1` forces INTx.

## Where to go next

- Read [`src/core/vs_core.c`](../src/core/vs_core.c) next to section 5.10 of the VIRTIO 1.2 specification: every rule there has a comment that points to it.
- Run the fuzzer: `FUZZ_SECONDS=900 bash scripts/fuzz.sh` ([`results/fuzz/fuzz_rx.log`](../results/fuzz/fuzz_rx.log) has our 5,127,376 inputs, no crash).
- Add the virtio-MMIO transport next to [`src/qnx/virtio_pci.c`](../src/qnx/virtio_pci.c), for Firecracker and aarch64 guests.
