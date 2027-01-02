/*
 * Copyright 2007, Haiku. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 */

#include "FontCache.h"

#include <new>
#include <stdio.h>
#include <string.h>

#include <Entry.h>
#include <Path.h>

#include "AutoLocker.h"


using std::nothrow;


FontCache
FontCache::sDefaultInstance;

// #pragma mark -

// constructor
FontCache::FontCache()
	: MultiLocker("FontCache lock")
	, fFontCacheEntries()
{
}

// destructor
FontCache::~FontCache()
{
}

// Default
/*static*/ FontCache*
FontCache::Default()
{
	return &sDefaultInstance;
}

// FontCacheEntryFor
FontCacheEntry*
FontCache::FontCacheEntryFor(const ServerFont& font, bool forceVector)
{
	static const size_t signatureSize = 512;
	char signature[signatureSize];
	FontCacheEntry::GenerateSignature(signature, signatureSize, font,
		forceVector);

	AutoReadLocker readLocker(this);

	BReference<FontCacheEntry> entry = fFontCacheEntries.Get(signature);

	if (entry) {
		// the entry was already there
//printf("FontCacheEntryFor(%ld): %p\n", font.GetFamilyAndStyle(), entry);
		return entry.Detach();
	}

	readLocker.Unlock();

	// Load the font before taking the write lock: that can take milliseconds,
	// and nobody could look up any other entry in the meantime. The font keeps
	// its style, so RemoveEntriesFor() can't have been called for it before we
	// insert the entry.
	entry.SetTo(new (nothrow) FontCacheEntry(), true);
	if (!entry || !entry->Init(font, forceVector)) {
		fprintf(stderr, "FontCache::FontCacheEntryFor() - "
			"out of memory or no font file\n");
		return NULL;
	}

	AutoWriteLocker locker(this);
	if (!locker.IsLocked())
		return NULL;

	// Another thread might have inserted an entry for this font since we
	// released the read lock. Use that one, it may already have glyphs.
	BReference<FontCacheEntry> otherEntry = fFontCacheEntries.Get(signature);
	if (otherEntry)
		return otherEntry.Detach();

	// remove old entries, keep entries below certain count
	_ConstrainEntryCount();
	if (fFontCacheEntries.Put(signature, entry) < B_OK) {
		fprintf(stderr, "FontCache::FontCacheEntryFor() - out of memory\n");
		return NULL;
	}
//printf("FontCacheEntryFor(%ld): %p (insert)\n", font.GetFamilyAndStyle(), entry);

	return entry.Detach();
}

// Recycle
void
FontCache::Recycle(FontCacheEntry* entry)
{
//printf("Recycle(%p)\n", entry);
	if (!entry)
		return;
	entry->UpdateUsage();
	entry->ReleaseReference();
}

// RemoveEntriesFor
void
FontCache::RemoveEntriesFor(const FontStyle* style)
{
	// The caller may hold the lock of a font manager. That is fine, since no
	// font manager is ever locked while our lock is held.
	AutoWriteLocker locker(this);

	FontMap::Iterator iterator = fFontCacheEntries.GetIterator();
	while (iterator.HasNext()) {
		if (iterator.Next().value->StyleUniqueID() == style->UniqueID())
			fFontCacheEntries.Remove(iterator);
	}
}

// An entry takes about 100 KB, plus its glyphs. It also maps the font file. That
// costs only address space, but 30 MB of it for a CJK font, and a 32 bit
// app_server has just 2 GB.
static const int32 kMaxEntryCount = sizeof(void*) > 4 ? 128 : 30;

// _ConstrainEntryCount
void
FontCache::_ConstrainEntryCount()
{
	// this function is only ever called with the WriteLock held
	if (fFontCacheEntries.Size() < kMaxEntryCount)
		return;
//printf("FontCache::_ConstrainEntryCount()\n");

	// Remove the least recently used entry. Whoever still uses it has a
	// reference to it.
	FontMap::Iterator iterator = fFontCacheEntries.GetIterator();
	FontMap::Iterator oldest = iterator;
	bigtime_t oldestTime = B_INFINITE_TIMEOUT;
	while (iterator.HasNext()) {
		const bigtime_t lastUsed = iterator.Next().value->LastUsed();
		if (lastUsed < oldestTime) {
			oldest = iterator;
			oldestTime = lastUsed;
		}
	}

	fFontCacheEntries.Remove(oldest);
}
