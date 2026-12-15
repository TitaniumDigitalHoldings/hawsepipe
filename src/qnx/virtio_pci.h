/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Virtio over PCI, modern interface (OASIS VIRTIO 1.2, section 4.1), and split
 * virtqueues (section 2.7), for the QNX OS 8.0 PCI server (libpci).
 */
#ifndef VIRTIO_PCI_H
#define VIRTIO_PCI_H

#include <stdint.h>
#include <stddef.h>
#include <pci/pci.h>
#include <pci/cap_msix.h>

#define VIRTIO_VENDOR 0x1af4
#define VIRTIO_ID_VSOCK 19
#define VIRTIO_PCI_MODERN_BASE 0x1040

/* device_status bits (2.1) */
#define VS_STATUS_ACKNOWLEDGE 1u
#define VS_STATUS_DRIVER 2u
#define VS_STATUS_DRIVER_OK 4u
#define VS_STATUS_FEATURES_OK 8u
#define VS_STATUS_NEEDS_RESET 64u
#define VS_STATUS_FAILED 128u

struct vring_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
#define VRING_DESC_F_NEXT 1u
#define VRING_DESC_F_WRITE 2u

struct vring_used_elem {
	uint32_t id;
	uint32_t len;
};

struct vq {
	unsigned index;
	uint16_t size;
	volatile struct vring_desc *desc;
	volatile uint16_t *avail;          /* flags, idx, ring[size], used_event */
	volatile uint8_t *used;            /* flags, idx, ring[size] of vring_used_elem, avail_event */
	uint64_t ring_pa;
	uint16_t avail_idx;                /* our copy of avail->idx */
	uint16_t last_used;
	volatile uint16_t *notify;         /* this queue's notify register */
	/* one DMA buffer per descriptor */
	uint8_t **buf;
	uint64_t *buf_pa;
	uint32_t buf_size;
	/* transmit: free descriptors */
	uint16_t *free_ids;
	unsigned nfree;
	uint64_t notified, notify_skipped;
};

struct virtio_dev {
	pci_bdf_t bdf;
	pci_devhdl_t hdl;
	volatile uint8_t *common;          /* struct virtio_pci_common_cfg */
	volatile uint8_t *isr;
	volatile uint8_t *devcfg;
	volatile uint8_t *notify_base;
	uint32_t notify_mult;
	int irq;
	int msix;                          /* 1: one MSI-X vector; 0: legacy INTx */
	pci_cap_t msix_cap;
	uint64_t features;                 /* negotiated */
	uint64_t offered;                  /* what the device offered */
};

/* Find the n-th virtio device with this virtio device ID and map its regions. */
int virtio_pci_open(struct virtio_dev *d, unsigned virtio_id, unsigned index, char *err, size_t errlen);
void virtio_pci_close(struct virtio_dev *d);

/* The initialisation sequence of 3.1.1, up to and including FEATURES_OK. */
int virtio_reset(struct virtio_dev *d);
int virtio_negotiate(struct virtio_dev *d, uint64_t wanted, char *err, size_t errlen);
void virtio_set_status(struct virtio_dev *d, uint8_t bits);
uint8_t virtio_get_status(struct virtio_dev *d);
uint64_t virtio_cfg_read64(struct virtio_dev *d, unsigned off);

/* Allocate and enable a split virtqueue with buf_size-byte DMA buffers. */
int virtio_vq_setup(struct virtio_dev *d, struct vq *q, unsigned index, uint16_t want_size, uint32_t buf_size,
                    char *err, size_t errlen);

/* Device-writable buffers (receive, events): post all, and re-post one by id. */
void vq_post_all_rx(struct vq *q);
void vq_repost(struct vq *q, uint16_t id);
/* Device-readable buffers (transmit). */
int vq_tx_peek(struct vq *q);          /* a free descriptor id, or -1 */
void vq_tx_submit(struct vq *q, uint16_t id, uint32_t len);
/* Used ring: returns 1 and fills id/len for each new completion. */
int vq_used_next(struct vq *q, uint16_t *id, uint32_t *len);
void vq_notify(struct vq *q);
void vq_interrupts(struct vq *q, int on);
/* Read and clear the ISR status (legacy INTx). */
uint8_t virtio_isr(struct virtio_dev *d);

#endif
