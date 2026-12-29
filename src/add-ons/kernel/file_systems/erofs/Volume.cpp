/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "Volume.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AutoDeleter.h>
#include <fs_cache.h>
#include <kernel.h>
#include <KernelExport.h>

#include "CRCTable.h"
#include "DeviceOpener.h"


#define ERROR(x...) dprintf("erofs: " x)


Volume::Volume(fs_volume* volume)
	:
	fFSVolume(volume),
	fDevice(-1),
	fDeviceSize(0),
	fBlockCache(NULL),
	fCacheBlockSize(0)
{
}


Volume::~Volume()
{
	if (fBlockCache != NULL)
		block_cache_delete(fBlockCache, false);
	if (fDevice >= 0)
		close(fDevice);
}


status_t
Volume::Mount(const char* deviceName)
{
	DeviceOpener opener(deviceName, O_RDONLY);
	if (opener.Device() < B_OK) {
		ERROR("could not open %s\n", deviceName);
		return opener.Device();
	}

	status_t status = opener.GetSize(&fDeviceSize);
	if (status == B_OK)
		status = Identify(opener.Device(), &fSuperBlock);
	if (status != B_OK)
		return status;

	// The cache only holds metadata, which is read in small pieces, so its
	// blocks need not be as large as those of the file system.
	fCacheBlockSize = min_c(BlockSize(), (uint32)4096);
	// The block cache panics on a block behind the last whole one, which a
	// truncated image could make us ask for.
	fDeviceSize -= fDeviceSize % fCacheBlockSize;
	void* cache = opener.InitCache(fDeviceSize / fCacheBlockSize,
		fCacheBlockSize);
	if (cache == NULL)
		return B_NO_MEMORY;

	fBlockCache = cache;
	fDevice = opener.Device();
	opener.Keep();
	return B_OK;
}


status_t
Volume::InodeOffset(ino_t id, off_t* _offset) const
{
	uint64 nid = (uint64)id - 1;
	uint64 start = (uint64)fSuperBlock.meta_block << BlockBits();
	if (nid >= (uint64)fDeviceSize >> EROFS_INODE_SLOT_BITS
		|| !IsOnDevice(start + (nid << EROFS_INODE_SLOT_BITS),
			sizeof(erofs_compact_inode)))
		return B_BAD_DATA;

	*_offset = start + (nid << EROFS_INODE_SLOT_BITS);
	return B_OK;
}


bool
Volume::IsOnDevice(uint64 offset, uint64 length) const
{
	return offset <= (uint64)fDeviceSize
		&& length <= (uint64)fDeviceSize - offset;
}


/*!	Reads \a length bytes at \a offset of the device through the block cache.
	\a buffer may be in userland, see Inode::ReadPages().
*/
status_t
Volume::ReadCached(off_t offset, void* _buffer, size_t length) const
{
	if (offset < 0 || !IsOnDevice(offset, length))
		return B_BAD_DATA;

	uint8* buffer = (uint8*)_buffer;
	while (length > 0) {
		off_t blockNumber = offset / fCacheBlockSize;
		uint32 blockOffset = offset % fCacheBlockSize;
		size_t bytes = min_c(length, (size_t)(fCacheBlockSize - blockOffset));

		const void* block;
		status_t status = block_cache_get_etc(fBlockCache, blockNumber,
			&block);
		if (status != B_OK)
			return status;
		const uint8* source = (const uint8*)block + blockOffset;
		if (IS_USER_ADDRESS(buffer))
			status = user_memcpy(buffer, source, bytes);
		else
			memcpy(buffer, source, bytes);
		block_cache_put(fBlockCache, blockNumber);
		if (status != B_OK)
			return status;

		buffer += bytes;
		offset += bytes;
		length -= bytes;
	}
	return B_OK;
}


/*!	Reads and checks the super block, and converts it to host byte order.
*/
/*static*/ status_t
Volume::Identify(int fd, erofs_super_block* superBlock)
{
	erofs_super_block& sb = *superBlock;
	if (read_pos(fd, EROFS_SUPER_BLOCK_OFFSET, &sb, sizeof(sb))
			!= (ssize_t)sizeof(sb))
		return B_IO_ERROR;

	sb.magic = B_LENDIAN_TO_HOST_INT32(sb.magic);
	if (sb.magic != EROFS_SUPER_MAGIC)
		return B_BAD_VALUE;

	sb.checksum = B_LENDIAN_TO_HOST_INT32(sb.checksum);
	sb.feature_compat = B_LENDIAN_TO_HOST_INT32(sb.feature_compat);
	sb.root_nid = B_LENDIAN_TO_HOST_INT16(sb.root_nid);
	sb.inode_count = B_LENDIAN_TO_HOST_INT64(sb.inode_count);
	sb.epoch = B_LENDIAN_TO_HOST_INT64(sb.epoch);
	sb.fixed_nsec = B_LENDIAN_TO_HOST_INT32(sb.fixed_nsec);
	sb.blocks = B_LENDIAN_TO_HOST_INT32(sb.blocks);
	sb.meta_block = B_LENDIAN_TO_HOST_INT32(sb.meta_block);
	sb.feature_incompat = B_LENDIAN_TO_HOST_INT32(sb.feature_incompat);
	sb.compression = B_LENDIAN_TO_HOST_INT16(sb.compression);
	sb.extra_devices = B_LENDIAN_TO_HOST_INT16(sb.extra_devices);

	if (sb.block_bits < EROFS_MIN_BLOCK_BITS
		|| sb.block_bits > EROFS_MAX_BLOCK_BITS) {
		ERROR("invalid block size\n");
		return B_BAD_DATA;
	}

	if ((sb.feature_compat & EROFS_COMPAT_CHECKSUM) != 0) {
		// The checksum covers the rest of the block the super block is in,
		// or a whole block if that is no larger than the super block's
		// offset.
		size_t length = 1 << sb.block_bits;
		if (length > EROFS_SUPER_BLOCK_OFFSET)
			length -= EROFS_SUPER_BLOCK_OFFSET;
		uint8* buffer = (uint8*)malloc(length);
		if (buffer == NULL)
			return B_NO_MEMORY;
		MemoryDeleter bufferDeleter(buffer);
		if (read_pos(fd, EROFS_SUPER_BLOCK_OFFSET, buffer, length)
				!= (ssize_t)length)
			return B_IO_ERROR;

		memset(buffer + offsetof(erofs_super_block, checksum), 0,
			sizeof(sb.checksum));
		if (calculate_crc32c(0xffffffff, buffer, length) != sb.checksum) {
			ERROR("the checksum of the super block is wrong\n");
			return B_BAD_DATA;
		}
	}

	// Compressed images from before the feature flags existed only have the
	// compression field set.
	uint32 unsupported = sb.feature_incompat
		& ~(EROFS_INCOMPAT_CHUNKED_FILE | EROFS_INCOMPAT_XATTR_PREFIXES);
	if (unsupported != 0 || sb.compression != 0 || sb.extra_devices != 0
		|| sb.directory_block_bits != 0) {
		ERROR("not supported: features %#" B_PRIx32 ", compression %#x, "
			"%u extra devices, directory block bits %u\n", unsupported,
			sb.compression, sb.extra_devices, sb.directory_block_bits);
		return B_NOT_SUPPORTED;
	}

	return B_OK;
}


/*static*/ void
Volume::GetName(const erofs_super_block& superBlock, char* name, size_t size)
{
	strlcpy(name, superBlock.volume_name,
		min_c(size, sizeof(superBlock.volume_name) + 1));
	if (name[0] == '\0')
		strlcpy(name, "EROFS", size);
}
