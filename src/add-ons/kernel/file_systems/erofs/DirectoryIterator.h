/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef DIRECTORY_ITERATOR_H
#define DIRECTORY_ITERATOR_H


#include "Inode.h"


class DirectoryIterator {
public:
								DirectoryIterator(Inode* directory);

			void				Rewind();
			status_t			GetNext(char* name, size_t* _nameLength,
									ino_t* _id);
			status_t			Lookup(const char* name, ino_t* _id) const;

private:
			struct Entry {
				char			name[EROFS_NAME_LENGTH + 1];
				size_t			length;
				ino_t			id;
			};

			status_t			_CountEntries(off_t block,
									uint32* _count) const;
			status_t			_ReadEntry(off_t block, uint32 count,
									uint32 index, Entry& entry) const;

			Inode*				fDirectory;
			off_t				fBlock;
				// offset of the current directory block
			uint32				fIndex;
};


#endif	// DIRECTORY_ITERATOR_H
