/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	DMA memory for realtekwifi89, allocated the way mediatekwifi does it
	(mwx_attach() and mwx_txwi_alloc()): a parent tag limited to 32-bit
	addresses, and per block a map, physically contiguous memory, its
	mapping and the loaded map, through the OpenBSD bus_dma functions of the
	compat layer.
*/


/* The compat headers need this order; it is the one mediatekwifi uses. */
#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/endian.h>

#include <sys/refcnt.h>
#include <sys/task.h>
#include <machine/bus.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "if_rtwxvar.h"


/*!	The parent tag: every DMA address the driver gives the chip is below
	4 GB, so the high address bits of the descriptors stay 0.
*/
status_t
rtwx_dma_init(struct rtwx_softc* sc)
{
	int error = bus_dma_tag_create(bus_get_dma_tag(sc->sc_dev), 1, 0,
		BUS_SPACE_MAXADDR_32BIT, BUS_SPACE_MAXADDR, NULL, NULL,
		BUS_SPACE_MAXSIZE_32BIT, BUS_SPACE_UNRESTRICTED,
		BUS_SPACE_MAXSIZE_32BIT, 0, NULL, NULL, &sc->sc_dmat);
	if (error != 0) {
		RTWX_LOG("dma: cannot create the DMA tag (error %d)", error);
		sc->sc_dmat = NULL;
		return B_NO_MEMORY;
	}
	return B_OK;
}


void
rtwx_dma_fini(struct rtwx_softc* sc)
{
	if (sc->sc_dmat != NULL)
		bus_dma_tag_destroy(sc->sc_dmat);
	sc->sc_dmat = NULL;
}


/*!	Allocates \a size bytes of zeroed, contiguous DMA memory aligned to
	\a alignment, below 4 GB.
*/
status_t
rtwx_dma_alloc(struct rtwx_softc* sc, struct rtwx_dma_mem* mem,
	bus_size_t size, bus_size_t alignment, const char* name)
{
	memset(mem, 0, sizeof(*mem));

	int error = bus_dmamap_create(sc->sc_dmat, size, 1, size, 0,
		BUS_DMA_NOWAIT, &mem->map);
	if (error == 0) {
		error = bus_dmamem_alloc(sc->sc_dmat, size, alignment, 0,
			&mem->segment, 1, &mem->segments, BUS_DMA_NOWAIT | BUS_DMA_ZERO);
	}
	if (error == 0) {
		error = bus_dmamem_map(sc->sc_dmat, &mem->segment, mem->segments,
			size, (caddr_t*)&mem->vaddr, BUS_DMA_NOWAIT | BUS_DMA_COHERENT);
	}
	if (error == 0) {
		error = bus_dmamap_load(sc->sc_dmat, mem->map, mem->vaddr, size,
			NULL, BUS_DMA_NOWAIT);
	}
	if (error == 0 && mem->map->dm_nsegs != 1)
		error = EFBIG;
	if (error == 0) {
		mem->paddr = mem->map->dm_segs[0].ds_addr;
		if (mem->paddr == 0
			|| (uint64_t)mem->paddr + size > 0x100000000ULL) {
			RTWX_LOG("dma %s: unusable address 0x%" B_PRIx64, name,
				(uint64_t)mem->paddr);
			error = ENOMEM;
		}
	}
	if (error != 0) {
		RTWX_LOG("dma %s: cannot allocate %" B_PRIu64 " bytes (error %d)",
			name, (uint64_t)size, error);
		rtwx_dma_free(sc, mem);
		return B_NO_MEMORY;
	}

	mem->size = size;
	RTWX_LOG("dma %s: %" B_PRIu64 " bytes at 0x%08" B_PRIx64 ", alignment %"
		B_PRIu64, name, (uint64_t)size, (uint64_t)mem->paddr,
		(uint64_t)alignment);
	return B_OK;
}


void
rtwx_dma_free(struct rtwx_softc* sc, struct rtwx_dma_mem* mem)
{
	if (mem->map != NULL && mem->map->dm_nsegs != 0)
		bus_dmamap_unload(sc->sc_dmat, mem->map);
	if (mem->vaddr != NULL)
		bus_dmamem_unmap(sc->sc_dmat, (caddr_t)mem->vaddr, mem->size);
	if (mem->segments != 0)
		bus_dmamem_free(sc->sc_dmat, &mem->segment, mem->segments);
	if (mem->map != NULL)
		bus_dmamap_destroy(sc->sc_dmat, mem->map);
	memset(mem, 0, sizeof(*mem));
}


void
rtwx_dma_sync(struct rtwx_softc* sc, struct rtwx_dma_mem* mem, int operation)
{
	bus_dmamap_sync(sc->sc_dmat, mem->map, 0, mem->size, operation);
}
