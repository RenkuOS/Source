/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	The green status LED of the Milk-V Mars (LED1 on the schematic).

	The LED is switched by the always-on GPIO 3 of the StarFive JH7110
	(RGPIO3, "STS_PWR"), through a transistor: a high output lights it. The
	red LED next to it is the power LED and cannot be switched.

	The device tree does not describe the LED, so the driver attaches to the
	always-on pin controller ("starfive,jh7110-aon-pinctrl") only on a board
	whose root node is compatible with "milkv,mars". Only the bytes of GPIO 3
	are changed: GPIO 0 and 1 are the boot mode switch.

	misc/status_led takes one command per write:
		on, off			switch the LED
		blink <ms>		toggle it every <ms> milliseconds (20 - 10000)
		flash			light it for a short moment, then return to off
	Reading it gives the current state.

	Register layout of the always-on pin controller (facts from the Linux
	pinctrl-starfive-jh7110 drivers): one byte per GPIO in DOEN (0x0, 0 means
	output enabled) and DOUT (0x4, 1 means high), the pin levels in the low
	bits of GPIOIN (0x2c).
*/


#include <Drivers.h>
#include <Errors.h>
#include <KernelExport.h>

#include <ctype.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <bus/FDT.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

extern "C" {
#include <libfdt.h>
}


#define LED_DRIVER_MODULE_NAME	"drivers/gpio/mars_status_led/driver_v1"
#define LED_DEVICE_MODULE_NAME	"drivers/gpio/mars_status_led/device_v1"
#define LED_DEVICE_PATH			"misc/status_led"

#define INFO(x...)	dprintf("mars_status_led: " x)


// always-on pin controller
#define AON_DOEN				0x00
#define AON_DOUT				0x04
#define AON_GPIOIN				0x2c

#define LED_GPIO				3
#define LED_SHIFT				(8 * LED_GPIO)
#define DOEN_MASK				(0x7u << LED_SHIFT)
#define DOUT_MASK				(0xfu << LED_SHIFT)
#define DOUT_HIGH				(0x1u << LED_SHIFT)

#define MIN_BLINK_PERIOD		20000
#define MAX_BLINK_PERIOD		10000000
#define FLASH_LENGTH			30000

extern void* gFDT;


enum led_mode {
	LED_OFF,
	LED_ON,
	LED_BLINK,
};


struct led_info {
	device_node*		node;
	area_id				area;
	volatile uint32*	regs;

	mutex				lock;
	led_mode			mode;
	bigtime_t			blinkPeriod;
	bigtime_t			flashUntil;
	bool				lit;

	uint32				savedEnable;
	uint32				savedOutput;

	thread_id			thread;
	sem_id				wakeUp;
	volatile bool		quit;
};


static const char* const kCompatible = "starfive,jh7110-aon-pinctrl";
static const char* const kBoard = "milkv,mars";

static device_manager_info* sDeviceManager;


static fdt_device_module_info*
get_fdt(device_node* node, fdt_device** _dev)
{
	fdt_device_module_info* module;
	if (sDeviceManager->get_driver(node, (driver_module_info**)&module,
			(void**)_dev) != B_OK) {
		return NULL;
	}
	return module;
}


static inline volatile uint32*
reg(led_info* info, uint32 offset)
{
	return info->regs + offset / 4;
}


/*!	Drives the LED. The caller holds the lock. */
static void
set_led(led_info* info, bool lit)
{
	uint32 output = *reg(info, AON_DOUT) & ~DOUT_MASK;
	if (lit)
		output |= DOUT_HIGH;
	*reg(info, AON_DOUT) = output;
	info->lit = lit;
}


/*!	Lights the LED for the mode, or a flash, as due now. The caller holds the
	lock.
*/
static void
update_led(led_info* info)
{
	bool lit;
	if (info->flashUntil > system_time())
		lit = true;
	else if (info->mode == LED_BLINK)
		lit = (system_time() / info->blinkPeriod) % 2 == 0;
	else
		lit = info->mode == LED_ON;

	if (lit != info->lit)
		set_led(info, lit);
}


static status_t
led_thread(void* data)
{
	led_info* info = (led_info*)data;

	while (!info->quit) {
		MutexLocker locker(info->lock);
		update_led(info);

		bigtime_t now = system_time();
		bigtime_t wait = B_INFINITE_TIMEOUT;
		if (info->flashUntil > now)
			wait = info->flashUntil - now;
		if (info->mode == LED_BLINK) {
			bigtime_t toggle = info->blinkPeriod
				- now % info->blinkPeriod;
			if (wait == B_INFINITE_TIMEOUT || toggle < wait)
				wait = toggle;
		}
		locker.Unlock();

		if (wait == B_INFINITE_TIMEOUT)
			acquire_sem(info->wakeUp);
		else
			acquire_sem_etc(info->wakeUp, 1, B_RELATIVE_TIMEOUT, wait);
	}
	return B_OK;
}


/*!	Runs one command. The caller holds the lock. */
static status_t
run_command(led_info* info, const char* command)
{
	if (strcmp(command, "on") == 0) {
		info->mode = LED_ON;
	} else if (strcmp(command, "off") == 0) {
		info->mode = LED_OFF;
	} else if (strcmp(command, "flash") == 0) {
		info->flashUntil = system_time() + FLASH_LENGTH;
	} else if (strncmp(command, "blink", 5) == 0) {
		const char* number = command + 5;
		while (*number == ' ')
			number++;
		if (!isdigit(*number))
			return B_BAD_VALUE;
		bigtime_t period = (bigtime_t)strtoul(number, NULL, 10) * 1000;
		if (period < MIN_BLINK_PERIOD || period > MAX_BLINK_PERIOD)
			return B_BAD_VALUE;
		info->mode = LED_BLINK;
		info->blinkPeriod = period;
	} else
		return B_BAD_VALUE;

	update_led(info);
	release_sem_etc(info->wakeUp, 1, B_DO_NOT_RESCHEDULE);
	return B_OK;
}


//	#pragma mark - device module


static status_t
led_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
led_uninit_device(void* deviceCookie)
{
}


static status_t
led_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	*_cookie = deviceCookie;
	return B_OK;
}


static status_t
led_close(void* cookie)
{
	return B_OK;
}


static status_t
led_free(void* cookie)
{
	return B_OK;
}


static status_t
led_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	led_info* info = (led_info*)cookie;

	char text[64];
	MutexLocker locker(info->lock);
	int length;
	switch (info->mode) {
		case LED_ON:
			length = snprintf(text, sizeof(text), "on\n");
			break;
		case LED_BLINK:
			length = snprintf(text, sizeof(text), "blink %" B_PRId64 "\n",
				info->blinkPeriod / 1000);
			break;
		default:
			length = snprintf(text, sizeof(text), "off\n");
			break;
	}
	locker.Unlock();

	if (position < 0)
		return B_BAD_VALUE;
	if (position >= length) {
		*_length = 0;
		return B_OK;
	}
	size_t count = min_c(*_length, (size_t)(length - position));
	if (user_memcpy(buffer, text + position, count) != B_OK)
		return B_BAD_ADDRESS;
	*_length = count;
	return B_OK;
}


static status_t
led_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	led_info* info = (led_info*)cookie;

	char command[32];
	size_t length = min_c(*_length, sizeof(command) - 1);
	if (user_memcpy(command, buffer, length) != B_OK)
		return B_BAD_ADDRESS;
	command[length] = '\0';

	// one command per write, trailing white space ignored
	while (length > 0 && isspace(command[length - 1]))
		command[--length] = '\0';

	MutexLocker locker(info->lock);
	status_t status = run_command(info, command);
	if (status != B_OK)
		return status;
	return B_OK;
}


static status_t
led_control(void* cookie, uint32 op, void* arg, size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module


static float
led_supports_device(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0) {
		return 0.0f;
	}

	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, "fdt/compatible", &compatible,
			false) != B_OK || strcmp(compatible, kCompatible) != 0) {
		return 0.0f;
	}

	// GPIO 3 is the status LED only on the Milk-V Mars
	if (gFDT == NULL || fdt_node_check_compatible(gFDT, 0, kBoard) != 0)
		return 0.0f;

	return 0.8f;
}


static status_t
led_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Milk-V Mars status LED" }},
		{}
	};
	return sDeviceManager->register_node(parent, LED_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
led_init_driver(device_node* node, void** _cookie)
{
	device_node* fdtNode = sDeviceManager->get_parent_node(node);
	fdt_device* dev;
	fdt_device_module_info* module = get_fdt(fdtNode, &dev);
	uint64 regs = 0, regsLength = 0;
	bool found = module != NULL
		&& module->get_reg(dev, 0, &regs, &regsLength);
	sDeviceManager->put_node(fdtNode);
	if (!found || regsLength < AON_GPIOIN + 4)
		return B_BAD_DATA;

	led_info* info = new(std::nothrow) led_info;
	if (info == NULL)
		return B_NO_MEMORY;
	memset((void*)info, 0, sizeof(led_info));
	info->node = node;
	info->thread = -1;
	mutex_init(&info->lock, "mars status led");

	info->area = map_physical_memory("mars status led", regs, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&info->regs);
	if (info->area < 0) {
		status_t status = info->area;
		mutex_destroy(&info->lock);
		delete info;
		return status;
	}

	info->savedEnable = *reg(info, AON_DOEN);
	info->savedOutput = *reg(info, AON_DOUT);
	INFO("pin controller at %#" B_PRIx64 ": DOEN %#08" B_PRIx32 ", DOUT %#08"
		B_PRIx32 ", GPIOIN %#" B_PRIx32 "\n", regs, info->savedEnable,
		info->savedOutput, *reg(info, AON_GPIOIN));

	info->wakeUp = create_sem(0, "mars status led");
	if (info->wakeUp < 0) {
		status_t status = info->wakeUp;
		delete_area(info->area);
		mutex_destroy(&info->lock);
		delete info;
		return status;
	}

	// GPIO 3 as an output, the LED as the firmware left it
	info->lit = (info->savedOutput & DOUT_MASK) == DOUT_HIGH;
	info->mode = info->lit ? LED_ON : LED_OFF;
	*reg(info, AON_DOEN) = info->savedEnable & ~DOEN_MASK;

	info->thread = spawn_kernel_thread(led_thread, "mars status led",
		B_LOW_PRIORITY, info);
	if (info->thread < 0) {
		status_t status = info->thread;
		*reg(info, AON_DOEN) = info->savedEnable;
		delete_sem(info->wakeUp);
		delete_area(info->area);
		mutex_destroy(&info->lock);
		delete info;
		return status;
	}
	resume_thread(info->thread);

	*_cookie = info;
	return B_OK;
}


static void
led_uninit_driver(void* cookie)
{
	led_info* info = (led_info*)cookie;

	info->quit = true;
	release_sem(info->wakeUp);
	status_t result;
	wait_for_thread(info->thread, &result);

	// GPIO 3 back as the firmware set it up
	*reg(info, AON_DOUT) = (*reg(info, AON_DOUT) & ~DOUT_MASK)
		| (info->savedOutput & DOUT_MASK);
	*reg(info, AON_DOEN) = (*reg(info, AON_DOEN) & ~DOEN_MASK)
		| (info->savedEnable & DOEN_MASK);

	delete_sem(info->wakeUp);
	delete_area(info->area);
	mutex_destroy(&info->lock);
	delete info;
}


static status_t
led_register_child_devices(void* cookie)
{
	led_info* info = (led_info*)cookie;
	return sDeviceManager->publish_device(info->node, LED_DEVICE_PATH,
		LED_DEVICE_MODULE_NAME);
}


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


static driver_module_info sLedDriver = {
	{
		LED_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	led_supports_device,
	led_register_device,
	led_init_driver,
	led_uninit_driver,
	led_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sLedDevice = {
	{
		LED_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	led_init_device,
	led_uninit_device,
	NULL,	// removed

	led_open,
	led_close,
	led_free,
	led_read,
	led_write,
	NULL,	// io
	led_control,

	NULL,	// select
	NULL,	// deselect
};


module_info* modules[] = {
	(module_info*)&sLedDriver,
	(module_info*)&sLedDevice,
	NULL
};
