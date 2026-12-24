/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The BCM2711's mini UART (in the AUX block), which carries the Raspberry
	Pi 4's Bluetooth controller on GPIO 30 to 33, with RTS/CTS.

	The Raspberry Pi UEFI firmware describes the controller as the ACPI
	device BCM2EA6, whose UARTSerialBus resource names the UART it hangs on:
	the mini UART (URTM, BCM2836) when the PL011 is the console, as with
	dtoverlay=miniuart-bt. Only that case is handled here; the PL011 then
	stays the serial console.

	Received bytes go from the interrupt handler into a ring, and from there,
	in a thread of their own, to the receive hook.
*/


#include "mini_uart.h"

#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>
#include <OS.h>
#include <arch/atomic.h>

#include "acpi.h"
#include "h4bcm.h"

// the mini UART's registers, from the AUX block's base
#define AUX_ENABLES			0x04
#define  AUX_ENABLE_UART	(1 << 0)
#define MU_IO				0x40
#define MU_IER				0x44
#define  MU_IER_RX			(1 << 0)
#define MU_IIR				0x48
#define  MU_IIR_CLEAR_FIFOS	0x06
#define MU_LCR				0x4c
#define  MU_LCR_8BIT		0x03
#define MU_MCR				0x50
#define MU_LSR				0x54
#define  MU_LSR_DATA_READY	(1 << 0)
#define  MU_LSR_OVERRUN		(1 << 1)
#define  MU_LSR_TX_READY	(1 << 5)
#define MU_STAT				0x64
#define MU_CNTL				0x60
#define  MU_CNTL_RX			(1 << 0)
#define  MU_CNTL_TX			(1 << 1)
#define  MU_CNTL_AUTO_RTS	(1 << 2)
#define  MU_CNTL_AUTO_CTS	(1 << 3)
#define  MU_CNTL_RTS_LOW	(1 << 6)	// automatic RTS asserts low
#define  MU_CNTL_CTS_LOW	(1 << 7)	// automatic CTS asserts low
#define MU_BAUD				0x68

// GPIO block: pins 30 to 33 are CTS, RTS, TXD and RXD of the mini UART
#define GPIO_FSEL3			0x0c	// pins 30 to 39, three bits each
#define GPIO_LEVEL0			0x34
#define GPIO_LEVEL1			0x38
#define GPIO_PULL1			0xe8	// pins 16 to 31, two bits each
#define GPIO_PULL2			0xec	// pins 32 to 47
#define GPIO_ALT5			2
#define GPIO_PULL_UP		1

#define RING_SIZE			8192
#define CHUNK_SIZE			256


static volatile uint8* sAux;
static area_id sAuxArea = -1;
static volatile uint8* sGpio;
static area_id sGpioArea = -1;
static uint32 sInterrupt;
static bool sInterruptInstalled;

static mini_uart_receive_hook sHook;

// received bytes, from the interrupt handler to the reader thread
static uint8 sRing[RING_SIZE];
static int32 sRingHead;		// written by the interrupt handler only
static int32 sRingTail;		// written by the reader thread only
static int32 sOverruns;
static sem_id sRingSem = -1;
static thread_id sReader = -1;
static int32 sRunning;


static inline uint32
read_aux(uint32 reg)
{
	return *(volatile uint32*)(sAux + reg);
}


static inline void
write_aux(uint32 reg, uint32 value)
{
	*(volatile uint32*)(sAux + reg) = value;
}


static inline uint32
read_gpio(uint32 reg)
{
	return *(volatile uint32*)(sGpio + reg);
}


static inline void
write_gpio(uint32 reg, uint32 value)
{
	*(volatile uint32*)(sGpio + reg) = value;
}


//	#pragma mark - ACPI


struct uart_source {
	char	name[64];
	uint32	baudRate;
};


static acpi_status
find_uart_bus(ACPI_RESOURCE* resource, void* context)
{
	if (resource->Type != ACPI_RESOURCE_TYPE_SERIAL_BUS
		|| resource->Data.CommonSerialBus.Type
			!= ACPI_RESOURCE_SERIAL_TYPE_UART) {
		return AE_OK;
	}

	uart_source* source = (uart_source*)context;
	const ACPI_RESOURCE_SOURCE& name
		= resource->Data.UartSerialBus.ResourceSource;
	if (name.StringPtr != NULL && name.StringLength > 0)
		strlcpy(source->name, name.StringPtr, sizeof(source->name));
	source->baudRate = resource->Data.UartSerialBus.DefaultBaudRate;
	return AE_CTRL_TERMINATE;
}


static acpi_status
find_memory_and_interrupt(ACPI_RESOURCE* resource, void* context)
{
	mini_uart_resources* resources = (mini_uart_resources*)context;
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32
		&& resources->uart == 0) {
		resources->uart = resource->Data.FixedMemory32.Address;
	} else if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ
		&& resource->Data.ExtendedIrq.InterruptCount > 0
		&& resources->interrupt == 0) {
		resources->interrupt = resource->Data.ExtendedIrq.Interrupts[0];
	}
	return AE_OK;
}


static acpi_status
find_memory(ACPI_RESOURCE* resource, void* context)
{
	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
		*(phys_addr_t*)context = resource->Data.FixedMemory32.Address;
		return AE_CTRL_TERMINATE;
	}
	return AE_OK;
}


static status_t
get_device_handle(acpi_module_info* acpi, const char* hid,
	acpi_handle* _handle)
{
	char path[256];
	if (acpi->get_device(hid, 0, path, sizeof(path)) != B_OK)
		return B_DEVICE_NOT_FOUND;
	return acpi->get_handle(NULL, path, _handle);
}


/*!	Finds the Bluetooth controller (BCM2EA6), the UART it is on, and the
	GPIO block. Fails unless that UART is the mini UART (BCM2836).
*/
status_t
mini_uart_find(mini_uart_resources* resources)
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return B_DEVICE_NOT_FOUND;

	memset(resources, 0, sizeof(*resources));
	status_t status = B_DEVICE_NOT_FOUND;

	acpi_handle bluetooth;
	acpi_handle uart;
	acpi_handle miniUart;
	acpi_handle gpio;
	uart_source source = {};
	if (get_device_handle(acpi, "BCM2EA6", &bluetooth) != B_OK
		|| acpi->walk_resources(bluetooth, (char*)"_CRS", find_uart_bus,
			&source) != B_OK || source.name[0] == '\0') {
		goto out;
	}

	// The firmware hands the controller the mini UART when the PL011 is the
	// console, and the PL011 otherwise.
	if (acpi->get_handle(NULL, source.name, &uart) != B_OK
		|| get_device_handle(acpi, "BCM2836", &miniUart) != B_OK
		|| uart != miniUart) {
		INFO("Bluetooth is on %s, not on the mini UART: not supported\n",
			source.name);
		status = B_NOT_SUPPORTED;
		goto out;
	}

	// The UART's memory resource is the AUX block (its first register is
	// AUX_IRQ); the registers above are relative to it.
	if (acpi->walk_resources(uart, (char*)"_CRS", find_memory_and_interrupt,
			resources) != B_OK
		|| get_device_handle(acpi, "BCM2845", &gpio) != B_OK
		|| acpi->walk_resources(gpio, (char*)"_CRS", find_memory,
			&resources->gpio) != B_OK
		|| resources->uart == 0 || resources->interrupt == 0
		|| resources->gpio == 0
		|| (resources->uart & (B_PAGE_SIZE - 1)) != 0
		|| (resources->gpio & (B_PAGE_SIZE - 1)) != 0) {
		ERROR("unusable ACPI resources: UART %#" B_PRIxPHYSADDR
			", interrupt %" B_PRIu32 ", GPIO %#" B_PRIxPHYSADDR "\n",
			resources->uart, resources->interrupt, resources->gpio);
		goto out;
	}

	resources->baudRate = source.baudRate != 0 ? source.baudRate : 115200;
	status = B_OK;

out:
	put_module(B_ACPI_MODULE_NAME);
	return status;
}


//	#pragma mark - receiving


static int32
uart_interrupt(void* data)
{
	bool received = false;
	int32 head = sRingHead;
	int32 tail = atomic_get(&sRingTail);
	while (true) {
		uint32 status = read_aux(MU_LSR);
		if ((status & MU_LSR_OVERRUN) != 0)
			atomic_add(&sOverruns, 1);
		if ((status & MU_LSR_DATA_READY) == 0)
			break;

		uint8 byte = read_aux(MU_IO);
		int32 next = (head + 1) % RING_SIZE;
		if (next != tail) {
			sRing[head] = byte;
			head = next;
		} else
			atomic_add(&sOverruns, 1);
		received = true;
	}

	if (!received)
		return B_UNHANDLED_INTERRUPT;

	// the bytes are in the ring before the reader sees the new head
	atomic_set(&sRingHead, head);
	release_sem_etc(sRingSem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


static status_t
reader_thread(void*)
{
	uint8 chunk[CHUNK_SIZE];
	while (atomic_get(&sRunning) != 0) {
		status_t status = acquire_sem_etc(sRingSem, 1, B_RELATIVE_TIMEOUT,
			100000);

		size_t length = 0;
		int32 head = atomic_get(&sRingHead);
		int32 tail = sRingTail;
		while (tail != head) {
			chunk[length++] = sRing[tail];
			tail = (tail + 1) % RING_SIZE;
			if (length == sizeof(chunk) || tail == head) {
				// the interrupt handler may use the space again
				atomic_set(&sRingTail, tail);
				sHook(chunk, length);
				length = 0;
				head = atomic_get(&sRingHead);
			}
		}

		if (status == B_TIMED_OUT)
			sHook(NULL, 0);
	}
	return B_OK;
}


//	#pragma mark - interface


static void
setup_pins()
{
	// GPIO 30 to 33 to the mini UART (CTS, RTS, TXD, RXD). The UEFI firmware
	// set up 32 and 33 only, and holds RTS (31) low as a GPIO, as it does not
	// use flow control.
	uint32 select = read_gpio(GPIO_FSEL3);
	for (uint32 pin = 30; pin <= 33; pin++) {
		select = (select & ~(7u << ((pin - 30) * 3)))
			| (GPIO_ALT5 << ((pin - 30) * 3));
	}
	write_gpio(GPIO_FSEL3, select);

	// pull-ups on the inputs (CTS 30, RXD 33), none on the outputs
	uint32 pull = read_gpio(GPIO_PULL1);
	pull = (pull & ~(0xfu << ((30 - 16) * 2)))
		| (GPIO_PULL_UP << ((30 - 16) * 2));
	write_gpio(GPIO_PULL1, pull);
	pull = read_gpio(GPIO_PULL2);
	pull = (pull & ~0xfu) | (GPIO_PULL_UP << ((33 - 32) * 2));
	write_gpio(GPIO_PULL2, pull);
	memory_full_barrier();
}


static void
setup_uart(uint32 clock, uint32 baudRate)
{
	write_aux(AUX_ENABLES, read_aux(AUX_ENABLES) | AUX_ENABLE_UART);
	write_aux(MU_CNTL, 0);
	write_aux(MU_IER, 0);
	write_aux(MU_LCR, MU_LCR_8BIT);
	// baud rate = clock / (8 * (divisor + 1)), rounded to the nearest
	write_aux(MU_BAUD, (clock + 4 * baudRate) / (8 * baudRate) - 1);
	write_aux(MU_IIR, MU_IIR_CLEAR_FIFOS);
	// Hardware flow control with both lines active low, as on any UART: this
	// one's automatic RTS and CTS default to active high, which tells the
	// controller "do not send" for good.
	write_aux(MU_MCR, 0);
	write_aux(MU_CNTL, MU_CNTL_RX | MU_CNTL_TX | MU_CNTL_AUTO_RTS
		| MU_CNTL_AUTO_CTS | MU_CNTL_RTS_LOW | MU_CNTL_CTS_LOW);

	// whatever came before
	while ((read_aux(MU_LSR) & MU_LSR_DATA_READY) != 0)
		read_aux(MU_IO);
}


/*!	Maps the UART, routes the pins to it and starts receiving: \a hook gets
	the bytes as they come, from a thread, and (NULL, 0) after 100 ms
	without any.
*/
status_t
mini_uart_open(const mini_uart_resources* resources, uint32 clock,
	mini_uart_receive_hook hook)
{
	if (clock == 0 || resources->baudRate == 0)
		return B_BAD_VALUE;

	sAuxArea = map_physical_memory("h4bcm uart", resources->uart,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&sAux);
	sGpioArea = map_physical_memory("h4bcm gpio", resources->gpio,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&sGpio);
	if (sAuxArea < 0 || sGpioArea < 0) {
		mini_uart_close();
		return B_NO_MEMORY;
	}

	sRingSem = create_sem(0, "h4bcm ring");
	if (sRingSem < 0) {
		mini_uart_close();
		return sRingSem;
	}
	sRingHead = sRingTail = 0;
	sOverruns = 0;
	sHook = hook;
	sInterrupt = resources->interrupt;

	setup_pins();
	setup_uart(clock, resources->baudRate);

	atomic_set(&sRunning, 1);
	sReader = spawn_kernel_thread(reader_thread, "h4bcm reader",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	if (sReader < 0) {
		status_t status = sReader;
		mini_uart_close();
		return status;
	}
	resume_thread(sReader);

	status_t status = install_io_interrupt_handler(sInterrupt, uart_interrupt,
		NULL, 0);
	if (status != B_OK) {
		mini_uart_close();
		return status;
	}
	sInterruptInstalled = true;
	write_aux(MU_IER, MU_IER_RX);

	INFO("mini UART at %#" B_PRIxPHYSADDR ", interrupt %" B_PRIu32 ", %"
		B_PRIu32 " baud (clock %" B_PRIu32 " Hz)\n", resources->uart,
		sInterrupt, resources->baudRate, clock);
	return B_OK;
}


/*!	Stops receiving and unmaps everything. Leaves the pins to the UART. */
void
mini_uart_close()
{
	if (sInterruptInstalled) {
		write_aux(MU_IER, 0);
		remove_io_interrupt_handler(sInterrupt, uart_interrupt, NULL);
		sInterruptInstalled = false;
	}
	if (sReader >= 0) {
		atomic_set(&sRunning, 0);
		release_sem(sRingSem);
		status_t result;
		wait_for_thread(sReader, &result);
		sReader = -1;
	}
	if (sAux != NULL)
		write_aux(MU_CNTL, 0);

	if (sRingSem >= 0)
		delete_sem(sRingSem);
	sRingSem = -1;
	if (sAuxArea >= 0)
		delete_area(sAuxArea);
	if (sGpioArea >= 0)
		delete_area(sGpioArea);
	sAuxArea = sGpioArea = -1;
	sAux = sGpio = NULL;
}


/*!	Sends \a data; the controller's CTS holds the transmitter back when it
	has to. Fails if the UART takes nothing for a second.
*/
status_t
mini_uart_send(const uint8* data, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bigtime_t timeout = system_time() + 1000000;
		while ((read_aux(MU_LSR) & MU_LSR_TX_READY) == 0) {
			if (system_time() > timeout) {
				ERROR("the UART does not take data\n");
				return B_TIMED_OUT;
			}
			snooze(50);
		}
		write_aux(MU_IO, data[i]);
	}
	return B_OK;
}


/*!	Logs the UART and pin state, for a controller that does not answer. */
void
mini_uart_dump_state()
{
	ERROR("UART: line status %#" B_PRIx32 ", status %#" B_PRIx32
		", control %#" B_PRIx32 ", interrupt enable %#" B_PRIx32
		", identify %#" B_PRIx32 ", baud %#" B_PRIx32 "; ring head %" B_PRId32
		" tail %" B_PRId32 ", %" B_PRId32 " overruns\n", read_aux(MU_LSR),
		read_aux(MU_STAT), read_aux(MU_CNTL), read_aux(MU_IER),
		read_aux(MU_IIR), read_aux(MU_BAUD), atomic_get(&sRingHead),
		atomic_get(&sRingTail), atomic_get(&sOverruns));
	ERROR("pins: function select %#" B_PRIx32 ", levels %#" B_PRIx32
		" %#" B_PRIx32 "\n", read_gpio(GPIO_FSEL3), read_gpio(GPIO_LEVEL0),
		read_gpio(GPIO_LEVEL1));
}
