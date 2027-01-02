/*
 * Copyright 2027, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Random number generator of the BCM2711 (Raspberry Pi 4 / 400 / CM4), an
	RNG200. Once a second up to 256 random bits go to the kernel's random pool,
	as in jh7110_trng, which this driver is based on.

	The ACPI tables of the Raspberry Pi UEFI firmware don't describe the
	generator. Under that firmware only, the driver attaches to the container
	of the SoC's devices (GDV0) and uses the address of the firmware's device
	tree, once the board revision says BCM2711. If later tables describe the
	generator, it attaches to that device instead.
*/


#include <new>
#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>
#include <device_manager.h>
#include <dpc.h>

#include <bcm2711_mailbox.h>

#include "acpi.h"
#include "random.h"
#include "rng200.h"


#define RNG_DRIVER_MODULE_NAME "busses/random/bcm2711_rng/driver_v1"

#define INFO(x...)	dprintf("bcm2711_rng: " x)


// "brcm,bcm2711-rng200" in bcm2711-rpi-4-b.dtb: 0x7e104000, which the "ranges"
// of /soc translate to this.
static const phys_addr_t kRegistersBase = 0xfe104000;
static const uint32 kRegistersSize = 0x28;

static const uint32 kTagGetBoardRevision = 0x00010002;

static const uint32 kWords = 8;
	// 256 bits
static const uint32 kMaxFailures = 5;
	// in a row, a second apart; a warm-up takes half a second


struct rng_info {
	area_id				registersArea;
	volatile uint32*	registers;

	timer				readTimer;
	void*				dpcHandle;

	rng200_repeats		repeats;
	uint32				failures;
	bool				resetReported;
	bool				feeding;
	bool				disabled;
};


static device_manager_info* sDeviceManager;
static random_for_controller_interface* sRandom;
static dpc_module_info* sDPC;
static acpi_module_info* sACPI;
	// only set during rng_supports_device()


static inline uint32
rng_read(rng_info* info, uint32 offset)
{
	return info->registers[offset / 4];
}


static inline void
rng_write(rng_info* info, uint32 offset, uint32 value)
{
	info->registers[offset / 4] = value;
}


/*!	Also fine if the firmware left the generator running. */
static void
rng_enable(rng_info* info)
{
	rng_write(info, RNG200_BIT_COUNT_THRESHOLD, RNG200_WARMUP_BITS);
	rng_write(info, RNG200_CTRL, RNG200_CTRL_ENABLE);
}


/*!	The sequence of NetBSD's rng200_reset(), then a new warm-up. */
static void
rng_reset(rng_info* info)
{
	rng_write(info, RNG200_CTRL,
		rng_read(info, RNG200_CTRL) & ~RNG200_CTRL_ENABLE_MASK);
	rng_write(info, RNG200_INT_STATUS, 0xffffffff);

	uint32 rbg = rng_read(info, RNG200_RBG_RESET);
	uint32 rng = rng_read(info, RNG200_RNG_RESET);
	rng_write(info, RNG200_RBG_RESET, rbg | RNG200_RESET);
	rng_write(info, RNG200_RNG_RESET, rng | RNG200_RESET);
	rng_write(info, RNG200_RNG_RESET, rng & ~RNG200_RESET);
	rng_write(info, RNG200_RBG_RESET, rbg & ~RNG200_RESET);

	rng_enable(info);
}


/*!	Feeds what the FIFO has to the random pool, without waiting for more.
	Returns what is wrong if nothing was fed, otherwise NULL.
*/
static const char*
rng_feed(rng_info* info)
{
	uint32 status = rng_read(info, RNG200_INT_STATUS);
	if (rng200_health_failed(status)) {
		if (!info->resetReported) {
			INFO("health test failed (status %#" B_PRIx32 "), resetting\n",
				status);
			info->resetReported = true;
		}
		rng_reset(info);
		return "its health tests fail";
	}

	uint32 count = rng200_words_ready(rng_read(info, RNG200_BIT_COUNT),
		rng_read(info, RNG200_FIFO_COUNT), kWords);
	if (count == 0)
		return "it has no output";

	uint32 words[kWords];
	for (uint32 i = 0; i < count; i++)
		words[i] = rng_read(info, RNG200_FIFO_DATA);
	if (rng200_is_stuck(&info->repeats, words, count))
		return "it repeats one value";

	for (uint32 i = 0; i < count; i += 2) {
		sRandom->queue_randomness(words[i]
			| ((uint64)words[i + 1] << 32));
	}
	return NULL;
}


static void
rng_dpc(void* arg)
{
	rng_info* info = (rng_info*)arg;
	if (info->disabled)
		return;

	const char* error = rng_feed(info);
	if (error == NULL) {
		info->failures = 0;
		if (!info->feeding) {
			INFO("feeding the random pool\n");
			info->feeding = true;
		}
	} else if (++info->failures == kMaxFailures) {
		INFO("not using the generator any more: %s\n", error);
		info->disabled = true;
	}
}


static int32
rng_timer_hook(timer* timer)
{
	rng_info* info = (rng_info*)timer->user_data;
	sDPC->queue_dpc(info->dpcHandle, rng_dpc, info);
	return B_HANDLED_INTERRUPT;
}


// #pragma mark - ACPI


static acpi_status
check_resource(ACPI_RESOURCE* resource, void* _found)
{
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32
		&& resource->Data.FixedMemory32.Address == kRegistersBase
		&& resource->Data.FixedMemory32.AddressLength >= kRegistersSize) {
		*(bool*)_found = true;
		return AE_CTRL_TERMINATE;
	}
	return AE_OK;
}


/*!	Sets \a _found if the ACPI device \a handle describes the generator. */
static acpi_status
check_device(acpi_handle handle, uint32 level, void* _found, void** _value)
{
	sACPI->walk_resources(handle, (char*)"_CRS", check_resource, _found);
	return *(bool*)_found ? AE_CTRL_TERMINATE : AE_OK;
}


static float
acpi_support(const char* path)
{
	// only with the tables of the Raspberry Pi UEFI firmware
	ACPI_TABLE_HEADER* header;
	if (sACPI->get_table(ACPI_SIG_DSDT, 0, (void**)&header) != B_OK
		|| strncmp(header->OemId, "RPIFDN", 6) != 0) {
		return 0.0f;
	}

	acpi_handle handle;
	if (sACPI->get_handle(NULL, path, &handle) != B_OK)
		return 0.0f;

	bool described = false;
	check_device(handle, 0, &described, NULL);
	if (described)
		return 0.8f;

	acpi_handle container;
	if (sACPI->get_handle(NULL, "\\_SB_.GDV0", &container) != B_OK
		|| handle != container) {
		return 0.0f;
	}
	sACPI->walk_namespace(ACPI_ROOT_OBJECT, ACPI_TYPE_DEVICE, UINT32_MAX,
		check_device, NULL, &described, NULL);
	return described ? 0.0f : 0.6f;
}


// #pragma mark - driver


static float
rng_supports_device(device_node* parent)
{
	// Only ACPI devices have a path. The ACPI module is no dependency of this
	// one: without ACPI, it would fail again for each device tree node.
	const char* path;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_PATH_ITEM, &path,
			false) != B_OK
		|| get_module(B_ACPI_MODULE_NAME, (module_info**)&sACPI) != B_OK) {
		return 0.0f;
	}

	float support = acpi_support(path);
	put_module(B_ACPI_MODULE_NAME);
	return support;
}


static status_t
rng_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "BCM2711 random number generator" }},
		{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_KEEP_DRIVER_LOADED }},
		{}
	};
	return sDeviceManager->register_node(parent, RNG_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


/*!	The Raspberry Pi 3 has the same firmware, but another generator. */
static bool
is_bcm2711(uint32& revision)
{
	bcm2711_mailbox_module_info* mailbox;
	if (get_module(BCM2711_MAILBOX_MODULE_NAME, (module_info**)&mailbox)
			!= B_OK) {
		return false;
	}
	revision = 0;
	status_t status = mailbox->property(kTagGetBoardRevision, &revision, 1);
	put_module(BCM2711_MAILBOX_MODULE_NAME);
	return status == B_OK && rng200_is_bcm2711_board(revision);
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
	// nothing is mapped before this
	uint32 revision;
	if (!is_bcm2711(revision))
		return B_DEVICE_NOT_FOUND;

	rng_info* info = new(std::nothrow) rng_info;
	if (info == NULL)
		return B_NO_MEMORY;
	memset(info, 0, sizeof(*info));

	info->registersArea = map_physical_memory("bcm2711 rng", kRegistersBase,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&info->registers);
	status_t status = info->registersArea;
	if (status >= 0) {
		status = sDPC->new_dpc_queue(&info->dpcHandle, "bcm2711 rng",
			B_LOW_PRIORITY);
	}
	if (status != B_OK) {
		rng_free(info);
		return status;
	}

	// how the firmware left it
	INFO("board revision %#" B_PRIx32 ", control %#" B_PRIx32 ", status %#"
		B_PRIx32 ", %" B_PRIu32 " bits generated, FIFO count %" B_PRIu32 "\n",
		revision, rng_read(info, RNG200_CTRL),
		rng_read(info, RNG200_INT_STATUS), rng_read(info, RNG200_BIT_COUNT),
		rng_read(info, RNG200_FIFO_COUNT) & RNG200_FIFO_COUNT_MASK);
	rng_enable(info);

	info->readTimer.user_data = info;
	status = add_timer(&info->readTimer, &rng_timer_hook, 1000000,
		B_PERIODIC_TIMER);
	if (status != B_OK) {
		rng_free(info);
		return status;
	}

	// some entropy right away
	sDPC->queue_dpc(info->dpcHandle, rng_dpc, info);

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
