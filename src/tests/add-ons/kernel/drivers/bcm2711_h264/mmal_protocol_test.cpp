/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the checks the bcm2711_h264 driver makes of the firmware's messages
	(mmal_protocol.h): each kind of message, every length it can be cut to,
	values the firmware could not mean, and random changes.

	Builds for RenkuOS (jam mmal_protocol_test) and on any host:
	  c++ -std=c++17 -g -fsanitize=address,undefined \
	      -I<tree>/src/add-ons/kernel/drivers/video/bcm2711_h264 \
	      mmal_protocol_test.cpp -o mmal_protocol_test && ./mmal_protocol_test
*/


#include <stdio.h>

#ifndef __HAIKU__
// what the header under test uses of SupportDefs.h
typedef unsigned char uint8;
typedef unsigned short uint16;
typedef int int32;
typedef unsigned int uint32;
typedef long long int64;
typedef unsigned long long uint64;
#else
#	include <SupportDefs.h>
#endif

#include "mmal_protocol.h"


static int sFailures = 0;
static int sChecks = 0;

#define CHECK(condition) \
	do { \
		sChecks++; \
		if (!(condition)) { \
			sFailures++; \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, \
				#condition); \
		} \
	} while (false)


/*!	The sizes are checked when this is compiled. This is where the parts of a
	message begin, counted by hand from Broadcom's headers.
*/
static void
test_layout()
{
	CHECK(offsetof(mmal_message, header.context) == 12);
	CHECK(offsetof(mmal_message, handle_or_status) == 24);
	CHECK(offsetof(mmal_message, port_info_set.info.format) == 100);
	CHECK(offsetof(mmal_message, port_info_reply.info.video) == 144);
	CHECK(offsetof(mmal_message, port_action.port) == 36);
	CHECK(offsetof(mmal_message, buffer.length) == 76);
	CHECK(offsetof(mmal_message, buffer.pts) == 88);
	CHECK(offsetof(mmal_message, buffer.payload_in_message) == 160);
	CHECK(offsetof(mmal_message, event.command) == 36);
	CHECK(offsetof(mmal_event_format_changed, video) == 52);
}


static const uint32 kInputs = 4;
static const uint32 kOutputs = 3;
static const uint32 kOutputSize = 3133440;

static mmal_message sMessage;
static mmal_incoming sIncoming;


static mmal_message&
start(uint32 type)
{
	memset(&sMessage, 0, sizeof(sMessage));
	sMessage.header.magic = MMAL_MAGIC;
	sMessage.header.type = type;
	return sMessage;
}


static mmal_incoming_type
parse(size_t size)
{
	return mmal_parse(sMessage, size, kInputs, kOutputs, kOutputSize,
		&sIncoming);
}


static void
test_buffers()
{
	const size_t size = sizeof(mmal_header) + sizeof(mmal_buffer);
	mmal_buffer& buffer = start(MMAL_MSG_BUFFER_TO_HOST).buffer;
	buffer.driver.client_context = MMAL_CONTEXT_OUTPUT | 2;
	buffer.length = kOutputSize;
	buffer.pts = -5;
	CHECK(parse(size) == MMAL_INCOMING_OUTPUT);
	CHECK(sIncoming.index == 2 && sIncoming.length == kOutputSize);
	CHECK(sIncoming.transfer_size == kOutputSize && sIncoming.time == -5);
	CHECK(!sIncoming.end_of_stream);

	// the transfer is a multiple of four bytes
	buffer.length = 1001;
	CHECK(parse(size) == MMAL_INCOMING_OUTPUT);
	CHECK(sIncoming.length == 1001 && sIncoming.transfer_size == 1004);

	// larger than our buffer, also where rounding up would wrap to 0
	buffer.length = kOutputSize + 1;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);
	buffer.length = 0xfffffffe;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);

	// given back empty, and the end of the stream with its dummy transfer
	buffer.length = 0;
	CHECK(parse(size) == MMAL_INCOMING_OUTPUT);
	CHECK(sIncoming.transfer_size == 0);
	buffer.flags = MMAL_BUFFER_FLAG_EOS;
	CHECK(parse(size) == MMAL_INCOMING_OUTPUT);
	CHECK(sIncoming.transfer_size == 8 && sIncoming.end_of_stream);
	buffer.payload_in_message = 8;
	CHECK(parse(size) == MMAL_INCOMING_OUTPUT && sIncoming.transfer_size == 0);
	buffer.length = 8;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);
	buffer.length = 0;
	buffer.is_zero_copy = 1;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);
	buffer.is_zero_copy = 0;

	// buffers we don't have
	static const uint32 kBad[] = { MMAL_CONTEXT_OUTPUT | 3, MMAL_CONTEXT_INPUT
		| 4, MMAL_CONTEXT_OUTPUT | 0xffff, 0, 1, 0x30000, 0x1020000,
		0xffffffff };
	for (size_t i = 0; i < sizeof(kBad) / sizeof(kBad[0]); i++) {
		buffer.driver.client_context = kBad[i];
		CHECK(parse(size) == MMAL_INCOMING_BROKEN);
	}
	buffer.driver.client_context = MMAL_CONTEXT_INPUT | 3;
	CHECK(parse(size) == MMAL_INCOMING_INPUT_RETURNED && sIncoming.index == 3);

	for (size_t cut = 0; cut < sizeof(mmal_header) + 140; cut++)
		CHECK(parse(cut) == MMAL_INCOMING_BROKEN);
}


static void
test_events()
{
	const size_t size = sizeof(mmal_header) + sizeof(mmal_event);
	mmal_event_format_changed format = {};
	format.buffer_size_min = 77;
	format.video.width = 1920;
	format.video.color_space = 99;

	mmal_event& event = start(MMAL_MSG_EVENT_TO_HOST).event;
	event.command = MMAL_EVENT_FORMAT_CHANGED;
	event.length = sizeof(format);
	memcpy(event.data, &format, sizeof(format));
	CHECK(parse(size) == MMAL_INCOMING_FORMAT_CHANGED);
	CHECK(memcmp(&sIncoming.format, &format, sizeof(format)) == 0);
	event.length--;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);
	event.length = 257;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);
	event.length = 0xffffffff;
	CHECK(parse(size) == MMAL_INCOMING_BROKEN);

	// longer than the message
	event.length = sizeof(format);
	CHECK(parse(sizeof(mmal_header) + 20 + sizeof(format))
		== MMAL_INCOMING_FORMAT_CHANGED);
	for (size_t cut = 0; cut < sizeof(mmal_header) + 20 + sizeof(format);
			cut++) {
		CHECK(parse(cut) == MMAL_INCOMING_BROKEN);
	}

	event.command = MMAL_EVENT_ERROR;
	event.length = 4;
	event.data[0] = 9;
	CHECK(parse(size) == MMAL_INCOMING_ERROR && sIncoming.status == 9);
	event.length = 0;
	CHECK(parse(size) == MMAL_INCOMING_ERROR && sIncoming.status == 0);
	event.command = 12345;
	CHECK(parse(size) == MMAL_INCOMING_IGNORED);
}


static void
test_replies()
{
	mmal_message& message = start(MMAL_MSG_COMPONENT_CREATE);
	message.header.context = 0x80000007;
	message.handle_or_status = 3;
	CHECK(parse(28) == MMAL_INCOMING_REPLY);
	CHECK(sIncoming.context == 0x80000007 && sIncoming.status == 3);
	CHECK(parse(27) == MMAL_INCOMING_BROKEN);
	CHECK(parse(512) == MMAL_INCOMING_REPLY);
	CHECK(parse(513) == MMAL_INCOMING_BROKEN);
	message.header.magic++;
	CHECK(parse(28) == MMAL_INCOMING_BROKEN);
}


static bool
check_picture(uint32 width, uint32 height, int32 x, int32 y, int32 cropWidth,
	int32 cropHeight, uint32 size)
{
	mmal_video_format video = {};
	video.width = width;
	video.height = height;
	video.crop_x = x;
	video.crop_y = y;
	video.crop_width = cropWidth;
	video.crop_height = cropHeight;
	return mmal_check_picture(&video, size);
}


static void
test_pictures()
{
	CHECK(check_picture(1920, 1088, 0, 0, 1920, 1080, 3133440));
	CHECK(!check_picture(1920, 1088, 0, 0, 1920, 1080, 3133439));
	CHECK(check_picture(64, 64, 2, 4, 62, 60, 6144));
	CHECK(!check_picture(64, 64, 3, 4, 62, 60, 6144));
	CHECK(!check_picture(64, 64, 2, 5, 62, 60, 6144));
	CHECK(!check_picture(64, 64, -2, 0, 64, 64, 6144));
	CHECK(!check_picture(64, 64, 0, 0, 64, -1, 6144));
	CHECK(!check_picture(64, 64, 0, 0, 0, 64, 6144));
	CHECK(!check_picture(64, 64, 0x7fffffff, 0, 1, 64, 6144));
	CHECK(!check_picture(64, 64, 0, 0x7fffffff, 64, 0x7fffffff, 6144));
	CHECK(!check_picture(0, 64, 0, 0, 0, 0, 6144));
	CHECK(!check_picture(63, 64, 0, 0, 63, 64, 9000));
	// the product would wrap to something small
	CHECK(!check_picture(0x10000, 0x10000, 0, 0, 16, 16, 6144));
	CHECK(!check_picture(0x4000000, 64, 0, 0, 16, 16, 6144));
	CHECK(!check_picture(64, 0x4000000, 0, 0, 16, 16, 6144));

	mmal_video_format video = {};
	video.width = 64;
	video.height = 32;
	CHECK(mmal_check_picture(&video, 3072));
	CHECK(video.crop_width == 64 && video.crop_height == 32);
}


/*!	Whatever comes in, what goes out stays inside our buffers. */
static void
test_random()
{
	static const uint32 kTypes[] = { MMAL_MSG_BUFFER_TO_HOST,
		MMAL_MSG_EVENT_TO_HOST, MMAL_MSG_PORT_ACTION };
	static const uint32 kValues[] = { 0, 1, 4, 255, 256, 0x10000, 0x20000,
		0x20001, 0x7fffffff, 0x80000000, 0xfffffffd, MMAL_EVENT_FORMAT_CHANGED,
		MMAL_EVENT_ERROR, kOutputSize };
	uint32 random = 1;
	int pictures = 0;
	bool good = true;
	for (int round = 0; round < 300000; round++) {
		start(kTypes[round % 3]);
		sMessage.buffer.driver.client_context = MMAL_CONTEXT_OUTPUT;
		uint32* words = (uint32*)&sMessage.space;
		for (int i = 0; i < 4; i++) {
			random = random * 1103515245 + 12345;
			words[(random >> 8) % 42] = kValues[(random >> 16)
				% (sizeof(kValues) / sizeof(kValues[0]))];
		}
		random = random * 1103515245 + 12345;
		switch (parse((random >> 8) % 520)) {
			case MMAL_INCOMING_INPUT_RETURNED:
				good &= sIncoming.index < kInputs;
				break;
			case MMAL_INCOMING_OUTPUT:
				pictures++;
				good &= sIncoming.index < kOutputs
					&& sIncoming.length <= kOutputSize
					&& sIncoming.transfer_size <= kOutputSize;
				break;
			default:
				break;
		}
	}
	CHECK(good);
	CHECK(pictures > 1000);
}


int
main()
{
	test_layout();
	test_buffers();
	test_events();
	test_replies();
	test_pictures();
	test_random();

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
