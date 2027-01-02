/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef ATTRIBUTES_H
#define ATTRIBUTES_H


#include "Inode.h"


struct Attribute {
	char		name[B_ATTR_NAME_LENGTH];
	uint32		type;
	const uint8* data;
	size_t		size;
};


/*!	A copy of the extended attributes of an inode.

	Haiku's attributes are stored as "user.haiku.<name>", with the type in front
	of the value; the archives of squashfs and Linux tools do the same. All
	others show up as "linux.<full name>".
*/
class Attributes {
public:
								Attributes(Inode* inode);
								~Attributes();

			// these need the volume's lock
			status_t			Load();
			status_t			Store();

			status_t			GetNext(uint32& position,
									Attribute& attribute);
			status_t			Find(const char* name, Attribute& attribute);

			// B_DEVICE_FULL if there is no room for it in the inode
			status_t			Set(const char* name, uint32 type,
									const void* data, size_t size);
			status_t			Remove(const char* name);

private:
			status_t			_EntryAt(uint32 offset,
									const f2fs_xattr_entry*& entry,
									uint32& length) const;
			bool				_Read(const f2fs_xattr_entry* entry,
									Attribute& attribute) const;
			status_t			_Find(const char* name, Attribute& attribute,
									uint32& offset, uint32& length);

private:
			Inode*				fInode;
			uint8*				fBuffer;
			uint32				fInlineSize;
			uint32				fSize;
			uint32				fEnd;
									// of the last entry
};


#endif	// ATTRIBUTES_H
