/*
 * Copyright 2026, the RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

/*!	The named ports of a virtio console device ("virtio-serial"): channels to
	programs on the host, such as com.redhat.spice.0 for a SPICE agent. Each is
	published as /dev/misc/virtio_port/<name>, for one program at a time. Ports
	added while the system runs, and the console itself, are not supported.
*/


#include <errno.h>
#include <fcntl.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include <AutoDeleterDrivers.h>
#include <AutoDeleterOS.h>
#include <condition_variable.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <virtio.h>


#define ERROR(x...)	dprintf("virtio_console: " x)

#define DRIVER_MODULE_NAME	"drivers/misc/virtio_console/driver_v1"
#define DEVICE_MODULE_NAME	"drivers/misc/virtio_console/device_v1"

#define FEATURE_MULTIPORT	(1 << 1)

// offset of max_nr_ports in the device's configuration
#define CONFIG_MAX_PORTS	4


enum {
	CONTROL_DEVICE_READY	= 0,
	CONTROL_PORT_ADD		= 1,
	CONTROL_PORT_REMOVE		= 2,
	CONTROL_PORT_READY		= 3,
	CONTROL_CONSOLE_PORT	= 4,
	CONTROL_RESIZE			= 5,
	CONTROL_PORT_OPEN		= 6,
	CONTROL_PORT_NAME		= 7
};

struct control_message {
	uint32	id;
	uint16	event;
	uint16	value;
} _PACKED;


// Queues 0 and 1 are port 0's, 2 and 3 are for control messages, and then there
// are two for each port.
static const uint32 kControlReceiveQueue = 2;
static const uint32 kControlSendQueue = 3;
static const uint32 kMaxPorts = VIRTIO_VIRTQUEUES_MAX_COUNT / 2 - 1;
	// including port 0

static const uint32 kControlBufferSize = 128;
static const uint32 kControlBufferCount = 31;
	// The host drops a message if there is no buffer. The last buffer of the
	// page is for sending.
static const uint32 kReceiveBufferSize = 2048;
static const uint32 kReceiveBufferCount = 8;
static const uint32 kSendBufferSize = 4096;
static const size_t kPortAreaSize
	= kReceiveBufferSize * kReceiveBufferCount + kSendBufferSize;

static const bigtime_t kAnnounceTimeout = 500000;
static const bigtime_t kControlTimeout = 1000000;


struct received_buffer {
	uint32	index;
	uint32	length;
};

struct console_port {
	struct console_device* device;
	uint32				id;
	bool				added;
	bool				readySent;
	bool				named;
	bool				console;
	char				name[kControlBufferSize];

	virtio_queue		receiveQueue;
	virtio_queue		sendQueue;

	AreaDeleter			area;
	uint8*				buffers;
	phys_addr_t			physicalBuffers;

	int32				openCount;
	mutex				readLock;
	mutex				writeLock;

	// protects what follows
	spinlock			lock;
	received_buffer		received[kReceiveBufferCount];
	uint32				receivedFirst;
	uint32				receivedCount;
	uint32				readOffset;
	bool				hostOpen;
	bool				sending;
	uint32				sendNumber;		// of the last buffer sent
	ConditionVariable	receiveCondition;
	ConditionVariable	sendCondition;
};

struct console_device {
	device_node*			node;
	virtio_device_interface* virtio;
	virtio_device			virtioDevice;
	virtio_queue			queues[VIRTIO_VIRTQUEUES_MAX_COUNT];
	uint32					portCount;
	bool					interruptsSetUp;

	AreaDeleter				controlArea;
	uint8*					controlBuffers;
	phys_addr_t				physicalControlBuffers;
	mutex					controlLock;

	// protects what follows, and added, named, console and name of the ports
	spinlock				lock;
	bool					controlSending;
	ConditionVariable		controlCondition;

	console_port			ports[kMaxPorts];
};

struct port_handle {
	console_port*	port;
	bool			nonBlocking;
};


static device_manager_info* sDeviceManager;


/*!	Waits with the lock released, and has it again when it returns. */
static status_t
wait_for(ConditionVariable& condition, InterruptsSpinLocker& locker,
	uint32 flags, bigtime_t timeout = 0)
{
	ConditionVariableEntry entry;
	condition.Add(&entry);
	locker.Unlock();
	status_t status = entry.Wait(flags, timeout);
	locker.Lock();
	return status;
}


static area_id
create_buffer_area(const char* name, size_t size, uint8** _address,
	phys_addr_t* _physicalAddress)
{
	size = ROUNDUP(size, B_PAGE_SIZE);
	void* address;
	AreaDeleter area(create_area(name, &address, B_ANY_KERNEL_ADDRESS, size,
		B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA));
	if (!area.IsSet())
		return area.Get();

	physical_entry entry;
	status_t status = get_memory_map(address, size, &entry, 1);
	if (status != B_OK)
		return status;

	memset(address, 0, size);
	*_address = (uint8*)address;
	*_physicalAddress = entry.address;
	return area.Detach();
}


/*!	Takes back the buffer the host has read. The port's lock must be held. */
static void
take_sent_buffers(console_port* port)
{
	void* number;
	while (port->device->virtio->queue_dequeue(port->sendQueue, &number,
			NULL)) {
		// not one that was given up when the host closed the port
		if ((uint32)(addr_t)number == port->sendNumber)
			port->sending = false;
	}
}


/*!	A program on the host has opened or closed the port. While there is none,
	nothing may be sent: QEMU could then stop reading the port for good. It also
	forgets a buffer that it could not pass on completely, and never returns it:
	its place in the queue is lost, but writing must go on with the next program.
*/
static void
host_opened_port(console_port* port, bool open)
{
	InterruptsSpinLocker locker(port->lock);
	take_sent_buffers(port);
	port->hostOpen = open;
	port->sending = false;
	port->sendCondition.NotifyAll();
}


//	#pragma mark - control messages


static status_t
queue_control_buffer(console_device* device, uint32 index)
{
	physical_entry entry;
	entry.address = device->physicalControlBuffers + index * kControlBufferSize;
	entry.size = kControlBufferSize;
	return device->virtio->queue_request(device->queues[kControlReceiveQueue],
		NULL, &entry, (void*)(addr_t)index);
}


static void
handle_control_message(console_device* device, const uint8* buffer,
	uint32 length)
{
	control_message message;
	if (length < sizeof(message))
		return;
	memcpy(&message, buffer, sizeof(message));

	const uint32 id = B_LENDIAN_TO_HOST_INT32(message.id);
	if (id >= device->portCount)
		return;
	console_port& port = device->ports[id];

	switch (B_LENDIAN_TO_HOST_INT16(message.event)) {
		case CONTROL_PORT_ADD:
			port.added = true;
			break;

		case CONTROL_CONSOLE_PORT:
			port.console = true;
			break;

		case CONTROL_PORT_OPEN:
			if (id != 0)
				host_opened_port(&port, message.value != 0);
			break;

		case CONTROL_PORT_NAME:
		{
			if (port.named)
				break;
			// it is not terminated, and becomes the name of a file
			const uint32 nameLength = min_c(length - sizeof(message),
				sizeof(port.name) - 1);
			memcpy(port.name, buffer + sizeof(message), nameLength);
			port.name[nameLength] = '\0';
			for (char* c = port.name; *c != '\0'; c++) {
				if (*c == '/' || (uint8)*c < ' ')
					*c = '_';
			}
			port.named = port.name[0] != '\0' && strcmp(port.name, ".") != 0
				&& strcmp(port.name, "..") != 0;
			break;
		}
	}
}


static void
control_received(void* driverCookie, void* cookie)
{
	console_device* device = (console_device*)cookie;
	InterruptsSpinLocker locker(device->lock);

	void* index;
	uint32 length;
	while (device->virtio->queue_dequeue(device->queues[kControlReceiveQueue],
			&index, &length)) {
		handle_control_message(device, device->controlBuffers
				+ (addr_t)index * kControlBufferSize,
			min_c(length, kControlBufferSize));
		queue_control_buffer(device, (uint32)(addr_t)index);
	}
	device->controlCondition.NotifyAll();
}


static void
control_sent(void* driverCookie, void* cookie)
{
	console_device* device = (console_device*)cookie;
	InterruptsSpinLocker locker(device->lock);

	while (device->virtio->queue_dequeue(device->queues[kControlSendQueue],
			NULL, NULL)) {
		device->controlSending = false;
	}
	device->controlCondition.NotifyAll();
}


static status_t
send_control(console_device* device, uint32 id, uint16 event, uint16 value)
{
	MutexLocker sendLocker(device->controlLock);

	InterruptsSpinLocker locker(device->lock);
	const bigtime_t timeout = system_time() + kControlTimeout;
	while (device->controlSending) {
		status_t status = wait_for(device->controlCondition, locker,
			B_ABSOLUTE_TIMEOUT, timeout);
		if (status != B_OK)
			return status;
	}
	device->controlSending = true;
	locker.Unlock();

	control_message message;
	message.id = B_HOST_TO_LENDIAN_INT32(id);
	message.event = B_HOST_TO_LENDIAN_INT16(event);
	message.value = B_HOST_TO_LENDIAN_INT16(value);
	const size_t offset = kControlBufferCount * kControlBufferSize;
	memcpy(device->controlBuffers + offset, &message, sizeof(message));

	physical_entry entry;
	entry.address = device->physicalControlBuffers + offset;
	entry.size = sizeof(message);
	status_t status = device->virtio->queue_request(
		device->queues[kControlSendQueue], &entry, NULL, NULL);
	if (status != B_OK) {
		locker.Lock();
		device->controlSending = false;
	}
	return status;
}


/*!	Asks the host for its ports, and waits until it has told their names. */
static status_t
find_ports(console_device* device)
{
	status_t status = send_control(device, 0, CONTROL_DEVICE_READY, 1);
	if (status != B_OK)
		return status;

	const bigtime_t timeout = system_time() + kAnnounceTimeout;
	while (true) {
		InterruptsSpinLocker locker(device->lock);
		console_port* unready = NULL;
		bool complete = false;
		for (uint32 i = 0; i < device->portCount; i++) {
			console_port& port = device->ports[i];
			if (!port.added)
				continue;
			if (!port.readySent && unready == NULL)
				unready = &port;
		}
		if (unready == NULL) {
			// The host announces all ports before it reads our answers.
			uint32 added = 0;
			uint32 known = 0;
			for (uint32 i = 0; i < device->portCount; i++) {
				const console_port& port = device->ports[i];
				added += port.added ? 1 : 0;
				// Port 0 isn't published. A console there need not have a name.
				if (port.added && (port.named || (i == 0 && port.console)))
					known++;
			}
			complete = added > 0 && added == known;
		}
		if (complete)
			return B_OK;

		if (unready == NULL) {
			// a port need not have a name
			if (wait_for(device->controlCondition, locker, B_ABSOLUTE_TIMEOUT,
					timeout) == B_TIMED_OUT) {
				return B_OK;
			}
			continue;
		}

		unready->readySent = true;
		locker.Unlock();
		status = send_control(device, unready->id, CONTROL_PORT_READY, 1);
		if (status != B_OK)
			return status;
	}
}


//	#pragma mark - ports


static status_t
queue_receive_buffer(console_port* port, uint32 index)
{
	physical_entry entry;
	entry.address = port->physicalBuffers + index * kReceiveBufferSize;
	entry.size = kReceiveBufferSize;
	return port->device->virtio->queue_request(port->receiveQueue, NULL, &entry,
		(void*)(addr_t)index);
}


static void
port_received(void* driverCookie, void* cookie)
{
	console_port* port = (console_port*)cookie;
	InterruptsSpinLocker locker(port->lock);

	void* index;
	uint32 length;
	while (port->device->virtio->queue_dequeue(port->receiveQueue, &index,
			&length)) {
		if (length == 0) {
			queue_receive_buffer(port, (uint32)(addr_t)index);
			continue;
		}
		received_buffer& buffer = port->received[
			(port->receivedFirst + port->receivedCount) % kReceiveBufferCount];
		buffer.index = (uint32)(addr_t)index;
		buffer.length = min_c(length, kReceiveBufferSize);
		port->receivedCount++;
	}
	if (port->receivedCount > 0)
		port->receiveCondition.NotifyAll();
}


static void
port_sent(void* driverCookie, void* cookie)
{
	console_port* port = (console_port*)cookie;
	InterruptsSpinLocker locker(port->lock);

	take_sent_buffers(port);
	port->sendCondition.NotifyAll();
}


/*!	Gives the oldest received buffer back to the host. The port's lock must be
	held.
*/
static void
release_received_buffer(console_port* port)
{
	const uint32 index = port->received[port->receivedFirst].index;
	port->receivedFirst = (port->receivedFirst + 1) % kReceiveBufferCount;
	port->receivedCount--;
	port->readOffset = 0;
	queue_receive_buffer(port, index);
}


static status_t
init_port(console_port* port)
{
	console_device* device = port->device;

	port->area.SetTo(create_buffer_area("virtio console port", kPortAreaSize,
		&port->buffers, &port->physicalBuffers));
	if (!port->area.IsSet())
		return port->area.Get();

	status_t status = device->virtio->queue_setup_interrupt(port->receiveQueue,
		port_received, port);
	if (status == B_OK) {
		status = device->virtio->queue_setup_interrupt(port->sendQueue,
			port_sent, port);
	}
	for (uint32 i = 0; status == B_OK && i < kReceiveBufferCount; i++)
		status = queue_receive_buffer(port, i);
	return status;
}


//	#pragma mark - device module API


static status_t
console_init_device(void* info, void** _cookie)
{
	*_cookie = info;
	return B_OK;
}


static void
console_uninit_device(void* cookie)
{
}


static status_t
console_open(void* cookie, const char* path, int openMode, void** _handle)
{
	console_device* device = (console_device*)cookie;

	const char* name = strrchr(path, '/');
	name = name != NULL ? name + 1 : path;
	console_port* port = NULL;
	for (uint32 i = 1; port == NULL && i < device->portCount; i++) {
		if (device->ports[i].named && strcmp(device->ports[i].name, name) == 0)
			port = &device->ports[i];
	}
	if (port == NULL)
		return B_ENTRY_NOT_FOUND;

	port_handle* handle = new(std::nothrow) port_handle;
	if (handle == NULL)
		return B_NO_MEMORY;
	handle->port = port;
	handle->nonBlocking = (openMode & O_NONBLOCK) != 0;

	if (atomic_test_and_set(&port->openCount, 1, 0) != 0) {
		delete handle;
		return B_BUSY;
	}

	// what is left was for the program before
	InterruptsSpinLocker locker(port->lock);
	while (port->receivedCount > 0)
		release_received_buffer(port);
	locker.Unlock();

	status_t status = send_control(device, port->id, CONTROL_PORT_OPEN, 1);
	if (status != B_OK) {
		atomic_set(&port->openCount, 0);
		delete handle;
		return status;
	}

	*_handle = handle;
	return B_OK;
}


static status_t
console_close(void* cookie)
{
	return B_OK;
}


static status_t
console_free(void* cookie)
{
	port_handle* handle = (port_handle*)cookie;
	console_port* port = handle->port;

	send_control(port->device, port->id, CONTROL_PORT_OPEN, 0);
	atomic_set(&port->openCount, 0);
	delete handle;
	return B_OK;
}


static status_t
console_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	port_handle* handle = (port_handle*)cookie;
	console_port* port = handle->port;
	const size_t length = *_length;
	*_length = 0;
	if (length == 0)
		return B_OK;

	MutexLocker readLocker(port->readLock);

	InterruptsSpinLocker locker(port->lock);
	while (port->receivedCount == 0) {
		if (handle->nonBlocking)
			return B_WOULD_BLOCK;
		status_t status = wait_for(port->receiveCondition, locker,
			B_CAN_INTERRUPT);
		if (status != B_OK)
			return status;
	}
	const received_buffer received = port->received[port->receivedFirst];
	const uint32 offset = port->readOffset;
	locker.Unlock();

	// only a reader takes buffers away, and this is the only one
	const size_t toCopy = min_c(length, received.length - offset);
	status_t status = user_memcpy(buffer, port->buffers
		+ received.index * kReceiveBufferSize + offset, toCopy);
	if (status != B_OK)
		return status;

	locker.Lock();
	port->readOffset = offset + toCopy;
	if (port->readOffset == received.length)
		release_received_buffer(port);
	locker.Unlock();

	*_length = toCopy;
	return B_OK;
}


static status_t
console_write(void* cookie, off_t position, const void* _buffer,
	size_t* _length)
{
	port_handle* handle = (port_handle*)cookie;
	console_port* port = handle->port;
	const uint8* buffer = (const uint8*)_buffer;
	const size_t length = *_length;
	*_length = 0;

	MutexLocker writeLocker(port->writeLock);

	const size_t sendOffset = kReceiveBufferSize * kReceiveBufferCount;
	while (*_length < length) {
		// The buffer may still be in use by an interrupted write. Without a
		// program on the host, wait for one.
		InterruptsSpinLocker locker(port->lock);
		while (port->sending || !port->hostOpen) {
			status_t status = handle->nonBlocking ? B_WOULD_BLOCK
				: wait_for(port->sendCondition, locker, B_CAN_INTERRUPT);
			if (status != B_OK)
				return *_length > 0 ? B_OK : status;
		}
		locker.Unlock();

		const size_t toCopy = min_c(length - *_length, kSendBufferSize);
		status_t status = user_memcpy(port->buffers + sendOffset,
			buffer + *_length, toCopy);
		if (status != B_OK)
			return *_length > 0 ? B_OK : status;

		physical_entry entry;
		entry.address = port->physicalBuffers + sendOffset;
		entry.size = toCopy;

		locker.Lock();
		if (!port->hostOpen) {
			// The program on the host has closed it meanwhile.
			continue;
		}
		port->sendNumber++;
		status = port->device->virtio->queue_request(port->sendQueue, &entry,
			NULL, (void*)(addr_t)port->sendNumber);
		if (status != B_OK)
			return *_length > 0 ? B_OK : status;
		port->sending = true;
		locker.Unlock();

		*_length += toCopy;
	}

	return B_OK;
}


static status_t
console_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	port_handle* handle = (port_handle*)cookie;

	switch (op) {
		case B_SET_NONBLOCKING_IO:
			handle->nonBlocking = true;
			return B_OK;
		case B_SET_BLOCKING_IO:
			handle->nonBlocking = false;
			return B_OK;
	}
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
console_supports_device(device_node* parent)
{
	const char* bus;
	uint16 deviceType;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK
		|| strcmp(bus, "virtio") != 0
		|| sDeviceManager->get_attr_uint16(parent, VIRTIO_DEVICE_TYPE_ITEM,
			&deviceType, true) != B_OK
		|| deviceType != VIRTIO_DEVICE_ID_CONSOLE) {
		return 0.0f;
	}
	return 0.6f;
}


static status_t
console_register_device(device_node* node)
{
	// The host tells the names of the ports once only.
	device_attr attributes[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = "Virtio console" }},
		{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_KEEP_DRIVER_LOADED }},
		{ NULL }
	};
	return sDeviceManager->register_node(node, DRIVER_MODULE_NAME, attributes,
		NULL, NULL);
}


static void
delete_device(console_device* device)
{
	for (uint32 i = 0; i < kMaxPorts; i++) {
		mutex_destroy(&device->ports[i].readLock);
		mutex_destroy(&device->ports[i].writeLock);
	}
	mutex_destroy(&device->controlLock);
	delete device;
}


static void
console_uninit_driver(void* cookie)
{
	console_device* device = (console_device*)cookie;

	if (device->interruptsSetUp)
		device->virtio->free_interrupts(device->virtioDevice);
	device->virtio->free_queues(device->virtioDevice);

	delete_device(device);
}


static status_t
init_console(console_device* device)
{
	virtio_device_interface* virtio = device->virtio;

	uint64 features = 0;
	status_t status = virtio->negotiate_features(device->virtioDevice,
		FEATURE_MULTIPORT, &features, NULL);
	if (status != B_OK)
		return status;
	if ((features & FEATURE_MULTIPORT) == 0)
		return B_NOT_SUPPORTED;

	uint32 maxPorts;
	status = virtio->read_device_config(device->virtioDevice, CONFIG_MAX_PORTS,
		&maxPorts, sizeof(maxPorts));
	if (status != B_OK)
		return status;
	maxPorts = B_LENDIAN_TO_HOST_INT32(maxPorts);
	device->portCount = min_c(max_c(maxPorts, 1), kMaxPorts);

	status = virtio->alloc_queues(device->virtioDevice,
		2 * (device->portCount + 1), device->queues, NULL);
	if (status != B_OK)
		return status;

	device->controlArea.SetTo(create_buffer_area("virtio console control",
		(kControlBufferCount + 1) * kControlBufferSize, &device->controlBuffers,
		&device->physicalControlBuffers));
	if (!device->controlArea.IsSet())
		return device->controlArea.Get();

	status = virtio->setup_interrupt(device->virtioDevice, NULL, device);
	if (status != B_OK)
		return status;
	device->interruptsSetUp = true;

	status = virtio->queue_setup_interrupt(device->queues[kControlReceiveQueue],
		control_received, device);
	if (status == B_OK) {
		status = virtio->queue_setup_interrupt(
			device->queues[kControlSendQueue], control_sent, device);
	}
	for (uint32 i = 0; status == B_OK && i < kControlBufferCount; i++)
		status = queue_control_buffer(device, i);

	for (uint32 i = 1; status == B_OK && i < device->portCount; i++) {
		device->ports[i].receiveQueue = device->queues[2 * i + 2];
		device->ports[i].sendQueue = device->queues[2 * i + 3];
		status = init_port(&device->ports[i]);
	}
	if (status != B_OK)
		return status;

	return find_ports(device);
}


static status_t
console_init_driver(device_node* node, void** _cookie)
{
	console_device* device = new(std::nothrow) console_device();
	if (device == NULL)
		return B_NO_MEMORY;

	device->node = node;
	mutex_init(&device->controlLock, "virtio console control");
	B_INITIALIZE_SPINLOCK(&device->lock);
	device->controlCondition.Init(device, "virtio console control");
	for (uint32 i = 0; i < kMaxPorts; i++) {
		console_port& port = device->ports[i];
		port.device = device;
		port.id = i;
		mutex_init(&port.readLock, "virtio console read");
		mutex_init(&port.writeLock, "virtio console write");
		B_INITIALIZE_SPINLOCK(&port.lock);
		port.receiveCondition.Init(&port, "virtio console receive");
		port.sendCondition.Init(&port, "virtio console send");
	}

	DeviceNodePutter<&sDeviceManager> parent(
		sDeviceManager->get_parent_node(node));
	status_t status = sDeviceManager->get_driver(parent.Get(),
		(driver_module_info**)&device->virtio, (void**)&device->virtioDevice);
	if (status != B_OK) {
		ERROR("no virtio device: %s\n", strerror(status));
		delete_device(device);
		return status;
	}

	status = init_console(device);
	if (status != B_OK) {
		ERROR("initialization failed: %s\n", strerror(status));
		console_uninit_driver(device);
		return status;
	}

	*_cookie = device;
	return B_OK;
}


static status_t
console_register_child_devices(void* cookie)
{
	console_device* device = (console_device*)cookie;

	for (uint32 i = 1; i < device->portCount; i++) {
		console_port& port = device->ports[i];
		if (!port.named)
			continue;
		char path[B_FILE_NAME_LENGTH];
		snprintf(path, sizeof(path), "misc/virtio_port/%s", port.name);
		status_t status = sDeviceManager->publish_device(device->node, path,
			DEVICE_MODULE_NAME);
		if (status != B_OK)
			ERROR("publishing %s failed: %s\n", path, strerror(status));
	}
	return B_OK;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ NULL }
};


static device_module_info sConsoleDevice = {
	.info = {
		.name = DEVICE_MODULE_NAME,
	},

	.init_device = console_init_device,
	.uninit_device = console_uninit_device,

	.open = console_open,
	.close = console_close,
	.free = console_free,
	.read = console_read,
	.write = console_write,
	.control = console_control,
};

static driver_module_info sConsoleDriver = {
	.info = {
		.name = DRIVER_MODULE_NAME,
	},

	.supports_device = console_supports_device,
	.register_device = console_register_device,
	.init_driver = console_init_driver,
	.uninit_driver = console_uninit_driver,
	.register_child_devices = console_register_child_devices,
};

module_info* modules[] = {
	(module_info*)&sConsoleDriver,
	(module_info*)&sConsoleDevice,
	NULL
};
