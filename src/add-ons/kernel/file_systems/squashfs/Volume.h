/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VOLUME_H
#define VOLUME_H


#include <fs_interface.h>
#include <lock.h>
#include <util/AVLTreeMap.h>

#include "squashfs.h"


struct xz_dec;
struct xz_dec_microlzma;
struct ZSTD_DCtx_s;


//!	A position in a metadata table: the disk position of a metadata block,
//	and an offset into its uncompressed contents.
struct MetadataPosition {
	uint64	block;
	uint32	offset;
};


// The vnode ID is the inode reference plus one, so that no vnode gets ID 0.
static inline ino_t
squashfs_vnode_id(uint64 reference)
{
	return (ino_t)(reference + 1);
}


static inline uint64
squashfs_reference(ino_t id)
{
	return (uint64)id - 1;
}


class Volume {
public:
								Volume(fs_volume* volume);
								~Volume();

			status_t			Mount(const char* device);

			fs_volume*			FSVolume() const { return fFSVolume; }
			char*				Name() { return fName; }
			dev_t				ID() const { return fFSVolume->id; }
			ino_t				RootID() const { return fRootID; }
			uint32				BlockSize() const { return fBlockSize; }
			const squashfs_super_block& SuperBlock() const
									{ return fSuperBlock; }

			status_t			InodePosition(ino_t id,
									MetadataPosition* _position) const;
			status_t			DirectoryPosition(uint32 blockIndex,
									uint32 offset,
									MetadataPosition* _position) const;

			status_t			ReadMetadata(MetadataPosition& position,
									void* buffer, size_t length);
			status_t			ReadData(uint64 position, uint32 sizeField,
									uint32 offset, void* buffer,
									size_t length);
			status_t			GetFragment(uint32 index, uint64* _position,
									uint32* _sizeField);
			status_t			GetID(uint16 index, uint32* _id);
			status_t			GetAttributes(uint32 index,
									MetadataPosition* _start,
									uint32* _count);
			status_t			AttributeValuePosition(uint64 reference,
									MetadataPosition* _position) const;

			void				RememberDirectory(uint32 number, ino_t id);
			status_t			GetDirectoryID(uint32 number, ino_t* _id);

	static	status_t			Identify(int fd,
									squashfs_super_block* superBlock);

private:
			struct CachedBlock {
				uint64			position;
				uint64			next;
				uint32			size;
				uint32			lastUse;
				uint8*			data;
			};

			status_t			_Mount(off_t deviceSize);
			status_t			_InitCache(CachedBlock* cache, uint32 count,
									size_t size);
			void				_FreeCache(CachedBlock* cache, uint32 count);
			status_t			_LoadTable(uint64 position, uint64 count,
									uint32 entrySize, uint64** _blocks);
			status_t			_ReadTableEntry(const uint64* blocks,
									uint64 count, uint64 index,
									uint32 entrySize, void* entry);
			status_t			_GetBlock(CachedBlock* cache, uint32 count,
									uint64 position, uint32 diskSize,
									bool compressed, size_t capacity,
									CachedBlock** _block);
			status_t			_Decompress(uint8* input,
									size_t inputLength, uint8* output,
									size_t capacity, size_t* _outputLength);

	static	const uint32		kMetadataCacheSize = 16;
	static	const uint32		kDataCacheSize = 4;

			fs_volume*			fFSVolume;
			char				fName[B_FILE_NAME_LENGTH];
			int					fDevice;
			squashfs_super_block fSuperBlock;
			uint32				fBlockSize;
			ino_t				fRootID;

			uint64*				fIDBlocks;
			uint64*				fFragmentBlocks;
			uint64*				fExportBlocks;
			uint64*				fAttributeBlocks;
			uint64				fAttributeStart;
			uint32				fAttributeCount;

			mutex				fLock;
				// protects the caches, the read buffer and the
				// decompressors
			uint32				fUseCounter;
			CachedBlock			fMetadataCache[kMetadataCacheSize];
			CachedBlock			fDataCache[kDataCacheSize];
			uint8*				fReadBuffer;
			size_t				fReadBufferSize;
			struct xz_dec*		fXZ;
			struct xz_dec_microlzma* fLZMA;
			struct ZSTD_DCtx_s*	fZstd;

			mutex				fDirectoryLock;
			AVLTreeMap<uint32, ino_t> fDirectories;
				// inode number -> vnode ID of the directories loaded so
				// far, to resolve ".." (a directory inode only stores the
				// inode number of its parent)
};


#endif	// VOLUME_H
