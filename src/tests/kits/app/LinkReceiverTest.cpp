/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	LinkReceiverTest: writes link messages to a port of its own, as another
	team could write them to the app_server, and reads them back with
	LinkReceiver.

	A region whose message ends before its rectangles must come back empty
	and with an error: if it keeps the count it claims, copying it (as
	BRegion::operator= does) reads and writes past its data. A shape whose
	message ends before its data must fail and stay as it was, not take
	uninitialised operations and points.
*/


#include <LinkReceiver.h>
#include <LinkSender.h>
#include <Region.h>
#include <Shape.h>
#include <String.h>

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


/*!	Sends a string length with no string data behind it and checks that
	ReadString() rejects it (instead of allocating the claimed length).
*/
static void
check_bad_string(port_id port, int32 claimedLength, const char* how)
{
	BPrivate::LinkReceiver receiver(port);
	send_raw(port, receiver, &claimedLength, sizeof(claimedLength), how);

	char* string = NULL;
	status_t status = receiver.ReadString(&string, NULL);
	check(status == B_BAD_DATA, how, "ReadString rejects the length");
	check(string == NULL, how, "nothing was allocated");
	free(string);
}


/*!	Sends a string length of 64 KB or more, which means the string is in an
	area, followed by \a area, which is not a LinkSender area of that size.
	Both ReadString() variants must reject it before allocating the length.
*/
static void
check_bad_area_string(port_id port, int32 claimedLength, area_id area,
	const char* how)
{
	struct {
		int32 length;
		area_id area;
	} _PACKED payload = { claimedLength, area };

	{
		BPrivate::LinkReceiver receiver(port);
		send_raw(port, receiver, &payload, sizeof(payload), how);
		char* string = NULL;
		check(receiver.ReadString(&string, NULL) == B_BAD_DATA, how,
			"ReadString(char**) rejects the length");
		check(string == NULL, how, "nothing was allocated");
		free(string);
	}
	{
		BPrivate::LinkReceiver receiver(port);
		send_raw(port, receiver, &payload, sizeof(payload), how);
		BString string;
		check(receiver.ReadString(string, NULL) == B_BAD_DATA, how,
			"ReadString(BString&) rejects the length");
	}
}


static void
check_bad_shape(port_id port, const void* payload, size_t size,
	const char* how)
{
	BPrivate::LinkReceiver receiver(port);
	send_raw(port, receiver, payload, size, how);

	BShape shape;
	shape.MoveTo(BPoint(1, 2));
	shape.LineTo(BPoint(10, 20));
	BShape original(shape);
	check(receiver.ReadShape(&shape) < B_OK, how, "ReadShape fails");
	check(shape == original, how, "shape is unchanged");
}


static void
check_shape_round_trip(port_id port, BShape& shape, const char* how)
{
	BPrivate::LinkSender sender(port);
	sender.StartMessage(1);
	check(sender.AttachShape(shape) == B_OK, how, "AttachShape");
	check(sender.Flush() == B_OK, how, "Flush");

	BPrivate::LinkReceiver receiver(port);
	int32 code;
	check(receiver.GetNextMessage(code) == B_OK && code == 1, how,
		"message received");

	BShape received;
	check(receiver.ReadShape(&received) == B_OK, how, "ReadShape");
	check(received == shape, how, "same shape");
}


static void
check_string_round_trip(port_id port, size_t length, const char* how)
{
	BString string;
	char* buffer = string.LockBuffer(length + 1);
	memset(buffer, 'x', length);
	buffer[length] = '\0';
	string.UnlockBuffer(length);

	BPrivate::LinkSender sender(port);
	sender.StartMessage(1);
	check(sender.AttachString(string.String(), length) == B_OK, how,
		"AttachString");
	check(sender.Flush() == B_OK, how, "Flush");

	BPrivate::LinkReceiver receiver(port);
	int32 code;
	check(receiver.GetNextMessage(code) == B_OK && code == 1, how,
		"message received");

	BString received;
	check(receiver.ReadString(received, NULL) == B_OK, how, "ReadString");
	check(received == string, how, "same string");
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

	// A count the message cannot hold, but small enough to be read inline:
	// rejected before the region is sized for it.
	countAndBounds.count = 4000;
	check_bad_region(port, &countAndBounds, sizeof(countAndBounds),
		"inline count larger than message");

	// A string length the message cannot hold.
	check_bad_string(port, 60000, "inline string length larger than message");

	// A length or count of 64 KB or more claims an area. Without a real
	// LinkSender area behind it, it is rejected before anything that size
	// is allocated.
	area_id other = create_area("not a link area", NULL, B_ANY_ADDRESS,
		B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	check_bad_area_string(port, 0x7ffffff0, -1, "huge string, no area");
	check_bad_area_string(port, 0x7ffffff0, other,
		"huge string, wrong area");
	check_bad_area_string(port, 100000, other,
		"string, area with the wrong name");

	// A real LinkSender area of this team, but smaller than the length
	area_id small = create_area("LinkSenderArea", NULL, B_ANY_ADDRESS,
		B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	check_bad_area_string(port, 100000, small, "string larger than area");
	delete_area(small);

	struct {
		int32 count;
		clipping_rect bounds;
		area_id area;
	} _PACKED countAndArea = { 0x7fffff0 / (int32)sizeof(clipping_rect),
		{ 0, 0, 10, 10 }, other };
	check_bad_region(port, &countAndArea, sizeof(countAndArea),
		"huge count, wrong area");
	countAndArea.area = -1;
	check_bad_region(port, &countAndArea, sizeof(countAndArea),
		"huge count, no area");

	// Shapes: counts the message does not hold the data for
	struct {
		int32 opCount;
		int32 ptCount;
	} _PACKED shapeCounts = { 1000, 0 };
	check_bad_shape(port, &shapeCounts, sizeof(shapeCounts),
		"shape counts only");

	struct {
		int32 opCount;
		int32 ptCount;
		uint32 op;
	} _PACKED shapeNoPoints = { 1, 100, 0x30000001 };
	check_bad_shape(port, &shapeNoPoints, sizeof(shapeNoPoints),
		"shape ops but no points");

	struct {
		int32 opCount;
		int32 ptCount;
		area_id area;
	} _PACKED shapeArea = { 20000, 0, other };
	check_bad_shape(port, &shapeArea, sizeof(shapeArea),
		"shape ops, wrong area");
	shapeArea.opCount = 0x7ffffff0 / (int32)sizeof(uint32);
	shapeArea.area = -1;
	check_bad_shape(port, &shapeArea, sizeof(shapeArea),
		"huge shape ops, no area");
	shapeArea.opCount = 0;
	shapeArea.ptCount = 10000;
		// 80,000 bytes of points are passed in an area
	shapeArea.area = other;
	check_bad_shape(port, &shapeArea, sizeof(shapeArea),
		"shape points, wrong area");
	delete_area(other);

	// Two shapes in one message, the first one bad: the second one must
	// fail too, instead of being read from the middle of the first one
	// (here as two counts of 0, an empty shape).
	{
		struct {
			int32 opCount;
			int32 ptCount;
			uint32 op;
			int32 nextOpCount;
			int32 nextPtCount;
		} _PACKED payload = { 1, 1000, 0x30000001, 0, 0 };
		BPrivate::LinkReceiver receiver(port);
		send_raw(port, receiver, &payload, sizeof(payload),
			"two shapes, first bad");
		BShape shape;
		check(receiver.ReadShape(&shape) == B_BAD_DATA,
			"two shapes, first bad", "first ReadShape fails");
		check(receiver.ReadShape(&shape) < B_OK, "two shapes, first bad",
			"second ReadShape fails");
	}

	// A rejected length or count makes later reads fail, as a failed
	// Read() does: callers may only check their last read.
	{
		struct {
			int32 length;
			int32 next;
		} _PACKED payload = { 60000, 42 };
		BPrivate::LinkReceiver receiver(port);
		send_raw(port, receiver, &payload, sizeof(payload),
			"read after a rejected string length");
		char* string = NULL;
		check(receiver.ReadString(&string, NULL) == B_BAD_DATA,
			"read after a rejected string length", "ReadString fails");
		free(string);
		int32 next;
		check(receiver.Read<int32>(&next) != B_OK,
			"read after a rejected string length", "next Read() fails");
	}
	{
		struct {
			int32 count;
			clipping_rect bounds;
			int32 next;
		} _PACKED payload = { 4000, { 0, 0, 10, 10 }, 42 };
		BPrivate::LinkReceiver receiver(port);
		send_raw(port, receiver, &payload, sizeof(payload),
			"read after a rejected region count");
		BRegion region;
		check(receiver.ReadRegion(&region) == B_BAD_DATA,
			"read after a rejected region count", "ReadRegion fails");
		int32 next;
		check(receiver.Read<int32>(&next) != B_OK,
			"read after a rejected region count", "next Read() fails");
	}

	// INT32_MAX would overflow length + 1
	{
		int32 length = INT32_MAX;
		BPrivate::LinkReceiver receiver(port);
		send_raw(port, receiver, &length, sizeof(length), "INT32_MAX length");
		char* string = NULL;
		check(receiver.ReadString(&string, NULL) != B_OK, "INT32_MAX length",
			"ReadString fails");
		check(string == NULL, "INT32_MAX length", "nothing was allocated");
		free(string);
	}

	shapeCounts.opCount = -1;
	check_bad_shape(port, &shapeCounts, sizeof(shapeCounts),
		"negative shape count");
	shapeCounts.opCount = 0;
	shapeCounts.ptCount = -1;
	check_bad_shape(port, &shapeCounts, sizeof(shapeCounts),
		"negative point count");

	BShape shape;
	check_shape_round_trip(port, shape, "empty shape");
	shape.MoveTo(BPoint(1, 2));
	shape.LineTo(BPoint(10, 20));
	shape.Close();
	check_shape_round_trip(port, shape, "small shape");

	// More than 64 KB of points are passed in an area.
	BShape largeShape;
	largeShape.MoveTo(BPoint(0, 0));
	for (int32 i = 0; i < 10000; i++)
		largeShape.LineTo(BPoint(i, i % 7));
	check_shape_round_trip(port, largeShape, "large shape");

	check_string_round_trip(port, 100, "short string");
	check_string_round_trip(port, 100000, "string in an area");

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
