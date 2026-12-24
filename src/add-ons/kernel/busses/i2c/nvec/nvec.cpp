/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Embedded controller of the Toshiba AC100 ("nvidia,nvec"). It is the I2C
	bus master and talks to an NVIDIA Tegra 2 I2C controller in slave mode;
	when we have something to say, we pull a GPIO line to ask it to read from
	us. It handles the built-in keyboard, the touchpad (a PS/2 mouse behind it),
	the battery and the power switch.

	There is no documentation of the EC. The messages it takes, that it needs
	the request line, and the delays the controller needs are known from Linux'
	drivers/staging/nvec.

	Messages are a type byte, a length byte and the payload. Events have bit 7
	of the type set, and may also have a fixed size of 2 or 3 bytes. The
	keyboard sends PS/2 scan code set 1, the touchpad standard PS/2 packets.
*/


#include <new>
#include <stdio.h>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <device_manager.h>
#include <bus/FDT.h>

#include <fs/select_sync_pool.h>
#include <gpio/tegra.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <ATKeymap.h>
#include <keyboard_mouse_driver.h>


#define TRACE_ALWAYS(x...)	dprintf("nvec: " x)
//#define TRACE_NVEC
#ifdef TRACE_NVEC
#	define TRACE(x...)		TRACE_ALWAYS(x)
#else
#	define TRACE(x...)
#endif

#define NVEC_DRIVER_MODULE_NAME	"busses/i2c/nvec/driver_v1"
#define NVEC_DEVICE_MODULE_NAME	"busses/i2c/nvec/device_v1"


// Tegra 2 I2C controller, slave part
#define I2C_CNFG					0x00
#define I2C_CNFG_PACKET_MODE_EN		(1 << 10)
#define I2C_CNFG_NEW_MASTER_SFM		(1 << 11)
#define I2C_CNFG_DEBOUNCE_CNT_SHIFT	12
#define I2C_SL_CNFG					0x20
#define I2C_SL_NEWSL				(1 << 2)
#define I2C_SL_RCVD					0x24
#define I2C_SL_STATUS				0x28
#define I2C_SL_ADDR1				0x2c
#define I2C_SL_ADDR2				0x30
#define I2C_SL_DELAY_COUNT			0x3c

// slave status
#define I2C_SL_IRQ					(1 << 3)
#define END_TRANS					(1 << 4)
#define RCVD						(1 << 2)
#define RNW							(1 << 1)

// Tegra 2 clock and reset controller, pin multiplexer and GPIO controller
#define TEGRA20_CAR_BASE			0x60006000
// these change single bits: other drivers use the same registers
#define TEGRA_CAR_RST_DEV_SET(bank)	(0x300 + (bank) * 8)
#define TEGRA_CAR_RST_DEV_CLR(bank)	(0x304 + (bank) * 8)
#define TEGRA_CAR_CLK_ENB_SET(bank)	(0x320 + (bank) * 8)
#define TEGRA_CAR_CLK_SOURCE_I2C3	0x1b8
#define TEGRA20_CLK_I2C3			67
#define TEGRA20_PLLP_KHZ			216000
#define TEGRA20_APB_MISC_BASE		0x70000000
#define TEGRA_PINMUX_TRI_DTF		0x20	// tristate register, bit 12
#define TEGRA_PINMUX_MUX_DTF		0x98	// mux register, bits 30-31

// message types
enum {
	NVEC_SYS		= 1,
	NVEC_BAT		= 2,
	NVEC_SLEEP		= 4,
	NVEC_KBD		= 5,
	NVEC_PS2		= 6,
	NVEC_CNTL		= 7,
	NVEC_OEM0		= 0x0d,
	NVEC_KB_EVT		= 0x80,
	NVEC_PS2_EVT	= 0x81,
	NVEC_SYSTEM_EVT	= 0x85,
};

#define NVEC_EVENT					0x80	// in the type byte
#define NVEC_READ_COMMAND			0x01	// the EC wants to read a message
#define NVEC_NOTHING_TO_SEND		0xff

// event sizes, bits 5-6 of the type byte
enum {
	NVEC_2BYTES		= 0,
	NVEC_3BYTES		= 1,
	NVEC_VAR_SIZE	= 2,
};

// commands
#define GLOBAL_EVENTS				0	// NVEC_SLEEP
#define AP_PWR_DOWN					1
#define CNF_EVENT_REPORTING			1	// NVEC_SYS
#define NO_OPERATION				2	// NVEC_CNTL
#define GET_FIRMWARE_VERSION		0x15
#define KBD_CNFG_WAKE				3	// NVEC_KBD
#define KBD_CNFG_WAKE_KEY_REPORTING	4
#define KBD_SET_LEDS				0xed
#define KBD_ENABLE					0xf4
#define PS2_SEND_COMMAND			1	// NVEC_PS2
#define PS2_AUTO_RECEIVE_N			3
#define PS2_CANCEL_AUTO_RECEIVE		4
#define GET_SYSTEM_STATUS			0	// NVEC_SYS
#define LID_SWITCH					(1 << 1)
#define PWR_BUTTON					(1 << 15)

#define NVEC_MSG_SIZE				34
#define NVEC_RX_COUNT				16	// powers of two
#define NVEC_TX_COUNT				16
#define NVEC_KEY_COUNT				64


// what the EC is doing on the bus
enum transfer_phase {
	BUS_IDLE,
	EC_WRITES,
	EC_READS,
};


struct nvec_msg {
	uint8	data[NVEC_MSG_SIZE];
	uint32	size;
	uint32	pos;
};


struct nvec_device {
	device_node*		node;

	area_id				registersArea;
	volatile uint8*		registers;
	uint32				requestGPIO;
	bool				requestActiveLow;
	bool				requestGPIOAcquired;
	uint32				slaveAddress;
	uint64				irq;

	// everything below up to the next comment is used by the interrupt
	// handler, under the lock
	spinlock			lock;
	transfer_phase		phase;
	nvec_msg*			rx;			// NULL before the type byte
	nvec_msg			rxMessages[NVEC_RX_COUNT];
	uint32				rxHead;		// next to fill
	uint32				rxTail;		// next to dispatch
	nvec_msg*			tx;
	nvec_msg			txMessages[NVEC_TX_COUNT];
	uint32				txHead;		// being sent
	uint32				txTail;		// next free one
	nvec_msg			txNoOp;
	bool				txSent;		// txHead was read, not yet answered
	uint32				protocolErrors;
	uint32				interrupts;
	uint32				lostInterrupts;
	// check_lost_interrupt(): the interrupt count when it found one pending
	uint32				pendingInterrupts;
	int32				pendingChecks;
	// check_stalled_transfer(): the interrupt count at the last check
	uint32				stalledInterrupts;
	uint32				events;

	sem_id				rxSem;		// a message came in
	sem_id				txSem;		// a message was queued
	sem_id				transferSem;	// the EC answered
	thread_id			rxThread;
	thread_id			txThread;
	thread_id			pollThread;
	volatile bool		stopping;

	// keyboard
	spinlock			keyLock;
	raw_key_info		keys[NVEC_KEY_COUNT];
	uint32				keyHead;
	uint32				keyTail;
	sem_id				keySem;
	int32				keyboardOpenCount;
	uint32				repeatKey;
	bigtime_t			repeatDelay;
	bigtime_t			repeatRate;
	bigtime_t			currentRepeatDelay;
	bool				extendedKey;	// an 0xe0 prefix came

	// power button, watched by the power_daemon
	mutex				powerButtonLock;
	uint8				powerButtonPressed;
	select_sync_pool*	powerButtonSelectPool;
};


enum nvec_device_kind {
	NVEC_KEYBOARD,
	NVEC_POWER_BUTTON,
};


struct nvec_handle {
	nvec_device*		device;
	nvec_device_kind	kind;
};


static device_manager_info* gDeviceManager;
static nvec_device* sPowerOffDevice;
static tegra_gpio_interface* sTegraGPIO;

extern "C" void (*gArmPowerOffHook)(void);


//	#pragma mark - hardware


static inline uint32
read_reg(nvec_device* device, uint32 offset)
{
	return *(volatile uint32*)(device->registers + offset);
}


static inline void
write_reg(nvec_device* device, uint32 offset, uint32 value)
{
	*(volatile uint32*)(device->registers + offset) = value;
}


/*!	Drives the request line: asserted asks the EC to read from us. Masked
	writes need no lock, the line is set from the interrupt handler, too.
*/
static void
set_request(nvec_device* device, bool asserted)
{
	bool level = asserted != device->requestActiveLow;
	// the EC is asked to read when the line goes low
	level = !level;
	if (sTegraGPIO != NULL)
		sTegraGPIO->write(device->requestGPIO, level);
}


static void
release_request_gpio(nvec_device* device)
{
	if (sTegraGPIO == NULL)
		return;
	if (device->requestGPIOAcquired)
		sTegraGPIO->release(device->requestGPIO, "nvec");
	device->requestGPIOAcquired = false;
	put_module(TEGRA_GPIO_MODULE_NAME);
	sTegraGPIO = NULL;
}


static status_t
map_registers(const char* name, phys_addr_t physical, area_id* _area,
	volatile uint8** _address)
{
	void* address;
	area_id area = map_physical_memory(name,
		physical & ~(phys_addr_t)(B_PAGE_SIZE - 1), B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&address);
	if (area < B_OK)
		return area;

	*_area = area;
	*_address = (volatile uint8*)address + (physical & (B_PAGE_SIZE - 1));
	return B_OK;
}


static void
setup_slave(nvec_device* device)
{
	write_reg(device, I2C_CNFG, I2C_CNFG_NEW_MASTER_SFM
		| I2C_CNFG_PACKET_MODE_EN | (2 << I2C_CNFG_DEBOUNCE_CNT_SHIFT));
	write_reg(device, I2C_SL_CNFG, I2C_SL_NEWSL);
	write_reg(device, I2C_SL_DELAY_COUNT, 0x1e);
	write_reg(device, I2C_SL_ADDR1, device->slaveAddress >> 1);
	write_reg(device, I2C_SL_ADDR2, 0);
}


/*!	Clocks the controller, routes its pins and sets the request line up. The
	firmware does not use the EC, so nothing of this can be taken for granted.
*/
static status_t
setup_hardware(nvec_device* device)
{
	area_id area;
	volatile uint8* car;
	status_t status = map_registers("tegra car", TEGRA20_CAR_BASE, &area,
		&car);
	if (status != B_OK)
		return status;

	uint32 bank = TEGRA20_CLK_I2C3 / 32;
	uint32 bit = 1U << (TEGRA20_CLK_I2C3 % 32);
	volatile uint32* source = (volatile uint32*)(car
		+ TEGRA_CAR_CLK_SOURCE_I2C3);

	// 8 times the bus clock of 80 kHz, from PLLP; integer divider + 1
	*(volatile uint32*)(car + TEGRA_CAR_CLK_ENB_SET(bank)) = bit;
	uint32 divider = (TEGRA20_PLLP_KHZ + 639) / 640 - 1;
	*source = (*source & ~((3U << 30) | 0xffff)) | divider;
	*(volatile uint32*)(car + TEGRA_CAR_RST_DEV_SET(bank)) = bit;
	spin(2);
	*(volatile uint32*)(car + TEGRA_CAR_RST_DEV_CLR(bank)) = bit;
	delete_area(area);

	volatile uint8* misc;
	status = map_registers("tegra apb misc", TEGRA20_APB_MISC_BASE, &area,
		&misc);
	if (status != B_OK)
		return status;
	// function 0 of the "dtf" pin group is I2C3; take it out of tristate
	volatile uint32* mux = (volatile uint32*)(misc + TEGRA_PINMUX_MUX_DTF);
	*mux &= ~(3U << 30);
	volatile uint32* tristate = (volatile uint32*)(misc
		+ TEGRA_PINMUX_TRI_DTF);
	*tristate &= ~(1U << 12);
	delete_area(area);

	// the request line, not asserted: low asks the EC to read
	status = get_module(TEGRA_GPIO_MODULE_NAME, (module_info**)&sTegraGPIO);
	if (status != B_OK) {
		sTegraGPIO = NULL;
		return status;
	}
	status = sTegraGPIO->acquire(device->requestGPIO, "nvec");
	if (status != B_OK)
		return status;
	device->requestGPIOAcquired = true;
	status = sTegraGPIO->configure_output(device->requestGPIO,
		!device->requestActiveLow);
	if (status != B_OK)
		return status;

	setup_slave(device);
	return B_OK;
}


/*!	The EC has been seen to stop talking in the middle of a message it sent
	(no interrupt pending), keyboard and touchpad included. Starts
	the controller over, as at boot, so that the EC finds an idle bus again.
*/
static void
restart_controller(nvec_device* device)
{
	area_id area;
	volatile uint8* car;
	if (map_registers("tegra car", TEGRA20_CAR_BASE, &area, &car) != B_OK)
		return;

	uint32 bank = TEGRA20_CLK_I2C3 / 32;
	uint32 bit = 1U << (TEGRA20_CLK_I2C3 % 32);

	InterruptsSpinLocker locker(device->lock);
	TRACE_ALWAYS("the EC does not answer (phase %d, status %#" B_PRIx32
		"), restarting the controller\n", device->phase,
		read_reg(device, I2C_SL_STATUS));
	*(volatile uint32*)(car + TEGRA_CAR_RST_DEV_SET(bank)) = bit;
	spin(2);
	*(volatile uint32*)(car + TEGRA_CAR_RST_DEV_CLR(bank)) = bit;
	setup_slave(device);
	device->phase = BUS_IDLE;
	device->rx = NULL;
	locker.Unlock();

	delete_area(area);
}


//	#pragma mark - transport


/*	The EC is the only master of the bus, and does two things on it:

		it sends a message:	start, our address (write), type, bytes..., stop
		it reads a message:	start, our address (write), 0x01,
							start, our address (read), bytes from us..., stop

	The controller interrupts for each of these steps and tells what it was with
	three bits: RCVD for a start with our address, RNW when the EC reads, and
	END_TRANS for a stop. A stop and the next start may come as one interrupt.
	There is a function for each step below, all called with the lock held.
*/


/*!	The number of bytes \a message should have, going by its type byte, or 0 if
	that can't be told. It has two or more already.
*/
static uint32
expected_size(const nvec_msg* message)
{
	const uint8 type = message->data[0];
	const uint32 sizeBits = (type >> 5) & 3;
	if ((type & NVEC_EVENT) != 0 && sizeBits != NVEC_VAR_SIZE) {
		if (sizeBits > NVEC_3BYTES)
			return 0;
		return sizeBits == NVEC_3BYTES ? 3 : 2;
	}
	return message->data[1] + 2;
}


static void
transfer_error(nvec_device* device, const char* what, uint32 value)
{
	if (device->protocolErrors++ < 16) {
		TRACE_ALWAYS("%s (%#" B_PRIx32 ", phase %d)\n", what, value,
			device->phase);
	}
}


/*!	Only once the EC has read the message at txHead is this its answer, and not
	a late one to a message given up on.
*/
static void
answer_received(nvec_device* device)
{
	if (!device->txSent)
		return;
	device->txSent = false;
	release_sem_etc(device->transferSem, 1, B_DO_NOT_RESCHEDULE);
}


//! Passes the message the EC has sent on to rx_thread().
static void
message_received(nvec_device* device)
{
	nvec_msg* message = device->rx;
	const bool isEvent = (message->data[0] & NVEC_EVENT) != 0;

	if (message->pos != expected_size(message)) {
		transfer_error(device, "incomplete message", message->data[0]);
		// often the case for what it tells about the battery, but an answer
		if (message->data[0] == NVEC_BAT)
			answer_received(device);
		return;
	}

	message->size = message->pos;
	device->rxHead++;
	if (isEvent)
		device->events++;
	else
		answer_received(device);
	release_sem_etc(device->rxSem, 1, B_DO_NOT_RESCHEDULE);
}


//! A start with our address, for writing.
static void
ec_starts_writing(nvec_device* device, uint8 address)
{
	if (address != device->slaveAddress)
		transfer_error(device, "not our address", address);
	device->phase = EC_WRITES;
	device->rx = NULL;
}


static void
ec_wrote_byte(nvec_device* device, uint8 byte)
{
	if (device->phase != EC_WRITES) {
		transfer_error(device, "unexpected byte", byte);
		device->phase = BUS_IDLE;
		return;
	}

	if (device->rx == NULL) {
		if (device->rxHead - device->rxTail >= NVEC_RX_COUNT) {
			// nobody reads the messages anymore
			device->phase = BUS_IDLE;
			return;
		}
		device->rx = &device->rxMessages[device->rxHead % NVEC_RX_COUNT];
		device->rx->pos = 0;
	}
	if (device->rx->pos < NVEC_MSG_SIZE)
		device->rx->data[device->rx->pos++] = byte;
}


//! A start with our address, for reading: returns the first byte for the EC.
static uint8
ec_starts_reading(nvec_device* device)
{
	const nvec_msg* command = device->phase == EC_WRITES ? device->rx : NULL;
	device->rx = NULL;
	if (command == NULL || command->pos != 1
		|| command->data[0] != NVEC_READ_COMMAND) {
		transfer_error(device, "read without its command", 0);
		device->phase = BUS_IDLE;
		return NVEC_NOTHING_TO_SEND;
	}

	if (device->txHead != device->txTail)
		device->tx = &device->txMessages[device->txHead % NVEC_TX_COUNT];
	else {
		// it wants to read, but there is nothing to tell
		device->tx = &device->txNoOp;
		device->tx->data[0] = 2;
		device->tx->data[1] = NVEC_CNTL;
		device->tx->data[2] = NO_OPERATION;
		device->tx->size = 3;
	}
	device->tx->pos = 1;
	device->phase = EC_READS;

	// the EC needs a moment before the first byte
	spin(33);
	return device->tx->data[0];
}


//! Returns the next byte of the message the EC reads.
static uint8
ec_reads_byte(nvec_device* device)
{
	if (device->phase != EC_READS || device->tx->pos >= device->tx->size) {
		transfer_error(device, "nothing left to read", 0);
		device->phase = BUS_IDLE;
		return NVEC_NOTHING_TO_SEND;
	}

	const uint8 byte = device->tx->data[device->tx->pos++];
	if (device->tx->pos == device->tx->size && device->tx != &device->txNoOp)
		device->txSent = true;
	return byte;
}


static void
ec_stops(nvec_device* device, bool reading)
{
	if (device->phase == EC_READS && device->tx->pos < device->tx->size) {
		// It did not read all of it: ask it to start over. The phase stays, for
		// check_stalled_transfer() to notice if it doesn't.
		device->tx->pos = 0;
		set_request(device, true);
		return;
	}

	// a message has at least its type and another byte
	if (device->phase == EC_WRITES && !reading && device->rx != NULL
		&& device->rx->pos >= 2)
		message_received(device);
	else if (device->phase != EC_READS)
		transfer_error(device, "unexpected stop", 0);
	device->rx = NULL;
	device->phase = BUS_IDLE;
}


static int32
nvec_interrupt(void* data)
{
	nvec_device* device = (nvec_device*)data;
	InterruptsSpinLocker locker(device->lock);

	const uint32 status = read_reg(device, I2C_SL_STATUS);
	device->interrupts++;
	if ((status & I2C_SL_IRQ) == 0) {
		if (status == 0 || (status & (RCVD | RNW | END_TRANS)) != 0)
			return B_UNHANDLED_INTERRUPT;
		transfer_error(device, "unknown status", status);
		return B_HANDLED_INTERRUPT;
	}

	const bool starts = (status & RCVD) != 0;
	const bool stops = (status & END_TRANS) != 0;

	if ((status & RNW) == 0) {
		// reading the byte makes room for the next one; our address has to be
		// acknowledged with a write, too
		const uint8 byte = read_reg(device, I2C_SL_RCVD);
		if (starts)
			write_reg(device, I2C_SL_RCVD, 0);
		if (stops)
			ec_stops(device, false);
		if (starts)
			ec_starts_writing(device, byte);
		else if (!stops)
			ec_wrote_byte(device, byte);
	} else if (stops) {
		ec_stops(device, true);
	} else {
		write_reg(device, I2C_SL_RCVD,
			starts ? ec_starts_reading(device) : ec_reads_byte(device));
		// it came for the message, no need to ask any longer
		if (starts)
			set_request(device, false);
	}

	// the controller needs some time between two accesses
	spin(100);

	return B_HANDLED_INTERRUPT;
}


/*!	Queues a message for the EC; \a data starts with the message type. */
static status_t
nvec_write(nvec_device* device, const uint8* data, uint32 size)
{
	if (size + 1 > NVEC_MSG_SIZE)
		return B_BAD_VALUE;

	InterruptsSpinLocker locker(device->lock);
	if (device->txTail - device->txHead >= NVEC_TX_COUNT)
		return B_WOULD_BLOCK;

	nvec_msg* message = &device->txMessages[device->txTail % NVEC_TX_COUNT];
	message->data[0] = size;
	memcpy(message->data + 1, data, size);
	message->size = size + 1;
	message->pos = 0;
	device->txTail++;
	locker.Unlock();

	release_sem(device->txSem);
	return B_OK;
}


static void release_repeating_key(nvec_device* device);


/*!	Sends the queued messages one after the other: asks the EC to read, and
	waits for its answer before going on.
*/
static status_t
tx_thread(void* data)
{
	nvec_device* device = (nvec_device*)data;

	while (!device->stopping) {
		if (acquire_sem(device->txSem) != B_OK)
			break;

		int32 tries = 0;
		while (!device->stopping) {
			set_request(device, true);
			// The EC answers within milliseconds. When it does not, the
			// controller is started over at once: until then the keyboard
			// and the touchpad are dead too (seen once for 15 s, with the
			// former 5 s wait and a restart after the second timeout).
			status_t status = acquire_sem_etc(device->transferSem, 1,
				B_RELATIVE_TIMEOUT, 2000000);

			if (status != B_OK) {
				restart_controller(device);
				release_repeating_key(device);
			}

			InterruptsSpinLocker locker(device->lock);
			device->txSent = false;
			if (status != B_OK) {
				// an answer that came just now is too late
				locker.Unlock();
				acquire_sem_etc(device->transferSem, 1, B_RELATIVE_TIMEOUT, 0);
				locker.Lock();
			}
			if (status == B_OK || ++tries >= 3) {
				if (status != B_OK) {
					TRACE_ALWAYS("no answer to message %#x, dropping it\n",
						device->txMessages[device->txHead % NVEC_TX_COUNT]
							.data[1]);
				}
				device->txHead++;
				break;
			}
			TRACE_ALWAYS("timeout waiting for the EC, trying again\n");
			device->txMessages[device->txHead % NVEC_TX_COUNT].pos = 0;
			locker.Unlock();
			set_request(device, false);
		}
	}
	return B_OK;
}


//	#pragma mark - keyboard


/*!	Queues a key for the input server. When the queue is full, a key-down is
	dropped, but never a key-up, which would leave the key repeating: it takes
	the place of the oldest entry.
*/
static void
put_key(nvec_device* device, uint32 keycode, bool down)
{
	InterruptsSpinLocker locker(device->keyLock);
	bool full = device->keyHead - device->keyTail >= NVEC_KEY_COUNT;
	if (full) {
		if (down)
			return;
		device->keyTail++;
	}

	raw_key_info& info = device->keys[device->keyHead % NVEC_KEY_COUNT];
	info.timestamp = system_time();
	info.keycode = keycode;
	info.is_keydown = down;
	device->keyHead++;
	locker.Unlock();

	// a full queue keeps its count: the oldest entry made room
	if (!full)
		release_sem_etc(device->keySem, 1, B_DO_NOT_RESCHEDULE);
}


/*!	Releases the key that repeats, if any: the EC lost events, and the one
	that said it was released may be among them.
*/
static void
release_repeating_key(nvec_device* device)
{
	uint32 key = device->repeatKey;
	if (key != 0)
		put_key(device, key, false);
}


static void
power_button_pressed(nvec_device* device)
{
	MutexLocker locker(device->powerButtonLock);
	device->powerButtonPressed = 1;
	if (device->powerButtonSelectPool != NULL) {
		notify_select_event_pool(device->powerButtonSelectPool,
			B_SELECT_READ);
	}
}


/*!	The keys of the AC100's top row have no F labels: they show media,
	volume and other functions, and the EC sends F1 to F12 for them with or
	without Fn. The ones with a standard meaning become the consumer keys of
	other keyboards, which the Shortcuts preferences map to setvolume by
	default. F5 (display), F6 and F7 (backlight), F8 (Wi-Fi) and F9
	(touchpad, the EC switches it itself) stay function keys.
*/
static uint32
ac100_keycode(uint32 scancode)
{
	switch (scancode) {
		case 0x3b:	// F1
			return HID_CONSUMER(SCAN_PREVIOUS_TRACK);
		case 0x3c:	// F2
			return HID_CONSUMER(PLAY_PAUSE);
		case 0x3d:	// F3
			return HID_CONSUMER(STOP);
		case 0x3e:	// F4
			return HID_CONSUMER(SCAN_NEXT_TRACK);
		case 0x44:	// F10
			return HID_CONSUMER(VOLUME_DECREMENT);
		case 0x57:	// F11
			return HID_CONSUMER(VOLUME_INCREMENT);
		case 0x58:	// F12
			return HID_CONSUMER(MUTE);
	}

	return kATKeycodeMap[scancode - 1];
}


/*!	Handles one byte of PS/2 scan code set 1; extended codes come with an
	0xe0 prefix.
*/
static void
handle_scan_code(nvec_device* device, uint8 code)
{
	if (code == 0xe0) {
		device->extendedKey = true;
		return;
	}

	bool extended = device->extendedKey;
	device->extendedKey = false;
	bool down = (code & 0x80) == 0;
	uint32 scancode = (code & 0x7f) | (extended ? 0x80 : 0);

	if (scancode == 0 || scancode > B_COUNT_OF(kATKeycodeMap)) {
		TRACE_ALWAYS("unknown key %s%#x\n", extended ? "0xe0 " : "", code);
		return;
	}

	put_key(device, ac100_keycode(scancode), down);
}


static void
handle_key_event(nvec_device* device, const nvec_msg* message)
{
	uint32 eventSize = (message->data[0] >> 5) & 3;
	if (eventSize == NVEC_VAR_SIZE) {
		// only the power button comes like this (e0 5e e0 de); it is no
		// key: the power_daemon asks to shut down
		if (message->size >= 4 && message->data[1] >= 2
			&& message->data[2] == 0xe0 && message->data[3] == 0x5e) {
			power_button_pressed(device);
		}
		return;
	}

	for (uint32 i = 1; i < (eventSize == NVEC_3BYTES ? 3u : 2u); i++)
		handle_scan_code(device, message->data[i]);
}


/*!	Seen once on the AC100: right after a spurious interrupt of the GIC the
	slave controller kept an interrupt pending (status 0x8) that never reached
	nvec_interrupt(), and the EC waited for us for good, keyboard and touchpad
	included. An interrupt that stays pending while the counter does not move
	for two checks (100 ms apart) is handled from here instead.
*/
static void
check_lost_interrupt(nvec_device* device)
{
	if ((read_reg(device, I2C_SL_STATUS) & I2C_SL_IRQ) == 0) {
		device->pendingChecks = 0;
		return;
	}
	if (device->pendingChecks == 0
		|| device->interrupts != device->pendingInterrupts) {
		device->pendingChecks = 1;
		device->pendingInterrupts = device->interrupts;
		return;
	}
	if (++device->pendingChecks < 3)
		return;

	device->pendingChecks = 0;
	if (device->lostInterrupts++ < 16) {
		TRACE_ALWAYS("interrupt pending without being handled (phase %d), "
			"handling it here\n", device->phase);
	}
	nvec_interrupt(device);
}


/*!	The EC has been seen to stop in the middle of a message it sent (no
	interrupt pending): nothing gets through anymore, keyboard and touchpad
	included, until the controller is started over. tx_thread() only does so
	when a request of ours goes unanswered for two seconds. A message takes
	about a millisecond, so a transfer that did not move since the last check,
	100 ms ago, is given up here.
*/
static void
check_stalled_transfer(nvec_device* device)
{
	InterruptsSpinLocker locker(device->lock);
	bool stalled = device->phase != BUS_IDLE
		&& device->interrupts == device->stalledInterrupts
		&& (read_reg(device, I2C_SL_STATUS) & I2C_SL_IRQ) == 0;
	device->stalledInterrupts = device->interrupts;
	bool sending = device->txHead != device->txTail;
	locker.Unlock();

	if (!stalled)
		return;

	restart_controller(device);
	release_repeating_key(device);
	// the message the EC may have been about to read is still ours to send
	if (sending)
		set_request(device, true);
}


/*!	The EC sometimes stops sending keyboard and touchpad events, while it
	still answers requests (seen on the AC100, after a minute or after
	hours). Enabling the events, the keyboard and the touchpad again, as at
	start, brings them back. These requests change nothing when the input
	already works, so they are simply sent after a while without events.
*/
static void
enable_input_again(nvec_device* device)
{
	static const uint8 kGlobalEvents[] = { NVEC_SLEEP, GLOBAL_EVENTS, 1 };
	static const uint8 kKeyboardEnable[] = { NVEC_KBD, KBD_ENABLE };

	release_repeating_key(device);

	nvec_write(device, kGlobalEvents, sizeof(kGlobalEvents));
	snooze(50000);
	nvec_write(device, kKeyboardEnable, sizeof(kKeyboardEnable));
}


/*!	Checks on the transport every 100 ms, see check_lost_interrupt() and
	check_stalled_transfer().
*/
static status_t
poll_thread(void* data)
{
	nvec_device* device = (nvec_device*)data;
	uint32 lastEvents = 0;
	int32 quietRounds = 0;
	int32 reenabled = 0;

	while (!device->stopping) {
		// About 30 seconds without any event: wake the input up again
		if (device->events != lastEvents) {
			lastEvents = device->events;
			quietRounds = 0;
		} else if (++quietRounds >= 6) {
			quietRounds = 0;
			if (reenabled++ < 20)
				TRACE_ALWAYS("no events for 30 s, enabling the input again\n");
			enable_input_again(device);
		}

		for (int32 i = 0; i < 50 && !device->stopping; i++) {
			snooze(100000);
			check_lost_interrupt(device);
			check_stalled_transfer(device);
		}
	}
	return B_OK;
}


static status_t
rx_thread(void* data)
{
	nvec_device* device = (nvec_device*)data;

	while (!device->stopping) {
		if (acquire_sem(device->rxSem) != B_OK)
			break;

		nvec_msg message;
		{
			InterruptsSpinLocker locker(device->lock);
			if (device->rxTail == device->rxHead)
				continue;
			message = device->rxMessages[device->rxTail % NVEC_RX_COUNT];
			device->rxTail++;
		}

		switch (message.data[0] & 0x8f) {
			case NVEC_KB_EVT:
				handle_key_event(device, &message);
				break;

			case NVEC_CNTL:
				if (message.size >= 8
					&& message.data[2] == GET_FIRMWARE_VERSION) {
					TRACE_ALWAYS("EC firmware version %02x.%02x.%02x / %02x\n",
						message.data[4], message.data[5], message.data[6],
						message.data[7]);
				}
				break;
		}
	}
	return B_OK;
}


static void
start_ec(nvec_device* device)
{
	static const uint8 kGlobalEvents[] = { NVEC_SLEEP, GLOBAL_EVENTS, 1 };
	static const uint8 kFirmwareVersion[] = { NVEC_CNTL,
		GET_FIRMWARE_VERSION };
	// the EC holds the speaker amplifier in shutdown (EC_MUTE#) until it is
	// told otherwise; Linux sends the same OEM request ("unmute speakers?")
	static const uint8 kUnmuteSpeakers[] = { NVEC_OEM0, 0x10, 0x59, 0x95 };
	static const uint8 kKeyboardEnable[] = { NVEC_KBD, KBD_ENABLE };
	static const uint8 kKeyboardWake[] = { NVEC_KBD, KBD_CNFG_WAKE, 1, 1 };
	static const uint8 kKeyboardWakeKeys[] = { NVEC_KBD,
		KBD_CNFG_WAKE_KEY_REPORTING, 1 };
	static const uint8 kKeyboardLEDs[] = { NVEC_KBD, KBD_SET_LEDS, 0 };

	nvec_write(device, kGlobalEvents, sizeof(kGlobalEvents));
	nvec_write(device, kFirmwareVersion, sizeof(kFirmwareVersion));
	nvec_write(device, kUnmuteSpeakers, sizeof(kUnmuteSpeakers));

	// power button events; the mask bytes are system state 23-16, 31-24,
	// 7-0, 15-8
	uint32 mask = PWR_BUTTON;
	uint8 events[] = { NVEC_SYS, CNF_EVENT_REPORTING, 1,
		(uint8)(mask >> 16), (uint8)(mask >> 24), (uint8)mask,
		(uint8)(mask >> 8) };
	nvec_write(device, events, sizeof(events));

	nvec_write(device, kKeyboardEnable, sizeof(kKeyboardEnable));
	nvec_write(device, kKeyboardWake, sizeof(kKeyboardWake));
	nvec_write(device, kKeyboardWakeKeys, sizeof(kKeyboardWakeKeys));
	nvec_write(device, kKeyboardLEDs, sizeof(kKeyboardLEDs));
}


/*!	Called by the kernel to switch the machine off. */
static void
nvec_power_off()
{
	nvec_device* device = sPowerOffDevice;
	if (device == NULL)
		return;

	static const uint8 kNoEvents[] = { NVEC_SLEEP, GLOBAL_EVENTS, 0 };
	static const uint8 kPowerDown[] = { NVEC_SLEEP, AP_PWR_DOWN };
	nvec_write(device, kNoEvents, sizeof(kNoEvents));
	nvec_write(device, kPowerDown, sizeof(kPowerDown));

	// the EC cuts the power some seconds after it has read the message
	TRACE_ALWAYS("power off requested, waiting for the EC\n");
}


//	#pragma mark - device module API


static status_t
nvec_init_device(void* driverCookie, void** _cookie)
{
	*_cookie = driverCookie;
	return B_OK;
}


static void
nvec_uninit_device(void* cookie)
{
}


static status_t
nvec_open(void* cookie, const char* path, int openMode, void** _cookie)
{
	nvec_handle* handle = new(std::nothrow) nvec_handle;
	if (handle == NULL)
		return B_NO_MEMORY;

	handle->device = (nvec_device*)cookie;
	if (strstr(path, "keyboard") != NULL)
		handle->kind = NVEC_KEYBOARD;
	else
		handle->kind = NVEC_POWER_BUTTON;

	if (handle->kind == NVEC_KEYBOARD
		&& atomic_add(&handle->device->keyboardOpenCount, 1) == 0) {
		// what was typed while no one was reading is of no use anymore; the
		// count left in the semaphore does no harm, see read_key()
		InterruptsSpinLocker locker(handle->device->keyLock);
		handle->device->keyTail = handle->device->keyHead;
		handle->device->repeatKey = 0;
	}

	*_cookie = handle;
	return B_OK;
}


static status_t
nvec_close(void* cookie)
{
	return B_OK;
}


static status_t
nvec_free(void* cookie)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	if (handle->kind == NVEC_KEYBOARD)
		atomic_add(&handle->device->keyboardOpenCount, -1);
	delete handle;
	return B_OK;
}


static status_t
nvec_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	if (handle->kind != NVEC_POWER_BUTTON || *_length < 1) {
		*_length = 0;
		return B_NOT_ALLOWED;
	}

	// 1 if the button was pressed since the last read
	nvec_device* device = handle->device;
	MutexLocker locker(device->powerButtonLock);
	uint8 pressed = device->powerButtonPressed;
	device->powerButtonPressed = 0;
	locker.Unlock();

	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(buffer, &pressed, sizeof(pressed)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	*_length = 1;
	return B_OK;
}


static status_t
nvec_select(void* cookie, uint8 event, selectsync* sync)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	if (handle->kind != NVEC_POWER_BUTTON || event != B_SELECT_READ)
		return B_BAD_VALUE;

	nvec_device* device = handle->device;
	MutexLocker locker(device->powerButtonLock);
	status_t status = add_select_sync_pool_entry(
		&device->powerButtonSelectPool, sync, event);
	if (status == B_OK && device->powerButtonPressed != 0)
		notify_select_event(sync, event);
	return status;
}


static status_t
nvec_deselect(void* cookie, uint8 event, selectsync* sync)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	if (handle->kind != NVEC_POWER_BUTTON || event != B_SELECT_READ)
		return B_BAD_VALUE;

	nvec_device* device = handle->device;
	MutexLocker locker(device->powerButtonLock);
	return remove_select_sync_pool_entry(&device->powerButtonSelectPool,
		sync, event);
}


static status_t
nvec_write_hook(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
read_key(nvec_device* device, void* buffer)
{
	while (true) {
		status_t status = acquire_sem_etc(device->keySem, 1,
			B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT,
			device->repeatKey != 0 ? device->currentRepeatDelay
				: B_INFINITE_TIMEOUT);

		raw_key_info info;
		if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
			// the EC does not repeat keys itself
			if (device->repeatKey == 0)
				continue;
			info.timestamp = system_time();
			info.keycode = device->repeatKey;
			info.is_keydown = true;
			device->currentRepeatDelay = device->repeatRate;
		} else if (status != B_OK) {
			return status;
		} else {
			InterruptsSpinLocker locker(device->keyLock);
			if (device->keyTail == device->keyHead)
				continue;
			info = device->keys[device->keyTail % NVEC_KEY_COUNT];
			device->keyTail++;
			locker.Unlock();

			if (info.is_keydown) {
				device->repeatKey = info.keycode;
				device->currentRepeatDelay = device->repeatDelay;
			} else if (info.keycode == device->repeatKey)
				device->repeatKey = 0;
		}

		if (!IS_USER_ADDRESS(buffer))
			return B_BAD_ADDRESS;
		return user_memcpy(buffer, &info, sizeof(info));
	}
}


static status_t
nvec_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	nvec_device* device = handle->device;

	if (handle->kind == NVEC_KEYBOARD) {
		switch (op) {
			case KB_READ:
				return read_key(device, buffer);

			case KB_GET_KEYBOARD_ID:
			{
				uint16 id = 0xab83;
				if (!IS_USER_ADDRESS(buffer))
					return B_BAD_ADDRESS;
				return user_memcpy(buffer, &id, sizeof(id));
			}

			case KB_SET_LEDS:
			{
				uint8 leds[3];
				if (!IS_USER_ADDRESS(buffer)
					|| user_memcpy(leds, buffer, sizeof(leds)) != B_OK) {
					return B_BAD_ADDRESS;
				}
				// all three bits are needed for the caps lock LED to light
				// up (as in Linux, a firmware bug?)
				uint8 message[] = { NVEC_KBD, KBD_SET_LEDS,
					(uint8)(leds[1] ? 7 : 0) };
				return nvec_write(device, message, sizeof(message));
			}

			case KB_SET_KEY_REPEAT_RATE:
			{
				int32 rate;
				if (!IS_USER_ADDRESS(buffer)
					|| user_memcpy(&rate, buffer, sizeof(rate)) != B_OK) {
					return B_BAD_ADDRESS;
				}
				if (rate <= 0 || rate > 1000000)
					return B_BAD_VALUE;
				device->repeatRate = 10000000 / rate;
				return B_OK;
			}

			case KB_GET_KEY_REPEAT_RATE:
			{
				int32 rate = 10000000 / device->repeatRate;
				if (!IS_USER_ADDRESS(buffer))
					return B_BAD_ADDRESS;
				return user_memcpy(buffer, &rate, sizeof(rate));
			}

			case KB_SET_KEY_REPEAT_DELAY:
			{
				bigtime_t delay;
				if (!IS_USER_ADDRESS(buffer)
					|| user_memcpy(&delay, buffer, sizeof(delay)) != B_OK) {
					return B_BAD_ADDRESS;
				}
				if (delay <= 0)
					return B_BAD_VALUE;
				device->repeatDelay = delay;
				return B_OK;
			}

			case KB_GET_KEY_REPEAT_DELAY:
				if (!IS_USER_ADDRESS(buffer))
					return B_BAD_ADDRESS;
				return user_memcpy(buffer, &device->repeatDelay,
					sizeof(bigtime_t));

			case KB_SET_CONTROL_ALT_DEL_TIMEOUT:
			case KB_CANCEL_CONTROL_ALT_DEL:
			case KB_DELAY_CONTROL_ALT_DEL:
				return B_OK;
		}
		return B_DEV_INVALID_IOCTL;
	}
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
nvec_supports_device(device_node* parent)
{
	const char* compatible;
	if (gDeviceManager->get_attr_string(parent, "fdt/compatible", &compatible,
			false) != B_OK || strcmp(compatible, "nvidia,nvec") != 0) {
		return -1.0f;
	}

	return 0.8f;
}


static status_t
nvec_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "NVIDIA embedded controller" }},
		{}
	};

	return gDeviceManager->register_node(parent, NVEC_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static uint32
fdt_get_uint32(fdt_device_module_info* module, fdt_device* dev,
	const char* name, uint32 index, uint32 defaultValue)
{
	int length;
	const uint32* cells = (const uint32*)module->get_prop(dev, name, &length);
	if (cells == NULL || length < (int)((index + 1) * sizeof(uint32)))
		return defaultValue;
	return B_BENDIAN_TO_HOST_INT32(cells[index]);
}


static status_t
nvec_init_driver(device_node* node, void** _cookie)
{
	nvec_device* device = new(std::nothrow) nvec_device;
	if (device == NULL)
		return B_NO_MEMORY;
	memset((void*)device, 0, sizeof(*device));
	device->node = node;
	device->lock = B_SPINLOCK_INITIALIZER;
	device->keyLock = B_SPINLOCK_INITIALIZER;
	mutex_init(&device->powerButtonLock, "nvec power button");
	device->registersArea = -1;
	device->rxSem = device->txSem = device->transferSem = device->keySem
		= -1;
	device->repeatDelay = 300000;
	device->repeatRate = 35000;

	status_t status;
	{
		device_node* parent = gDeviceManager->get_parent_node(node);
		fdt_device_module_info* fdt;
		fdt_device* fdtDevice;
		status = gDeviceManager->get_driver(parent,
			(driver_module_info**)&fdt, (void**)&fdtDevice);
		gDeviceManager->put_node(parent);
		if (status != B_OK)
			goto err;

		uint64 registers, length;
		if (!fdt->get_reg(fdtDevice, 0, &registers, &length)
			|| !fdt->get_interrupt(fdtDevice, 0, NULL, &device->irq)) {
			status = B_BAD_DATA;
			goto err;
		}
		// <phandle gpio flags>
		device->requestGPIO = fdt_get_uint32(fdt, fdtDevice, "request-gpios",
			1, 0xaa);
		device->requestActiveLow = (fdt_get_uint32(fdt, fdtDevice,
			"request-gpios", 2, 0) & 1) != 0;
		device->slaveAddress = fdt_get_uint32(fdt, fdtDevice, "slave-addr", 0,
			0x8a);

		status = map_registers("nvec", registers, &device->registersArea,
			&device->registers);
		if (status != B_OK)
			goto err;
		TRACE_ALWAYS("controller at %#" B_PRIx64 ", IRQ %" B_PRIu64
			", request GPIO %" B_PRIu32 ", address %#" B_PRIx32 "\n",
			registers, device->irq, device->requestGPIO,
			device->slaveAddress);
	}

	device->rxSem = create_sem(0, "nvec rx");
	device->txSem = create_sem(0, "nvec tx");
	device->transferSem = create_sem(0, "nvec transfer");
	device->keySem = create_sem(0, "nvec keys");
	if (device->rxSem < B_OK || device->txSem < B_OK
		|| device->transferSem < B_OK || device->keySem < B_OK) {
		status = B_NO_MORE_SEMS;
		goto err;
	}

	status = setup_hardware(device);
	if (status != B_OK)
		goto err;

	status = install_io_interrupt_handler(device->irq, nvec_interrupt, device,
		0);
	if (status != B_OK)
		goto err;

	device->rxThread = spawn_kernel_thread(rx_thread, "nvec rx",
		B_URGENT_DISPLAY_PRIORITY, device);
	device->txThread = spawn_kernel_thread(tx_thread, "nvec tx",
		B_URGENT_DISPLAY_PRIORITY, device);
	device->pollThread = spawn_kernel_thread(poll_thread, "nvec poll",
		B_LOW_PRIORITY, device);
	if (device->rxThread < B_OK || device->txThread < B_OK
		|| device->pollThread < B_OK) {
		status = B_NO_MORE_THREADS;
		remove_io_interrupt_handler(device->irq, nvec_interrupt, device);
		// they have not run yet, and leave at once
		device->stopping = true;
		const thread_id threads[] = { device->rxThread, device->txThread,
			device->pollThread };
		for (size_t i = 0; i < B_COUNT_OF(threads); i++) {
			status_t result;
			if (resume_thread(threads[i]) == B_OK)
				wait_for_thread(threads[i], &result);
		}
		goto err;
	}
	resume_thread(device->rxThread);
	resume_thread(device->txThread);

	start_ec(device);

	resume_thread(device->pollThread);

	sPowerOffDevice = device;
	gArmPowerOffHook = &nvec_power_off;

	*_cookie = device;
	return B_OK;

err:
	TRACE_ALWAYS("init failed: %s\n", strerror(status));
	mutex_destroy(&device->powerButtonLock);
	delete_sem(device->rxSem);
	delete_sem(device->txSem);
	delete_sem(device->transferSem);
	delete_sem(device->keySem);
	delete_area(device->registersArea);
	release_request_gpio(device);
	delete device;
	return status;
}


static void
nvec_uninit_driver(void* cookie)
{
	nvec_device* device = (nvec_device*)cookie;

	gArmPowerOffHook = NULL;
	sPowerOffDevice = NULL;

	device->stopping = true;
	remove_io_interrupt_handler(device->irq, nvec_interrupt, device);
	delete_sem(device->rxSem);
	delete_sem(device->txSem);
	delete_sem(device->transferSem);
	delete_sem(device->keySem);
	status_t result;
	wait_for_thread(device->rxThread, &result);
	wait_for_thread(device->txThread, &result);
	wait_for_thread(device->pollThread, &result);
	mutex_destroy(&device->powerButtonLock);
	delete_area(device->registersArea);
	release_request_gpio(device);
	delete device;
}


static status_t
nvec_register_child_devices(void* cookie)
{
	nvec_device* device = (nvec_device*)cookie;

	status_t status = gDeviceManager->publish_device(device->node,
		"input/keyboard/nvec/0", NVEC_DEVICE_MODULE_NAME);
	if (status == B_OK) {
		status = gDeviceManager->publish_device(device->node,
			"power/button/power_nvec", NVEC_DEVICE_MODULE_NAME);
	}
	return status;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{}
};


static struct device_module_info sNvecDevice = {
	{
		NVEC_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	nvec_init_device,
	nvec_uninit_device,
	NULL,	// device_removed

	nvec_open,
	nvec_close,
	nvec_free,
	nvec_read,
	nvec_write_hook,
	NULL,	// io
	nvec_control,
	nvec_select,
	nvec_deselect,
};


static struct driver_module_info sNvecDriver = {
	{
		NVEC_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	nvec_supports_device,
	nvec_register_device,
	nvec_init_driver,
	nvec_uninit_driver,
	nvec_register_child_devices,
	NULL,	// rescan
	NULL,	// device_removed
};


module_info* modules[] = {
	(module_info*)&sNvecDriver,
	(module_info*)&sNvecDevice,
	NULL
};
