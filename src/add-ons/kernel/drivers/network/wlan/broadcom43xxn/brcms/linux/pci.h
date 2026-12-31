/* SPDX-License-Identifier: MIT */
#include "linux/types.h"

// Upstream this header drags the DMA mapping calls in with it, and the
// imported sources rely on that.
#include "linux/dma-mapping.h"

struct pci_dev;

int pci_read_config_dword(struct pci_dev* dev, int offset, u32* value);
