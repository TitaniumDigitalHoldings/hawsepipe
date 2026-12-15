/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libFuzzer target for the parts that read what the host sends: the 44-byte
 * header decoder and checks, the credit arithmetic, and the connection engine
 * fed with arbitrary packets interleaved with program calls (recv, send,
 * accept, shutdown, close, timeouts, transport reset).
 *
 * After every step it checks the engine's invariants:
 *   - a socket never holds more received bytes than the buffer it advertised;
 *   - the credit it computes never exceeds the peer's advertised buffer;
 *   - the accept queue's count matches its list;
 *   - SEQPACKET message counts match the end-of-message marks queued.
 * AddressSanitizer catches out-of-bounds access, use after free and leaks.
 *
 * Build: clang -g -O1 -fsanitize=fuzzer,address,undefined tests/fuzz/fuzz_rx.c src/core/vs_core.c src/core/vs_proto.c
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/core/vs_core.h"

static uint8_t slot[VS_HDR_LEN + VS_MAX_PAYLOAD];
static unsigned outstanding;

static uint8_t *t_get(void *ctx, uint32_t *room)
{
	(void)ctx;
	if (outstanding >= 8)
		return NULL;
	*room = 4096;
	return slot + VS_HDR_LEN;
}

static void t_put(void *ctx, const struct vs_hdr *h)
{
	uint8_t b[VS_HDR_LEN];
	struct vs_hdr back;
	(void)ctx;
	/* everything we transmit must decode to what we meant */
	memset(&back, 0, sizeof(back));
	vs_hdr_encode(h, b);
	vs_hdr_decode(b, &back);
	if (memcmp(&back, h, sizeof(back)) != 0)
		abort();
	if (h->len > 4096)
		abort();
	outstanding++;
}

static void t_kick(void *ctx)
{
	(void)ctx;
}

static void check(struct vs_core *c)
{
	struct vs_sock *s;
	for (s = c->socks; s; s = s->next) {
		struct vs_chunk *k;
		uint32_t bytes = 0, eoms = 0;
		int n = 0;
		struct vs_sock *a;
		for (k = s->rx_head; k; k = k->next) {
			bytes += k->len - k->off;
			if (k->flags & VS_SEQ_EOM)
				eoms++;
		}
		if (bytes != s->rx_bytes)
			abort();
		if (s->rx_bytes > s->buf_alloc)
			abort();
		if (s->type == VS_TYPE_SEQPACKET && eoms != s->rx_msgs)
			abort();
		if (vs_peer_free(s->peer_buf_alloc, s->peer_fwd_cnt, s->tx_cnt) > s->peer_buf_alloc)
			abort();
		for (a = s->acc_head; a; a = a->acc_next)
			n++;
		if (n != s->acc_count)
			abort();
	}
}

static int fill(void *ctx, uint8_t *dst, uint32_t off, uint32_t n)
{
	(void)ctx, (void)off;
	memset(dst, 0x77, n);
	return 0;
}

static int drain(void *ctx, const uint8_t *src, uint32_t off, uint32_t n)
{
	uint8_t *b = ctx;
	if (off + n > 70000)
		abort();
	memcpy(b + off, src, n);
	return 0;
}

static struct vs_sock *pick(struct vs_core *c, uint8_t sel)
{
	struct vs_sock *s = c->socks;
	unsigned i;
	if (!s)
		return NULL;
	for (i = 0; i < (unsigned)(sel % 8) && s->next; i++)
		s = s->next;
	return s;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static uint8_t rbuf[70000];
	struct vs_core c;
	struct vs_transport tp = {t_get, t_put, t_kick, NULL};
	struct vs_sock *l1, *l2, *cs;
	int err;
	size_t i = 0;
	uint64_t now = 0;

	/* 1. the header decoder and checks alone, on the raw input */
	if (size >= VS_HDR_LEN) {
		struct vs_hdr h;
		uint8_t b[VS_HDR_LEN];
		vs_hdr_decode(data, &h);
		(void)vs_hdr_check(&h, size, VS_MAX_PAYLOAD);
		vs_hdr_encode(&h, b);
		if (memcmp(b, data, VS_HDR_LEN) != 0)
			abort(); /* decode and encode are exact inverses */
	}

	/* 2. the engine: a stream and a seqpacket listener, one outgoing socket */
	outstanding = 0;
	vs_core_init(&c, 3, &tp, (1ull << VS_F_VERSION_1) | (1ull << VS_F_SEQPACKET));
	c.max_socks = 64;
	l1 = vs_socket(&c, VS_TYPE_STREAM, &err);
	vs_bind(l1, 5000);
	vs_listen(l1, 4);
	l2 = vs_socket(&c, VS_TYPE_SEQPACKET, &err);
	vs_bind(l2, 5001);
	vs_listen(l2, 4);
	cs = vs_socket(&c, VS_TYPE_STREAM, &err);
	vs_connect(cs, 2, 6000);

	while (i + 1 < size) {
		uint8_t op = data[i++];
		struct vs_sock *s;
		unsigned of;
		uint32_t full;
		switch (op % 10) {
		case 0: case 1: case 2: case 3: case 4: {
			/* a packet from the host, header fields steered toward live ports */
			uint8_t pkt[VS_HDR_LEN + 600];
			struct vs_hdr h;
			size_t take = size - i < 12 ? size - i : 12;
			uint8_t f[12] = {0};
			uint32_t plen;
			memcpy(f, data + i, take);
			i += take;
			memset(&h, 0, sizeof(h));
			h.src_cid = (f[0] & 0x80) ? f[0] : 2;
			h.dst_cid = (f[0] & 0x40) ? f[1] : 3;
			h.src_port = (f[2] & 0x80) ? (uint32_t)f[3] << 8 : 7000u + (f[3] % 4);
			h.dst_port = (f[2] & 0x40) ? (uint32_t)f[4] : (f[2] & 1) ? 5001u : (cs->bound && (f[2] & 2) ? cs->local_port : 5000u);
			if (h.dst_port == cs->local_port)
				h.src_port = 6000;
			h.type = (f[5] & 0x80) ? f[5] & 3 : (f[2] & 1) ? VS_TYPE_SEQPACKET : VS_TYPE_STREAM;
			h.op = (f[6] % 9);
			h.flags = f[7] & 7;
			h.buf_alloc = ((uint32_t)f[8] << 12) | f[9];
			h.fwd_cnt = ((uint32_t)f[10] << 8) | f[11];
			plen = (f[9] & 0x80) ? (f[11] % 600) : 0;
			if (h.op == VS_OP_RW && plen == 0 && (f[11] & 1))
				plen = f[11] % 600;
			h.len = plen;
			if (f[7] & 0x80)
				h.len = plen + (f[7] & 0x30); /* lie about the length now and then */
			vs_hdr_encode(&h, pkt);
			memset(pkt + VS_HDR_LEN, 0x33, plen);
			vs_core_rx(&c, pkt, VS_HDR_LEN + plen);
			break;
		}
		case 5:
			s = pick(&c, data[i++]);
			if (s && s->state != VS_S_LISTEN)
				(void)vs_recv(s, drain, rbuf, (data[i - 1] & 1) ? 10 : 65536, (data[i - 1] & 2) ? VS_RECV_PEEK : 0,
				              &of, &full);
			break;
		case 6:
			s = pick(&c, data[i++]);
			if (s)
				(void)vs_send(s, fill, NULL, (uint32_t)data[i - 1] * 37u, VS_SEND_EOM);
			break;
		case 7: {
			int e;
			struct vs_sock *a = vs_accept((data[i++] & 1) ? l2 : l1, &e);
			if (a && (data[i - 1] & 2))
				vs_close(a);
			break;
		}
		case 8:
			s = pick(&c, data[i++]);
			if (s && s != l1 && s != l2 && s != cs) {
				if (data[i - 1] & 1)
					vs_close(s);
				else
					(void)vs_shutdown(s, data[i - 1] & 3);
			}
			break;
		case 9:
			now += (uint64_t)data[i++] * 20u;
			vs_core_set_time(&c, now);
			vs_core_tick(&c);
			if (data[i - 1] == 0xff)
				vs_core_transport_reset(&c, 3);
			outstanding = 0; /* the device completed what was sent */
			vs_core_tx_space(&c);
			break;
		}
		check(&c);
		{
			unsigned ev;
			while (vs_core_next_dirty(&c, &ev))
				;
		}
	}

	/* free everything (leaks are bugs too) */
	{
		struct vs_sock *s;
		for (s = c.socks; s; s = s->next)
			s->parent = NULL, s->acc_head = NULL, s->state = VS_S_INIT;
	}
	while (c.socks)
		vs_close(c.socks);
	return 0;
}
