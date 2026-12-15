/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The virtio-vsock wire format: the 44-byte packet header, its operations and
 * flags, the event the device sends, and the credit arithmetic.
 * Source: OASIS VIRTIO 1.2, section 5.10 (Socket Device). Portable C, no QNX
 * calls, so the same file runs in the driver, the unit tests and the fuzzer.
 */
#ifndef VS_PROTO_H
#define VS_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define VS_HDR_LEN 44u

/* Virtqueue numbers (5.10.2). */
#define VS_VQ_RX    0
#define VS_VQ_TX    1
#define VS_VQ_EVENT 2

/* Feature bits (5.10.3). Bit 32 is VIRTIO_F_VERSION_1. */
#define VS_F_STREAM            0
#define VS_F_SEQPACKET         1
#define VS_F_NO_IMPLIED_STREAM 2
#define VS_F_VERSION_1         32

/* Socket types (5.10.6). */
#define VS_TYPE_STREAM    1
#define VS_TYPE_SEQPACKET 2

/* Operations (5.10.6). */
enum vs_op {
	VS_OP_INVALID = 0,
	VS_OP_REQUEST = 1,
	VS_OP_RESPONSE = 2,
	VS_OP_RST = 3,
	VS_OP_SHUTDOWN = 4,
	VS_OP_RW = 5,
	VS_OP_CREDIT_UPDATE = 6,
	VS_OP_CREDIT_REQUEST = 7,
};

/* SHUTDOWN flags. */
#define VS_SHUTDOWN_RCV  1u /* the sender will receive no more data */
#define VS_SHUTDOWN_SEND 2u /* the sender will send no more data */
#define VS_SHUTDOWN_ALL  3u

/* RW flags on SEQPACKET (5.10.6.4). */
#define VS_SEQ_EOM 1u /* last packet of a message */
#define VS_SEQ_EOR 2u /* last packet of a record (MSG_EOR) */

/* Event queue (5.10.6.7). */
#define VS_EVENT_TRANSPORT_RESET 0u
#define VS_EVENT_LEN 4u

#define VS_CID_HOST 2u

/* The header in host byte order. */
struct vs_hdr {
	uint64_t src_cid;
	uint64_t dst_cid;
	uint32_t src_port;
	uint32_t dst_port;
	uint32_t len;
	uint16_t type;
	uint16_t op;
	uint32_t flags;
	uint32_t buf_alloc;
	uint32_t fwd_cnt;
};

/* Little-endian encode/decode of the 44-byte wire header. */
void vs_hdr_encode(const struct vs_hdr *h, uint8_t out[VS_HDR_LEN]);
void vs_hdr_decode(const uint8_t in[VS_HDR_LEN], struct vs_hdr *h);

/*
 * Checks a received packet before anything acts on it: the buffer holds the
 * header and the payload it claims, the op and type are known, the payload
 * length fits max_payload, and a payload appears only on RW. Returns 0 or a
 * negative reason (VS_BAD_*).
 */
#define VS_BAD_SHORT    (-1)
#define VS_BAD_LEN      (-2)
#define VS_BAD_OP       (-3)
#define VS_BAD_TYPE     (-4)
#define VS_BAD_PAYLOAD  (-5)
#define VS_BAD_TOO_BIG  (-6)
int vs_hdr_check(const struct vs_hdr *h, size_t buf_len, uint32_t max_payload);

const char *vs_op_name(uint16_t op);

/*
 * Credit (5.10.6.3). The peer has buf_alloc bytes of receive buffer and has
 * consumed fwd_cnt bytes so far; we have sent tx_cnt bytes. All three counters
 * are 32-bit and wrap, so the arithmetic is modulo 2^32.
 * Bytes we may still send: buf_alloc - (tx_cnt - fwd_cnt), or 0 if the peer
 * reports more in flight than its buffer holds (a broken or lying peer).
 */
static inline uint32_t vs_peer_free(uint32_t peer_buf_alloc, uint32_t peer_fwd_cnt, uint32_t tx_cnt)
{
	uint32_t in_flight = tx_cnt - peer_fwd_cnt; /* wraps correctly */
	if (in_flight > peer_buf_alloc)
		return 0;
	return peer_buf_alloc - in_flight;
}

#endif
