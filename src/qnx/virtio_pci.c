/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Virtio over PCI (modern interface) and split virtqueues on QNX OS 8.0.
 * Sources: OASIS VIRTIO 1.2, sections 2.1 (status), 2.7 (split virtqueues),
 * 3.1 (initialisation) and 4.1 (PCI transport); QNX OS 8.0 libpci and
 * mmap() documentation for device access and DMA-able memory.
 */
#include "virtio_pci.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <unistd.h>

/* struct virtio_pci_common_cfg offsets (4.1.4.3) */
enum {
	CC_DEVICE_FEATURE_SELECT = 0x00,
	CC_DEVICE_FEATURE = 0x04,
	CC_DRIVER_FEATURE_SELECT = 0x08,
	CC_DRIVER_FEATURE = 0x0c,
	CC_CONFIG_MSIX_VECTOR = 0x10,
	CC_NUM_QUEUES = 0x12,
	CC_DEVICE_STATUS = 0x14,
	CC_CONFIG_GENERATION = 0x15,
	CC_QUEUE_SELECT = 0x16,
	CC_QUEUE_SIZE = 0x18,
	CC_QUEUE_MSIX_VECTOR = 0x1a,
	CC_QUEUE_ENABLE = 0x1c,
	CC_QUEUE_NOTIFY_OFF = 0x1e,
	CC_QUEUE_DESC = 0x20,
	CC_QUEUE_DRIVER = 0x28,
	CC_QUEUE_DEVICE = 0x30,
};

/* virtio PCI capability (4.1.4) */
#define PCI_CAP_ID_VNDR 0x09
enum { CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_ISR = 3, CAP_DEVICE = 4 };
#define VIRTIO_MSI_NO_VECTOR 0xffffu

static void seterr(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

static inline void wr8(volatile uint8_t *b, unsigned off, uint8_t v) { *(volatile uint8_t *)(b + off) = v; }
static inline void wr16(volatile uint8_t *b, unsigned off, uint16_t v) { *(volatile uint16_t *)(b + off) = v; }
static inline void wr32(volatile uint8_t *b, unsigned off, uint32_t v) { *(volatile uint32_t *)(b + off) = v; }
static inline uint8_t rd8(volatile uint8_t *b, unsigned off) { return *(volatile uint8_t *)(b + off); }
static inline uint16_t rd16(volatile uint8_t *b, unsigned off) { return *(volatile uint16_t *)(b + off); }
static inline uint32_t rd32(volatile uint8_t *b, unsigned off) { return *(volatile uint32_t *)(b + off); }
static inline void wr64(volatile uint8_t *b, unsigned off, uint64_t v)
{
	/* 4.1.3.1: the two halves of a 64-bit field may be written separately */
	wr32(b, off, (uint32_t)v);
	wr32(b, off + 4, (uint32_t)(v >> 32));
}

static void *map_region(uint64_t pa, size_t len)
{
	long pg = sysconf(_SC_PAGESIZE);
	uint64_t base = pa & ~(uint64_t)(pg - 1);
	size_t delta = (size_t)(pa - base);
	uint8_t *p = mmap_device_memory(NULL, len + delta, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
	if (p == MAP_FAILED)
		return NULL;
	return p + delta;
}

/* Physically contiguous, zeroed memory the device can read and write. */
static void *dma_alloc(size_t len, uint64_t *pa)
{
	off64_t off;
	size_t contig;
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_PHYS | MAP_ANON, NOFD, 0);
	if (p == MAP_FAILED) {
		/* Typed memory, the other documented way to get contiguous RAM. */
		int fd = posix_typed_mem_open("/memory/sysram", O_RDWR, POSIX_TYPED_MEM_ALLOCATE_CONTIG);
		if (fd == -1)
			return NULL;
		p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		close(fd);
		if (p == MAP_FAILED)
			return NULL;
	}
	if (mem_offset64(p, NOFD, len, &off, &contig) != 0 || contig < len) {
		munmap(p, len);
		return NULL;
	}
	memset(p, 0, len);
	*pa = (uint64_t)off;
	return p;
}

int virtio_pci_open(struct virtio_dev *d, unsigned virtio_id, unsigned index, char *err, size_t errlen)
{
	pci_bdf_t bdf = PCI_BDF_NONE;
	pci_err_t perr;
	pci_ba_t ba[7];
	int_t nba = 7;
	int_t nirq = 1;
	pci_irq_t irq[8];
	pci_cmd_t cmd, newcmd;
	unsigned found = 0, i;
	uint8_t ptr;
	uint16_t status;

	memset(d, 0, sizeof(*d));
	d->irq = -1;
	for (i = 0; i < 256; i++) {
		pci_bdf_t b = pci_device_find(i, VIRTIO_VENDOR, (pci_did_t)(VIRTIO_PCI_MODERN_BASE + virtio_id), PCI_CCODE_ANY);
		if (b == PCI_BDF_NONE)
			break;
		if (found++ == index) {
			bdf = b;
			break;
		}
	}
	if (bdf == PCI_BDF_NONE) {
		seterr(err, errlen, "no virtio device %u (PCI %04x:%04x) found", virtio_id, VIRTIO_VENDOR,
		       VIRTIO_PCI_MODERN_BASE + virtio_id);
		return -1;
	}
	d->bdf = bdf;
	d->hdl = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &perr);
	if (d->hdl == NULL) {
		seterr(err, errlen, "pci_device_attach: %s", pci_strerror(perr));
		return -1;
	}
	/* memory space and bus mastering on */
	if (pci_device_read_cmd(bdf, &cmd) == PCI_ERR_OK) {
		newcmd = cmd | (1u << 1) | (1u << 2);
		if (newcmd != cmd)
			pci_device_write_cmd(d->hdl, newcmd, &cmd);
	}
	perr = pci_device_read_ba(d->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
	if (perr != PCI_ERR_OK) {
		seterr(err, errlen, "pci_device_read_ba: %s", pci_strerror(perr));
		return -1;
	}

	/* Walk the capability list for the virtio structures (4.1.4). */
	if (pci_device_cfg_rd16(bdf, 0x06, &status) != PCI_ERR_OK || !(status & 0x10)) {
		seterr(err, errlen, "device has no capability list");
		return -1;
	}
	pci_device_cfg_rd8(bdf, 0x34, &ptr);
	ptr &= 0xfc;
	for (i = 0; ptr && i < 48; i++) {
		uint8_t id, next, type, bar;
		uint32_t off, len;
		int_t j;
		pci_device_cfg_rd8(bdf, ptr, &id);
		pci_device_cfg_rd8(bdf, ptr + 1, &next);
		if (id == PCI_CAP_ID_VNDR) {
			pci_device_cfg_rd8(bdf, ptr + 3, &type);
			pci_device_cfg_rd8(bdf, ptr + 4, &bar);
			pci_device_cfg_rd32(bdf, ptr + 8, &off);
			pci_device_cfg_rd32(bdf, ptr + 12, &len);
			for (j = 0; j < nba; j++) {
				void *p;
				if (ba[j].bar_num != bar || ba[j].type != pci_asType_e_MEM)
					continue;
				if (type != CAP_COMMON && type != CAP_NOTIFY && type != CAP_ISR && type != CAP_DEVICE)
					break;
				p = map_region(ba[j].addr + off, len);
				if (!p) {
					seterr(err, errlen, "mmap_device_memory: %s", strerror(errno));
					return -1;
				}
				if (type == CAP_COMMON && !d->common)
					d->common = p;
				else if (type == CAP_ISR && !d->isr)
					d->isr = p;
				else if (type == CAP_DEVICE && !d->devcfg)
					d->devcfg = p;
				else if (type == CAP_NOTIFY && !d->notify_base) {
					d->notify_base = p;
					pci_device_cfg_rd32(bdf, ptr + 16, &d->notify_mult);
				}
				break;
			}
		}
		ptr = next & 0xfc;
	}
	if (!d->common || !d->isr || !d->devcfg || !d->notify_base) {
		seterr(err, errlen, "virtio capabilities missing (common %p isr %p device %p notify %p)",
		       (void *)d->common, (void *)d->isr, (void *)d->devcfg, (void *)d->notify_base);
		return -1;
	}
	/*
	 * MSI-X if the device has it (4.1.4.3; QNX libpci cap_msix): one vector
	 * for the configuration change and all three queues. An edge-triggered
	 * message needs no ISR read (a trap to the hypervisor on every
	 * interrupt) and is never shared. INTx stays the fallback.
	 */
	/* libpci loads its capability modules from here (the image keeps them
	 * in the boot file system) */
	setenv("PCI_CAP_MODULE_DIR", "/proc/boot", 0);
	if (!getenv("VSOCKD_NO_MSIX")) {
		int_t ci = pci_device_find_capid(bdf, CAPID_MSIX);
		pci_cap_t cap = NULL;
		pci_err_t e = PCI_ERR_OK;
		const char *step = "no MSI-X capability";
		if (ci >= 0) {
			step = "pci_device_read_cap";
			e = pci_device_read_cap(bdf, &cap, (uint_t)ci);
			if (e == PCI_ERR_OK && cap) {
				step = "cap_msix_set_nirq";
				/* ask for every vector the device has; queues all use vector 0 */
				uint_t n = cap_msix_get_nirq(cap);
				e = cap_msix_set_nirq(d->hdl, cap, n ? n : 1);
			}
			if (e == PCI_ERR_OK && cap) {
				step = "pci_device_cfg_cap_enable";
				e = pci_device_cfg_cap_enable(d->hdl, pci_reqType_e_MANDATORY, cap);
			}
			if (e == PCI_ERR_OK && cap) {
				step = "pci_device_read_irq";
				nirq = (int_t)(sizeof(irq) / sizeof(irq[0]));
				e = pci_device_read_irq(d->hdl, &nirq, irq);
				if (e == PCI_ERR_OK && nirq > 0) {
					d->irq = irq[0];
					d->msix = 1;
					d->msix_cap = cap;
					cap_msix_unmask_irq_all(d->hdl, cap);
				}
			}
		}
		if (!d->msix)
			fprintf(stderr, "vsockd: MSI-X not used (%s: %s); legacy INTx\n", step,
			        e == PCI_ERR_OK ? "-" : pci_strerror(e));
	}
	if (!d->msix) {
		nirq = 1;
		perr = pci_device_read_irq(d->hdl, &nirq, irq);
		if (perr == PCI_ERR_OK && nirq > 0)
			d->irq = irq[0];
	}
	return 0;
}

void virtio_pci_close(struct virtio_dev *d)
{
	if (d->common)
		wr8(d->common, CC_DEVICE_STATUS, 0);
	if (d->hdl)
		pci_device_detach(d->hdl);
	d->hdl = NULL;
}

void virtio_set_status(struct virtio_dev *d, uint8_t bits)
{
	wr8(d->common, CC_DEVICE_STATUS, rd8(d->common, CC_DEVICE_STATUS) | bits);
}

uint8_t virtio_get_status(struct virtio_dev *d)
{
	return rd8(d->common, CC_DEVICE_STATUS);
}

int virtio_reset(struct virtio_dev *d)
{
	int i;
	wr8(d->common, CC_DEVICE_STATUS, 0);
	/* 4.1.4.3.2: wait until the device reads back 0 */
	for (i = 0; i < 1000; i++) {
		if (rd8(d->common, CC_DEVICE_STATUS) == 0)
			break;
		usleep(1000);
	}
	if (rd8(d->common, CC_DEVICE_STATUS) != 0)
		return -1;
	virtio_set_status(d, VS_STATUS_ACKNOWLEDGE);
	virtio_set_status(d, VS_STATUS_DRIVER);
	if (d->msix) {
		wr16(d->common, CC_CONFIG_MSIX_VECTOR, 0);
		if (rd16(d->common, CC_CONFIG_MSIX_VECTOR) != 0)
			return -1;
	}
	return 0;
}

int virtio_negotiate(struct virtio_dev *d, uint64_t wanted, char *err, size_t errlen)
{
	uint64_t offered;
	wr32(d->common, CC_DEVICE_FEATURE_SELECT, 0);
	offered = rd32(d->common, CC_DEVICE_FEATURE);
	wr32(d->common, CC_DEVICE_FEATURE_SELECT, 1);
	offered |= (uint64_t)rd32(d->common, CC_DEVICE_FEATURE) << 32;
	d->offered = offered;
	d->features = offered & wanted;
	if (!(d->features & (1ull << 32))) {
		seterr(err, errlen, "device does not offer VIRTIO_F_VERSION_1 (offered %#llx)",
		       (unsigned long long)offered);
		return -1;
	}
	wr32(d->common, CC_DRIVER_FEATURE_SELECT, 0);
	wr32(d->common, CC_DRIVER_FEATURE, (uint32_t)d->features);
	wr32(d->common, CC_DRIVER_FEATURE_SELECT, 1);
	wr32(d->common, CC_DRIVER_FEATURE, (uint32_t)(d->features >> 32));
	virtio_set_status(d, VS_STATUS_FEATURES_OK);
	if (!(virtio_get_status(d) & VS_STATUS_FEATURES_OK)) {
		seterr(err, errlen, "device refused features %#llx", (unsigned long long)d->features);
		return -1;
	}
	return 0;
}

uint64_t virtio_cfg_read64(struct virtio_dev *d, unsigned off)
{
	uint8_t gen1, gen2;
	uint64_t v;
	/* 4.1.4.3: re-read until the configuration generation is stable */
	do {
		gen1 = rd8(d->common, CC_CONFIG_GENERATION);
		v = rd32(d->devcfg, off) | ((uint64_t)rd32(d->devcfg, off + 4) << 32);
		gen2 = rd8(d->common, CC_CONFIG_GENERATION);
	} while (gen1 != gen2);
	return v;
}

int virtio_vq_setup(struct virtio_dev *d, struct vq *q, unsigned index, uint16_t want_size, uint32_t buf_size,
                    char *err, size_t errlen)
{
	uint16_t max, size, noff;
	size_t desc_sz, avail_sz, used_off, used_sz, total;
	uint8_t *ring;
	unsigned i;

	memset(q, 0, sizeof(*q));
	q->index = index;
	wr16(d->common, CC_QUEUE_SELECT, (uint16_t)index);
	max = rd16(d->common, CC_QUEUE_SIZE);
	if (max == 0) {
		seterr(err, errlen, "queue %u does not exist", index);
		return -1;
	}
	size = want_size < max ? want_size : max;
	/* a power of two (2.7) */
	while (size & (size - 1))
		size &= (uint16_t)(size - 1);
	q->size = size;

	desc_sz = 16u * size;
	avail_sz = 6u + 2u * size;
	used_off = (desc_sz + avail_sz + 4095u) & ~(size_t)4095u;
	used_sz = 6u + 8u * size;
	total = (used_off + used_sz + 4095u) & ~(size_t)4095u;
	ring = dma_alloc(total, &q->ring_pa);
	if (!ring) {
		seterr(err, errlen, "ring memory for queue %u: %s", index, strerror(errno));
		return -1;
	}
	q->desc = (volatile struct vring_desc *)ring;
	q->avail = (volatile uint16_t *)(ring + desc_sz);
	q->used = ring + used_off;

	q->buf_size = buf_size;
	q->buf = calloc(size, sizeof(*q->buf));
	q->buf_pa = calloc(size, sizeof(*q->buf_pa));
	q->free_ids = calloc(size, sizeof(*q->free_ids));
	if (!q->buf || !q->buf_pa || !q->free_ids) {
		seterr(err, errlen, "out of memory");
		return -1;
	}
	for (i = 0; i < size; i++) {
		q->buf[i] = dma_alloc(buf_size, &q->buf_pa[i]);
		if (!q->buf[i]) {
			seterr(err, errlen, "buffer memory for queue %u: %s", index, strerror(errno));
			return -1;
		}
		q->desc[i].addr = q->buf_pa[i];
		q->desc[i].len = buf_size;
		q->desc[i].flags = 0;
		q->desc[i].next = 0;
		q->free_ids[i] = (uint16_t)(size - 1 - i);
	}
	q->nfree = size;

	wr16(d->common, CC_QUEUE_SIZE, size);
	if (d->msix) {
		/* 4.1.5.1.2: map the queue to vector 0; the device answers NO_VECTOR if it cannot */
		wr16(d->common, CC_QUEUE_MSIX_VECTOR, 0);
		if (rd16(d->common, CC_QUEUE_MSIX_VECTOR) != 0) {
			seterr(err, errlen, "queue %u refused MSI-X vector 0 (set VSOCKD_NO_MSIX=1 for INTx)", index);
			return -1;
		}
	} else {
		wr16(d->common, CC_QUEUE_MSIX_VECTOR, VIRTIO_MSI_NO_VECTOR);
	}
	wr64(d->common, CC_QUEUE_DESC, q->ring_pa);
	wr64(d->common, CC_QUEUE_DRIVER, q->ring_pa + desc_sz);
	wr64(d->common, CC_QUEUE_DEVICE, q->ring_pa + used_off);
	noff = rd16(d->common, CC_QUEUE_NOTIFY_OFF);
	q->notify = (volatile uint16_t *)(d->notify_base + (size_t)noff * d->notify_mult);
	wr16(d->common, CC_QUEUE_ENABLE, 1);
	return 0;
}

static inline void publish(struct vq *q, uint16_t id)
{
	q->avail[2 + (q->avail_idx % q->size)] = id;
	__atomic_thread_fence(__ATOMIC_RELEASE); /* the entry before the index (2.7.13) */
	q->avail_idx++;
	q->avail[1] = q->avail_idx;
}

void vq_post_all_rx(struct vq *q)
{
	uint16_t i;
	for (i = 0; i < q->size; i++) {
		q->desc[i].len = q->buf_size;
		q->desc[i].flags = VRING_DESC_F_WRITE;
		publish(q, i);
	}
	q->nfree = 0;
}

void vq_repost(struct vq *q, uint16_t id)
{
	q->desc[id].len = q->buf_size;
	q->desc[id].flags = VRING_DESC_F_WRITE;
	publish(q, id);
}

int vq_tx_peek(struct vq *q)
{
	return q->nfree ? q->free_ids[q->nfree - 1] : -1;
}

void vq_tx_submit(struct vq *q, uint16_t id, uint32_t len)
{
	q->nfree--; /* id is the top of the free stack (vq_tx_peek) */
	q->desc[id].addr = q->buf_pa[id];
	q->desc[id].len = len;
	q->desc[id].flags = 0;
	publish(q, id);
}

int vq_used_next(struct vq *q, uint16_t *id, uint32_t *len)
{
	volatile uint16_t *used_idx = (volatile uint16_t *)(q->used + 2);
	volatile struct vring_used_elem *e;
	if (*used_idx == q->last_used)
		return 0;
	__atomic_thread_fence(__ATOMIC_ACQUIRE); /* read the element after the index */
	e = (volatile struct vring_used_elem *)(q->used + 4) + (q->last_used % q->size);
	*id = (uint16_t)e->id;
	*len = e->len;
	q->last_used++;
	return 1;
}

void vq_notify(struct vq *q)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST); /* the index is visible before we look at the flags */
	/* 2.7.10: with used->flags == VRING_USED_F_NO_NOTIFY (1) the device is
	 * already working through the ring; the driver should not notify. */
	if (*(volatile uint16_t *)q->used & 1u) {
		q->notify_skipped++;
		return;
	}
	*q->notify = (uint16_t)q->index;
	q->notified++;
}

void vq_interrupts(struct vq *q, int on)
{
	/* 2.7.7: VRING_AVAIL_F_NO_INTERRUPT (1) asks the device not to interrupt */
	q->avail[0] = on ? 0 : 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

uint8_t virtio_isr(struct virtio_dev *d)
{
	return rd8(d->isr, 0);
}
