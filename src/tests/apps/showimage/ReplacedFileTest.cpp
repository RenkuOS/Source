/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #17803: ShowImage's image cache is keyed by entry_ref. When a file
 * was replaced by another one of the same name, or rewritten, ShowImage kept
 * showing the picture it had cached for that name.
 *
 * The test loads pictures through ShowImage's own ImageCache and checks the
 * color of what it gets back after the file was replaced and after it was
 * rewritten in place.
 */


#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Entry.h>
#include <Handler.h>
#include <Looper.h>
#include <Message.h>
#include <OS.h>
#include <String.h>

#include "ImageCache.h"


static int sFailures = 0;


class Receiver : public BHandler {
public:
	Receiver()
		:
		BHandler("receiver"),
		fLoaded(create_sem(0, "loaded")),
		fColor(0)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgImageCacheImageLoaded) {
			BHandler::MessageReceived(message);
			return;
		}
		BBitmap* bitmap = NULL;
		fColor = 0;
		if (message->FindPointer("bitmap", (void**)&bitmap) == B_OK
			&& bitmap != NULL) {
			// B_RGB32/B_RGBA32: blue, green, red, alpha
			const uint8* bits = (const uint8*)bitmap->Bits();
			fColor = (bits[2] << 16) | (bits[1] << 8) | bits[0];
		}
		release_sem(fLoaded);
	}

	sem_id	fLoaded;
	uint32	fColor;
};


static void
write_ppm(const char* path, uint8 red, uint8 green, uint8 blue)
{
	FILE* file = fopen(path, "wb");
	fprintf(file, "P6\n4 4\n255\n");
	for (int i = 0; i < 16; i++) {
		fputc(red, file);
		fputc(green, file);
		fputc(blue, file);
	}
	fclose(file);
}


static uint32
load(ImageCache& cache, Receiver* receiver, const char* path)
{
	entry_ref ref;
	get_ref_for_path(path, &ref);
	BMessenger target(receiver);
	if (cache.RetrieveImage(ref, 1, &target) != B_OK)
		return 0xffffffff;
	if (acquire_sem_etc(receiver->fLoaded, 1, B_RELATIVE_TIMEOUT, 10000000)
			!= B_OK) {
		return 0xffffffff;
	}
	return receiver->fColor;
}


static void
check(const char* what, uint32 color, uint32 expected)
{
	bool ok = color == expected;
	printf("%s: %s, got #%06" B_PRIx32 ", expected #%06" B_PRIx32 "\n",
		ok ? "ok" : "FAIL", what, color, expected);
	if (!ok)
		sFailures++;
}


int
main()
{
	BApplication app("application/x-vnd.Haiku-ShowImageReplacedFileTest");

	char dir[] = "/tmp/showimage_cache_XXXXXX";
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 2;
	}
	BString image = BString(dir) << "/image.ppm";
	BString other = BString(dir) << "/other.ppm";

	BLooper* looper = new BLooper("receiver");
	Receiver* receiver = new Receiver;
	looper->AddHandler(receiver);
	looper->Run();

	ImageCache cache;

	write_ppm(image.String(), 255, 0, 0);
	check("first load", load(cache, receiver, image.String()), 0xff0000);

	// replace the file by another one of the same name
	write_ppm(other.String(), 0, 0, 255);
	rename(other.String(), image.String());
	check("after the file was replaced",
		load(cache, receiver, image.String()), 0x0000ff);

	// rewrite it in place (same node), a second later so that the
	// modification time differs even with a coarse clock
	snooze(1100000);
	write_ppm(image.String(), 0, 255, 0);
	check("after the file was rewritten",
		load(cache, receiver, image.String()), 0x00ff00);

	// unchanged: still served (from the cache)
	check("unchanged file", load(cache, receiver, image.String()), 0x00ff00);

	cache.Stop();
	looper->Lock();
	looper->Quit();
	unlink(image.String());
	rmdir(dir);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
