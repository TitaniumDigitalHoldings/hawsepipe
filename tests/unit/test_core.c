/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Unit tests for the wire format and the connection engine. Two engines are
 * wired back to back through an in-memory transport: A plays the QNX guest
 * (CID 3), B plays the host (CID 2). Runs on the Linux build host (with
 * AddressSanitizer and UBSan) and, cross-built, on the QNX target.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/core/vs_core.h"

static int failures, checks;
#define CHECK(cond)                                                              \
	do {                                                                     \
		checks++;                                                        \
		if (!(cond)) {                                                   \
			failures++;                                              \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                \
	} while (0)

/* ---------------- in-memory transport ---------------- */

struct pkt {
	struct pkt *next;
	size_t len;
	uint8_t data[];
};

struct wire {
	struct vs_core *self, *peer;
	struct pkt *out_head, *out_tail; /* packets on their way to peer */
	unsigned outstanding, ring;      /* slots in use / ring size */
	uint32_t room;
	uint8_t slot[VS_HDR_LEN + VS_MAX_PAYLOAD];
	int drop_next;                   /* drop this many packets */
	unsigned sent;
};

static uint8_t *w_get(void *ctx, uint32_t *room)
{
	struct wire *w = ctx;
	if (w->outstanding >= w->ring)
		return NULL;
	*room = w->room;
	return w->slot + VS_HDR_LEN;
}

static void w_put(void *ctx, const struct vs_hdr *h)
{
	struct wire *w = ctx;
	struct pkt *p = malloc(sizeof(*p) + VS_HDR_LEN + h->len);
	vs_hdr_encode(h, p->data);
	memcpy(p->data + VS_HDR_LEN, w->slot + VS_HDR_LEN, h->len);
	p->len = VS_HDR_LEN + h->len;
	p->next = NULL;
	w->outstanding++;
	w->sent++;
	if (w->drop_next > 0) {
		w->drop_next--;
		free(p);
		return;
	}
	if (w->out_tail)
		w->out_tail->next = p;
	else
		w->out_head = p;
	w->out_tail = p;
}

static void w_kick(void *ctx)
{
	(void)ctx;
}

static struct vs_core A, B;
static struct wire WA, WB;

static void setup(uint64_t features, unsigned ring, uint32_t room)
{
	struct vs_transport ta = {w_get, w_put, w_kick, &WA}, tb = {w_get, w_put, w_kick, &WB};
	memset(&WA, 0, sizeof(WA));
	memset(&WB, 0, sizeof(WB));
	WA.self = &A, WA.peer = &B, WA.ring = ring, WA.room = room;
	WB.self = &B, WB.peer = &A, WB.ring = ring, WB.room = room;
	vs_core_init(&A, 3, &ta, features);
	vs_core_init(&B, 2, &tb, features);
}

/* Device side: complete every transmitted packet and deliver it. */
static int pump(void)
{
	int moved = 0, any = 1;
	while (any) {
		struct wire *ws[2] = {&WA, &WB};
		int i;
		any = 0;
		for (i = 0; i < 2; i++) {
			struct wire *w = ws[i];
			struct pkt *p = w->out_head;
			if (w->outstanding) {
				w->outstanding = 0;
				vs_core_tx_space(w->self);
			}
			if (!p)
				continue;
			w->out_head = p->next;
			if (!w->out_head)
				w->out_tail = NULL;
			vs_core_rx(w->peer, p->data, p->len);
			free(p);
			moved++;
			any = 1;
		}
	}
	return moved;
}

static void drain_dirty(void)
{
	unsigned ev;
	while (vs_core_next_dirty(&A, &ev))
		;
	while (vs_core_next_dirty(&B, &ev))
		;
}

static void teardown(void)
{
	struct vs_core *cs[2] = {&A, &B};
	int i;
	pump();
	for (i = 0; i < 2; i++) {
		struct vs_core *c = cs[i];
		struct vs_sock *s;
		/* free whatever is left without protocol traffic */
		for (s = c->socks; s; s = s->next)
			s->parent = NULL, s->acc_head = NULL, s->state = VS_S_INIT;
		while (c->socks)
			vs_close(c->socks);
	}
	while (WA.out_head) {
		struct pkt *p = WA.out_head;
		WA.out_head = p->next;
		free(p);
	}
	while (WB.out_head) {
		struct pkt *p = WB.out_head;
		WB.out_head = p->next;
		free(p);
	}
}

/* ---------------- copy helpers ---------------- */

static int fill_from(void *ctx, uint8_t *dst, uint32_t off, uint32_t n)
{
	memcpy(dst, (const uint8_t *)ctx + off, n);
	return 0;
}

static int drain_to(void *ctx, const uint8_t *src, uint32_t off, uint32_t n)
{
	memcpy((uint8_t *)ctx + off, src, n);
	return 0;
}

static long recv_all(struct vs_sock *s, void *buf, uint32_t len, unsigned *of, uint32_t *full)
{
	unsigned f;
	uint32_t fl;
	return vs_recv(s, drain_to, buf, len, 0, of ? of : &f, full ? full : &fl);
}

#define FEAT_ALL ((1ull << VS_F_VERSION_1) | (1ull << VS_F_STREAM) | (1ull << VS_F_SEQPACKET))

/* A listener on B:port and a connected pair (a on A, b on B). */
static void connect_pair(uint16_t type, uint32_t port, struct vs_sock **pa, struct vs_sock **pb,
                         struct vs_sock **pl)
{
	int err;
	struct vs_sock *l = vs_socket(&B, type, &err), *a = vs_socket(&A, type, &err), *b;
	CHECK(vs_bind(l, port) == 0);
	CHECK(vs_listen(l, 8) == 0);
	CHECK(vs_connect(a, 2, port) == -EINPROGRESS);
	pump();
	CHECK(a->state == VS_S_CONNECTED);
	b = vs_accept(l, &err);
	CHECK(b != NULL);
	*pa = a, *pb = b;
	if (pl)
		*pl = l;
}

/* ---------------- tests ---------------- */

static void t_header(void)
{
	struct vs_hdr h, g;
	uint8_t b[VS_HDR_LEN];
	/* zero the padding too, so the two structs compare byte for byte */
	memset(&h, 0, sizeof(h));
	memset(&g, 0, sizeof(g));
	h.src_cid = 0x0102030405060708ull, h.dst_cid = 2, h.src_port = 0x11223344, h.dst_port = 5000;
	h.len = 7, h.type = 2, h.op = VS_OP_RW, h.flags = 3, h.buf_alloc = 262144, h.fwd_cnt = 99;
	vs_hdr_encode(&h, b);
	CHECK(b[0] == 0x08 && b[7] == 0x01);       /* src_cid, little-endian */
	CHECK(b[8] == 2 && b[15] == 0);            /* dst_cid */
	CHECK(b[16] == 0x44 && b[19] == 0x11);     /* src_port */
	CHECK(b[20] == 0x88 && b[21] == 0x13);     /* dst_port 5000 */
	CHECK(b[24] == 7);                         /* len */
	CHECK(b[28] == 2 && b[30] == VS_OP_RW);    /* type, op */
	CHECK(b[32] == 3);                         /* flags */
	CHECK(b[36] == 0 && b[38] == 4);           /* buf_alloc 0x40000 */
	CHECK(b[40] == 99);                        /* fwd_cnt */
	vs_hdr_decode(b, &g);
	CHECK(memcmp(&h, &g, sizeof(h)) == 0);
}

static void t_header_check(void)
{
	struct vs_hdr h = {3, 2, 1, 2, 0, VS_TYPE_STREAM, VS_OP_REQUEST, 0, 0, 0};
	CHECK(vs_hdr_check(&h, VS_HDR_LEN, 65536) == 0);
	CHECK(vs_hdr_check(&h, VS_HDR_LEN - 1, 65536) == VS_BAD_SHORT);
	h.op = 0;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN, 65536) == VS_BAD_OP);
	h.op = 8;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN, 65536) == VS_BAD_OP);
	h.op = VS_OP_RW;
	h.type = 3;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN, 65536) == VS_BAD_TYPE);
	h.type = VS_TYPE_STREAM;
	h.len = 10;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN + 9, 65536) == VS_BAD_LEN);
	CHECK(vs_hdr_check(&h, VS_HDR_LEN + 10, 65536) == 0);
	h.len = 70000;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN + 70000, 65536) == VS_BAD_TOO_BIG);
	h.len = 4;
	h.op = VS_OP_CREDIT_UPDATE;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN + 4, 65536) == VS_BAD_PAYLOAD);
	h.len = 0xffffffffu;
	h.op = VS_OP_RW;
	CHECK(vs_hdr_check(&h, VS_HDR_LEN, 0xffffffffu) == VS_BAD_LEN);
}

static void t_credit_math(void)
{
	CHECK(vs_peer_free(1000, 0, 0) == 1000);
	CHECK(vs_peer_free(1000, 0, 400) == 600);
	CHECK(vs_peer_free(1000, 400, 400) == 1000);
	CHECK(vs_peer_free(1000, 0, 1000) == 0);
	CHECK(vs_peer_free(1000, 0, 1001) == 0);              /* peer lies: no credit */
	CHECK(vs_peer_free(1000, 0xfffffff0u, 0x10u) == 968); /* counters wrapped */
	CHECK(vs_peer_free(1000, 0xfffffff0u, 0xfffffff0u + 1000u) == 0);
}

static void t_stream_echo(void)
{
	struct vs_sock *a, *b, *l;
	char out[100], in[100];
	long n;
	setup(FEAT_ALL, 64, 4096);
	connect_pair(VS_TYPE_STREAM, 5000, &a, &b, &l);
	CHECK(b->peer_cid == 3 && b->peer_port == a->local_port);
	CHECK(a->local_port >= VS_EPHEMERAL_FIRST);
	strcpy(out, "hello from QNX");
	n = vs_send(a, fill_from, out, 15, 0);
	CHECK(n == 15);
	pump();
	CHECK(vs_readable(b));
	n = recv_all(b, in, sizeof(in), NULL, NULL);
	CHECK(n == 15 && strcmp(in, out) == 0);
	n = vs_send(b, fill_from, "pong", 4, 0);
	pump();
	n = recv_all(a, in, 2, NULL, NULL); /* partial reads keep the rest */
	CHECK(n == 2 && memcmp(in, "po", 2) == 0);
	n = recv_all(a, in, 10, NULL, NULL);
	CHECK(n == 2 && memcmp(in, "ng", 2) == 0);
	n = recv_all(a, in, 10, NULL, NULL);
	CHECK(n == -EAGAIN);
	drain_dirty();
	teardown();
}

static void t_refused_and_timeout(void)
{
	int err;
	struct vs_sock *a;
	setup(FEAT_ALL, 64, 4096);
	a = vs_socket(&A, VS_TYPE_STREAM, &err);
	CHECK(vs_connect(a, 2, 4444) == -EINPROGRESS);
	pump();
	CHECK(a->state == VS_S_CLOSED && a->error == ECONNREFUSED);
	CHECK(B.st.refused_no_listener == 1);
	CHECK(vs_send(a, fill_from, "x", 1, 0) == -ECONNREFUSED);
	vs_close(a);

	a = vs_socket(&A, VS_TYPE_STREAM, &err);
	WA.drop_next = 1; /* the REQUEST is lost */
	vs_core_set_time(&A, 1000);
	CHECK(vs_connect(a, 2, 4444) == -EINPROGRESS);
	pump();
	CHECK(a->state == VS_S_CONNECTING);
	vs_core_set_time(&A, 1000 + VS_CONNECT_TIMEOUT - 1);
	vs_core_tick(&A);
	CHECK(a->state == VS_S_CONNECTING);
	vs_core_set_time(&A, 1000 + VS_CONNECT_TIMEOUT);
	vs_core_tick(&A);
	CHECK(a->state == VS_S_CLOSED && vs_take_error(a) == ETIMEDOUT);
	drain_dirty();
	teardown();
}

static void t_credit_window(void)
{
	struct vs_sock *a, *b;
	static uint8_t big[1 << 20], sink[1 << 20];
	long n, total = 0, got = 0;
	unsigned i;
	setup(FEAT_ALL, 64, 4096);
	connect_pair(VS_TYPE_STREAM, 5001, &a, &b, NULL);
	CHECK(vs_set_buffer(b, 16384) == 0);
	pump();
	for (i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)(i * 7);
	/* The receiver does not read: the sender stops at the window. */
	n = vs_send(a, fill_from, big, sizeof(big), 0);
	pump();
	CHECK(n == 16384);
	CHECK(b->rx_bytes == 16384);
	CHECK(vs_send(a, fill_from, big, 10, 0) == -EAGAIN);
	pump();
	CHECK(a->credit_requested == 1);
	CHECK(B.st.rx_overflow == 0 && A.st.rx_overflow == 0);
	total = n;
	/* Now it reads; credit flows back and the rest goes through. */
	while (got < (long)sizeof(big)) {
		long r = recv_all(b, sink + got, sizeof(sink) - got, NULL, NULL);
		if (r > 0)
			got += r;
		pump();
		if (total < (long)sizeof(big)) {
			n = vs_send(a, fill_from, big + total, sizeof(big) - total, 0);
			if (n > 0)
				total += n;
			pump();
		}
		if (r <= 0 && n <= 0 && total == got && got < (long)sizeof(big))
			break;
	}
	CHECK(got == (long)sizeof(big));
	CHECK(memcmp(big, sink, sizeof(big)) == 0);
	CHECK(b->rx_bytes == 0);
	CHECK(B.st.credit_updates_tx > 0);
	drain_dirty();
	teardown();
}

static void t_seqpacket(void)
{
	struct vs_sock *a, *b;
	char buf[64];
	unsigned of;
	uint32_t full;
	long n;
	static uint8_t msg[10000];
	static uint8_t back[10000];
	setup(FEAT_ALL, 64, 4096);
	connect_pair(VS_TYPE_SEQPACKET, 5002, &a, &b, NULL);
	CHECK(vs_send(a, fill_from, "one", 3, VS_SEND_EOM) == 3);
	CHECK(vs_send(a, fill_from, "", 0, VS_SEND_EOM) == 0); /* empty message */
	CHECK(vs_send(a, fill_from, "three!", 6, VS_SEND_EOM | VS_SEND_EOR) == 6);
	memset(msg, 0x5a, sizeof(msg));
	CHECK(vs_send(a, fill_from, msg, sizeof(msg), VS_SEND_EOM) == (long)sizeof(msg)); /* 3 packets */
	pump();
	CHECK(b->rx_msgs == 4);
	n = recv_all(b, buf, sizeof(buf), &of, &full);
	CHECK(n == 3 && memcmp(buf, "one", 3) == 0 && of == 0 && full == 3);
	n = recv_all(b, buf, sizeof(buf), &of, &full);
	CHECK(n == 0 && full == 0);
	n = recv_all(b, buf, 3, &of, &full); /* too small: truncated, rest dropped */
	CHECK(n == 3 && (of & VS_RECV_TRUNC) && (of & VS_RECV_EOR) && full == 6);
	n = recv_all(b, back, sizeof(back), &of, &full);
	CHECK(n == (long)sizeof(msg) && full == sizeof(msg) && memcmp(back, msg, sizeof(msg)) == 0);
	CHECK(b->rx_msgs == 0 && b->rx_bytes == 0);
	CHECK(recv_all(b, buf, sizeof(buf), &of, &full) == -EAGAIN);
	/* Half a message is not readable. */
	WA.ring = 1;
	CHECK(vs_send(a, fill_from, msg, 8000, VS_SEND_EOM) == 4096);
	WA.outstanding = 0;
	{
		struct pkt *p = WA.out_head;
		WA.out_head = NULL, WA.out_tail = NULL;
		vs_core_rx(&B, p->data, p->len);
		free(p);
	}
	CHECK(b->rx_msgs == 0 && !vs_readable(b));
	CHECK(vs_send(a, fill_from, msg + 4096, 8000 - 4096, VS_SEND_EOM) == 8000 - 4096);
	WA.ring = 64;
	pump();
	CHECK(b->rx_msgs == 1 && vs_readable(b));
	n = recv_all(b, back, sizeof(back), &of, &full);
	CHECK(n == 8000);
	drain_dirty();
	teardown();
}

static void t_seqpacket_not_offered(void)
{
	int err = 0;
	setup((1ull << VS_F_VERSION_1), 64, 4096);
	CHECK(vs_socket(&A, VS_TYPE_SEQPACKET, &err) == NULL && err == EPROTONOSUPPORT);
	teardown();
}

static void t_shutdown_and_close(void)
{
	struct vs_sock *a, *b;
	char buf[16];
	unsigned socks_a;
	setup(FEAT_ALL, 64, 4096);
	connect_pair(VS_TYPE_STREAM, 5003, &a, &b, NULL);
	vs_send(a, fill_from, "last", 4, 0);
	CHECK(vs_shutdown(a, VS_SHUTDOWN_SEND) == 0);
	pump();
	CHECK(b->peer_shutdown == VS_SHUTDOWN_SEND);
	CHECK(recv_all(b, buf, sizeof(buf), NULL, NULL) == 4);
	CHECK(recv_all(b, buf, sizeof(buf), NULL, NULL) == 0); /* EOF */
	CHECK(vs_send(a, fill_from, "x", 1, 0) == -EPIPE);
	CHECK(vs_send(b, fill_from, "ok", 2, 0) == 2); /* the other way still works */
	pump();
	CHECK(recv_all(a, buf, sizeof(buf), NULL, NULL) == 2);
	/* Clean close: SHUTDOWN both ways, then the peer answers with RST. */
	socks_a = A.nsocks;
	vs_close(a);
	CHECK(A.nsocks == socks_a); /* lingers in CLOSING */
	pump();
	CHECK(A.nsocks == socks_a - 1);
	CHECK(b->state == VS_S_CLOSED && b->error == 0);
	CHECK(vs_send(b, fill_from, "x", 1, 0) == -EPIPE);
	drain_dirty();
	teardown();
}

static void t_close_timeout(void)
{
	struct vs_sock *a, *b;
	unsigned n;
	setup(FEAT_ALL, 64, 4096);
	connect_pair(VS_TYPE_STREAM, 5004, &a, &b, NULL);
	n = A.nsocks;
	WA.drop_next = 1; /* the SHUTDOWN is lost, so no RST comes back */
	vs_core_set_time(&A, 50);
	vs_close(a);
	pump();
	CHECK(A.nsocks == n);
	vs_core_set_time(&A, 50 + VS_CLOSE_TIMEOUT);
	vs_core_tick(&A);
	CHECK(A.nsocks == n - 1);
	pump(); /* our RST reaches B */
	CHECK(b->state == VS_S_CLOSED && b->error == ECONNRESET);
	drain_dirty();
	teardown();
}

static void t_reset_and_transport_reset(void)
{
	struct vs_sock *a, *b, *l, *a2, *b2;
	int err;
	setup(FEAT_ALL, 64, 4096);
	connect_pair(VS_TYPE_STREAM, 5005, &a, &b, &l);
	/* The host program dies: its side sends RST. */
	vs_close(b); /* B's side closes cleanly ... */
	pump();
	CHECK(a->state == VS_S_CLOSED);
	vs_close(a);
	pump();
	/* A new connection to the same listener works. */
	a2 = vs_socket(&A, VS_TYPE_STREAM, &err);
	vs_connect(a2, 2, 5005);
	pump();
	b2 = vs_accept(l, &err);
	CHECK(a2->state == VS_S_CONNECTED && b2 != NULL);
	/* The device resets the transport (live migration, back end restart). */
	vs_core_transport_reset(&A, 7);
	CHECK(A.cid == 7);
	CHECK(a2->state == VS_S_CLOSED && a2->error == ECONNRESET);
	CHECK(A.st.transport_resets == 1);
	{
		struct vs_sock *la = vs_socket(&A, VS_TYPE_STREAM, &err);
		CHECK(vs_bind(la, 6000) == 0 && vs_listen(la, 4) == 0);
		vs_core_transport_reset(&A, 3);
		CHECK(la->state == VS_S_LISTEN); /* listeners survive */
	}
	drain_dirty();
	teardown();
}

static void t_backlog_and_ports(void)
{
	struct vs_sock *l, *c1, *c2, *c3, *x;
	int err;
	setup(FEAT_ALL, 64, 4096);
	l = vs_socket(&B, VS_TYPE_STREAM, &err);
	CHECK(vs_listen(l, 1) == -EDESTADDRREQ);
	CHECK(vs_bind(l, 7000) == 0 && vs_listen(l, 1) == 0);
	x = vs_socket(&B, VS_TYPE_STREAM, &err);
	CHECK(vs_bind(x, 7000) == -EADDRINUSE);
	c1 = vs_socket(&A, VS_TYPE_STREAM, &err);
	c2 = vs_socket(&A, VS_TYPE_STREAM, &err);
	vs_connect(c1, 2, 7000);
	vs_connect(c2, 2, 7000);
	pump();
	CHECK(c1->state == VS_S_CONNECTED);
	CHECK(c2->state == VS_S_CLOSED && c2->error == ECONNREFUSED);
	CHECK(B.st.refused_backlog == 1);
	/* type mismatch: a SEQPACKET connect to a STREAM listener is refused */
	c3 = vs_socket(&A, VS_TYPE_SEQPACKET, &err);
	vs_connect(c3, 2, 7000);
	pump();
	CHECK(c3->error == ECONNREFUSED);
	/* the port is free again once the listener closes */
	vs_close(l);
	pump();
	CHECK(vs_bind(x, 7000) == 0);
	/* c1 was never accepted, so closing the listener reset it */
	CHECK(c1->state == VS_S_CLOSED && c1->error == ECONNRESET);
	CHECK(vs_connect(c1, 2, 1) == -EINVAL);
	drain_dirty();
	teardown();
}

static void t_overflow_and_garbage(void)
{
	struct vs_sock *a, *b;
	struct vs_hdr h;
	uint8_t pkt[VS_HDR_LEN + 5000];
	setup(FEAT_ALL, 64, 8192);
	connect_pair(VS_TYPE_STREAM, 5006, &a, &b, NULL);
	vs_set_buffer(b, 4096);
	pump();
	/* A peer that ignores credit: 5000 bytes into a 4096-byte window. */
	memset(&h, 0, sizeof(h));
	h.src_cid = 3, h.dst_cid = 2, h.src_port = a->local_port, h.dst_port = 5006;
	h.type = VS_TYPE_STREAM, h.op = VS_OP_RW, h.len = 5000, h.buf_alloc = 1 << 18;
	vs_hdr_encode(&h, pkt);
	vs_core_rx(&B, pkt, sizeof(pkt));
	CHECK(B.st.rx_overflow == 1);
	CHECK(b->state == VS_S_CLOSED && b->error == ECONNRESET);
	/* Wrong destination CID: dropped without an answer. */
	h.dst_cid = 99, h.len = 0, h.op = VS_OP_REQUEST;
	vs_hdr_encode(&h, pkt);
	WB.sent = 0;
	vs_core_rx(&B, pkt, VS_HDR_LEN);
	CHECK(B.st.rx_wrong_cid == 1 && WB.sent == 0);
	/* A RST for an unknown connection gets no RST back. */
	h.dst_cid = 2, h.op = VS_OP_RST, h.dst_port = 12345;
	vs_hdr_encode(&h, pkt);
	vs_core_rx(&B, pkt, VS_HDR_LEN);
	CHECK(WB.sent == 0);
	/* Any other packet for an unknown connection gets RST. */
	h.op = VS_OP_CREDIT_REQUEST;
	vs_hdr_encode(&h, pkt);
	vs_core_rx(&B, pkt, VS_HDR_LEN);
	CHECK(WB.sent == 1);
	drain_dirty();
	teardown();
}

static void t_ring_full_ctrl_queue(void)
{
	struct vs_sock *a;
	int err, i;
	struct vs_sock *s[10];
	setup(FEAT_ALL, 2, 4096);
	for (i = 0; i < 10; i++) {
		s[i] = vs_socket(&A, VS_TYPE_STREAM, &err);
		vs_connect(s[i], 2, 9000 + i);
	}
	CHECK(A.ctrl_count == 8); /* two went out, eight wait for room */
	pump();
	CHECK(A.ctrl_count == 0);
	for (i = 0; i < 10; i++)
		CHECK(s[i]->error == ECONNREFUSED);
	a = s[0];
	(void)a;
	drain_dirty();
	teardown();
}

int main(void)
{
	struct {
		const char *name;
		void (*fn)(void);
	} tests[] = {
		{"wire header layout and round trip", t_header},
		{"header checks reject bad packets", t_header_check},
		{"credit arithmetic, including wrap-around", t_credit_math},
		{"stream connect, accept, data both ways", t_stream_echo},
		{"connection refused and connect timeout", t_refused_and_timeout},
		{"credit window: sender stops, then resumes, 1 MiB intact", t_credit_window},
		{"seqpacket boundaries, empty message, truncation, EOR", t_seqpacket},
		{"seqpacket refused when the device lacks it", t_seqpacket_not_offered},
		{"shutdown, end of stream, clean close", t_shutdown_and_close},
		{"close times out when the peer never answers", t_close_timeout},
		{"peer reset, reconnect, transport reset", t_reset_and_transport_reset},
		{"backlog, type mismatch, port in use", t_backlog_and_ports},
		{"credit overflow, wrong CID, unknown connections", t_overflow_and_garbage},
		{"full transmit ring queues control packets", t_ring_full_ctrl_queue},
	};
	unsigned i, n = sizeof(tests) / sizeof(tests[0]);
	for (i = 0; i < n; i++) {
		int before = failures;
		tests[i].fn();
		printf("%s  %s\n", failures == before ? "ok  " : "FAIL", tests[i].name);
	}
	printf("\n%u tests, %d checks, %d failed\n", n, checks, failures);
	return failures ? 1 : 0;
}
