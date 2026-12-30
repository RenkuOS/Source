/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Checks that the glyph cache never serves the glyphs of a font that is gone,
// doesn't keep entries that read from its memory, and keeps those that were used
// last. This links the font code of app_server, so that it can put a font
// manager where another one was.


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <File.h>

#include "AppFontManager.h"
#include "FontCache.h"
#include "FontFamily.h"
#include "FontManager.h"
#include "ServerFont.h"


extern FT_Library gFreeTypeLibrary;

static const char* const kFonts[] = {
	"/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf",
	"/boot/system/data/fonts/ttfonts/NotoSansMono-Regular.ttf"
};
static const char* const kText = "Will it fit?";

static void* sFontData[2];
static off_t sFontSize[2];
static float sExpected[2];
static bool sPassed = true;


static void
check(bool condition, const char* what)
{
	printf("%s: %s\n", condition ? "OK" : "FAIL", what);
	sPassed = sPassed && condition;
}


static void
fail(const char* what)
{
	printf("FAIL: cannot %s\n", what);
	exit(1);
}


// Loads a font like ServerApp does for AS_ADD_FONT_MEMORY.
static FontStyle*
add_font(AppFontManager& manager, int32 index)
{
	FT_Byte* data = (FT_Byte*)malloc(sFontSize[index]);
	if (data == NULL)
		fail("allocate the font");
	memcpy(data, sFontData[index], sFontSize[index]);

	uint16 family;
	uint16 style;
	if (manager.AddUserFontFromMemory(data, sFontSize[index], 0, 0, family,
			style) != B_OK) {
		fail("add the font");
	}

	FontStyle* fontStyle = manager.GetStyle(family, style);
	fontStyle->SetFontData(data, sFontSize[index]);
	return fontStyle;
}


static float
width(FontStyle* style)
{
	return ServerFont(*style).StringWidth(kText, strlen(kText));
}


static bool
has_width(FontStyle* style, int32 index)
{
	float result = width(style);
	printf("    width %g, expected %g\n", result, sExpected[index]);
	return result == sExpected[index];
}


static void
test_new_manager_at_same_address()
{
	void* buffer = malloc(sizeof(AppFontManager));

	for (int32 i = 0; i < 4; i++) {
		AppFontManager* manager = new(buffer) AppFontManager();
		manager->Lock();
		check(has_width(add_font(*manager, i % 2), i % 2),
			"font of a new application");
		manager->Unlock();
		manager->~AppFontManager();
	}

	free(buffer);
}


static void
test_entry_goes_with_font()
{
	AppFontManager manager;
	manager.Lock();

	FontStyle* style = add_font(manager, 0);
	FontCacheEntry* entry
		= FontCache::Default()->FontCacheEntryFor(ServerFont(*style), false);
	if (entry == NULL)
		fail("get a cache entry");
	check(entry->CountReferences() == 2, "the entry of a font is cached");

	manager.RemoveUserFont(style->Family()->ID(), style->ID());
	check(entry->CountReferences() == 1,
		"the entry of an unloaded font is not cached");

	// The entry must not be used anymore, only released.
	FontCache::Default()->Recycle(entry);
	manager.Unlock();
}


static void
test_same_id_in_one_manager()
{
	AppFontManager manager;
	manager.Lock();

	FontStyle* style = add_font(manager, 0);
	const uint16 family = style->Family()->ID();
	const uint16 id = style->ID();
	check(has_width(style, 0), "first font");
	manager.RemoveUserFont(family, id);

	// Go through all family IDs, until the next one is that of the first font.
	for (int32 i = 0; i < UINT16_MAX; i++) {
		uint16 otherFamily;
		uint16 otherStyle;
		if (manager.AddUserFontFromMemory((const FT_Byte*)sFontData[1],
				sFontSize[1], 0, 0, otherFamily, otherStyle) != B_OK) {
			fail("add a font");
		}
		manager.RemoveUserFont(otherFamily, otherStyle);
	}

	style = add_font(manager, 1);
	check(style->Family()->ID() == family && style->ID() == id,
		"the second font has the IDs of the first");
	check(has_width(style, 1), "second font");
	manager.Unlock();
}


static void
test_new_entries_stay()
{
	AppFontManager manager;
	manager.Lock();
	ServerFont font(*add_font(manager, 0));
	FontCache* cache = FontCache::Default();

	// Use more fonts than fit into the cache, and each of them often.
	for (int32 i = 0; i < 140; i++) {
		font.SetSize(60 + i);
		for (int32 j = 0; j < 1000; j++)
			cache->Recycle(cache->FontCacheEntryFor(font, false));
	}

	// Our references keep the new entries from being deleted, but not from
	// being removed from the cache.
	FontCacheEntry* entries[5];
	for (int32 i = 0; i < 5; i++) {
		font.SetSize(50 + i);
		entries[i] = cache->FontCacheEntryFor(font, false);
		if (entries[i] == NULL)
			fail("get a cache entry");
	}
	int32 cached = 0;
	for (int32 i = 0; i < 5; i++) {
		if (entries[i]->CountReferences() == 2)
			cached++;
	}
	printf("    %d of 5 new entries are cached\n", (int)cached);
	check(cached == 5, "new entries replace old ones that were used more often");

	font.SetFace(font.Face() | B_UNDERSCORE_FACE | B_STRIKEOUT_FACE);
	FontCacheEntry* underscored = cache->FontCacheEntryFor(font, false);
	check(underscored == entries[4], "underscored text has the same entry");
	cache->Recycle(underscored);

	for (int32 i = 0; i < 5; i++)
		cache->Recycle(entries[i]);
	manager.Unlock();
}


int
main()
{
	if (FT_Init_FreeType(&gFreeTypeLibrary) != 0)
		fail("initialize FreeType");

	// These stay around, so nothing can be mistaken for them.
	static AppFontManager sManagers[2];
	for (int32 i = 0; i < 2; i++) {
		BFile file(kFonts[i], B_READ_ONLY);
		if (file.GetSize(&sFontSize[i]) != B_OK)
			fail("open the font");
		sFontData[i] = malloc(sFontSize[i]);
		if (sFontData[i] == NULL
			|| file.Read(sFontData[i], sFontSize[i]) != sFontSize[i]) {
			fail("read the font");
		}

		sManagers[i].Lock();
		sExpected[i] = width(add_font(sManagers[i], i));
		sManagers[i].Unlock();
	}
	check(sExpected[0] > 0 && sExpected[1] > 0 && sExpected[0] != sExpected[1],
		"the fonts have different widths");

	test_new_manager_at_same_address();
	test_entry_goes_with_font();
	test_same_id_in_one_manager();
	test_new_entries_stay();

	printf("%s\n", sPassed ? "PASSED" : "FAILED");
	fflush(stdout);
	_exit(sPassed ? 0 : 1);
		// don't tear down the managers after the static font cache
}
