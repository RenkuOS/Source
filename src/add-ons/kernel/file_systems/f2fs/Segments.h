/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef SEGMENTS_H
#define SEGMENTS_H


#include "f2fs.h"


class Volume;


/*!	Allocates the blocks of the main area; only used on writable volumes.

	Every type of block has a current segment that is filled from the beginning.
	When there are few free segments left, the holes in used segments are filled
	instead, so there is no need for a garbage collector.
*/
class Segments {
public:
								Segments(Volume* volume);
								~Segments();

			status_t			Init(const f2fs_checkpoint& checkpoint,
									const uint8* bitmap,
									f2fs_summary_block* summaries);

			// fails only if HasRoom() was not asked
			status_t			Allocate(int32 type, uint32 nid, uint16 offset,
									uint8 version, uint32* _block);
			void				Free(uint32 block);
			bool				IsFresh(uint32 block) const;
				// allocated after the last checkpoint?

			bool				HasRoom(uint32 nodes, uint32 data,
									bool urgent) const;
			bool				CheckpointFreesBlocks() const
									{ return fFreedBlocks > 0; }
			void				ReserveData(int32 count);

			uint32				CountUsedBlocks() const;

			// for Volume::Checkpoint()
			status_t			Flush(f2fs_checkpoint& checkpoint,
									uint8* bitmap, uint64 time);
			const f2fs_summary_block* Summaries() const { return fSummaries; }
			void				Committed();

private:
			struct Current {
				uint32	segment;
				uint32	next;
					// the next block to use, or F2FS_BLOCKS_PER_SEGMENT
				bool	reuse;
			};

			uint8*				_ValidMap(uint32 segment) const
									{ return fMaps + segment * 2 * kMapSize; }
			uint8*				_CheckpointMap(uint32 segment) const
									{ return _ValidMap(segment) + kMapSize; }
			bool				_IsCurrent(uint32 segment) const;
			uint32				_FindFree(uint32 segment, uint32 start) const;
			status_t			_SwitchSegment(int32 type, bool force);
			status_t			_SetEntry(uint32 segment,
									const f2fs_sit_entry& entry);
	static	int32				_Class(int32 type)
									{ return type >= F2FS_HOT_NODE ? 1 : 0; }

private:
	static	const uint32		kMapSize = F2FS_BLOCKS_PER_SEGMENT / 8;

			Volume*				fVolume;
			uint32				fMainStart;
			uint32				fCount;
			uint32				fReserve;

			// per segment
			uint8*				fMaps;
				// the used blocks now, and those that cannot be allocated
				// because of the last checkpoint
			uint16*				fValid;
			uint16*				fUsed;
				// number of blocks set in either map
			uint8*				fTypes;
			uint64*				fTimes;
			bool*				fDirty;

			uint32				fFreeSegments;
			uint32				fRoom[2];
				// free blocks in used segments, for data and nodes
			uint32				fFreedBlocks;
				// blocks the next checkpoint makes available
			uint32				fReservedData;
			uint64				fTime;

			Current				fCurrent[F2FS_SEGMENT_TYPES];
			f2fs_summary_block*	fSummaries;
				// of the current segments
};


#endif	// SEGMENTS_H
