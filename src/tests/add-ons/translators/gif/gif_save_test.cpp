/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// GIFSave must leave the settings of the translator alone, and free only what
// it allocated when it cannot save a bitmap.


#include <new>
#include <stdio.h>
#include <string.h>

#include <Bitmap.h>
#include <DataIO.h>

#include "GIFSave.h"
#include "TranslatorSettings.h"


bool debug = false;
	// defined by GIFTranslator.cpp in the add-on

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


// Fails for every write.
class FullFile : public BMallocIO {
public:
	virtual ssize_t Write(const void*, size_t)
	{
		return B_DEVICE_FULL;
	}

	virtual ssize_t WriteAt(off_t, const void*, size_t)
	{
		return B_DEVICE_FULL;
	}
};


// Saves a bitmap with a GIFSave in memory that is not zero, and returns
// whether that succeeded.
static bool
save(color_space colors, BPositionIO* output, TranslatorSettings* settings)
{
	BBitmap bitmap(BRect(0, 0, 15, 15), B_BITMAP_NO_SERVER_LINK, colors);
	memset(bitmap.Bits(), 0x80, bitmap.BitsLength());

	void* memory = operator new(sizeof(GIFSave));
	memset(memory, 0xa5, sizeof(GIFSave));
	GIFSave* gifSave = new(memory) GIFSave(&bitmap, output, settings);
	bool saved = !gifSave->fatalerror;
	delete gifSave;
	return saved;
}


int
main()
{
	static const TranSetting kDefaults[] = {
		{ GIF_SETTING_INTERLACED, TRAN_SETTING_BOOL, false },
		{ GIF_SETTING_USE_TRANSPARENT, TRAN_SETTING_BOOL, false },
		{ GIF_SETTING_USE_TRANSPARENT_AUTO, TRAN_SETTING_BOOL, false },
		{ GIF_SETTING_USE_DITHERING, TRAN_SETTING_BOOL, false },
		{ GIF_SETTING_PALETTE_MODE, TRAN_SETTING_INT32, 0 },
		{ GIF_SETTING_PALETTE_SIZE, TRAN_SETTING_INT32, 8 }
	};
	TranslatorSettings* settings = new TranslatorSettings("gif_save_test",
		kDefaults, sizeof(kDefaults) / sizeof(kDefaults[0]));

	// a second reference, so that one too many Release() is seen below
	settings->Acquire();
	BMallocIO output;
	check(save(B_RGB32, &output, settings) && output.BufferLength() > 6
		&& memcmp(output.Buffer(), "GIF8", 4) == 0, "a bitmap is saved");
	bool kept = settings->Release() != NULL;
	check(kept, "the settings are kept");
	if (!kept)
		return 1;

	check(!save(B_GRAY8, &output, settings),
		"a color space that is not supported gives an error");
	FullFile full;
	check(!save(B_RGB32, &full, settings), "a full disk gives an error");
	bool dithering = true;
	settings->SetGetBool(GIF_SETTING_USE_DITHERING, &dithering);
	check(!save(B_RGB32, &full, settings),
		"a full disk gives an error with dithering, too");
	check(save(B_RGB32, &output, settings), "a bitmap is saved with dithering");

	settings->Release();
	return sFailures == 0 ? 0 : 1;
}
