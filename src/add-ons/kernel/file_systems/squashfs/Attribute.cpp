/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "Attribute.h"

#include <stdio.h>
#include <string.h>

#include <KernelExport.h>
#include <TypeConstants.h>


static const char* const kPrefixes[] = { "user.", "trusted.", "security." };
static const char kHaikuPrefix[] = "user.haiku.";


/*!	Reads up to \a *_length bytes of the value at \a pos into \a buffer,
	which may be in user memory.
*/
status_t
Attribute::Read(Volume* volume, off_t pos, void* _buffer,
	size_t* _length) const
{
	if (pos < 0)
		return B_BAD_VALUE;
	if (pos >= size) {
		*_length = 0;
		return B_OK;
	}

	size_t length = min_c(*_length, (size_t)(size - pos));
	MetadataPosition position = value;
	status_t status = volume->ReadMetadata(position, NULL, pos);
	if (status != B_OK)
		return status;

	uint8* buffer = (uint8*)_buffer;
	uint8 chunk[256];
	for (size_t done = 0; done < length;) {
		size_t bytes = min_c(length - done, sizeof(chunk));
		status = volume->ReadMetadata(position, chunk, bytes);
		if (status != B_OK)
			return status;
		if (user_memcpy(buffer + done, chunk, bytes) != B_OK)
			return B_BAD_ADDRESS;
		done += bytes;
	}

	*_length = length;
	return B_OK;
}


AttributeIterator::AttributeIterator(Inode* inode)
	:
	fInode(inode)
{
	Rewind();
}


status_t
AttributeIterator::Rewind()
{
	fRemaining = 0;
	if (fInode->AttributeIndex() == SQUASHFS_INVALID_XATTR)
		return B_OK;

	status_t status = fInode->GetVolume()->GetAttributes(
		fInode->AttributeIndex(), &fPosition, &fRemaining);
	if (status != B_OK)
		fRemaining = 0;
	return status;
}


status_t
AttributeIterator::GetNext(Attribute& attribute)
{
	while (fRemaining > 0) {
		fRemaining--;
		bool usable;
		status_t status = _ReadEntry(attribute, usable);
		if (status != B_OK) {
			fRemaining = 0;
			return status;
		}
		if (usable)
			return B_OK;
	}
	return B_ENTRY_NOT_FOUND;
}


status_t
AttributeIterator::Find(const char* name, Attribute& attribute)
{
	status_t status = Rewind();
	while (status == B_OK) {
		status = GetNext(attribute);
		if (status == B_OK && strcmp(attribute.name, name) == 0)
			return B_OK;
	}
	return status;
}


/*!	Reads the key/value pair at fPosition and moves past it. \a usable is
	false for pairs Haiku cannot show (unknown prefix, name too long).
*/
status_t
AttributeIterator::_ReadEntry(Attribute& attribute, bool& usable)
{
	Volume* volume = fInode->GetVolume();
	usable = false;

	squashfs_xattr_key key;
	status_t status = volume->ReadMetadata(fPosition, &key, sizeof(key));
	if (status != B_OK)
		return status;
	uint16 type = B_LENDIAN_TO_HOST_INT16(key.type);
	uint16 nameSize = B_LENDIAN_TO_HOST_INT16(key.name_size);

	char name[B_ATTR_NAME_LENGTH];
	bool nameFits = nameSize < sizeof(name);
	status = volume->ReadMetadata(fPosition, nameFits ? name : NULL,
		nameSize);
	if (status != B_OK)
		return status;
	if (nameFits)
		name[nameSize] = '\0';

	uint32 size;
	status = volume->ReadMetadata(fPosition, &size, sizeof(size));
	if (status != B_OK)
		return status;
	size = B_LENDIAN_TO_HOST_INT32(size);

	if ((type & SQUASHFS_XATTR_VALUE_OUT_OF_LINE) != 0) {
		// a reference to a value stored with an earlier key
		uint64 reference;
		if (size != sizeof(reference))
			return B_BAD_DATA;
		status = volume->ReadMetadata(fPosition, &reference,
			sizeof(reference));
		if (status == B_OK) {
			status = volume->AttributeValuePosition(
				B_LENDIAN_TO_HOST_INT64(reference), &attribute.value);
		}
		if (status == B_OK) {
			status = volume->ReadMetadata(attribute.value, &size,
				sizeof(size));
		}
		if (status != B_OK)
			return status;
		size = B_LENDIAN_TO_HOST_INT32(size);
	} else {
		attribute.value = fPosition;
		status = volume->ReadMetadata(fPosition, NULL, size);
		if (status != B_OK)
			return status;
	}

	uint32 prefix = type & SQUASHFS_XATTR_PREFIX_MASK;
	if (!nameFits || prefix >= B_COUNT_OF(kPrefixes))
		return B_OK;

	char fullName[B_ATTR_NAME_LENGTH + 16];
	snprintf(fullName, sizeof(fullName), "%s%s", kPrefixes[prefix], name);

	const size_t haikuPrefixLength = sizeof(kHaikuPrefix) - 1;
	if (strncmp(fullName, kHaikuPrefix, haikuPrefixLength) == 0
		&& size >= sizeof(uint32)) {
		uint32 haikuType;
		status = volume->ReadMetadata(attribute.value, &haikuType,
			sizeof(haikuType));
		if (status != B_OK)
			return status;
		attribute.type = B_LENDIAN_TO_HOST_INT32(haikuType);
		attribute.size = size - sizeof(uint32);
		if (strlcpy(attribute.name, fullName + haikuPrefixLength,
				sizeof(attribute.name)) >= sizeof(attribute.name))
			return B_OK;
	} else {
		attribute.type = B_XATTR_TYPE;
		attribute.size = size;
		if (snprintf(attribute.name, sizeof(attribute.name), "linux.%s",
				fullName) >= (int)sizeof(attribute.name))
			return B_OK;
	}

	usable = true;
	return B_OK;
}
