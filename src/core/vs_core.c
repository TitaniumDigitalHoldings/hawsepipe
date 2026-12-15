/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The vsock connection engine (see vs_core.h). Every rule here follows OASIS
 * VIRTIO 1.2, section 5.10.6 "Device Operation":
 *   - a connection is a (local CID, local port, peer CID, peer port) tuple;
 *   - REQUEST opens it, RESPONSE accepts it, RST refuses or ends it;
 *   - SHUTDOWN says a side will send or receive no more, and the peer answers
 *     a full SHUTDOWN with RST;
 *   - RW carries data, and every packet carries buf_alloc and fwd_cnt, so a
 *     sender never puts more in flight than the receiver has room for;
 *   - CREDIT_REQUEST asks for, and CREDIT_UPDATE gives, the latest credit.
 */
#include "vs_core.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const char *const state_names[] = {
	"INIT", "LISTEN", "CONNECTING", "CONNECTED", "CLOSING", "CLOSED",
};

const char *vs_state_name(enum vs_state st)
{
	return (unsigned)st < sizeof(state_names) / sizeof(state_names[0]) ? state_names[st] : "?";
}

void vs_core_init(struct vs_core *c, uint64_t cid, const struct vs_transport *tp, uint64_t features)
{
	memset(c, 0, sizeof(*c));
	c->cid = cid;
	c->tp = *tp;
	c->features = features;
	c->max_socks = 4096;
	c->next_ephemeral = VS_EPHEMERAL_FIRST;
}

void vs_core_set_time(struct vs_core *c, uint64_t now_ms)
{
	c->now = now_ms;
}

/* ------------------------------------------------------------------ */
/* changes for the front end                                           */
/* ------------------------------------------------------------------ */

static void mark(struct vs_sock *s, unsigned ev)
{
	struct vs_core *c = s->core;
	s->dirty |= ev;
	if (!s->on_dirty) {
		s->on_dirty = 1;
		s->dirty_next = NULL;
		if (c->dirty_tail)
			c->dirty_tail->dirty_next = s;
		else
			c->dirty_head = s;
		c->dirty_tail = s;
	}
}

struct vs_sock *vs_core_next_dirty(struct vs_core *c, unsigned *ev)
{
	struct vs_sock *s = c->dirty_head;
	if (!s)
		return NULL;
	c->dirty_head = s->dirty_next;
	if (!c->dirty_head)
		c->dirty_tail = NULL;
	s->on_dirty = 0;
	*ev = s->dirty;
	s->dirty = 0;
	return s;
}

static void unmark(struct vs_sock *s)
{
	struct vs_core *c = s->core;
	struct vs_sock **pp, *prev = NULL;
	if (!s->on_dirty)
		return;
	for (pp = &c->dirty_head; *pp; prev = *pp, pp = &(*pp)->dirty_next) {
		if (*pp == s) {
			*pp = s->dirty_next;
			if (c->dirty_tail == s)
				c->dirty_tail = prev;
			break;
		}
	}
	s->on_dirty = 0;
	s->dirty = 0;
}

/* ------------------------------------------------------------------ */
/* transmit                                                            */
/* ------------------------------------------------------------------ */

static void fill_common(const struct vs_core *c, struct vs_hdr *h, uint16_t type, uint16_t op,
                        uint32_t src_port, uint64_t dst_cid, uint32_t dst_port)
{
	memset(h, 0, sizeof(*h));
	h->src_cid = c->cid;
	h->dst_cid = dst_cid;
	h->src_port = src_port;
	h->dst_port = dst_port;
	h->type = type;
	h->op = op;
}

static void count_tx(struct vs_core *c, const struct vs_hdr *h)
{
	c->st.tx_pkts++;
	c->st.tx_bytes += h->len;
	if (h->op == VS_OP_RST)
		c->st.tx_rst++;
	else if (h->op == VS_OP_CREDIT_UPDATE)
		c->st.credit_updates_tx++;
	else if (h->op == VS_OP_CREDIT_REQUEST)
		c->st.credit_requests_tx++;
}

/* Send a packet with no payload now, or queue it until the ring has room. */
static void send_ctrl(struct vs_core *c, const struct vs_hdr *h)
{
	uint32_t room;
	uint8_t *slot;
	if (c->ctrl_count == 0 && (slot = c->tp.tx_get(c->tp.ctx, &room)) != NULL) {
		(void)slot;
		c->tp.tx_put(c->tp.ctx, h);
		count_tx(c, h);
		c->tp.tx_kick(c->tp.ctx);
		return;
	}
	if (c->ctrl_count == VS_CTRL_QUEUE) {
		c->st.ctrl_dropped++;
		return;
	}
	c->ctrl[(c->ctrl_head + c->ctrl_count) % VS_CTRL_QUEUE] = *h;
	c->ctrl_count++;
	c->st.tx_ring_full++;
}

static void sock_hdr(struct vs_sock *s, struct vs_hdr *h, uint16_t op)
{
	fill_common(s->core, h, s->type, op, s->local_port, s->peer_cid, s->peer_port);
	h->buf_alloc = s->buf_alloc;
	h->fwd_cnt = s->fwd_cnt;
	s->last_fwd_sent = s->fwd_cnt;
}

static void sock_ctrl(struct vs_sock *s, uint16_t op, uint32_t flags)
{
	struct vs_hdr h;
	sock_hdr(s, &h, op);
	h.flags = flags;
	send_ctrl(s->core, &h);
}

/* RST in answer to a packet that matches no connection: swap the addresses. */
static void reply_rst(struct vs_core *c, const struct vs_hdr *in)
{
	struct vs_hdr h;
	if (in->op == VS_OP_RST)
		return; /* never answer RST with RST */
	fill_common(c, &h, in->type, VS_OP_RST, in->dst_port, in->src_cid, in->src_port);
	send_ctrl(c, &h);
}

void vs_core_tx_space(struct vs_core *c)
{
	struct vs_sock *s;
	uint32_t room;
	int sent = 0;
	while (c->ctrl_count > 0 && c->tp.tx_get(c->tp.ctx, &room) != NULL) {
		struct vs_hdr *h = &c->ctrl[c->ctrl_head];
		c->tp.tx_put(c->tp.ctx, h);
		count_tx(c, h);
		c->ctrl_head = (c->ctrl_head + 1) % VS_CTRL_QUEUE;
		c->ctrl_count--;
		sent = 1;
	}
	if (sent)
		c->tp.tx_kick(c->tp.ctx);
	if (c->ctrl_count == 0) {
		for (s = c->socks; s; s = s->next) {
			if (s->want_out) {
				s->want_out = 0;
				mark(s, VS_EV_OUT);
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* sockets                                                             */
/* ------------------------------------------------------------------ */

static struct vs_sock *sock_new(struct vs_core *c, uint16_t type)
{
	struct vs_sock *s;
	if (c->nsocks >= c->max_socks)
		return NULL;
	s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->core = c;
	s->type = type;
	s->state = VS_S_INIT;
	s->buf_alloc = VS_DEFAULT_BUF;
	s->connect_timeout = VS_CONNECT_TIMEOUT;
	s->local_port = VMADDR_PORT_NONE;
	s->next = c->socks;
	if (c->socks)
		c->socks->prev = s;
	c->socks = s;
	c->nsocks++;
	return s;
}

static void free_rx(struct vs_sock *s)
{
	struct vs_chunk *k = s->rx_head, *n;
	for (; k; k = n) {
		n = k->next;
		free(k);
	}
	s->rx_head = s->rx_tail = NULL;
	s->rx_bytes = 0;
	s->rx_msgs = 0;
}

static void sock_free(struct vs_sock *s)
{
	struct vs_core *c = s->core;
	unmark(s);
	free_rx(s);
	if (s->parent) {
		/* still in its listener's accept queue: take it out */
		struct vs_sock *ls = s->parent, **pp, *prev = NULL;
		for (pp = &ls->acc_head; *pp; prev = *pp, pp = &(*pp)->acc_next) {
			if (*pp == s) {
				*pp = s->acc_next;
				if (ls->acc_tail == s)
					ls->acc_tail = prev;
				ls->acc_count--;
				break;
			}
		}
		s->parent = NULL;
	}
	if (s->prev)
		s->prev->next = s->next;
	else
		c->socks = s->next;
	if (s->next)
		s->next->prev = s->prev;
	c->nsocks--;
	free(s);
}

int vs_port_in_use(struct vs_core *c, uint32_t port)
{
	struct vs_sock *s;
	for (s = c->socks; s; s = s->next) {
		if (!s->bound || s->child || s->local_port != port)
			continue;
		if (s->state == VS_S_CLOSING || s->state == VS_S_CLOSED)
			continue; /* a closing connection does not hold its port */
		return 1;
	}
	return 0;
}

struct vs_sock *vs_socket(struct vs_core *c, uint16_t type, int *err)
{
	struct vs_sock *s;
	if (type != VS_TYPE_STREAM && type != VS_TYPE_SEQPACKET) {
		*err = EPROTOTYPE;
		return NULL;
	}
	if (type == VS_TYPE_SEQPACKET && !(c->features & (1ull << VS_F_SEQPACKET))) {
		*err = EPROTONOSUPPORT; /* the device did not offer SEQPACKET */
		return NULL;
	}
	s = sock_new(c, type);
	if (!s)
		*err = ENOBUFS;
	return s;
}

int vs_bind(struct vs_sock *s, uint32_t port)
{
	struct vs_core *c = s->core;
	uint32_t tries;
	if (s->bound)
		return -EINVAL;
	if (s->state != VS_S_INIT)
		return -EINVAL;
	if (port == VMADDR_PORT_NONE) {
		for (tries = 0; tries < 100000; tries++) {
			uint32_t p = c->next_ephemeral++;
			if (c->next_ephemeral > VS_EPHEMERAL_LAST)
				c->next_ephemeral = VS_EPHEMERAL_FIRST;
			if (!vs_port_in_use(c, p)) {
				port = p;
				break;
			}
		}
		if (port == VMADDR_PORT_NONE)
			return -EADDRNOTAVAIL;
	} else if (vs_port_in_use(c, port)) {
		return -EADDRINUSE;
	}
	s->local_port = port;
	s->bound = 1;
	return 0;
}

int vs_listen(struct vs_sock *s, int backlog)
{
	if (s->state == VS_S_LISTEN) {
		s->backlog = backlog > 0 ? backlog : 1;
		return 0;
	}
	if (s->state != VS_S_INIT)
		return -EINVAL;
	if (!s->bound)
		return -EDESTADDRREQ;
	s->state = VS_S_LISTEN;
	s->backlog = backlog > 0 ? backlog : 1;
	return 0;
}

int vs_connect(struct vs_sock *s, uint64_t cid, uint32_t port)
{
	struct vs_core *c = s->core;
	int r;
	switch (s->state) {
	case VS_S_CONNECTING: return -EALREADY;
	case VS_S_CONNECTED: return -EISCONN;
	case VS_S_LISTEN: return -EINVAL;
	case VS_S_INIT: break;
	default: return -EINVAL;
	}
	if (port == VMADDR_PORT_NONE)
		return -EINVAL;
	if (cid == c->cid || cid == 1 /* VMADDR_CID_LOCAL */)
		return -ENETUNREACH; /* no loopback in the device */
	if (!s->bound && (r = vs_bind(s, VMADDR_PORT_NONE)) < 0)
		return r;
	s->peer_cid = cid;
	s->peer_port = port;
	s->state = VS_S_CONNECTING;
	s->error = 0;
	s->deadline = c->now + s->connect_timeout;
	sock_ctrl(s, VS_OP_REQUEST, 0);
	return -EINPROGRESS;
}

struct vs_sock *vs_accept(struct vs_sock *ls, int *err)
{
	struct vs_sock *s;
	if (ls->state != VS_S_LISTEN) {
		*err = EINVAL;
		return NULL;
	}
	s = ls->acc_head;
	if (!s) {
		*err = EAGAIN;
		return NULL;
	}
	ls->acc_head = s->acc_next;
	if (!ls->acc_head)
		ls->acc_tail = NULL;
	ls->acc_count--;
	s->acc_next = NULL;
	s->parent = NULL;
	return s;
}

int vs_take_error(struct vs_sock *s)
{
	int e = s->error;
	s->error = 0;
	return e;
}

int vs_set_buffer(struct vs_sock *s, uint32_t size)
{
	if (size < VS_MIN_BUF)
		size = VS_MIN_BUF;
	if (size > VS_MAX_BUF)
		size = VS_MAX_BUF;
	if (size < s->rx_bytes)
		return -EINVAL;
	s->buf_alloc = size;
	if (s->state == VS_S_CONNECTED)
		sock_ctrl(s, VS_OP_CREDIT_UPDATE, 0);
	return 0;
}

/* The connection is over (reset, refused, timed out, or cleanly closed). */
static void conn_over(struct vs_sock *s, int error)
{
	s->state = VS_S_CLOSED;
	s->deadline = 0;
	if (error)
		s->error = error;
	s->want_out = 0;
	mark(s, VS_EV_IN | VS_EV_OUT | (error ? VS_EV_ERR : 0));
}

static void close_children(struct vs_sock *ls)
{
	struct vs_sock *k, *n;
	for (k = ls->acc_head; k; k = n) {
		n = k->acc_next;
		if (k->state == VS_S_CONNECTED || k->state == VS_S_CONNECTING)
			sock_ctrl(k, VS_OP_RST, 0);
		sock_free(k);
	}
	ls->acc_head = ls->acc_tail = NULL;
	ls->acc_count = 0;
}

void vs_close(struct vs_sock *s)
{
	struct vs_core *c = s->core;
	s->owner = NULL;
	s->app_closed = 1;
	unmark(s);
	switch (s->state) {
	case VS_S_LISTEN:
		close_children(s);
		sock_free(s);
		break;
	case VS_S_CONNECTING:
		sock_ctrl(s, VS_OP_RST, 0);
		sock_free(s);
		break;
	case VS_S_CONNECTED:
		if (s->peer_shutdown == VS_SHUTDOWN_ALL) {
			sock_ctrl(s, VS_OP_RST, 0);
			sock_free(s);
			break;
		}
		/* Clean disconnect: SHUTDOWN both ways, then wait for the peer's RST. */
		free_rx(s);
		s->local_shutdown = VS_SHUTDOWN_ALL;
		sock_ctrl(s, VS_OP_SHUTDOWN, VS_SHUTDOWN_ALL);
		s->state = VS_S_CLOSING;
		s->deadline = c->now + VS_CLOSE_TIMEOUT;
		break;
	case VS_S_CLOSING:
		break;
	default:
		sock_free(s);
		break;
	}
}

int vs_shutdown(struct vs_sock *s, unsigned how)
{
	unsigned add;
	if (s->state != VS_S_CONNECTED)
		return s->state == VS_S_CLOSED ? 0 : -ENOTCONN;
	how &= VS_SHUTDOWN_ALL;
	add = how & ~s->local_shutdown;
	if (!add)
		return 0;
	s->local_shutdown |= how;
	sock_ctrl(s, VS_OP_SHUTDOWN, s->local_shutdown);
	mark(s, VS_EV_IN | VS_EV_OUT);
	return 0;
}

/* ------------------------------------------------------------------ */
/* data                                                                */
/* ------------------------------------------------------------------ */

int vs_readable(const struct vs_sock *s)
{
	if (s->state == VS_S_LISTEN)
		return s->acc_head != NULL;
	if (s->error)
		return 1;
	if (s->type == VS_TYPE_SEQPACKET ? s->rx_msgs > 0 : s->rx_bytes > 0)
		return 1;
	return s->state == VS_S_CLOSED || (s->peer_shutdown & VS_SHUTDOWN_SEND) ||
	       (s->local_shutdown & VS_SHUTDOWN_RCV);
}

int vs_writable(const struct vs_sock *s)
{
	if (s->error)
		return 1;
	if (s->state == VS_S_CLOSED || (s->local_shutdown & VS_SHUTDOWN_SEND) ||
	    (s->peer_shutdown & VS_SHUTDOWN_RCV))
		return 1; /* a write fails at once */
	if (s->state != VS_S_CONNECTED)
		return 0;
	return vs_peer_free(s->peer_buf_alloc, s->peer_fwd_cnt, s->tx_cnt) > 0;
}

long vs_send(struct vs_sock *s, vs_fill_fn fill, void *ctx, uint32_t len, unsigned flags)
{
	struct vs_core *c = s->core;
	uint32_t done = 0;
	int kicked = 0;

	if (s->error) {
		int e = s->error;
		if (e != ECONNRESET && e != EPIPE)
			s->error = 0;
		return -e;
	}
	if (s->state == VS_S_CONNECTING)
		return -EAGAIN;
	if (s->state == VS_S_CLOSED || (s->local_shutdown & VS_SHUTDOWN_SEND) ||
	    (s->peer_shutdown & VS_SHUTDOWN_RCV))
		return -EPIPE;
	if (s->state != VS_S_CONNECTED)
		return -ENOTCONN;
	if (s->type == VS_TYPE_SEQPACKET && (flags & VS_SEND_EOM) && len == 0) {
		/* An empty message is one RW packet with EOM and no payload. */
		uint32_t room;
		struct vs_hdr h;
		if (c->tp.tx_get(c->tp.ctx, &room) == NULL) {
			s->want_out = 1;
			return -EAGAIN;
		}
		sock_hdr(s, &h, VS_OP_RW);
		h.flags = VS_SEQ_EOM | ((flags & VS_SEND_EOR) ? VS_SEQ_EOR : 0);
		c->tp.tx_put(c->tp.ctx, &h);
		count_tx(c, &h);
		c->tp.tx_kick(c->tp.ctx);
		return 0;
	}
	while (done < len) {
		uint32_t credit = vs_peer_free(s->peer_buf_alloc, s->peer_fwd_cnt, s->tx_cnt);
		uint32_t room, n;
		uint8_t *slot;
		struct vs_hdr h;
		if (credit == 0) {
			if (!s->credit_requested) {
				s->credit_requested = 1;
				sock_ctrl(s, VS_OP_CREDIT_REQUEST, 0);
			}
			s->want_out = 1;
			break;
		}
		slot = c->tp.tx_get(c->tp.ctx, &room);
		if (!slot) {
			c->st.tx_ring_full++;
			s->want_out = 1;
			break;
		}
		n = len - done;
		if (n > credit)
			n = credit;
		if (n > room)
			n = room;
		if (n > VS_MAX_PAYLOAD)
			n = VS_MAX_PAYLOAD;
		if (fill(ctx, slot, done, n) < 0) {
			/* The writer's buffer could not be read: send nothing more. */
			sock_hdr(s, &h, VS_OP_CREDIT_UPDATE);
			c->tp.tx_put(c->tp.ctx, &h); /* the slot must be returned; a no-op packet */
			count_tx(c, &h);
			kicked = 1;
			if (done == 0) {
				c->tp.tx_kick(c->tp.ctx);
				return -EFAULT;
			}
			break;
		}
		sock_hdr(s, &h, VS_OP_RW);
		h.len = n;
		if (s->type == VS_TYPE_SEQPACKET && done + n == len && (flags & VS_SEND_EOM))
			h.flags = VS_SEQ_EOM | ((flags & VS_SEND_EOR) ? VS_SEQ_EOR : 0);
		c->tp.tx_put(c->tp.ctx, &h);
		count_tx(c, &h);
		kicked = 1;
		s->tx_cnt += n;
		s->tx_total += n;
		done += n;
	}
	if (kicked)
		c->tp.tx_kick(c->tp.ctx);
	if (done == 0 && len > 0)
		return -EAGAIN;
	return (long)done;
}

/* After the program consumed bytes: tell the peer when it matters. */
static void maybe_credit_update(struct vs_sock *s)
{
	uint32_t unsent = s->fwd_cnt - s->last_fwd_sent;
	uint32_t peer_view_used, peer_view_free;
	if (s->state != VS_S_CONNECTED || unsent == 0)
		return;
	/*
	 * How much room the peer believes we have: everything it sent since
	 * the fwd_cnt it last heard counts as still occupied. Send an update
	 * only when that view is getting tight, or a quarter of the buffer has
	 * been consumed unannounced. In request/response traffic every answer
	 * carries fwd_cnt anyway, so no extra packet goes out.
	 */
	peer_view_used = (s->fwd_cnt + s->rx_bytes) - s->last_fwd_sent;
	peer_view_free = s->buf_alloc > peer_view_used ? s->buf_alloc - peer_view_used : 0;
	if (unsent >= s->buf_alloc / 4 || peer_view_free < s->buf_alloc / 2)
		sock_ctrl(s, VS_OP_CREDIT_UPDATE, 0);
}

static void consume_chunk(struct vs_sock *s)
{
	struct vs_chunk *k = s->rx_head;
	s->rx_head = k->next;
	if (!s->rx_head)
		s->rx_tail = NULL;
	free(k);
}

long vs_recv(struct vs_sock *s, vs_drain_fn drain, void *ctx, uint32_t len, unsigned flags,
             unsigned *out_flags, uint32_t *full_len)
{
	uint32_t done = 0;
	int peek = (flags & VS_RECV_PEEK) != 0;
	*out_flags = 0;
	*full_len = 0;

	if (s->state == VS_S_LISTEN)
		return -ENOTCONN;
	if (s->type == VS_TYPE_SEQPACKET) {
		struct vs_chunk *k;
		uint32_t mlen = 0, copied = 0, consumed = 0;
		if (s->rx_msgs == 0)
			goto empty;
		for (k = s->rx_head; k; k = k->next) {
			mlen += k->len;
			if (k->flags & VS_SEQ_EOM)
				break;
		}
		*full_len = mlen;
		for (k = s->rx_head; k;) {
			uint32_t n = k->len;
			uint32_t f = k->flags;
			if (copied < len) {
				uint32_t take = n < len - copied ? n : len - copied;
				if (take && drain(ctx, k->data, copied, take) < 0)
					return copied ? (long)copied : -EFAULT;
				copied += take;
			}
			if (peek) {
				if (f & VS_SEQ_EOM)
					break;
				k = k->next;
				continue;
			}
			consumed += n;
			consume_chunk(s);
			k = s->rx_head;
			if (f & VS_SEQ_EOM) {
				if (f & VS_SEQ_EOR)
					*out_flags |= VS_RECV_EOR;
				break;
			}
		}
		if (mlen > len)
			*out_flags |= VS_RECV_TRUNC;
		if (!peek) {
			s->rx_msgs--;
			s->rx_bytes -= consumed;
			s->fwd_cnt += consumed;
			maybe_credit_update(s);
		}
		return (long)copied;
	}

	int fault = 0;
	while (done < len && s->rx_head) {
		struct vs_chunk *k = s->rx_head;
		uint32_t avail = k->len - k->off;
		uint32_t n = avail < len - done ? avail : len - done;
		if (peek) {
			/* Peek reads across chunks without consuming. */
			struct vs_chunk *p;
			uint32_t off = k->off;
			for (p = k; p && done < len; p = p->next, off = 0) {
				uint32_t a = p->len - off;
				uint32_t m = a < len - done ? a : len - done;
				if (drain(ctx, p->data + off, done, m) < 0)
					return done ? (long)done : -EFAULT;
				done += m;
			}
			return (long)done;
		}
		if (drain(ctx, k->data + k->off, done, n) < 0) {
			fault = 1;
			break;
		}
		done += n;
		k->off += n;
		s->rx_bytes -= n;
		s->fwd_cnt += n;
		if (k->off == k->len)
			consume_chunk(s);
	}
	if (done > 0) {
		maybe_credit_update(s);
		return (long)done;
	}
	if (fault)
		return -EFAULT;
	if (len == 0)
		return 0;
empty:
	if (s->error) {
		int e = s->error;
		s->error = 0;
		return -e;
	}
	if (s->state == VS_S_CLOSED || (s->peer_shutdown & VS_SHUTDOWN_SEND) ||
	    (s->local_shutdown & VS_SHUTDOWN_RCV))
		return 0; /* end of stream */
	if (s->state == VS_S_CONNECTING || s->state == VS_S_INIT)
		return s->state == VS_S_INIT ? -ENOTCONN : -EAGAIN;
	return -EAGAIN;
}

/* ------------------------------------------------------------------ */
/* receive                                                             */
/* ------------------------------------------------------------------ */

static struct vs_sock *find_conn(struct vs_core *c, const struct vs_hdr *h)
{
	struct vs_sock *s, *l;
	for (s = c->socks; s; s = s->next) {
		if (s->state == VS_S_LISTEN) {
			/* children waiting in the accept queue are connections too */
			for (l = s->acc_head; l; l = l->acc_next)
				if (l->local_port == h->dst_port && l->peer_port == h->src_port &&
				    l->peer_cid == h->src_cid && l->state != VS_S_CLOSED)
					return l;
			continue;
		}
		if (s->state == VS_S_INIT || s->state == VS_S_CLOSED)
			continue;
		if (s->local_port == h->dst_port && s->peer_port == h->src_port && s->peer_cid == h->src_cid)
			return s;
	}
	return NULL;
}

static struct vs_sock *find_listener(struct vs_core *c, uint32_t port)
{
	struct vs_sock *s;
	for (s = c->socks; s; s = s->next)
		if (s->state == VS_S_LISTEN && s->local_port == port)
			return s;
	return NULL;
}

static void on_request(struct vs_core *c, const struct vs_hdr *h)
{
	struct vs_sock *ls = find_listener(c, h->dst_port), *s;
	if (!ls || ls->type != h->type) {
		c->st.refused_no_listener++;
		reply_rst(c, h);
		return;
	}
	if (ls->acc_count >= ls->backlog) {
		c->st.refused_backlog++;
		reply_rst(c, h);
		return;
	}
	s = sock_new(c, h->type);
	if (!s) {
		c->st.refused_backlog++;
		reply_rst(c, h);
		return;
	}
	s->bound = 1;
	s->child = 1;
	s->local_port = h->dst_port;
	s->peer_cid = h->src_cid;
	s->peer_port = h->src_port;
	s->peer_buf_alloc = h->buf_alloc;
	s->peer_fwd_cnt = h->fwd_cnt;
	s->buf_alloc = ls->buf_alloc;
	s->state = VS_S_CONNECTED;
	s->parent = ls;
	if (ls->acc_tail)
		ls->acc_tail->acc_next = s;
	else
		ls->acc_head = s;
	ls->acc_tail = s;
	ls->acc_count++;
	sock_ctrl(s, VS_OP_RESPONSE, 0);
	mark(ls, VS_EV_IN);
}

static void on_rw(struct vs_sock *s, const struct vs_hdr *h, const uint8_t *payload)
{
	struct vs_core *c = s->core;
	struct vs_chunk *k;
	if (s->state != VS_S_CONNECTED || (s->local_shutdown & VS_SHUTDOWN_RCV))
		return; /* data after we stopped receiving is dropped */
	if (h->len == 0 && !(s->type == VS_TYPE_SEQPACKET && (h->flags & VS_SEQ_EOM)))
		return;
	if (h->len > s->buf_alloc - s->rx_bytes || s->buf_alloc < s->rx_bytes) {
		/* The peer sent more than the credit we gave it. */
		c->st.rx_overflow++;
		sock_ctrl(s, VS_OP_RST, 0);
		conn_over(s, ECONNRESET);
		return;
	}
	k = malloc(sizeof(*k) + h->len);
	if (!k) {
		sock_ctrl(s, VS_OP_RST, 0);
		conn_over(s, ENOBUFS);
		return;
	}
	k->next = NULL;
	k->len = h->len;
	k->off = 0;
	k->flags = s->type == VS_TYPE_SEQPACKET ? (h->flags & (VS_SEQ_EOM | VS_SEQ_EOR)) : 0;
	if (h->len)
		memcpy(k->data, payload, h->len);
	if (s->rx_tail)
		s->rx_tail->next = k;
	else
		s->rx_head = k;
	s->rx_tail = k;
	s->rx_bytes += h->len;
	s->rx_total += h->len;
	if (k->flags & VS_SEQ_EOM)
		s->rx_msgs++;
	if (s->type == VS_TYPE_STREAM || (k->flags & VS_SEQ_EOM))
		mark(s, VS_EV_IN);
}

void vs_core_rx(struct vs_core *c, const uint8_t *pkt, size_t len)
{
	struct vs_hdr h;
	struct vs_sock *s;
	uint32_t before;

	if (len < VS_HDR_LEN) {
		c->st.rx_bad++;
		return;
	}
	vs_hdr_decode(pkt, &h);
	if (vs_hdr_check(&h, len, VS_MAX_PAYLOAD) != 0) {
		c->st.rx_bad++;
		return;
	}
	if (h.dst_cid != c->cid) {
		c->st.rx_wrong_cid++;
		return;
	}
	c->st.rx_pkts++;
	c->st.rx_bytes += h.len;
	if (h.op == VS_OP_RST)
		c->st.rx_rst++;
	if (h.type == VS_TYPE_SEQPACKET && !(c->features & (1ull << VS_F_SEQPACKET))) {
		reply_rst(c, &h);
		return;
	}

	s = find_conn(c, &h);
	if (!s) {
		if (h.op == VS_OP_REQUEST)
			on_request(c, &h);
		else
			reply_rst(c, &h);
		return;
	}
	if (s->type != h.type) {
		reply_rst(c, &h);
		return;
	}

	/* Every packet carries the peer's latest credit. */
	before = vs_peer_free(s->peer_buf_alloc, s->peer_fwd_cnt, s->tx_cnt);
	s->peer_buf_alloc = h.buf_alloc;
	s->peer_fwd_cnt = h.fwd_cnt;
	if (vs_peer_free(s->peer_buf_alloc, s->peer_fwd_cnt, s->tx_cnt) > before) {
		s->credit_requested = 0;
		if (s->want_out) {
			s->want_out = 0;
			mark(s, VS_EV_OUT);
		}
	}

	switch (h.op) {
	case VS_OP_REQUEST:
		/* A second REQUEST on a live connection: the peer lost track. */
		sock_ctrl(s, VS_OP_RST, 0);
		conn_over(s, ECONNRESET);
		break;
	case VS_OP_RESPONSE:
		if (s->state == VS_S_CONNECTING) {
			s->state = VS_S_CONNECTED;
			s->deadline = 0;
			mark(s, VS_EV_OUT);
		}
		break;
	case VS_OP_RST:
		if (s->state == VS_S_CLOSING) {
			sock_free(s);
		} else if (s->parent) {
			/* reset before it was accepted: still handed out, already over */
			conn_over(s, ECONNRESET);
		} else if (s->state == VS_S_CONNECTING) {
			conn_over(s, ECONNREFUSED);
		} else {
			conn_over(s, s->peer_shutdown == VS_SHUTDOWN_ALL ? 0 : ECONNRESET);
		}
		break;
	case VS_OP_SHUTDOWN:
		s->peer_shutdown |= h.flags & VS_SHUTDOWN_ALL;
		if (s->state == VS_S_CLOSING) {
			if (s->peer_shutdown == VS_SHUTDOWN_ALL) {
				sock_ctrl(s, VS_OP_RST, 0);
				sock_free(s);
			}
			break;
		}
		if (s->peer_shutdown == VS_SHUTDOWN_ALL) {
			/* The peer is done both ways and waits for our RST. */
			sock_ctrl(s, VS_OP_RST, 0);
			conn_over(s, 0);
		} else {
			mark(s, VS_EV_IN | VS_EV_OUT);
		}
		break;
	case VS_OP_RW:
		on_rw(s, &h, pkt + VS_HDR_LEN);
		break;
	case VS_OP_CREDIT_UPDATE:
		break; /* the credit was taken above */
	case VS_OP_CREDIT_REQUEST:
		if (s->state == VS_S_CONNECTED)
			sock_ctrl(s, VS_OP_CREDIT_UPDATE, 0);
		break;
	default:
		break;
	}
}

void vs_core_tick(struct vs_core *c)
{
	struct vs_sock *s, *n;
	for (s = c->socks; s; s = n) {
		n = s->next;
		if (!s->deadline || c->now < s->deadline)
			continue;
		if (s->state == VS_S_CONNECTING) {
			sock_ctrl(s, VS_OP_RST, 0);
			conn_over(s, ETIMEDOUT);
		} else if (s->state == VS_S_CLOSING) {
			sock_ctrl(s, VS_OP_RST, 0);
			sock_free(s);
		} else {
			s->deadline = 0;
		}
	}
}

void vs_core_transport_reset(struct vs_core *c, uint64_t new_cid)
{
	struct vs_sock *s, *n, *k;
	c->st.transport_resets++;
	c->cid = new_cid;
	c->ctrl_count = 0;
	for (s = c->socks; s; s = n) {
		n = s->next;
		switch (s->state) {
		case VS_S_CONNECTING:
		case VS_S_CONNECTED:
			if (!s->parent)
				conn_over(s, ECONNRESET);
			break;
		case VS_S_CLOSING:
			sock_free(s);
			break;
		case VS_S_LISTEN:
			for (k = s->acc_head; k; k = k->acc_next)
				if (k->state == VS_S_CONNECTED)
					conn_over(k, ECONNRESET);
			break;
		default:
			break;
		}
	}
}
