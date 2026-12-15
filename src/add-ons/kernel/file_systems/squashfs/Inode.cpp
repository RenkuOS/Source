/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "Inode.h"

#include <stdlib.h>
#include <string.h>

#include <fs_cache.h>
#include <util/AutoLock.h>


// shortcut: files of more than 4M blocks (512 GB with the default 128 KiB
// blocks) are refused, so a corrupt inode cannot make us allocate a huge
// block list; raise it when someone needs bigger files.
static const uint64 kMaxBlockCount = 4 * 1024 * 1024;


Inode::Inode(Volume* volume, ino_t id)
	:
	fVolume(volume),
	fID(id),
	fMode(0),
	fUID(0),
	fGID(0),
	fModificationTime(0),
	fLinkCount(1),
	fSize(0),
	fDevice(0),
	fAttributeIndex(SQUASHFS_INVALID_XATTR),
	fBlocksStart(0),
	fFragment(SQUASHFS_INVALID_FRAGMENT),
	fFragmentOffset(0),
	fParentNumber(0),
	fBlockCount(0),
	fBlockSizes(NULL),
	fBlockPositions(NULL),
	fFileCache(NULL)
{
	fListPosition.block = 0;
	fListPosition.offset = 0;
	mutex_init(&fLock, "squashfs inode");
}


Inode::~Inode()
{
	if (fFileCache != NULL)
		file_cache_delete(fFileCache);
	free(fBlockSizes);
	free(fBlockPositions);
	mutex_destroy(&fLock);
}


status_t
Inode::Init()
{
	MetadataPosition position;
	status_t status = fVolume->InodePosition(fID, &position);
	if (status != B_OK)
		return status;

	squashfs_inode_header header;
	status = fVolume->ReadMetadata(position, &header, sizeof(header));
	if (status != B_OK)
		return status;

	uint32 uid, gid;
	status = fVolume->GetID(B_LENDIAN_TO_HOST_INT16(header.uid), &uid);
	if (status == B_OK)
		status = fVolume->GetID(B_LENDIAN_TO_HOST_INT16(header.gid), &gid);
	if (status != B_OK)
		return status;

	fUID = uid;
	fGID = gid;
	fModificationTime = B_LENDIAN_TO_HOST_INT32(header.modification_time);
	fMode = B_LENDIAN_TO_HOST_INT16(header.permissions) & 07777;
	uint32 number = B_LENDIAN_TO_HOST_INT32(header.inode_number);

	switch (B_LENDIAN_TO_HOST_INT16(header.type)) {
		case SQUASHFS_DIRECTORY:
		{
			squashfs_directory_inode inode;
			status = fVolume->ReadMetadata(position, &inode, sizeof(inode));
			fMode |= S_IFDIR;
			fBlocksStart = B_LENDIAN_TO_HOST_INT32(inode.block_index);
			fFragmentOffset = B_LENDIAN_TO_HOST_INT16(inode.block_offset);
			fLinkCount = B_LENDIAN_TO_HOST_INT32(inode.link_count);
			fSize = B_LENDIAN_TO_HOST_INT16(inode.file_size);
			fParentNumber = B_LENDIAN_TO_HOST_INT32(inode.parent_inode);
			break;
		}

		case SQUASHFS_EXTENDED_DIRECTORY:
		{
			// the directory index after the inode is only a speed up for
			// lookups in large directories; it is not used
			squashfs_extended_directory_inode inode;
			status = fVolume->ReadMetadata(position, &inode, sizeof(inode));
			fMode |= S_IFDIR;
			fBlocksStart = B_LENDIAN_TO_HOST_INT32(inode.block_index);
			fFragmentOffset = B_LENDIAN_TO_HOST_INT16(inode.block_offset);
			fLinkCount = B_LENDIAN_TO_HOST_INT32(inode.link_count);
			fSize = B_LENDIAN_TO_HOST_INT32(inode.file_size);
			fParentNumber = B_LENDIAN_TO_HOST_INT32(inode.parent_inode);
			fAttributeIndex = B_LENDIAN_TO_HOST_INT32(inode.xattr);
			break;
		}

		case SQUASHFS_FILE:
		{
			squashfs_file_inode inode;
			status = fVolume->ReadMetadata(position, &inode, sizeof(inode));
			fMode |= S_IFREG;
			fBlocksStart = B_LENDIAN_TO_HOST_INT32(inode.blocks_start);
			fFragment = B_LENDIAN_TO_HOST_INT32(inode.fragment);
			fFragmentOffset = B_LENDIAN_TO_HOST_INT32(inode.fragment_offset);
			fSize = B_LENDIAN_TO_HOST_INT32(inode.file_size);
			break;
		}

		case SQUASHFS_EXTENDED_FILE:
		{
			squashfs_extended_file_inode inode;
			status = fVolume->ReadMetadata(position, &inode, sizeof(inode));
			fMode |= S_IFREG;
			fBlocksStart = B_LENDIAN_TO_HOST_INT64(inode.blocks_start);
			fFragment = B_LENDIAN_TO_HOST_INT32(inode.fragment);
			fFragmentOffset = B_LENDIAN_TO_HOST_INT32(inode.fragment_offset);
			fLinkCount = B_LENDIAN_TO_HOST_INT32(inode.link_count);
			fAttributeIndex = B_LENDIAN_TO_HOST_INT32(inode.xattr);
			uint64 size = B_LENDIAN_TO_HOST_INT64(inode.file_size);
			if (size > (uint64)fVolume->BlockSize() * kMaxBlockCount)
				return B_FILE_TOO_LARGE;
			fSize = size;
			break;
		}

		case SQUASHFS_SYMLINK:
		case SQUASHFS_EXTENDED_SYMLINK:
		{
			squashfs_symlink_inode inode;
			status = fVolume->ReadMetadata(position, &inode, sizeof(inode));
			fMode |= S_IFLNK;
			fLinkCount = B_LENDIAN_TO_HOST_INT32(inode.link_count);
			fSize = B_LENDIAN_TO_HOST_INT32(inode.target_size);
			if (fSize > B_PATH_NAME_LENGTH)
				return B_BAD_DATA;
			if (B_LENDIAN_TO_HOST_INT16(header.type)
					== SQUASHFS_EXTENDED_SYMLINK) {
				// the xattr index follows the target
				MetadataPosition xattr = position;
				status = fVolume->ReadMetadata(xattr, NULL, fSize);
				if (status == B_OK)
					status = _ReadAttributeIndex(xattr);
			}
			break;
		}

		case SQUASHFS_BLOCK_DEVICE:
		case SQUASHFS_CHAR_DEVICE:
		case SQUASHFS_EXTENDED_BLOCK_DEVICE:
		case SQUASHFS_EXTENDED_CHAR_DEVICE:
		{
			squashfs_device_inode inode;
			status = fVolume->ReadMetadata(position, &inode, sizeof(inode));
			uint16 type = B_LENDIAN_TO_HOST_INT16(header.type);
			fMode |= type == SQUASHFS_BLOCK_DEVICE
					|| type == SQUASHFS_EXTENDED_BLOCK_DEVICE
				? S_IFBLK : S_IFCHR;
			fLinkCount = B_LENDIAN_TO_HOST_INT32(inode.link_count);
			fDevice = B_LENDIAN_TO_HOST_INT32(inode.device);
			if (status == B_OK && type >= SQUASHFS_EXTENDED_BLOCK_DEVICE)
				status = _ReadAttributeIndex(position);
			break;
		}

		case SQUASHFS_FIFO:
		case SQUASHFS_SOCKET:
		case SQUASHFS_EXTENDED_FIFO:
		case SQUASHFS_EXTENDED_SOCKET:
		{
			uint32 linkCount;
			status = fVolume->ReadMetadata(position, &linkCount,
				sizeof(linkCount));
			uint16 type = B_LENDIAN_TO_HOST_INT16(header.type);
			fMode |= type == SQUASHFS_FIFO || type == SQUASHFS_EXTENDED_FIFO
				? S_IFIFO : S_IFSOCK;
			fLinkCount = B_LENDIAN_TO_HOST_INT32(linkCount);
			if (status == B_OK && type >= SQUASHFS_EXTENDED_FIFO)
				status = _ReadAttributeIndex(position);
			break;
		}

		default:
			return B_BAD_DATA;
	}
	if (status != B_OK)
		return status;

	// the block list of a file and the target of a symbolic link follow
	// the inode
	fListPosition = position;

	if (IsDirectory())
		fVolume->RememberDirectory(number, fID);

	if (IsFile()) {
		uint64 blockSize = fVolume->BlockSize();
		uint64 count = fFragment == SQUASHFS_INVALID_FRAGMENT
			? (fSize + blockSize - 1) / blockSize : fSize / blockSize;
		if (count > kMaxBlockCount)
			return B_FILE_TOO_LARGE;
		fBlockCount = count;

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
	stat.st_rdev = fDevice;
	stat.st_blksize = fVolume->BlockSize();
	stat.st_blocks = (fSize + 511) / 512;
	stat.st_type = 0;
	stat.st_mtim.tv_sec = fModificationTime;
	stat.st_mtim.tv_nsec = 0;
	// SquashFS only stores the modification time
	stat.st_atim = stat.st_ctim = stat.st_crtim = stat.st_mtim;
}


status_t
Inode::CheckPermissions(int accessMode) const
{
	if ((accessMode & W_OK) != 0)
		return B_READ_ONLY_DEVICE;

	return check_access_permissions(accessMode, fMode, fGID, fUID);
}


/*!	Reads up to \a *_length bytes at \a pos into \a buffer, which must be in
	kernel memory.
*/
status_t
Inode::ReadAt(off_t pos, uint8* buffer, size_t* _length)
{
	if (!IsFile())
		return B_BAD_VALUE;
	if (pos < 0)
		return B_BAD_VALUE;
	if (pos >= fSize) {
		*_length = 0;
		return B_OK;
	}

	status_t status = _LoadBlockList();
	if (status != B_OK)
		return status;

	size_t length = min_c(*_length, (size_t)(fSize - pos));
	uint32 blockSize = fVolume->BlockSize();
	size_t done = 0;

	while (done < length) {
		uint64 index = pos / blockSize;
		uint32 offset = pos % blockSize;
		size_t bytes = min_c(length - done, (size_t)(blockSize - offset));

		if (index < fBlockCount) {
			uint32 sizeField = fBlockSizes[index];
			if (sizeField == 0) {
				// a sparse block
				memset(buffer + done, 0, bytes);
			} else {
				status = fVolume->ReadData(fBlockPositions[index], sizeField,
					offset, buffer + done, bytes);
			}
		} else {
			// the tail of the file, in a fragment block
			uint64 fragmentPosition;
			uint32 sizeField;
			status = fVolume->GetFragment(fFragment, &fragmentPosition,
				&sizeField);
			if (status == B_OK) {
				status = fVolume->ReadData(fragmentPosition, sizeField,
					fFragmentOffset + offset, buffer + done, bytes);
			}
		}
		if (status != B_OK)
			return status;

		done += bytes;
		pos += bytes;
	}

	*_length = done;
	return B_OK;
}


status_t
Inode::ReadLink(char* buffer, size_t* _bufferSize)
{
	if (!IsSymLink())
		return B_BAD_VALUE;

	MetadataPosition position = fListPosition;
	status_t status = fVolume->ReadMetadata(position, buffer,
		min_c(*_bufferSize, (size_t)fSize));
	if (status != B_OK)
		return status;

	*_bufferSize = fSize;
	return B_OK;
}


status_t
Inode::GetParentID(ino_t* _id) const
{
	if (fID == fVolume->RootID()) {
		*_id = fID;
		return B_OK;
	}
	return fVolume->GetDirectoryID(fParentNumber, _id);
}


status_t
Inode::ListingPosition(MetadataPosition* _position) const
{
	return fVolume->DirectoryPosition(fBlocksStart, fFragmentOffset,
		_position);
}


status_t
Inode::_ReadAttributeIndex(MetadataPosition position)
{
	uint32 index;
	status_t status = fVolume->ReadMetadata(position, &index, sizeof(index));
	if (status == B_OK)
		fAttributeIndex = B_LENDIAN_TO_HOST_INT32(index);
	return status;
}


status_t
Inode::_LoadBlockList()
{
	MutexLocker locker(fLock);
	if (fBlockSizes != NULL || fBlockCount == 0)
		return B_OK;

	uint32* sizes = (uint32*)malloc(fBlockCount * sizeof(uint32));
	uint64* positions = (uint64*)malloc(fBlockCount * sizeof(uint64));
	if (sizes == NULL || positions == NULL) {
		free(sizes);
		free(positions);
		return B_NO_MEMORY;
	}

	MetadataPosition position = fListPosition;
	status_t status = fVolume->ReadMetadata(position, sizes,
		fBlockCount * sizeof(uint32));

	uint64 blockPosition = fBlocksStart;
	for (uint32 i = 0; status == B_OK && i < fBlockCount; i++) {
		sizes[i] = B_LENDIAN_TO_HOST_INT32(sizes[i]);
		positions[i] = blockPosition;
		blockPosition += sizes[i] & SQUASHFS_BLOCK_SIZE_MASK;
		if (blockPosition > fVolume->SuperBlock().bytes_used)
			status = B_BAD_DATA;
	}
	if (status != B_OK) {
		free(sizes);
		free(positions);
		return status;
	}

	fBlockSizes = sizes;
	fBlockPositions = positions;
	return B_OK;
}
