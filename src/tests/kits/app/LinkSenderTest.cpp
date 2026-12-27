/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	LinkSenderTest: checks that LinkSender reports an error when a shape or
	a gradient is too large to fit in a link message.

	The link buffer is capped at 64 KB and cannot grow past it. When the
	pieces of a message add up to more than that, Attach() fails, but
	AttachShape() and AttachGradient() used to ignore that and return B_OK.
	The app_server builds the AS_GET_GLYPH_SHAPES reply with AttachShape();
	when it swallowed the error, the reply was never sent and the client's
	BFont::GetGlyphShapes() waited for it forever.
*/


#include <LinkSender.h>
#include <LinkReceiver.h>

#include <GradientLinear.h>
#include <Shape.h>

#include <stdio.h>

#include "link_message.h"


static int sFailures;


static void
check(bool ok, const char* what)
{
	if (!ok) {
		printf("FAIL: %s\n", what);
		sFailures++;
	}
}


int
main()
{
	port_id port = create_port(10, "LinkSenderTest");
	if (port < B_OK) {
		printf("LinkSenderTest: create_port failed\n");
		return 1;
	}

	// A small shape fits and must round-trip.
	{
		BShape shape;
		shape.MoveTo(BPoint(0, 0));
		for (int32 i = 0; i < 10; i++)
			shape.LineTo(BPoint(i, i));

		BPrivate::LinkSender sender(port);
		sender.StartMessage(1);
		check(sender.AttachShape(shape) == B_OK, "small shape attaches");
		check(sender.Flush() == B_OK, "small shape flushes");

		BPrivate::LinkReceiver receiver(port);
		int32 code;
		check(receiver.GetNextMessage(code) == B_OK, "small shape received");
		BShape received;
		check(receiver.ReadShape(&received) == B_OK, "small shape reads");
	}

	// Many shapes in one message, as the app_server attaches one glyph
	// outline per character, add up to more than the 64 KB buffer. Each
	// shape is well under 64 KB, so none goes through an area; the message
	// overflows and AttachShape() must report it. (Before the fix it kept
	// returning B_OK and the overflow surfaced only at Flush().)
	{
		BShape shape;
		shape.MoveTo(BPoint(0, 0));
		for (int32 i = 0; i < 200; i++)
			shape.LineTo(BPoint(i, i));

		BPrivate::LinkSender sender(port);
		sender.StartMessage(1);
		status_t status = B_OK;
		int32 attached = 0;
		for (int32 i = 0; i < 1000 && status == B_OK; i++) {
			status = sender.AttachShape(shape);
			if (status == B_OK)
				attached++;
		}
		check(status != B_OK, "a shape past 64 KB reports an error");
		check(attached < 1000, "not all shapes were accepted");
		sender.CancelMessage();
	}

	// Same for a gradient with too many color stops.
	{
		BGradientLinear gradient(BPoint(0, 0), BPoint(100, 0));
		rgb_color color = { 0, 0, 0, 255 };
		for (int32 i = 0; i < 20000; i++)
			gradient.AddColor(color, i / 20000.0f);

		BPrivate::LinkSender sender(port);
		sender.StartMessage(1);
		check(sender.AttachGradient(gradient) != B_OK,
			"oversized gradient reports an error");
		sender.CancelMessage();
	}

	// After a cancelled reply, the same sender must still send an error,
	// as the app_server does when the glyph shapes don't fit.
	{
		BShape shape;
		shape.MoveTo(BPoint(0, 0));
		for (int32 i = 0; i < 200; i++)
			shape.LineTo(BPoint(i, i));

		BPrivate::LinkSender sender(port);
		sender.StartMessage(B_OK);
		status_t status = B_OK;
		for (int32 i = 0; i < 1000 && status == B_OK; i++)
			status = sender.AttachShape(shape);
		check(status != B_OK, "shapes past 64 KB report an error");
		sender.CancelMessage();
		sender.StartMessage(status);
		check(sender.Flush() == B_OK, "error after cancel flushes");

		BPrivate::LinkReceiver receiver(port);
		int32 code = B_OK;
		check(receiver.GetNextMessage(code, 1000000) == B_OK,
			"error after cancel received");
		check(code == status, "error after cancel is the only reply");
		port_info info;
		check(get_port_info(port, &info) == B_OK && info.queue_count == 0,
			"nothing else was sent");
	}

	// Without StartMessage(), AttachGradient() must fail, as
	// AttachShape() does.
	{
		BGradientLinear gradient(BPoint(0, 0), BPoint(100, 0));
		rgb_color color = { 0, 0, 0, 255 };
		gradient.AddColor(color, 0);

		BPrivate::LinkSender sender(port);
		check(sender.AttachGradient(gradient) != B_OK,
			"gradient without a message reports an error");
	}

	delete_port(port);

	printf("LinkSenderTest: %s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
