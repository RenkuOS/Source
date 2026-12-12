/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef ATTRIBUTE_H
#define ATTRIBUTE_H


#include <fs_attr.h>

#include "Inode.h"


/*!	An extended attribute as Haiku sees it. "user.haiku.<name>" xattrs, the
	form the Haiku build tools write, become attribute <name> with the type
	stored in their first four bytes. Other xattrs keep their name with a
	"linux." prefix (as in ext2) and get B_XATTR_TYPE.
*/
struct Attribute {
	char				name[B_ATTR_NAME_LENGTH];
	uint32				type;
	MetadataPosition	value;
	uint32				size;

	status_t			Read(Volume* volume, off_t pos, void* buffer,
							size_t* _length) const;
};


class AttributeIterator {
public:
								AttributeIterator(Inode* inode);

			status_t			Rewind();
			status_t			GetNext(Attribute& attribute);
				// B_ENTRY_NOT_FOUND at the end
			status_t			Find(const char* name, Attribute& attribute);

private:
			status_t			_ReadEntry(Attribute& attribute,
									bool& usable);

			Inode*				fInode;
			MetadataPosition	fPosition;
			uint32				fRemaining;
};


#endif	// ATTRIBUTE_H
