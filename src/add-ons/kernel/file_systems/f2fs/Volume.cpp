/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


//!	Mounting a volume, and writing checkpoints


#include "Volume.h"

#include <file_systems/DeviceOpener.h>

#include "Inode.h"


#define INFORM(x...) dprintf("f2fs: " x)
#define ERROR(x...) dprintf("f2fs: " x)


static const bigtime_t kCommitInterval = 5000000;
	// how much work a crash or a pulled stick may cost
static const int32 kMaxChangedBlocks = 2048;
	// these stay in memory until the next checkpoint
static const uint32 kMaxOrphans = 8 * F2FS_ORPHANS_PER_BLOCK;


/*!	Whether \a segments segments from \a start on end where \a next is. */
static bool
area_ends_at(uint32 start, uint32 segments, uint32 next)
{
	return (uint64)start + (uint64)segments * F2FS_BLOCKS_PER_SEGMENT == next;
}


static bool
is_valid_super_block(const f2fs_super_block& superBlock)
{
	if (LE32(superBlock.magic) != F2FS_SUPER_MAGIC
		|| LE32(superBlock.log_block_size) != F2FS_BLOCK_SHIFT
		|| LE32(superBlock.log_blocks_per_segment) != F2FS_SEGMENT_SHIFT)
		return false;

	if ((LE32(superBlock.features) & F2FS_FEATURE_SUPER_CHECKSUM) != 0
		&& (LE32(superBlock.checksum_offset)
				!= offsetof(f2fs_super_block, checksum)
			|| f2fs_checksum(F2FS_SUPER_MAGIC, &superBlock,
					offsetof(f2fs_super_block, checksum))
				!= LE32(superBlock.checksum)))
		return false;

	const uint32 sitSegments = LE32(superBlock.segment_count_sit);
	const uint32 natSegments = LE32(superBlock.segment_count_nat);
	const uint32 mainSegments = LE32(superBlock.segment_count_main);
	const uint64 blocks = LE64(superBlock.block_count);

	return LE32(superBlock.segment_count_checkpoint) == 2
		&& sitSegments >= 2 && sitSegments % 2 == 0
		&& natSegments >= 2 && natSegments % 2 == 0
		&& (uint64)natSegments / 2 * F2FS_BLOCKS_PER_SEGMENT
			* F2FS_NAT_ENTRIES_PER_BLOCK <= UINT32_MAX
		&& mainSegments >= F2FS_SEGMENT_TYPES
		&& mainSegments <= (uint64)sitSegments / 2 * F2FS_BLOCKS_PER_SEGMENT
			* F2FS_SIT_ENTRIES_PER_BLOCK
		&& (mainSegments <= (uint64)LE32(superBlock.segment_count_ssa)
				* F2FS_BLOCKS_PER_SEGMENT
			|| (LE32(superBlock.features) & F2FS_FEATURE_READ_ONLY) != 0)
		&& LE32(superBlock.checkpoint_address) >= 2
		&& area_ends_at(LE32(superBlock.checkpoint_address), 2,
			LE32(superBlock.sit_address))
		&& area_ends_at(LE32(superBlock.sit_address), sitSegments,
			LE32(superBlock.nat_address))
		&& area_ends_at(LE32(superBlock.nat_address), natSegments,
			LE32(superBlock.ssa_address))
		&& area_ends_at(LE32(superBlock.ssa_address),
			LE32(superBlock.segment_count_ssa), LE32(superBlock.main_address))
		&& blocks < UINT32_MAX
		&& LE32(superBlock.main_address)
			+ (uint64)mainSegments * F2FS_BLOCKS_PER_SEGMENT <= blocks
		&& LE32(superBlock.checkpoint_payload) <= 16
		&& LE32(superBlock.root_ino) > 0;
}


Volume::Volume(fs_volume* volume)
	:
	fFSVolume(volume),
	fOpener(NULL),
	fDevice(-1),
	fBlockCache(NULL),
	fCacheTransaction(-1),
	fCheckpoint(NULL),
	fCheckpointStart(0),
	fVersion(0),
	fReadOnly(true),
	fFailed(false),
	fSegments(this),
	fNodes(this),
	fUserBlocks(0),
	fValidBlocks(0),
	fValidNodes(0),
	fValidInodes(0),
	fOrphans(NULL),
	fOrphanCount(0),
	fDirty(false),
	fMountTime(0),
	fElapsedTime(0),
	fCommitSem(-1),
	fCommitThread(-1)
{
	rw_lock_init(&fLock, "f2fs volume");
	rw_lock_init(&fIOLock, "f2fs i/o");
}


Volume::~Volume()
{
	if (fCacheTransaction >= 0) {
		// empty, unless Fail() was called
		cache_abort_transaction(fBlockCache, fCacheTransaction);
	}
	delete fOpener;
		// also deletes the block cache
	free(fCheckpoint);
	free(fOrphans);
	rw_lock_destroy(&fIOLock);
	rw_lock_destroy(&fLock);
}


/*static*/ status_t
Volume::Identify(int fd, f2fs_super_block* superBlock)
{
	// there is a copy in the second block
	for (off_t offset = F2FS_SUPER_OFFSET; offset < 2 * F2FS_BLOCK_SIZE;
			offset += F2FS_BLOCK_SIZE) {
		if (read_pos(fd, offset, superBlock, sizeof(f2fs_super_block))
				== (ssize_t)sizeof(f2fs_super_block)
			&& is_valid_super_block(*superBlock))
			return B_OK;
	}
	return B_BAD_DATA;
}


/*static*/ void
Volume::GetName(const f2fs_super_block& superBlock, char* buffer, size_t size)
{
	uint16 name[B_COUNT_OF(superBlock.volume_name)];
	memcpy(name, superBlock.volume_name, sizeof(name));
	size_t length = 0;
	while (length < B_COUNT_OF(name) && name[length] != 0)
		length++;

	ssize_t status = B_BAD_VALUE;
	if (length > 0)
		status = utf16le_to_utf8(name, length, buffer, size);
	if ((status < 0 && status != B_NAME_TOO_LONG) || buffer[0] == '\0')
		strlcpy(buffer, "F2FS Volume", size);
	for (char* slash = buffer; (slash = strchr(slash, '/')) != NULL;)
		*slash = '-';
}


status_t
Volume::Mount(const char* deviceName, uint32 flags)
{
	fOpener = new(std::nothrow) DeviceOpener(deviceName,
		(flags & B_MOUNT_READ_ONLY) != 0 ? O_RDONLY : O_RDWR);
	if (fOpener == NULL)
		return B_NO_MEMORY;
	fDevice = fOpener->Device();
	if (fDevice < B_OK)
		return fDevice;
	fReadOnly = fOpener->IsReadOnly();

	status_t status = Identify(fDevice, &fSuperBlock);
	if (status != B_OK) {
		ERROR("no valid super block\n");
		return status;
	}

	const uint32 features = LE32(fSuperBlock.features);
	if ((features & ~F2FS_FEATURES_READABLE) != 0
		|| fSuperBlock.devices[0].path[0] != '\0') {
		ERROR("features %#" B_PRIx32 "%s are not supported\n",
			features & ~F2FS_FEATURES_READABLE,
			fSuperBlock.devices[0].path[0] != '\0' ? ", several devices" : "");
		return B_NOT_SUPPORTED;
	}

	off_t deviceSize;
	status = fOpener->GetSize(&deviceSize);
	if (status != B_OK)
		return status;
	if (deviceSize / F2FS_BLOCK_SIZE < (off_t)LE64(fSuperBlock.block_count)) {
		ERROR("the volume is larger than the device\n");
		return B_BAD_DATA;
	}

	fBlockCache = fOpener->InitCache(LE64(fSuperBlock.block_count),
		F2FS_BLOCK_SIZE);
	if (fBlockCache == NULL)
		return B_ERROR;

	status = _ReadCheckpoint();
	if (status != B_OK) {
		ERROR("no valid checkpoint\n");
		return status;
	}

	const char* reason = NULL;
	const uint32 checkpointFlags = LE32(((f2fs_checkpoint*)fCheckpoint)->flags);
	if ((features & ~F2FS_FEATURES_WRITABLE) != 0)
		reason = "it uses features that can only be read";
	else if (LE32(fSuperBlock.segments_per_section) != 1)
		reason = "it has large sections";
	else if ((checkpointFlags & F2FS_CHECKPOINT_READ_ONLY_FLAGS) != 0)
		reason = "it needs to be checked, or uses a layout that can only be "
			"read";
	else if (!fReadOnly && _HasFsyncedNodes()) {
		reason = "it was not unmounted and has synced files to recover; mount "
			"it with Linux once";
	}
	if (!fReadOnly && reason != NULL) {
		INFORM("mounting read-only: %s\n", reason);
		fReadOnly = true;
	}

	// The journals are with the summaries of the segments that were being
	// written
	f2fs_summary_block* summaries = (f2fs_summary_block*)calloc(
		F2FS_SEGMENT_TYPES, sizeof(f2fs_summary_block));
	if (summaries == NULL)
		return B_NO_MEMORY;
	status = _ReadSummaries(summaries, !fReadOnly);

	const f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)fCheckpoint;
	uint8* bitmap = fCheckpoint + sizeof(f2fs_checkpoint);
	uint8* sitBitmap = fCheckpoint + F2FS_BLOCK_SIZE;
	if ((checkpointFlags & F2FS_CHECKPOINT_LARGE_NAT_BITMAP) != 0) {
		// follows the checksum; its size was checked
		bitmap += sizeof(uint32);
	} else if (fSuperBlock.checkpoint_payload == 0) {
		sitBitmap = bitmap;
		bitmap += LE32(checkpoint.sit_bitmap_size);
	}
	if (status == B_OK) {
		status = fNodes.Init(bitmap, LE32(checkpoint.nat_bitmap_size),
			LE32(checkpoint.next_free_nid),
			summaries[F2FS_HOT_DATA].journal);
	}
	if (status != B_OK || fReadOnly) {
		free(summaries);
		return status;
	}

	status = fSegments.Init(checkpoint, sitBitmap, summaries);
	if (status == B_BAD_DATA || (status == B_OK
			&& fSegments.CountUsedBlocks() > fValidBlocks)) {
		INFORM("mounting read-only: the volume is damaged\n");
		fReadOnly = true;
		return B_OK;
	}
	if (status != B_OK)
		return status;

	// for example by fallocate()
	fSegments.ReserveData(fValidBlocks - fSegments.CountUsedBlocks());

	fOrphans = (uint32*)malloc(kMaxOrphans * sizeof(uint32));
	if (fOrphans == NULL)
		return B_NO_MEMORY;

	fCacheTransaction = cache_start_transaction(fBlockCache);
	if (fCacheTransaction < 0)
		return fCacheTransaction;

	fMountTime = system_time();
	fElapsedTime = LE64(checkpoint.elapsed_time);

	if (LE16(summaries[F2FS_HOT_DATA].journal.count) > 0) {
		Transaction transaction(this);
		status = transaction.Start(0, 0, true);
		if (status == B_OK)
			status = fNodes.MergeJournal();
		if (status != B_OK)
			return status;
		transaction.Done();
	}
	if ((checkpointFlags & F2FS_CHECKPOINT_ORPHANS) != 0) {
		status = _DeleteOrphans();
		if (status != B_OK) {
			INFORM("mounting read-only: the deleted files that were still open "
				"could not be removed\n");
			fReadOnly = true;
			return B_OK;
		}
	}

#ifndef FS_SHELL
	fCommitSem = create_sem(0, "f2fs commit");
	if (fCommitSem < 0)
		return fCommitSem;
	fCommitThread = spawn_kernel_thread(&_CommitThread, "f2fs commit",
		B_LOW_PRIORITY, this);
	if (fCommitThread < 0) {
		delete_sem(fCommitSem);
		return fCommitThread;
	}
	resume_thread(fCommitThread);
#endif
	return B_OK;
}


status_t
Volume::Unmount()
{
#ifndef FS_SHELL
	if (fCommitThread >= 0) {
		delete_sem(fCommitSem);
		wait_for_thread(fCommitThread, NULL);
	}
#endif

	WriteLocker locker(fLock);
	status_t status = Checkpoint();

	// even without changes, reads can still be on their way
	WaitForIO();
	return status;
}


bool
Volume::IsMainBlock(uint32 block) const
{
	const uint32 start = LE32(fSuperBlock.main_address);
	return block >= start && (block - start) / F2FS_BLOCKS_PER_SEGMENT
		< LE32(fSuperBlock.segment_count_main);
}


/*!	Remembers a file that has no name anymore but is still open, so that it is
	deleted by the next mount if we do not get to it.
*/
status_t
Volume::AddOrphan(ino_t id)
{
	if (fOrphanCount == kMaxOrphans)
		return B_DEVICE_FULL;
	fOrphans[fOrphanCount++] = id;
	return B_OK;
}


void
Volume::RemoveOrphan(ino_t id)
{
	for (uint32 i = 0; i < fOrphanCount; i++) {
		if (fOrphans[i] == id) {
			fOrphans[i] = fOrphans[--fOrphanCount];
			return;
		}
	}
}


/*!	Something went wrong halfway a change. Do not write anymore, so that the
	last checkpoint stays valid.
*/
void
Volume::Fail(status_t status)
{
	if (!fFailed)
		ERROR("%s; the volume is not written to anymore\n", strerror(status));
	fFailed = true;
}


/*!	Waits until the running transfers are done. No new ones can start, as that
	needs the lock, which the caller holds for writing. Returns an error if the
	volume is not written to anymore.
*/
status_t
Volume::WaitForIO()
{
	rw_lock_write_lock(&fIOLock);
	rw_lock_write_unlock(&fIOLock);
	return fFailed ? B_IO_ERROR : B_OK;
}


/*!	Writes a new checkpoint if anything changed. Needs the write lock. */
status_t
Volume::Checkpoint()
{
	if (fReadOnly)
		return B_OK;
	if (fFailed)
		return B_IO_ERROR;
	if (!fDirty)
		return B_OK;

	// Blocks of files are written without the lock, but they must be on the
	// disk before a checkpoint refers to them.
	status_t status = WaitForIO();
	if (status != B_OK)
		return status;

	f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)fCheckpoint;
	const uint32 payload = LE32(fSuperBlock.checkpoint_payload);
	uint8* natBitmap = fCheckpoint + sizeof(f2fs_checkpoint);
	uint8* sitBitmap = fCheckpoint + F2FS_BLOCK_SIZE;
	if (payload == 0) {
		sitBitmap = natBitmap;
		natBitmap += LE32(checkpoint.sit_bitmap_size);
	}

	const uint64 time = fElapsedTime + (system_time() - fMountTime) / 1000000;
	status = fSegments.Flush(checkpoint, sitBitmap, time);
	if (status == B_OK) {
		status = cache_end_transaction(fBlockCache, fCacheTransaction, NULL,
			NULL);
	}
	if (status == B_OK) {
		// Not block_cache_sync(): that does not wait for blocks that are being
		// written in the background
		const int32 transaction = fCacheTransaction;
		fCacheTransaction = -1;
		status = cache_sync_transaction(fBlockCache, transaction);
	}
	if (status == B_OK) {
		fCacheTransaction = cache_start_transaction(fBlockCache);
		if (fCacheTransaction < 0)
			status = fCacheTransaction;
	}
	if (status != B_OK) {
		Fail(status);
		return status;
	}

	const uint64 version = fVersion + 1;
	const uint32 orphanBlocks
		= f2fs_units(fOrphanCount, F2FS_ORPHANS_PER_BLOCK);
	const uint32 summaryStart = 1 + payload + orphanBlocks;
	const uint32 total = summaryStart + F2FS_SEGMENT_TYPES + 1;

	checkpoint.version = LE64(version);
	checkpoint.valid_block_count = LE64(fValidBlocks);
	checkpoint.valid_node_count = LE32(fValidNodes);
	checkpoint.valid_inode_count = LE32(fValidInodes);
	checkpoint.next_free_nid = LE32(fNodes.NextFree());
	checkpoint.elapsed_time = LE64(time);
	checkpoint.total_block_count = LE32(total);
	checkpoint.summary_start = LE32(summaryStart);

	// Every checkpoint is marked as if the volume was unmounted: that tells
	// Linux that the summaries of the node segments are there, and that there
	// is nothing to recover behind it.
	checkpoint.flags = LE32(F2FS_CHECKPOINT_UNMOUNTED
		| F2FS_CHECKPOINT_CRC_RECOVERY
		| (fOrphanCount > 0 ? F2FS_CHECKPOINT_ORPHANS : 0));
	memcpy(natBitmap, fNodes.Bitmap(), fNodes.BitmapSize());

	const uint32 checksum = LE32(f2fs_checksum(F2FS_SUPER_MAGIC, fCheckpoint,
		F2FS_CHECKSUM_OFFSET));
	memcpy(fCheckpoint + F2FS_CHECKSUM_OFFSET, &checksum, sizeof(checksum));

	// There are two places for a checkpoint: use the one that the current
	// checkpoint is not in. The new one becomes valid with its last block.
	uint32 start = LE32(fSuperBlock.checkpoint_address);
	if (start == fCheckpointStart)
		start += F2FS_BLOCKS_PER_SEGMENT;
	status = _WriteBlocks(start, fCheckpoint, 1 + payload);

	if (status == B_OK && orphanBlocks > 0) {
		f2fs_orphan_block* orphans
			= (f2fs_orphan_block*)malloc(F2FS_BLOCK_SIZE);
		if (orphans == NULL)
			status = B_NO_MEMORY;
		for (uint32 i = 0; i < orphanBlocks && status == B_OK; i++) {
			const uint32 first = i * F2FS_ORPHANS_PER_BLOCK;
			const uint32 count = min_c(fOrphanCount - first,
				F2FS_ORPHANS_PER_BLOCK);
			memset(orphans, 0, F2FS_BLOCK_SIZE);
			for (uint32 j = 0; j < count; j++)
				orphans->ino[j] = LE32(fOrphans[first + j]);
			orphans->index = LE16(i + 1);
			orphans->count = LE16(orphanBlocks);
			orphans->entry_count = LE32(count);
			status = _WriteBlocks(start + 1 + payload + i, orphans, 1);
		}
		free(orphans);
	}

	if (status == B_OK) {
		status = _WriteBlocks(start + summaryStart, fSegments.Summaries(),
			F2FS_SEGMENT_TYPES);
	}
	if (status == B_OK) {
		ioctl(fDevice, B_FLUSH_DRIVE_CACHE);
		status = _WriteBlocks(start + total - 1, fCheckpoint, 1);
	}
	if (status != B_OK) {
		Fail(status);
		return status;
	}
	ioctl(fDevice, B_FLUSH_DRIVE_CACHE);

	fCheckpointStart = start;
	fVersion = version;
	fSegments.Committed();
	fNodes.Committed();
	fDirty = false;
	return B_OK;
}


// #pragma mark - private


/*!	Finds the newest of the two checkpoints that is complete. */
status_t
Volume::_ReadCheckpoint()
{
	const uint32 first = LE32(fSuperBlock.checkpoint_address);
	const size_t size
		= (1 + LE32(fSuperBlock.checkpoint_payload)) * F2FS_BLOCK_SIZE;

	for (uint32 i = 0; i < 2; i++) {
		uint8* buffer = (uint8*)malloc(size);
		if (buffer == NULL)
			return B_NO_MEMORY;

		const uint32 start = first + i * F2FS_BLOCKS_PER_SEGMENT;
		if (_ReadCheckpointPack(start, buffer) == B_OK
			&& (fCheckpoint == NULL
				|| LE64(((f2fs_checkpoint*)buffer)->version)
					> LE64(((f2fs_checkpoint*)fCheckpoint)->version))) {
			free(fCheckpoint);
			fCheckpoint = buffer;
			fCheckpointStart = start;
		} else
			free(buffer);
	}
	if (fCheckpoint == NULL)
		return B_BAD_DATA;

	const f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)fCheckpoint;
	fVersion = LE64(checkpoint.version);
	fUserBlocks = LE64(checkpoint.user_block_count);
	fValidBlocks = LE64(checkpoint.valid_block_count);
	fValidNodes = LE32(checkpoint.valid_node_count);
	fValidInodes = LE32(checkpoint.valid_inode_count);
	return B_OK;
}


/*!	Reads and checks the checkpoint at \a start. \a buffer has room for its
	first block and the payload.
*/
status_t
Volume::_ReadCheckpointPack(uint32 start, uint8* buffer)
{
	const uint32 payload = LE32(fSuperBlock.checkpoint_payload);
	const ssize_t size = (1 + payload) * F2FS_BLOCK_SIZE;
	if (read_pos(fDevice, (off_t)start * F2FS_BLOCK_SIZE, buffer, size) != size)
		return B_IO_ERROR;

	const f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)buffer;
	const bool large = (LE32(checkpoint.flags)
		& F2FS_CHECKPOINT_LARGE_NAT_BITMAP) != 0;
	const uint32 offset = LE32(checkpoint.checksum_offset);
	const uint32 total = LE32(checkpoint.total_block_count);
	const uint32 summaryStart = LE32(checkpoint.summary_start);
	const uint64 sitSize = LE32(checkpoint.sit_bitmap_size);
	const uint64 natSize = LE32(checkpoint.nat_bitmap_size);

	if (offset != (large ? sizeof(f2fs_checkpoint) : F2FS_CHECKSUM_OFFSET)
		|| total > F2FS_BLOCKS_PER_SEGMENT || summaryStart < 1 + payload
		|| total <= summaryStart
		|| LE64(checkpoint.user_block_count)
			> (uint64)LE32(fSuperBlock.segment_count_main)
				* F2FS_BLOCKS_PER_SEGMENT
		|| LE64(checkpoint.valid_block_count)
			> LE64(checkpoint.user_block_count))
		return B_BAD_DATA;

	uint32 checksum;
	memcpy(&checksum, buffer + offset, sizeof(checksum));
	uint32 crc = f2fs_checksum(F2FS_SUPER_MAGIC, buffer, offset);
	crc = f2fs_checksum(crc, buffer + offset + sizeof(uint32),
		F2FS_BLOCK_SIZE - offset - sizeof(uint32));
	if (crc != LE32(checksum))
		return B_BAD_DATA;

	// is there enough of the bitmaps?
	const uint64 room = F2FS_CHECKSUM_OFFSET - sizeof(f2fs_checkpoint);
	if (sitSize < LE32(fSuperBlock.segment_count_sit) / 2
			* F2FS_BLOCKS_PER_SEGMENT / 8)
		return B_BAD_DATA;
	if (large) {
		if (sitSize + natSize > room + (uint64)payload * F2FS_BLOCK_SIZE)
			return B_BAD_DATA;
	} else if (payload == 0) {
		if (sitSize + natSize > room)
			return B_BAD_DATA;
	} else if (natSize > room || sitSize > (uint64)payload * F2FS_BLOCK_SIZE)
		return B_BAD_DATA;

	// the last block is a copy of the first one, and was written after
	// everything else
	uint8* last = (uint8*)malloc(F2FS_BLOCK_SIZE);
	if (last == NULL)
		return B_NO_MEMORY;
	status_t status = B_OK;
	if (read_pos(fDevice, (off_t)(start + total - 1) * F2FS_BLOCK_SIZE, last,
			F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
		status = B_IO_ERROR;
	else if (memcmp(last, buffer, sizeof(f2fs_checkpoint)) != 0
		|| memcmp(last + offset, buffer + offset, sizeof(uint32)) != 0)
		status = B_BAD_DATA;
	free(last);
	return status;
}


/*!	Reads the summaries of the current segments, which contain the journals of
	the NAT and the SIT. Those of the nodes are only read if \a nodes is set.
*/
status_t
Volume::_ReadSummaries(f2fs_summary_block* summaries, bool nodes)
{
	const f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)fCheckpoint;
	const uint32 flags = LE32(checkpoint.flags);
	const bool hasNodes = (flags
		& (F2FS_CHECKPOINT_UNMOUNTED | F2FS_CHECKPOINT_FASTBOOT)) != 0;
	const uint32 total = LE32(checkpoint.total_block_count);
	const uint32 count = hasNodes ? F2FS_SEGMENT_TYPES : F2FS_HOT_NODE;

	uint8* block = (uint8*)malloc(F2FS_BLOCK_SIZE);
	if (block == NULL)
		return B_NO_MEMORY;
	MemoryDeleter blockDeleter(block);

	if ((flags & F2FS_CHECKPOINT_COMPACT_SUMMARY) != 0) {
		// first the journals, and then the used entries of the data segments
		uint32 next = fCheckpointStart + LE32(checkpoint.summary_start);
		const uint32 end = fCheckpointStart + total;
		if (read_pos(fDevice, (off_t)next++ * F2FS_BLOCK_SIZE, block,
				F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
			return B_IO_ERROR;
		memcpy(&summaries[F2FS_HOT_DATA].journal, block, F2FS_JOURNAL_SIZE);
		memcpy(&summaries[F2FS_COLD_DATA].journal, block + F2FS_JOURNAL_SIZE,
			F2FS_JOURNAL_SIZE);

		uint32 offset = 2 * F2FS_JOURNAL_SIZE;
		for (int32 type = 0; type < F2FS_HOT_NODE; type++) {
			uint32 entries = LE16(checkpoint.data_offset[type]);
			if (checkpoint.allocation_type[type] == F2FS_ALLOCATE_REUSE)
				entries = F2FS_BLOCKS_PER_SEGMENT;
			if (entries > F2FS_BLOCKS_PER_SEGMENT)
				return B_BAD_DATA;

			for (uint32 i = 0; i < entries; i++) {
				if (offset + sizeof(f2fs_summary)
						> F2FS_BLOCK_SIZE - F2FS_SUMMARY_FOOTER_SIZE) {
					if (next >= end)
						return B_BAD_DATA;
					if (read_pos(fDevice, (off_t)next++ * F2FS_BLOCK_SIZE,
							block, F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
						return B_IO_ERROR;
					offset = 0;
				}
				memcpy(&summaries[type].entries[i], block + offset,
					sizeof(f2fs_summary));
				offset += sizeof(f2fs_summary);
			}
		}
	} else {
		if (total < count + 2)
			return B_BAD_DATA;
		const ssize_t size = F2FS_HOT_NODE * F2FS_BLOCK_SIZE;
		if (read_pos(fDevice, (off_t)(fCheckpointStart + total - 1 - count)
				* F2FS_BLOCK_SIZE, summaries, size) != size)
			return B_IO_ERROR;
	}
	if (!nodes)
		return B_OK;

	if (hasNodes) {
		if (total < F2FS_HOT_NODE + 2)
			return B_BAD_DATA;
		const ssize_t size = F2FS_HOT_NODE * F2FS_BLOCK_SIZE;
		if (read_pos(fDevice, (off_t)(fCheckpointStart + total - 1
					- F2FS_HOT_NODE) * F2FS_BLOCK_SIZE,
				summaries + F2FS_HOT_NODE, size) != size)
			return B_IO_ERROR;
		return B_OK;
	}

	// the nodes themselves know who they are
	for (int32 log = 0; log < F2FS_HOT_NODE; log++) {
		const uint32 segment = LE32(checkpoint.node_segment[log]);
		if (segment >= LE32(fSuperBlock.segment_count_main))
			return B_BAD_DATA;
		const uint32 start = LE32(fSuperBlock.main_address)
			+ segment * F2FS_BLOCKS_PER_SEGMENT;
		for (uint32 i = 0; i < F2FS_BLOCKS_PER_SEGMENT; i++) {
			const f2fs_node* node
				= (const f2fs_node*)block_cache_get(fBlockCache, start + i);
			if (node == NULL)
				return B_IO_ERROR;
			summaries[F2FS_HOT_NODE + log].entries[i].nid = node->footer.nid;
			block_cache_put(fBlockCache, start + i);
		}
	}
	return B_OK;
}


/*!	Linux writes only the nodes of a file on fsync(), and finds them back by
	following a chain that starts where the checkpoint ended. We do not have
	that recovery, so look whether something would be lost without it.
*/
bool
Volume::_HasFsyncedNodes()
{
	const f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)fCheckpoint;
	const uint32 flags = LE32(checkpoint.flags);
	if ((flags & F2FS_CHECKPOINT_UNMOUNTED) != 0)
		return false;

	uint64 version = LE64(checkpoint.version);
	if ((flags & F2FS_CHECKPOINT_CRC_RECOVERY) != 0) {
		uint32 checksum;
		memcpy(&checksum, fCheckpoint + F2FS_CHECKSUM_OFFSET,
			sizeof(checksum));
		version |= (uint64)LE32(checksum) << 32;
	}

	const int32 log = F2FS_WARM_NODE - F2FS_HOT_NODE;
	const uint32 segment = LE32(checkpoint.node_segment[log]);
	if (segment >= LE32(fSuperBlock.segment_count_main))
		return true;
	uint32 block = LE32(fSuperBlock.main_address)
		+ segment * F2FS_BLOCKS_PER_SEGMENT
		+ LE16(checkpoint.node_offset[log]);

	// The chain of a damaged volume can be a circle. It then comes back to
	// \c seen, which moves on after 1, 2, 4, ... steps.
	uint32 seen = block;
	for (uint64 step = 1; IsMainBlock(block); step++) {
		const f2fs_node* node = (const f2fs_node*)block_cache_get(fBlockCache,
			block);
		if (node == NULL)
			return true;
		const bool valid = LE64(node->footer.checkpoint_version) == version;
		const bool synced = (LE32(node->footer.flags) & F2FS_NODE_FSYNC) != 0;
		const uint32 next = LE32(node->footer.next_address);
		block_cache_put(fBlockCache, block);

		if (!valid || next == block)
			return false;
		if (synced || next == seen)
			return true;
		if ((step & (step - 1)) == 0)
			seen = next;
		block = next;
	}
	return false;
}


/*!	Deletes the files that had no name but were still open when the checkpoint
	was written.
*/
status_t
Volume::_DeleteOrphans()
{
	const f2fs_checkpoint& checkpoint = *(f2fs_checkpoint*)fCheckpoint;
	const uint32 first = 1 + LE32(fSuperBlock.checkpoint_payload);
	const uint32 end = LE32(checkpoint.summary_start);
	const uint32 start = fCheckpointStart;
		// changes with the first checkpoint

	// all of them have to be in the next checkpoint again, until they are gone
	f2fs_orphan_block* block = (f2fs_orphan_block*)malloc(F2FS_BLOCK_SIZE);
	if (block == NULL)
		return B_NO_MEMORY;
	status_t status = B_OK;
	for (uint32 i = first; i < end && status == B_OK; i++) {
		if (read_pos(fDevice, (off_t)(start + i) * F2FS_BLOCK_SIZE, block,
				F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
			status = B_IO_ERROR;
		else if (LE32(block->entry_count) > F2FS_ORPHANS_PER_BLOCK)
			status = B_BAD_DATA;
		for (uint32 j = 0; status == B_OK && j < LE32(block->entry_count); j++)
			status = AddOrphan(LE32(block->ino[j]));
	}
	free(block);

	while (status == B_OK && fOrphanCount > 0) {
		const ino_t id = fOrphans[fOrphanCount - 1];
		Inode inode(this, id);
		status = inode.Init();
		if (status == B_OK)
			status = inode.Delete();
		if (status != B_OK) {
			ERROR("could not delete inode %" B_PRIdINO ": %s\n", id,
				strerror(status));
		}
	}
	return status;
}


/*!	Makes sure that blocks for \a nodes nodes and \a data data blocks can be
	allocated.
*/
status_t
Volume::_Reserve(uint32 nodes, uint32 data, bool urgent)
{
	if (fReadOnly)
		return B_READ_ONLY_DEVICE;
	if (fFailed)
		return B_IO_ERROR;

	// the first three node IDs cannot be used
	if (!urgent && (fValidBlocks + nodes + data > fUserBlocks
			|| fValidNodes + nodes + 3 > fNodes.CountNodes()))
		return B_DEVICE_FULL;

	if (cache_blocks_in_transaction(fBlockCache, fCacheTransaction)
			> kMaxChangedBlocks) {
		status_t status = Checkpoint();
		if (status != B_OK)
			return status;
	}
	if (!fSegments.HasRoom(nodes, data, urgent)) {
		if (!fSegments.CheckpointFreesBlocks())
			return B_DEVICE_FULL;
		status_t status = Checkpoint();
		if (status != B_OK)
			return status;
		if (!fSegments.HasRoom(nodes, data, urgent))
			return B_DEVICE_FULL;
	}
	fDirty = true;
	return B_OK;
}


status_t
Volume::_WriteBlocks(uint32 block, const void* buffer, uint32 count)
{
	const ssize_t size = count * F2FS_BLOCK_SIZE;
	const ssize_t written = write_pos(fDevice, (off_t)block * F2FS_BLOCK_SIZE,
		buffer, size);
	if (written < 0)
		return errno;
	return written == size ? B_OK : B_IO_ERROR;
}


/*static*/ status_t
Volume::_CommitThread(void* data)
{
#ifndef FS_SHELL
	Volume* volume = (Volume*)data;
	while (acquire_sem_etc(volume->fCommitSem, 1, B_RELATIVE_TIMEOUT,
			kCommitInterval) == B_TIMED_OUT) {
		if (!volume->fDirty)
			continue;
		WriteLocker locker(volume->fLock);
		volume->Checkpoint();
	}
#endif
	return B_OK;
}


// #pragma mark - Transaction


Transaction::Transaction(Volume* volume)
	:
	fVolume(volume),
	fStarted(false)
{
	rw_lock_write_lock(&fVolume->fLock);
}


Transaction::~Transaction()
{
	if (fStarted)
		fVolume->Fail(B_ERROR);
	rw_lock_write_unlock(&fVolume->fLock);
}


status_t
Transaction::Start(uint32 nodes, uint32 data, bool urgent)
{
	status_t status = fVolume->_Reserve(nodes, data, urgent);
	fStarted = status == B_OK;
	return status;
}
