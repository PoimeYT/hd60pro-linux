/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Minimal VFIO (type1 IOMMU) helper for a single PCI function. */
#ifndef HD60_VFIO_H
#define HD60_VFIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vfio_bar {
	volatile uint8_t *map;
	uint64_t size;
	uint64_t bus_addr;	/* address the device decodes (from sysfs) */
};

struct vfio_dev {
	int container;
	int group;
	int device;
	uint64_t cfg_offset;	/* config space region offset within device fd */
	struct vfio_bar bar[6];
	int irq_efd;		/* eventfd for INTx, -1 when unused */
};

struct dma_buf {
	void *virt;
	uint64_t iova;
	size_t size;
};

/* sysfs lookups; none of them touch the device. */
bool pci_bdf_valid(const char *bdf);
int pci_attr_hex(const char *bdf, const char *attr, unsigned *out);
int pci_driver(const char *bdf, char *buf, size_t len);
int pci_iommu_group(const char *bdf);

int vfio_open(struct vfio_dev *d, const char *bdf);
void vfio_close(struct vfio_dev *d);
/* Lets the card do DMA (on) or stops it (off). vfio_open leaves it off. */
int vfio_bus_master(struct vfio_dev *d, bool on);
int vfio_cfg_read(struct vfio_dev *d, unsigned off, void *buf, size_t len);
int vfio_cfg_write(struct vfio_dev *d, unsigned off, const void *buf, size_t len);
int vfio_dma_alloc(struct vfio_dev *d, struct dma_buf *b, size_t size, uint64_t iova);
void vfio_dma_free(struct vfio_dev *d, struct dma_buf *b);
int vfio_dma_unmap_range(struct vfio_dev *d, uint64_t iova, uint64_t size);
int vfio_intx_enable(struct vfio_dev *d);
int vfio_intx_unmask(struct vfio_dev *d);
/* Registers INTx with vfio-pci and masks it, so the card can never interrupt the host. */
int vfio_intx_silence(struct vfio_dev *d);

#endif
