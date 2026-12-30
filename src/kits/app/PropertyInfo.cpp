/*
 * Copyright 2001-2005 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Marc Flerackers (mflerackers@androme.be)
 */


#include <ByteOrder.h>
#include <DataIO.h>
#include <Message.h>
#include <PropertyInfo.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>


// The smallest flattened property: empty name and usage, extra data, and
// the terminators of the command, specifier, type and compound type lists.
static const int32 kMinFlatPropertySize = 2 + 5 * sizeof(int32);
// The smallest flattened value: kind, value, empty name and usage, extra data.
static const int32 kMinFlatValueSize = 3 * sizeof(int32) + 2;


template<typename Type>
static bool
read_value(BMemoryIO& data, Type& value, bool swap = false)
{
	if (data.Read(&value, sizeof(value)) != (ssize_t)sizeof(value))
		return false;

	if (swap) {
		if (sizeof(value) == sizeof(int16))
			value = (Type)B_SWAP_INT16((int16)value);
		else if (sizeof(value) == sizeof(int32))
			value = (Type)B_SWAP_INT32((int32)value);
	}
	return true;
}


//! Copies the NUL-terminated string at the current position of \a data.
static bool
read_string(BMemoryIO& data, const char* buffer, ssize_t size,
	const char*& _string)
{
	off_t position = data.Position();
	if (position < 0 || position >= size)
		return false;

	const char* start = buffer + position;
	const char* end = (const char*)memchr(start, '\0', size - position);
	if (end == NULL)
		return false;

	char* string = strdup(start);
	if (string == NULL)
		return false;

	_string = string;
	data.Seek(end - start + 1, SEEK_CUR);
	return true;
}


//! Reads a zero-terminated list of at most \a count values.
static bool
read_list(BMemoryIO& data, uint32* list, int32 count, bool swap)
{
	for (int32 i = 0; ; i++) {
		uint32 value;
		if (!read_value(data, value, swap))
			return false;
		if (value == 0)
			return true;
		if (i >= count)
			return false;
		list[i] = value;
	}
}


BPropertyInfo::BPropertyInfo(property_info* propertyInfo, value_info* valueInfo,
	bool freeOnDelete)
	:
	fPropInfo(propertyInfo),
	fValueInfo(valueInfo),
	fPropCount(0),
	fInHeap(freeOnDelete),
	fValueCount(0)
{
	if (fPropInfo != NULL) {
		while (fPropInfo[fPropCount].name)
			fPropCount++;
	}

	if (fValueInfo != NULL) {
		while (fValueInfo[fValueCount].name)
			fValueCount++;
	}
}


BPropertyInfo::~BPropertyInfo()
{
	FreeMem();
}


int32 BPropertyInfo::FindMatch(BMessage* message, int32 index,
	BMessage* specifier, int32 form, const char* property, void* data) const
{
	int32 propertyIndex = 0;

	while (fPropInfo != NULL && fPropInfo[propertyIndex].name != NULL) {
		property_info* propertyInfo = fPropInfo + propertyIndex;

		if (!strcmp(propertyInfo->name, property)
			&& FindCommand(message->what, index, propertyInfo)
			&& FindSpecifier(form, propertyInfo)) {
			if (data)
				*((uint32*)data) = propertyInfo->extra_data;

			return propertyIndex;
		}
		propertyIndex++;
	}

	return B_ERROR;
}


bool
BPropertyInfo::IsFixedSize() const
{
	return false;
}


type_code
BPropertyInfo::TypeCode() const
{
	return B_PROPERTY_INFO_TYPE;
}


ssize_t
BPropertyInfo::FlattenedSize() const
{
	size_t size = (2 * sizeof(int32)) + 1;

	if (fPropInfo) {
		// Main chunks
		for (int32 pi = 0; fPropInfo[pi].name != NULL; pi++) {
			size += strlen(fPropInfo[pi].name) + 1;

			if (fPropInfo[pi].usage)
				size += strlen(fPropInfo[pi].usage) + 1;
			else
				size += sizeof(char);

			size += sizeof(int32);

			for (int32 i = 0; i < 10 && fPropInfo[pi].commands[i] != 0; i++)
				size += sizeof(int32);
			size += sizeof(int32);

			for (int32 i = 0; i < 10 && fPropInfo[pi].specifiers[i] != 0; i++)
				size += sizeof(int32);
			size += sizeof(int32);
		}

		// Type chunks
		for (int32 pi = 0; fPropInfo[pi].name != NULL; pi++) {
			for (int32 i = 0; i < 10 && fPropInfo[pi].types[i] != 0; i++)
				size += sizeof(int32);
			size += sizeof(int32);

			for (int32 i = 0; i < 3
					&& fPropInfo[pi].ctypes[i].pairs[0].name != 0; i++) {
				for (int32 j = 0; j < 5
						&& fPropInfo[pi].ctypes[i].pairs[j].name != 0; j++) {
					size += strlen(fPropInfo[pi].ctypes[i].pairs[j].name) + 1;
					size += sizeof(int32);
				}
				size += sizeof(int32);
			}
			size += sizeof(int32);
		}
	}

	if (fValueInfo) {
		size += sizeof(int16);

		// Chunks
		for (int32 vi = 0; fValueInfo[vi].name != NULL; vi++) {
			size += sizeof(int32);
			size += sizeof(int32);

			size += strlen(fValueInfo[vi].name) + 1;

			if (fValueInfo[vi].usage)
				size += strlen(fValueInfo[vi].usage) + 1;
			else
				size += sizeof(char);

			size += sizeof(int32);
		}
	}

	return size;
}


status_t
BPropertyInfo::Flatten(void* buffer, ssize_t numBytes) const
{
	if (numBytes < FlattenedSize())
		return B_NO_MEMORY;

	if (buffer == NULL)
		return B_BAD_VALUE;

	BMemoryIO flatData(buffer, numBytes);

	char tmpChar = B_HOST_IS_BENDIAN;
	int32 tmpInt;

	flatData.Write(&tmpChar, sizeof(tmpChar));
	flatData.Write(&fPropCount, sizeof(fPropCount));
	tmpInt = 0x01 | (fValueInfo ? 0x2 : 0x0);
	flatData.Write(&tmpInt, sizeof(tmpInt));

	if (fPropInfo) {
		// Main chunks
		for (int32 pi = 0; fPropInfo[pi].name != NULL; pi++) {
			flatData.Write(fPropInfo[pi].name, strlen(fPropInfo[pi].name) + 1);
			if (fPropInfo[pi].usage != NULL) {
				flatData.Write(fPropInfo[pi].usage, strlen(fPropInfo[pi].usage)
					+ 1);
			} else {
				tmpChar = 0;
				flatData.Write(&tmpChar, sizeof(tmpChar));
			}

			flatData.Write(&fPropInfo[pi].extra_data,
				sizeof(fPropInfo[pi].extra_data));

			for (int32 i = 0; i < 10 && fPropInfo[pi].commands[i] != 0; i++) {
				flatData.Write(&fPropInfo[pi].commands[i],
					sizeof(fPropInfo[pi].commands[i]));
			}
			tmpInt = 0;
			flatData.Write(&tmpInt, sizeof(tmpInt));

			for (int32 i = 0; i < 10 && fPropInfo[pi].specifiers[i] != 0; i++) {
				flatData.Write(&fPropInfo[pi].specifiers[i],
					sizeof(fPropInfo[pi].specifiers[i]));
			}
			tmpInt = 0;
			flatData.Write(&tmpInt, sizeof(tmpInt));
		}

		// Type chunks
		for (int32 pi = 0; fPropInfo[pi].name != NULL; pi++) {
			for (int32 i = 0; i < 10 && fPropInfo[pi].types[i] != 0; i++) {
				flatData.Write(&fPropInfo[pi].types[i],
					sizeof(fPropInfo[pi].types[i]));
			}
			tmpInt = 0;
			flatData.Write(&tmpInt, sizeof(tmpInt));

			for (int32 i = 0; i < 3
					&& fPropInfo[pi].ctypes[i].pairs[0].name != 0; i++) {
				for (int32 j = 0; j < 5
						&& fPropInfo[pi].ctypes[i].pairs[j].name != 0; j++) {
					flatData.Write(fPropInfo[pi].ctypes[i].pairs[j].name,
						strlen(fPropInfo[pi].ctypes[i].pairs[j].name) + 1);
					flatData.Write(&fPropInfo[pi].ctypes[i].pairs[j].type,
						sizeof(fPropInfo[pi].ctypes[i].pairs[j].type));
				}
				tmpInt = 0;
				flatData.Write(&tmpInt, sizeof(tmpInt));
			}
			tmpInt = 0;
			flatData.Write(&tmpInt, sizeof(tmpInt));
		}
	}

	if (fValueInfo) {
		// Value Chunks
		flatData.Write(&fValueCount, sizeof(fValueCount));
		for (int32 vi = 0; fValueInfo[vi].name != NULL; vi++) {
			flatData.Write(&fValueInfo[vi].kind, sizeof(fValueInfo[vi].kind));
			flatData.Write(&fValueInfo[vi].value, sizeof(fValueInfo[vi].value));
			flatData.Write(fValueInfo[vi].name, strlen(fValueInfo[vi].name)
				+ 1);
			if (fValueInfo[vi].usage) {
				flatData.Write(fValueInfo[vi].usage,
					strlen(fValueInfo[vi].usage) + 1);
			} else {
				tmpChar = 0;
				flatData.Write(&tmpChar, sizeof(tmpChar));
			}
			flatData.Write(&fValueInfo[vi].extra_data,
				sizeof(fValueInfo[vi].extra_data));
		}
	}

	return B_OK;
}


bool
BPropertyInfo::AllowsTypeCode(type_code code) const
{
	return code == B_PROPERTY_INFO_TYPE;
}


status_t
BPropertyInfo::Unflatten(type_code code, const void* buffer,
	ssize_t numBytes)
{
	if (!AllowsTypeCode(code))
		return B_BAD_TYPE;

	if (buffer == NULL || numBytes < 0)
		return B_BAD_VALUE;

	FreeMem();

	// FreeMem() leaves arrays that we don't own alone; forget them, the
	// ones allocated below are ours
	fPropInfo = NULL;
	fValueInfo = NULL;
	fPropCount = 0;
	fValueCount = 0;
	fInHeap = true;

	BMemoryIO flatData(buffer, numBytes);
	const char* data = static_cast<const char*>(buffer);
	char tmpChar = B_HOST_IS_BENDIAN;
	int32 tmpInt;
	int32 flags;
	bool swapRequired;

	if (!read_value(flatData, tmpChar))
		goto badData;
	swapRequired = (tmpChar != B_HOST_IS_BENDIAN);

	if (!read_value(flatData, fPropCount, swapRequired)
		|| !read_value(flatData, flags, swapRequired)) {
		goto badData;
	}

	if ((flags & 1) == 0)
		fPropCount = 0;
	else {
		// Each property takes at least kMinFlatPropertySize bytes
		if (fPropCount < 0 || fPropCount
				> (numBytes - flatData.Position()) / kMinFlatPropertySize) {
			goto badData;
		}

		fPropInfo = static_cast<property_info *>(calloc(fPropCount + 1,
			sizeof(property_info)));
		if (fPropInfo == NULL)
			goto badData;

		// Main chunks
		for (int32 pi = 0; pi < fPropCount; pi++) {
			if (!read_string(flatData, data, numBytes, fPropInfo[pi].name)
				|| !read_string(flatData, data, numBytes,
					fPropInfo[pi].usage)
				|| !read_value(flatData, fPropInfo[pi].extra_data,
					swapRequired)
				|| !read_list(flatData, fPropInfo[pi].commands, 10,
					swapRequired)
				|| !read_list(flatData, fPropInfo[pi].specifiers, 10,
					swapRequired)) {
				goto badData;
			}
		}

		// Type chunks
		for (int32 pi = 0; pi < fPropCount; pi++) {
			if (!read_list(flatData, fPropInfo[pi].types, 10, swapRequired)
				|| !read_value(flatData, tmpInt)) {
				goto badData;
			}

			for (int32 i = 0; tmpInt != 0; i++) {
				if (i >= 3)
					goto badData;

				for (int32 j = 0; tmpInt != 0; j++) {
					if (j >= 5)
						goto badData;

					compound_type::field_pair& pair
						= fPropInfo[pi].ctypes[i].pairs[j];
					flatData.Seek(-(off_t)sizeof(tmpInt), SEEK_CUR);
					if (!read_string(flatData, data, numBytes, pair.name)
						|| !read_value(flatData, pair.type, swapRequired)
						|| !read_value(flatData, tmpInt)) {
						goto badData;
					}
				}
				if (!read_value(flatData, tmpInt))
					goto badData;
			}
		}
	}

	if (flags & 2) {
		if (!read_value(flatData, fValueCount, swapRequired))
			goto badData;

		// Each value takes at least kMinFlatValueSize bytes
		if (fValueCount
				> (numBytes - flatData.Position()) / kMinFlatValueSize) {
			goto badData;
		}

		fValueInfo = static_cast<value_info *>(calloc(fValueCount + 1,
			sizeof(value_info)));
		if (fValueInfo == NULL)
			goto badData;

		for (int32 vi = 0; vi < fValueCount; vi++) {
			int32 kind;
			if (!read_value(flatData, kind, swapRequired)
				|| !read_value(flatData, fValueInfo[vi].value, swapRequired)
				|| !read_string(flatData, data, numBytes, fValueInfo[vi].name)
				|| !read_string(flatData, data, numBytes,
					fValueInfo[vi].usage)
				|| !read_value(flatData, fValueInfo[vi].extra_data,
					swapRequired)) {
				goto badData;
			}
			fValueInfo[vi].kind = static_cast<value_kind>(kind);
		}
	}

	return B_OK;

badData:
	FreeMem();
	fPropCount = 0;
	fValueCount = 0;
	return B_BAD_DATA;
}


const property_info*
BPropertyInfo::Properties() const
{
	return fPropInfo;
}


const value_info*
BPropertyInfo::Values() const
{
	return fValueInfo;
}


int32
BPropertyInfo::CountProperties() const
{
	return fPropCount;
}


int32
BPropertyInfo::CountValues() const
{
	return fValueCount;
}


void
BPropertyInfo::PrintToStream() const
{
	printf("      property   commands                       types              "
		"     specifiers\n");
	printf("-------------------------------------------------------------------"
		"-------------\n");

	for (int32 pi = 0; fPropInfo[pi].name != 0; pi++) {
		// property
		printf("%14s", fPropInfo[pi].name);
		// commands
		for (int32 i = 0; i < 10 && fPropInfo[pi].commands[i] != 0; i++) {
			uint32 command = fPropInfo[pi].commands[i];

			printf("   %c%c%c%-28c", int(command & 0xFF000000) >> 24,
				int(command & 0xFF0000) >> 16, int(command & 0xFF00) >> 8,
				int(command) & 0xFF);
		}
		// types
		for (int32 i = 0; i < 10 && fPropInfo[pi].types[i] != 0; i++) {
			uint32 type = fPropInfo[pi].types[i];

			printf("%c%c%c%c", int(type & 0xFF000000) >> 24,
				int(type & 0xFF0000) >> 16, int(type & 0xFF00) >> 8,
					(int)type & 0xFF);
		}
		// specifiers
		for (int32 i = 0; i < 10 && fPropInfo[pi].specifiers[i] != 0; i++) {
			uint32 spec = fPropInfo[pi].specifiers[i];
			printf("%" B_PRIu32, spec);
		}
		printf("\n");
	}
}


bool
BPropertyInfo::FindCommand(uint32 what, int32 index,
	property_info* propertyInfo)
{
	bool result = false;

	if (propertyInfo->commands[0] == 0) {
		result = true;
	} else if (index == 0) {
		for (int32 i = 0; i < 10 && propertyInfo->commands[i] != 0; i++) {
			if (propertyInfo->commands[i] == what) {
				result = true;
				break;
			}
		}
	}

	return result;
}


bool
BPropertyInfo::FindSpecifier(uint32 form, property_info* propertyInfo)
{
	bool result = false;

	if (propertyInfo->specifiers[0] == 0) {
		result = true;
	} else {
		for (int32 i = 0; i < 10 && propertyInfo->specifiers[i] != 0; i++) {
			if (propertyInfo->specifiers[i] == form) {
				result = true;
				break;
			}
		}
	}

	return result;
}


void BPropertyInfo::_ReservedPropertyInfo1() {}
void BPropertyInfo::_ReservedPropertyInfo2() {}
void BPropertyInfo::_ReservedPropertyInfo3() {}
void BPropertyInfo::_ReservedPropertyInfo4() {}


BPropertyInfo::BPropertyInfo(const BPropertyInfo &)
{
}


BPropertyInfo&
BPropertyInfo::operator=(const BPropertyInfo &)
{
	return *this;
}


void
BPropertyInfo::FreeMem()
{
	int i, j, k;

	if (!fInHeap)
		return;

	if (fPropInfo != NULL) {
		for (i = 0; i < fPropCount; i++) {
			free((char *)fPropInfo[i].name);
			free((char *)fPropInfo[i].usage);

			for (j = 0; j < 3; j++) {
				for (k = 0; k < 5; k++) {
					if (fPropInfo[i].ctypes[j].pairs[k].name == NULL)
						break;

					free((char *)fPropInfo[i].ctypes[j].pairs[k].name);
				}

				if (fPropInfo[i].ctypes[j].pairs[0].name == NULL)
					break;
			}
		}
		free(fPropInfo);
		fPropInfo = NULL;
		fPropCount = 0;
	}

	if (fValueInfo != NULL) {
		for (i = 0; i < fValueCount; i++) {
			free((char *)fValueInfo[i].name);
			free((char *)fValueInfo[i].usage);
		}
		free(fValueInfo);
		fValueInfo = NULL;
		fValueCount = 0;
	}

	fInHeap = false;
}
