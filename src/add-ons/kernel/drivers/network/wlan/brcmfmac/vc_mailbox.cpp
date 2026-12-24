/*
 * Copyright 2026, Bryan Irvine
 * All rights reserved. Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * The VideoCore firmware calls (through the bcm2711_mailbox module) and the
 * GPIO block setup of the BCM2711, as needed to power up the WLAN chip of
 * the Raspberry Pi 4 / 400.
 *
 * The property tags are those documented by
 * Raspberry Pi Ltd for the VideoCore firmware; that the WLAN chip's power
 * line (WL_ON) is on the firmware-controlled GPIO expander comes from the
 * Raspberry Pi 400 device tree (Linux bcm2711-rpi-400.dts, GPL-2.0). Only
 * these hardware facts were used. Thanks to the authors of the mailbox code
 * in Linux (raspberrypi.c), U-Boot, FreeBSD, Circle and Plan 9's vcore.c,
 * which this was compared with; no code was taken from them.
 */


#include "brcmfmac.h"

#include <bcm2711_mailbox.h>
#include <vm/vm.h>


static const uint32 kTagGetClockRate = 0x00030002;
static const uint32 kTagGetGpioState = 0x00030041;
static const uint32 kTagSetGpioState = 0x00038041;

static const phys_addr_t kGpioBase = 0xfe200000;


static bcm2711_mailbox_module_info* sMailbox;


/*!	The mailbox module only loads with the Raspberry Pi firmware. */
bool
is_raspberry_pi_firmware()
{
	module_info* module;
	if (get_module(BCM2711_MAILBOX_MODULE_NAME, &module) != B_OK)
		return false;
	put_module(BCM2711_MAILBOX_MODULE_NAME);
	return true;
}


/*!	Gets the mailbox module, which is then kept until vc_mailbox_uninit(). */
status_t
vc_mailbox_init()
{
	if (sMailbox != NULL)
		return B_OK;
	return get_module(BCM2711_MAILBOX_MODULE_NAME, (module_info**)&sMailbox);
}


void
vc_mailbox_uninit()
{
	if (sMailbox == NULL)
		return;
	put_module(BCM2711_MAILBOX_MODULE_NAME);
	sMailbox = NULL;
}


uint32
vc_get_clock_rate(uint32 clockId)
{
	uint32 values[2] = { clockId, 0 };
	if (sMailbox->property(kTagGetClockRate, values, 2) != B_OK
		|| values[0] != clockId) {
		return 0;
	}
	return values[1];
}


status_t
vc_set_gpio(uint32 gpio, uint32 state)
{
	uint32 values[2] = { gpio, state };
	return sMailbox->property(kTagSetGpioState, values, 2);
}


status_t
vc_get_gpio(uint32 gpio, uint32* state)
{
	uint32 values[2] = { gpio, 0 };
	status_t status = sMailbox->property(kTagGetGpioState, values, 2);
	if (status == B_OK)
		*state = values[1];
	return status;
}


/*!	Routes GPIO 34-39 to the Arasan controller (ALT3) and sets up the pulls
	the SDIO bus needs: none on CLK, pull-up on CMD and DAT0-3.
	The UEFI firmware normally already did the routing, but it leaves the
	(partly pull-down) reset defaults for the pulls.
*/
void
bcm2711_wifi_pin_setup()
{
	void* page;
	area_id area = map_physical_memory("bcm2711 gpio", kGpioBase, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &page);
	if (area < 0) {
		ERROR("cannot map GPIO registers\n");
		return;
	}
	volatile uint32* gpio = (volatile uint32*)page;

	// GPFSEL3 covers GPIO 30-39, 3 bits each
	uint32 fsel = gpio[0x0c / 4];
	uint32 newFsel = fsel;
	for (int pin = 34; pin <= 39; pin++) {
		int shift = (pin - 30) * 3;
		newFsel = (newFsel & ~(7u << shift)) | (7u << shift);	// ALT3
	}
	if (newFsel != fsel) {
		INFO("routing GPIO 34-39 to the SDIO controller (fsel3 %#" B_PRIx32
			" -> %#" B_PRIx32 ")\n", fsel, newFsel);
		gpio[0x0c / 4] = newFsel;
	}

	// GPIO_PUP_PDN_CNTRL_REG2 covers GPIO 32-47, 2 bits each
	uint32 pull = gpio[0xec / 4];
	uint32 newPull = pull;
	for (int pin = 34; pin <= 39; pin++) {
		int shift = (pin - 32) * 2;
		uint32 value = pin == 34 ? 0 : 1;	// none on CLK, up elsewhere
		newPull = (newPull & ~(3u << shift)) | (value << shift);
	}
	if (newPull != pull) {
		TRACE("GPIO pulls %#" B_PRIx32 " -> %#" B_PRIx32 "\n", pull, newPull);
		gpio[0xec / 4] = newPull;
	}

	delete_area(area);
}
