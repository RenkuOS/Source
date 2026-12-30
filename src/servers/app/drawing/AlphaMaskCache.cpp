/*
 * Copyright 2015 Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT license.
 */

#include "AlphaMaskCache.h"

#include "AlphaMask.h"
#include "ShapePrivate.h"

#include <AutoLocker.h>


//#define PRINT_ALPHA_MASK_CACHE_STATISTICS
#ifdef PRINT_ALPHA_MASK_CACHE_STATISTICS
static uint32 sAlphaMaskGetCount = 0;
#endif


AlphaMaskCache AlphaMaskCache::sDefaultInstance;


AlphaMaskCache::AlphaMaskCache()
	:
	fLock("AlphaMask cache"),
	fCurrentCacheBytes(0),
	fTooLargeMaskCount(0),
	fMasksReplacedCount(0),
	fHitCount(0),
	fMissCount(0),
	fLowerMaskReferencedCount(0)
{
}


AlphaMaskCache::~AlphaMaskCache()
{
	Clear();
}


/* static */ AlphaMaskCache*
AlphaMaskCache::Default()
{
	return &sDefaultInstance;
}


status_t
AlphaMaskCache::Put(ShapeAlphaMask* mask)
{
	AutoLocker<BLocker> locker(fLock);

	ShapeMaskElement element(mask->fShape, mask, mask->fPreviousContentNumber,
		mask->fFillRule, mask->fInverse);
	std::pair<ShapeMaskSet::iterator, bool> inserted
		= fShapeMasks.insert(element);
	if (inserted.first->fMask != mask) {
		// The equal mask was drawn for a canvas that did not suffice this time.
		// It is found on every use, so it would never be evicted.
		_RemoveMask(inserted.first->fMask);
		inserted = fShapeMasks.insert(element);
	}

	const size_t oldCacheBytes = fCurrentCacheBytes;
	if (inserted.second) {
		mask->AcquireReference();
		mask->fInCache = true;
		fMasksByUse.Add(mask);
		_ReferencePreviousMasks(mask, true);
	}
	_UpdateByteCount(mask);
	_MarkUsed(mask);

	// Do not empty the cache for a mask stack that can never fit
	if (fCurrentCacheBytes <= oldCacheBytes + kMaxCacheBytes) {
		ShapeMaskList::Iterator it = fMasksByUse.GetIterator();
		while (it.HasNext() && fCurrentCacheBytes > kMaxCacheBytes) {
			ShapeAlphaMask* oldMask = it.Next();
			if (oldMask == mask || atomic_get(&oldMask->fNextMaskCount) > 0)
				continue;

			_RemoveMask(oldMask);
			fMasksReplacedCount++;
		}
	}

	if (fCurrentCacheBytes > kMaxCacheBytes) {
		_RemoveMask(mask);
		fTooLargeMaskCount++;
		return B_NO_MEMORY;
	}

	return B_OK;
}


ShapeAlphaMask*
AlphaMaskCache::Get(const shape_data& shape, AlphaMask* previousMask,
	int32 fillRule, bool inverse)
{
	AutoLocker<BLocker> locker(fLock);

#ifdef PRINT_ALPHA_MASK_CACHE_STATISTICS
	if (sAlphaMaskGetCount++ > 200) {
		_PrintAndResetStatistics();
		sAlphaMaskGetCount = 0;
	}
#endif

	ShapeMaskElement element(&shape, NULL,
		previousMask != NULL ? previousMask->fContentNumber : 0, fillRule,
		inverse);
	ShapeMaskSet::iterator it = fShapeMasks.find(element);
 	if (it == fShapeMasks.end()) {
		fMissCount++;
		return NULL;
 	}
	fHitCount++;
	_MarkUsed(it->fMask);
	it->fMask->AcquireReference();
	return it->fMask;
}


/*!	Has to be called before the content of \a mask changes, as the key it is
	found by may change with it. The caller must hold a reference to it.
*/
void
AlphaMaskCache::Remove(AlphaMask* mask)
{
	AutoLocker<BLocker> locker(fLock);

	// Only shape masks get into the cache
	if (mask->fInCache)
		_RemoveMask(static_cast<ShapeAlphaMask*>(mask));
}


void
AlphaMaskCache::Clear()
{
	AutoLocker<BLocker> locker(fLock);

	fMasksByUse.RemoveAll();
	for (ShapeMaskSet::iterator it = fShapeMasks.begin();
		it != fShapeMasks.end(); it++) {
		it->fMask->fInCache = false;
		it->fMask->fIndirectCacheReferences = 0;
		it->fMask->ReleaseReference();
	}
	fShapeMasks.clear();
	fTooLargeMaskCount = 0;
	fMasksReplacedCount = 0;
	fHitCount = 0;
	fMissCount = 0;
	fLowerMaskReferencedCount = 0;
}


/*!	Moves \a mask to the end of the eviction order, and its previous masks
	behind it: they can only be evicted once \a mask is gone.
*/
void
AlphaMaskCache::_MarkUsed(ShapeAlphaMask* mask)
{
	for (AlphaMask* usedMask = mask; usedMask != NULL;
		usedMask = usedMask->fPreviousMask.Get()) {
		if (!usedMask->fInCache)
			continue;

		// Only shape masks get into the cache
		ShapeAlphaMask* shapeMask = static_cast<ShapeAlphaMask*>(usedMask);
		fMasksByUse.Remove(shapeMask);
		fMasksByUse.Add(shapeMask);
	}
}


void
AlphaMaskCache::_RemoveMask(ShapeAlphaMask* mask)
{
	fShapeMasks.erase(ShapeMaskElement(mask->fShape, mask,
		mask->fPreviousContentNumber, mask->fFillRule, mask->fInverse));
	fMasksByUse.Remove(mask);

	_ReferencePreviousMasks(mask, false);
	mask->fInCache = false;
	if (mask->fIndirectCacheReferences == 0)
		_UpdateByteCount(mask);
	mask->ReleaseReference();
}


/*!	Has to be called when \a mask enters or leaves the cache: while it is there,
	it keeps its previous masks in memory, so these are counted, too (once).
*/
void
AlphaMaskCache::_ReferencePreviousMasks(AlphaMask* mask, bool reference)
{
	const int32 referenceModifier = reference ? 1 : -1;

	for (AlphaMask* lowerMask = mask->fPreviousMask.Get(); lowerMask != NULL;
		lowerMask = lowerMask->fPreviousMask.Get()) {
		uint32 oldReferences = lowerMask->fIndirectCacheReferences;
		lowerMask->fIndirectCacheReferences += referenceModifier;
		if (lowerMask->fInCache)
			continue;
		if (lowerMask->fIndirectCacheReferences == 0 || oldReferences == 0) {
			// We either newly referenced the mask for the first time, or
			// released the last reference
			_UpdateByteCount(lowerMask);
			fLowerMaskReferencedCount += referenceModifier;
		}
	}
}


/*!	Counts the bitmap of \a mask if the cache keeps it in memory, but only
	once for all masks that share it. Doing so reads the bitmap reference, so
	only the thread that draws with the mask may do it.
*/
void
AlphaMaskCache::_UpdateByteCount(AlphaMask* mask)
{
	if (mask->fCountedContentNumber != 0) {
		ContentCountMap::iterator it
			= fCountedContents.find(mask->fCountedContentNumber);
		if (--it->second == 0) {
			fCurrentCacheBytes -= mask->fCachedByteCount;
			fCountedContents.erase(it);
		}
		mask->fCountedContentNumber = 0;
	}
	if (mask->fInCache || mask->fIndirectCacheReferences > 0) {
		mask->fCountedContentNumber = mask->fContentNumber;
		mask->fCachedByteCount = mask->BitmapSize();
		if (++fCountedContents[mask->fCountedContentNumber] == 1)
			fCurrentCacheBytes += mask->fCachedByteCount;
	}
}


void
AlphaMaskCache::_PrintAndResetStatistics()
{
	debug_printf("AlphaMaskCache statistics: size=%" B_PRIuSIZE " bytes=%"
		B_PRIuSIZE " lower=%4" B_PRIu32 " total=%" B_PRIuSIZE " too_large=%4"
		B_PRIu32 " replaced=%4" B_PRIu32 " hit=%4" B_PRIu32 " miss=%4" B_PRIu32
		"\n", fShapeMasks.size(), fCurrentCacheBytes, fLowerMaskReferencedCount,
		fShapeMasks.size() + fLowerMaskReferencedCount, fTooLargeMaskCount,
		fMasksReplacedCount, fHitCount, fMissCount);
	fTooLargeMaskCount = 0;
	fMasksReplacedCount = 0;
	fHitCount = 0;
	fMissCount = 0;
}
