/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

#include <dev/pci/pcivar.h>
#include <sys/bus.h>
#include <sys/malloc.h>
#include <sys/rman.h>
#include <sys/systm.h>

#include <machine/bus.h>

#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>

#include "dev/bce/if_bcereg.h"


HAIKU_FBSD_DRIVER_GLUE(broadcom_bce, bce, pci);
HAIKU_DRIVER_REQUIREMENTS(0);


extern driver_t *DRIVER_MODULE_NAME(brgphy, miibus);
extern driver_t *DRIVER_MODULE_NAME(ukphy, miibus);


driver_t *
__haiku_select_miibus_driver(device_t dev)
{
	driver_t *drivers[] = {
		DRIVER_MODULE_NAME(brgphy, miibus),
		DRIVER_MODULE_NAME(ukphy, miibus),
		NULL
	};

	return __haiku_probe_drivers(dev, drivers);
}


/*!	Runs in interrupt context. A message signalled interrupt is always ours.
	On a shared INTx line it is ours only if the chip asserts INTA
	(INTA_VALUE reads 0). Read the register only, never the status block:
	the register BAR stays mapped until this handler is gone, and
	bce_release_resources() removes it before it frees the DMA memory.
*/
int
__haiku_disable_interrupts(device_t dev)
{
	struct bce_softc *sc = device_get_softc(dev);
	if ((sc->bce_flags & (BCE_USING_MSI_FLAG | BCE_USING_MSIX_FLAG)) != 0)
		return 1;

	if ((REG_RD(sc, BCE_PCICFG_MISC_STATUS)
			& BCE_PCICFG_MISC_STATUS_INTA_VALUE) != 0)
		return 0;

	REG_WR(sc, BCE_PCICFG_INT_ACK_CMD,
		BCE_PCICFG_INT_ACK_CMD_USE_INT_HC_PARAM
			| BCE_PCICFG_INT_ACK_CMD_MASK_INT);
	return 1;
}


/*!	Runs after each pass of the interrupt thread. bce_intr() unmasks the
	interrupt when it has done work, but not when it takes the interrupt for
	spurious, which it can after the mask above. Unmask it here, as
	bce_enable_intr() does, unless the interface has been stopped. This
	runs in the interrupt thread, so it can take the driver lock: without
	it, a bce_stop() between its bce_disable_intr() and clearing
	IFF_DRV_RUNNING could see the interrupt unmasked again. The lock is
	destroyed only after bus_teardown_intr() has ended this thread.
*/
void
__haiku_reenable_interrupts(device_t dev)
{
	struct bce_softc *sc = device_get_softc(dev);
	if ((sc->bce_flags & (BCE_USING_MSI_FLAG | BCE_USING_MSIX_FLAG)) != 0)
		return;

	BCE_LOCK(sc);
	if ((if_getdrvflags(sc->bce_ifp) & IFF_DRV_RUNNING) != 0) {
		REG_WR(sc, BCE_PCICFG_INT_ACK_CMD,
			BCE_PCICFG_INT_ACK_CMD_INDEX_VALID | sc->last_status_idx);
	}
	BCE_UNLOCK(sc);
}
