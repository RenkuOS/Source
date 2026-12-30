/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VOLUME_H
#define VOLUME_H


#include <fs_interface.h>

#include "erofs.h"


// what programs should read at once, like for the other file systems
#define EROFS_IO_SIZE	65536

// The vnode ID is the inode's nid plus one, so that no vnode gets ID 0.
static inline ino_t
erofs_vnode_id(uint64 nid)
{
	return (ino_t)(nid + 1);
}


class Volume {
public:
								Volume(fs_volume* volume);
								~Volume();

			status_t			Mount(const char* device);

			dev_t				ID() const { return fFSVolume->id; }
			int					Device() const { return fDevice; }
			ino_t				RootID() const
									{ return erofs_vnode_id(
										fSuperBlock.root_nid); }
			uint32				BlockBits() const
									{ return fSuperBlock.block_bits; }
			uint32				BlockSize() const { return 1 << BlockBits(); }
			const erofs_super_block& SuperBlock() const
									{ return fSuperBlock; }

			status_t			InodeOffset(ino_t id, off_t* _offset) const;
			bool				IsOnDevice(uint64 offset, uint64 length) const;
			status_t			ReadCached(off_t offset, void* buffer,
									size_t length) const;

	static	status_t			Identify(int fd,
									erofs_super_block* superBlock);
	static	void				GetName(const erofs_super_block& superBlock,
									char* name, size_t size);

private:
			fs_volume*			fFSVolume;
			int					fDevice;
			off_t				fDeviceSize;
			void*				fBlockCache;
			uint32				fCacheBlockSize;
			erofs_super_block	fSuperBlock;
};


#endif	// VOLUME_H
