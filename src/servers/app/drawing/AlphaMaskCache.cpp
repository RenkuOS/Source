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

	const size_t oldCacheBytes = fCurrentCacheBytes;

	ShapeMaskElement element(mask->fShape, mask, mask->fPreviousMask.Get(),
		mask->fInverse);
	std::pair<ShapeMaskSet::iterator, bool> inserted
		= fShapeMasks.insert(element);
	if (inserted.first->fMask != mask) {
		// There is an equal mask already
		return B_OK;
	}
	if (inserted.second) {
		mask->AcquireReference();
		mask->fInCache = true;
		_ReferencePreviousMasks(mask, true);
	}
	_UpdateByteCount(mask);

	// Do not empty the cache for a mask stack that can never fit
	if (fCurrentCacheBytes <= oldCacheBytes + kMaxCacheBytes) {
		for (ShapeMaskSet::iterator it = fShapeMasks.begin();
			it != fShapeMasks.end() && fCurrentCacheBytes > kMaxCacheBytes;) {

			if (it->fMask == mask
				|| atomic_get(&it->fMask->fNextMaskCount) > 0) {
				it++;
				continue;
			}

			_RemoveElement(it++);
			fMasksReplacedCount++;
		}
	}

	if (fCurrentCacheBytes > kMaxCacheBytes) {
		_RemoveElement(inserted.first);
		fTooLargeMaskCount++;
		return B_NO_MEMORY;
	}

	return B_OK;
}


ShapeAlphaMask*
AlphaMaskCache::Get(const shape_data& shape, AlphaMask* previousMask,
	bool inverse)
{
	AutoLocker<BLocker> locker(fLock);

#ifdef PRINT_ALPHA_MASK_CACHE_STATISTICS
	if (sAlphaMaskGetCount++ > 200) {
		_PrintAndResetStatistics();
		sAlphaMaskGetCount = 0;
	}
#endif

	ShapeMaskElement element(&shape, NULL, previousMask, inverse);
	ShapeMaskSet::iterator it = fShapeMasks.find(element);
 	if (it == fShapeMasks.end()) {
		fMissCount++;
		return NULL;
 	}
	fHitCount++;
	it->fMask->AcquireReference();
	return it->fMask;
}


void
AlphaMaskCache::Clear()
{
	AutoLocker<BLocker> locker(fLock);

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


void
AlphaMaskCache::_RemoveElement(ShapeMaskSet::iterator it)
{
	ShapeAlphaMask* mask = it->fMask;
	fShapeMasks.erase(it);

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


/*!	Counts the bitmap of \a mask if the cache keeps it in memory. Doing so reads
	the bitmap reference, so only the thread that draws with the mask may do it.
*/
void
AlphaMaskCache::_UpdateByteCount(AlphaMask* mask)
{
	fCurrentCacheBytes -= mask->fCachedByteCount;
	mask->fCachedByteCount = 0;
	if (mask->fInCache || mask->fIndirectCacheReferences > 0)
		mask->fCachedByteCount = mask->BitmapSize();
	fCurrentCacheBytes += mask->fCachedByteCount;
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
