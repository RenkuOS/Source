/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file glyph_shapes_memory_test.cpp
	\brief Tests that ServerFont::GetGlyphShapes() deletes the shapes it has
		when there is no memory for another one.

	This links the font code of app_server, and doesn't need a running one. It
	replaces the global operator new and delete, to let the allocation of a
	shape fail and to count the shapes that are left.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <File.h>
#include <Shape.h>

#include "AppFontManager.h"
#include "ServerFont.h"


extern FT_Library gFreeTypeLibrary;

static const char* const kFont
	= "/boot/system/data/fonts/ttfonts/NotoSans-Regular.ttf";
static const int32 kCount = 5;

static void* sShapes[kCount];
	// only filled while sAllowed is not negative
static int32 sAllowed = -1;


void*
operator new(size_t size)
{
	void* pointer = malloc(size);
	if (pointer == NULL)
		throw std::bad_alloc();
	return pointer;
}


void*
operator new(size_t size, const std::nothrow_t&) throw()
{
	if (sAllowed < 0 || size != sizeof(BShape))
		return malloc(size);
	if (sAllowed == 0)
		return NULL;

	return sShapes[--sAllowed] = malloc(size);
}


void
operator delete(void* pointer) throw()
{
	for (int32 i = 0; pointer != NULL && i < kCount; i++) {
		if (sShapes[i] == pointer)
			sShapes[i] = NULL;
	}
	free(pointer);
}


void
operator delete(void* pointer, size_t) throw()
{
	operator delete(pointer);
}


static int32
count_shapes()
{
	int32 count = 0;
	for (int32 i = 0; i < kCount; i++) {
		if (sShapes[i] != NULL)
			count++;
	}
	return count;
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


int
main()
{
	if (FT_Init_FreeType(&gFreeTypeLibrary) != 0)
		cannot_run("cannot initialize FreeType");

	BFile file(kFont, B_READ_ONLY);
	off_t size;
	if (file.GetSize(&size) != B_OK)
		cannot_run("cannot open the font");
	FT_Byte* data = (FT_Byte*)malloc(size);
	if (data == NULL || file.Read(data, size) != size)
		cannot_run("cannot read the font");

	AppFontManager manager;
	manager.Lock();
	uint16 family;
	uint16 style;
	if (manager.AddUserFontFromMemory(data, size, 0, 0, family, style) != B_OK)
		cannot_run("cannot add the font");
	ServerFont font(*manager.GetStyle(family, style));

	// Without a failure, also to see that the shapes are counted
	BShape* shapes[kCount];
	sAllowed = kCount;
	status_t status = font.GetGlyphShapes("shape", kCount, shapes);
	sAllowed = -1;
	if (status != B_OK || count_shapes() != kCount)
		cannot_run("the new shapes are not counted");
	for (int32 i = 0; i < kCount; i++)
		delete shapes[i];
	if (count_shapes() != 0)
		cannot_run("the deleted shapes are not counted");

	bool passed = true;
	for (int32 allowed = 0; allowed < kCount; allowed++) {
		sAllowed = allowed;
		status = font.GetGlyphShapes("shape", kCount, shapes);
		sAllowed = -1;
		const int32 left = count_shapes();
		const bool ok = status == B_NO_MEMORY && left == 0;
		printf("%s: no memory after %d shapes: %d left\n",
			ok ? "PASS" : "FAIL", (int)allowed, (int)left);
		passed = passed && ok;
		for (int32 i = 0; i < kCount; i++)
			sShapes[i] = NULL;
	}

	printf("%s\n", passed ? "PASS" : "FAIL");
	fflush(stdout);
	_exit(passed ? 0 : 1);
		// don't tear down the manager after the static font cache
}
