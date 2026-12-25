/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	LinkReceiverTest: writes link messages to a port of its own, as another
	team could write them to the app_server, and reads them back with
	LinkReceiver.

	A region whose message ends before its rectangles must come back empty
	and with an error: if it keeps the count it claims, copying it (as
	BRegion::operator= does) reads and writes past its data.
*/


#include <LinkReceiver.h>
#include <LinkSender.h>
#include <Region.h>

#include <stdio.h>
#include <string.h>

#include "link_message.h"


static int sFailures;


static void
check(bool ok, const char* how, const char* what)
{
	if (!ok) {
		printf("FAIL (%s): %s\n", how, what);
		sFailures++;
	}
}


/*!	Writes one link message with the given payload to \a port and starts
	reading it with \a receiver.
*/
static void
send_raw(port_id port, BPrivate::LinkReceiver& receiver, const void* payload,
	size_t size, const char* how)
{
	uint8 buffer[256];
	message_header* header = (message_header*)buffer;
	header->size = sizeof(message_header) + size;
	header->code = 1;
	header->flags = 0;
	memcpy(buffer + sizeof(message_header), payload, size);
	write_port(port, kLinkCode, buffer, sizeof(message_header) + size);

	int32 code;
	check(receiver.GetNextMessage(code) == B_OK && code == 1, how,
		"message received");
}


static void
check_bad_region(port_id port, const void* payload, size_t size,
	const char* how)
{
	BPrivate::LinkReceiver receiver(port);
	send_raw(port, receiver, payload, size, how);

	BRegion region(BRect(0, 0, 9, 9));
	check(receiver.ReadRegion(&region) < B_OK, how, "ReadRegion fails");
	check(region.CountRects() == 0, how, "region is empty");
	if (region.CountRects() == 0) {
		BRegion copy;
		copy = region;
		check(copy.CountRects() == 0, how, "copy is empty");
	}
}


static void
check_region_round_trip(port_id port, const BRegion& region, const char* how)
{
	BPrivate::LinkSender sender(port);
	sender.StartMessage(1);
	check(sender.AttachRegion(region) == B_OK, how, "AttachRegion");
	check(sender.Flush() == B_OK, how, "Flush");

	BPrivate::LinkReceiver receiver(port);
	int32 code;
	check(receiver.GetNextMessage(code) == B_OK && code == 1, how,
		"message received");

	BRegion received;
	check(receiver.ReadRegion(&received) == B_OK, how, "ReadRegion");
	check(received.CountRects() == region.CountRects()
		&& received.Frame() == region.Frame(), how, "same region");
	for (int32 i = 0; i < region.CountRects()
			&& i < received.CountRects(); i++) {
		if (received.RectAt(i) != region.RectAt(i)) {
			check(false, how, "same rectangles");
			break;
		}
	}
}


int
main()
{
	port_id port = create_port(10, "LinkReceiverTest");
	if (port < B_OK) {
		printf("LinkReceiverTest: create_port failed\n");
		return 1;
	}

	// A count and nothing else: the bounds read fails.
	int32 count = 1000;
	check_bad_region(port, &count, sizeof(count), "count only");

	// A count and the bounds, but no rectangles.
	struct {
		int32 count;
		clipping_rect bounds;
	} _PACKED countAndBounds = { 1000, { 0, 0, 10, 10 } };
	check_bad_region(port, &countAndBounds, sizeof(countAndBounds),
		"count and bounds");

	countAndBounds.count = -1;
	check_bad_region(port, &countAndBounds, sizeof(countAndBounds),
		"negative count");

	check_region_round_trip(port, BRegion(), "empty region");
	check_region_round_trip(port, BRegion(BRect(1, 2, 30, 40)), "one rect");

	// More than 64 KB of rectangles are passed in an area.
	BRegion large;
	for (int32 i = 0; i < 5000; i++)
		large.Include(BRect(i * 2, 0, i * 2, 10));
	check(large.CountRects() == 5000, "large region", "region built");
	check_region_round_trip(port, large, "large region");

	delete_port(port);

	printf("LinkReceiverTest: %s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
