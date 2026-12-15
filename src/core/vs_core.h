/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The vsock connection engine: sockets, ports, the connection state machine,
 * receive buffers, credit-based flow control and timeouts. It knows nothing
 * about QNX, PCI or virtqueues: a transport hands it received packets and
 * lends it transmit slots, and a front end calls the socket operations and is
 * told which sockets changed. That keeps every rule of the protocol in one
 * portable file that the unit tests run back to back on a Linux host and the
 * fuzzer feeds with random packets.
 * Source: OASIS VIRTIO 1.2, section 5.10.
 */
#ifndef VS_CORE_H
#define VS_CORE_H

#include <stddef.h>
#include <stdint.h>
#include "vs_proto.h"

struct vs_core;
struct vs_sock;

enum vs_state {
	VS_S_INIT = 0,      /* created, maybe bound */
	VS_S_LISTEN,
	VS_S_CONNECTING,    /* REQUEST sent, waiting for RESPONSE */
	VS_S_CONNECTED,
	VS_S_CLOSING,       /* the program closed it; SHUTDOWN sent, waiting for RST */
	VS_S_CLOSED,        /* the connection is over; unread data can still be read */
};

/* What changed on a socket (vs_core_next_dirty). */
#define VS_EV_IN  1u /* data, a message, end of stream, a connection to accept, or an error */
#define VS_EV_OUT 2u /* connected, credit or ring room came back, or an error */
#define VS_EV_ERR 4u

/* Flags for vs_send / vs_recv (independent of the host's MSG_* values). */
#define VS_SEND_EOM  1u /* this call's data ends a SEQPACKET message */
#define VS_SEND_EOR  2u /* ... and a record (MSG_EOR) */
#define VS_RECV_PEEK 1u
#define VS_RECV_TRUNC 1u /* out: the message was longer than the room given */
#define VS_RECV_EOR   2u /* out: the message ended a record */

#define VS_DEFAULT_BUF       (256u * 1024u)
#define VS_MIN_BUF           (4u * 1024u)
#define VS_MAX_BUF           (4u * 1024u * 1024u)
#define VS_MAX_PAYLOAD       (64u * 1024u)
#define VS_MAX_SEQ_MSG       (64u * 1024u)
#define VS_CONNECT_TIMEOUT   2000u
#define VS_CLOSE_TIMEOUT     2000u
#define VS_EPHEMERAL_FIRST   49152u
#define VS_EPHEMERAL_LAST    0x7fffffffu
#define VMADDR_PORT_NONE     0xFFFFFFFFu /* not bound; also "any port" in bind */

struct vs_chunk {
	struct vs_chunk *next;
	uint32_t len;   /* payload bytes in data[] */
	uint32_t off;   /* bytes already read (STREAM) */
	uint32_t flags; /* VS_SEQ_EOM, VS_SEQ_EOR */
	uint8_t data[];
};

struct vs_sock {
	struct vs_core *core;
	struct vs_sock *next, *prev;       /* every socket */
	struct vs_sock *dirty_next;
	unsigned dirty;                    /* VS_EV_* not yet taken */
	int on_dirty;

	uint16_t type;                     /* VS_TYPE_STREAM or VS_TYPE_SEQPACKET */
	enum vs_state state;
	int bound;
	int child;                         /* came in through a listener */
	uint32_t local_port;
	uint64_t peer_cid;
	uint32_t peer_port;
	int error;                         /* pending error, positive errno */

	/* receive side */
	struct vs_chunk *rx_head, *rx_tail;
	uint32_t rx_bytes;                 /* queued, not yet read */
	uint32_t rx_msgs;                  /* complete SEQPACKET messages queued */
	uint32_t buf_alloc;                /* our receive buffer, advertised */
	uint32_t fwd_cnt;                  /* bytes the program has consumed */
	uint32_t last_fwd_sent;            /* fwd_cnt the peer last heard */

	/* transmit side */
	uint32_t peer_buf_alloc, peer_fwd_cnt, tx_cnt;
	int credit_requested;
	int want_out;                      /* a writer waits for credit or ring room */

	uint32_t local_shutdown, peer_shutdown; /* VS_SHUTDOWN_* */
	int app_closed;
	uint64_t deadline;                 /* ms; 0 = none */
	uint32_t connect_timeout;

	/* listening */
	int backlog;
	int acc_count;
	struct vs_sock *acc_head, *acc_tail, *acc_next, *parent;

	/* totals for this socket */
	uint64_t rx_total, tx_total;

	void *owner;                       /* the front end's object, or NULL */
	uint64_t token;                    /* front end: accept hand-over */
	int owner_pid;                     /* front end: who may adopt it */
};

struct vs_core_stats {
	uint64_t rx_pkts, tx_pkts, rx_bytes, tx_bytes;
	uint64_t rx_bad, rx_wrong_cid, rx_overflow;
	uint64_t rx_rst, tx_rst, credit_updates_tx, credit_requests_tx;
	uint64_t refused_no_listener, refused_backlog, transport_resets;
	uint64_t tx_ring_full, ctrl_dropped;
};

struct vs_transport {
	/*
	 * Lend a transmit slot: returns where the payload goes and sets *room to
	 * the most payload it holds, or returns NULL if no slot is free.
	 */
	uint8_t *(*tx_get)(void *ctx, uint32_t *room);
	/* Queue the slot just lent, with this header (h->len payload bytes). */
	void (*tx_put)(void *ctx, const struct vs_hdr *h);
	/* All packets of one operation are queued: tell the device. */
	void (*tx_kick)(void *ctx);
	void *ctx;
};

#define VS_CTRL_QUEUE 256

struct vs_core {
	uint64_t cid;
	struct vs_transport tp;
	uint64_t features;                 /* negotiated: VS_F_* bits */
	struct vs_sock *socks;
	unsigned nsocks;
	unsigned max_socks;
	struct vs_sock *dirty_head, *dirty_tail;
	uint32_t next_ephemeral;
	uint64_t now;                      /* ms, set by the caller */
	/* control packets that found the ring full */
	struct vs_hdr ctrl[VS_CTRL_QUEUE];
	unsigned ctrl_head, ctrl_count;
	struct vs_core_stats st;
};

void vs_core_init(struct vs_core *c, uint64_t cid, const struct vs_transport *tp, uint64_t features);
void vs_core_set_time(struct vs_core *c, uint64_t now_ms);

/* From the transport */
void vs_core_rx(struct vs_core *c, const uint8_t *pkt, size_t len);
void vs_core_tx_space(struct vs_core *c);
void vs_core_transport_reset(struct vs_core *c, uint64_t new_cid);
void vs_core_tick(struct vs_core *c);

/* Socket operations; negative errno on failure. */
struct vs_sock *vs_socket(struct vs_core *c, uint16_t type, int *err);
int vs_bind(struct vs_sock *s, uint32_t port);
int vs_listen(struct vs_sock *s, int backlog);
int vs_connect(struct vs_sock *s, uint64_t cid, uint32_t port); /* -EINPROGRESS on success */
struct vs_sock *vs_accept(struct vs_sock *ls, int *err);
typedef int (*vs_fill_fn)(void *ctx, uint8_t *dst, uint32_t off, uint32_t n);
typedef int (*vs_drain_fn)(void *ctx, const uint8_t *src, uint32_t off, uint32_t n);
long vs_send(struct vs_sock *s, vs_fill_fn fill, void *ctx, uint32_t len, unsigned flags);
long vs_recv(struct vs_sock *s, vs_drain_fn drain, void *ctx, uint32_t len, unsigned flags,
             unsigned *out_flags, uint32_t *full_len);
int vs_shutdown(struct vs_sock *s, unsigned how /* VS_SHUTDOWN_* bits */);
void vs_close(struct vs_sock *s);
int vs_set_buffer(struct vs_sock *s, uint32_t size);
int vs_take_error(struct vs_sock *s);

/* Readiness, for poll() */
int vs_readable(const struct vs_sock *s);
int vs_writable(const struct vs_sock *s);

/* The front end walks the sockets that changed after each call into the core. */
struct vs_sock *vs_core_next_dirty(struct vs_core *c, unsigned *ev);

int vs_port_in_use(struct vs_core *c, uint32_t port);
const char *vs_state_name(enum vs_state st);

#endif
