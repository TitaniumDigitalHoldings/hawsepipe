/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Public interface of the virtio-vsock driver for QNX OS 8.0.
 *
 * Programs use the ordinary socket calls with AF_VSOCK and struct sockaddr_vm,
 * the same names a Linux program uses, and link with libvsock (or preload
 * libvsock.so). The driver itself is the resource manager vsockd, which serves
 * /dev/vsock; the devctl and message codes at the end are the protocol between
 * libvsock and vsockd.
 *
 * Written from the OASIS VIRTIO 1.2 specification (section 5.10, Socket Device)
 * and the QNX OS 8.0 documentation.
 */
#ifndef VSOCK_VM_SOCKETS_H
#define VSOCK_VM_SOCKETS_H

#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>
#ifdef __QNX__
#include <devctl.h>
#include <sys/iomsg.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * io-sock in QNX OS 8.0 has no vsock family. AF_VENDOR00 is the first number
 * QNX reserves for families added from outside the stack, so AF_VSOCK takes it.
 * Code that says AF_VSOCK compiles unchanged; only the number differs from
 * Linux (40, which QNX 8.0 assigns to AF_INET_SDP).
 */
#ifndef AF_VSOCK
#ifdef AF_VENDOR00
#define AF_VSOCK AF_VENDOR00
#else
#define AF_VSOCK 39
#endif
#endif
#ifndef PF_VSOCK
#define PF_VSOCK AF_VSOCK
#endif

/* Well-known context IDs (VIRTIO 1.2, 5.10.6). */
#define VMADDR_CID_ANY        0xFFFFFFFFu
#define VMADDR_CID_HYPERVISOR 0u
#define VMADDR_CID_LOCAL      1u
#define VMADDR_CID_HOST       2u
#define VMADDR_PORT_ANY       0xFFFFFFFFu

#define VMADDR_FLAG_TO_HOST   0x01

/*
 * The vsock socket address, BSD layout (a length byte, then the family), as
 * every struct sockaddr on QNX. 16 bytes, the size of struct sockaddr.
 */
struct sockaddr_vm {
	uint8_t      svm_len;
	sa_family_t  svm_family;
	uint16_t     svm_reserved1;
	uint32_t     svm_port;
	uint32_t     svm_cid;
	uint8_t      svm_flags;
	uint8_t      svm_zero[3];
};

/* Socket options at level AF_VSOCK (same names as on Linux). */
#define SO_VM_SOCKETS_BUFFER_SIZE       0
#define SO_VM_SOCKETS_BUFFER_MIN_SIZE   1
#define SO_VM_SOCKETS_BUFFER_MAX_SIZE   2
#define SO_VM_SOCKETS_PEER_HOST_VM_ID   3
#define SO_VM_SOCKETS_TRUSTED           5
#define SO_VM_SOCKETS_CONNECT_TIMEOUT   6
#define SO_VM_SOCKETS_NONBLOCK_TXRX     7

/*
 * Local CID, Linux style: ioctl(fd, IOCTL_VM_SOCKETS_GET_LOCAL_CID, &cid) on
 * an open /dev/vsock. On QNX, ioctl() passes this straight to devctl().
 */
#define VSOCK_DCMD_CLASS 0x76 /* 'v' */
#ifdef __QNX__
#define IOCTL_VM_SOCKETS_GET_LOCAL_CID __DIOF(VSOCK_DCMD_CLASS, 0x30, uint32_t)
#endif

/* ---------------------------------------------------------------------- */
/* Native calls (libvsock). Each returns what the POSIX call of the same   */
/* name returns, and sets errno the same way.                              */
/* ---------------------------------------------------------------------- */
int vsock_socket(int type);
int vsock_connect(int fd, uint32_t cid, uint32_t port);
int vsock_bind(int fd, uint32_t cid, uint32_t port);
int vsock_listen(int fd, int backlog);
int vsock_accept(int fd, struct sockaddr_vm *peer);
int vsock_local_cid(uint32_t *cid);
int vsock_is_vsock(int fd);

/* Counters the driver keeps; vsockctl prints them. */
struct vsock_stats {
	uint64_t guest_cid;
	uint32_t features_lo, features_hi; /* negotiated feature bits */
	uint32_t sockets, connections, listeners;
	uint64_t rx_pkts, tx_pkts, rx_bytes, tx_bytes;
	uint64_t rx_rst, tx_rst, credit_updates_tx, credit_requests_tx;
	uint64_t refused_policy, refused_no_listener, transport_resets;
	uint64_t irqs, tx_ring_full, rx_dropped;
	uint32_t rx_queue_size, tx_queue_size;
	uint32_t driver_pid, driver_prio;
	uint64_t uptime_ms;
	uint32_t msix;                       /* 1: MSI-X, 0: INTx */
	uint32_t pad;
	uint64_t notified, notify_skipped;   /* device notifications sent / not needed */
};

/* ---------------------------------------------------------------------- */
/* Protocol between libvsock and vsockd (devctl on an open /dev/vsock).    */
/* ---------------------------------------------------------------------- */
struct vsock_dcmd_addr {
	uint32_t cid;
	uint32_t port;
};

struct vsock_dcmd_names {
	struct vsock_dcmd_addr local;
	struct vsock_dcmd_addr peer;
};

struct vsock_dcmd_accept {
	uint64_t token; /* out: hand to VSOCK_DCMD_ADOPT on a new open */
	struct vsock_dcmd_addr peer;
};

struct vsock_dcmd_opt {
	int32_t level;
	int32_t name;
	int64_t value;
};

#ifdef __QNX__
#define VSOCK_DCMD_SOCKET    __DIOT(VSOCK_DCMD_CLASS, 0x01, int32_t)
#define VSOCK_DCMD_BIND      __DIOT(VSOCK_DCMD_CLASS, 0x02, struct vsock_dcmd_addr)
#define VSOCK_DCMD_CONNECT   __DIOT(VSOCK_DCMD_CLASS, 0x03, struct vsock_dcmd_addr)
#define VSOCK_DCMD_LISTEN    __DIOT(VSOCK_DCMD_CLASS, 0x04, int32_t)
#define VSOCK_DCMD_ACCEPT    __DIOF(VSOCK_DCMD_CLASS, 0x05, struct vsock_dcmd_accept)
#define VSOCK_DCMD_ADOPT     __DIOT(VSOCK_DCMD_CLASS, 0x06, uint64_t)
#define VSOCK_DCMD_SHUTDOWN  __DIOT(VSOCK_DCMD_CLASS, 0x07, int32_t)
#define VSOCK_DCMD_NAMES     __DIOF(VSOCK_DCMD_CLASS, 0x08, struct vsock_dcmd_names)
#define VSOCK_DCMD_GETOPT    __DIOTF(VSOCK_DCMD_CLASS, 0x09, struct vsock_dcmd_opt)
#define VSOCK_DCMD_SETOPT    __DIOT(VSOCK_DCMD_CLASS, 0x0a, struct vsock_dcmd_opt)
#define VSOCK_DCMD_IDENT     __DIOF(VSOCK_DCMD_CLASS, 0x0b, uint32_t)
#define VSOCK_DCMD_STATS     __DIOF(VSOCK_DCMD_CLASS, 0x0c, struct vsock_stats)

/*
 * sendmsg and recvmsg with flags travel as _IO_MSG messages, so a SEQPACKET
 * reader learns MSG_TRUNC and MSG_EOR. read() and write() need none of this.
 */
#define VSOCK_MSG_MGRID   (_IOMGR_PRIVATE_BASE + 0x76)
#define VSOCK_MSG_SEND    1
#define VSOCK_MSG_RECV    2

struct vsock_msg_hdr {
	struct _io_msg io;     /* type _IO_MSG, mgrid VSOCK_MSG_MGRID, subtype */
	uint32_t flags;        /* MSG_* flags of the call */
	uint32_t len;          /* RECV: room in the reply; SEND: bytes that follow */
};

struct vsock_msg_reply {
	int32_t  len;          /* bytes moved (RECV: bytes of data that follow) */
	uint32_t flags;        /* RECV: MSG_TRUNC, MSG_EOR */
	uint32_t full_len;     /* RECV: the whole record's length (SEQPACKET) */
	uint32_t pad;
};
#endif

#define VSOCK_IDENT_MAGIC 0x76736f6bu /* "vsok" */

#ifdef __cplusplus
}
#endif
#endif
