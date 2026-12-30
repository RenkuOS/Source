/*
 * Copyright 2015 Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT license.
 */
#ifndef ALPHA_MASK_CACHE_H
#define ALPHA_MASK_CACHE_H

#include <map>
#include <set>

#include "ShapePrivate.h"
#include <Locker.h>
#include <kernel/OS.h>
#include <util/DoublyLinkedList.h>


class AlphaMask;
class ShapeAlphaMask;


class AlphaMaskCache {
private:
	enum {
		kMaxCacheBytes = 8 * 1024 * 1024 // 8 MiB
	};

public:
								AlphaMaskCache();
								~AlphaMaskCache();

	static	AlphaMaskCache*		Default();

			status_t			Put(ShapeAlphaMask* mask);
			ShapeAlphaMask*		Get(const shape_data& shape,
									AlphaMask* previousMask,
									int32 fillRule, bool inverse);

			void				Remove(AlphaMask* mask);

			void				Clear();

private:
			void				_MarkUsed(ShapeAlphaMask* mask);
			void				_RemoveMask(ShapeAlphaMask* mask);
			void				_ReferencePreviousMasks(AlphaMask* mask,
									bool reference);
			void				_UpdateByteCount(AlphaMask* mask);
			void				_PrintAndResetStatistics();

private:
	struct ShapeMaskElement {
		ShapeMaskElement(const shape_data* shape,
			ShapeAlphaMask* mask, int64 previousContentNumber,
			int32 fillRule, bool inverse)
			:
			fShape(shape),
			fFillRule(fillRule),
			fInverse(inverse),
			fMask(mask),
			fPreviousContentNumber(previousContentNumber)
		{
		}

		bool operator<(const ShapeMaskElement& other) const
		{
			if (fInverse != other.fInverse)
				return fInverse < other.fInverse;
			if (fFillRule != other.fFillRule)
				return fFillRule < other.fFillRule;
			if (fPreviousContentNumber != other.fPreviousContentNumber)
				return fPreviousContentNumber < other.fPreviousContentNumber;

			// compare shapes
			if (fShape->ptCount != other.fShape->ptCount)
				return fShape->ptCount < other.fShape->ptCount;
			if (fShape->opCount != other.fShape->opCount)
				return fShape->opCount < other.fShape->opCount;
			int diff = memcmp(fShape->ptList, other.fShape->ptList,
				fShape->ptSize);
			if (diff != 0)
				return diff < 0;
			diff = memcmp(fShape->opList, other.fShape->opList,
				fShape->opSize);
			if (diff != 0)
				return diff < 0;

			// equal
			return false;
		}

		const shape_data*	fShape;
		int32				fFillRule;
		bool				fInverse;
		ShapeAlphaMask*		fMask;
		int64				fPreviousContentNumber;
	};

private:
	typedef std::set<ShapeMaskElement> ShapeMaskSet;
	typedef DoublyLinkedList<ShapeAlphaMask> ShapeMaskList;
	typedef std::map<int64, int32> ContentCountMap;

	static	AlphaMaskCache		sDefaultInstance;

			BLocker				fLock;

			size_t				fCurrentCacheBytes;
			ContentCountMap		fCountedContents;
									// number of masks that are counted
									// for each content, as they share it
			ShapeMaskSet		fShapeMasks;
			ShapeMaskList		fMasksByUse;
									// the same masks, the one that was
									// used longest ago is the first

			// Statistics counters
			uint32				fTooLargeMaskCount;
			uint32				fMasksReplacedCount;
			uint32				fHitCount;
			uint32				fMissCount;
			uint32				fLowerMaskReferencedCount;
};


#endif // ALPHA_MASK_CACHE_H
