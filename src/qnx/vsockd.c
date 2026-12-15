/* SPDX-License-Identifier: Apache-2.0 */
/*
 * vsockd: the virtio-vsock driver for QNX OS 8.0, as a resource manager.
 *
 * It owns the virtio-vsock PCI device (QEMU's vhost-vsock-pci or
 * vhost-user-vsock-pci) and serves /dev/vsock. Each open of /dev/vsock is one
 * socket; libvsock turns socket(AF_VSOCK, ...), connect(), accept() and the
 * rest into devctl() and _IO_MSG messages on it, and read(), write(), poll()
 * and close() work on it directly.
 *
 * QNX-specific design:
 *   - One thread, no locks. The device interrupt arrives as a pulse on the
 *     resource manager's own channel (InterruptAttachEvent), next to client
 *     messages, so the protocol engine never runs concurrently with itself.
 *   - A call that must wait (read with no data, write with no credit, connect,
 *     accept) is not answered: the handler keeps the client's receive ID and
 *     replies when the packet that completes it arrives. The client is
 *     REPLY-blocked meanwhile and costs nothing. Ctrl-C reaches the unblock
 *     handler, which answers EINTR.
 *   - Messages are handled at the priority of the client that sent them
 *     (QNX priority inheritance); the interrupt pulse has its own priority
 *     (-i), so a real-time reader is served ahead of background load.
 *   - Security policy: with -p, listen() and connect() on a port are checked
 *     against the custom permission class "vsock" in the system security
 *     policy, per port (type vsock_port_<N>_t, else vsock_port_t).
 *   - Run under SLM; if it dies, SLM starts it again, it resets the device and
 *     clients reconnect.
 */
struct vsock_ocb;
#define IOFUNC_OCB_T struct vsock_ocb
#define RESMGR_OCB_T struct vsock_ocb

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/socket.h>
#include <secpol/secpol.h>

#include "virtio_pci.h"
#include "../core/vs_core.h"
#include "../../include/vsock/vm_sockets.h"

#define RX_QUEUE_SIZE 128
#define TX_QUEUE_SIZE 64
#define EV_QUEUE_SIZE 8
#define RX_BUF_SIZE 65536u
#define TX_BUF_SIZE 65536u
#define ADOPT_TIMEOUT_MS 5000u
#define TICK_MS 50


enum pkind { P_READ, P_WRITE, P_CONNECT, P_ACCEPT, P_RECVMSG, P_SENDMSG };

struct pending {
	struct pending *next;
	rcvid_t rcvid;
	enum pkind kind;
	uint32_t len, done;
	size_t msgoff;     /* where the client's data starts in its message */
	unsigned flags;    /* VS_SEND_* or VS_RECV_* */
};

struct vsock_ocb {
	iofunc_ocb_t hdr;
	struct vs_sock *s;
	iofunc_notify_t notify[3];
	struct pending *pend;
};

struct adopt {
	struct adopt *next;
	struct vs_sock *s;
	uint64_t token;
	pid_t pid;
	uint64_t deadline;
};

static struct {
	struct virtio_dev dev;
	struct vq rxq, txq, evq;
	int tx_id;              /* slot lent by tx_get */
	int tx_dirty;
	struct vs_core core;
	dispatch_t *dpp;
	int coid;
	int irq_id;
	struct sigevent irq_ev;
	struct adopt *adopts;
	uint64_t irqs, rx_dropped;
	uint64_t start_ms;
	int verbose;
	int port_policy;
	int irq_prio;
	secpol_permission_t *perm_listen, *perm_connect;
	uint64_t refused_policy;
} G;

static iofunc_attr_t attr;
static iofunc_mount_t mountpoint;
static iofunc_funcs_t ocb_funcs;
static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;

static void logv(const char *fmt, ...)
{
	va_list ap;
	if (!G.verbose)
		return;
	va_start(ap, fmt);
	fprintf(stderr, "vsockd: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "vsockd: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------ */
/* transport glue: the core borrows transmit slots from the tx queue   */
/* ------------------------------------------------------------------ */

static void tx_reclaim(void)
{
	uint16_t id;
	uint32_t len;
	while (vq_used_next(&G.txq, &id, &len))
		if (id < G.txq.size)
			G.txq.free_ids[G.txq.nfree++] = id;
}

static uint8_t *tp_tx_get(void *ctx, uint32_t *room)
{
	int id;
	(void)ctx;
	id = vq_tx_peek(&G.txq);
	if (id < 0) {
		tx_reclaim();
		id = vq_tx_peek(&G.txq);
		if (id < 0) {
			/* Ring full: ask for completion interrupts, then look once more
			 * (a completion may have landed before they were on). */
			vq_interrupts(&G.txq, 1);
			tx_reclaim();
			id = vq_tx_peek(&G.txq);
			if (id < 0)
				return NULL;
		}
	}
	G.tx_id = id;
	*room = TX_BUF_SIZE - VS_HDR_LEN;
	return G.txq.buf[id] + VS_HDR_LEN;
}

static void tp_tx_put(void *ctx, const struct vs_hdr *h)
{
	(void)ctx;
	vs_hdr_encode(h, G.txq.buf[G.tx_id]);
	vq_tx_submit(&G.txq, (uint16_t)G.tx_id, VS_HDR_LEN + h->len);
	G.tx_dirty = 1;
	if (G.verbose > 1)
		logv("tx %s %u:%u -> %llu:%u len %u flags %#x", vs_op_name(h->op), (unsigned)h->src_cid,
		     h->src_port, (unsigned long long)h->dst_cid, h->dst_port, h->len, h->flags);
}

static void tp_tx_kick(void *ctx)
{
	(void)ctx;
	if (G.tx_dirty) {
		G.tx_dirty = 0;
		vq_notify(&G.txq);
	}
}

/* ------------------------------------------------------------------ */
/* replies                                                             */
/* ------------------------------------------------------------------ */

static void reply_devctl(rcvid_t rcvid, const void *data, uint32_t n)
{
	struct _io_devctl_reply o;
	iov_t iov[2];
	memset(&o, 0, sizeof(o));
	o.nbytes = n;
	SETIOV(&iov[0], &o, sizeof(o));
	SETIOV(&iov[1], (void *)data, n);
	MsgReplyv(rcvid, EOK, iov, data ? 2 : 1);
}

static int drain_msgwrite(void *ctx, const uint8_t *src, uint32_t off, uint32_t n)
{
	struct pending *p = ctx;
	if (MsgWrite(p->rcvid, src, n, p->msgoff + off) < 0)
		return -1;
	return 0;
}

static int fill_msgread(void *ctx, uint8_t *dst, uint32_t off, uint32_t n)
{
	struct pending *p = ctx;
	if (MsgRead(p->rcvid, dst, n, p->msgoff + p->done + off) != (long)n)
		return -1;
	return 0;
}

static int sock_nonblock(struct vsock_ocb *o)
{
	return (o->hdr.ioflag & O_NONBLOCK) != 0;
}

static struct adopt *adopt_add(struct vs_sock *s, pid_t pid)
{
	struct adopt *a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	a->s = s;
	do {
		a->token = ((uint64_t)rand() << 33) ^ ((uint64_t)rand() << 11) ^ (uint64_t)rand() ^ now_ms();
	} while (a->token == 0);
	a->pid = pid;
	a->deadline = now_ms() + ADOPT_TIMEOUT_MS;
	a->next = G.adopts;
	G.adopts = a;
	return a;
}

/*
 * Try to finish one waiting call. Returns 1 if it is finished (and answered),
 * 0 if it must keep waiting.
 */
static int attempt(struct vsock_ocb *o, struct pending *p, int nonblock)
{
	struct vs_sock *s = o->s;
	long r;
	unsigned of;
	uint32_t full;
	int err;

	switch (p->kind) {
	case P_READ:
		r = vs_recv(s, drain_msgwrite, p, p->len, 0, &of, &full);
		if (r == -EAGAIN && !nonblock)
			return 0;
		if (r < 0)
			MsgError(p->rcvid, (int)-r);
		else
			MsgReply(p->rcvid, r, NULL, 0);
		return 1;

	case P_RECVMSG: {
		struct vsock_msg_reply rep;
		r = vs_recv(s, drain_msgwrite, p, p->len, p->flags, &of, &full);
		if (r == -EAGAIN && !nonblock)
			return 0;
		if (r < 0) {
			MsgError(p->rcvid, (int)-r);
			return 1;
		}
		memset(&rep, 0, sizeof(rep));
		rep.len = (int32_t)r;
		rep.flags = ((of & VS_RECV_TRUNC) ? MSG_TRUNC : 0) | ((of & VS_RECV_EOR) ? MSG_EOR : 0);
		rep.full_len = full;
		MsgReply(p->rcvid, EOK, &rep, sizeof(rep));
		return 1;
	}

	case P_WRITE:
	case P_SENDMSG: {
		if (s->type == VS_TYPE_SEQPACKET && p->len > VS_MAX_SEQ_MSG) {
			MsgError(p->rcvid, EMSGSIZE);
			return 1;
		}
		while (p->done < p->len || (p->len == 0 && p->done == 0)) {
			r = vs_send(s, fill_msgread, p, p->len - p->done, p->flags);
			if (r == -EAGAIN)
				break;
			if (r < 0) {
				if (p->done > 0 && s->type == VS_TYPE_STREAM)
					goto done;
				MsgError(p->rcvid, (int)-r);
				return 1;
			}
			p->done += (uint32_t)r;
			if (p->len == 0)
				goto done;
		}
		if (p->done < p->len) {
			/* SEQPACKET messages are all or nothing for a non-blocking caller only
			 * when nothing has gone out yet. */
			if (!nonblock || (s->type == VS_TYPE_SEQPACKET && p->done > 0))
				return 0;
			if (p->done == 0) {
				MsgError(p->rcvid, EAGAIN);
				return 1;
			}
		}
	done:
		if (p->kind == P_SENDMSG) {
			struct vsock_msg_reply rep;
			memset(&rep, 0, sizeof(rep));
			rep.len = (int32_t)p->done;
			MsgReply(p->rcvid, EOK, &rep, sizeof(rep));
		} else {
			MsgReply(p->rcvid, p->done, NULL, 0);
		}
		return 1;
	}

	case P_CONNECT:
		if (s->state == VS_S_CONNECTING)
			return 0;
		if (s->state == VS_S_CONNECTED) {
			reply_devctl(p->rcvid, NULL, 0);
		} else {
			err = vs_take_error(s);
			MsgError(p->rcvid, err ? err : ECONNREFUSED);
		}
		return 1;

	case P_ACCEPT: {
		struct vs_sock *c = vs_accept(s, &err);
		struct vsock_dcmd_accept acc;
		struct adopt *a;
		struct _msg_info info;
		if (!c) {
			if (err == EAGAIN && !nonblock)
				return 0;
			MsgError(p->rcvid, err);
			return 1;
		}
		if (MsgInfo(p->rcvid, &info) != 0 || !(a = adopt_add(c, info.pid))) {
			vs_close(c);
			MsgError(p->rcvid, ENOMEM);
			return 1;
		}
		memset(&acc, 0, sizeof(acc));
		acc.token = a->token;
		acc.peer.cid = (uint32_t)c->peer_cid;
		acc.peer.port = c->peer_port;
		reply_devctl(p->rcvid, &acc, sizeof(acc));
		return 1;
	}
	}
	return 1;
}

static void pend_add(struct vsock_ocb *o, struct pending *p)
{
	struct pending *n = malloc(sizeof(*n)), **pp;
	if (!n) {
		MsgError(p->rcvid, ENOMEM);
		return;
	}
	*n = *p;
	n->next = NULL;
	for (pp = &o->pend; *pp; pp = &(*pp)->next)
		;
	*pp = n;
}

/* Retry every waiting call on this socket, in arrival order. */
static void retry(struct vsock_ocb *o)
{
	struct pending **pp = &o->pend, *p;
	while ((p = *pp) != NULL) {
		if (attempt(o, p, 0)) {
			*pp = p->next;
			free(p);
		} else {
			pp = &p->next;
		}
	}
}

static void notify(struct vsock_ocb *o)
{
	if (!o->s)
		return;
	if (vs_readable(o->s) && IOFUNC_NOTIFY_INPUT_CHECK(o->notify, 1, 0))
		iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_INPUT);
	if (vs_writable(o->s) && IOFUNC_NOTIFY_OUTPUT_CHECK(o->notify, 1))
		iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_OUTPUT);
}

static void process_dirty(void)
{
	struct vs_sock *s;
	unsigned ev;
	while ((s = vs_core_next_dirty(&G.core, &ev)) != NULL) {
		struct vsock_ocb *o = s->owner;
		if (!o)
			continue;
		retry(o);
		notify(o);
	}
}

/* ------------------------------------------------------------------ */
/* device events                                                       */
/* ------------------------------------------------------------------ */

static void service_device(void)
{
	uint16_t id;
	uint32_t len;
	int rx_posted = 0, ev_posted = 0;

	vs_core_set_time(&G.core, now_ms());
	while (vq_used_next(&G.rxq, &id, &len)) {
		if (id >= G.rxq.size)
			continue;
		if (len > G.rxq.buf_size)
			len = G.rxq.buf_size;
		vs_core_rx(&G.core, G.rxq.buf[id], len);
		vq_repost(&G.rxq, id);
		rx_posted = 1;
	}
	if (rx_posted)
		vq_notify(&G.rxq);
	tx_reclaim();
	if (G.txq.nfree > 0)
		vq_interrupts(&G.txq, 0); /* room again: completions are collected lazily */
	vs_core_tx_space(&G.core);
	while (vq_used_next(&G.evq, &id, &len)) {
		if (id < G.evq.size && len >= VS_EVENT_LEN) {
			const uint8_t *e = G.evq.buf[id];
			uint32_t ev = (uint32_t)e[0] | ((uint32_t)e[1] << 8) | ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
			if (ev == VS_EVENT_TRANSPORT_RESET) {
				uint64_t cid = virtio_cfg_read64(&G.dev, 0);
				fprintf(stderr, "vsockd: transport reset, guest CID now %llu\n", (unsigned long long)cid);
				vs_core_transport_reset(&G.core, cid);
			}
		}
		if (id < G.evq.size) {
			vq_repost(&G.evq, id);
			ev_posted = 1;
		}
	}
	if (ev_posted)
		vq_notify(&G.evq);
	process_dirty();
}

static int irq_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
	(void)ctp, (void)code, (void)flags, (void)handle;
	G.irqs++;
	if (!G.dev.msix)
		(void)virtio_isr(&G.dev); /* reading it acknowledges INTx; MSI-X needs no read */
	service_device();
	InterruptUnmask(G.dev.irq, G.irq_id);
	return 0;
}

static int tick_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
	struct adopt **pp, *a;
	uint64_t now = now_ms();
	(void)ctp, (void)code, (void)flags, (void)handle;
	vs_core_set_time(&G.core, now);
	vs_core_tick(&G.core);
	for (pp = &G.adopts; (a = *pp) != NULL;) {
		if (now >= a->deadline) {
			*pp = a->next;
			vs_close(a->s);
			free(a);
		} else {
			pp = &a->next;
		}
	}
	/* a missed interrupt can never stall the queues for long */
	service_device();
	return 0;
}

/* ------------------------------------------------------------------ */
/* resource manager handlers                                           */
/* ------------------------------------------------------------------ */

static struct vsock_ocb *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *a)
{
	(void)ctp, (void)a;
	return calloc(1, sizeof(struct vsock_ocb));
}

static void ocb_free(struct vsock_ocb *o)
{
	free(o);
}

static int port_allowed(resmgr_context_t *ctp, secpol_permission_t *perm, uint32_t port)
{
	char name[48];
	uint32_t t;
	if (!G.port_policy)
		return 1;
	snprintf(name, sizeof(name), "vsock_port_%u_t", port);
	t = secpol_get_type_id(NULL, name);
	if (t == SECPOL_INVALID_TYPE)
		t = secpol_get_type_id(NULL, "vsock_port_t");
	if (t == SECPOL_INVALID_TYPE)
		t = secpol_type_id();
	if (perm && secpol_check_permission(&ctp->info, t, perm) == 0)
		return 1;
	G.refused_policy++;
	fprintf(stderr, "vsockd: refused pid %d: no vsock %s permission for port %u\n", ctp->info.pid,
	        perm == G.perm_listen ? "listen" : "connect", port);
	return 0;
}

static void fill_stats(struct vsock_stats *st)
{
	struct vs_sock *s;
	memset(st, 0, sizeof(*st));
	st->guest_cid = G.core.cid;
	st->features_lo = (uint32_t)G.dev.features;
	st->features_hi = (uint32_t)(G.dev.features >> 32);
	for (s = G.core.socks; s; s = s->next) {
		st->sockets++;
		if (s->state == VS_S_CONNECTED)
			st->connections++;
		if (s->state == VS_S_LISTEN)
			st->listeners++;
	}
	st->rx_pkts = G.core.st.rx_pkts;
	st->tx_pkts = G.core.st.tx_pkts;
	st->rx_bytes = G.core.st.rx_bytes;
	st->tx_bytes = G.core.st.tx_bytes;
	st->rx_rst = G.core.st.rx_rst;
	st->tx_rst = G.core.st.tx_rst;
	st->credit_updates_tx = G.core.st.credit_updates_tx;
	st->credit_requests_tx = G.core.st.credit_requests_tx;
	st->refused_policy = G.refused_policy;
	st->refused_no_listener = G.core.st.refused_no_listener;
	st->transport_resets = G.core.st.transport_resets;
	st->irqs = G.irqs;
	st->tx_ring_full = G.core.st.tx_ring_full;
	st->rx_dropped = G.core.st.rx_bad + G.core.st.rx_wrong_cid + G.core.st.rx_overflow;
	st->rx_queue_size = G.rxq.size;
	st->tx_queue_size = G.txq.size;
	st->driver_pid = (uint32_t)getpid();
	st->driver_prio = (uint32_t)G.irq_prio;
	st->uptime_ms = now_ms() - G.start_ms;
	st->msix = (uint32_t)G.dev.msix;
	st->notify_skipped = G.txq.notify_skipped + G.rxq.notify_skipped;
	st->notified = G.txq.notified + G.rxq.notified;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, struct vsock_ocb *o)
{
	void *data = _DEVCTL_DATA(msg->i);
	unsigned dcmd = msg->i.dcmd;
	size_t inlen = msg->i.nbytes;
	int st, r;
	struct pending p;

	st = iofunc_devctl_default(ctp, msg, &o->hdr);
	if (st != _RESMGR_DEFAULT)
		return st;
	vs_core_set_time(&G.core, now_ms());
	memset(&msg->o, 0, sizeof(msg->o));

#define NEED_IN(t)                                                               \
	do {                                                                     \
		if (inlen < sizeof(t) || ctp->size < sizeof(msg->i) + sizeof(t)) \
			return EINVAL;                                           \
	} while (0)
#define REPLY_OUT(ptr, n)                                                        \
	do {                                                                     \
		msg->o.nbytes = (n);                                             \
		memmove(_DEVCTL_DATA(msg->o), (ptr), (n));                       \
		return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + (n));          \
	} while (0)

	switch (dcmd) {
	case VSOCK_DCMD_IDENT: {
		uint32_t magic = VSOCK_IDENT_MAGIC;
		REPLY_OUT(&magic, sizeof(magic));
	}
	case IOCTL_VM_SOCKETS_GET_LOCAL_CID: {
		uint32_t cid = (uint32_t)G.core.cid;
		REPLY_OUT(&cid, sizeof(cid));
	}
	case VSOCK_DCMD_STATS: {
		struct vsock_stats stt;
		fill_stats(&stt);
		if (ctp->msg_max_size < sizeof(msg->o) + sizeof(stt)) {
			reply_devctl(ctp->rcvid, &stt, sizeof(stt));
			return _RESMGR_NOREPLY;
		}
		REPLY_OUT(&stt, sizeof(stt));
	}
	case VSOCK_DCMD_SOCKET: {
		int32_t type;
		NEED_IN(int32_t);
		memcpy(&type, data, sizeof(type));
		if (o->s)
			return EISCONN;
		type &= 0xff;
		if (type != SOCK_STREAM && type != SOCK_SEQPACKET)
			return EPROTOTYPE;
		o->s = vs_socket(&G.core, type == SOCK_STREAM ? VS_TYPE_STREAM : VS_TYPE_SEQPACKET, &r);
		if (!o->s)
			return r;
		o->s->owner = o;
		return EOK;
	}
	case VSOCK_DCMD_ADOPT: {
		uint64_t token;
		struct adopt **pp, *a;
		NEED_IN(uint64_t);
		memcpy(&token, data, sizeof(token));
		if (o->s)
			return EISCONN;
		for (pp = &G.adopts; (a = *pp) != NULL; pp = &a->next) {
			if (a->token == token && a->pid == ctp->info.pid) {
				*pp = a->next;
				o->s = a->s;
				o->s->owner = o;
				free(a);
				notify(o);
				return EOK;
			}
		}
		return ENOENT;
	}
	}

	if (!o->s)
		return ENOTSOCK;

	switch (dcmd) {
	case VSOCK_DCMD_BIND: {
		struct vsock_dcmd_addr a;
		NEED_IN(struct vsock_dcmd_addr);
		memcpy(&a, data, sizeof(a));
		if (a.cid != VMADDR_CID_ANY && a.cid != (uint32_t)G.core.cid)
			return EADDRNOTAVAIL;
		r = vs_bind(o->s, a.port);
		return r < 0 ? -r : EOK;
	}
	case VSOCK_DCMD_LISTEN: {
		int32_t backlog;
		NEED_IN(int32_t);
		memcpy(&backlog, data, sizeof(backlog));
		if (o->s->state != VS_S_LISTEN && o->s->bound && !port_allowed(ctp, G.perm_listen, o->s->local_port))
			return EACCES;
		r = vs_listen(o->s, backlog > 0 ? (backlog > 128 ? 128 : backlog) : 16);
		return r < 0 ? -r : EOK;
	}
	case VSOCK_DCMD_CONNECT: {
		struct vsock_dcmd_addr a;
		NEED_IN(struct vsock_dcmd_addr);
		memcpy(&a, data, sizeof(a));
		if (o->s->state == VS_S_INIT && !port_allowed(ctp, G.perm_connect, a.port))
			return EACCES;
		r = vs_connect(o->s, a.cid, a.port);
		if (r != -EINPROGRESS)
			return -r;
		if (sock_nonblock(o))
			return EINPROGRESS;
		memset(&p, 0, sizeof(p));
		p.rcvid = ctp->rcvid;
		p.kind = P_CONNECT;
		pend_add(o, &p);
		return _RESMGR_NOREPLY;
	}
	case VSOCK_DCMD_ACCEPT:
		memset(&p, 0, sizeof(p));
		p.rcvid = ctp->rcvid;
		p.kind = P_ACCEPT;
		if (!attempt(o, &p, sock_nonblock(o)))
			pend_add(o, &p);
		return _RESMGR_NOREPLY;
	case VSOCK_DCMD_SHUTDOWN: {
		int32_t how;
		unsigned bits = 0;
		NEED_IN(int32_t);
		memcpy(&how, data, sizeof(how));
		if (how == SHUT_RD || how == SHUT_RDWR)
			bits |= VS_SHUTDOWN_RCV;
		if (how == SHUT_WR || how == SHUT_RDWR)
			bits |= VS_SHUTDOWN_SEND;
		if (!bits)
			return EINVAL;
		r = vs_shutdown(o->s, bits);
		return r < 0 ? -r : EOK;
	}
	case VSOCK_DCMD_NAMES: {
		struct vsock_dcmd_names n;
		memset(&n, 0, sizeof(n));
		n.local.cid = (uint32_t)G.core.cid;
		n.local.port = o->s->bound ? o->s->local_port : VMADDR_PORT_ANY;
		if (o->s->state == VS_S_CONNECTED || o->s->state == VS_S_CONNECTING || o->s->state == VS_S_CLOSED) {
			n.peer.cid = (uint32_t)o->s->peer_cid;
			n.peer.port = o->s->peer_port;
		} else {
			n.peer.cid = VMADDR_CID_ANY;
			n.peer.port = VMADDR_PORT_ANY;
		}
		REPLY_OUT(&n, sizeof(n));
	}
	case VSOCK_DCMD_GETOPT: {
		struct vsock_dcmd_opt op;
		NEED_IN(struct vsock_dcmd_opt);
		memcpy(&op, data, sizeof(op));
		if (op.level == SOL_SOCKET) {
			switch (op.name) {
			case SO_ERROR: op.value = vs_take_error(o->s); break;
			case SO_TYPE: op.value = o->s->type == VS_TYPE_STREAM ? SOCK_STREAM : SOCK_SEQPACKET; break;
			case SO_RCVBUF: op.value = o->s->buf_alloc; break;
			case SO_SNDBUF: op.value = o->s->peer_buf_alloc; break;
			case SO_ACCEPTCONN: op.value = o->s->state == VS_S_LISTEN; break;
			default: return ENOPROTOOPT;
			}
		} else if (op.level == AF_VSOCK) {
			switch (op.name) {
			case SO_VM_SOCKETS_BUFFER_SIZE: op.value = o->s->buf_alloc; break;
			case SO_VM_SOCKETS_BUFFER_MIN_SIZE: op.value = VS_MIN_BUF; break;
			case SO_VM_SOCKETS_BUFFER_MAX_SIZE: op.value = VS_MAX_BUF; break;
			case SO_VM_SOCKETS_CONNECT_TIMEOUT: op.value = (int64_t)o->s->connect_timeout * 1000; break;
			default: return ENOPROTOOPT;
			}
		} else {
			return ENOPROTOOPT;
		}
		REPLY_OUT(&op, sizeof(op));
	}
	case VSOCK_DCMD_SETOPT: {
		struct vsock_dcmd_opt op;
		NEED_IN(struct vsock_dcmd_opt);
		memcpy(&op, data, sizeof(op));
		if ((op.level == SOL_SOCKET && op.name == SO_RCVBUF) ||
		    (op.level == AF_VSOCK && op.name == SO_VM_SOCKETS_BUFFER_SIZE)) {
			r = vs_set_buffer(o->s, op.value < 0 ? 0 : (op.value > VS_MAX_BUF ? VS_MAX_BUF : (uint32_t)op.value));
			return r < 0 ? -r : EOK;
		}
		if (op.level == AF_VSOCK && op.name == SO_VM_SOCKETS_CONNECT_TIMEOUT) {
			int64_t ms = op.value / 1000; /* microseconds in, as on Linux */
			o->s->connect_timeout = ms < 1 ? 1 : (ms > 600000 ? 600000 : (uint32_t)ms);
			return EOK;
		}
		if (op.level == AF_VSOCK && (op.name == SO_VM_SOCKETS_BUFFER_MIN_SIZE ||
		                             op.name == SO_VM_SOCKETS_BUFFER_MAX_SIZE))
			return EOK;
		return ENOPROTOOPT;
	}
	default:
		return ENOTTY;
	}
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, struct vsock_ocb *o)
{
	struct pending p;
	int st = iofunc_read_verify(ctp, msg, &o->hdr, NULL);
	if (st != EOK)
		return st;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;
	if (!o->s)
		return ENOTCONN;
	vs_core_set_time(&G.core, now_ms());
	memset(&p, 0, sizeof(p));
	p.rcvid = ctp->rcvid;
	p.kind = P_READ;
	p.len = (uint32_t)msg->i.nbytes;
	p.msgoff = 0;
	if (!attempt(o, &p, sock_nonblock(o)))
		pend_add(o, &p);
	return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, struct vsock_ocb *o)
{
	struct pending p;
	int st = iofunc_write_verify(ctp, msg, &o->hdr, NULL);
	if (st != EOK)
		return st;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;
	if (!o->s)
		return ENOTCONN;
	vs_core_set_time(&G.core, now_ms());
	memset(&p, 0, sizeof(p));
	p.rcvid = ctp->rcvid;
	p.kind = P_WRITE;
	p.len = (uint32_t)_IO_WRITE_GET_NBYTES(msg);
	p.msgoff = ctp->offset + sizeof(msg->i);
	p.flags = VS_SEND_EOM; /* each write() is one SEQPACKET message */
	if (!attempt(o, &p, sock_nonblock(o)))
		pend_add(o, &p);
	return _RESMGR_NOREPLY;
}

static int io_msg(resmgr_context_t *ctp, io_msg_t *msg, struct vsock_ocb *o)
{
	struct vsock_msg_hdr h;
	struct pending p;
	int nonblock;
	if (ctp->size < sizeof(h))
		return EINVAL;
	memcpy(&h, msg, sizeof(h));
	if (h.io.mgrid != VSOCK_MSG_MGRID)
		return ENOSYS;
	if (!o->s)
		return ENOTCONN;
	vs_core_set_time(&G.core, now_ms());
	nonblock = sock_nonblock(o) || (h.flags & MSG_DONTWAIT);
	memset(&p, 0, sizeof(p));
	p.rcvid = ctp->rcvid;
	p.len = h.len;
	if (h.io.subtype == VSOCK_MSG_SEND) {
		p.kind = P_SENDMSG;
		p.msgoff = ctp->offset + sizeof(h);
		p.flags = VS_SEND_EOM | ((h.flags & MSG_EOR) ? VS_SEND_EOR : 0);
	} else if (h.io.subtype == VSOCK_MSG_RECV) {
		p.kind = P_RECVMSG;
		p.msgoff = sizeof(struct vsock_msg_reply);
		p.flags = (h.flags & MSG_PEEK) ? VS_RECV_PEEK : 0;
	} else {
		return ENOSYS;
	}
	if (!attempt(o, &p, nonblock))
		pend_add(o, &p);
	return _RESMGR_NOREPLY;
}

static int io_notify(resmgr_context_t *ctp, io_notify_t *msg, struct vsock_ocb *o)
{
	int trig = 0;
	if (!o->s) {
		trig = _NOTIFY_COND_OUTPUT;
	} else {
		if (vs_readable(o->s))
			trig |= _NOTIFY_COND_INPUT;
		if (vs_writable(o->s))
			trig |= _NOTIFY_COND_OUTPUT;
	}
	return iofunc_notify(ctp, msg, o->notify, trig, NULL, NULL);
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, struct vsock_ocb *o)
{
	struct pending **pp = &o->pend, *p;
	(void)ctp, (void)msg;
	while ((p = *pp) != NULL) {
		struct _msg_info info;
		if (MsgInfo(p->rcvid, &info) == -1 || (info.flags & _NTO_MI_UNBLOCK_REQ)) {
			if ((p->kind == P_WRITE) && p->done > 0)
				MsgReply(p->rcvid, p->done, NULL, 0);
			else
				MsgError(p->rcvid, EINTR);
			*pp = p->next;
			free(p);
		} else {
			pp = &p->next;
		}
	}
	return _RESMGR_NOREPLY;
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, struct vsock_ocb *o)
{
	struct pending *p, *n;
	vs_core_set_time(&G.core, now_ms());
	for (p = o->pend; p; p = n) {
		n = p->next;
		MsgError(p->rcvid, EBADF);
		free(p);
	}
	o->pend = NULL;
	iofunc_notify_remove(ctp, o->notify);
	if (o->s) {
		vs_close(o->s);
		o->s = NULL;
	}
	return iofunc_close_ocb_default(ctp, reserved, &o->hdr);
}

/* ------------------------------------------------------------------ */
/* start-up                                                            */
/* ------------------------------------------------------------------ */

static void usage(void)
{
	fprintf(stderr,
	        "usage: vsockd [-p] [-i prio] [-n index] [-v]\n"
	        "  -p        check listen/connect per port against the security policy\n"
	        "  -i prio   priority of the interrupt pulse (default 21)\n"
	        "  -n index  use the n-th virtio-vsock device (default 0)\n"
	        "  -v        verbose; -vv logs every packet sent\n");
	exit(2);
}

int main(int argc, char **argv)
{
	char err[256];
	resmgr_attr_t rattr;
	dispatch_context_t *ctp;
	int c, irq_code, tick_code, id;
	unsigned index = 0;
	uint64_t cid;
	struct sigevent tick_ev;
	timer_t timer;
	struct itimerspec its;
	struct vs_transport tp = {tp_tx_get, tp_tx_put, tp_tx_kick, NULL};
	uint64_t want = (1ull << VS_F_VERSION_1) | (1ull << VS_F_STREAM) | (1ull << VS_F_SEQPACKET);

	G.irq_prio = 21;
	while ((c = getopt(argc, argv, "pi:n:v")) != -1) {
		switch (c) {
		case 'p': G.port_policy = 1; break;
		case 'i': G.irq_prio = atoi(optarg); break;
		case 'n': index = (unsigned)atoi(optarg); break;
		case 'v': G.verbose++; break;
		default: usage();
		}
	}
	G.start_ms = now_ms();
	srand((unsigned)(now_ms() ^ (uint64_t)getpid()));

	/* PCI configuration access on x86 uses I/O ports: this thread needs I/O
	 * privilege (ability "io"; ThreadCtl in the QNX C library reference). */
	if (ThreadCtl(_NTO_TCTL_IO, 0) == -1 &&
	    ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_1) == -1)
		die("ThreadCtl(_NTO_TCTL_IO): %s", strerror(errno));

	/* The device: reset, features, three queues, then DRIVER_OK (3.1.1). */
	if (virtio_pci_open(&G.dev, VIRTIO_ID_VSOCK, index, err, sizeof(err)) != 0)
		die("%s", err);
	if (virtio_reset(&G.dev) != 0)
		die("device did not reset");
	if (virtio_negotiate(&G.dev, want, err, sizeof(err)) != 0)
		die("%s", err);
	if (virtio_vq_setup(&G.dev, &G.rxq, VS_VQ_RX, RX_QUEUE_SIZE, RX_BUF_SIZE, err, sizeof(err)) != 0 ||
	    virtio_vq_setup(&G.dev, &G.txq, VS_VQ_TX, TX_QUEUE_SIZE, TX_BUF_SIZE, err, sizeof(err)) != 0 ||
	    virtio_vq_setup(&G.dev, &G.evq, VS_VQ_EVENT, EV_QUEUE_SIZE, 64, err, sizeof(err)) != 0) {
		virtio_set_status(&G.dev, VS_STATUS_FAILED);
		die("%s", err);
	}
	cid = virtio_cfg_read64(&G.dev, 0);
	vs_core_init(&G.core, cid, &tp, G.dev.features);
	vq_post_all_rx(&G.rxq);
	vq_post_all_rx(&G.evq);
	vq_interrupts(&G.txq, 0); /* transmit completions are collected lazily */
	virtio_set_status(&G.dev, VS_STATUS_DRIVER_OK);
	vq_notify(&G.rxq);
	vq_notify(&G.evq);

	/* The resource manager. */
	G.dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
	if (!G.dpp)
		die("dispatch_create_channel: %s", strerror(errno));
	memset(&rattr, 0, sizeof(rattr));
	rattr.nparts_max = 4;
	rattr.msg_max_size = 4096;
	iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
	io_funcs.read = io_read;
	io_funcs.write = io_write;
	io_funcs.devctl = io_devctl;
	io_funcs.msg = io_msg;
	io_funcs.notify = io_notify;
	io_funcs.unblock = io_unblock;
	io_funcs.close_ocb = io_close_ocb;
	ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
	ocb_funcs.ocb_calloc = ocb_calloc;
	ocb_funcs.ocb_free = ocb_free;
	mountpoint.funcs = &ocb_funcs;
	mountpoint.conf = IOFUNC_PC_ACL;
	iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
	attr.mount = &mountpoint;

	G.perm_listen = secpol_get_permission(NULL, "vsock", "listen", 0);
	G.perm_connect = secpol_get_permission(NULL, "vsock", "connect", 0);
	id = secpol_resmgr_attach(NULL, G.dpp, &rattr, "/dev/vsock", _FTYPE_ANY, 0, &connect_funcs, &io_funcs,
	                          &attr, NULL);
	if (id == -1)
		die("attach /dev/vsock: %s", strerror(errno));

	irq_code = pulse_attach(G.dpp, MSG_FLAG_ALLOC_PULSE, 0, irq_pulse, NULL);
	tick_code = pulse_attach(G.dpp, MSG_FLAG_ALLOC_PULSE, 0, tick_pulse, NULL);
	G.coid = message_connect(G.dpp, MSG_FLAG_SIDE_CHANNEL);
	if (irq_code < 0 || tick_code < 0 || G.coid < 0)
		die("pulse setup: %s", strerror(errno));

	SIGEV_PULSE_INIT(&G.irq_ev, G.coid, G.irq_prio, irq_code, 0);
	if (G.dev.irq < 0)
		die("no interrupt for the device");
	G.irq_id = InterruptAttachEvent(G.dev.irq, &G.irq_ev, _NTO_INTR_FLAGS_TRK_MSK);
	if (G.irq_id == -1)
		die("InterruptAttachEvent(%d): %s", G.dev.irq, strerror(errno));

	SIGEV_PULSE_INIT(&tick_ev, G.coid, SIGEV_PULSE_PRIO_INHERIT, tick_code, 0);
	if (timer_create(CLOCK_MONOTONIC, &tick_ev, &timer) == -1)
		die("timer_create: %s", strerror(errno));
	its.it_value.tv_sec = 0;
	its.it_value.tv_nsec = TICK_MS * 1000000L;
	its.it_interval = its.it_value;
	timer_settime(timer, 0, &its, NULL);

	fprintf(stderr,
	        "vsockd: virtio-vsock at PCI %u:%u.%u, %s irq %d, guest CID %llu, features %#llx%s, "
	        "/dev/vsock ready%s\n",
	        (unsigned)PCI_BUS(G.dev.bdf), (unsigned)PCI_DEV(G.dev.bdf), (unsigned)PCI_FUNC(G.dev.bdf),
	        G.dev.msix ? "MSI-X" : "INTx", G.dev.irq,
	        (unsigned long long)cid, (unsigned long long)G.dev.features,
	        (G.dev.features & (1ull << VS_F_SEQPACKET)) ? " (stream + seqpacket)" : " (stream)",
	        G.port_policy ? ", per-port policy on" : "");

	ctp = dispatch_context_alloc(G.dpp);
	if (!ctp)
		die("dispatch_context_alloc: %s", strerror(errno));
	for (;;) {
		dispatch_context_t *n = dispatch_block(ctp);
		if (!n) {
			if (errno == EINTR)
				continue;
			die("dispatch_block: %s", strerror(errno));
		}
		ctp = n;
		dispatch_handler(ctp);
		process_dirty();
	}
	return 0;
}
