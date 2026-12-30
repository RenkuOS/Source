/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "DirectoryIterator.h"

#include <string.h>


DirectoryIterator::DirectoryIterator(Inode* directory)
	:
	fDirectory(directory)
{
	Rewind();
}


void
DirectoryIterator::Rewind()
{
	fBlock = 0;
	fIndex = 0;
}


//!	Returns B_ENTRY_NOT_FOUND at the end of the directory.
status_t
DirectoryIterator::GetNext(char* name, size_t* _nameLength, ino_t* _id)
{
	if (fBlock >= fDirectory->Size())
		return B_ENTRY_NOT_FOUND;

	uint32 count;
	Entry entry;
	status_t status = _CountEntries(fBlock, &count);
	if (status == B_OK)
		status = _ReadEntry(fBlock, count, fIndex, entry);
	if (status != B_OK)
		return status;

	if (*_nameLength <= entry.length)
		return B_BUFFER_OVERFLOW;

	if (++fIndex >= count) {
		fBlock += fDirectory->GetVolume()->BlockSize();
		fIndex = 0;
	}

	memcpy(name, entry.name, entry.length + 1);
	*_nameLength = entry.length;
	*_id = entry.id;
	return B_OK;
}


status_t
DirectoryIterator::Lookup(const char* name, ino_t* _id) const
{
	// The entries are sorted over all blocks: first find the last block that
	// does not start behind the name, then search in it.
	const uint32 blockBits = fDirectory->GetVolume()->BlockBits();
	Entry entry;
	uint32 count;
	off_t block = -1;
	off_t low = 0;
	off_t high = fDirectory->Size() > 0
		? ((fDirectory->Size() - 1) >> blockBits) + 1 : 0;
	while (low < high) {
		off_t middle = low + (high - low) / 2;
		status_t status = _CountEntries(middle << blockBits, &count);
		if (status == B_OK)
			status = _ReadEntry(middle << blockBits, count, 0, entry);
		if (status != B_OK)
			return status;

		if (strcmp(entry.name, name) <= 0) {
			block = middle << blockBits;
			low = middle + 1;
		} else
			high = middle;
	}
	if (block < 0)
		return B_ENTRY_NOT_FOUND;

	status_t status = _CountEntries(block, &count);
	if (status != B_OK)
		return status;

	uint32 first = 0;
	uint32 end = count;
	while (first < end) {
		uint32 middle = first + (end - first) / 2;
		status = _ReadEntry(block, count, middle, entry);
		if (status != B_OK)
			return status;

		int compare = strcmp(entry.name, name);
		if (compare == 0) {
			*_id = entry.id;
			return B_OK;
		}
		if (compare < 0)
			first = middle + 1;
		else
			end = middle;
	}
	return B_ENTRY_NOT_FOUND;
}


//!	Returns the number of entries in the directory block at \a block.
status_t
DirectoryIterator::_CountEntries(off_t block, uint32* _count) const
{
	erofs_dirent entry;
	status_t status = fDirectory->ReadCached(block, &entry, sizeof(entry));
	if (status != B_OK)
		return status;

	// the names start right behind the last entry
	uint32 offset = B_LENDIAN_TO_HOST_INT16(entry.name_offset);
	if (offset < sizeof(entry) || offset % sizeof(entry) != 0)
		return B_BAD_DATA;

	*_count = offset / sizeof(entry);
	return B_OK;
}


status_t
DirectoryIterator::_ReadEntry(off_t block, uint32 count, uint32 index,
	Entry& entry) const
{
	uint32 blockLength = fDirectory->GetVolume()->BlockSize();
	if (fDirectory->Size() - block < (off_t)blockLength)
		blockLength = fDirectory->Size() - block;

	// a name ends where the next one starts
	erofs_dirent entries[2];
	const bool isLast = index + 1 == count;
	status_t status = fDirectory->ReadCached(block + index * sizeof(entries[0]),
		entries, isLast ? sizeof(entries[0]) : sizeof(entries));
	if (status != B_OK)
		return status;

	uint32 start = B_LENDIAN_TO_HOST_INT16(entries[0].name_offset);
	uint32 end = isLast ? blockLength
		: B_LENDIAN_TO_HOST_INT16(entries[1].name_offset);
	if (start >= end || end > blockLength)
		return B_BAD_DATA;

	// the last name may be followed by zero bytes
	size_t length = end - start;
	if (length > EROFS_NAME_LENGTH) {
		if (!isLast)
			return B_BAD_DATA;
		length = sizeof(entry.name);
	}
	status = fDirectory->ReadCached(block + start, entry.name, length);
	if (status != B_OK)
		return status;

	entry.length = strnlen(entry.name, length);
	if (entry.length == 0 || entry.length > EROFS_NAME_LENGTH
		|| (!isLast && entry.length != length)
		|| memchr(entry.name, '/', entry.length) != NULL)
		return B_BAD_DATA;

	entry.name[entry.length] = '\0';
	entry.id = erofs_vnode_id(B_LENDIAN_TO_HOST_INT64(entries[0].nid));
	return B_OK;
}
