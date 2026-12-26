/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Machine handoff of a platform device's DMA, for drivers with no bus participant. */

#ifndef _KERNEL_DMA_HANDOFF_H
#define _KERNEL_DMA_HANDOFF_H

#include<kernel/core/device-handoff.h>

struct device;

typedef struct device_dma_handoff {
	device_handoff_participant participant;
	device_handoff_participant *suppliers[2];
	struct device *dev;
	/* Refuses the handoff while the machine can still go on; NULL never does. */
	int (*drain)(struct device *dev);
	/* Stops the hardware's DMA and confirms it; NULL if only the CPU uses it. */
	int (*stop)(struct device *dev);
	struct device_dma_handoff *next;
} device_dma_handoff;

/*
 * Registers after the device's IOMMU, which then outlives it at handoff.
 * Stop runs with tasks frozen: it must not sleep, allocate or take mutexes.
 */
extern int device_dma_handoff_register(device_dma_handoff *handoff, struct device *dev,
				       int (*stop)(struct device *dev));
/*
 * A stop that fails ends in a panic. A device that may be too busy to stop
 * says so in drain, with tasks frozen as well: the handoff is given up then
 * and the machine goes on. Drain changes nothing, and stop checks again.
 */
extern int device_dma_handoff_register_drained(device_dma_handoff *handoff, struct device *dev,
					       int (*drain)(struct device *dev),
					       int (*stop)(struct device *dev));
/* Orders this device's stop before an extra supplier, such as its bus host. */
extern int device_dma_handoff_register_after(device_dma_handoff *handoff, struct device *dev,
					     int (*stop)(struct device *dev),
					     device_dma_handoff *supplier);
/* For an IOMMU: stops after every DMA producer, including those that do not
 * name it as a supplier, so its stop sees which of them stopped mastering. */
extern int device_dma_handoff_register_translator(device_dma_handoff *handoff, struct device *dev,
						  int (*stop)(struct device *dev));
extern int device_dma_handoff_unregister(device_dma_handoff *handoff);

typedef enum device_dma_handoff_mode {
	DEVICE_DMA_HANDOFF_DEFAULT,
	DEVICE_DMA_HANDOFF_IDENTITY,
	DEVICE_DMA_HANDOFF_UNMAP,
} device_dma_handoff_mode;

extern device_dma_handoff_mode device_dma_handoff_get_mode(void);
extern void device_dma_handoff_set_mode(device_dma_handoff_mode mode);
extern bool device_dma_handoff_engine_identity(void);

/*
 * A handoff to an OS which starts its disks with physical addresses, begun and ended. Marks count for the one
 * they were made in only, so none is left over from another, however that ended.
 */
extern void device_dma_boot_begin(void);
extern void device_dma_boot_end(void);
extern void device_dma_boot_mark(struct device *dev);
/*
 * Whether that OS needs what the device reaches: it was marked, or serves a built-in disk. For the IOMMU's stop:
 * nothing probes any more then, so a disk's driver that was still starting as the handoff began has said so.
 */
extern bool device_dma_boot_kept(const struct device *dev);

#endif
