/*
 * Copyright 2026 Akakor
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * True random number generator of the Amlogic S905X ("amlogic,meson-rng").
 * Once a second it reads 256 random bits and feeds them to the kernel's
 * random pool, as jh7110_trng does, which this driver is based on.
 *
 * "Datasheet" is the S905X Datasheet, revision 0.2. It describes the generator
 * (25.3, page 109) and its clock gate, but not its data register: that is the
 * only one in the device tree node, and NetBSD's meson_rng.c 1.5 (line 115)
 * and OpenBSD's amlrng.c 1.3 (line 93) just read it.
 */


#include <new>
#include <string.h>

#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>
#include <dpc.h>

#include "random.h"


#define RNG_DRIVER_MODULE_NAME "busses/random/meson_rng/driver_v1"

#define ERROR(x...)	dprintf("meson_rng: " x)


#define RNG_BASE				0xc8834000
#define RNG_WORDS				8		// 256 bits

// clock gate: Datasheet, table III.21.4, page 62, a set bit enables the clock
#define HIU_BASE				0xc883c000
#define HHI_GCLK_MPEG0			0x140
#define GCLK_MPEG0_RNG			(1u << 12)


struct rng_info {
	area_id				registersArea;
	volatile uint32*	data;

	timer				readTimer;
	void*				dpcHandle;
};


static device_manager_info* sDeviceManager;
static random_for_controller_interface* sRandom;
static dpc_module_info* sDPC;


/*!	Reads 256 bits and feeds them to the random pool. Returns false, and feeds
	nothing, if the generator repeats one value.
*/
static bool
rng_feed(rng_info* info)
{
	uint32 words[RNG_WORDS];
	bool changing = false;
	for (uint32 i = 0; i < RNG_WORDS; i++) {
		// collecting entropy takes hundreds of cycles (Datasheet, page 109)
		spin(10);
		words[i] = *info->data;
		changing |= words[i] != words[0];
	}
	if (!changing)
		return false;

	for (uint32 i = 0; i < RNG_WORDS; i += 2)
		sRandom->queue_randomness((uint64)words[i] | ((uint64)words[i + 1] << 32));
	return true;
}


static void
rng_dpc(void* arg)
{
	rng_feed((rng_info*)arg);
}


static int32
rng_timer_hook(timer* timer)
{
	rng_info* info = (rng_info*)timer->user_data;
	sDPC->queue_dpc(info->dpcHandle, rng_dpc, info);
	return B_HANDLED_INTERRUPT;
}


// #pragma mark - driver


static float
rng_supports_device(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0) {
		return 0.0f;
	}

	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, "fdt/compatible", &compatible,
			false) != B_OK || strcmp(compatible, "amlogic,meson-rng") != 0) {
		return 0.0f;
	}

	fdt_device_module_info* module;
	fdt_device* dev;
	if (sDeviceManager->get_driver(parent, (driver_module_info**)&module,
			(void**)&dev) != B_OK) {
		return 0.0f;
	}
	int length;
	const char* status = (const char*)module->get_prop(dev, "status", &length);
	if (status != NULL && strcmp(status, "okay") != 0
		&& strcmp(status, "ok") != 0) {
		return 0.0f;
	}

	// Later SoCs (G12A) have the same generator, but it and the clock gates
	// are at other addresses.
	uint64 regs, regsLength;
	if (!module->get_reg(dev, 0, &regs, &regsLength) || regs != RNG_BASE)
		return 0.0f;
	return 0.8f;
}


static status_t
rng_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Amlogic random number generator" }},
		{}
	};
	return sDeviceManager->register_node(parent, RNG_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


/*!	Reading registers of a block without clock can hang the bus, so this comes
	before any access to the generator.
*/
static status_t
rng_enable_clock()
{
	void* address;
	area_id area = map_physical_memory("meson hiu", HIU_BASE, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&address);
	if (area < 0)
		return area;

	// Other drivers change this register too, only write it if needed.
	volatile uint32* gate
		= (volatile uint32*)((addr_t)address + HHI_GCLK_MPEG0);
	if ((*gate & GCLK_MPEG0_RNG) == 0) {
		*gate |= GCLK_MPEG0_RNG;
		(void)*gate;
		spin(100);
	}

	delete_area(area);
	return B_OK;
}


static void
rng_free(rng_info* info)
{
	if (info->dpcHandle != NULL)
		sDPC->delete_dpc_queue(info->dpcHandle);
	if (info->registersArea >= 0)
		delete_area(info->registersArea);
	delete info;
}


static status_t
rng_init_driver(device_node* node, void** _cookie)
{
	status_t status = rng_enable_clock();
	if (status != B_OK)
		return status;

	rng_info* info = new(std::nothrow) rng_info;
	if (info == NULL)
		return B_NO_MEMORY;
	memset(info, 0, sizeof(*info));

	info->registersArea = map_physical_memory("meson rng", RNG_BASE,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA,
		(void**)&info->data);
	if (info->registersArea < 0) {
		status = info->registersArea;
		rng_free(info);
		return status;
	}

	// some entropy right away
	if (!rng_feed(info)) {
		ERROR("the generator repeats %#" B_PRIx32 ", not using it\n",
			*info->data);
		rng_free(info);
		return B_IO_ERROR;
	}

	status = sDPC->new_dpc_queue(&info->dpcHandle, "meson rng",
		B_LOW_PRIORITY);
	if (status != B_OK) {
		rng_free(info);
		return status;
	}

	info->readTimer.user_data = info;
	status = add_timer(&info->readTimer, &rng_timer_hook, 1000000,
		B_PERIODIC_TIMER);
	if (status != B_OK) {
		rng_free(info);
		return status;
	}

	*_cookie = info;
	return B_OK;
}


static void
rng_uninit_driver(void* _cookie)
{
	rng_info* info = (rng_info*)_cookie;
	cancel_timer(&info->readTimer);
	rng_free(info);
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ RANDOM_FOR_CONTROLLER_MODULE_NAME, (module_info**)&sRandom },
	{ B_DPC_MODULE_NAME, (module_info**)&sDPC },
	{}
};


static driver_module_info sRngDriver = {
	{
		RNG_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	rng_supports_device,
	rng_register_device,
	rng_init_driver,
	rng_uninit_driver,
	NULL,	// register child devices
	NULL,	// rescan
	NULL,	// removed
};


module_info* modules[] = {
	(module_info*)&sRngDriver,
	NULL
};
