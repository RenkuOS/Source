/*
 * Copyright 2026, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	GPIO controller of NVIDIA Tegra 2 (nvidia,tegra20-gpio).

	The controller has 224 pins in seven banks of four ports. It is one
	device tree node with one register range and one interrupt per bank.
	The registers are only written with the masked variants, so that
	changing the direction or the level of a pin does not touch the other
	pins of its port, and no read-modify-write is needed.

	The interface is exported as a module and is used directly by the
	other drivers, which may need it before the device manager attaches
	the driver to the device tree node: the controller is then set up from
	the device tree, or from the Tegra 2 defaults. The interrupt handler
	of a bank is installed when a pin of it first asks for an interrupt.
*/


#include <new>
#include <string.h>

#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <gpio/tegra.h>
#include <libfdt.h>


#define TEGRA_GPIO_DRIVER_MODULE_NAME	"busses/gpio/tegra_gpio/driver_v1"

#define TRACE_GPIO(x...)	dprintf("tegra_gpio: " x)


// controller registers
#define TEGRA20_GPIO_BASE				0x6000d000
#define TEGRA_GPIO_BANK_COUNT			7
#define TEGRA_GPIO_PINS_PER_PORT		8
#define TEGRA_GPIO_BANK_STRIDE			0x80

#define TEGRA_GPIO_REG(pin, reg)		(((pin) / 32) * TEGRA_GPIO_BANK_STRIDE \
											+ (((pin) / 8) % 4) * 4 + (reg))
#define TEGRA_GPIO_CNF					0x00
#define TEGRA_GPIO_OE					0x10
#define TEGRA_GPIO_OUT					0x20
#define TEGRA_GPIO_IN					0x30
#define TEGRA_GPIO_INT_STA				0x40
#define TEGRA_GPIO_INT_ENB				0x50
#define TEGRA_GPIO_INT_LVL				0x60
#define TEGRA_GPIO_INT_CLR				0x70
#define TEGRA_GPIO_MASKED_OFFSET		0x800

// a GPIO pin is in GPIO mode when its GPIO_CNF bit is set
#define TEGRA_GPIO_CNF_GPIO				1

// clock and reset controller (TRM 5.4): the GPIO controller is device 8 of
// the L bank. The SET/CLR registers change single bits.
#define TEGRA20_CAR_BASE				0x60006000
#define TEGRA_CAR_RST_DEVICES_L			0x004
#define TEGRA_CAR_CLK_OUT_ENB_L			0x010
#define TEGRA_CAR_RST_DEV_L_CLR			0x304
#define TEGRA_CAR_CLK_ENB_L_SET			0x320
#define TEGRA_CAR_GPIO_BIT				(1U << 8)


struct tegra_gpio {
	device_node*		node;
	area_id				registersArea;
	volatile uint8*		registers;
	mutex				lock;
	char				owners[TEGRA_GPIO_PIN_COUNT][TEGRA_GPIO_OWNER_LENGTH];

	uint32				irqs[TEGRA_GPIO_BANK_COUNT];
	bool				interruptsInstalled[TEGRA_GPIO_BANK_COUNT];
	spinlock			interruptLock;
	tegra_gpio_interrupt_handler handlers[TEGRA_GPIO_PIN_COUNT];
	void*				handlerData[TEGRA_GPIO_PIN_COUNT];
	int32				runningHandlers[TEGRA_GPIO_BANK_COUNT];
};

// The GIC interrupt of each bank, as in the device tree (GIC_SPI 32, 33, 34,
// 35, 55, 87 and 89). The driver replaces these with the values of the
// device tree when it initializes, but the interface may be used before.
static const uint32 kDefaultBankIRQs[TEGRA_GPIO_BANK_COUNT] = {
	64, 65, 66, 67, 87, 119, 121
};


extern void* gFDT;

static device_manager_info* gDeviceManager;
static tegra_gpio* sGPIO;
static mutex sInitLock = MUTEX_INITIALIZER("tegra gpio init");


//	#pragma mark - register access


static inline uint32
pin_register(uint32 pin, uint32 reg)
{
	return TEGRA_GPIO_REG(pin, reg);
}


static inline uint32
read_register(tegra_gpio* gpio, uint32 pin, uint32 reg)
{
	return *(volatile uint32*)(gpio->registers + pin_register(pin, reg));
}


/*!	Writes a single pin of a port through the masked variant of \a reg:
	the upper byte of the value selects the pins that change, the lower
	byte their new level. The other pins of the port are left untouched.
*/
static inline void
write_masked(tegra_gpio* gpio, uint32 pin, uint32 reg, bool set)
{
	uint32 bit = 1U << (pin % TEGRA_GPIO_PINS_PER_PORT);
	uint32 value = set ? bit : 0;

	*(volatile uint32*)(gpio->registers
		+ pin_register(pin, reg + TEGRA_GPIO_MASKED_OFFSET))
		= (bit << 8) | value;
}


static inline bool
is_owner(tegra_gpio* gpio, uint32 pin, const char* owner)
{
	return owner != NULL && strcmp(gpio->owners[pin], owner) == 0;
}


/*!	Disables the interrupt of \a pin, drops a pending event and forgets the
	handler. It does not run anymore afterwards, on no CPU: its data may be
	freed. Called with the controller lock held.
*/
static void
disable_pin_interrupt(tegra_gpio* gpio, uint32 pin)
{
	write_masked(gpio, pin, TEGRA_GPIO_INT_ENB, false);
	*(volatile uint32*)(gpio->registers
		+ pin_register(pin, TEGRA_GPIO_INT_CLR))
		= 1U << (pin % TEGRA_GPIO_PINS_PER_PORT);

	// the interrupt handler takes this lock too: interrupts off
	InterruptsSpinLocker handlerLocker(gpio->interruptLock);
	gpio->handlers[pin] = NULL;
	gpio->handlerData[pin] = NULL;
	handlerLocker.Unlock();

	while (atomic_get(&gpio->runningHandlers[pin / 32]) > 0)
		spin(1);
}


//	#pragma mark - controller


/*!	The firmware leaves the controller running, and the pins it set up
	(Wi-Fi power, the panel, the ULPI PHY reset) depend on that. Should the
	clock be off or the controller held in reset, it is started; it is never
	put into reset, as that would drop the state of all pins.
*/
static void
start_clock()
{
	void* address;
	area_id area = map_physical_memory("tegra car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
	if (area < B_OK) {
		dprintf("tegra_gpio: cannot map the clock controller: %s\n",
			strerror(area));
		return;
	}
	volatile uint8* car = (volatile uint8*)address;

	if ((*(volatile uint32*)(car + TEGRA_CAR_CLK_OUT_ENB_L)
			& TEGRA_CAR_GPIO_BIT) == 0) {
		TRACE_GPIO("the clock was off, starting it\n");
		*(volatile uint32*)(car + TEGRA_CAR_CLK_ENB_L_SET) = TEGRA_CAR_GPIO_BIT;
		spin(2);
	}
	if ((*(volatile uint32*)(car + TEGRA_CAR_RST_DEVICES_L)
			& TEGRA_CAR_GPIO_BIT) != 0) {
		TRACE_GPIO("the controller was in reset, releasing it\n");
		*(volatile uint32*)(car + TEGRA_CAR_RST_DEV_L_CLR) = TEGRA_CAR_GPIO_BIT;
	}

	delete_area(area);
}


/*!	The controller's registers and interrupts, from the device tree, for when
	the interface is used before the device manager attached the driver
	(which happens only on demand). What the tree does not tell keeps its
	default.
*/
static int
cells_of(int node, const char* name, int fallback)
{
	int length;
	const fdt32_t* cells = (const fdt32_t*)fdt_getprop(gFDT, node, name,
		&length);
	if (cells == NULL || length != sizeof(fdt32_t))
		return fallback;
	return fdt32_to_cpu(*cells);
}


static status_t
read_device_tree(phys_addr_t* _base, size_t* _size, uint32* irqs)
{
	if (gFDT == NULL)
		return B_DEVICE_NOT_FOUND;
	int node = fdt_node_offset_by_compatible(gFDT, -1, "nvidia,tegra20-gpio");
	if (node < 0) {
		// a device tree without the controller: this is no Tegra 2
		return B_DEVICE_NOT_FOUND;
	}

	int parent = fdt_parent_offset(gFDT, node);
	int addressCells = cells_of(parent, "#address-cells", 2);
	int sizeCells = cells_of(parent, "#size-cells", 1);
	int length;
	const fdt32_t* reg = (const fdt32_t*)fdt_getprop(gFDT, node, "reg",
		&length);
	if (reg != NULL && addressCells >= 1 && addressCells <= 2
		&& sizeCells >= 1 && sizeCells <= 2
		&& length >= (int)((addressCells + sizeCells) * sizeof(fdt32_t))) {
		uint64 base = 0;
		uint64 size = 0;
		for (int i = 0; i < addressCells; i++)
			base = (base << 32) | fdt32_to_cpu(reg[i]);
		for (int i = 0; i < sizeCells; i++)
			size = (size << 32) | fdt32_to_cpu(reg[addressCells + i]);
		*_base = base;
		*_size = size;
	}

	// one interrupt per bank, three cells each (type, number, flags) as the
	// GIC has them: shared peripheral interrupts start at 32, private at 16
	const fdt32_t* interrupts = (const fdt32_t*)fdt_getprop(gFDT, node,
		"interrupts", &length);
	if (interrupts != NULL
		&& length == (int)(TEGRA_GPIO_BANK_COUNT * 3 * sizeof(fdt32_t))) {
		for (uint32 bank = 0; bank < TEGRA_GPIO_BANK_COUNT; bank++) {
			uint32 type = fdt32_to_cpu(interrupts[bank * 3]);
			uint32 number = fdt32_to_cpu(interrupts[bank * 3 + 1]);
			irqs[bank] = number + (type == 0 ? 32 : type == 1 ? 16 : 0);
		}
	}
	return B_OK;
}


/*!	Maps the controller registers. Called with \a sInitLock held. */
static status_t
create_controller(phys_addr_t base, size_t size)
{
	if (sGPIO != NULL)
		return B_OK;

	uint32 irqs[TEGRA_GPIO_BANK_COUNT];
	memcpy(irqs, kDefaultBankIRQs, sizeof(irqs));
	if (base == 0) {
		base = TEGRA20_GPIO_BASE;
		status_t status = read_device_tree(&base, &size, irqs);
		if (status != B_OK)
			return status;
	}

	tegra_gpio* gpio = new(std::nothrow) tegra_gpio;
	if (gpio == NULL)
		return B_NO_MEMORY;
	memset((void*)gpio, 0, sizeof(*gpio));
	gpio->registersArea = -1;
	mutex_init(&gpio->lock, "tegra gpio");
	B_INITIALIZE_SPINLOCK(&gpio->interruptLock);
	memcpy(gpio->irqs, irqs, sizeof(gpio->irqs));
	if (size == 0)
		size = B_PAGE_SIZE;

	void* address;
	area_id area = map_physical_memory("tegra gpio",
		base & ~(phys_addr_t)(B_PAGE_SIZE - 1),
		(size + (base & (B_PAGE_SIZE - 1)) + B_PAGE_SIZE - 1)
			& ~(size_t)(B_PAGE_SIZE - 1),
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&address);
	if (area < B_OK) {
		mutex_destroy(&gpio->lock);
		delete gpio;
		return area;
	}

	gpio->registersArea = area;
	gpio->registers = (volatile uint8*)address
		+ (base & (B_PAGE_SIZE - 1));
	start_clock();

	// ensure_controller() looks at sGPIO without the lock: the controller
	// has to be complete before it can be seen there
	memory_write_barrier();
	sGPIO = gpio;
	return B_OK;
}


static status_t
ensure_controller()
{
	if (sGPIO != NULL) {
		memory_read_barrier();
		return B_OK;
	}

	MutexLocker locker(sInitLock);
	return create_controller(0, 0);
}


//	#pragma mark - interface


static status_t
tegra_gpio_acquire(uint32 pin, const char* owner)
{
	if (pin >= TEGRA_GPIO_PIN_COUNT || owner == NULL || owner[0] == '\0'
		|| strlen(owner) >= TEGRA_GPIO_OWNER_LENGTH) {
		return B_BAD_VALUE;
	}

	status_t status = ensure_controller();
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	MutexLocker locker(gpio->lock);

	if (gpio->owners[pin][0] != '\0') {
		// the same consumer may ask for the pin more than once
		if (is_owner(gpio, pin, owner))
			return B_OK;
		return B_BUSY;
	}

	strlcpy(gpio->owners[pin], owner, TEGRA_GPIO_OWNER_LENGTH);
	return B_OK;
}


static status_t
tegra_gpio_release(uint32 pin, const char* owner)
{
	if (pin >= TEGRA_GPIO_PIN_COUNT)
		return B_BAD_VALUE;

	status_t status = ensure_controller();
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	MutexLocker locker(gpio->lock);

	if (!is_owner(gpio, pin, owner))
		return B_BAD_VALUE;

	// a consumer that goes away must not leave an interrupt behind
	disable_pin_interrupt(gpio, pin);

	gpio->owners[pin][0] = '\0';
	return B_OK;
}


static status_t
tegra_gpio_configure_output(uint32 pin, bool level)
{
	if (pin >= TEGRA_GPIO_PIN_COUNT)
		return B_BAD_VALUE;

	status_t status = ensure_controller();
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	MutexLocker locker(gpio->lock);

	if (gpio->owners[pin][0] == '\0')
		return B_BAD_VALUE;

	// set the level while the pin is still an input, so it does not glitch
	write_masked(gpio, pin, TEGRA_GPIO_OUT, level);
	write_masked(gpio, pin, TEGRA_GPIO_CNF, TEGRA_GPIO_CNF_GPIO);
	write_masked(gpio, pin, TEGRA_GPIO_OE, true);
	return B_OK;
}


static status_t
tegra_gpio_configure_input(uint32 pin)
{
	if (pin >= TEGRA_GPIO_PIN_COUNT)
		return B_BAD_VALUE;

	status_t status = ensure_controller();
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	MutexLocker locker(gpio->lock);

	if (gpio->owners[pin][0] == '\0')
		return B_BAD_VALUE;

	write_masked(gpio, pin, TEGRA_GPIO_OE, false);
	write_masked(gpio, pin, TEGRA_GPIO_CNF, TEGRA_GPIO_CNF_GPIO);
	return B_OK;
}


/*!	Safe in interrupt context: the masked register changes the one pin in a
	single store, so no lock is needed. The pin must have been acquired, and
	thereby the controller created, before.
*/
static status_t
tegra_gpio_write(uint32 pin, bool level)
{
	tegra_gpio* gpio = sGPIO;
	if (pin >= TEGRA_GPIO_PIN_COUNT || gpio == NULL)
		return B_BAD_VALUE;
	memory_read_barrier();

	if (gpio->owners[pin][0] == '\0')
		return B_BAD_VALUE;

	write_masked(gpio, pin, TEGRA_GPIO_OUT, level);
	return B_OK;
}


/*!	Safe in interrupt context, as write(). */
static bool
tegra_gpio_read(uint32 pin)
{
	tegra_gpio* gpio = sGPIO;
	if (pin >= TEGRA_GPIO_PIN_COUNT || gpio == NULL)
		return false;
	memory_read_barrier();

	// reading a pin that belongs to another consumer is harmless, and some
	// drivers only observe a line that another driver configured
	return (read_register(gpio, pin, TEGRA_GPIO_IN)
		& (1U << (pin % TEGRA_GPIO_PINS_PER_PORT))) != 0;
}


//	#pragma mark - interrupts


/*!	One interrupt line per bank. Reads the status of the four ports, clears
	the events and calls the handler of each pin that fired.
*/
static int32
tegra_gpio_interrupt(void* data)
{
	uint32 bank = (uint32)(addr_t)data;
	tegra_gpio* gpio = sGPIO;
	if (gpio == NULL || bank >= TEGRA_GPIO_BANK_COUNT)
		return B_UNHANDLED_INTERRUPT;

	bool handled = false;
	volatile uint8* bankRegisters = gpio->registers
		+ bank * TEGRA_GPIO_BANK_STRIDE;

	for (uint32 port = 0; port < 4; port++) {
		volatile uint8* portRegisters = bankRegisters + port * 4;
		// the status of a pin is only meaningful while its interrupt is
		// enabled
		uint32 pending = *(volatile uint32*)(portRegisters + TEGRA_GPIO_INT_STA)
			& *(volatile uint32*)(portRegisters + TEGRA_GPIO_INT_ENB) & 0xff;
		if (pending == 0)
			continue;

		for (uint32 bit = 0; bit < TEGRA_GPIO_PINS_PER_PORT; bit++) {
			if ((pending & (1U << bit)) == 0)
				continue;

			uint32 pin = bank * 32 + port * TEGRA_GPIO_PINS_PER_PORT + bit;

			// A level stays active until something changes it, and would
			// fire again at once: its interrupt goes off until the consumer
			// calls set_interrupt() again.
			uint32 level = *(volatile uint32*)(portRegisters
				+ TEGRA_GPIO_INT_LVL);
			if ((level & (1U << (8 + bit))) == 0) {
				*(volatile uint32*)(portRegisters + TEGRA_GPIO_INT_ENB
					+ TEGRA_GPIO_MASKED_OFFSET) = 1U << (8 + bit);
			}

			// clear first: the handler may change the trigger level
			*(volatile uint32*)(portRegisters + TEGRA_GPIO_INT_CLR)
				= 1U << bit;

			acquire_spinlock(&gpio->interruptLock);
			tegra_gpio_interrupt_handler handler = gpio->handlers[pin];
			void* handlerData = gpio->handlerData[pin];
			// disable_pin_interrupt() waits for it
			atomic_add(&gpio->runningHandlers[bank], 1);
			release_spinlock(&gpio->interruptLock);

			if (handler != NULL)
				handler(pin, handlerData);
			atomic_add(&gpio->runningHandlers[bank], -1);
			handled = true;
		}
	}

	return handled ? B_HANDLED_INTERRUPT : B_UNHANDLED_INTERRUPT;
}


/*!	Installs the shared interrupt handler of \a bank, once. Called with the
	controller lock held.
*/
static status_t
install_bank_interrupt(tegra_gpio* gpio, uint32 bank)
{
	if (gpio->interruptsInstalled[bank])
		return B_OK;

	status_t status = install_io_interrupt_handler(gpio->irqs[bank],
		tegra_gpio_interrupt, (void*)(addr_t)bank, 0);
	if (status == B_OK)
		gpio->interruptsInstalled[bank] = true;
	else
		dprintf("tegra_gpio: cannot install interrupt for bank %" B_PRIu32
			": %s\n", bank, strerror(status));

	return status;
}


static status_t
tegra_gpio_set_interrupt(uint32 pin, uint32 mode,
	tegra_gpio_interrupt_handler handler, void* data)
{
	if (pin >= TEGRA_GPIO_PIN_COUNT || handler == NULL
		|| mode > TEGRA_GPIO_INTERRUPT_ANY_CHANGE)
		return B_BAD_VALUE;

	status_t status = ensure_controller();
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	MutexLocker locker(gpio->lock);

	if (gpio->owners[pin][0] == '\0')
		return B_BAD_VALUE;

	status = install_bank_interrupt(gpio, pin / 32);
	if (status != B_OK)
		return status;

	// no events while the trigger changes
	write_masked(gpio, pin, TEGRA_GPIO_INT_ENB, false);

	// the pin has to be an input in GPIO mode
	write_masked(gpio, pin, TEGRA_GPIO_OE, false);
	write_masked(gpio, pin, TEGRA_GPIO_CNF, TEGRA_GPIO_CNF_GPIO);

	// The masked variant of INT_LVL only reaches the polarity bits [0:7]:
	// the EDGE and DELTA fields [8:23] need a write of the whole port
	// register. The controller lock protects the other pins of the port.
	uint32 shift = pin % TEGRA_GPIO_PINS_PER_PORT;
	uint32 fieldMask = (1U << shift) | (1U << (8 + shift))
		| (1U << (16 + shift));
	volatile uint32* level = (volatile uint32*)(gpio->registers
		+ pin_register(pin, TEGRA_GPIO_INT_LVL));
	uint32 value = *level & ~fieldMask;

	switch (mode) {
		case TEGRA_GPIO_INTERRUPT_LEVEL_HIGH:
			value |= 1U << shift;
			break;
		case TEGRA_GPIO_INTERRUPT_LEVEL_LOW:
			break;
		case TEGRA_GPIO_INTERRUPT_RISING:
			value |= (1U << shift) | (1U << (8 + shift));
			break;
		case TEGRA_GPIO_INTERRUPT_FALLING:
			value |= 1U << (8 + shift);
			break;
		case TEGRA_GPIO_INTERRUPT_ANY_CHANGE:
			value |= (1U << (8 + shift)) | (1U << (16 + shift));
			break;
	}
	*level = value;

	// drop a stale event, remember the handler, then enable the pin
	*(volatile uint32*)(gpio->registers
		+ pin_register(pin, TEGRA_GPIO_INT_CLR))
		= 1U << shift;

	{
		// the interrupt handler takes this lock too: interrupts off
		InterruptsSpinLocker handlerLocker(gpio->interruptLock);
		gpio->handlers[pin] = handler;
		gpio->handlerData[pin] = data;
	}

	write_masked(gpio, pin, TEGRA_GPIO_INT_ENB, true);
	return B_OK;
}


static status_t
tegra_gpio_clear_interrupt(uint32 pin)
{
	if (pin >= TEGRA_GPIO_PIN_COUNT)
		return B_BAD_VALUE;

	status_t status = ensure_controller();
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	MutexLocker locker(gpio->lock);

	if (gpio->owners[pin][0] == '\0')
		return B_BAD_VALUE;

	disable_pin_interrupt(gpio, pin);
	return B_OK;
}


static tegra_gpio_interface sInterface = {
	{
		{
			TEGRA_GPIO_MODULE_NAME,
			B_KEEP_LOADED,
				// the interrupt handlers of the banks stay installed
			NULL
		},
		NULL
	},

	tegra_gpio_acquire,
	tegra_gpio_release,
	tegra_gpio_configure_output,
	tegra_gpio_configure_input,
	tegra_gpio_write,
	tegra_gpio_read,
	tegra_gpio_set_interrupt,
	tegra_gpio_clear_interrupt
};


//	#pragma mark - driver


static float
tegra_gpio_supports_device(device_node* parent)
{
	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0) {
		return 0.0f;
	}

	const char* compatible;
	if (gDeviceManager->get_attr_string(parent, "fdt/compatible", &compatible,
			false) != B_OK || strcmp(compatible, "nvidia,tegra20-gpio") != 0) {
		return 0.0f;
	}

	return 1.0f;
}


static status_t
tegra_gpio_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "NVIDIA Tegra GPIO Controller" }},
		{}
	};

	return gDeviceManager->register_node(parent, TEGRA_GPIO_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
tegra_gpio_init_driver(device_node* node, void** _cookie)
{
	device_node* parent = gDeviceManager->get_parent_node(node);
	fdt_device_module_info* fdt;
	fdt_device* fdtDevice;
	status_t status = gDeviceManager->get_driver(parent,
		(driver_module_info**)&fdt, (void**)&fdtDevice);
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	uint64 registers, size;
	if (!fdt->get_reg(fdtDevice, 0, &registers, &size))
		return B_ERROR;

	MutexLocker locker(sInitLock);
	status = create_controller(registers, size);
	if (status != B_OK)
		return status;

	tegra_gpio* gpio = sGPIO;
	if (gpio->node != NULL && gpio->node != node)
		return B_BUSY;
	gpio->node = node;

	// take the interrupt numbers from the device tree when they are there
	for (uint32 i = 0; i < TEGRA_GPIO_BANK_COUNT; i++) {
		uint64 irq;
		if (fdt->get_interrupt(fdtDevice, i, NULL, &irq))
			gpio->irqs[i] = (uint32)irq;
	}

	TRACE_GPIO("controller at %#" B_PRIx64 ", %" B_PRIu64 " bytes\n",
		registers, size);
	*_cookie = gpio;
	return B_OK;
}


static void
tegra_gpio_uninit_driver(void* cookie)
{
	tegra_gpio* gpio = (tegra_gpio*)cookie;

	MutexLocker locker(sInitLock);
	if (gpio != NULL && gpio->node != NULL)
		gpio->node = NULL;

	// The registers stay mapped: consumers of the interface may still be
	// running, and they keep this image loaded.
}


static driver_module_info sDriver = {
	{
		TEGRA_GPIO_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	tegra_gpio_supports_device,
	tegra_gpio_register_device,
	tegra_gpio_init_driver,
	tegra_gpio_uninit_driver,
	NULL,	// register_child_devices
	NULL,	// rescan
	NULL,	// device_removed
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sDriver,
	(module_info*)&sInterface,
	NULL
};
