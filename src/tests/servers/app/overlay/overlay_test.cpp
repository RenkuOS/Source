/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file overlay_test.cpp
	\brief Tests how app_server uses the buffers and the channel of overlays.

	Few graphics cards have overlays. Therefore, this compiles app_server's
	Overlay.cpp with a stand-in for the hardware, which has a single channel.

	Exit code: 0 passed, 1 failed.
*/


#include <stdio.h>

#include <Bitmap.h>

#include <video_overlay.h>

// instead of app_server's own
#define HW_INTERFACE_H
#define SERVER_BITMAP_H


class Overlay;


class ServerBitmap {
public:
	int32 Width() const { return 16; }
	int32 Height() const { return 16; }
	color_space ColorSpace() const { return B_RGB32; }
};


class HWInterface {
public:
	HWInterface()
		:
		fMemoryLeft(true),
		fConfigured(0),
		fReleased(0),
		fChannelUsed(false)
	{
		fBuffer.buffer = &fBuffer;
	}

	overlay_token AcquireOverlayChannel()
	{
		if (fChannelUsed)
			return NULL;
		fChannelUsed = true;
		return (overlay_token)this;
	}

	void ReleaseOverlayChannel(overlay_token token)
	{
		if (token == NULL)
			return;
		fReleased++;
		fChannelUsed = false;
	}

	const overlay_buffer* AllocateOverlayBuffer(int32, int32, color_space)
	{
		return fMemoryLeft ? &fBuffer : NULL;
	}

	void FreeOverlayBuffer(const overlay_buffer*) {}
	void ConfigureOverlay(Overlay* overlay);
	void HideOverlay(Overlay*) {}

	bool			fMemoryLeft;
	int32			fConfigured;
	int32			fReleased;
	bool			fChannelUsed;
	overlay_buffer	fBuffer;
};


#include "Overlay.cpp"


static bool sFailed;


void
HWInterface::ConfigureOverlay(Overlay* overlay)
{
	fConfigured++;
	if (overlay->OverlayBuffer() == NULL) {
		printf("WRONG: the driver got an overlay without a buffer\n");
		sFailed = true;
	}
}


static void
check(const char* name, int32 value, int32 expected)
{
	printf("%s: %s: %d, expected %d\n", value == expected ? "ok" : "WRONG", name,
		(int)value, (int)expected);
	sFailed |= value != expected;
}


int
main()
{
	const BRect rect(0, 0, 15, 15);
	ServerBitmap bitmap;

	{
		HWInterface interface;
		overlay_client_data data;
		Overlay overlay(interface, &bitmap, NULL);
		overlay.SetClientData(&data);
		overlay.Configure(rect, rect);
		check("shown", interface.fConfigured, 1);

		// a mode change, after which there is no memory for the buffer
		overlay.Suspend(&bitmap, false);
		interface.fMemoryLeft = false;
		overlay.Resume(&bitmap);
		overlay.Configure(rect, rect);
		check("not shown without a buffer", interface.fConfigured, 1);

		// and another one
		overlay.Suspend(&bitmap, false);
		interface.fMemoryLeft = true;
		overlay.Resume(&bitmap);
		overlay.Configure(rect, rect);
		check("shown with a new buffer", interface.fConfigured, 2);
	}

	{
		// A view shows one bitmap after the other.
		HWInterface interface;
		Overlay* first = new Overlay(interface, &bitmap, NULL);
		first->Configure(rect, rect);
		first->TakeOverToken(first);
		first->Configure(rect, rect);
		check("the same bitmap again", interface.fConfigured, 2);

		Overlay* second = new Overlay(interface, &bitmap, NULL);
		second->TakeOverToken(first);
		second->Configure(rect, rect);
		check("the second bitmap", interface.fConfigured, 3);

		delete first;
		check("channel in use, without the first bitmap", interface.fChannelUsed,
			true);
		delete second;
		check("channel released", interface.fReleased, 1);
	}

	printf("%s\n", sFailed ? "FAIL" : "PASS");
	return sFailed ? 1 : 0;
}
