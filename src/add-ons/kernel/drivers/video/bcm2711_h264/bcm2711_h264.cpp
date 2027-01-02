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
	sListLock guards the list of the decoders in use. It is taken with a
	userLock held; the other way round only by trying (see take_idle_decoder()).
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
#include <util/DoublyLinkedList.h>

#include "mmal_protocol.h"


#define ERROR(x...)	dprintf("bcm2711_h264: " x)
//#define TRACE_H264
#ifdef TRACE_H264
#	define TRACE(x...)	dprintf("bcm2711_h264: " x)
#else
#	define TRACE(x...)	do {} while (false)
#endif


static const uint32 kTagGetVideoCoreMemory = 0x00010006;

// As many transfers as bcm2711_vchiq takes in one direction.
static const uint32 kInputBuffers = 4;
static const uint32 kOutputBuffers = 4;
// The firmware says that an input buffer is free a little before it is.
static const uint32 kInputSpare = 4;
static const uint32 kMaxInputSize = 1024 * 1024;

static const bigtime_t kReplyTimeout = 3000000;
static const bigtime_t kReturnTimeout = 1000000;

// A player calls for every picture: one that has not for this long is paused,
// at its end, or forgotten.
static const bigtime_t kIdleTime = 500000;

enum {
	OUTPUT_OURS,
	OUTPUT_SENT,
		// the firmware has it, empty
	OUTPUT_RECEIVING,
		// a picture is being copied into it
	OUTPUT_READY
};

struct input_buffer {
	vchiq_bulk_buffer*	bulk;
	uint8*				data;
	bool				decoding;
		// the firmware has not returned it
	bool				sending;
		// its bulk transfer is not done
};

struct output_buffer {
	vchiq_bulk_buffer*	bulk;
	uint8*				data;
	int32				state;
	uint32				length;
	bool				endOfStream;
	int64				time;
};

struct port {
	uint32				type;
	uint32				handle;
	bool				enabled;
	mmal_format			info;
};

struct decoder : DoublyLinkedListLinkImpl<decoder> {
	mutex				userLock;
	bool				isSetUp;
		// it is in sDecoders
	bool				taken;
		// it was, until another program needed the firmware's decoder
	bigtime_t			lastUse;
	vchiq_service*		service;
	uint32				component;
	port				control;
	port				input;
	port				output;
	uint32				inputSize;
	vchiq_bulk_buffer*	dummy;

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
	input_buffer		inputs[kInputBuffers];
	output_buffer		outputs[kOutputBuffers];
	uint32				outputSize;
	uint32				ready[kOutputBuffers];
		// the pictures, oldest first
	uint32				readyCount;
	bool				formatChanged;
	mmal_event_format_changed newFormat;
	bool				ending;
		// the end of the stream was sent
	bool				ended;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { "video/bcm2711_h264/0", NULL };

static bcm2711_mailbox_module_info* sMailbox;
static bcm2711_vchiq_module_info* sVchiq;

static mutex sListLock = MUTEX_INITIALIZER("bcm2711 h264 decoders");
static DoublyLinkedList<decoder> sDecoders;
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
handle_output(decoder* device, const mmal_incoming& incoming)
{
	output_buffer& output = device->outputs[incoming.index];
	if (output.state != OUTPUT_SENT) {
		fail(device, "the firmware returned a buffer it did not have",
			incoming.index);
		return;
	}

	output.length = incoming.length;
	output.endOfStream = incoming.end_of_stream;
	output.time = incoming.time;
	output.state = OUTPUT_OURS;
	if (incoming.transfer_size == 0) {
		device->ended |= incoming.end_of_stream;
		return;
	}

	status_t status = sVchiq->queue_bulk(device->service, output.bulk,
		incoming.transfer_size, true);
	if (status != B_OK) {
		fail(device, "cannot receive a picture", status);
		return;
	}
	output.state = OUTPUT_RECEIVING;
}


static void
handle_message(decoder* device, const void* data, size_t size)
{
	mmal_message message;
	memset(&message, 0, sizeof(message));
	memcpy(&message, data, min_c(size, sizeof(message)));

	mmal_incoming incoming;
	switch (mmal_parse(message, size, kInputBuffers, kOutputBuffers,
			device->outputSize, &incoming)) {
		case MMAL_INCOMING_BROKEN:
			fail(device, "a message of the firmware makes no sense",
				message.header.type);
			break;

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

		case MMAL_INCOMING_INPUT_RETURNED:
			device->inputs[incoming.index].decoding = false;
			break;

		case MMAL_INCOMING_OUTPUT:
			handle_output(device, incoming);
			break;

		case MMAL_INCOMING_FORMAT_CHANGED:
			device->newFormat = incoming.format;
			device->formatChanged = true;
			break;

		case MMAL_INCOMING_ERROR:
			fail(device, "the firmware's decoder reports an error",
				incoming.status);
			break;
	}
}


static void
handle_transfer_end(decoder* device, const void* data, bool done)
{
	for (uint32 i = 0; i < kInputBuffers; i++) {
		if (device->inputs[i].data == data)
			device->inputs[i].sending = false;
	}

	for (uint32 i = 0; i < kOutputBuffers; i++) {
		output_buffer& output = device->outputs[i];
		if (output.data != data || output.state != OUTPUT_RECEIVING)
			continue;

		output.state = OUTPUT_OURS;
		if (!done) {
			fail(device, "the firmware gave up sending a picture");
		} else if (output.length > 0) {
			output.state = OUTPUT_READY;
			device->ready[device->readyCount++] = i;
		} else
			device->ended |= output.endOfStream;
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
		case VCHIQ_EVENT_BULK_DONE:
			handle_transfer_end(device, data, true);
			break;
		case VCHIQ_EVENT_BULK_ABORTED:
			handle_transfer_end(device, data, false);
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
	the firmware's answer of at least \a replySize bytes. With \a dummy, a
	bulk transfer keeps it behind the data sent before.
*/
static status_t
request(decoder* device, mmal_message& message, uint32 type, size_t size,
	size_t replySize = sizeof(uint32), bool dummy = false)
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
	if (status == B_OK && dummy) {
		status = sVchiq->queue_bulk(device->service, device->dummy,
			MMAL_DUMMY_SIZE, false);
	}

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


static status_t
get_port(decoder* device, port& port)
{
	mmal_message message = {};
	message.port_info_get.component_handle = device->component;
	message.port_info_get.port_type = port.type;
	status_t status = request(device, message, MMAL_MSG_PORT_INFO_GET,
		sizeof(mmal_port_info_get), sizeof(mmal_port_info_reply));
	if (status == B_OK) {
		port.handle = message.port_info_reply.port_handle;
		port.info = message.port_info_reply.info;
	}
	return status;
}


/*!	Sets the port's format and reads back what the firmware made of it. */
static status_t
set_port(decoder* device, port& port)
{
	mmal_message message = {};
	message.port_info_set.component_handle = device->component;
	message.port_info_set.port_type = port.type;
	message.port_info_set.info = port.info;
	message.port_info_set.info.format.extradata_size = 0;
	status_t status = request(device, message, MMAL_MSG_PORT_INFO_SET,
		sizeof(mmal_port_info_set), sizeof(mmal_port_info_reply));
	return status == B_OK ? get_port(device, port) : status;
}


static status_t
port_action(decoder* device, port& port, uint32 action)
{
	mmal_message message = {};
	message.port_action.component_handle = device->component;
	message.port_action.port_handle = port.handle;
	message.port_action.action = action;
	message.port_action.port = port.info.port;
	status_t status = request(device, message, MMAL_MSG_PORT_ACTION,
		sizeof(mmal_port_action));
	if (status == B_OK && action != MMAL_PORT_ACTION_FLUSH)
		port.enabled = action == MMAL_PORT_ACTION_ENABLE;
	return status;
}


//	#pragma mark - buffers


static void
init_buffer_message(decoder* device, mmal_message& message, uint32 type,
	const port& port, uint32 context)
{
	memset(&message, 0, sizeof(message));
	message.header.magic = MMAL_MAGIC;
	message.header.type = type;
	message.buffer.driver.magic = MMAL_MAGIC;
	message.buffer.driver.component_handle = device->component;
	message.buffer.driver.port_handle = port.handle;
	message.buffer.driver.client_context = context;
	message.buffer.alloc_size = port.info.port.buffer_size;
	message.buffer.pts = MMAL_TIME_UNKNOWN;
	message.buffer.dts = MMAL_TIME_UNKNOWN;
}


/*!	Gives the firmware all output buffers that are ours. */
static status_t
send_outputs(decoder* device)
{
	for (uint32 i = 0; i < kOutputBuffers; i++) {
		MutexLocker locker(device->lock);
		if (device->outputs[i].state != OUTPUT_OURS)
			continue;
		device->outputs[i].state = OUTPUT_SENT;
		locker.Unlock();

		mmal_message message;
		init_buffer_message(device, message, MMAL_MSG_BUFFER_FROM_HOST,
			device->output, MMAL_CONTEXT_OUTPUT | i);
		status_t status = sVchiq->queue_message(device->service, &message,
			sizeof(mmal_header) + sizeof(mmal_buffer));
		if (status != B_OK) {
			locker.Lock();
			device->outputs[i].state = OUTPUT_OURS;
			fail(device, "cannot send an output buffer", status);
			return status;
		}
	}
	return B_OK;
}


/*!	Waits until the firmware has returned all output buffers, and the input
	buffers if \a inputs is set, and drops the pictures in them.
*/
static status_t
take_buffers_back(decoder* device, bool inputs)
{
	bigtime_t deadline = system_time() + kReturnTimeout;
	MutexLocker locker(device->lock);
	while (device->status == B_OK) {
		bool waiting = false;
		for (uint32 i = 0; i < kOutputBuffers; i++) {
			waiting |= device->outputs[i].state == OUTPUT_SENT
				|| device->outputs[i].state == OUTPUT_RECEIVING;
		}
		for (uint32 i = 0; inputs && i < kInputBuffers; i++) {
			waiting |= device->inputs[i].decoding
				|| device->inputs[i].sending;
		}
		if (!waiting) {
			for (uint32 i = 0; i < kOutputBuffers; i++)
				device->outputs[i].state = OUTPUT_OURS;
			device->readyCount = 0;
			return B_OK;
		}
		if (device->condition.Wait(&device->lock, B_ABSOLUTE_TIMEOUT, deadline)
				!= B_OK) {
			fail(device, "the firmware keeps our buffers");
		}
	}
	return device->status;
}


/*!	Makes the output buffers \a size bytes large; all of them are ours. */
static status_t
allocate_outputs(decoder* device, uint32 size)
{
	if (size <= device->outputSize)
		return B_OK;

	for (uint32 i = 0; i < kOutputBuffers; i++) {
		vchiq_bulk_buffer* bulk;
		void* data;
		status_t status = sVchiq->create_bulk_buffer(size, &bulk, &data);
		if (status != B_OK)
			return status;

		MutexLocker locker(device->lock);
		vchiq_bulk_buffer* old = device->outputs[i].bulk;
		device->outputs[i].bulk = bulk;
		device->outputs[i].data = (uint8*)data;
		locker.Unlock();
		if (old != NULL)
			sVchiq->delete_bulk_buffer(old);
	}

	MutexLocker _(device->lock);
	device->outputSize = size;
	return B_OK;
}


/*!	Sets the output port up for the pictures the firmware has announced, or
	at first for what the input port was told.
*/
static status_t
configure_output(decoder* device)
{
	port& output = device->output;

	if (output.enabled) {
		status_t status = port_action(device, output,
			MMAL_PORT_ACTION_DISABLE);
		if (status == B_OK)
			status = take_buffers_back(device, false);
		if (status != B_OK)
			return status;
	}

	MutexLocker locker(device->lock);
	uint32 count = 0;
	uint32 size = 0;
	if (device->formatChanged) {
		device->formatChanged = false;
		const mmal_event_format_changed& format = device->newFormat;
		output.info.format = format.format;
		output.info.video = format.video;
		count = format.buffer_num_min;
		size = max_c(format.buffer_size_min, format.buffer_size_recommended);
	} else {
		output.info.format.type = MMAL_ES_TYPE_VIDEO;
		output.info.video = device->input.info.video;
	}
	locker.Unlock();

	output.info.format.encoding = MMAL_ENCODING_I420;
	output.info.format.encoding_variant = 0;
	status_t status = set_port(device, output);
	if (status != B_OK)
		return status;

	mmal_port& port = output.info.port;
	count = max_c(count, port.buffer_num_min);
	size = max_c(size, max_c(port.buffer_size_min,
		port.buffer_size_recommended));
	if (output.info.format.encoding != MMAL_ENCODING_I420
		|| count > kOutputBuffers
		|| !mmal_check_picture(&output.info.video, size)) {
		ERROR("the firmware wants %" B_PRIu32 " buffers of %" B_PRIu32
			" bytes for %" B_PRIu32 "x%" B_PRIu32 "\n", count, size,
			output.info.video.width, output.info.video.height);
		return B_NOT_SUPPORTED;
	}
	port.buffer_num = kOutputBuffers;
	port.buffer_size = size;

	status = allocate_outputs(device, size);
	if (status == B_OK)
		status = port_action(device, output, MMAL_PORT_ACTION_ENABLE);
	if (status == B_OK)
		status = send_outputs(device);
	return status;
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
		port* ports[] = { &device->output, &device->input, &device->control };
		for (size_t i = 0; i < B_COUNT_OF(ports); i++) {
			if (ports[i]->enabled)
				port_action(device, *ports[i], MMAL_PORT_ACTION_DISABLE);
		}
		component_request(device, MMAL_MSG_COMPONENT_DISABLE);
		lost = component_request(device, MMAL_MSG_COMPONENT_DESTROY) != B_OK;
	}
	if (device->service != NULL) {
		lost |= !device->answering;
		sVchiq->close_service(device->service);
	}

	for (uint32 i = 0; i < kInputBuffers; i++) {
		if (device->inputs[i].bulk != NULL)
			sVchiq->delete_bulk_buffer(device->inputs[i].bulk);
	}
	for (uint32 i = 0; i < kOutputBuffers; i++) {
		if (device->outputs[i].bulk != NULL)
			sVchiq->delete_bulk_buffer(device->outputs[i].bulk);
	}
	if (device->dummy != NULL)
		sVchiq->delete_bulk_buffer(device->dummy);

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

	device->control.type = MMAL_PORT_TYPE_CONTROL;
	device->input.type = MMAL_PORT_TYPE_INPUT;
	device->output.type = MMAL_PORT_TYPE_OUTPUT;
	status = get_port(device, device->control);
	if (status == B_OK)
		status = get_port(device, device->input);
	if (status == B_OK)
		status = get_port(device, device->output);
	return status;
}


static status_t
configure_input(decoder* device, uint32 width, uint32 height)
{
	port& input = device->input;
	memset(&input.info.format, 0, sizeof(input.info.format));
	input.info.format.type = MMAL_ES_TYPE_VIDEO;
	input.info.format.encoding = MMAL_ENCODING_H264;
	input.info.format.flags = MMAL_ES_FORMAT_FLAG_FRAMED;
	memset(&input.info.video, 0, sizeof(input.info.video));
	input.info.video.width = ROUNDUP(width, 32);
	input.info.video.height = ROUNDUP(height, 16);
	input.info.video.crop_width = width;
	input.info.video.crop_height = height;
	input.info.video.frame_rate_denominator = 1;
	input.info.video.aspect_numerator = 1;
	input.info.video.aspect_denominator = 1;
	// for the output, whatever the firmware answers here
	mmal_video_format video = input.info.video;
	status_t status = set_port(device, input);
	if (status != B_OK)
		return status;
	input.info.video = video;

	mmal_port& port = input.info.port;
	port.buffer_num = max_c(port.buffer_num_min, kInputBuffers + kInputSpare);
	port.buffer_size = max_c(port.buffer_size_min,
		port.buffer_size_recommended);
	if (port.buffer_size < 4096 || port.buffer_size > kMaxInputSize)
		return B_NOT_SUPPORTED;
	device->inputSize = port.buffer_size;

	void* data;
	for (uint32 i = 0; i < kInputBuffers && status == B_OK; i++) {
		status = sVchiq->create_bulk_buffer(ROUNDUP(device->inputSize, 4),
			&device->inputs[i].bulk, &data);
		if (status == B_OK)
			device->inputs[i].data = (uint8*)data;
	}
	if (status == B_OK) {
		status = sVchiq->create_bulk_buffer(MMAL_DUMMY_SIZE, &device->dummy,
			&data);
	}
	return status;
}


static status_t
start_decoder(decoder* device, uint32 width, uint32 height)
{
	status_t status = create_component(device);
	if (status == B_OK)
		status = configure_input(device, width, height);
	if (status != B_OK)
		return status;

	// time stamps as they went in, or none
	mmal_message message = {};
	message.parameter_set.component_handle = device->component;
	message.parameter_set.port_handle = device->output.handle;
	message.parameter_set.id = MMAL_PARAMETER_VIDEO_INTERPOLATE_TIMESTAMPS;
	message.parameter_set.size = 3 * sizeof(uint32);
	status = request(device, message, MMAL_MSG_PORT_PARAMETER_SET,
		sizeof(mmal_port_parameter_set));
	if (status == B_NOT_SUPPORTED)
		status = B_OK;

	if (status == B_OK)
		status = port_action(device, device->control, MMAL_PORT_ACTION_ENABLE);
	if (status == B_OK)
		status = port_action(device, device->input, MMAL_PORT_ACTION_ENABLE);
	if (status == B_OK)
		status = configure_output(device);
	if (status == B_OK)
		status = component_request(device, MMAL_MSG_COMPONENT_ENABLE);
	return status;
}


static void
init_decoder(decoder* device)
{
	device->isSetUp = false;
	device->taken = false;
	device->service = NULL;
	device->component = 0;
	memset(&device->control, 0, sizeof(port));
	memset(&device->input, 0, sizeof(port));
	memset(&device->output, 0, sizeof(port));
	device->dummy = NULL;
	device->status = B_OK;
	device->answering = false;
	device->requestContext = 0;
	memset(device->inputs, 0, sizeof(device->inputs));
	memset(device->outputs, 0, sizeof(device->outputs));
	device->outputSize = 0;
	device->readyCount = 0;
	device->formatChanged = false;
	device->ending = false;
	device->ended = false;
}


/*!	Takes the firmware's decoder from the descriptor that has not used it for
	the longest time, if that is at least kIdleTime, or that never used it.
	Its next call fails, and its owner goes on in software.
*/
static bool
take_idle_decoder()
{
	MutexLocker locker(sListLock);
	decoder* idle = NULL;
	DoublyLinkedList<decoder>::Iterator iterator = sDecoders.GetIterator();
	while (decoder* device = iterator.Next()) {
		// the lock is held during a call: that one is not idle
		if (mutex_trylock(&device->userLock) != B_OK)
			continue;
		if (device->lastUse <= system_time() - kIdleTime
			&& (idle == NULL || device->lastUse < idle->lastUse)) {
			if (idle != NULL)
				mutex_unlock(&idle->userLock);
			idle = device;
		} else
			mutex_unlock(&device->userLock);
	}
	if (idle == NULL)
		return false;
	sDecoders.Remove(idle);
	locker.Unlock();

	// its userLock keeps h264_free() away
	close_decoder(idle);
	init_decoder(idle);
	idle->taken = true;

	// h264_free() takes sListLock, too, before it destroys the lock
	locker.Lock();
	mutex_unlock(&idle->userLock);
	return true;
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
	while (sDecoderCount >= limit) {
		locker.Unlock();
		if (!take_idle_decoder())
			return B_BUSY;
		locker.Lock();
	}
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
	setup.input_size = device->inputSize;
	device->isSetUp = true;
	device->taken = false;
	device->lastUse = 0;
	locker.Lock();
	sDecoders.Add(device);
	return B_OK;
}


//	#pragma mark - decoding


/*!	One round of waiting for the firmware, with the lock held: sets the
	output up again if it announced other pictures and those before are
	fetched, and waits for a change otherwise.
*/
static status_t
wait_for_change(decoder* device, MutexLocker& locker, bigtime_t deadline)
{
	bool receiving = false;
	for (uint32 i = 0; i < kOutputBuffers; i++)
		receiving |= device->outputs[i].state == OUTPUT_RECEIVING;

	if (device->formatChanged && device->readyCount == 0 && !receiving) {
		locker.Unlock();
		status_t status = configure_output(device);
		locker.Lock();
		if (status != B_OK)
			fail(device, "cannot set up the output", status);
		return device->status;
	}

	return device->condition.Wait(&device->lock,
		B_CAN_INTERRUPT | B_ABSOLUTE_TIMEOUT, deadline);
}


static status_t
send_input(decoder* device, const bcm2711_h264_input& input)
{
	bool end = (input.flags & BCM2711_H264_END_OF_STREAM) != 0;
	if (end ? input.size != 0
			: input.size == 0 || input.size > device->inputSize
				|| !is_user_address_range(input.data, input.size)) {
		return B_BAD_VALUE;
	}

	bigtime_t deadline = system_time() + input.timeout;
	MutexLocker locker(device->lock);
	uint32 index;
	while (true) {
		if (device->status != B_OK)
			return device->status;
		if (device->ending)
			return B_NOT_ALLOWED;

		for (index = 0; index < kInputBuffers; index++) {
			if (!device->inputs[index].decoding
				&& !device->inputs[index].sending) {
				break;
			}
		}
		if (index < kInputBuffers)
			break;
		if (device->readyCount > 0)
			return B_WOULD_BLOCK;

		status_t status = wait_for_change(device, locker, deadline);
		if (status != B_OK)
			return status;
	}
	locker.Unlock();

	// free, and only we send: nobody else touches it
	input_buffer& buffer = device->inputs[index];
	uint32 transferSize = MMAL_DUMMY_SIZE;
	if (!end) {
		if (user_memcpy(buffer.data, input.data, input.size) != B_OK)
			return B_BAD_ADDRESS;
		// the firmware cancels transfers of other sizes
		transferSize = ROUNDUP(input.size, 4);
		memset(buffer.data + input.size, 0, transferSize - input.size);
	}

	mmal_message message;
	init_buffer_message(device, message,
		end ? MMAL_MSG_BUFFER_FROM_HOST_EMPTY : MMAL_MSG_BUFFER_FROM_HOST,
		device->input, MMAL_CONTEXT_INPUT | index);
	message.buffer.length = input.size;
	message.buffer.pts = end ? MMAL_TIME_UNKNOWN : input.time;
	if (end)
		message.buffer.flags |= MMAL_BUFFER_FLAG_EOS;
	if ((input.flags & BCM2711_H264_UNIT_START) != 0)
		message.buffer.flags |= MMAL_BUFFER_FLAG_FRAME_START;
	if ((input.flags & BCM2711_H264_UNIT_END) != 0)
		message.buffer.flags |= MMAL_BUFFER_FLAG_FRAME_END;

	locker.Lock();
	buffer.decoding = true;
	buffer.sending = true;
	device->ending = end;
	locker.Unlock();

	status_t status = sVchiq->queue_message(device->service, &message,
		sizeof(mmal_header) + sizeof(mmal_buffer));
	if (status == B_OK) {
		status = sVchiq->queue_bulk(device->service, buffer.bulk, transferSize,
			false);
	}
	if (status != B_OK) {
		locker.Lock();
		fail(device, "cannot send the stream", status);
	}
	return status;
}


static status_t
get_frame(decoder* device, bcm2711_h264_frame& frame)
{
	bigtime_t deadline = system_time() + frame.timeout;
	MutexLocker locker(device->lock);
	while (device->readyCount == 0) {
		if (device->status != B_OK)
			return device->status;
		if (device->ended)
			return B_LAST_BUFFER_ERROR;

		bool working = device->ending || device->formatChanged;
		for (uint32 i = 0; i < kInputBuffers; i++)
			working |= device->inputs[i].decoding;
		for (uint32 i = 0; i < kOutputBuffers; i++)
			working |= device->outputs[i].state == OUTPUT_RECEIVING;
		if (!working)
			return B_WOULD_BLOCK;

		status_t status = wait_for_change(device, locker, deadline);
		if (status != B_OK)
			return status;
	}
	// ready: the hook leaves it alone
	output_buffer& output = device->outputs[device->ready[0]];
	locker.Unlock();

	// what comes later has another format only after a configure_output(),
	// which waits for this picture to be fetched
	const mmal_video_format& video = device->output.info.video;
	uint32 size = frame.size;
	frame.size = video.width * video.height / 2 * 3;
	frame.stride = video.width;
	frame.slice_height = video.height;
	frame.x = video.crop_x;
	frame.y = video.crop_y;
	frame.width = video.crop_width;
	frame.height = video.crop_height;
	frame.time = output.time;
	if (size < frame.size)
		return B_BUFFER_OVERFLOW;
	if (!is_user_address_range(frame.data, frame.size)
		|| user_memcpy(frame.data, output.data, frame.size) != B_OK) {
		return B_BAD_ADDRESS;
	}

	locker.Lock();
	device->ended |= output.endOfStream;
	output.state = OUTPUT_OURS;
	device->readyCount--;
	memmove(&device->ready[0], &device->ready[1],
		device->readyCount * sizeof(device->ready[0]));
	locker.Unlock();

	// An error here ends the decoder, but this picture is fine.
	send_outputs(device);
	return B_OK;
}


static status_t
flush(decoder* device)
{
	// The input first, behind all the data sent before. Its transfers have
	// to be done, or there is no room for another one.
	bigtime_t deadline = system_time() + kReturnTimeout;
	MutexLocker locker(device->lock);
	for (uint32 i = 0; i < kInputBuffers; i++) {
		while (device->status == B_OK && device->inputs[i].sending) {
			if (device->condition.Wait(&device->lock, B_ABSOLUTE_TIMEOUT,
					deadline) != B_OK) {
				fail(device, "the firmware does not take the stream");
			}
		}
	}
	if (device->status != B_OK)
		return device->status;
	locker.Unlock();

	mmal_message message;
	init_buffer_message(device, message, MMAL_MSG_PORT_FLUSH, device->input, 0);
	status_t status = request(device, message, MMAL_MSG_PORT_FLUSH,
		sizeof(mmal_buffer), sizeof(uint32), true);
	if (status == B_OK)
		status = port_action(device, device->output, MMAL_PORT_ACTION_FLUSH);
	if (status == B_OK)
		status = take_buffers_back(device, true);
	if (status == B_OK) {
		locker.Lock();
		device->ending = false;
		device->ended = false;
		locker.Unlock();
		status = send_outputs(device);
	}
	if (status != B_OK) {
		locker.Lock();
		fail(device, "cannot flush", status);
	}
	return status;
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
	if (device->isSetUp) {
		MutexLocker locker(sListLock);
		sDecoders.Remove(device);
		locker.Unlock();
		close_decoder(device);
	}
	mutex_unlock(&device->userLock);

	// take_idle_decoder() may still be about to leave mutex_unlock()
	mutex_lock(&sListLock);
	mutex_unlock(&sListLock);
	mutex_destroy(&device->lock);
	mutex_destroy(&device->userLock);
	delete device;
	return B_OK;
}


static status_t
use_decoder(decoder* device, uint32 op, void* buffer)
{
	if (op == BCM2711_H264_FLUSH)
		return flush(device);

	if (op == BCM2711_H264_SEND) {
		bcm2711_h264_input input;
		if (!is_user_address_range(buffer, sizeof(input))
			|| user_memcpy(&input, buffer, sizeof(input)) != B_OK) {
			return B_BAD_ADDRESS;
		}
		if (input.timeout < 0 || input.timeout > BCM2711_H264_MAX_TIMEOUT)
			return B_BAD_VALUE;
		return send_input(device, input);
	}

	bcm2711_h264_frame frame;
	if (!is_user_address_range(buffer, sizeof(frame))
		|| user_memcpy(&frame, buffer, sizeof(frame)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	if (frame.timeout < 0 || frame.timeout > BCM2711_H264_MAX_TIMEOUT)
		return B_BAD_VALUE;
	status_t status = get_frame(device, frame);
	if ((status == B_OK || status == B_BUFFER_OVERFLOW)
		&& user_memcpy(buffer, &frame, sizeof(frame)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	return status;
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

	if (op < BCM2711_H264_SEND || op > BCM2711_H264_FLUSH)
		return B_DEV_INVALID_IOCTL;
	if (!device->isSetUp)
		return device->taken ? B_CANCELED : B_NO_INIT;

	status_t status = use_decoder(device, op, buffer);
	device->lastUse = system_time();
	return status;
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
