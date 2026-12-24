/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef DIRECTORY_ITERATOR_H
#define DIRECTORY_ITERATOR_H


#include <string.h>

#include "Inode.h"


//!	Walks the listing of a directory: ".", "..", then the stored entries.
class DirectoryIterator {
public:
	DirectoryIterator(Inode* directory)
		:
		fDirectory(directory)
	{
		Rewind();
	}

	status_t Rewind()
	{
		fIndex = 0;
		fRemaining = fDirectory->ListingSize();
		fHeaderEntries = 0;
		status_t status = fDirectory->ListingPosition(&fPosition);
		if (status != B_OK)
			fRemaining = 0;
		return status;
	}

	//!	Returns B_ENTRY_NOT_FOUND at the end of the directory.
	status_t GetNext(char* name, size_t* _nameLength, ino_t* _id)
	{
		size_t length;
		if (fIndex < 2) {
			const char* dotName = fIndex == 0 ? "." : "..";
			length = strlen(dotName);
			if (*_nameLength < length + 1)
				return B_BUFFER_OVERFLOW;

			strcpy(name, dotName);
			if (fIndex == 0 || fDirectory->GetParentID(_id) != B_OK) {
				// an unknown parent only gives ".." the wrong ID here;
				// lookup() still fails for it
				*_id = fDirectory->ID();
			}
		} else {
			MetadataPosition position = fPosition;
			uint32 remaining = fRemaining;
			uint32 headerEntries = fHeaderEntries;
			squashfs_directory_header header = fHeader;

			if (headerEntries == 0) {
				if (remaining < sizeof(header))
					return B_ENTRY_NOT_FOUND;
				status_t status = _Read(position, remaining, &header,
					sizeof(header));
				if (status != B_OK)
					return status;
				header.count = B_LENDIAN_TO_HOST_INT32(header.count);
				header.start = B_LENDIAN_TO_HOST_INT32(header.start);
				header.inode_number
					= B_LENDIAN_TO_HOST_INT32(header.inode_number);
				// the count is stored one less than the number of entries
				if (header.count > 255)
					return B_BAD_DATA;
				headerEntries = header.count + 1;
			}

			squashfs_directory_entry entry;
			status_t status = _Read(position, remaining, &entry,
				sizeof(entry));
			if (status != B_OK)
				return status;

			length = B_LENDIAN_TO_HOST_INT16(entry.name_size) + 1;
			if (length > SQUASHFS_MAX_NAME_LENGTH)
				return B_BAD_DATA;
			if (*_nameLength < length + 1)
				return B_BUFFER_OVERFLOW;

			status = _Read(position, remaining, name, length);
			if (status != B_OK)
				return status;
			name[length] = '\0';

			uint64 reference = ((uint64)header.start << 16)
				| B_LENDIAN_TO_HOST_INT16(entry.offset);
			*_id = squashfs_vnode_id(reference);

			fPosition = position;
			fRemaining = remaining;
			fHeaderEntries = headerEntries - 1;
			fHeader = header;
		}

		fIndex++;
		*_nameLength = length;
		return B_OK;
	}

	status_t Lookup(const char* name, ino_t* _id)
	{
		if (strcmp(name, ".") == 0) {
			*_id = fDirectory->ID();
			return B_OK;
		}
		if (strcmp(name, "..") == 0)
			return fDirectory->GetParentID(_id);

		fIndex = 2;
		char entryName[SQUASHFS_MAX_NAME_LENGTH + 1];
		while (true) {
			size_t length = sizeof(entryName);
			status_t status = GetNext(entryName, &length, _id);
			if (status != B_OK)
				return status;
			if (strcmp(entryName, name) == 0)
				return B_OK;
		}
	}

private:
	status_t _Read(MetadataPosition& position, uint32& remaining,
		void* buffer, size_t length)
	{
		if (remaining < length)
			return B_BAD_DATA;
		remaining -= length;
		return fDirectory->GetVolume()->ReadMetadata(position, buffer,
			length);
	}

	Inode*						fDirectory;
	uint32						fIndex;
	MetadataPosition			fPosition;
	uint32						fRemaining;
	uint32						fHeaderEntries;
	squashfs_directory_header	fHeader;
};


#endif	// DIRECTORY_ITERATOR_H
