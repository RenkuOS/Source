/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the layout of the messages between the bcm2711_h264 driver and the
	firmware (mmal_protocol.h).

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


int
main()
{
	test_layout();

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
