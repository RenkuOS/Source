/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	LEDs on GPIOs, as the device tree describes them ("gpio-leds"): each
	child node of a gpio-leds node is one LED, with its pin in "gpios", its
	name in "label" and its state at start in "default-state".

	Each LED is published as /dev/misc/led/<label>. Reading it gives "0" or
	"1"; writing "0" or "1" switches it off or on. What an LED shows (the
	Wi-Fi link, the disk...) is decided in userland, by the LED's name.

	The pins are driven through the Tegra GPIO module; LEDs on another GPIO
	controller are not supported yet.
*/


#include <new>
#include <stdio.h>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <gpio/tegra.h>


#define GPIO_LEDS_DRIVER_MODULE_NAME	"drivers/misc/gpio_leds/driver_v1"
#define GPIO_LEDS_DEVICE_MODULE_NAME	"drivers/misc/gpio_leds/device_v1"

#define TRACE_LEDS(x...)	dprintf("gpio_leds: " x)

// the flags cell of a GPIO specifier
#define GPIO_ACTIVE_LOW		1

#define LED_NAME_LENGTH		32


struct gpio_led {
	device_node*	node;
	uint32			pin;
	bool			activeLow;
	mutex			lock;		// keeps "on" and the pin the same
	bool			on;
	char			name[LED_NAME_LENGTH];
};


static device_manager_info* sDeviceManager;
static tegra_gpio_interface* sTegraGPIO;


static status_t
set_led(gpio_led* led, bool on)
{
	MutexLocker locker(led->lock);
	status_t status = sTegraGPIO->write(led->pin, on != led->activeLow);
	if (status == B_OK)
		led->on = on;
	return status;
}


/*!	The LED's name, usable in a path: "label", or else the node's name. */
static void
led_name(fdt_device_module_info* fdt, fdt_device* device, char* name)
{
	int length;
	const char* label = (const char*)fdt->get_prop(device, "label", &length);
	if (label == NULL || length <= 1)
		label = fdt->get_name(device);
	strlcpy(name, label != NULL ? label : "led", LED_NAME_LENGTH);
	for (char* c = name; *c != '\0'; c++) {
		if (*c == '/' || *c == ' ')
			*c = '-';
	}
}


/*!	Whether the controller the phandle names is a Tegra GPIO controller. */
static bool
is_tegra_gpio(fdt_device_module_info* fdt, fdt_device* device,
	uint32 phandle)
{
	device_node* busNode = fdt->get_bus(device);
	fdt_bus_module_info* busModule;
	fdt_bus* bus;
	if (sDeviceManager->get_driver(busNode, (driver_module_info**)&busModule,
			(void**)&bus) != B_OK) {
		return false;
	}
	device_node* controller = busModule->node_by_phandle(bus, phandle);
	if (controller == NULL)
		return false;

	const char* compatible;
	return sDeviceManager->get_attr_string(controller, "fdt/compatible",
			&compatible, false) == B_OK
		&& strcmp(compatible, "nvidia,tegra20-gpio") == 0;
}


//	#pragma mark - driver


/*!	\a parent is a device tree node; it is an LED if its own parent is a
	gpio-leds node.
*/
static float
gpio_leds_supports_device(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0) {
		return 0.0f;
	}

	device_node* leds = sDeviceManager->get_parent_node(parent);
	if (leds == NULL)
		return 0.0f;
	const char* compatible;
	bool isLed = sDeviceManager->get_attr_string(leds, "fdt/compatible",
			&compatible, false) == B_OK
		&& strcmp(compatible, "gpio-leds") == 0;
	sDeviceManager->put_node(leds);

	return isLed ? 1.0f : 0.0f;
}


static status_t
gpio_leds_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "GPIO LED" }},
		// uninitializing the driver switches the LED off
		{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_KEEP_DRIVER_LOADED }},
		{}
	};

	return sDeviceManager->register_node(parent, GPIO_LEDS_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
gpio_leds_init_driver(device_node* node, void** _cookie)
{
	device_node* parent = sDeviceManager->get_parent_node(node);
	fdt_device_module_info* fdt;
	fdt_device* device;
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&fdt, (void**)&device);
	sDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	// <phandle pin flags>
	int length;
	const uint32* cells = (const uint32*)fdt->get_prop(device, "gpios",
		&length);
	if (cells == NULL || length < 12)
		return B_ENTRY_NOT_FOUND;
	uint32 phandle = B_BENDIAN_TO_HOST_INT32(cells[0]);
	if (!is_tegra_gpio(fdt, device, phandle)) {
		TRACE_LEDS("%s: not on a Tegra GPIO controller\n",
			fdt->get_name(device));
		return B_NOT_SUPPORTED;
	}

	// one reference for each LED
	status = get_module(TEGRA_GPIO_MODULE_NAME, (module_info**)&sTegraGPIO);
	if (status != B_OK)
		return status;

	gpio_led* led = new(std::nothrow) gpio_led;
	if (led == NULL) {
		put_module(TEGRA_GPIO_MODULE_NAME);
		return B_NO_MEMORY;
	}
	led->node = node;
	led->pin = B_BENDIAN_TO_HOST_INT32(cells[1]);
	led->activeLow
		= (B_BENDIAN_TO_HOST_INT32(cells[2]) & GPIO_ACTIVE_LOW) != 0;
	led_name(fdt, device, led->name);

	status = sTegraGPIO->acquire(led->pin, "gpio-leds");
	if (status != B_OK) {
		TRACE_LEDS("%s: pin %" B_PRIu32 " is taken\n", led->name, led->pin);
		delete led;
		put_module(TEGRA_GPIO_MODULE_NAME);
		return status;
	}

	// "on", or "keep" (as the firmware left it), else off
	const char* state = (const char*)fdt->get_prop(device, "default-state",
		&length);
	bool on = false;
	if (state != NULL && strcmp(state, "on") == 0)
		on = true;
	else if (state != NULL && strcmp(state, "keep") == 0)
		on = sTegraGPIO->read(led->pin) != led->activeLow;
	status = sTegraGPIO->configure_output(led->pin, on != led->activeLow);
	if (status != B_OK) {
		sTegraGPIO->release(led->pin, "gpio-leds");
		delete led;
		put_module(TEGRA_GPIO_MODULE_NAME);
		return status;
	}
	mutex_init(&led->lock, "gpio led");
	led->on = on;

	// what the LED is meant to show: userland decides, by its name
	const char* trigger = (const char*)fdt->get_prop(device,
		"linux,default-trigger", &length);

	TRACE_LEDS("%s on pin %" B_PRIu32 "%s, %s%s%s\n", led->name, led->pin,
		led->activeLow ? " (active low)" : "", on ? "on" : "off",
		trigger != NULL ? ", meant for " : "", trigger != NULL ? trigger : "");
	*_cookie = led;
	return B_OK;
}


static void
gpio_leds_uninit_driver(void* cookie)
{
	gpio_led* led = (gpio_led*)cookie;
	set_led(led, false);
	sTegraGPIO->release(led->pin, "gpio-leds");
	mutex_destroy(&led->lock);
	delete led;
	put_module(TEGRA_GPIO_MODULE_NAME);
}


static status_t
gpio_leds_register_child_devices(void* cookie)
{
	gpio_led* led = (gpio_led*)cookie;
	char path[64];
	snprintf(path, sizeof(path), "misc/led/%s", led->name);
	status_t status = sDeviceManager->publish_device(led->node, path,
		GPIO_LEDS_DEVICE_MODULE_NAME);
	if (status != B_OK) {
		// two LEDs may have the same label, but not the same pin
		snprintf(path, sizeof(path), "misc/led/%s-%" B_PRIu32, led->name,
			led->pin);
		status = sDeviceManager->publish_device(led->node, path,
			GPIO_LEDS_DEVICE_MODULE_NAME);
	}
	if (status != B_OK)
		TRACE_LEDS("cannot publish %s: %s\n", path, strerror(status));
	return status;
}


//	#pragma mark - device


static status_t
gpio_leds_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
gpio_leds_uninit_device(void* deviceCookie)
{
}


static status_t
gpio_leds_open(void* deviceCookie, const char* path, int openMode,
	void** _cookie)
{
	*_cookie = deviceCookie;
	return B_OK;
}


static status_t
gpio_leds_close(void* cookie)
{
	return B_OK;
}


static status_t
gpio_leds_free(void* cookie)
{
	return B_OK;
}


static status_t
gpio_leds_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	gpio_led* led = (gpio_led*)cookie;
	char state[3] = { led->on ? '1' : '0', '\n', '\0' };
	if (position >= 2) {
		*_length = 0;
		return B_OK;
	}
	size_t length = 2 - position;
	if (length > *_length)
		length = *_length;
	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(buffer, state + position, length) != B_OK) {
		return B_BAD_ADDRESS;
	}
	*_length = length;
	return B_OK;
}


static status_t
gpio_leds_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	gpio_led* led = (gpio_led*)cookie;
	char value;
	if (*_length == 0)
		return B_OK;
	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(&value, buffer, 1) != B_OK) {
		return B_BAD_ADDRESS;
	}
	if (value != '0' && value != '1')
		return B_BAD_VALUE;

	status_t status = set_led(led, value == '1');
	if (status != B_OK)
		return status;
	// the rest ("\n" and so on) is taken as read
	return B_OK;
}


static status_t
gpio_leds_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


static driver_module_info sGpioLedsDriver = {
	{
		GPIO_LEDS_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	gpio_leds_supports_device,
	gpio_leds_register_device,
	gpio_leds_init_driver,
	gpio_leds_uninit_driver,
	gpio_leds_register_child_devices,
	NULL,	// rescan
	NULL,	// device_removed
};


static device_module_info sGpioLedsDevice = {
	{
		GPIO_LEDS_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	gpio_leds_init_device,
	gpio_leds_uninit_device,
	NULL,	// device_removed

	gpio_leds_open,
	gpio_leds_close,
	gpio_leds_free,
	gpio_leds_read,
	gpio_leds_write,
	NULL,	// io
	gpio_leds_control,

	NULL,	// select
	NULL,	// deselect
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sGpioLedsDriver,
	(module_info*)&sGpioLedsDevice,
	NULL
};
