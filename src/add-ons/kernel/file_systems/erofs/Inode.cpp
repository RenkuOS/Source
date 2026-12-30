/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "Inode.h"

#include <string.h>

#include <fs_cache.h>
#include <kernel.h>
#include <KernelExport.h>


#define ERROR(x...) dprintf("erofs: " x)

// far below OFF_MAX, so that a position plus a length always fits an off_t
static const uint64 kMaxFileSize = (uint64)1 << 62;


Inode::Inode(Volume* volume, ino_t id)
	:
	fVolume(volume),
	fID(id),
	fFormat(0),
	fMode(0),
	fUID(0),
	fGID(0),
	fLinkCount(1),
	fSize(0),
	fData(0),
	fBodyEnd(0),
	fFileCache(NULL)
{
	fModificationTime.tv_sec = 0;
	fModificationTime.tv_nsec = 0;
}


Inode::~Inode()
{
	if (fFileCache != NULL)
		file_cache_delete(fFileCache);
}


status_t
Inode::Init()
{
	off_t offset;
	status_t status = fVolume->InodeOffset(fID, &offset);
	if (status != B_OK)
		return status;

	// both forms start with the format and the xattr count
	erofs_compact_inode compact;
	status = fVolume->ReadCached(offset, &compact, sizeof(compact));
	if (status != B_OK)
		return status;

	fFormat = B_LENDIAN_TO_HOST_INT16(compact.format);
	fMode = B_LENDIAN_TO_HOST_INT16(compact.mode);
	uint32 xattrCount = B_LENDIAN_TO_HOST_INT16(compact.xattr_count);
	uint64 size;

	if ((fFormat & EROFS_FORMAT_EXTENDED) != 0) {
		erofs_extended_inode extended;
		status = fVolume->ReadCached(offset, &extended, sizeof(extended));
		if (status != B_OK)
			return status;

		fBodyEnd = offset + sizeof(extended);
		size = B_LENDIAN_TO_HOST_INT64(extended.size);
		fData = B_LENDIAN_TO_HOST_INT32(extended.data);
		fUID = B_LENDIAN_TO_HOST_INT32(extended.uid);
		fGID = B_LENDIAN_TO_HOST_INT32(extended.gid);
		fLinkCount = B_LENDIAN_TO_HOST_INT32(extended.link_count);
		fModificationTime.tv_sec
			= B_LENDIAN_TO_HOST_INT64(extended.modification_time);
		fModificationTime.tv_nsec
			= B_LENDIAN_TO_HOST_INT32(extended.modification_nsec);
	} else {
		fBodyEnd = offset + sizeof(compact);
		size = B_LENDIAN_TO_HOST_INT32(compact.size);
		fData = B_LENDIAN_TO_HOST_INT32(compact.data);
		fUID = B_LENDIAN_TO_HOST_INT16(compact.uid);
		fGID = B_LENDIAN_TO_HOST_INT16(compact.gid);
		fLinkCount = B_LENDIAN_TO_HOST_INT16(compact.link_count);
		fModificationTime.tv_sec = fVolume->SuperBlock().epoch
			+ B_LENDIAN_TO_HOST_INT32(compact.modification_time);
		fModificationTime.tv_nsec = fVolume->SuperBlock().fixed_nsec;
	}

	if (xattrCount > 0) {
		fBodyEnd += EROFS_XATTR_HEADER_SIZE
			+ (xattrCount - 1) * sizeof(uint32);
	}

	if ((fFormat & ~EROFS_FORMAT_ALL) != 0) {
		ERROR("inode %" B_PRIdINO ": format %#x is not supported\n", fID,
			fFormat);
		return B_NOT_SUPPORTED;
	}

	// the VFS does not check this when it mounts the volume
	if (fID == fVolume->RootID() && !IsDirectory())
		return B_BAD_DATA;

	switch (fMode & S_IFMT) {
		case S_IFREG:
		case S_IFDIR:
		case S_IFLNK:
			break;
		case S_IFBLK:
		case S_IFCHR:
		case S_IFIFO:
		case S_IFSOCK:
			// these have no data
			return B_OK;
		default:
			return B_BAD_DATA;
	}

	if (size > kMaxFileSize)
		return B_FILE_TOO_LARGE;
	// the VFS needs room for a null byte
	if (IsSymLink() && size >= B_PATH_NAME_LENGTH)
		return B_NAME_TOO_LONG;
	fSize = size;

	switch (EROFS_FORMAT_LAYOUT(fFormat)) {
		case EROFS_LAYOUT_FLAT_PLAIN:
		case EROFS_LAYOUT_FLAT_INLINE:
			break;
		case EROFS_LAYOUT_CHUNK_BASED:
			if ((fData & ~(EROFS_CHUNK_BITS_MASK | EROFS_CHUNK_INDEXES)) == 0)
				break;
			// fall through
		default:
			ERROR("inode %" B_PRIdINO ": data layout %u (%#" B_PRIx32 ") is "
				"not supported\n", fID, EROFS_FORMAT_LAYOUT(fFormat), fData);
			return B_NOT_SUPPORTED;
	}

	if (IsFile()) {
		fFileCache = file_cache_create(fVolume->ID(), fID, fSize);
		if (fFileCache == NULL)
			return B_NO_MEMORY;
	}

	return B_OK;
}


void
Inode::FillStat(struct stat& stat) const
{
	stat.st_dev = fVolume->ID();
	stat.st_ino = fID;
	stat.st_mode = fMode;
	stat.st_nlink = fLinkCount;
	stat.st_uid = fUID;
	stat.st_gid = fGID;
	stat.st_size = fSize;
	stat.st_rdev = S_ISBLK(fMode) || S_ISCHR(fMode) ? fData : 0;
	stat.st_blksize = EROFS_IO_SIZE;
	stat.st_blocks = fSize / 512 + (fSize % 512 != 0 ? 1 : 0);
	stat.st_type = 0;
	// EROFS only stores the modification time
	stat.st_mtim = fModificationTime;
	stat.st_atim = stat.st_ctim = stat.st_crtim = stat.st_mtim;
}


status_t
Inode::CheckPermissions(int accessMode) const
{
	if ((accessMode & W_OK) != 0)
		return B_READ_ONLY_DEVICE;

	return check_access_permissions(accessMode, fMode, fGID, fUID);
}


/*!	Reads up to \a *_length bytes at \a pos into \a vecs, directly from the
	device. Sets \a *_length to less when the file ends before that.
	The vecs may be in userland.
*/
status_t
Inode::ReadPages(off_t pos, const iovec* vecs, size_t count,
	size_t* _length) const
{
	if (pos < 0)
		return B_BAD_VALUE;
	if (pos >= fSize) {
		*_length = 0;
		return B_OK;
	}

	size_t length = *_length;
	if ((off_t)length > fSize - pos)
		length = fSize - pos;
	size_t left = length;
	uint32 vecIndex = 0;
	size_t vecOffset = 0;

	// shortcut: one device read per chunk, even if chunks follow each other
	// on disk; merge them when images with small chunks turn out to be slow
	while (left > 0) {
		Extent extent;
		status_t status = _Map(pos, extent);
		if (status != B_OK)
			return status;

		size_t bytes = left;
		if ((off_t)bytes > extent.length)
			bytes = extent.length;

		if (!extent.isInline && extent.offset >= 0) {
			file_io_vec fileVec;
			fileVec.offset = extent.offset;
			fileVec.length = bytes;
			uint32 index = vecIndex;
			size_t offset = vecOffset;
			size_t transferred = bytes;
			status = read_file_io_vec_pages(fVolume->Device(), &fileVec, 1,
				vecs, count, &index, &offset, &transferred);
			if (status != B_OK)
				return status;
			if (transferred != bytes)
				return B_IO_ERROR;
		}

		// read_file_io_vec_pages() does not always move the position in the
		// vecs, so do that here
		off_t extentOffset = extent.offset;
		pos += bytes;
		left -= bytes;
		while (bytes > 0) {
			if (vecIndex >= count)
				return B_BAD_VALUE;
			size_t vecBytes = min_c(bytes, vecs[vecIndex].iov_len - vecOffset);
			uint8* buffer = (uint8*)vecs[vecIndex].iov_base + vecOffset;
			if (extent.isInline) {
				status = fVolume->ReadCached(extentOffset, buffer, vecBytes);
				extentOffset += vecBytes;
			} else if (extent.offset < 0) {
				if (IS_USER_ADDRESS(buffer))
					status = user_memset(buffer, 0, vecBytes);
				else
					memset(buffer, 0, vecBytes);
			}
			if (status != B_OK)
				return status;
			bytes -= vecBytes;
			vecOffset += vecBytes;
			if (vecOffset == vecs[vecIndex].iov_len) {
				vecIndex++;
				vecOffset = 0;
			}
		}
	}

	*_length = length;
	return B_OK;
}


/*!	Reads \a length bytes at \a pos through the block cache, for directories
	and symbolic links. \a buffer must be in kernel memory.
*/
status_t
Inode::ReadCached(off_t pos, void* _buffer, size_t length) const
{
	if (pos < 0 || pos > fSize || (off_t)length > fSize - pos)
		return B_BAD_DATA;

	uint8* buffer = (uint8*)_buffer;
	while (length > 0) {
		Extent extent;
		status_t status = _Map(pos, extent);
		if (status != B_OK)
			return status;

		size_t bytes = length;
		if ((off_t)bytes > extent.length)
			bytes = extent.length;
		if (extent.offset < 0)
			memset(buffer, 0, bytes);
		else
			status = fVolume->ReadCached(extent.offset, buffer, bytes);
		if (status != B_OK)
			return status;

		buffer += bytes;
		pos += bytes;
		length -= bytes;
	}
	return B_OK;
}


/*!	Finds where the data at \a pos, which must be inside the file, is stored
	and how much of it follows there.
*/
status_t
Inode::_Map(off_t pos, Extent& extent) const
{
	const uint32 blockBits = fVolume->BlockBits();
	uint32 startBlock = fData;
	off_t startOffset = pos;
		// of pos in the run of blocks that begins at startBlock

	extent.isInline = false;
	extent.length = fSize - pos;

	if (EROFS_FORMAT_LAYOUT(fFormat) == EROFS_LAYOUT_CHUNK_BASED) {
		const uint32 chunkBits = blockBits + (fData & EROFS_CHUNK_BITS_MASK);
		const off_t chunkSize = (off_t)1 << chunkBits;
		startOffset = pos & (chunkSize - 1);
		extent.length = min_c(extent.length, chunkSize - startOffset);

		erofs_chunk_index index;
		status_t status;
		if ((fData & EROFS_CHUNK_INDEXES) != 0) {
			off_t table = ROUNDUP(fBodyEnd, (off_t)sizeof(index));
			status = fVolume->ReadCached(
				table + (pos >> chunkBits) * sizeof(index), &index,
				sizeof(index));
		} else {
			// just the block numbers
			off_t table = ROUNDUP(fBodyEnd, (off_t)sizeof(uint32));
			index.device = 0;
			status = fVolume->ReadCached(
				table + (pos >> chunkBits) * sizeof(uint32),
				&index.start_block, sizeof(uint32));
		}
		if (status != B_OK)
			return status;
		startBlock = B_LENDIAN_TO_HOST_INT32(index.start_block);
		if (startBlock != EROFS_NULL_BLOCK && index.device != 0)
			return B_BAD_DATA;
	} else if (EROFS_FORMAT_LAYOUT(fFormat) == EROFS_LAYOUT_FLAT_INLINE) {
		// the last block is stored behind the inode
		const uint32 blockSize = fVolume->BlockSize();
		const off_t tail = (fSize - 1) & ~(off_t)(blockSize - 1);
		if (pos >= tail) {
			// and must not reach into the next block there
			if ((fBodyEnd & (blockSize - 1)) + (fSize - tail) > blockSize)
				return B_BAD_DATA;
			extent.isInline = true;
			extent.offset = fBodyEnd + (pos - tail);
			return B_OK;
		}
		// Files without other blocks have no start block. That is not a hole:
		// with a damaged size, reading zeros would hardly ever end.
		if (startBlock == EROFS_NULL_BLOCK)
			return B_BAD_DATA;
		extent.length = tail - pos;
	}

	if (startBlock == EROFS_NULL_BLOCK) {
		extent.offset = -1;
		return B_OK;
	}

	uint64 offset = ((uint64)startBlock << blockBits) + startOffset;
	if (!fVolume->IsOnDevice(offset, extent.length))
		return B_BAD_DATA;
	extent.offset = offset;
	return B_OK;
}
