/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * The H.264 decoder of the Raspberry Pi 4's VideoCore firmware. Ported from
 * air/OS's MmalDecoder (src/add-ons/media/plugins/rpi_mmal/MmalDecoder.cpp,
 * MIT), which is a user program's class there.
 */


/*!	The firmware's component "ril.video_decode" takes an H.264 stream at its
	input port and gives pictures at its output port. Both work with buffers:
	we hand over input buffers with data and empty output buffers; the
	firmware returns the first ones used up and the others with pictures. The
	contents go by bulk transfer, announced by the message before it.

	This is a kernel driver because of the messages. They carry handles and
	addresses, and a program that could write them could probably make the
	firmware read or write any memory. So every message is made here, from
	numbers that were checked, and memory that the firmware uses is never
	mapped into a program.

	Locks: userLock makes the calls of one descriptor take turns. lock guards
	the buffers' states against the hook, which runs in bcm2711_vchiq's
	receiving thread; never wait for an answer of the firmware with it.
*/


#include <bcm2711_h264.h>

#include <string.h>

#include <new>

#include <KernelExport.h>

#include <bcm2711_mailbox.h>
#include <bcm2711_vchiq.h>
#include <condition_variable.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include "mmal_protocol.h"


#define ERROR(x...)	dprintf("bcm2711_h264: " x)
//#define TRACE_H264
#ifdef TRACE_H264
#	define TRACE(x...)	dprintf("bcm2711_h264: " x)
#else
#	define TRACE(x...)	do {} while (false)
#endif


static const uint32 kTagGetVideoCoreMemory = 0x00010006;

static const bigtime_t kReplyTimeout = 3000000;

struct decoder {
	mutex				userLock;
	bool				isSetUp;
	vchiq_service*		service;
	uint32				component;

	mutex				lock;
	ConditionVariable	condition;
		// something below has changed
	status_t			status;
		// an error is final
	bool				answering;
		// the firmware still answers requests
	uint32				requestContext;
		// what we wait for, or 0
	mmal_message		reply;
	size_t				replySize;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { "video/bcm2711_h264/0", NULL };

static bcm2711_mailbox_module_info* sMailbox;
static bcm2711_vchiq_module_info* sVchiq;

static mutex sListLock = MUTEX_INITIALIZER("bcm2711 h264 decoders");
static uint32 sDecoderCount;
	// with those being set up or closed, and lost ones
static uint32 sNextContext;


//	#pragma mark - the firmware's messages


/*!	Ends the decoder; called with its lock held. */
static void
fail(decoder* device, const char* reason, uint32 detail = 0)
{
	if (device->status == B_OK) {
		ERROR("%s (%#" B_PRIx32 ")\n", reason, detail);
		device->status = B_IO_ERROR;
	}
	device->condition.NotifyAll();
}


static void
handle_message(decoder* device, const void* data, size_t size)
{
	mmal_message message;
	memset(&message, 0, sizeof(message));
	memcpy(&message, data, min_c(size, sizeof(message)));

	mmal_incoming incoming;
	switch (mmal_parse(message, size, 0, 0, 0, &incoming)) {
		case MMAL_INCOMING_BROKEN:
			fail(device, "a message of the firmware makes no sense",
				message.header.type);
			break;

		case MMAL_INCOMING_INPUT_RETURNED:
		case MMAL_INCOMING_OUTPUT:
		case MMAL_INCOMING_FORMAT_CHANGED:
			// there are no buffers yet
		case MMAL_INCOMING_IGNORED:
			break;

		case MMAL_INCOMING_REPLY:
			// a late answer to a request that was given up is dropped
			if (incoming.context == device->requestContext) {
				device->reply = message;
				device->replySize = size;
				device->requestContext = 0;
			}
			break;

		case MMAL_INCOMING_ERROR:
			fail(device, "the firmware's decoder reports an error",
				incoming.status);
			break;
	}
}


static void
decoder_hook(void* cookie, uint32 event, const void* data, size_t size)
{
	decoder* device = (decoder*)cookie;

	MutexLocker _(device->lock);
	switch (event) {
		case VCHIQ_EVENT_MESSAGE:
			handle_message(device, data, size);
			break;
		case VCHIQ_EVENT_CLOSED:
			device->answering = false;
			fail(device, "the firmware closed the service");
			break;
	}
	device->condition.NotifyAll();
}


//	#pragma mark - requests


/*!	Sends \a message, whose contents are \a size bytes, and replaces it with
	the firmware's answer of at least \a replySize bytes.
*/
static status_t
request(decoder* device, mmal_message& message, uint32 type, size_t size,
	size_t replySize = sizeof(uint32))
{
	message.header.magic = MMAL_MAGIC;
	message.header.type = type;
	uint32 context = (uint32)atomic_add((int32*)&sNextContext, 1) | 0x80000000;
	message.header.context = context;

	MutexLocker locker(device->lock);
	if (!device->answering)
		return B_DEV_NOT_READY;
	device->requestContext = context;
	locker.Unlock();

	status_t status = sVchiq->queue_message(device->service, &message,
		sizeof(mmal_header) + size);

	locker.Lock();
	bigtime_t deadline = system_time() + kReplyTimeout;
	while (status == B_OK && device->requestContext != 0) {
		if (!device->answering) {
			status = B_DEV_NOT_READY;
			break;
		}
		// cannot be interrupted: the answer would be lost
		status = device->condition.Wait(&device->lock, B_ABSOLUTE_TIMEOUT,
			deadline);
	}
	if (status != B_OK) {
		device->requestContext = 0;
		device->answering = false;
		ERROR("request %" B_PRIu32 ": %s\n", type, strerror(status));
		return status;
	}

	message = device->reply;
	if (device->replySize < sizeof(mmal_header) + replySize)
		return B_BAD_DATA;
	if (message.handle_or_status != 0) {
		ERROR("request %" B_PRIu32 ": the firmware answers %" B_PRIu32 "\n",
			type, message.handle_or_status);
		return B_NOT_SUPPORTED;
	}
	return B_OK;
}


static status_t
component_request(decoder* device, uint32 type)
{
	mmal_message message = {};
	message.handle_or_status = device->component;
	return request(device, message, type, sizeof(uint32));
}


//	#pragma mark - set up and close


/*!	One decoder with the 76 MB the firmware has by default, two from 128 MB:
	air/OS found that its mmal service stops answering, until the next start
	of the machine, when two at 1080p run out of memory.
*/
static uint32
max_decoders()
{
	uint32 memory[2] = {};
	if (sMailbox->property(kTagGetVideoCoreMemory, memory, 2) != B_OK)
		return 1;
	return memory[1] >= 128 * 1024 * 1024 ? 2 : 1;
}


/*!	Closes the decoder as far as it got. */
static void
close_decoder(decoder* device)
{
	bool lost = false;
	if (device->component != 0) {
		// The firmware would free a dead client's component by itself, but
		// some time later; the next decoder needs the memory now. A request
		// fails at once if an earlier one got no answer.
		lost = component_request(device, MMAL_MSG_COMPONENT_DESTROY) != B_OK;
	}
	if (device->service != NULL) {
		lost |= !device->answering;
		sVchiq->close_service(device->service);
	}

	if (lost) {
		ERROR("the firmware did not free the decoder: it counts as in use"
			" until the next start\n");
		return;
	}
	MutexLocker _(sListLock);
	sDecoderCount--;
}


static status_t
create_component(decoder* device)
{
	status_t status = sVchiq->open_service(VCHIQ_FOURCC('m', 'm', 'a', 'l'),
		MMAL_SERVICE_VERSION, MMAL_SERVICE_VERSION_MIN, decoder_hook, device,
		&device->service);
	if (status != B_OK) {
		device->service = NULL;
		return status;
	}
	device->answering = true;

	mmal_message message = {};
	message.create.client_component = 1;
	strlcpy(message.create.name, "ril.video_decode",
		sizeof(message.create.name));
	status = request(device, message, MMAL_MSG_COMPONENT_CREATE,
		sizeof(mmal_component_create), sizeof(mmal_component_create_reply));
	if (status != B_OK)
		return status;
	device->component = message.create_reply.component_handle;

	return status;
}


static status_t
start_decoder(decoder* device, uint32 width, uint32 height)
{
	return create_component(device);
}


static void
init_decoder(decoder* device)
{
	device->isSetUp = false;
	device->service = NULL;
	device->component = 0;
	device->status = B_OK;
	device->answering = false;
	device->requestContext = 0;
}


static status_t
set_up(decoder* device, bcm2711_h264_setup& setup)
{
	if (device->isSetUp)
		return B_NOT_ALLOWED;
	if (setup.width < 16 || setup.width > BCM2711_H264_MAX_WIDTH
		|| setup.height < 16 || setup.height > BCM2711_H264_MAX_HEIGHT) {
		return B_NOT_SUPPORTED;
	}

	uint32 limit = max_decoders();
	MutexLocker locker(sListLock);
	if (sDecoderCount >= limit)
		return B_BUSY;
	sDecoderCount++;
	locker.Unlock();

	status_t status = start_decoder(device, setup.width, setup.height);
	if (status != B_OK) {
		ERROR("no decoder for %" B_PRIu32 "x%" B_PRIu32 ": %s\n", setup.width,
			setup.height, strerror(status));
		close_decoder(device);
		init_decoder(device);
		return status;
	}

	TRACE("decoder for %" B_PRIu32 "x%" B_PRIu32 "\n", setup.width,
		setup.height);
	device->isSetUp = true;
	return B_OK;
}


//	#pragma mark - device


static status_t
h264_open(const char* name, uint32 flags, void** _cookie)
{
	decoder* device = new(std::nothrow) decoder;
	if (device == NULL)
		return B_NO_MEMORY;

	mutex_init(&device->userLock, "bcm2711 h264 user");
	mutex_init(&device->lock, "bcm2711 h264");
	device->condition.Init(device, "bcm2711 h264");
	init_decoder(device);
	*_cookie = device;
	return B_OK;
}


static status_t
h264_close(void* cookie)
{
	// somebody may still wait
	decoder* device = (decoder*)cookie;
	MutexLocker _(device->lock);
	if (device->status == B_OK)
		device->status = B_FILE_ERROR;
	device->condition.NotifyAll();
	return B_OK;
}


static status_t
h264_free(void* cookie)
{
	decoder* device = (decoder*)cookie;
	mutex_lock(&device->userLock);
	if (device->isSetUp)
		close_decoder(device);
	mutex_unlock(&device->userLock);
	mutex_destroy(&device->lock);
	mutex_destroy(&device->userLock);
	delete device;
	return B_OK;
}


static status_t
h264_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	decoder* device = (decoder*)cookie;
	MutexLocker _(device->userLock);

	if (op == BCM2711_H264_SETUP) {
		bcm2711_h264_setup setup;
		if (!is_user_address_range(buffer, sizeof(setup))
			|| user_memcpy(&setup, buffer, sizeof(setup)) != B_OK) {
			return B_BAD_ADDRESS;
		}
		status_t status = set_up(device, setup);
		return status == B_OK
			? user_memcpy(buffer, &setup, sizeof(setup)) : status;
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
h264_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
h264_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static device_hooks sHooks = {
	h264_open,
	h264_close,
	h264_free,
	h264_control,
	h264_read,
	h264_write
};


status_t
init_hardware()
{
	return B_OK;
}


/*!	Touches no hardware: bcm2711_vchiq only loads where ACPI describes the
	doorbell, and starts the channel with the first BCM2711_H264_SETUP.
*/
status_t
init_driver()
{
	status_t status = get_module(BCM2711_MAILBOX_MODULE_NAME,
		(module_info**)&sMailbox);
	if (status != B_OK)
		return status;
	status = get_module(BCM2711_VCHIQ_MODULE_NAME, (module_info**)&sVchiq);
	if (status != B_OK)
		put_module(BCM2711_MAILBOX_MODULE_NAME);
	return status;
}


void
uninit_driver()
{
	put_module(BCM2711_VCHIQ_MODULE_NAME);
	put_module(BCM2711_MAILBOX_MODULE_NAME);
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	return &sHooks;
}
