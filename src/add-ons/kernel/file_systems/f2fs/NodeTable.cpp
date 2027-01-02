/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


#include "NodeTable.h"

#include "Volume.h"


#define ERROR(x...) dprintf("f2fs: " x)


NodeTable::NodeTable(Volume* volume)
	:
	fVolume(volume),
	fStart(0),
	fCount(0),
	fBitmap(NULL),
	fCheckpointBitmap(NULL),
	fBitmapSize(0),
	fNextFree(0)
{
	fJournal.count = 0;
}


NodeTable::~NodeTable()
{
	free(fBitmap);
}


/*!	\a bitmap must have \a bitmapSize bytes. */
status_t
NodeTable::Init(const uint8* bitmap, uint32 bitmapSize, uint32 nextFree,
	const f2fs_journal& journal)
{
	const f2fs_super_block& superBlock = fVolume->SuperBlock();
	const uint32 blocks = LE32(superBlock.segment_count_nat) / 2
		* F2FS_BLOCKS_PER_SEGMENT;
	if (bitmapSize < blocks / 8
		|| LE16(journal.count) > F2FS_NAT_JOURNAL_ENTRIES)
		return B_BAD_DATA;

	fBitmap = (uint8*)malloc(bitmapSize * 2);
	if (fBitmap == NULL)
		return B_NO_MEMORY;
	fCheckpointBitmap = fBitmap + bitmapSize;
	memcpy(fBitmap, bitmap, bitmapSize);
	memcpy(fCheckpointBitmap, bitmap, bitmapSize);

	fStart = LE32(superBlock.nat_address);
	fCount = blocks * F2FS_NAT_ENTRIES_PER_BLOCK;
	fBitmapSize = bitmapSize;
	fNextFree = nextFree;
	fJournal = journal;
	return B_OK;
}


/*!	Moves the entries the checkpoint kept in its journal to the table itself.
	New checkpoints are written with an empty journal.
*/
status_t
NodeTable::MergeJournal()
{
	const uint32 count = LE16(fJournal.count);
	fJournal.count = 0;

	for (uint32 i = 0; i < count; i++) {
		status_t status = Set(LE32(fJournal.nat[i].nid),
			fJournal.nat[i].entry);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


status_t
NodeTable::Get(uint32 nid, f2fs_nat_entry* _entry)
{
	if (nid == 0 || nid >= fCount)
		return B_BAD_DATA;

	for (uint32 i = LE16(fJournal.count); i-- > 0;) {
		if (LE32(fJournal.nat[i].nid) == nid) {
			*_entry = fJournal.nat[i].entry;
			return B_OK;
		}
	}

	const uint32 index = nid / F2FS_NAT_ENTRIES_PER_BLOCK;
	const uint32 address = _Address(index, f2fs_test_bit(fBitmap, index));
	const void* block = block_cache_get(fVolume->BlockCache(), address);
	if (block == NULL)
		return B_IO_ERROR;

	*_entry = ((const f2fs_nat_entry*)block)[
		nid % F2FS_NAT_ENTRIES_PER_BLOCK];
	block_cache_put(fVolume->BlockCache(), address);
	return B_OK;
}


status_t
NodeTable::Set(uint32 nid, const f2fs_nat_entry& entry)
{
	if (nid == 0 || nid >= fCount)
		return B_BAD_DATA;

	void* cache = fVolume->BlockCache();
	const uint32 index = nid / F2FS_NAT_ENTRIES_PER_BLOCK;
	const bool second = f2fs_test_bit(fBitmap, index);
	void* block;

	if (second == f2fs_test_bit(fCheckpointBitmap, index)) {
		// the first change since the checkpoint
		const uint32 from = _Address(index, second);
		const void* source = block_cache_get(cache, from);
		if (source == NULL)
			return B_IO_ERROR;
		block = block_cache_get_empty(cache, _Address(index, !second),
			fVolume->CacheTransaction());
		if (block != NULL)
			memcpy(block, source, F2FS_BLOCK_SIZE);
		block_cache_put(cache, from);
		if (block == NULL)
			return B_NO_MEMORY;

		if (second)
			f2fs_clear_bit(fBitmap, index);
		else
			f2fs_set_bit(fBitmap, index);
	} else {
		block = block_cache_get_writable(cache, _Address(index, second),
			fVolume->CacheTransaction());
		if (block == NULL)
			return B_NO_MEMORY;
	}

	((f2fs_nat_entry*)block)[nid % F2FS_NAT_ENTRIES_PER_BLOCK] = entry;
	block_cache_put(cache, _Address(index, f2fs_test_bit(fBitmap, index)));
	return B_OK;
}


/*!	Finds an unused node ID. The search goes round, so that an ID is not used
	again right after it was freed.
*/
status_t
NodeTable::FindFree(uint32* _nid)
{
	void* cache = fVolume->BlockCache();
	const uint32 first = LE32(fVolume->SuperBlock().root_ino) + 1;
	uint32 nid = fNextFree;

	// one block more, as the search can start in the middle of a block
	for (uint32 left = fCount / F2FS_NAT_ENTRIES_PER_BLOCK + 1; left > 0;
			left--) {
		if (nid < first || nid >= fCount)
			nid = first;

		const uint32 index = nid / F2FS_NAT_ENTRIES_PER_BLOCK;
		const uint32 address = _Address(index, f2fs_test_bit(fBitmap, index));
		const f2fs_nat_entry* entries
			= (const f2fs_nat_entry*)block_cache_get(cache, address);
		if (entries == NULL)
			return B_IO_ERROR;

		const uint32 end = (index + 1) * F2FS_NAT_ENTRIES_PER_BLOCK;
		while (nid < end
			&& entries[nid % F2FS_NAT_ENTRIES_PER_BLOCK].address != 0)
			nid++;
		block_cache_put(cache, address);

		if (nid < end) {
			*_nid = nid;
			fNextFree = nid + 1 < fCount ? nid + 1 : first;
			return B_OK;
		}
	}
	return B_DEVICE_FULL;
}


void
NodeTable::Committed()
{
	memcpy(fCheckpointBitmap, fBitmap, fBitmapSize);
}


/*!	The copies of a block are a segment apart. */
uint32
NodeTable::_Address(uint32 index, bool second) const
{
	return fStart + index / F2FS_BLOCKS_PER_SEGMENT * 2
			* F2FS_BLOCKS_PER_SEGMENT
		+ (second ? F2FS_BLOCKS_PER_SEGMENT : 0)
		+ index % F2FS_BLOCKS_PER_SEGMENT;
}


// #pragma mark - NodeBlock


/*!	Whether the node at \a offset in a file contains the addresses of data. */
static bool
is_direct_node(uint32 offset)
{
	const uint32 kDoubleIndirect = 5 + 2 * F2FS_ADDRESSES_PER_NODE;

	if (offset == F2FS_XATTR_NODE_OFFSET)
		return true;
	if (offset == 3 || offset == 4 + F2FS_ADDRESSES_PER_NODE
		|| offset == kDoubleIndirect)
		return false;
	return offset <= kDoubleIndirect
		|| (offset - kDoubleIndirect - 1) % (F2FS_ADDRESSES_PER_NODE + 1) != 0;
}


NodeBlock::NodeBlock(Volume* volume)
	:
	fVolume(volume),
	fNode(NULL),
	fID(0),
	fWritable(false)
{
}


NodeBlock::~NodeBlock()
{
	Unset();
}


/*!	Gets the node \a nid, which must be the one at \a offset in the file \a ino;
	the inode itself has the offset 0.
*/
status_t
NodeBlock::SetTo(uint32 nid, uint32 ino, uint32 offset)
{
	Unset();

	status_t status = fVolume->Nodes().Get(nid, &fEntry);
	if (status != B_OK)
		return status;

	const uint32 block = LE32(fEntry.address);
	if (block == F2FS_NULL_ADDRESS)
		return B_ENTRY_NOT_FOUND;
	if (!fVolume->IsMainBlock(block) || LE32(fEntry.ino) != ino) {
		ERROR("node %" B_PRIu32 " of inode %" B_PRIu32 " has a bad table "
			"entry\n", nid, ino);
		return B_BAD_DATA;
	}

	fNode = (f2fs_node*)block_cache_get(fVolume->BlockCache(), block);
	if (fNode == NULL)
		return B_IO_ERROR;
	fID = nid;

	if (LE32(fNode->footer.nid) != nid || LE32(fNode->footer.ino) != ino
		|| LE32(fNode->footer.flags) >> F2FS_NODE_OFFSET_SHIFT != offset
		|| (nid == ino) != (offset == 0)) {
		ERROR("node %" B_PRIu32 " of inode %" B_PRIu32 " is damaged\n", nid,
			ino);
		Unset();
		return B_BAD_DATA;
	}
	return B_OK;
}


/*!	Creates the node \a nid, which must be free. */
status_t
NodeBlock::SetToNew(uint32 nid, uint32 ino, uint32 offset, bool isDirectory)
{
	Unset();

	status_t status = fVolume->Nodes().Get(nid, &fEntry);
	if (status != B_OK)
		return status;
	if (fEntry.address != 0)
		return B_BAD_DATA;

	fID = nid;
	fEntry.ino = LE32(ino);
	uint32 block;
	status = _Allocate(offset, isDirectory, &block);
	if (status != B_OK)
		return status;

	fNode->footer.nid = LE32(nid);
	fNode->footer.ino = LE32(ino);
	fNode->footer.flags = LE32((offset << F2FS_NODE_OFFSET_SHIFT)
		| (isDirectory ? 0 : F2FS_NODE_COLD));
	fVolume->AddNodes(1);
	return B_OK;
}


status_t
NodeBlock::MakeWritable()
{
	if (fWritable)
		return B_OK;

	void* cache = fVolume->BlockCache();
	const uint32 oldBlock = LE32(fEntry.address);

	if (fVolume->GetSegments().IsFresh(oldBlock)) {
		f2fs_node* node = (f2fs_node*)block_cache_get_writable(cache, oldBlock,
			fVolume->CacheTransaction());
		if (node == NULL)
			return B_NO_MEMORY;
		block_cache_put(cache, oldBlock);
			// the read-only reference
		fNode = node;
		fWritable = true;
		return B_OK;
	}

	const f2fs_node* oldNode = fNode;
	const uint32 flags = LE32(oldNode->footer.flags);
	uint32 block;
	status_t status = _Allocate(flags >> F2FS_NODE_OFFSET_SHIFT,
		(flags & F2FS_NODE_COLD) == 0, &block);
	if (status == B_OK) {
		memcpy(fNode, oldNode, F2FS_BLOCK_SIZE);

		// What Linux needs to find nodes that were synced after a checkpoint.
		// We always write a checkpoint instead, so make sure that it never
		// takes this block for one of these.
		fNode->footer.flags &= LE32(F2FS_NODE_COLD
			| (F2FS_XATTR_NODE_OFFSET << F2FS_NODE_OFFSET_SHIFT));
		fNode->footer.checkpoint_version = 0;
		fNode->footer.next_address = 0;

		fVolume->GetSegments().Free(oldBlock);
	}
	block_cache_put(cache, oldBlock);
	return status;
}


/*!	Deletes the node. */
status_t
NodeBlock::Free()
{
	const uint32 nid = fID;
	fVolume->GetSegments().Free(LE32(fEntry.address));
	fVolume->AddNodes(-1);

	f2fs_nat_entry entry = fEntry;
	Unset();
	entry.version++;
	entry.ino = 0;
	entry.address = 0;
	return fVolume->Nodes().Set(nid, entry);
}


void
NodeBlock::Unset()
{
	if (fNode == NULL)
		return;

	if (fWritable)
		_UpdateChecksum();
	block_cache_put(fVolume->BlockCache(), LE32(fEntry.address));
	fNode = NULL;
	fWritable = false;
}


/*!	Points fNode to a new, empty block, and the table to that. */
status_t
NodeBlock::_Allocate(uint32 offset, bool isDirectory, uint32* _block)
{
	int32 type = F2FS_COLD_NODE;
	if (is_direct_node(offset))
		type = isDirectory ? F2FS_HOT_NODE : F2FS_WARM_NODE;

	fNode = NULL;
	status_t status = fVolume->GetSegments().Allocate(type, fID, 0, 0, _block);
	if (status != B_OK)
		return status;

	fEntry.address = LE32(*_block);
	status = fVolume->Nodes().Set(fID, fEntry);
	if (status != B_OK)
		return status;

	fNode = (f2fs_node*)block_cache_get_empty(fVolume->BlockCache(), *_block,
		fVolume->CacheTransaction());
	if (fNode == NULL)
		return B_NO_MEMORY;
	fWritable = true;
	return B_OK;
}


void
NodeBlock::_UpdateChecksum()
{
	f2fs_inode& inode = fNode->inode;
	const f2fs_inode_extra* extra = (const f2fs_inode_extra*)inode.addresses;
	if (fNode->footer.nid != fNode->footer.ino
		|| !fVolume->HasFeature(F2FS_FEATURE_INODE_CHECKSUM)
		|| (inode.inline_flags & F2FS_INLINE_EXTRA) == 0
		|| LE16(extra->size) < offsetof(f2fs_inode_extra, checksum) + 4)
		return;

	// The checksum covers the volume's UUID, the inode number, the generation,
	// and then the whole block with a checksum of 0.
	uint8* checksum = (uint8*)&extra->checksum;
	memset(checksum, 0, 4);
	uint32 crc = f2fs_checksum(0xffffffff, fVolume->SuperBlock().uuid, 16);
	crc = f2fs_checksum(crc, &fNode->footer.ino, 4);
	crc = f2fs_checksum(crc, &inode.generation, 4);
	crc = LE32(f2fs_checksum(crc, fNode, F2FS_BLOCK_SIZE));
	memcpy(checksum, &crc, 4);
}
