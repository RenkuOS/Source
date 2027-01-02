/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


#include "Segments.h"

#include "Volume.h"


#define ERROR(x...) dprintf("f2fs: " x)


// what an operation that frees space may need for itself
static const uint32 kUrgentNodes = 16;
static const uint32 kUrgentData = 6;


Segments::Segments(Volume* volume)
	:
	fVolume(volume),
	fMainStart(0),
	fCount(0),
	fReserve(0),
	fMaps(NULL),
	fValid(NULL),
	fUsed(NULL),
	fTypes(NULL),
	fTimes(NULL),
	fDirty(NULL),
	fFreeSegments(0),
	fFreedBlocks(0),
	fReservedData(0),
	fTime(0),
	fSummaries(NULL)
{
	fRoom[0] = fRoom[1] = 0;
}


Segments::~Segments()
{
	free(fMaps);
	free(fValid);
	free(fUsed);
	free(fTypes);
	free(fTimes);
	free(fDirty);
	free(fSummaries);
}


/*!	Takes over \a summaries, those of the current segments, in any case. */
status_t
Segments::Init(const f2fs_checkpoint& checkpoint, const uint8* bitmap,
	f2fs_summary_block* summaries)
{
	fSummaries = summaries;

	const f2fs_super_block& superBlock = fVolume->SuperBlock();
	fMainStart = LE32(superBlock.main_address);
	fCount = LE32(superBlock.segment_count_main);
	fReserve = max_c(LE32(checkpoint.reserved_segment_count),
		(uint32)F2FS_SEGMENT_TYPES);

	fMaps = (uint8*)malloc((size_t)fCount * 2 * kMapSize);
	fValid = (uint16*)calloc(fCount, sizeof(uint16));
	fUsed = (uint16*)calloc(fCount, sizeof(uint16));
	fTypes = (uint8*)calloc(fCount, sizeof(uint8));
	fTimes = (uint64*)calloc(fCount, sizeof(uint64));
	fDirty = (bool*)calloc(fCount, sizeof(bool));
	if (fMaps == NULL || fValid == NULL || fUsed == NULL || fTypes == NULL
		|| fTimes == NULL || fDirty == NULL)
		return B_NO_MEMORY;

	// The table has two copies; the bitmap tells for each block which of them
	// is current
	void* cache = fVolume->BlockCache();
	const uint32 sitStart = LE32(superBlock.sit_address);
	const uint32 sitBlocks = LE32(superBlock.segment_count_sit) / 2
		* F2FS_BLOCKS_PER_SEGMENT;
	for (uint32 segment = 0; segment < fCount;) {
		const uint32 index = segment / F2FS_SIT_ENTRIES_PER_BLOCK;
		const uint32 address = sitStart + index
			+ (f2fs_test_bit(bitmap, index) ? sitBlocks : 0);
		const f2fs_sit_entry* entries
			= (const f2fs_sit_entry*)block_cache_get(cache, address);
		if (entries == NULL)
			return B_IO_ERROR;

		status_t status = B_OK;
		for (uint32 i = 0; i < F2FS_SIT_ENTRIES_PER_BLOCK && segment < fCount
				&& status == B_OK; i++)
			status = _SetEntry(segment++, entries[i]);
		block_cache_put(cache, address);
		if (status != B_OK)
			return status;
	}

	// newer entries are in the journal; they go to the table with the next
	// checkpoint
	f2fs_journal& journal = fSummaries[F2FS_COLD_DATA].journal;
	const uint32 journalCount = LE16(journal.count);
	if (journalCount > F2FS_SIT_JOURNAL_ENTRIES)
		return B_BAD_DATA;
	for (uint32 i = 0; i < journalCount; i++) {
		const uint32 segment = LE32(journal.sit[i].segment);
		if (segment >= fCount)
			return B_BAD_DATA;
		status_t status = _SetEntry(segment, journal.sit[i].entry);
		if (status != B_OK)
			return status;
		fDirty[segment] = true;
	}

	for (int32 type = 0; type < F2FS_SEGMENT_TYPES; type++) {
		Current& current = fCurrent[type];
		const int32 log = type % F2FS_HOT_NODE;
		if (_Class(type) == 0) {
			current.segment = LE32(checkpoint.data_segment[log]);
			current.next = LE16(checkpoint.data_offset[log]);
		} else {
			current.segment = LE32(checkpoint.node_segment[log]);
			current.next = LE16(checkpoint.node_offset[log]);
		}
		current.reuse
			= checkpoint.allocation_type[type] == F2FS_ALLOCATE_REUSE;

		if (current.segment >= fCount
			|| current.next >= F2FS_BLOCKS_PER_SEGMENT
			|| f2fs_test_bit(_ValidMap(current.segment), current.next)
			|| (fValid[current.segment] > 0
				&& _Class(fTypes[current.segment]) != _Class(type))) {
			ERROR("current segment %" B_PRIu32 " is damaged\n",
				current.segment);
			return B_BAD_DATA;
		}
		for (int32 other = 0; other < type; other++) {
			if (fCurrent[other].segment == current.segment)
				return B_BAD_DATA;
		}
		fTypes[current.segment] = type;
		fDirty[current.segment] = true;
	}

	for (uint32 segment = 0; segment < fCount; segment++) {
		if (fUsed[segment] == 0 && !_IsCurrent(segment))
			fFreeSegments++;
		else {
			fRoom[_Class(fTypes[segment])]
				+= F2FS_BLOCKS_PER_SEGMENT - fUsed[segment];
		}
	}
	return B_OK;
}


/*!	Allocates a block for a node of its own (\a offset is 0), or for the data
	whose address is at \a offset in the node \a nid.
*/
status_t
Segments::Allocate(int32 type, uint32 nid, uint16 offset, uint8 version,
	uint32* _block)
{
	// if there is nothing left for this type, use the segment of another one
	// before a free one from the reserve
	const int32 first = _Class(type) * F2FS_HOT_NODE;
	for (int32 tries = 0; fCurrent[type].next == F2FS_BLOCKS_PER_SEGMENT;
			tries++) {
		status_t status = _SwitchSegment(type, tries == F2FS_HOT_NODE);
		if (status == B_OK)
			break;
		if (status != B_DEVICE_FULL || tries == F2FS_HOT_NODE)
			return status;
		type = first + (type + 1) % F2FS_HOT_NODE;
	}

	Current* current = &fCurrent[type];
	const uint32 segment = current->segment;
	const uint32 index = current->next;

	f2fs_summary& summary = fSummaries[type].entries[index];
	summary.nid = LE32(nid);
	summary.version = version;
	summary.offset = LE16(offset);

	f2fs_set_bit(_ValidMap(segment), index);
	fValid[segment]++;
	fUsed[segment]++;
	fTimes[segment] = fTime;
	fDirty[segment] = true;
	fRoom[_Class(type)]--;
	current->next = _FindFree(segment, index + 1);

	*_block = fMainStart + segment * F2FS_BLOCKS_PER_SEGMENT + index;
	return B_OK;
}


void
Segments::Free(uint32 block)
{
	const uint32 segment = (block - fMainStart) / F2FS_BLOCKS_PER_SEGMENT;
	const uint32 index = (block - fMainStart) % F2FS_BLOCKS_PER_SEGMENT;

	if (!f2fs_test_bit(_ValidMap(segment), index)) {
		// two owners for a block; do not let it be used for a third
		ERROR("block %" B_PRIu32 " is already free\n", block);
		fVolume->Fail(B_BAD_DATA);
		return;
	}

	f2fs_clear_bit(_ValidMap(segment), index);
	f2fs_set_bit(_CheckpointMap(segment), index);
		// not to be used again before the next checkpoint
	fValid[segment]--;
	fDirty[segment] = true;
	fFreedBlocks++;
}


bool
Segments::IsFresh(uint32 block) const
{
	const uint32 segment = (block - fMainStart) / F2FS_BLOCKS_PER_SEGMENT;
	const uint32 index = (block - fMainStart) % F2FS_BLOCKS_PER_SEGMENT;
	return f2fs_test_bit(_ValidMap(segment), index)
		&& !f2fs_test_bit(_CheckpointMap(segment), index);
}


/*!	Whether there is place for that many nodes and data blocks, next to what
	was reserved for data. Afterwards there must still be enough for a
	checkpoint, and unless this is \a urgent also for deleting something.
*/
bool
Segments::HasRoom(uint32 nodes, uint32 data, bool urgent) const
{
	if (!urgent) {
		nodes += kUrgentNodes;
		data += kUrgentData;
	}

	// A checkpoint needs a free block in the current segment of each type. If
	// that is full by then, another segment with holes will do, or a free one.
	uint32 reserve = 0;
	for (int32 first = 0; first < F2FS_SEGMENT_TYPES; first += F2FS_HOT_NODE) {
		const uint32 needed = _Class(first) == 0 ? data : nodes;
		uint32 otherRoom = fRoom[_Class(first)];
		uint32 full = 0;
		for (int32 type = first; type < first + F2FS_HOT_NODE; type++) {
			const uint32 room = (uint32)F2FS_BLOCKS_PER_SEGMENT
				- fUsed[fCurrent[type].segment];
			otherRoom -= room;
			if (room <= needed)
				full++;
		}

		// there are at least that many others with holes
		const uint32 taken = needed + (_Class(first) == 0 ? fReservedData : 0);
		const uint32 others = otherRoom > taken
			? f2fs_units(otherRoom - taken, F2FS_BLOCKS_PER_SEGMENT) : 0;
		if (full > others)
			reserve += full - others;
	}

	data += fReservedData;
	uint32 segments = 0;
	if (nodes > fRoom[1])
		segments += f2fs_units(nodes - fRoom[1], F2FS_BLOCKS_PER_SEGMENT);
	if (data > fRoom[0])
		segments += f2fs_units(data - fRoom[0], F2FS_BLOCKS_PER_SEGMENT);
	if (segments > 0 && !urgent)
		reserve = fReserve;

	return fFreeSegments >= segments + reserve;
}


/*!	Keeps room for data that will be written later. */
void
Segments::ReserveData(int32 count)
{
	if (count < 0 && fReservedData < (uint32)-count) {
		// the volume was damaged
		fReservedData = 0;
	} else
		fReservedData += count;
}


uint32
Segments::CountUsedBlocks() const
{
	uint32 count = 0;
	for (uint32 segment = 0; segment < fCount; segment++)
		count += fValid[segment];
	return count;
}


/*!	Writes the changed entries of the table to its other copy, and puts the
	state in \a checkpoint and \a bitmap.
*/
status_t
Segments::Flush(f2fs_checkpoint& checkpoint, uint8* bitmap, uint64 time)
{
	fTime = time;

	// a checkpoint must not refer to a full segment
	for (int32 type = 0; type < F2FS_SEGMENT_TYPES; type++) {
		if (fCurrent[type].next == F2FS_BLOCKS_PER_SEGMENT) {
			status_t status = _SwitchSegment(type, true);
			if (status != B_OK)
				return status;
		}
	}

	void* cache = fVolume->BlockCache();
	const f2fs_super_block& superBlock = fVolume->SuperBlock();
	const uint32 sitStart = LE32(superBlock.sit_address);
	const uint32 sitBlocks = LE32(superBlock.segment_count_sit) / 2
		* F2FS_BLOCKS_PER_SEGMENT;
	uint32 freeSegments = 0;

	for (uint32 first = 0; first < fCount;
			first += F2FS_SIT_ENTRIES_PER_BLOCK) {
		const uint32 end = min_c(first + F2FS_SIT_ENTRIES_PER_BLOCK, fCount);
		bool dirty = false;
		for (uint32 segment = first; segment < end; segment++) {
			dirty |= fDirty[segment];
			if (fValid[segment] == 0 && !_IsCurrent(segment))
				freeSegments++;
		}
		if (!dirty)
			continue;

		const uint32 index = first / F2FS_SIT_ENTRIES_PER_BLOCK;
		const bool second = f2fs_test_bit(bitmap, index);
		const uint32 address = sitStart + index + (second ? 0 : sitBlocks);
		f2fs_sit_entry* entries = (f2fs_sit_entry*)block_cache_get_empty(cache,
			address, fVolume->CacheTransaction());
		if (entries == NULL)
			return B_NO_MEMORY;

		for (uint32 segment = first; segment < end; segment++) {
			f2fs_sit_entry& entry = entries[segment - first];
			entry.valid_blocks = LE16(fValid[segment]
				| (fTypes[segment] << F2FS_SIT_TYPE_SHIFT));
			memcpy(entry.valid_map, _ValidMap(segment), kMapSize);
			entry.modification_time = LE64(fTimes[segment]);
		}
		block_cache_put(cache, address);

		if (second)
			f2fs_clear_bit(bitmap, index);
		else
			f2fs_set_bit(bitmap, index);
	}

	checkpoint.free_segment_count = LE32(freeSegments);
	for (int32 type = 0; type < F2FS_SEGMENT_TYPES; type++) {
		const Current& current = fCurrent[type];
		const int32 log = type % F2FS_HOT_NODE;
		if (_Class(type) == 0) {
			checkpoint.data_segment[log] = LE32(current.segment);
			checkpoint.data_offset[log] = LE16(current.next);
		} else {
			checkpoint.node_segment[log] = LE32(current.segment);
			checkpoint.node_offset[log] = LE16(current.next);
		}
		checkpoint.allocation_type[type] = current.reuse
			? F2FS_ALLOCATE_REUSE : F2FS_ALLOCATE_APPEND;

		f2fs_summary_block& summary = fSummaries[type];
		memset(&summary.journal, 0, sizeof(summary.journal));
		summary.type = _Class(type) == 0
			? F2FS_SUMMARY_DATA : F2FS_SUMMARY_NODE;
		summary.checksum = 0;
	}
	return B_OK;
}


/*!	A new checkpoint is on the disk: what it does not use is available. */
void
Segments::Committed()
{
	for (uint32 segment = 0; segment < fCount; segment++) {
		if (!fDirty[segment])
			continue;
		fDirty[segment] = false;

		memcpy(_CheckpointMap(segment), _ValidMap(segment), kMapSize);
		uint32& room = fRoom[_Class(fTypes[segment])];
		room += fUsed[segment] - fValid[segment];
		fUsed[segment] = fValid[segment];
		if (fUsed[segment] == 0 && !_IsCurrent(segment)) {
			room -= F2FS_BLOCKS_PER_SEGMENT;
			fFreeSegments++;
		}
	}
	fFreedBlocks = 0;

	for (int32 type = 0; type < F2FS_SEGMENT_TYPES; type++) {
		Current& current = fCurrent[type];
		if (current.reuse) {
			// a block in front of the next one may have become free
			current.next = _FindFree(current.segment, 0);
		}
	}
}


bool
Segments::_IsCurrent(uint32 segment) const
{
	for (int32 type = 0; type < F2FS_SEGMENT_TYPES; type++) {
		if (fCurrent[type].segment == segment)
			return true;
	}
	return false;
}


uint32
Segments::_FindFree(uint32 segment, uint32 start) const
{
	const uint8* valid = _ValidMap(segment);
	const uint8* checkpoint = _CheckpointMap(segment);
	while (start < F2FS_BLOCKS_PER_SEGMENT && (f2fs_test_bit(valid, start)
			|| f2fs_test_bit(checkpoint, start)))
		start++;
	return start;
}


/*!	Finds a new current segment for \a type: an empty one, or if there are not
	many left, the one of the same class with the most free blocks. If there is
	none, only uses the reserve if \a force is set.
*/
status_t
Segments::_SwitchSegment(int32 type, bool force)
{
	Current& current = fCurrent[type];
	const uint32 oldSegment = current.segment;
	uint32 found = fCount;

	if (fFreeSegments <= fReserve) {
		current.next = _FindFree(oldSegment, 0);
		if (current.next != F2FS_BLOCKS_PER_SEGMENT) {
			current.reuse = true;
			return B_OK;
		}

		uint32 used = F2FS_BLOCKS_PER_SEGMENT;
		for (uint32 segment = 0; segment < fCount; segment++) {
			if (fUsed[segment] > 0 && fUsed[segment] < used
				&& _Class(fTypes[segment]) == _Class(type)
				&& !_IsCurrent(segment)) {
				found = segment;
				used = fUsed[segment];
			}
		}
	}

	const bool reuse = found != fCount;
	if (!reuse) {
		if (fFreeSegments <= fReserve && !force)
			return B_DEVICE_FULL;
		for (uint32 i = 1; i < fCount; i++) {
			const uint32 segment = (oldSegment + i) % fCount;
			if (fUsed[segment] == 0 && !_IsCurrent(segment)) {
				found = segment;
				break;
			}
		}
		if (found == fCount)
			return B_DEVICE_FULL;
	}

	// store the summary of the old segment, and get that of the new one
	void* cache = fVolume->BlockCache();
	const uint32 ssaStart = LE32(fVolume->SuperBlock().ssa_address);
	f2fs_summary_block& summary = fSummaries[type];
	memset(&summary.journal, 0, sizeof(summary.journal));
	summary.type = _Class(type) == 0 ? F2FS_SUMMARY_DATA : F2FS_SUMMARY_NODE;
	summary.checksum = 0;

	void* block = block_cache_get_empty(cache, ssaStart + oldSegment,
		fVolume->CacheTransaction());
	if (block == NULL)
		return B_NO_MEMORY;
	memcpy(block, &summary, sizeof(summary));
	block_cache_put(cache, ssaStart + oldSegment);

	if (reuse) {
		const void* source = block_cache_get(cache, ssaStart + found);
		if (source == NULL)
			return B_IO_ERROR;
		memcpy(&summary, source, sizeof(summary));
		block_cache_put(cache, ssaStart + found);
	} else {
		memset(&summary, 0, sizeof(summary));
		fFreeSegments--;
		fRoom[_Class(type)] += F2FS_BLOCKS_PER_SEGMENT;
	}

	current.segment = found;
	current.next = _FindFree(found, 0);
	current.reuse = reuse;
	fTypes[found] = type;
	fDirty[found] = true;

	if (fUsed[oldSegment] == 0) {
		fRoom[_Class(type)] -= F2FS_BLOCKS_PER_SEGMENT;
		fFreeSegments++;
	}
	return B_OK;
}


status_t
Segments::_SetEntry(uint32 segment, const f2fs_sit_entry& entry)
{
	const uint32 valid = LE16(entry.valid_blocks) & F2FS_SIT_BLOCKS_MASK;
	uint32 type = LE16(entry.valid_blocks) >> F2FS_SIT_TYPE_SHIFT;

	uint32 count = 0;
	for (uint32 i = 0; i < F2FS_BLOCKS_PER_SEGMENT; i++) {
		if (f2fs_test_bit(entry.valid_map, i))
			count++;
	}
	if (type >= F2FS_SEGMENT_TYPES && valid == 0)
		type = F2FS_HOT_DATA;
	if (count != valid || type >= F2FS_SEGMENT_TYPES) {
		ERROR("segment %" B_PRIu32 " has a bad table entry\n", segment);
		return B_BAD_DATA;
	}

	memcpy(_ValidMap(segment), entry.valid_map, kMapSize);
	memcpy(_CheckpointMap(segment), entry.valid_map, kMapSize);
	fValid[segment] = fUsed[segment] = valid;
	fTypes[segment] = type;
	fTimes[segment] = LE64(entry.modification_time);
	return B_OK;
}
