/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


/*!	Directories

	The entries of a small directory are in its inode. A larger one is a hash
	table with levels: level n has 2^n buckets of two blocks (four from level
	31 on). An entry can be in its bucket of any level; new ones go to the first
	level with room.
*/


#include "Inode.h"


/*!	A block, or the part of an inode, with entries. A name takes one or more
	slots of eight bytes; the entry of the first slot describes it.
	In this bitmap, the first bit of a byte is the least significant one.
*/
struct Inode::EntryArea {
	uint8*			bitmap;
	f2fs_dir_entry*	entries;
	uint8*			names;
	uint32			count;

	bool IsUsed(uint32 slot) const
	{
		return (bitmap[slot / 8] & (1 << (slot % 8))) != 0;
	}

	/*!	The number of slots of the entry at \a slot, or 0 if it is damaged. */
	uint32 SlotsOf(uint32 slot) const
	{
		const uint32 length = LE16(entries[slot].name_length);
		const uint32 slots = f2fs_units(length, F2FS_SLOT_LENGTH);
		if (length > F2FS_NAME_LENGTH || slots > count - slot)
			return 0;
		return slots;
	}

	const char* NameOf(uint32 slot) const
	{
		return (const char*)names + slot * F2FS_SLOT_LENGTH;
	}

	bool Find(const char* name, size_t length, uint32 hash, uint32& _slot) const
	{
		for (uint32 slot = 0; slot < count;) {
			const uint32 slots = IsUsed(slot) ? SlotsOf(slot) : 0;
			if (slots == 0) {
				slot++;
				continue;
			}
			if (LE32(entries[slot].hash) == hash
				&& LE16(entries[slot].name_length) == length
				&& memcmp(NameOf(slot), name, length) == 0) {
				_slot = slot;
				return true;
			}
			slot += slots;
		}
		return false;
	}

	bool FindRoom(uint32 slots, uint32& _slot) const
	{
		uint32 room = 0;
		for (uint32 slot = 0; slot < count; slot++) {
			room = IsUsed(slot) ? 0 : room + 1;
			if (room == slots) {
				_slot = slot + 1 - slots;
				return true;
			}
		}
		return false;
	}

	void SetTarget(uint32 slot, ino_t id, mode_t mode)
	{
		// the order of the types in the entries
		static const mode_t kTypes[] = { S_IFREG, S_IFDIR, S_IFCHR, S_IFBLK,
			S_IFIFO, S_IFSOCK, S_IFLNK };

		entries[slot].ino = LE32(id);
		entries[slot].type = 0;
		for (uint32 i = 0; i < B_COUNT_OF(kTypes); i++) {
			if ((mode & S_IFMT) == kTypes[i])
				entries[slot].type = i + 1;
		}
	}

	void Insert(uint32 slot, const char* name, size_t length, uint32 hash,
		ino_t id, mode_t mode)
	{
		const uint32 slots = f2fs_units(length, F2FS_SLOT_LENGTH);
		memset(names + slot * F2FS_SLOT_LENGTH, 0, slots * F2FS_SLOT_LENGTH);
		memcpy(names + slot * F2FS_SLOT_LENGTH, name, length);
		memset(&entries[slot], 0, slots * sizeof(f2fs_dir_entry));
		entries[slot].hash = LE32(hash);
		entries[slot].name_length = LE16(length);
		SetTarget(slot, id, mode);
		for (uint32 i = slot; i < slot + slots; i++)
			bitmap[i / 8] |= 1 << (i % 8);
	}

	void Remove(uint32 slot)
	{
		const uint32 slots = SlotsOf(slot);
		for (uint32 i = slot; i < slot + slots; i++)
			bitmap[i / 8] &= ~(1 << (i % 8));
	}

	bool IsEmpty() const
	{
		for (uint32 slot = 0; slot < count; slot++) {
			if (IsUsed(slot))
				return false;
		}
		return true;
	}
};


/*!	A reference to a block of a directory in the block cache. */
class Inode::DirectoryBlock {
public:
	DirectoryBlock(Volume* volume)
		:
		fCache(volume->BlockCache()),
		fData(NULL),
		fNumber(0)
	{
	}

	~DirectoryBlock()
	{
		Unset();
	}

	void SetTo(uint32 block, const void* data)
	{
		Unset();
		fNumber = block;
		fData = (f2fs_dir_block*)data;
	}

	void Unset()
	{
		if (fData != NULL)
			block_cache_put(fCache, fNumber);
		fData = NULL;
	}

	f2fs_dir_block* Data() const
	{
		return fData;
	}

	EntryArea Area() const
	{
		EntryArea area;
		area.bitmap = fData->bitmap;
		area.entries = fData->entries;
		area.names = fData->names[0];
		area.count = F2FS_ENTRIES_PER_BLOCK;
		return area;
	}

private:
	void*			fCache;
	f2fs_dir_block*	fData;
	uint32			fNumber;
};


static uint32
buckets_in_level(uint32 level, uint32 directoryLevel)
{
	return 1u << min_c(level + directoryLevel,
		F2FS_MAX_DIRECTORY_DEPTH / 2 - 1);
}


static uint32
blocks_per_bucket(uint32 level)
{
	return level < F2FS_MAX_DIRECTORY_DEPTH / 2 ? 2 : 4;
}


/*!	The first block of the bucket for \a hash in \a level. */
static uint64
bucket_start(uint32 level, uint32 directoryLevel, uint32 hash)
{
	uint64 block = 0;
	for (uint32 i = 0; i < level; i++) {
		block += (uint64)buckets_in_level(i, directoryLevel)
			* blocks_per_bucket(i);
	}
	return block + (uint64)(hash % buckets_in_level(level, directoryLevel))
		* blocks_per_bucket(level);
}


// #pragma mark -


status_t
Inode::Lookup(const char* name, ino_t* _id)
{
	if ((fFlags & F2FS_INODE_CASEFOLD) != 0) {
		// The entries are sorted by the hash of the folded name, which we
		// cannot compute. These are only on read-only volumes.
		uint32 position = 0;
		while (true) {
			char entry[F2FS_NAME_LENGTH + 1];
			size_t length = sizeof(entry);
			status_t status = GetNextEntry(position, entry, &length, _id);
			if (status != B_OK || strcmp(entry, name) == 0)
				return status;
		}
	}

	NodeBlock node(fVolume);
	DirectoryBlock block(fVolume);
	EntryArea area;
	uint32 slot;
	status_t status = _Find(name, false, node, block, area, slot);
	if (status == B_OK)
		*_id = LE32(area.entries[slot].ino);
	return status;
}


/*!	Gets the first entry from \a position on, and moves that behind it. If the
	name does not fit into \a *_length bytes, returns B_BUFFER_OVERFLOW and
	leaves the position as it is.
*/
status_t
Inode::GetNextEntry(uint32& position, char* name, size_t* _length, ino_t* _id)
{
	const uint32 end = blocks_for(fSize) * F2FS_ENTRIES_PER_BLOCK;

	while (position < end) {
		const uint32 blockIndex = position / F2FS_ENTRIES_PER_BLOCK;
		uint32 slot = position % F2FS_ENTRIES_PER_BLOCK;
		NodeBlock node(fVolume);
		DirectoryBlock block(fVolume);
		EntryArea area;
		status_t status;

		if ((fInline & F2FS_INLINE_DENTRY) != 0) {
			if (blockIndex > 0)
				break;
			status = node.SetTo(fID, fID);
			if (status != B_OK)
				return status;
			area = _InlineEntries(node);
		} else {
			// skip holes; there can be large ones
			file_io_vec vec;
			const off_t offset = (off_t)blockIndex * F2FS_BLOCK_SIZE;
			status = _Map(offset, min_c(fSize - offset,
				(off_t)1024 * F2FS_BLOCK_SIZE), vec);
			if (status == B_OK && vec.offset < 0) {
				position = (blockIndex
						+ f2fs_units(vec.length, F2FS_BLOCK_SIZE))
					* F2FS_ENTRIES_PER_BLOCK;
				continue;
			}
			if (status == B_OK)
				status = _GetDirectoryBlock(blockIndex, false, block);
			if (status != B_OK)
				return status;
			area = block.Area();
		}

		while (slot < area.count) {
			const uint32 slots = area.IsUsed(slot) ? area.SlotsOf(slot) : 0;
			if (slots == 0) {
				slot++;
				continue;
			}

			const size_t length = LE16(area.entries[slot].name_length);
			if (length >= *_length) {
				position = blockIndex * F2FS_ENTRIES_PER_BLOCK + slot;
				return B_BUFFER_OVERFLOW;
			}
			memcpy(name, area.NameOf(slot), length);
			name[length] = '\0';
			*_length = length;
			*_id = LE32(area.entries[slot].ino);
			position = blockIndex * F2FS_ENTRIES_PER_BLOCK + slot + slots;
			return B_OK;
		}
		position = (blockIndex + 1) * F2FS_ENTRIES_PER_BLOCK;
	}
	return B_ENTRY_NOT_FOUND;
}


/*!	Adds an entry; the caller has checked that there is none with this name.
	Nothing was changed if this returns B_FILE_TOO_LARGE: then all places for
	names with this hash are taken.
*/
status_t
Inode::AddEntry(const char* name, ino_t id, mode_t mode)
{
	const size_t length = strlen(name);
	const uint32 slots = f2fs_units(length, F2FS_SLOT_LENGTH);
	const uint32 hash = f2fs_name_hash(name, length);
	uint32 slot;

	if ((fInline & F2FS_INLINE_DENTRY) != 0) {
		NodeBlock node(fVolume);
		status_t status = node.SetTo(fID, fID);
		if (status == B_OK)
			status = node.MakeWritable();
		if (status != B_OK)
			return status;
		EntryArea area = _InlineEntries(node);
		if (area.FindRoom(slots, slot)) {
			area.Insert(slot, name, length, hash, id, mode);
			node.Unset();
			Touch(true);
			return WriteBack();
		}
		node.Unset();
		status = _MoveInlineEntries();
		if (status != B_OK)
			return status;
	}

	for (uint32 level = 0; level < F2FS_MAX_DIRECTORY_DEPTH; level++) {
		const uint64 start = bucket_start(level, fLevel, hash);
		for (uint64 index = start; index < start + blocks_per_bucket(level);
				index++) {
			if (index >= kMaxDirectoryBlocks)
				return B_FILE_TOO_LARGE;

			DirectoryBlock block(fVolume);
			status_t status = _GetDirectoryBlock(index, false, block);
			if (status == B_OK && !block.Area().FindRoom(slots, slot))
				continue;
			if (status == B_ENTRY_NOT_FOUND)
				slot = 0;
			else if (status != B_OK)
				return status;

			// this also creates the block if it is a hole
			block.Unset();
			status = _GetDirectoryBlock(index, true, block);
			if (status != B_OK)
				return status;
			block.Area().Insert(slot, name, length, hash, id, mode);
			fSize = max_c(fSize, (off_t)(index + 1) * F2FS_BLOCK_SIZE);
			fDepth = max_c(fDepth, level + 1);
			Touch(true);
			return WriteBack();
		}
	}
	return B_FILE_TOO_LARGE;
}


status_t
Inode::RemoveEntry(const char* name)
{
	NodeBlock node(fVolume);
	DirectoryBlock block(fVolume);
	EntryArea area;
	uint32 slot;
	uint32 blockIndex;
	status_t status = _Find(name, true, node, block, area, slot, &blockIndex);
	if (status != B_OK)
		return status;

	area.Remove(slot);
	const bool isEmpty = area.IsEmpty();
	node.Unset();
	block.Unset();

	if (isEmpty && (fInline & F2FS_INLINE_DENTRY) == 0) {
		uint32 index;
		uint32 count;
		status = _GetDataNode(blockIndex, false, node, index, count);
		if (status == B_OK)
			status = _FreeData(_Address(node, index));
		if (status == B_OK)
			status = _SetAddress(node, index, F2FS_NULL_ADDRESS);
		if (status != B_OK)
			return status;
		node.Unset();
	}
	Touch(true);
	return WriteBack();
}


/*!	Lets the entry \a name point to something else. */
status_t
Inode::ReplaceEntry(const char* name, ino_t id, mode_t mode)
{
	NodeBlock node(fVolume);
	DirectoryBlock block(fVolume);
	EntryArea area;
	uint32 slot;
	status_t status = _Find(name, true, node, block, area, slot);
	if (status != B_OK)
		return status;

	area.SetTarget(slot, id, mode);
	node.Unset();
	block.Unset();
	Touch(true);
	return WriteBack();
}


status_t
Inode::IsEmpty()
{
	uint32 position = 0;
	while (true) {
		char name[F2FS_NAME_LENGTH + 1];
		size_t length = sizeof(name);
		ino_t id;
		status_t status = GetNextEntry(position, name, &length, &id);
		if (status == B_ENTRY_NOT_FOUND)
			return B_OK;
		if (status != B_OK)
			return status;
		if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0)
			return B_DIRECTORY_NOT_EMPTY;
	}
}


// #pragma mark - private


Inode::EntryArea
Inode::_InlineEntries(const NodeBlock& node) const
{
	const uint32 kEntrySize = sizeof(f2fs_dir_entry) + F2FS_SLOT_LENGTH;
	uint8* data = _InlineData(node);

	// the bitmap is at the beginning, the rest at the end
	EntryArea area;
	area.count = _InlineSize() * 8 / (kEntrySize * 8 + 1);
	area.bitmap = data;
	area.entries = (f2fs_dir_entry*)(data + _InlineSize()
		- area.count * kEntrySize);
	area.names = data + _InlineSize() - area.count * F2FS_SLOT_LENGTH;
	return area;
}


/*!	Gets a block of the directory. If \a writable is set, it is created if it
	is a hole, and otherwise B_ENTRY_NOT_FOUND is returned for that.
*/
status_t
Inode::_GetDirectoryBlock(uint32 blockIndex, bool writable,
	DirectoryBlock& block)
{
	NodeBlock node(fVolume);
	uint32 index;
	uint32 count;
	status_t status = _GetDataNode(blockIndex, writable, node, index, count);
	if (status != B_OK)
		return status;

	void* cache = fVolume->BlockCache();
	uint32 address = _Address(node, index);
	const bool isHole = address == F2FS_NULL_ADDRESS
		|| address == F2FS_NEW_ADDRESS;
	if (!isHole && !fVolume->IsMainBlock(address))
		return B_BAD_DATA;

	const void* data = NULL;
	if (!writable) {
		if (isHole)
			return B_ENTRY_NOT_FOUND;
		data = block_cache_get(cache, address);
	} else if (!isHole && fVolume->GetSegments().IsFresh(address)) {
		data = block_cache_get_writable(cache, address,
			fVolume->CacheTransaction());
	} else {
		const uint32 oldAddress = address;
		status = _AllocateData(node, index, &address);
		if (status != B_OK)
			return status;
		data = block_cache_get_empty(cache, address,
			fVolume->CacheTransaction());
		if (data != NULL && !isHole) {
			const void* source = block_cache_get(cache, oldAddress);
			if (source == NULL) {
				block_cache_put(cache, address);
				return B_IO_ERROR;
			}
			memcpy((void*)data, source, F2FS_BLOCK_SIZE);
			block_cache_put(cache, oldAddress);
		}
	}
	if (data == NULL)
		return B_IO_ERROR;

	block.SetTo(address, data);
	return B_OK;
}


/*!	Finds the entry \a name. \a node or \a block keeps \a area valid. */
status_t
Inode::_Find(const char* name, bool writable, NodeBlock& node,
	DirectoryBlock& block, EntryArea& area, uint32& slot, uint32* _blockIndex)
{
	const size_t length = strlen(name);
	if (length > F2FS_NAME_LENGTH)
		return B_NAME_TOO_LONG;
	const uint32 hash = f2fs_name_hash(name, length);

	if ((fInline & F2FS_INLINE_DENTRY) != 0) {
		status_t status = node.SetTo(fID, fID);
		if (status == B_OK && writable)
			status = node.MakeWritable();
		if (status != B_OK)
			return status;
		area = _InlineEntries(node);
		return area.Find(name, length, hash, slot) ? B_OK : B_ENTRY_NOT_FOUND;
	}

	const uint64 end = blocks_for(fSize);
	for (uint32 level = 0; level < fDepth; level++) {
		const uint64 start = bucket_start(level, fLevel, hash);
		for (uint64 index = start; index < start + blocks_per_bucket(level)
				&& index < end; index++) {
			status_t status = _GetDirectoryBlock(index, false, block);
			if (status == B_ENTRY_NOT_FOUND)
				continue;
			if (status != B_OK)
				return status;
			area = block.Area();
			if (!area.Find(name, length, hash, slot))
				continue;

			if (writable) {
				block.Unset();
				status = _GetDirectoryBlock(index, true, block);
				if (status != B_OK)
					return status;
				area = block.Area();
			}
			if (_blockIndex != NULL)
				*_blockIndex = index;
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


/*!	Moves the entries from the inode to the first block. They can stay in the
	same slots there, and level 0 has only one bucket.
*/
status_t
Inode::_MoveInlineEntries()
{
	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status == B_OK)
		status = node.MakeWritable();
	if (status != B_OK)
		return status;

	uint8* copy = (uint8*)calloc(1, F2FS_BLOCK_SIZE);
	if (copy == NULL)
		return B_NO_MEMORY;
	MemoryDeleter copyDeleter(copy);
	f2fs_dir_block* newBlock = (f2fs_dir_block*)copy;

	EntryArea area = _InlineEntries(node);
	memcpy(newBlock->bitmap, area.bitmap, f2fs_units(area.count, 8));
	memcpy(newBlock->entries, area.entries,
		area.count * sizeof(f2fs_dir_entry));
	memcpy(newBlock->names, area.names, area.count * F2FS_SLOT_LENGTH);

	memset((uint32*)_InlineData(node) - 1, 0, _InlineSize() + 4);
	node.Unset();
	fInline &= ~F2FS_INLINE_DENTRY;
	if ((fInline & F2FS_INLINE_XATTR) == 0 && (fExtraAddresses == 0
			|| !fVolume->HasFeature(F2FS_FEATURE_FLEXIBLE_INLINE_XATTR))) {
		// the room for them only belonged to the inline entries
		fXattrAddresses = 0;
	}
	fDepth = 1;
	fSize = F2FS_BLOCK_SIZE;

	DirectoryBlock block(fVolume);
	status = _GetDirectoryBlock(0, true, block);
	if (status != B_OK)
		return status;
	memcpy(block.Data(), copy, F2FS_BLOCK_SIZE);
	return B_OK;
}
