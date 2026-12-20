/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INODE_H
#define INODE_H


#include <sys/stat.h>

#include "Volume.h"


class Inode {
public:
								Inode(Volume* volume, ino_t id);
								~Inode();

			status_t			Init();

			Volume*				GetVolume() const { return fVolume; }
			ino_t				ID() const { return fID; }
			mode_t				Mode() const { return fMode; }
			bool				IsDirectory() const { return S_ISDIR(fMode); }
			bool				IsFile() const { return S_ISREG(fMode); }
			bool				IsSymLink() const { return S_ISLNK(fMode); }
			off_t				Size() const { return fSize; }
			uint32				AttributeIndex() const
									{ return fAttributeIndex; }

			void				FillStat(struct stat& stat) const;
			status_t			CheckPermissions(int accessMode) const;

			void*				FileCache() const { return fFileCache; }

			status_t			ReadAt(off_t pos, uint8* buffer,
									size_t* _length);
			status_t			ReadLink(char* buffer, size_t* _bufferSize);

			// directories
			status_t			GetParentID(ino_t* _id) const;
			status_t			ListingPosition(
									MetadataPosition* _position) const;
			uint32				ListingSize() const
									{ return fSize > 3 ? fSize - 3 : 0; }
										// the stored size counts 3 bytes
										// more than the listing has

private:
			status_t			_ReadAttributeIndex(MetadataPosition position);
			status_t			_LoadBlockList();

			Volume*				fVolume;
			ino_t				fID;
			mode_t				fMode;
			uid_t				fUID;
			gid_t				fGID;
			time_t				fModificationTime;
			nlink_t				fLinkCount;
			off_t				fSize;
			dev_t				fDevice;
			uint32				fAttributeIndex;

			// files: blocks, fragment and block list
			// directories: listing in fBlocksStart (block index) and
			//   fFragmentOffset (offset), parent in fParentNumber
			// symbolic links: target at fListPosition
			uint64				fBlocksStart;
			uint32				fFragment;
			uint32				fFragmentOffset;
			uint32				fParentNumber;
			MetadataPosition	fListPosition;

			uint32				fBlockCount;
			uint32*				fBlockSizes;
			uint64*				fBlockPositions;
			mutex				fLock;
				// protects loading fBlockSizes and fBlockPositions

			void*				fFileCache;
};


#endif	// INODE_H
