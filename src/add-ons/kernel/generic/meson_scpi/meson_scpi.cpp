/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Messages to the system control processor (SCP) of the Amlogic S905X, as
	one module for all drivers that use it.

	The SCP runs Amlogic's firmware, loaded by the boot loader. It speaks the
	first version of ARM's System Control and Processor Interface (SCPI), from
	before the published version 1.0 (ARM DUI 0922): other command numbers,
	and no command word in the shared memory. The S905X datasheet does not
	describe it. The addresses are in the device trees of Beelink (Android,
	"amlogic, meson_mhu") and Linux (meson-gx.dtsi); the command numbers and the
	layout of the messages were looked up in Linux (drivers/firmware/arm_scpi.c,
	drivers/mailbox/platform_mhu.c). Only these facts were used, no code.

	A channel has a doorbell in each direction and 1 KB of the SCP's memory,
	one half for each direction. The value written to the doorbell is the
	command; the SCP clears it when it has read the request, and rings ours when
	the reply is there: a status word and the data.
*/


#include <meson_scpi.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

extern "C" {
#include <libfdt.h>
}


#define ERROR(x...)	dprintf("meson_scpi: " x)


extern void* gFDT;

static const phys_addr_t kDoorbellBase = 0xc883c000;
static const phys_addr_t kMemoryBase = 0xc8013000;

// The pins of bank GPIOAO, as in NetBSD's mesongxl_pinctrl.c. A set bit makes
// the pin an input.
static const phys_addr_t kAlwaysOnBase = 0xc8100000;
static const uint32 kPinDirection = 0x24 / 4;
static const uint32 kPowerKey = 1 << 2;		// GPIOAO_2

// registers of a doorbell
static const uint32 kSet = 0x0 / 4;
static const uint32 kState = 0x4 / 4;
static const uint32 kClear = 0x8 / 4;

struct scpi_channel {
	uint32	toUs;		// offsets of the doorbells
	uint32	toSCP;
	uint32	reply;		// offsets in the shared memory
	uint32	request;
	bool	replyDue;	// of a command that timed out
	uint32	lastStatus;	// so that a repeated error is logged once
};

static scpi_channel sLowPriority = { 0x410, 0x434, 0x000, 0x200 };

// The firmware expects each command on its own channel.
static const uint32 kGetSensorValue = 0x1c;	// low priority

static const uint32 kCommandSizeShift = 20;

static const uint32 kSoCTemperatureSensor = 0;

static const bigtime_t kTimeout = 100000;


static mutex sLock = MUTEX_INITIALIZER("meson scpi");
static area_id sDoorbellArea = -1;
static area_id sMemoryArea = -1;
static volatile uint32* sDoorbells;
static volatile uint32* sMemory;


static inline void
device_barrier()
{
	asm volatile("dsb sy" : : : "memory");
}


/*!	Sends \a command with the \a requestSize bytes (up to 4) of \a request,
	and copies \a replyWords words of the reply to \a reply.
*/
static status_t
send_command(scpi_channel& channel, uint32 command, uint32 request,
	uint32 requestSize, uint32* reply, uint32 replyWords)
{
	MutexLocker locker(sLock);

	volatile uint32* toUs = sDoorbells + channel.toUs / 4;
	volatile uint32* toSCP = sDoorbells + channel.toSCP / 4;

	// A reply does not say to which command it belongs. After a timeout, the
	// channel is of no use until the late reply is there.
	if (toSCP[kState] != 0 || (channel.replyDue && toUs[kState] == 0))
		return B_BUSY;
	channel.replyDue = false;
	toUs[kClear] = toUs[kState];

	sMemory[channel.request / 4] = B_HOST_TO_LENDIAN_INT32(request);
	device_barrier();
	toSCP[kSet] = command | (requestSize << kCommandSizeShift);

	bigtime_t timeout = system_time() + kTimeout;
	while (toUs[kState] == 0) {
		if (system_time() >= timeout) {
			channel.replyDue = true;
			ERROR("no reply to command %#" B_PRIx32 "\n", command);
			return B_TIMED_OUT;
		}
		snooze(50);
	}
	device_barrier();

	volatile uint32* memory = sMemory + channel.reply / 4;
	uint32 status = B_LENDIAN_TO_HOST_INT32(memory[0]);
	for (uint32 i = 0; i < replyWords; i++)
		reply[i] = B_LENDIAN_TO_HOST_INT32(memory[i + 1]);
	device_barrier();
	toUs[kClear] = toUs[kState];

	if (status != 0 && status != channel.lastStatus) {
		ERROR("command %#" B_PRIx32 " failed: %" B_PRIu32 "\n", command,
			status);
	}
	channel.lastStatus = status;
	return status == 0 ? B_OK : B_ERROR;
}


static status_t
get_temperature(int32* _celsius)
{
	uint32 reply;
	status_t status = send_command(sLowPriority, kGetSensorValue,
		kSoCTemperatureSensor, 2, &reply, 1);
	if (status != B_OK)
		return status;

	// -1 is the firmware's answer when the sensor's ADC is not set up. The
	// lowest junction temperature is 0 C (S905X datasheet, table II.10.1).
	int32 celsius = (int32)reply;
	if (celsius < 0 || celsius > 150)
		return B_BAD_DATA;
	*_celsius = celsius;
	return B_OK;
}


// #pragma mark - module


/*!	Releases the power key: a low level of its pin is a pressed key, which starts
	the machine again as soon as it is off, and the boot loader can leave the pin
	as an output that is low. As an input it has a pull-up (S905X datasheet, page
	18).
*/
static void
prepare_power_off(bool reboot, void*)
{
	if (reboot || fdt_node_check_compatible(gFDT, 0, "amlogic,s905x") != 0)
		return;

	volatile uint32* registers;
	area_id area = map_physical_memory("meson always-on", kAlwaysOnBase,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&registers);
	if (area < 0)
		return;
	registers[kPinDirection] |= kPowerKey;
	device_barrier();
	snooze(10000);
		// the pin was high by then on the Beelink Mini MXIII II
	delete_area(area);
}


static void
uninit()
{
	unregister_kernel_shutdown_hook(&prepare_power_off, NULL);
	if (sDoorbellArea >= 0)
		delete_area(sDoorbellArea);
	if (sMemoryArea >= 0)
		delete_area(sMemoryArea);
	sDoorbellArea = sMemoryArea = -1;
}


static status_t
init()
{
	// only on the GXBB and GXL, which have the addresses above
	if (gFDT == NULL || fdt_node_offset_by_compatible(gFDT, -1,
			"amlogic,meson-gxbb-scpi") < 0) {
		return B_DEVICE_NOT_FOUND;
	}

	sDoorbellArea = map_physical_memory("meson scpi doorbells", kDoorbellBase,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&sDoorbells);
	sMemoryArea = map_physical_memory("meson scpi memory", kMemoryBase,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&sMemory);
	if (sDoorbellArea < 0 || sMemoryArea < 0) {
		uninit();
		return B_NO_MEMORY;
	}

	// whatever the boot loader left behind
	volatile uint32* toSCP = sDoorbells + sLowPriority.toSCP / 4;
	toSCP[kClear] = toSCP[kState];

	// Without this hook the machine works, but may not stay off. That is also so
	// if nothing loads this module: today only meson_thermal does, when /dev/power
	// is first scanned (by power_daemon). B_KEEP_LOADED keeps the hook from then
	// on, also if meson_thermal finds no temperature and gives up.
	if (register_kernel_shutdown_hook(&prepare_power_off, NULL, NULL) != B_OK)
		ERROR("the power key will not be released before a power off\n");
	return B_OK;
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init();
		case B_MODULE_UNINIT:
			uninit();
			return B_OK;
	}
	return B_ERROR;
}


static meson_scpi_module_info sModule = {
	{
		MESON_SCPI_MODULE_NAME,
		B_KEEP_LOADED,
		std_ops
	},
	get_temperature
};


module_info* modules[] = {
	(module_info*)&sModule,
	NULL
};
