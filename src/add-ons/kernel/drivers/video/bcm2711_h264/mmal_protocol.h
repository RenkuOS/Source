/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef MMAL_PROTOCOL_H
#define MMAL_PROTOCOL_H


/*!	The messages of the VideoCore firmware's "mmal" service (multimedia
	components, here the H.264 decoder), and the checks of what the firmware
	sends. No kernel calls, so that a host test can run them.

	The firmware is a 32 bit program: pointers in its structures are 32 bit
	words, and only zero is ever put into them here. Names and layout follow
	Broadcom's headers (raspberrypi/userland, interface/mmal/vc/mmal_vc_msgs.h
	and others, BSD-3-Clause; only the facts are used here).
*/


#include <stddef.h>
#include <string.h>


#define MMAL_FOURCC(a, b, c, d) \
	((uint32)(a) | ((uint32)(b) << 8) | ((uint32)(c) << 16) \
		| ((uint32)(d) << 24))

#define MMAL_MAGIC					MMAL_FOURCC('m', 'm', 'a', 'l')
#define MMAL_SERVICE_VERSION		16
#define MMAL_SERVICE_VERSION_MIN	15
	// the first with MMAL_MSG_PORT_FLUSH

#define MMAL_ENCODING_H264			MMAL_FOURCC('H', '2', '6', '4')
#define MMAL_ENCODING_I420			MMAL_FOURCC('I', '4', '2', '0')

#define MMAL_EVENT_ERROR			MMAL_FOURCC('E', 'R', 'R', 'O')
#define MMAL_EVENT_FORMAT_CHANGED	MMAL_FOURCC('E', 'F', 'C', 'H')

#define MMAL_TIME_UNKNOWN			((int64)((uint64)1 << 63))

enum {
	MMAL_MSG_COMPONENT_CREATE		= 4,
	MMAL_MSG_COMPONENT_DESTROY		= 5,
	MMAL_MSG_COMPONENT_ENABLE		= 6,
	MMAL_MSG_COMPONENT_DISABLE		= 7,
	MMAL_MSG_PORT_INFO_GET			= 8,
	MMAL_MSG_PORT_INFO_SET			= 9,
	MMAL_MSG_PORT_ACTION			= 10,
	MMAL_MSG_BUFFER_FROM_HOST		= 11,
	MMAL_MSG_BUFFER_TO_HOST			= 12,
	MMAL_MSG_PORT_PARAMETER_SET		= 14,
	MMAL_MSG_EVENT_TO_HOST			= 16,
	// These two come with a bulk transfer of MMAL_DUMMY_SIZE bytes that mean
	// nothing: it keeps them behind the data sent before.
	MMAL_MSG_BUFFER_FROM_HOST_EMPTY	= 24,
	MMAL_MSG_PORT_FLUSH				= 25
};

#define MMAL_DUMMY_SIZE				8

enum {
	MMAL_PORT_ACTION_ENABLE			= 1,
	MMAL_PORT_ACTION_DISABLE		= 2,
	MMAL_PORT_ACTION_FLUSH			= 3
};

enum {
	MMAL_PORT_TYPE_CONTROL			= 1,
	MMAL_PORT_TYPE_INPUT			= 2,
	MMAL_PORT_TYPE_OUTPUT			= 3
};

#define MMAL_ES_TYPE_VIDEO				3
#define MMAL_ES_FORMAT_FLAG_FRAMED		0x1

#define MMAL_BUFFER_FLAG_EOS			0x1
#define MMAL_BUFFER_FLAG_FRAME_START	0x2
#define MMAL_BUFFER_FLAG_FRAME_END		0x4

#define MMAL_PARAMETER_VIDEO_INTERPOLATE_TIMESTAMPS		0x2002f


struct mmal_header {
	uint32	magic;
	uint32	type;
	uint32	control_service;
	uint32	context;
		// comes back with the answer
	uint32	status;
	uint32	padding;
};

struct mmal_port {
	uint32	priv;
	uint32	name;
	uint32	type;
	uint16	index;
	uint16	index_all;
	uint32	is_enabled;
	uint32	format;
	uint32	buffer_num_min;
	uint32	buffer_size_min;
	uint32	buffer_alignment_min;
	uint32	buffer_num_recommended;
	uint32	buffer_size_recommended;
	uint32	buffer_num;
	uint32	buffer_size;
	uint32	component;
	uint32	userdata;
	uint32	capabilities;
};

struct mmal_es_format {
	uint32	type;
	uint32	encoding;
	uint32	encoding_variant;
	uint32	es;
	uint32	bitrate;
	uint32	flags;
	uint32	extradata_size;
	uint32	extradata;
};

struct mmal_video_format {
	uint32	width;
	uint32	height;
	int32	crop_x;
	int32	crop_y;
	int32	crop_width;
	int32	crop_height;
	int32	frame_rate_numerator;
	int32	frame_rate_denominator;
	int32	aspect_numerator;
	int32	aspect_denominator;
	uint32	color_space;
};

struct mmal_format {
	mmal_port			port;
	mmal_es_format		format;
	mmal_video_format	video;
	uint8				extradata[128];
};

struct mmal_component_create {
	uint32	client_component;
	char	name[128];
	uint32	pid;
};

struct mmal_component_create_reply {
	uint32	status;
	uint32	component_handle;
	uint32	input_num;
	uint32	output_num;
	uint32	clock_num;
};

struct mmal_port_info_get {
	uint32	component_handle;
	uint32	port_type;
	uint32	index;
};

struct mmal_port_info_set {
	uint32		component_handle;
	uint32		port_type;
	uint32		index;
	mmal_format	info;
};

// the answer to both
struct mmal_port_info_reply {
	uint32		status;
	uint32		component_handle;
	uint32		port_type;
	uint32		index;
	int32		found;
	uint32		port_handle;
	mmal_format	info;
};

struct mmal_port_action {
	uint32		component_handle;
	uint32		port_handle;
	uint32		action;
	mmal_port	port;
};

struct mmal_port_parameter_set {
	uint32	component_handle;
	uint32	port_handle;
	uint32	id;
	uint32	size;
		// of the value, plus 8 for id and size
	uint32	value;
};

struct mmal_driver_buffer {
	uint32	magic;
	uint32	component_handle;
	uint32	port_handle;
	uint32	client_context;
};

struct mmal_buffer {
	mmal_driver_buffer	driver;
	mmal_driver_buffer	reference;
	uint32	next;
	uint32	priv;
	uint32	command;
	uint32	data;
	uint32	alloc_size;
	uint32	length;
	uint32	offset;
	uint32	flags;
	int64	pts;
	int64	dts;
	uint32	type;
	uint32	user_data;
	uint32	video[10];
	int32	is_zero_copy;
	int32	has_reference;
	uint32	payload_in_message;
	uint8	short_data[128];
};

struct mmal_event {
	uint32	client_component;
	uint32	port_type;
	uint32	port_num;
	uint32	command;
	uint32	length;
	uint8	data[256];
	uint32	delayed_buffer;
};

// the data of MMAL_EVENT_FORMAT_CHANGED
struct mmal_event_format_changed {
	uint32	buffer_size_min;
	uint32	buffer_num_min;
	uint32	buffer_size_recommended;
	uint32	buffer_num_recommended;
	uint32	format_pointer;
	mmal_es_format		format;
	mmal_video_format	video;
};

struct mmal_message {
	mmal_header	header;
	union {
		uint32						handle_or_status;
			// the component of a request, the status of an answer
		mmal_component_create		create;
		mmal_component_create_reply	create_reply;
		mmal_port_info_get			port_info_get;
		mmal_port_info_set			port_info_set;
		mmal_port_info_reply		port_info_reply;
		mmal_port_action			port_action;
		mmal_port_parameter_set		parameter_set;
		mmal_buffer					buffer;
		mmal_event					event;
		uint8						space[488];
	};
};

// as the 32 bit compiler lays out Broadcom's structures
static_assert(sizeof(mmal_header) == 24, "firmware layout");
static_assert(sizeof(mmal_port) == 64, "firmware layout");
static_assert(sizeof(mmal_es_format) == 32, "firmware layout");
static_assert(sizeof(mmal_video_format) == 44, "firmware layout");
static_assert(sizeof(mmal_component_create) == 136, "firmware layout");
static_assert(sizeof(mmal_component_create_reply) == 20, "firmware layout");
static_assert(sizeof(mmal_port_info_set) == 280, "firmware layout");
static_assert(sizeof(mmal_port_info_reply) == 292, "firmware layout");
static_assert(offsetof(mmal_port_info_reply, info) == 24, "firmware layout");
static_assert(sizeof(mmal_port_action) == 76, "firmware layout");
static_assert(sizeof(mmal_buffer) == 272, "firmware layout");
static_assert(offsetof(mmal_buffer, next) == 32, "firmware layout");
static_assert(offsetof(mmal_buffer, pts) == 64, "firmware layout");
static_assert(offsetof(mmal_buffer, is_zero_copy) == 128, "firmware layout");
static_assert(offsetof(mmal_buffer, short_data) == 140, "firmware layout");
static_assert(sizeof(mmal_event) == 280, "firmware layout");
static_assert(offsetof(mmal_event, data) == 20, "firmware layout");
static_assert(sizeof(mmal_message) == 512, "firmware layout");


//	#pragma mark - what the firmware sends


// What we call our buffers in the messages: the port in the high half, the
// index in the low half.
#define MMAL_CONTEXT_INPUT			0x10000
#define MMAL_CONTEXT_OUTPUT			0x20000

enum mmal_incoming_type {
	MMAL_INCOMING_BROKEN,
		// the firmware cannot have meant this
	MMAL_INCOMING_IGNORED,
	MMAL_INCOMING_REPLY,
	MMAL_INCOMING_INPUT_RETURNED,
	MMAL_INCOMING_OUTPUT,
		// a picture, or a buffer given back (length 0)
	MMAL_INCOMING_FORMAT_CHANGED,
	MMAL_INCOMING_ERROR
};

struct mmal_incoming {
	uint32	context;
	uint32	status;
	uint32	index;
		// of the buffer
	uint32	length;
	uint32	transfer_size;
		// of the bulk transfer the firmware waits with, or 0
	bool	end_of_stream;
	int64	time;
	mmal_event_format_changed format;
};


/*!	Checks a message of the firmware of \a size bytes. \a message is a copy,
	as the firmware could still change its own, with zeros after the end.
	\a inputCount and \a outputCount are the numbers of our buffers,
	\a outputSize the size of an output buffer.
*/
static inline mmal_incoming_type
mmal_parse(const mmal_message& message, size_t size, uint32 inputCount,
	uint32 outputCount, uint32 outputSize, mmal_incoming* incoming)
{
	memset(incoming, 0, sizeof(*incoming));
	if (size < sizeof(mmal_header) || size > sizeof(mmal_message)
		|| message.header.magic != MMAL_MAGIC) {
		return MMAL_INCOMING_BROKEN;
	}
	size -= sizeof(mmal_header);

	switch (message.header.type) {
		case MMAL_MSG_BUFFER_TO_HOST:
		{
			const mmal_buffer& buffer = message.buffer;
			if (size < offsetof(mmal_buffer, short_data))
				return MMAL_INCOMING_BROKEN;

			incoming->index = buffer.driver.client_context & 0xffff;
			incoming->time = buffer.pts;
			uint32 port = buffer.driver.client_context & ~(uint32)0xffff;
			if (port == MMAL_CONTEXT_INPUT && incoming->index < inputCount)
				return MMAL_INCOMING_INPUT_RETURNED;
			if (port != MMAL_CONTEXT_OUTPUT || incoming->index >= outputCount
				|| buffer.length > outputSize || buffer.is_zero_copy != 0
				// no picture is that small
				|| (buffer.length > 0 && buffer.payload_in_message > 0)) {
				return MMAL_INCOMING_BROKEN;
			}

			incoming->length = buffer.length;
			incoming->end_of_stream
				= (buffer.flags & MMAL_BUFFER_FLAG_EOS) != 0;
			if (buffer.length > 0)
				incoming->transfer_size = (buffer.length + 3) & ~(uint32)3;
			else if (incoming->end_of_stream && buffer.payload_in_message == 0)
				incoming->transfer_size = MMAL_DUMMY_SIZE;
			return MMAL_INCOMING_OUTPUT;
		}

		case MMAL_MSG_EVENT_TO_HOST:
		{
			const mmal_event& event = message.event;
			if (size < offsetof(mmal_event, data)
				// a longer one comes with a transfer we don't expect
				|| event.length > sizeof(event.data)
				|| event.length > size - offsetof(mmal_event, data)) {
				return MMAL_INCOMING_BROKEN;
			}
			if (event.command == MMAL_EVENT_FORMAT_CHANGED) {
				if (event.length < sizeof(incoming->format))
					return MMAL_INCOMING_BROKEN;
				memcpy(&incoming->format, event.data,
					sizeof(incoming->format));
				return MMAL_INCOMING_FORMAT_CHANGED;
			}
			if (event.command == MMAL_EVENT_ERROR) {
				if (event.length >= sizeof(uint32))
					memcpy(&incoming->status, event.data, sizeof(uint32));
				return MMAL_INCOMING_ERROR;
			}
			return MMAL_INCOMING_IGNORED;
		}

		default:
			if (size < sizeof(uint32))
				return MMAL_INCOMING_BROKEN;
			incoming->context = message.header.context;
			incoming->status = message.handle_or_status;
			return MMAL_INCOMING_REPLY;
	}
}


/*!	Whether I420 pictures of \a video fit into buffers of \a bufferSize bytes
	and the visible part lies inside them. Without one, all is visible.
*/
static inline bool
mmal_check_picture(mmal_video_format* video, uint32 bufferSize)
{
	if (video->crop_width == 0 && video->crop_height == 0) {
		video->crop_x = 0;
		video->crop_y = 0;
		video->crop_width = video->width;
		video->crop_height = video->height;
	}
	return video->width > 0 && video->width <= 4096 && video->width % 2 == 0
		&& video->height > 0 && video->height <= 4096
		&& video->height % 2 == 0
		&& video->width * video->height / 2 * 3 <= bufferSize
		&& video->crop_x >= 0 && video->crop_y >= 0
		&& video->crop_width > 0 && video->crop_height > 0
		&& video->crop_x <= 4096 && video->crop_width <= 4096
		&& video->crop_y <= 4096 && video->crop_height <= 4096
		&& (uint32)(video->crop_x + video->crop_width) <= video->width
		&& (uint32)(video->crop_y + video->crop_height) <= video->height;
}


#endif	// MMAL_PROTOCOL_H
