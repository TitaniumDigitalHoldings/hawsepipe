/* SPDX-License-Identifier: Apache-2.0 */
#include "vs_proto.h"

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)v);
	put16(p + 2, (uint16_t)(v >> 16));
}

static void put64(uint8_t *p, uint64_t v)
{
	put32(p, (uint32_t)v);
	put32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)get16(p) | ((uint32_t)get16(p + 2) << 16);
}

static uint64_t get64(const uint8_t *p)
{
	return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

/* Field offsets in the wire header (VIRTIO 1.2, struct virtio_vsock_hdr). */
enum {
	O_SRC_CID = 0,
	O_DST_CID = 8,
	O_SRC_PORT = 16,
	O_DST_PORT = 20,
	O_LEN = 24,
	O_TYPE = 28,
	O_OP = 30,
	O_FLAGS = 32,
	O_BUF_ALLOC = 36,
	O_FWD_CNT = 40,
};

void vs_hdr_encode(const struct vs_hdr *h, uint8_t out[VS_HDR_LEN])
{
	put64(out + O_SRC_CID, h->src_cid);
	put64(out + O_DST_CID, h->dst_cid);
	put32(out + O_SRC_PORT, h->src_port);
	put32(out + O_DST_PORT, h->dst_port);
	put32(out + O_LEN, h->len);
	put16(out + O_TYPE, h->type);
	put16(out + O_OP, h->op);
	put32(out + O_FLAGS, h->flags);
	put32(out + O_BUF_ALLOC, h->buf_alloc);
	put32(out + O_FWD_CNT, h->fwd_cnt);
}

void vs_hdr_decode(const uint8_t in[VS_HDR_LEN], struct vs_hdr *h)
{
	h->src_cid = get64(in + O_SRC_CID);
	h->dst_cid = get64(in + O_DST_CID);
	h->src_port = get32(in + O_SRC_PORT);
	h->dst_port = get32(in + O_DST_PORT);
	h->len = get32(in + O_LEN);
	h->type = get16(in + O_TYPE);
	h->op = get16(in + O_OP);
	h->flags = get32(in + O_FLAGS);
	h->buf_alloc = get32(in + O_BUF_ALLOC);
	h->fwd_cnt = get32(in + O_FWD_CNT);
}

int vs_hdr_check(const struct vs_hdr *h, size_t buf_len, uint32_t max_payload)
{
	if (buf_len < VS_HDR_LEN)
		return VS_BAD_SHORT;
	if (h->op < VS_OP_REQUEST || h->op > VS_OP_CREDIT_REQUEST)
		return VS_BAD_OP;
	if (h->type != VS_TYPE_STREAM && h->type != VS_TYPE_SEQPACKET)
		return VS_BAD_TYPE;
	if (h->len > max_payload)
		return VS_BAD_TOO_BIG;
	if ((size_t)h->len > buf_len - VS_HDR_LEN)
		return VS_BAD_LEN;
	if (h->op != VS_OP_RW && h->len != 0)
		return VS_BAD_PAYLOAD;
	return 0;
}

const char *vs_op_name(uint16_t op)
{
	switch (op) {
	case VS_OP_REQUEST: return "REQUEST";
	case VS_OP_RESPONSE: return "RESPONSE";
	case VS_OP_RST: return "RST";
	case VS_OP_SHUTDOWN: return "SHUTDOWN";
	case VS_OP_RW: return "RW";
	case VS_OP_CREDIT_UPDATE: return "CREDIT_UPDATE";
	case VS_OP_CREDIT_REQUEST: return "CREDIT_REQUEST";
	default: return "INVALID";
	}
}
