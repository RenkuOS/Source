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
#include <stdlib.h>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <driver_settings.h>
#include <device_manager.h>
#include <bus/FDT.h>

#include <fs/select_sync_pool.h>
#include <gpio/tegra.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <ATKeymap.h>
#include <keyboard_mouse_driver.h>
#include <power_managment.h>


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
// the states of the resets and the clocks, to read
#define TEGRA_CAR_RST_DEVICES(bank)	(0x04 + (bank) * 4)
#define TEGRA_CAR_CLK_OUT_ENB(bank)	(0x10 + (bank) * 4)
#define TEGRA_CAR_CLK_SOURCE_I2C3	0x1b8
#define TEGRA20_CLK_I2C3			67
#define TEGRA20_PLLP_KHZ			216000
#define TEGRA20_APB_MISC_BASE		0x70000000
#define TEGRA_PINMUX_TRI_DTF		0x20	// tristate register, bit 12
#define TEGRA_PINMUX_MUX_DTF		0x98	// mux register, bits 30-31
#define TEGRA20_PWM_BASE			0x7000a000	// channel 0: backlight
#define TEGRA20_CLK_PWM				17
#define TEGRA_PWM_ENABLE			(1U << 31)
#define TEGRA_PWM_DUTY_SHIFT		16
#define TEGRA_PWM_DUTY_MASK			(0x1ffU << 16)	// 0 - 256
#define BACKLIGHT_LEVELS			16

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

// NVEC_BAT requests
enum {
	BAT_SLOT_STATUS,
	BAT_VOLTAGE,
	BAT_TIME_REMAINING,
	BAT_CURRENT,
	BAT_AVERAGE_CURRENT,
	BAT_AVERAGING_TIME_INTERVAL,
	BAT_CAPACITY_REMAINING,
	BAT_LAST_FULL_CHARGE_CAPACITY,
	BAT_DESIGN_CAPACITY,
	BAT_CRITICAL_CAPACITY,
	BAT_TEMPERATURE,
	BAT_MANUFACTURER,
	BAT_MODEL,
	BAT_TYPE,
};

#define NVEC_MSG_SIZE				34
#define NVEC_RX_COUNT				16	// powers of two
#define NVEC_TX_COUNT				16
#define NVEC_KEY_COUNT				64
#define NVEC_MOUSE_COUNT			32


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
	bool	isAnswer;	// received: the answer to the message sent as
	uint32	request;	// number "request" (txHead)
};


struct nvec_device {
	device_node*		node;

	area_id				registersArea;
	volatile uint8*		registers;
	area_id				pwmArea;
	volatile uint32*	pwm;			// backlight, if its clock runs
	int32				backlightLevel;	// 1 - BACKLIGHT_LEVELS
	bool				lidClosed;		// the backlight is off meanwhile
	uint32				lidPwm;			// the enable bit before the lid closed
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

	// ec_request(): one request at a time, waiting for its reply
	mutex				requestLock;
	sem_id				requestSem;
	bool				requestWaiting;	// these are under the lock above
	uint32				requestIndex;	// its number in txMessages
	int32				requestTimeouts;	// in a row, see start_touchpad()
	nvec_msg			reply;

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
	// the lid, watched by the power_daemon as an ACPI lid: protected by
	// powerButtonLock too
	bool				lidChanged;		// not read since it changed
	select_sync_pool*	lidSelectPool;
	// the AC adapter, watched by the power_daemon as an ACPI one: protected
	// by powerButtonLock too
	bool				acOnline;
	bool				acChanged;		// not read since it changed
	select_sync_pool*	acSelectPool;

	// touchpad
	spinlock			mouseLock;
	mouse_movement		movements[NVEC_MOUSE_COUNT];
	uint32				movementHead;
	uint32				movementTail;
	sem_id				mouseSem;
	uint8				packet[3];
	uint32				packetPosition;
	bool				selfTestByte;	// an 0xaa came instead of a packet
	uint32				buttons;
	bool				leftMasked;	// the left button of the touchpad is
									// ignored until it reports it released
	bigtime_t			lastMouseByte;
	int32				clicks;
	bigtime_t			lastClick;
	bigtime_t			clickSpeed;

	// the touchpad in absolute mode (Elantech hardware version 3), see
	// setup_absolute_mode()
	bool				absolute;		// it sends 6 byte packets
	volatile bool		absoluteLost;	// it reset itself: set it up again
	volatile bool		settingUp;		// its resets are ours meanwhile
	uint32				firmwareVersion;
	touchpad_specs		specs;			// areaEndX is 0 when it never was
	uint8				absolutePacket[6];
	uint32				absolutePosition;
	uint32				lastX;
	uint32				lastY;
	touchpad_movement	touchpadEvents[NVEC_MOUSE_COUNT];
	uint32				touchpadHead;
	uint32				touchpadTail;

	// battery and power supply, polled
	spinlock			batteryLock;
	uint32				batteryValues;	// a bit for each BAT_* value we got
	int32				detailRequests;	// repeated ones for this battery
	bool				batteryPresent;
	uint32				batteryState;
	uint32				batteryPercent;
	uint32				voltage;		// mV
	int32				current;		// mA, negative when discharging
	uint32				remaining;		// mAh
	uint32				lastFull;		// mAh
	uint32				design;			// mAh
	uint32				critical;		// mAh
	char				manufacturer[BATTERY_MAX_STRING_LENGTH];
	char				model[BATTERY_MAX_STRING_LENGTH];
	char				type[BATTERY_MAX_STRING_LENGTH];
};


enum nvec_device_kind {
	NVEC_KEYBOARD,
	NVEC_MOUSE,
	NVEC_BATTERY,
	NVEC_AC,
	NVEC_POWER_BUTTON,
	NVEC_LID,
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
	message->isAnswer = !isEvent && device->txSent;
	message->request = device->txHead;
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


/*!	Queues a message for the EC; \a data starts with the message type.
	\a waiting is for ec_request(), which waits for the answer.
*/
static status_t
nvec_write(nvec_device* device, const uint8* data, uint32 size,
	bool waiting = false)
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
	if (waiting) {
		device->requestWaiting = true;
		device->requestIndex = device->txTail;
	}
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


//	#pragma mark - keyboard and touchpad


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


/*!	The backlight keys (Fn + F6 and F7) change the duty cycle of the PWM
	driving the backlight, if the firmware left it running. The display
	driver sets it too (the brightness of the Screen preferences, and the
	backlight off while the screen sleeps), so the keys start from what the
	PWM holds, not from the level they last set. A duty of 0 is only seen
	while the screen sleeps: the display driver gives it back its own when it
	wakes up, and it must not light up before.
*/
static void
change_backlight(nvec_device* device, int32 delta)
{
	if (device->pwm == NULL || device->lidClosed)
		return;

	uint32 pwm = *device->pwm;
	uint32 duty = (pwm & TEGRA_PWM_DUTY_MASK) >> TEGRA_PWM_DUTY_SHIFT;
	if (duty == 0)
		return;
	if ((pwm & TEGRA_PWM_ENABLE) != 0)
		device->backlightLevel = (duty * BACKLIGHT_LEVELS + 128) / 256;

	int32 level = device->backlightLevel + delta;
	if (level < 1)
		level = 1;
	if (level > BACKLIGHT_LEVELS)
		level = BACKLIGHT_LEVELS;
	device->backlightLevel = level;

	duty = level * 256 / BACKLIGHT_LEVELS;
	*device->pwm = (*device->pwm & ~TEGRA_PWM_DUTY_MASK) | TEGRA_PWM_ENABLE
		| (duty << TEGRA_PWM_DUTY_SHIFT);
	TRACE_ALWAYS("backlight level %" B_PRId32 ", PWM %#" B_PRIx32 "\n", level,
		*device->pwm);
}


/*!	Switches the backlight off while the lid is closed. */
static void
set_lid_closed(nvec_device* device, bool closed)
{
	if (closed == device->lidClosed)
		return;
	device->lidClosed = closed;
	TRACE_ALWAYS("lid %s\n", closed ? "closed" : "open");

	// Only the enable bit: the duty belongs to the display driver, which sets
	// it to 0 while the screen sleeps. Saving and restoring the whole
	// register, a screen that went to sleep with the lid closed woke up with
	// the backlight off.
	if (device->pwm != NULL) {
		if (closed) {
			device->lidPwm = *device->pwm & TEGRA_PWM_ENABLE;
			*device->pwm &= ~TEGRA_PWM_ENABLE;
		} else
			*device->pwm |= device->lidPwm;
	}

	// Tell the power_daemon, now that the register is written: it may have the
	// display driver change the duty at once.
	MutexLocker locker(device->powerButtonLock);
	device->lidChanged = true;
	if (device->lidSelectPool != NULL)
		notify_select_event_pool(device->lidSelectPool, B_SELECT_READ);
}


static void
setup_backlight(nvec_device* device)
{
	area_id area;
	volatile uint8* car;
	if (map_registers("tegra car", TEGRA20_CAR_BASE, &area, &car) != B_OK)
		return;
	uint32 bit = 1U << (TEGRA20_CLK_PWM % 32);
	uint32 bank = TEGRA20_CLK_PWM / 32;
	bool clocked = (*(volatile uint32*)(car + TEGRA_CAR_CLK_OUT_ENB(bank))
		& bit) != 0;
	bool inReset = (*(volatile uint32*)(car + TEGRA_CAR_RST_DEVICES(bank))
		& bit) != 0;
	delete_area(area);

	// a register access to a device without clock can hang the bus
	if (!clocked || inReset) {
		TRACE_ALWAYS("backlight PWM not running (clock %d, reset %d)\n",
			clocked, inReset);
		return;
	}

	volatile uint8* pwm;
	if (map_registers("tegra pwm", TEGRA20_PWM_BASE, &device->pwmArea, &pwm)
			!= B_OK) {
		return;
	}
	device->pwm = (volatile uint32*)pwm;
	uint32 duty = (*device->pwm & TEGRA_PWM_DUTY_MASK) >> TEGRA_PWM_DUTY_SHIFT;
	device->backlightLevel = (duty * BACKLIGHT_LEVELS + 128) / 256;
	if (device->backlightLevel < 1)
		device->backlightLevel = BACKLIGHT_LEVELS;
	TRACE_ALWAYS("backlight PWM %#" B_PRIx32 ", level %" B_PRId32 "\n",
		*device->pwm, device->backlightLevel);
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


static void queue_movement(nvec_device* device, uint32 buttons,
	int32 xdelta, int32 ydelta, bigtime_t now);


/*!	Typing while the left button is held means it was locked by the
	touchpad (a tap and a half), not pressed on purpose: the key releases
	it. The modifiers (shift, control, alt, the Windows keys, caps lock)
	go with clicks and leave it alone. Called from the receive thread, as
	the touchpad bytes are.
*/
static void
release_locked_button(nvec_device* device, uint32 scancode)
{
	switch (scancode) {
		case 0x2a: case 0x36:	// shift
		case 0x1d: case 0x9d:	// control
		case 0x38: case 0xb8:	// alt
		case 0xdb: case 0xdc: case 0xdd:	// Windows and menu keys
		case 0x3a:				// caps lock
			return;
	}
	if ((device->buttons & 1) == 0)
		return;

	device->buttons &= ~1U;
	device->leftMasked = true;
	queue_movement(device, device->buttons, 0, 0, system_time());
}


/*!	The keys of the AC100's top row have no F labels: they show media,
	volume and other functions, and the EC sends F1 to F12 for them with or
	without Fn. The ones with a standard meaning become the consumer keys of
	other keyboards, which the Shortcuts preferences map to setvolume by
	default. F5 (display), F6 and F7 (backlight, handled above), F8 (Wi-Fi)
	and F9 (touchpad, the EC switches it itself) stay function keys.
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

	// the backlight keys (Fn + the sun keys) come as F7 and F6 on the AC100
	// (e0 39 and e0 3a on other NVEC keyboards); without a backlight to
	// change they are keys like the others
	if (device->pwm != NULL && (scancode == 0x41 || scancode == 0x40
			|| scancode == 0xb9 || scancode == 0xba)) {
		if (down) {
			change_backlight(device,
				scancode == 0x41 || scancode == 0xb9 ? 1 : -1);
		}
		return;
	}

	if (scancode == 0 || scancode > B_COUNT_OF(kATKeycodeMap)) {
		TRACE_ALWAYS("unknown key %s%#x\n", extended ? "0xe0 " : "", code);
		return;
	}

	if (down)
		release_locked_button(device, scancode);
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


// the touchpad's default (3 byte packet) mode, and enabling its reports
static const uint8 kMouseDefaults[] = { NVEC_PS2, PS2_SEND_COMMAND, 0xf6, 1 };
static const uint8 kMouseEnable[] = { NVEC_PS2, PS2_SEND_COMMAND, 0xf4, 1 };

// The defaults (4 counts/mm, 100 reports/s) move the pointer in coarse
// steps; 8 counts/mm gives steps half as large. Both can be set in the
// "nvec" driver settings: touchpad_resolution 0-3 (1, 2, 4 or 8 counts/mm)
// and touchpad_rate (10-200 reports/s).
static uint8 sTouchpadResolution = 3;
static uint8 sTouchpadRate = 200;
// the Elantech absolute mode, for two finger scrolling and the touchpad
// preferences; "touchpad_absolute false" keeps the relative mode
static bool sTouchpadAbsolute = true;


static void
load_touchpad_settings()
{
	void* handle = load_driver_settings("nvec");
	if (handle == NULL)
		return;

	const char* value = get_driver_parameter(handle, "touchpad_resolution",
		NULL, NULL);
	if (value != NULL) {
		int resolution = strtol(value, NULL, 10);
		if (resolution >= 0 && resolution <= 3)
			sTouchpadResolution = resolution;
	}
	sTouchpadAbsolute = get_driver_boolean_parameter(handle,
		"touchpad_absolute", true, true);
	value = get_driver_parameter(handle, "touchpad_rate", NULL, NULL);
	if (value != NULL) {
		// the rates PS/2 mice accept
		static const int kRates[] = { 10, 20, 40, 60, 80, 100, 200 };
		int rate = strtol(value, NULL, 10);
		for (size_t i = 0; i < B_COUNT_OF(kRates); i++) {
			if (rate == kRates[i])
				sTouchpadRate = rate;
		}
	}
	unload_driver_settings(handle);
}


/*!	Puts the touchpad in its default mode with our resolution and rate. It
	does not enable its reports.
*/
static void
configure_touchpad(nvec_device* device)
{
	const uint8 setResolution[] = { NVEC_PS2, PS2_SEND_COMMAND, 0xe8, 1 };
	const uint8 resolution[] = { NVEC_PS2, PS2_SEND_COMMAND,
		sTouchpadResolution, 1 };
	const uint8 setRate[] = { NVEC_PS2, PS2_SEND_COMMAND, 0xf3, 1 };
	const uint8 rate[] = { NVEC_PS2, PS2_SEND_COMMAND, sTouchpadRate, 1 };

	nvec_write(device, kMouseDefaults, sizeof(kMouseDefaults));
	nvec_write(device, setResolution, sizeof(setResolution));
	nvec_write(device, resolution, sizeof(resolution));
	nvec_write(device, setRate, sizeof(setRate));
	nvec_write(device, rate, sizeof(rate));
}


/*!	Adds a touchpad event for the input server. When the queue is full, an
	event with the same buttons and fingers as the newest one replaces it
	(the positions are absolute), else the oldest entry makes room.
*/
static void
queue_touchpad_event(nvec_device* device, const touchpad_movement& event)
{
	bool full = false;
	InterruptsSpinLocker locker(device->mouseLock);
	if (device->touchpadHead - device->touchpadTail >= NVEC_MOUSE_COUNT) {
		touchpad_movement& newest = device->touchpadEvents[
			(device->touchpadHead - 1) % NVEC_MOUSE_COUNT];
		if (newest.buttons == event.buttons
			&& newest.fingers == event.fingers) {
			newest = event;
			return;
		}
		device->touchpadTail++;
		full = true;
	}
	device->touchpadEvents[device->touchpadHead % NVEC_MOUSE_COUNT] = event;
	device->touchpadHead++;
	locker.Unlock();

	if (!full)
		release_sem_etc(device->mouseSem, 1, B_DO_NOT_RESCHEDULE);
}


/*!	A 6 byte packet of the Elantech hardware version 3 (without checksum),
	as in Haiku's ps2_elantech and Linux:
		byte 0: N1 N0 W3 W2  0  1  R  L
		byte 1: P7 P6 P5 P4 X11 X10 X9 X8
		byte 2: X7 .. X0
		byte 3:  0  0 W1 W0  0  0  1  0
		byte 4: P3 P1 P2 P0 Y11 Y10 Y9 Y8
		byte 5: Y7 .. Y0
	With two fingers, a head packet (the first finger) is followed by a
	tail packet (the second one), with 1 1 instead of 0 1 in byte 0, bits
	3-2, and 1 1 0 0 instead of 0 0 1 0 in byte 3, bits 3-0.
*/
static void
handle_absolute_packet(nvec_device* device, const uint8* packet)
{
	// sent while the touchpad debounces: no position at all
	static const uint8 kDebounce[] = { 0xc4, 0xff, 0xff, 0x02, 0xff, 0xff };
	if (memcmp(packet, kDebounce, sizeof(kDebounce)) == 0)
		return;
	// the second finger: the movement maker only follows the first one
	if ((packet[0] & 0x0c) == 0x0c)
		return;

	uint32 fingers = packet[0] >> 6;
	uint32 x = (packet[1] & 0x0f) << 8 | packet[2];
	uint32 y = (packet[4] & 0x0f) << 8 | packet[5];
	// no finger, or a position on the very edge that came out of the
	// blue: the pointer must not jump
	if (fingers == 0 || ((x == 0 || y == 0) && device->lastX != 0)) {
		x = device->lastX;
		y = device->lastY;
	}
	x = min_c(x, (uint32)device->specs.areaEndX);
	y = min_c(y, (uint32)device->specs.areaEndY);
	device->lastX = x;
	device->lastY = y;

	touchpad_movement event;
	memset(&event, 0, sizeof(event));
	event.buttons = packet[0] & 3;
	if (fingers != 0) {
		event.xPosition = x;
		event.yPosition = y;
		event.zPressure = (packet[1] & 0xf0) | (packet[4] >> 4);
	}
	// else no position and no pressure: the movement maker takes the
	// finger as lifted only then, and the next touch starts a new movement
	// instead of going on from where the finger left
	event.fingers = (1 << fingers) - 1;
	// The movement maker reads the width as the Synaptics touchpads report
	// it: 0 for two fingers, 1 for three, 4-7 for one finger of normal
	// width (as ps2_elantech's finger_width_hack()).
	uint8 width = ((packet[0] & 0x30) >> 2) | ((packet[3] & 0x30) >> 4);
	if (fingers == 2)
		width = 0;
	else if (fingers > 2)
		width = 1;
	else if (width < 4)
		width = 4;
	event.fingerWidth = width;

	queue_touchpad_event(device, event);
}


static inline bool
starts_absolute_packet(uint8 byte)
{
	return (byte & 0x0c) == 0x04 || (byte & 0x0c) == 0x0c;
}


/*!	The EC does not always keep the bytes of a packet in one message (4
	and 2 bytes were seen), so the packets are found by their fixed bits.
*/
static void
handle_absolute_byte(nvec_device* device, uint8 byte)
{
	// "aa 00" outside of a packet: the touchpad reset itself, and is back
	// in relative mode. Neither byte can start a packet.
	bool reset = device->absolutePosition == 0 && device->selfTestByte
		&& byte == 0x00;
	device->selfTestByte = false;
	if (reset) {
		if (!device->settingUp) {
			TRACE_ALWAYS("the touchpad was reset, setting it up again\n");
			device->absoluteLost = true;
		}
		return;
	}

	bigtime_t now = system_time();
	if (device->absolutePosition != 0
		&& now - device->lastMouseByte > 100000) {
		device->absolutePosition = 0;
	}
	device->lastMouseByte = now;

	if (device->absolutePosition == 0 && !starts_absolute_packet(byte)) {
		device->selfTestByte = byte == 0xaa;
		return;
	}
	uint8* packet = device->absolutePacket;
	packet[device->absolutePosition++] = byte;

	if (device->absolutePosition == 4) {
		bool head = (packet[0] & 0x0c) == 0x04 && (packet[3] & 0xcf) == 0x02;
		bool tail = (packet[0] & 0x0c) == 0x0c && (packet[3] & 0xce) == 0x0c;
		if (!head && !tail) {
			// out of step: start over at the next byte that can start one
			uint8 rest[3];
			memcpy(rest, packet + 1, sizeof(rest));
			device->absolutePosition = 0;
			for (int i = 0; i < 3; i++) {
				if (device->absolutePosition == 0
					&& !starts_absolute_packet(rest[i])) {
					continue;
				}
				packet[device->absolutePosition++] = rest[i];
			}
			return;
		}
	}
	if (device->absolutePosition < 6)
		return;
	device->absolutePosition = 0;

	handle_absolute_packet(device, packet);
}


static void
handle_mouse_byte(nvec_device* device, uint8 byte)
{
	if (device->absolute) {
		handle_absolute_byte(device, byte);
		return;
	}

	// "aa 00" instead of a packet: the touchpad reset itself (or the EC did)
	// and passed its self test; it sends nothing until it is enabled again
	// (as in Linux' psmouse). The 0xaa has bit 3 set, so it was taken as the
	// first byte of a packet: the 0x00 comes second.
	bool reset = device->packetPosition == 1 && device->selfTestByte
		&& byte == 0x00;
	device->selfTestByte = device->packetPosition == 0 && byte == 0xaa;
	if (reset) {
		device->packetPosition = 0;
		TRACE_ALWAYS("the touchpad was reset, enabling it again\n");
		configure_touchpad(device);
		nvec_write(device, kMouseEnable, sizeof(kMouseEnable));
		return;
	}

	// The bytes of a packet come close together: after a pause a new packet
	// starts, as Linux' psmouse resyncs
	bigtime_t now = system_time();
	if (device->packetPosition != 0 && now - device->lastMouseByte > 100000)
		device->packetPosition = 0;
	device->lastMouseByte = now;

	// the first byte of a packet always has bit 3 set: this resyncs on the
	// self test result (0xaa 0x00) that follows a reset. A fast movement
	// may set the overflow bits; the packet still has the buttons.
	if (device->packetPosition == 0 && (byte & 0x08) == 0)
		return;
	device->packet[device->packetPosition++] = byte;
	if (device->packetPosition < 3)
		return;
	device->packetPosition = 0;

	const uint8* packet = device->packet;
	uint32 buttons = packet[0] & 7;
	int32 xdelta = ((packet[0] & 0x10) ? ~0xff : 0) | packet[1];
	int32 ydelta = ((packet[0] & 0x20) ? ~0xff : 0) | packet[2];
	if ((packet[0] & 0x40) != 0)
		xdelta = (packet[0] & 0x10) ? -255 : 255;
	if ((packet[0] & 0x80) != 0)
		ydelta = (packet[0] & 0x20) ? -255 : 255;
	// A tap and a half "locks" the left button in the touchpad, until the
	// next tap; typing then selects what is typed. A key released it (see
	// release_locked_button()): the touchpad still reports it pressed,
	// which is ignored until it reports it released.
	if (device->leftMasked) {
		if ((buttons & 1) == 0)
			device->leftMasked = false;
		else
			buttons &= ~1U;
	}

	if (buttons != 0 && device->buttons == 0) {
		if (device->lastClick + device->clickSpeed > now)
			device->clicks++;
		else
			device->clicks = 1;
		device->lastClick = now;
	}
	device->buttons = buttons;

	queue_movement(device, buttons, xdelta, ydelta, now);
}


/*!	Adds a movement for the input server; a full queue keeps the button
	changes, the movements of the newest entry add up.
*/
static void
queue_movement(nvec_device* device, uint32 buttons, int32 xdelta,
	int32 ydelta, bigtime_t now)
{
	bool full = false;
	InterruptsSpinLocker locker(device->mouseLock);
	if (device->movementHead - device->movementTail >= NVEC_MOUSE_COUNT) {
		// Full: a button change must not get lost. The movement goes into
		// the newest entry if the buttons stay, else the oldest entry makes
		// room.
		mouse_movement& newest = device->movements[
			(device->movementHead - 1) % NVEC_MOUSE_COUNT];
		if (newest.buttons == buttons) {
			newest.xdelta += xdelta;
			newest.ydelta += ydelta;
			newest.timestamp = now;
			return;
		}
		device->movementTail++;
		full = true;
	}

	mouse_movement& movement
		= device->movements[device->movementHead % NVEC_MOUSE_COUNT];
	memset(&movement, 0, sizeof(movement));
	movement.buttons = buttons;
	movement.xdelta = xdelta;
	movement.ydelta = ydelta;
	movement.clicks = device->clicks;
	movement.timestamp = now;
	device->movementHead++;
	locker.Unlock();

	// a full queue keeps its count: the oldest entry made room
	if (!full)
		release_sem_etc(device->mouseSem, 1, B_DO_NOT_RESCHEDULE);
}


static uint16
message_uint16(const nvec_msg* message)
{
	return message->data[4] | (message->data[5] << 8);
}


static void
message_string(const nvec_msg* message, char* string)
{
	uint32 length = min_c(message->size > 4 ? message->size - 4 : 0,
		(uint32)BATTERY_MAX_STRING_LENGTH - 1);
	memcpy(string, message->data + 4, length);
	string[length] = '\0';
}


// what does not change while a battery is in
static const uint8 kDetails[] = { BAT_LAST_FULL_CHARGE_CAPACITY,
	BAT_DESIGN_CAPACITY, BAT_CRITICAL_CAPACITY, BAT_MANUFACTURER, BAT_MODEL,
	BAT_TYPE };


/*!	Queues all of them for a new battery: tx_thread() sends one at a time and
	waits for its answer.
*/
static void
request_battery_details(nvec_device* device)
{
	for (size_t i = 0; i < B_COUNT_OF(kDetails); i++) {
		uint8 request[] = { NVEC_BAT, kDetails[i] };
		nvec_write(device, request, sizeof(request));
	}
}


/*!	The EC's answers are often incomplete: asks for one of the details that
	did not come yet.
*/
static void
request_missing_detail(nvec_device* device)
{
	InterruptsSpinLocker locker(device->batteryLock);
	// some batteries may not have all of them: not for ever
	bool present = device->batteryPresent && device->detailRequests < 60;
	uint32 values = device->batteryValues;
	locker.Unlock();

	for (size_t i = 0; present && i < B_COUNT_OF(kDetails); i++) {
		if ((values & (1 << kDetails[i])) == 0) {
			uint8 request[] = { NVEC_BAT, kDetails[i] };
			nvec_write(device, request, sizeof(request));
			atomic_add(&device->detailRequests, 1);
			return;
		}
	}
}


static void
set_ac_online(nvec_device* device, bool online)
{
	MutexLocker locker(device->powerButtonLock);
	if (online == device->acOnline)
		return;
	device->acOnline = online;
	device->acChanged = true;
	if (device->acSelectPool != NULL)
		notify_select_event_pool(device->acSelectPool, B_SELECT_READ);
}


/*!	Answers to the requests of the poll thread: the type byte, the length,
	the request, a status, then the payload (16 bit values little endian).
*/
static void
handle_battery_message(nvec_device* device, const nvec_msg* message)
{
	if (message->size < 6 && message->data[2] != BAT_SLOT_STATUS)
		return;

	bool requestDetails = false;
	InterruptsSpinLocker locker(device->batteryLock);
	switch (message->data[2]) {
		case BAT_SLOT_STATUS:
		{
			if (message->size < 6)
				return;
			uint8 status = message->data[4];
			bool present = (status & 1) != 0;
			requestDetails = present && !device->batteryPresent;
			if (requestDetails) {
				device->batteryValues = 0;
				device->detailRequests = 0;
			}
			device->batteryPresent = present;
			switch ((status >> 1) & 3) {
				case 0:
					device->batteryState = BATTERY_NOT_CHARGING;
					break;
				case 1:
					device->batteryState = BATTERY_CHARGING;
					break;
				case 2:
					device->batteryState = BATTERY_DISCHARGING;
					break;
				default:
					device->batteryState = 0;
					break;
			}
			device->batteryPercent = message->data[5];
			break;
		}
		case BAT_VOLTAGE:
			device->voltage = message_uint16(message);
			break;
		case BAT_CURRENT:
			device->current = (int16)message_uint16(message);
			break;
		case BAT_CAPACITY_REMAINING:
			device->remaining = message_uint16(message);
			break;
		case BAT_LAST_FULL_CHARGE_CAPACITY:
			device->lastFull = message_uint16(message);
			break;
		case BAT_DESIGN_CAPACITY:
			device->design = message_uint16(message);
			break;
		case BAT_CRITICAL_CAPACITY:
			device->critical = message_uint16(message);
			break;
		case BAT_MANUFACTURER:
			message_string(message, device->manufacturer);
			break;
		case BAT_MODEL:
			message_string(message, device->model);
			break;
		case BAT_TYPE:
			message_string(message, device->type);
			break;
	}
	if (message->data[2] < 32)
		device->batteryValues |= 1 << message->data[2];
	locker.Unlock();

	if (requestDetails)
		request_battery_details(device);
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
	snooze(50000);
	nvec_write(device, kMouseEnable, sizeof(kMouseEnable));
}


static void start_touchpad(nvec_device* device);


/*!	Asks for the power supply and one battery value every 5 seconds, in turn:
	all at once seems to overload the EC (as in Linux).
*/
static status_t
poll_thread(void* data)
{
	nvec_device* device = (nvec_device*)data;
	static const uint8 kBatteryValues[] = { BAT_SLOT_STATUS, BAT_VOLTAGE,
		BAT_CURRENT, BAT_CAPACITY_REMAINING };
	uint32 next = 0;
	uint32 lastEvents = 0;
	int32 quietRounds = 0;
	int32 reenabled = 0;

	while (!device->stopping) {
		// About 30 seconds without any event: wake the input up again
		if (device->events != lastEvents || device->settingUp) {
			lastEvents = device->events;
			quietRounds = 0;
		} else if (++quietRounds >= 6) {
			quietRounds = 0;
			if (reenabled++ < 20)
				TRACE_ALWAYS("no events for 30 s, enabling the input again\n");
			enable_input_again(device);
		}

		// Not while others are still waiting to be sent: an EC that does not
		// answer them takes longer for each than we wait here.
		InterruptsSpinLocker locker(device->lock);
		bool idle = device->txHead == device->txTail;
		locker.Unlock();
		if (idle && !device->settingUp) {
			static const uint8 kSystemStatus[] = { NVEC_SYS,
				GET_SYSTEM_STATUS };
			nvec_write(device, kSystemStatus, sizeof(kSystemStatus));
			snooze(100000);

			uint8 request[] = { NVEC_BAT,
				kBatteryValues[next++ % B_COUNT_OF(kBatteryValues)] };
			nvec_write(device, request, sizeof(request));
			snooze(100000);

			request_missing_detail(device);
		}

		for (int32 i = 0; i < 50 && !device->stopping; i++) {
			snooze(100000);
			check_lost_interrupt(device);
			check_stalled_transfer(device);
			// the requests wait for their replies: not in the rx thread
			if (device->absoluteLost) {
				device->absoluteLost = false;
				start_touchpad(device);
			}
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

			if (device->requestWaiting && message.isAnswer
				&& message.request == device->requestIndex) {
				const uint8* request = device->txMessages[
					message.request % NVEC_TX_COUNT].data + 1;
				if (message.size >= 3
					&& (message.data[0] & 0x8f) == request[0]
					&& message.data[2] == request[1]) {
					device->reply = message;
					device->requestWaiting = false;
					release_sem_etc(device->requestSem, 1,
						B_DO_NOT_RESCHEDULE);
				}
			}
		}

		switch (message.data[0] & 0x8f) {
			case NVEC_KB_EVT:
				handle_key_event(device, &message);
				break;

			case NVEC_PS2_EVT:
				for (uint32 i = 0; i < message.data[1]
						&& i + 2 < message.size; i++) {
					handle_mouse_byte(device, message.data[2 + i]);
				}
				break;

			case NVEC_BAT:
				handle_battery_message(device, &message);
				break;

			case NVEC_SYSTEM_EVT:
				// the system status changed: c5 04 00 00 02 00 has the
				// lid closed. Should an event of the power button only have
				// the bits that changed, it says nothing of the lid: the
				// next system status does.
				if (message.size >= 6
					&& (message_uint16(&message) & PWR_BUTTON) == 0) {
					set_lid_closed(device, (message.data[4] & LID_SWITCH) != 0);
				}
				break;

			case NVEC_SYS:
				// the state follows as bits 23-16, 31-24, 7-0 and 15-8:
				// 01 06 00 00 01 00 02 00 has the lid closed. Linux takes any
				// of the upper bits for the AC adapter
				if (message.size >= 8 && message.data[2] == GET_SYSTEM_STATUS) {
					set_ac_online(device, message_uint16(&message) != 0);
					// no event comes for a lid closed since before the start,
					// and one may get lost
					set_lid_closed(device, (message.data[6] & LID_SWITCH) != 0);
				}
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

	// lid switch and power button events; the mask bytes are system state
	// 23-16, 31-24, 7-0, 15-8
	uint32 mask = LID_SWITCH | PWR_BUTTON;
	uint8 events[] = { NVEC_SYS, CNF_EVENT_REPORTING, 1,
		(uint8)(mask >> 16), (uint8)(mask >> 24), (uint8)mask,
		(uint8)(mask >> 8) };
	nvec_write(device, events, sizeof(events));

	nvec_write(device, kKeyboardEnable, sizeof(kKeyboardEnable));
	nvec_write(device, kKeyboardWake, sizeof(kKeyboardWake));
	nvec_write(device, kKeyboardWakeKeys, sizeof(kKeyboardWakeKeys));
	nvec_write(device, kKeyboardLEDs, sizeof(kKeyboardLEDs));
}


/*!	Sends one request to the EC and waits for the reply with the same type
	and sub-command. Not in the rx thread, which passes the reply on.
*/
static status_t
ec_request(nvec_device* device, const uint8* request, uint32 size,
	nvec_msg* reply)
{
	MutexLocker locker(device->requestLock);
	if (device->requestTimeouts >= 2)
		return B_TIMED_OUT;
	while (acquire_sem_etc(device->requestSem, 1, B_RELATIVE_TIMEOUT, 0)
			== B_OK) {
	}

	status_t status = nvec_write(device, request, size, true);
	if (status != B_OK)
		return status;

	// tx_thread() may still be sending it, for up to three times: given up
	// on before, its answer would be taken for that of the next request
	bool sending;
	do {
		status = acquire_sem_etc(device->requestSem, 1, B_RELATIVE_TIMEOUT,
			1000000);

		InterruptsSpinLocker spinLocker(device->lock);
		sending = (int32)(device->txHead - device->requestIndex) <= 0;
		if (status != B_TIMED_OUT || !sending)
			device->requestWaiting = false;
	} while (status == B_TIMED_OUT && sending);

	if (status == B_TIMED_OUT)
		device->requestTimeouts++;
	else
		device->requestTimeouts = 0;
	if (status == B_OK && reply != NULL)
		*reply = device->reply;
	return status;
}


/*!	Sends a byte to the touchpad and checks that it acknowledged it (0xfa);
	the bytes of its answer go to \a answer.
*/
static status_t
touchpad_command(nvec_device* device, uint8 byte, uint8* answer = NULL,
	uint32 answerSize = 0)
{
	const uint8 request[] = { NVEC_PS2, PS2_SEND_COMMAND, byte,
		(uint8)(answerSize + 1) };
	nvec_msg reply;
	status_t status = ec_request(device, request, sizeof(request), &reply);
	if (status != B_OK)
		return status;

	// 06 <size> 01 <status> fa <answer>
	if (reply.size < 5 + answerSize || reply.data[3] != 0
		|| reply.data[4] != 0xfa) {
		return B_IO_ERROR;
	}
	if (answerSize > 0)
		memcpy(answer, reply.data + 5, answerSize);
	return B_OK;
}


/*!	A Synaptics style query, which the Elantech touchpads answer too: the
	command goes two bits at a time as "set resolution" arguments.
*/
static status_t
elantech_sliced_query(nvec_device* device, uint8 command, uint8* answer)
{
	if (touchpad_command(device, 0xe6) != B_OK)
		return B_ERROR;
	for (int shift = 6; shift >= 0; shift -= 2) {
		if (touchpad_command(device, 0xe8) != B_OK
			|| touchpad_command(device, (command >> shift) & 3) != B_OK) {
			return B_ERROR;
		}
	}
	return touchpad_command(device, 0xe9, answer, 3);
}


//! The query of the Elantech hardware versions 3 and 4.
static status_t
elantech_query(nvec_device* device, uint8 command, uint8* answer)
{
	if (touchpad_command(device, 0xf8) != B_OK
		|| touchpad_command(device, command) != B_OK) {
		return B_ERROR;
	}
	return touchpad_command(device, 0xe9, answer, 3);
}


static status_t
elantech_write_register(nvec_device* device, uint8 reg, uint8 value)
{
	const uint8 bytes[] = { 0xf8, 0x00, 0xf8, reg, 0xf8, value, 0xe6 };
	for (size_t i = 0; i < sizeof(bytes); i++) {
		if (touchpad_command(device, bytes[i]) != B_OK)
			return B_ERROR;
	}
	return B_OK;
}


static status_t
elantech_read_register(nvec_device* device, uint8 reg, uint8* value)
{
	const uint8 bytes[] = { 0xf8, 0x00, 0xf8, reg };
	for (size_t i = 0; i < sizeof(bytes); i++) {
		if (touchpad_command(device, bytes[i]) != B_OK)
			return B_ERROR;
	}
	uint8 answer[3];
	if (touchpad_command(device, 0xe9, answer, 3) != B_OK)
		return B_ERROR;
	*value = answer[0];
	return B_OK;
}


/*!	Puts an Elantech touchpad of hardware version 3, the AC100's, in
	absolute mode, as Haiku's ps2_elantech does. Fails for anything else.
*/
static status_t
setup_absolute_mode(nvec_device* device)
{
	// the Elantech "magic knock" answers 3c 03 and 00 or c8
	uint8 answer[3];
	if (touchpad_command(device, 0xe6) != B_OK
		|| touchpad_command(device, 0xe6) != B_OK
		|| touchpad_command(device, 0xe6) != B_OK
		|| touchpad_command(device, 0xe9, answer, 3) != B_OK) {
		return B_ERROR;
	}
	if (answer[0] != 0x3c || answer[1] != 0x03
		|| (answer[2] != 0x00 && answer[2] != 0xc8)) {
		return B_NOT_SUPPORTED;
	}

	if (elantech_sliced_query(device, 0x01, answer) != B_OK)
		return B_ERROR;
	uint32 version = answer[0] << 16 | answer[1] << 8 | answer[2];
	// version 3, and packets without a checksum (the AC100 has 0x150500)
	if (((version >> 16) & 0x0f) != 5 || (version & 0x4000) != 0) {
		TRACE_ALWAYS("Elantech firmware %#" B_PRIx32 " not supported\n",
			version);
		return B_NOT_SUPPORTED;
	}
	device->firmwareVersion = version;

	// ps2_elantech: these do not work in absolute mode
	if (elantech_query(device, 0x03, answer) != B_OK)
		return B_ERROR;
	if (answer[1] == 0x74)
		return B_NOT_SUPPORTED;

	if (elantech_query(device, 0x00, answer) != B_OK)
		return B_ERROR;
	uint32 xMax = (answer[0] & 0x0f) << 8 | answer[1];
	uint32 yMax = (answer[0] & 0xf0) << 4 | answer[2];
	if (version == 0x150500) {
		// The AC100's touchpad answers 1134 x 378, but its positions go up to
		// twice that (2252 x 743 were seen, at any resolution): with the range
		// it tells, half of the pad pinned the pointer to the edge.
		xMax *= 2;
		yMax *= 2;
	}
	if (xMax == 0 || yMax == 0)
		return B_ERROR;

	// the sliced query changed the resolution: back to the defaults
	if (touchpad_command(device, 0xf6) != B_OK)
		return B_ERROR;
	uint8 value = 0;
	if (elantech_write_register(device, 0x10, 0x0b) != B_OK
		|| elantech_read_register(device, 0x10, &value) != B_OK
		|| value != 0x0b) {
		// It may have taken it all the same, but would be read as in
		// relative mode: put it back
		TRACE_ALWAYS("the touchpad did not take the absolute mode (%#x)\n",
			value);
		elantech_write_register(device, 0x10, 0);
		return B_ERROR;
	}

	// as ps2_elantech
	device->specs.edgeMotionWidth = 55;
	device->specs.areaStartX = 0;
	device->specs.areaEndX = xMax;
	device->specs.areaStartY = 0;
	device->specs.areaEndY = yMax;
	device->specs.minPressure = 1;
		// ps2_elantech has 0, which takes a lifted finger for a touch
	device->specs.realMaxPressure = 50;
	device->specs.maxPressure = 255;
	TRACE_ALWAYS("Elantech touchpad %#" B_PRIx32 " in absolute mode, "
		"%" B_PRIu32 " x %" B_PRIu32 "\n", version, xMax, yMax);
	return B_OK;
}


/*!	The EC keeps the touchpad's state while the machine is off: stop its
	stream, reset it, set it up and enable it, then have the EC stream its
	bytes to us (streaming first left it silent after a warm boot). The
	requests wait for their replies, so this cannot run in the rx thread.
	An EC that does not answer takes seconds for each: after two of them in a
	row the others are not sent, as the start of the system waits for this.
*/
static void
start_touchpad(nvec_device* device)
{
	static const uint8 kStopStream[] = { NVEC_PS2, PS2_CANCEL_AUTO_RECEIVE };

	device->settingUp = true;
	device->requestTimeouts = 0;
	ec_request(device, kStopStream, sizeof(kStopStream), NULL);
	uint8 answer[2];
	touchpad_command(device, 0xff, answer, 2);
		// answers aa 00 once it passed its self test

	bool absolute = sTouchpadAbsolute && setup_absolute_mode(device) == B_OK;
	if (!absolute) {
		if (device->absolute)
			TRACE_ALWAYS("the touchpad is back in relative mode\n");
		// the defaults, with our resolution and rate
		touchpad_command(device, 0xf6);
		touchpad_command(device, 0xe8);
		touchpad_command(device, sTouchpadResolution);
		touchpad_command(device, 0xf3);
		touchpad_command(device, sTouchpadRate);
	}

	InterruptsSpinLocker locker(device->mouseLock);
	device->absolute = absolute;
	device->absolutePosition = 0;
	device->packetPosition = 0;
	device->selfTestByte = false;
	locker.Unlock();

	touchpad_command(device, 0xf4);
	// one packet at a time: with two (as in Linux) the EC holds every packet
	// back until the next one comes, and the pointer moves in pairs
	const uint8 stream[] = { NVEC_PS2, PS2_AUTO_RECEIVE_N,
		(uint8)(absolute ? 6 : 3) };
	ec_request(device, stream, sizeof(stream), NULL);
	if (device->requestTimeouts >= 2)
		TRACE_ALWAYS("the EC does not answer, touchpad not set up\n");
	device->settingUp = false;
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
	// as Linux does: the EC keeps the touchpad's state while the machine is
	// off
	static const uint8 kMouseDisable[] = { NVEC_PS2, PS2_SEND_COMMAND, 0xf5,
		1 };
	static const uint8 kMouseStopStream[] = { NVEC_PS2,
		PS2_CANCEL_AUTO_RECEIVE };
	nvec_write(device, kMouseDisable, sizeof(kMouseDisable));
	nvec_write(device, kMouseStopStream, sizeof(kMouseStopStream));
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
	else if (strstr(path, "mouse") != NULL || strstr(path, "touchpad") != NULL)
		handle->kind = NVEC_MOUSE;
	else if (strstr(path, "button") != NULL)
		handle->kind = NVEC_POWER_BUTTON;
	else if (strstr(path, "lid") != NULL)
		handle->kind = NVEC_LID;
	else if (strstr(path, "acpi_ac") != NULL)
		handle->kind = NVEC_AC;
	else
		handle->kind = NVEC_BATTERY;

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


/*!	The select pool of the devices that can be read, NULL for the others. */
static select_sync_pool**
select_pool(nvec_handle* handle)
{
	switch (handle->kind) {
		case NVEC_POWER_BUTTON:
			return &handle->device->powerButtonSelectPool;
		case NVEC_AC:
			return &handle->device->acSelectPool;
		case NVEC_LID:
			return &handle->device->lidSelectPool;
		default:
			return NULL;
	}
}


static status_t
nvec_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	if (select_pool(handle) == NULL || *_length < 1) {
		*_length = 0;
		return B_NOT_ALLOWED;
	}

	// the button: 1 if it was pressed since the last read; the AC adapter: 1
	// while it is connected; the lid: 1 while it is open; as the ACPI ones
	nvec_device* device = handle->device;
	MutexLocker locker(device->powerButtonLock);
	uint8 value;
	if (handle->kind == NVEC_AC) {
		value = device->acOnline ? 1 : 0;
		device->acChanged = false;
	} else if (handle->kind == NVEC_LID) {
		value = device->lidClosed ? 0 : 1;
		device->lidChanged = false;
	} else {
		value = device->powerButtonPressed;
		device->powerButtonPressed = 0;
	}
	locker.Unlock();

	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(buffer, &value, sizeof(value)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	*_length = 1;
	return B_OK;
}


static status_t
nvec_select(void* cookie, uint8 event, selectsync* sync)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	select_sync_pool** pool = select_pool(handle);
	if (pool == NULL || event != B_SELECT_READ)
		return B_BAD_VALUE;

	nvec_device* device = handle->device;
	MutexLocker locker(device->powerButtonLock);
	status_t status = add_select_sync_pool_entry(pool, sync, event);
	bool readable = device->powerButtonPressed != 0;
	if (handle->kind == NVEC_AC)
		readable = device->acChanged;
	else if (handle->kind == NVEC_LID)
		readable = device->lidChanged;
	if (status == B_OK && readable)
		notify_select_event(sync, event);
	return status;
}


static status_t
nvec_deselect(void* cookie, uint8 event, selectsync* sync)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	select_sync_pool** pool = select_pool(handle);
	if (pool == NULL || event != B_SELECT_READ)
		return B_BAD_VALUE;

	MutexLocker locker(handle->device->powerButtonLock);
	return remove_select_sync_pool_entry(pool, sync, event);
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
read_movement(nvec_device* device, void* buffer)
{
	while (true) {
		status_t status = acquire_sem_etc(device->mouseSem, 1, B_CAN_INTERRUPT,
			0);
		if (status != B_OK)
			return status;

		InterruptsSpinLocker locker(device->mouseLock);
		if (device->movementTail == device->movementHead)
			continue;
		mouse_movement movement
			= device->movements[device->movementTail % NVEC_MOUSE_COUNT];
		device->movementTail++;
		locker.Unlock();

		if (!IS_USER_ADDRESS(buffer))
			return B_BAD_ADDRESS;
		return user_memcpy(buffer, &movement, sizeof(movement));
	}
}


/*!	The input server's read of a touchpad: an event in absolute mode, a
	movement if the touchpad fell back to relative mode.
*/
static status_t
read_touchpad(nvec_device* device, void* buffer)
{
	touchpad_read read;
	memset(&read, 0, sizeof(read));
		// don't leak kernel stack contents
	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(&read.timeout, &((touchpad_read*)buffer)->timeout,
			sizeof(read.timeout)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	while (true) {
		status_t status = acquire_sem_etc(device->mouseSem, 1,
			B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, read.timeout);
		if (status != B_OK)
			return status;

		InterruptsSpinLocker locker(device->mouseLock);
		if (device->touchpadTail != device->touchpadHead) {
			read.event = MS_READ_TOUCHPAD;
			read.u.touchpad = device->touchpadEvents[
				device->touchpadTail++ % NVEC_MOUSE_COUNT];
		} else if (device->movementTail != device->movementHead) {
			read.event = MS_READ;
			read.u.mouse = device->movements[
				device->movementTail++ % NVEC_MOUSE_COUNT];
		} else
			continue;
		locker.Unlock();

		return user_memcpy(buffer, &read, sizeof(read));
	}
}


/*!	Looks like an ACPI battery to PowerStatus. */
static status_t
battery_control(nvec_device* device, uint32 op, void* buffer, size_t length)
{
	if (!IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;

	switch (op) {
		case IDENTIFY_DEVICE:
		{
			uint32 magic = kMagicACPIBatteryID;
			if (length < sizeof(magic))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &magic, sizeof(magic));
		}

		case GET_BATTERY_INFO:
		{
			acpi_battery_info info = {};
			if (length < sizeof(info))
				return B_BAD_VALUE;
			InterruptsSpinLocker locker(device->batteryLock);
			if (device->batteryPresent) {
				info.state = device->batteryState;
				// not before the charge is known: it is asked for last
				if (device->critical != 0
					&& (device->batteryValues & (1 << BAT_CAPACITY_REMAINING))
						!= 0
					&& device->remaining <= device->critical) {
					info.state |= BATTERY_CRITICAL_STATE;
				}
				info.current_rate = device->current < 0 ? -device->current
					: device->current;
				// the EC reports the charge in percent more reliably
				info.capacity = device->lastFull != 0
					? device->lastFull * device->batteryPercent / 100
					: device->remaining;
				info.voltage = device->voltage;
			}
			locker.Unlock();
			return user_memcpy(buffer, &info, sizeof(info));
		}

		case GET_EXTENDED_BATTERY_INFO:
		{
			acpi_extended_battery_info info = {};
			if (length < sizeof(info))
				return B_BAD_VALUE;
			InterruptsSpinLocker locker(device->batteryLock);
			info.power_unit = ACPI_BATTERY_UNIT_MA;
			info.revision = ACPI_BATTERY_REVISION_BIF;
			if (!device->batteryPresent) {
				// what is known is of the battery that was taken out
				locker.Unlock();
				return user_memcpy(buffer, &info, sizeof(info));
			}
			info.design_capacity = device->design;
			info.last_full_charge = device->lastFull != 0 ? device->lastFull
				: device->design;
			info.technology = 1;	// rechargeable
			info.design_voltage = device->voltage;
			info.design_capacity_warning = info.last_full_charge / 10;
			info.design_capacity_low = device->critical;
			info.capacity_granularity_1 = 1;
			info.capacity_granularity_2 = 1;
			strlcpy(info.model_number, device->model,
				sizeof(info.model_number));
			strlcpy(info.type, device->type, sizeof(info.type));
			strlcpy(info.oem_info, device->manufacturer,
				sizeof(info.oem_info));
			locker.Unlock();
			return user_memcpy(buffer, &info, sizeof(info));
		}
	}
	return B_DEV_INVALID_IOCTL;
}


static status_t
nvec_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	nvec_handle* handle = (nvec_handle*)cookie;
	nvec_device* device = handle->device;

	if (handle->kind == NVEC_BATTERY)
		return battery_control(device, op, buffer, length);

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

	switch (op) {
		case MS_READ:
			return read_movement(device, buffer);

		case MS_IS_TOUCHPAD:
			// asked once by the input server: a touchpad that falls back to
			// relative mode later stays one, and sends movements
			if (device->specs.areaEndX == 0)
				return B_DEV_INVALID_IOCTL;
			if (buffer == NULL)
				return B_OK;
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return user_memcpy(buffer, &device->specs, sizeof(device->specs));

		case MS_READ_TOUCHPAD:
			if (device->specs.areaEndX == 0)
				return B_DEV_INVALID_IOCTL;
			return read_touchpad(device, buffer);

		case MS_NUM_EVENTS:
		{
			int32 count;
			get_sem_count(device->mouseSem, &count);
			return count;
		}

		case MS_SET_CLICKSPEED:
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return user_memcpy(&device->clickSpeed, buffer,
				sizeof(bigtime_t));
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
	device->mouseLock = B_SPINLOCK_INITIALIZER;
	device->batteryLock = B_SPINLOCK_INITIALIZER;
	mutex_init(&device->powerButtonLock, "nvec power button");
	device->lidChanged = true;
		// the power_daemon reads the state of the lid when it starts
	mutex_init(&device->requestLock, "nvec request");
	device->requestSem = -1;
	device->registersArea = device->pwmArea = -1;
	device->rxSem = device->txSem = device->transferSem = device->keySem
		= device->mouseSem = -1;
	device->repeatDelay = 300000;
	device->repeatRate = 35000;
	device->clickSpeed = 500000;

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
	device->mouseSem = create_sem(0, "nvec movements");
	device->requestSem = create_sem(0, "nvec request");
	if (device->rxSem < B_OK || device->txSem < B_OK
		|| device->transferSem < B_OK || device->keySem < B_OK
		|| device->mouseSem < B_OK || device->requestSem < B_OK) {
		status = B_NO_MORE_SEMS;
		goto err;
	}

	status = setup_hardware(device);
	if (status != B_OK)
		goto err;
	setup_backlight(device);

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

	load_touchpad_settings();
	start_ec(device);

	// the poll thread gets the EC going again should it stall meanwhile
	device->settingUp = true;
	resume_thread(device->pollThread);

	// here and not in the poll thread: what it finds decides which device is
	// published
	start_touchpad(device);

	sPowerOffDevice = device;
	gArmPowerOffHook = &nvec_power_off;

	*_cookie = device;
	return B_OK;

err:
	TRACE_ALWAYS("init failed: %s\n", strerror(status));
	mutex_destroy(&device->powerButtonLock);
	mutex_destroy(&device->requestLock);
	delete_sem(device->requestSem);
	delete_sem(device->rxSem);
	delete_sem(device->txSem);
	delete_sem(device->transferSem);
	delete_sem(device->keySem);
	delete_sem(device->mouseSem);
	delete_area(device->registersArea);
	delete_area(device->pwmArea);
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
	delete_sem(device->mouseSem);
	delete_sem(device->requestSem);
	status_t result;
	wait_for_thread(device->rxThread, &result);
	wait_for_thread(device->txThread, &result);
	wait_for_thread(device->pollThread, &result);
	mutex_destroy(&device->powerButtonLock);
	mutex_destroy(&device->requestLock);
	delete_area(device->registersArea);
	delete_area(device->pwmArea);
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
		// The input server and the Input preferences take what is under
		// "touchpad" for one. A mouse never becomes one later: only a
		// touchpad in absolute mode is set up again by poll_thread().
		status = gDeviceManager->publish_device(device->node,
			device->specs.areaEndX != 0
				? "input/touchpad/nvec/0" : "input/mouse/nvec/0",
			NVEC_DEVICE_MODULE_NAME);
	}
	if (status == B_OK) {
		status = gDeviceManager->publish_device(device->node,
			"power/nvec_battery/0", NVEC_DEVICE_MODULE_NAME);
	}
	if (status == B_OK) {
		// where the power_daemon looks for it; there is no ACPI here
		status = gDeviceManager->publish_device(device->node,
			"power/acpi_ac/0", NVEC_DEVICE_MODULE_NAME);
	}
	if (status == B_OK) {
		status = gDeviceManager->publish_device(device->node,
			"power/button/power_nvec", NVEC_DEVICE_MODULE_NAME);
	}
	if (status == B_OK) {
		status = gDeviceManager->publish_device(device->node,
			"power/nvec_lid/0", NVEC_DEVICE_MODULE_NAME);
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
