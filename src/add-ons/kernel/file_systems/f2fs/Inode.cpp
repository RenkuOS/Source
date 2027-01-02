/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


//!	Inodes, and the data of files


#include "Inode.h"


#define ERROR(x...) dprintf("f2fs: " x)


static const uint32 kNodesPerChange = 6;
	// the inode, up to three nodes on the way to an address, and the node with
	// the extended attributes
static const uint32 kMaxReserve = 256;
	// blocks to reserve in a single transaction
static const size_t kMaxVecs = 32;


static void
get_current_time(struct timespec& time)
{
	const bigtime_t now = real_time_clock_usecs();
	time.tv_sec = now / 1000000;
	time.tv_nsec = (now % 1000000) * 1000;
}


/*!	Moves the position in \a vecs forward. If \a clear is set, fills what it
	passes with zeros, or else with \a data if that is not NULL.
*/
static status_t
advance_vecs(const iovec* vecs, size_t count, uint32& index, size_t& offset,
	size_t length, bool clear = false, const uint8* data = NULL)
{
	while (length > 0) {
		if (index >= count)
			return B_BAD_VALUE;

		const size_t bytes = min_c(length, vecs[index].iov_len - offset);
		uint8* to = (uint8*)vecs[index].iov_base + offset;
		if (clear)
			memset(to, 0, bytes);
		else if (data != NULL)
			memcpy(to, data, bytes);

		if (data != NULL)
			data += bytes;
		length -= bytes;
		offset += bytes;
		if (offset == vecs[index].iov_len) {
			index++;
			offset = 0;
		}
	}
	return B_OK;
}


Inode::Inode(Volume* volume, ino_t id)
	:
	fVolume(volume),
	fID(id),
	fFileCache(NULL),
	fMode(0),
	fAdvise(0),
	fInline(0),
	fUID(0),
	fGID(0),
	fLinkCount(0),
	fSize(0),
	fBlocks(0),
	fDepth(0),
	fLevel(0),
	fXattrNode(0),
	fFlags(0),
	fDevice(0),
	fExtraAddresses(0),
	fXattrAddresses(0),
	fHasExtent(false),
	fChangeVersion(0)
{
	rw_lock_init(&fWriteLock, "f2fs inode");
}


Inode::~Inode()
{
	if (fFileCache != NULL)
		file_cache_delete(fFileCache);
	rw_lock_destroy(&fWriteLock);
}


status_t
Inode::Init()
{
	if (fID <= 0 || fID > UINT32_MAX)
		return B_BAD_VALUE;

	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status != B_OK)
		return status;
	return _InitFrom(node.Node().inode);
}


/*!	Makes this a new file in \a parent. Only the caller can add it there. */
status_t
Inode::InitNew(Inode* parent, const char* name, mode_t mode)
{
	NodeBlock root(fVolume);
	status_t status = root.SetTo(fVolume->RootID(), fVolume->RootID());
	if (status != B_OK)
		return status;
	const f2fs_inode_extra extra
		= *(const f2fs_inode_extra*)root.Node().inode.addresses;
	const bool hasExtra
		= (root.Node().inode.inline_flags & F2FS_INLINE_EXTRA) != 0;
	root.Unset();

	NodeBlock node(fVolume);
	status = node.SetToNew(fID, fID, 0, S_ISDIR(mode));
	if (status != B_OK)
		return status;

	f2fs_inode& inode = node.WritableNode().inode;
	inode.mode = LE16(mode);
	inode.inline_flags = F2FS_INLINE_XATTR;
	inode.uid = LE32(geteuid());
	inode.gid = LE32(getegid());
	if ((parent->Mode() & S_ISGID) != 0) {
		inode.gid = LE32(parent->fGID);
		if (S_ISDIR(mode))
			inode.mode |= LE16(S_ISGID);
	}
	inode.block_count = LE64(1);
	inode.generation = LE32((uint32)system_time());

	get_current_time(fModificationTime);
	inode.modification_time = inode.access_time = inode.change_time
		= LE64(fModificationTime.tv_sec);
	inode.modification_nsec = inode.access_nsec = inode.change_nsec
		= LE32(fModificationTime.tv_nsec);

	if (hasExtra) {
		// the same layout as the root directory got from mkfs
		inode.inline_flags |= F2FS_INLINE_EXTRA;
		f2fs_inode_extra& newExtra = *(f2fs_inode_extra*)inode.addresses;
		newExtra.size = extra.size;
		if (fVolume->HasFeature(F2FS_FEATURE_FLEXIBLE_INLINE_XATTR))
			newExtra.inline_xattr_size = LE16(F2FS_INLINE_XATTR_ADDRESSES);
		if (fVolume->HasFeature(F2FS_FEATURE_CREATION_TIME)
			&& LE16(extra.size)
				>= offsetof(f2fs_inode_extra, compressed_blocks)) {
			newExtra.creation_time = inode.modification_time;
			newExtra.creation_nsec = inode.modification_nsec;
		}
	}

	inode.link_count = LE32(S_ISDIR(mode) ? 2 : 1);
	if (S_ISDIR(mode)) {
		inode.inline_flags |= F2FS_INLINE_DENTRY;
		inode.directory_depth = LE32(1);
	}

	status = _InitFrom(inode);
	if (status != B_OK)
		return status;
	node.Unset();
	fVolume->AddInodes(1);

	if (IsDirectory()) {
		fSize = _InlineSize();
		status = AddEntry(".", fID, mode);
		if (status == B_OK)
			status = AddEntry("..", parent->ID(), mode);
		if (status != B_OK)
			return status;
	}
	return SetName(parent->ID(), name);
}


status_t
Inode::CreateFileCache()
{
	fFileCache = file_cache_create(fVolume->ID(), fID, fSize);
	return fFileCache != NULL ? B_OK : B_NO_MEMORY;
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
	stat.st_blksize = F2FS_BLOCK_SIZE;
	stat.st_blocks = fBlocks * (F2FS_BLOCK_SIZE / 512);
	stat.st_type = 0;
	stat.st_atim = fAccessTime;
	stat.st_ctim = fChangeTime;
	stat.st_mtim = fModificationTime;
	stat.st_crtim = fCreationTime;
}


status_t
Inode::CheckPermissions(int accessMode) const
{
	if ((accessMode & W_OK) != 0) {
		status_t status = CheckWritable();
		if (status != B_OK)
			return status;
	}
	return check_access_permissions(accessMode, fMode, fGID, fUID);
}


status_t
Inode::CheckWritable() const
{
	if (fVolume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (IsProtected()
		|| (fAdvise & (F2FS_ADVISE_ENCRYPTED | F2FS_ADVISE_VERITY)) != 0)
		return B_NOT_ALLOWED;
	if ((fInline & F2FS_INLINE_DENTRY) != 0 && fLevel != 0) {
		// _MoveInlineEntries() cannot handle these
		return B_NOT_ALLOWED;
	}
	return B_OK;
}


// #pragma mark - file data


#ifndef FS_SHELL


static bool
is_userland(const iovec* vecs, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (vecs[i].iov_len > 0)
			return IS_USER_ADDRESS(vecs[i].iov_base);
	}
	return false;
}


/*!	Reads or writes pages via a kernel buffer. Userland memory can be a mapping
	of a file on this volume, so a page fault on it may need the volume's lock.
	A checkpoint can hold that while it waits for our I/O to end.
*/
status_t
Inode::_TransferUserPages(off_t pos, const iovec* vecs, size_t count,
	size_t* _length, bool write)
{
	const size_t kBufferSize = 8 * F2FS_BLOCK_SIZE;
	uint8* buffer = (uint8*)malloc(kBufferSize);
	if (buffer == NULL)
		return B_NO_MEMORY;
	MemoryDeleter bufferDeleter(buffer);

	const size_t length = *_length;
	size_t done = 0;
	*_length = 0;
	for (size_t i = 0; i < count && done < length; i++) {
		uint8* user = (uint8*)vecs[i].iov_base;
		const size_t vecLength = min_c(vecs[i].iov_len, length - done);
		for (size_t offset = 0; offset < vecLength;) {
			const size_t wanted = min_c(kBufferSize, vecLength - offset);
			size_t bytes = wanted;
			iovec vec = { buffer, bytes };

			status_t status;
			if (write) {
				status = user_memcpy(buffer, user + offset, bytes);
				if (status == B_OK)
					status = WritePages(pos + done, &vec, 1, &bytes);
			} else {
				status = ReadPages(pos + done, &vec, 1, &bytes);
				if (status == B_OK)
					status = user_memcpy(user + offset, buffer, bytes);
			}
			if (status != B_OK)
				return status;

			offset += bytes;
			done += bytes;
			*_length = done;
			if (bytes < wanted)
				return B_OK;
		}
	}
	return B_OK;
}


#endif	// !FS_SHELL


/*!	Reads up to \a *_length bytes at \a pos into \a vecs. Sets \a *_length to
	less when the file ends before that.
*/
status_t
Inode::ReadPages(off_t pos, const iovec* vecs, size_t count, size_t* _length)
{
	if (pos < 0)
		return B_BAD_VALUE;
	const off_t size = fSize;
	if (pos >= size) {
		*_length = 0;
		return B_OK;
	}
#ifndef FS_SHELL
	if (is_userland(vecs, count))
		return _TransferUserPages(pos, vecs, count, _length, false);
#endif

	const size_t length = min_c((off_t)*_length, size - pos);
	uint32 vecIndex = 0;
	size_t vecOffset = 0;

	for (size_t left = length; left > 0;) {
		ReadLocker locker(fVolume->Lock());

		if ((fInline & F2FS_INLINE_DATA) != 0) {
			NodeBlock node(fVolume);
			status_t status = node.SetTo(fID, fID);
			if (status != B_OK)
				return status;
			if (pos + (off_t)left > (off_t)_InlineSize())
				return B_BAD_DATA;
			status = advance_vecs(vecs, count, vecIndex, vecOffset, left,
				false, _InlineData(node) + pos);
			if (status != B_OK)
				return status;
			break;
		}

		file_io_vec vec;
		status_t status = _Map(pos, left, vec);
		if (status != B_OK)
			return status;
		fVolume->StartIO();
			// keeps the blocks from being used for something else
		locker.Unlock();

		if (vec.offset >= 0) {
			uint32 index = vecIndex;
			size_t offset = vecOffset;
			size_t bytes = vec.length;
			status = read_file_io_vec_pages(fVolume->Device(), &vec, 1, vecs,
				count, &index, &offset, &bytes);
			if (status == B_OK && bytes != (size_t)vec.length)
				status = B_IO_ERROR;
		}
		fVolume->EndIO();
		if (status != B_OK)
			return status;

		// read_file_io_vec_pages() does not always move the position
		status = advance_vecs(vecs, count, vecIndex, vecOffset, vec.length,
			vec.offset < 0);
		if (status != B_OK)
			return status;
		pos += vec.length;
		left -= vec.length;
	}

	*_length = length;
	return B_OK;
}


/*!	Writes data that is within the file, and ignores what is not anymore. This
	is where it gets a place on the disk.
*/
status_t
Inode::WritePages(off_t pos, const iovec* vecs, size_t count, size_t* _length)
{
	if (pos < 0)
		return B_BAD_VALUE;
#ifndef FS_SHELL
	if (is_userland(vecs, count))
		return _TransferUserPages(pos, vecs, count, _length, true);
#endif

	uint32 vecIndex = 0;
	size_t vecOffset = 0;

	size_t left = *_length;
	while (left > 0) {
		file_io_vec fileVecs[kMaxVecs];
		size_t fileVecCount;
		size_t length;
		status_t status = _MapForWrite(pos, left, fileVecs, kMaxVecs,
			&fileVecCount, &length);
		if (status == B_ENTRY_NOT_FOUND)
			break;
		if (status != B_OK)
			return status;

		uint32 index = vecIndex;
		size_t offset = vecOffset;
		size_t bytes = length;
		status = write_file_io_vec_pages(fVolume->Device(), fileVecs,
			fileVecCount, vecs, count, &index, &offset, &bytes);
		if (status == B_OK && bytes != length)
			status = B_IO_ERROR;
		if (status != B_OK) {
			// The file already refers to the new blocks. This has to be known
			// before a checkpoint can go on.
			fVolume->Fail(status);
		}
		fVolume->EndIO();
		if (status == B_OK) {
			status = advance_vecs(vecs, count, vecIndex, vecOffset, length);
		}
		if (status != B_OK)
			return status;
		pos += length;
		left -= length;
	}
	*_length -= left;
	return B_OK;
}


#ifndef FS_SHELL


struct io_cookie {
	Volume*		volume;
	off_t		start;
	size_t		count;
	file_io_vec	vecs[1];
};


/*!	Finds the places for the whole request first, as the hooks are called by
	threads that must not wait for our lock.
*/
status_t
Inode::IO(io_request* request)
{
#if KDEBUG_RW_LOCK_DEBUG
	// StartIO() and EndIO() are called by different threads
	return B_UNSUPPORTED;
#endif

	const off_t start = io_request_offset(request);
	const off_t length = io_request_length(request);
	if (start < 0 || length <= 0 || (fInline & F2FS_INLINE_DATA) != 0
		|| request->Buffer()->IsUser())
		return B_UNSUPPORTED;
			// lets the VFS use the methods above

	const size_t maxCount = length / F2FS_BLOCK_SIZE + 2;
	const size_t cookieSize = sizeof(io_cookie)
		+ maxCount * sizeof(file_io_vec);
	// _WriteMapped() needs a block, and must not fail for want of memory
	io_cookie* cookie = (io_cookie*)malloc(cookieSize
		+ (io_request_is_write(request) ? F2FS_BLOCK_SIZE : 0));
	if (cookie == NULL)
		return B_UNSUPPORTED;
	cookie->volume = fVolume;
	cookie->start = start;
	cookie->count = 0;

	status_t status = B_OK;
	if (io_request_is_write(request)) {
		size_t mapped;
		status = _MapForWrite(start, length, cookie->vecs, maxCount,
			&cookie->count, &mapped);
		if (status == B_OK && (off_t)mapped != length) {
			// There is little room, or the file was cut meanwhile;
			// WritePages() can do it in parts. The file already refers to the
			// new blocks, so they need their data before a checkpoint can go
			// on.
			status = _WriteMapped(cookie, request,
				(uint8*)cookie + cookieSize);
			if (status != B_OK)
				fVolume->Fail(status);
			fVolume->EndIO();
			status = B_ENTRY_NOT_FOUND;
		}
		if (status == B_ENTRY_NOT_FOUND) {
			free(cookie);
			return B_UNSUPPORTED;
		}
	} else {
		ReadLocker locker(fVolume->Lock());
		if ((fInline & F2FS_INLINE_DATA) != 0) {
			free(cookie);
			return B_UNSUPPORTED;
		}
		off_t left = min_c(length, (off_t)(blocks_for(fSize) * F2FS_BLOCK_SIZE)
			- start);
		for (off_t pos = start; status == B_OK && left > 0;) {
			file_io_vec& vec = cookie->vecs[cookie->count];
			status = _Map(pos, left, vec);
			if (status == B_OK && vec.offset < 0) {
				// leave holes to ReadPages()
				free(cookie);
				return B_UNSUPPORTED;
			}
			if (status == B_OK) {
				pos += vec.length;
				left -= vec.length;
				cookie->count++;
			}
		}
		if (status == B_OK)
			fVolume->StartIO();
	}
	if (status != B_OK) {
		free(cookie);
		notify_io_request(request, status);
		return status;
	}

	return do_iterative_fd_io(fVolume->Device(), request, &_GetVecsHook,
		&_FinishedHook, cookie);
}


/*!	Writes the first part of the request to the places in \a cookie.
	\a buffer has room for a block.
*/
status_t
Inode::_WriteMapped(const io_cookie* cookie, io_request* request,
	void* buffer)
{
	off_t pos = cookie->start;
	for (size_t i = 0; i < cookie->count; i++) {
		const file_io_vec& vec = cookie->vecs[i];
		for (off_t done = 0; done < vec.length;) {
			const size_t bytes = min_c(vec.length - done,
				(off_t)F2FS_BLOCK_SIZE);
			status_t status = request->CopyData(pos, buffer, bytes);
			if (status != B_OK)
				return status;
			if (write_pos(fVolume->Device(), vec.offset + done, buffer, bytes)
					!= (ssize_t)bytes)
				return B_IO_ERROR;
			done += bytes;
			pos += bytes;
		}
	}
	return B_OK;
}


/*!	Returns as many vecs as fit; the kernel asks for the rest later. */
/*static*/ status_t
Inode::_GetVecsHook(void* _cookie, io_request* request, off_t offset,
	size_t size, file_io_vec* vecs, size_t* _count)
{
	const io_cookie* cookie = (const io_cookie*)_cookie;
	off_t skip = offset - cookie->start;
	size_t count = 0;

	for (size_t i = 0; i < cookie->count && size > 0 && count < *_count; i++) {
		file_io_vec vec = cookie->vecs[i];
		if (skip >= vec.length) {
			skip -= vec.length;
			continue;
		}

		vec.offset += skip;
		vec.length = min_c(vec.length - skip, (off_t)size);
		skip = 0;
		size -= vec.length;
		vecs[count++] = vec;
	}

	*_count = count;
	return B_OK;
}


/*static*/ status_t
Inode::_FinishedHook(void* _cookie, io_request* request, status_t status,
	bool partialTransfer, size_t bytesTransferred)
{
	io_cookie* cookie = (io_cookie*)_cookie;
	if (io_request_is_write(request) && (status != B_OK || partialTransfer)) {
		// see WritePages()
		cookie->volume->Fail(status != B_OK ? status : B_IO_ERROR);
	}
	cookie->volume->EndIO();
	free(cookie);
	return B_OK;
}


#endif	// !FS_SHELL


/*!	Writes to the file cache. Space is only reserved here, so that a full
	volume is noticed in time.
*/
status_t
Inode::Write(void* cookie, off_t pos, const void* buffer, size_t* _length,
	bool append)
{
	WriteLocker writeLocker(fWriteLock);

	if (append)
		pos = fSize;
	if (pos < 0)
		return B_BAD_VALUE;
	size_t length = *_length;
	*_length = 0;
	if (length == 0)
		return B_OK;

	const off_t maxSize = _MaxBlocks() * F2FS_BLOCK_SIZE;
	if (pos >= maxSize)
		return B_FILE_TOO_LARGE;
	length = min_c((off_t)length, maxSize - pos);

	const off_t oldSize = fSize;
	const uint64 end = blocks_for(pos + length);
	uint64 block = pos / F2FS_BLOCK_SIZE;
	while (block < end) {
		uint64 next = min_c(block + kMaxReserve, end);

		Transaction transaction(fVolume);
		status_t status = transaction.Start(kNodesPerChange, next - block + 1);
		if (status == B_DEVICE_FULL) {
			const uint64 hole = _FindHole(block, next);
			if (hole != block) {
				// nothing to reserve until there, and WritePages() can
				// overwrite the blocks
				next = hole;
				status = transaction.Start(kNodesPerChange, 0, true);
			}
		}
		if (status == B_DEVICE_FULL
			&& block > (uint64)pos / F2FS_BLOCK_SIZE) {
			// write what fits
			length = block * F2FS_BLOCK_SIZE - pos;
			break;
		}
		if (status == B_OK && (fInline & F2FS_INLINE_DATA) != 0)
			status = _MoveInlineData();
		if (status == B_OK)
			status = _ReserveBlocks(block, next);
		if (status != B_OK)
			return status;

		fSize = max_c(fSize,
			min_c(pos + (off_t)length, (off_t)(next * F2FS_BLOCK_SIZE)));
		Touch(true);
		status = WriteBack();
		if (status != B_OK)
			return status;
		transaction.Done();
		block = next;
	}

	if (fSize != oldSize) {
		status_t status = file_cache_set_size(fFileCache, fSize);
		if (status == B_OK)
			status = _ClearTail(oldSize, pos);
		if (status != B_OK)
			return status;
	}

	status_t status = file_cache_write(fFileCache, cookie, pos, buffer,
		&length);
	*_length = length;
	return status;
}


status_t
Inode::SetSize(off_t size)
{
	if (size < 0)
		return B_BAD_VALUE;
	if ((uint64)size > _MaxBlocks() * F2FS_BLOCK_SIZE)
		return B_FILE_TOO_LARGE;

	WriteLocker writeLocker(fWriteLock);
	const off_t oldSize = fSize;
	if (size == oldSize)
		return B_OK;

	if (size < oldSize) {
		// The cache has to be cut without the lock, as that can wait for
		// pages that others use. So find out before whether we can go on.
		bool clearTail;
		{
			Transaction transaction(fVolume);
			status_t status = transaction.Start(kNodesPerChange, 1, true);
			if (status != B_OK)
				return status;
			transaction.Cancel(B_OK);
			clearTail = _FindHole(size / F2FS_BLOCK_SIZE, blocks_for(size))
				== blocks_for(size);
		}

		// Linux does not clear the rest of the last block when a file grows
		status_t status = clearTail ? _ClearTail(size, oldSize) : B_OK;
		if (status == B_OK)
			status = file_cache_set_size(fFileCache, size);
		if (status != B_OK)
			return status;
	}

	{
		Transaction transaction(fVolume);
		status_t status = transaction.Start(kNodesPerChange, 1,
			size < oldSize);
		if (status != B_OK) {
			if (size < oldSize)
				file_cache_set_size(fFileCache, oldSize);
			return status;
		}
		if ((fInline & F2FS_INLINE_DATA) != 0) {
			if (size < oldSize)
				status = _ShrinkInlineData(size);
			else
				status = _MoveInlineData();
			if (status == B_DEVICE_FULL)
				return transaction.Cancel(status);
		} else if (size < oldSize) {
			status = _Truncate(blocks_for(size));
			if (status == B_OK)
				status = _ClearTailOnDisk(size);
		}
		if (status == B_OK) {
			fSize = size;
			Touch(true);
			status = WriteBack();
		}
		if (status != B_OK)
			return status;
		transaction.Done();
	}

	if (size < oldSize)
		return B_OK;

	status_t status = file_cache_set_size(fFileCache, size);
	if (status == B_OK)
		status = _ClearTail(oldSize, size);
	return status;
}


// #pragma mark - metadata


/*!	Writes the header of the inode. */
status_t
Inode::WriteBack()
{
	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status == B_OK)
		status = node.MakeWritable();
	if (status != B_OK)
		return status;

	f2fs_inode& inode = node.WritableNode().inode;
	inode.mode = LE16(fMode);
	inode.inline_flags = fInline;
	inode.uid = LE32(fUID);
	inode.gid = LE32(fGID);
	inode.link_count = LE32(fLinkCount);
	inode.size = LE64(fSize);
	inode.block_count = LE64(fBlocks);
	inode.access_time = LE64(fAccessTime.tv_sec);
	inode.access_nsec = LE32(fAccessTime.tv_nsec);
	inode.change_time = LE64(fChangeTime.tv_sec);
	inode.change_nsec = LE32(fChangeTime.tv_nsec);
	inode.modification_time = LE64(fModificationTime.tv_sec);
	inode.modification_nsec = LE32(fModificationTime.tv_nsec);
	inode.directory_depth = LE32(fDepth);
	inode.xattr_nid = LE32(fXattrNode);

	// the extent is a cache of addresses that we do not keep up to date
	memset(&inode.extent, 0, sizeof(inode.extent));
	fHasExtent = false;
	fChangeVersion = fVolume->Version();
	return B_OK;
}


status_t
Inode::UpdateStat(const struct stat& stat, uint32 mask)
{
	if ((mask & B_STAT_MODE) != 0)
		fMode = (fMode & ~S_IUMSK) | (stat.st_mode & S_IUMSK);
	if ((mask & B_STAT_UID) != 0)
		fUID = stat.st_uid;
	if ((mask & B_STAT_GID) != 0)
		fGID = stat.st_gid;
	if ((mask & B_STAT_ACCESS_TIME) != 0)
		fAccessTime = stat.st_atim;

	Touch(false);
	if ((mask & B_STAT_MODIFICATION_TIME) != 0)
		fModificationTime = stat.st_mtim;
	if ((mask & B_STAT_CHANGE_TIME) != 0)
		fChangeTime = stat.st_ctim;
	return WriteBack();
}


void
Inode::Touch(bool modified)
{
	get_current_time(fChangeTime);
	if (modified)
		fModificationTime = fChangeTime;
}


/*!	The inode also knows its own name, for recovery by Linux. */
status_t
Inode::SetName(ino_t parent, const char* name)
{
	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status == B_OK)
		status = node.MakeWritable();
	if (status != B_OK)
		return status;

	f2fs_inode& inode = node.WritableNode().inode;
	const size_t length = strlen(name);
	memset(inode.name, 0, sizeof(inode.name));
	memcpy(inode.name, name, length);
	inode.name_length = LE32(length);
	inode.parent = LE32(parent);
	fChangeVersion = fVolume->Version();
	return B_OK;
}


/*!	Frees everything the inode uses, and itself. */
status_t
Inode::Delete()
{
	Transaction transaction(fVolume);
	status_t status = transaction.Start(1, 0, true);
	if (status != B_OK)
		return status;

	if (!S_ISREG(fMode) && !S_ISDIR(fMode) && !S_ISLNK(fMode)) {
		// has a device number instead of addresses
	} else if ((fInline & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)) == 0) {
		status = _Truncate(0);
		if (status != B_OK)
			return status;
	}

	NodeBlock node(fVolume);
	if (fXattrNode != 0) {
		status = node.SetTo(fXattrNode, fID, F2FS_XATTR_NODE_OFFSET);
		if (status == B_OK)
			status = node.Free();
		if (status != B_OK)
			return status;
	}
	status = node.SetTo(fID, fID);
	if (status == B_OK)
		status = node.Free();
	if (status != B_OK)
		return status;

	fVolume->AddInodes(-1);
	fVolume->RemoveOrphan(fID);
	transaction.Done();
	return B_OK;
}


/*!	Copies the path to \a buffer, and sets \a *_size to its full length. */
status_t
Inode::ReadLink(char* buffer, size_t* _size)
{
	if (!IsSymLink())
		return B_BAD_VALUE;
	if (IsEncrypted())
		return B_NOT_ALLOWED;

	const size_t length = min_c(*_size, (size_t)fSize);
	if ((fInline & F2FS_INLINE_DATA) != 0) {
		NodeBlock node(fVolume);
		status_t status = node.SetTo(fID, fID);
		if (status != B_OK)
			return status;
		if (fSize > (off_t)_InlineSize())
			return B_BAD_DATA;
		memcpy(buffer, _InlineData(node), length);
	} else {
		file_io_vec vec;
		status_t status = _Map(0, fSize, vec);
		if (status != B_OK)
			return status;
		if (vec.offset < 0)
			return B_BAD_DATA;
		const off_t block = vec.offset / F2FS_BLOCK_SIZE;
		const void* data = block_cache_get(fVolume->BlockCache(), block);
		if (data == NULL)
			return B_IO_ERROR;
		memcpy(buffer, data, length);
		block_cache_put(fVolume->BlockCache(), block);
	}

	*_size = fSize;
	return B_OK;
}


/*!	Sets the path of a new symbolic link. */
status_t
Inode::SetLink(const char* path)
{
	NodeBlock node(fVolume);
	uint32 index;
	uint32 count;
	status_t status = _GetDataNode(0, true, node, index, count);
	if (status != B_OK)
		return status;

	uint32 block;
	status = _AllocateData(node, index, &block);
	if (status != B_OK)
		return status;
	void* data = block_cache_get_empty(fVolume->BlockCache(), block,
		fVolume->CacheTransaction());
	if (data == NULL)
		return B_NO_MEMORY;
	fSize = strlen(path);
	memcpy(data, path, fSize);
	block_cache_put(fVolume->BlockCache(), block);
	return WriteBack();
}


// #pragma mark - private


status_t
Inode::_InitFrom(const f2fs_inode& inode)
{
	fMode = LE16(inode.mode);
	fAdvise = inode.advise;
	fInline = inode.inline_flags;
	fUID = LE32(inode.uid);
	fGID = LE32(inode.gid);
	fLinkCount = LE32(inode.link_count);
	fBlocks = LE64(inode.block_count);
	fAccessTime.tv_sec = LE64(inode.access_time);
	fAccessTime.tv_nsec = LE32(inode.access_nsec);
	fChangeTime.tv_sec = LE64(inode.change_time);
	fChangeTime.tv_nsec = LE32(inode.change_nsec);
	fModificationTime.tv_sec = LE64(inode.modification_time);
	fModificationTime.tv_nsec = LE32(inode.modification_nsec);
	fCreationTime = fModificationTime;
	fDepth = LE32(inode.directory_depth);
	fLevel = inode.directory_level;
	fXattrNode = LE32(inode.xattr_nid);
	fFlags = LE32(inode.flags);
	fHasExtent = inode.extent.length != 0;

	const uint64 size = LE64(inode.size);
	const bool hasData = S_ISREG(fMode) || S_ISDIR(fMode) || S_ISLNK(fMode);
	if (!hasData && !S_ISCHR(fMode) && !S_ISBLK(fMode)
		&& (fMode & S_IFMT) != S_IFIFO && (fMode & S_IFMT) != S_IFSOCK)
		return B_BAD_DATA;

	// At the beginning of the addresses there can be more attributes, and at
	// the end extended attributes
	const f2fs_inode_extra& extra = *(const f2fs_inode_extra*)inode.addresses;
	fExtraAddresses = 0;
	if ((fInline & F2FS_INLINE_EXTRA) != 0) {
		const uint32 extraSize = LE16(extra.size);
		if (extraSize < 4 || extraSize % 4 != 0 || extraSize > 256)
			return B_BAD_DATA;
		fExtraAddresses = extraSize / 4;

		if (fVolume->HasFeature(F2FS_FEATURE_CREATION_TIME)
			&& extraSize >= offsetof(f2fs_inode_extra, compressed_blocks)) {
			fCreationTime.tv_sec = LE64(extra.creation_time);
			fCreationTime.tv_nsec = LE32(extra.creation_nsec);
		}
	}
	fXattrAddresses = 0;
	if (fExtraAddresses > 0
		&& fVolume->HasFeature(F2FS_FEATURE_FLEXIBLE_INLINE_XATTR))
		fXattrAddresses = LE16(extra.inline_xattr_size);
	else if ((fInline & (F2FS_INLINE_XATTR | F2FS_INLINE_DENTRY)) != 0)
		fXattrAddresses = F2FS_INLINE_XATTR_ADDRESSES;
	if (fXattrAddresses > F2FS_ADDRESSES_PER_INODE - fExtraAddresses - 32
		|| ((fInline & F2FS_INLINE_XATTR) != 0
			&& fXattrAddresses * 4 < sizeof(f2fs_xattr_header)))
		return B_BAD_DATA;

	if (!hasData) {
		fDevice = LE32(inode.addresses[fExtraAddresses]);
		if (fDevice == 0)
			fDevice = LE32(inode.addresses[fExtraAddresses + 1]);
		return B_OK;
	}

	if (size > _MaxBlocks() * F2FS_BLOCK_SIZE
		|| (S_ISLNK(fMode) && size > F2FS_BLOCK_SIZE)
		|| (S_ISDIR(fMode)
			&& (size > (uint64)kMaxDirectoryBlocks * F2FS_BLOCK_SIZE
			|| fDepth > F2FS_MAX_DIRECTORY_DEPTH
			|| (fInline & F2FS_INLINE_DATA) != 0))
		|| (!S_ISDIR(fMode) && (fInline & F2FS_INLINE_DENTRY) != 0)
		|| ((fInline & F2FS_INLINE_DATA) != 0 && size > _InlineSize()))
		return B_BAD_DATA;
	fSize = size;
	return B_OK;
}


uint64
Inode::_MaxBlocks() const
{
	const uint64 n = F2FS_ADDRESSES_PER_NODE;
	return _AddressCount() + 2 * n + 2 * n * n + n * n * n;
}


/*!	Finds the node with the address of the data block \a block of the file:
	it is at \a index there, and \a count tells how many addresses follow in
	the node (including this one).
	If there is none and \a create is not set, returns B_ENTRY_NOT_FOUND and
	sets \a count to the number of blocks this is certainly also true for.
*/
status_t
Inode::_GetDataNode(uint64 block, bool create, NodeBlock& node,
	uint32& index, uint32& count)
{
	status_t status = node.SetTo(fID, fID);
	if (status != B_OK)
		return status;

	if (block < _AddressCount()) {
		index = block;
		count = _AddressCount() - block;
		return B_OK;
	}
	block -= _AddressCount();

	// Nodes are numbered depth first; the number is stored with the node
	const uint32 n = F2FS_ADDRESSES_PER_NODE;
	uint32 path[3];
	uint32 numbers[3];
	int32 depth;
	uint32 slot;
		// in the nids of the inode

	index = block % n;
	count = n - index;
	if (block < 2 * n) {
		slot = block / n;
		numbers[0] = 1 + slot;
		depth = 1;
	} else if (block < 2 * n + (uint64)2 * n * n) {
		block -= 2 * n;
		slot = 2 + block / ((uint64)n * n);
		path[1] = block / n % n;
		numbers[0] = 3 + (slot - 2) * (n + 1);
		numbers[1] = numbers[0] + 1 + path[1];
		depth = 2;
	} else {
		block -= 2 * n + (uint64)2 * n * n;
		if (block >= (uint64)n * n * n)
			return B_BAD_VALUE;
		slot = 4;
		path[1] = block / ((uint64)n * n);
		path[2] = block / n % n;
		numbers[0] = 5 + 2 * n;
		numbers[1] = numbers[0] + 1 + path[1] * (n + 1);
		numbers[2] = numbers[1] + 1 + path[2];
		depth = 3;
	}

	for (int32 level = 0; level < depth; level++) {
		uint32 nid = LE32(level == 0
			? node.Node().inode.nids[slot] : node.Node().nids[path[level]]);
		if (nid != 0) {
			status = node.SetTo(nid, fID, numbers[level]);
			if (status == B_ENTRY_NOT_FOUND)
				status = B_BAD_DATA;
			if (status != B_OK)
				return status;
			continue;
		}
		if (!create)
			return B_ENTRY_NOT_FOUND;

		status = fVolume->Nodes().FindFree(&nid);
		if (status == B_OK)
			status = node.MakeWritable();
		if (status != B_OK)
			return status;
		if (level == 0)
			node.WritableNode().inode.nids[slot] = LE32(nid);
		else
			node.WritableNode().nids[path[level]] = LE32(nid);
		status = node.SetToNew(nid, fID, numbers[level], IsDirectory());
		if (status != B_OK)
			return status;
		fBlocks++;
	}
	return B_OK;
}


uint32
Inode::_Address(const NodeBlock& node, uint32 index) const
{
	return LE32(node.ID() == (uint32)fID
		? node.Node().inode.addresses[fExtraAddresses + index]
		: node.Node().addresses[index]);
}


status_t
Inode::_SetAddress(NodeBlock& node, uint32 index, uint32 address)
{
	status_t status = node.MakeWritable();
	if (status != B_OK)
		return status;

	if (node.ID() == (uint32)fID)
		node.WritableNode().inode.addresses[fExtraAddresses + index]
			= LE32(address);
	else
		node.WritableNode().addresses[index] = LE32(address);
	return B_OK;
}


/*!	Gives the data at \a index of \a node a new block, and frees the old one. */
status_t
Inode::_AllocateData(NodeBlock& node, uint32 index, uint32* _block)
{
	const uint32 oldAddress = _Address(node, index);
	const int32 type = IsDirectory() ? F2FS_HOT_DATA : F2FS_WARM_DATA;
	status_t status = fVolume->GetSegments().Allocate(type, node.ID(), index,
		node.Version(), _block);
	if (status == B_OK)
		status = _SetAddress(node, index, *_block);
	if (status == B_OK && oldAddress != F2FS_NULL_ADDRESS)
		status = _FreeData(oldAddress);
	if (status != B_OK)
		return status;

	fBlocks++;
	fVolume->AddBlocks(1);
	return B_OK;
}


status_t
Inode::_FreeData(uint32 address)
{
	if (address == F2FS_NEW_ADDRESS)
		fVolume->GetSegments().ReserveData(-1);
	else if (fVolume->IsMainBlock(address))
		fVolume->GetSegments().Free(address);
	else
		return B_BAD_DATA;

	fBlocks--;
	fVolume->AddBlocks(-1);
	return B_OK;
}


/*!	Frees the data from \a firstBlock on, and the nodes for it. */
status_t
Inode::_Truncate(uint64 firstBlock)
{
	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status != B_OK)
		return status;

	for (uint32 i = _AddressCount(); i-- > 0 && i >= firstBlock;) {
		const uint32 address = _Address(node, i);
		if (address == F2FS_NULL_ADDRESS)
			continue;
		status = _FreeData(address);
		if (status == B_OK)
			status = _SetAddress(node, i, F2FS_NULL_ADDRESS);
		if (status != B_OK)
			return status;
	}

	const uint64 n = F2FS_ADDRESSES_PER_NODE;
	uint64 start = _AddressCount();
	uint32 number = 1;
		// see _GetDataNode()
	for (int32 i = 0; i < F2FS_NIDS_PER_INODE; i++) {
		const int32 depth = i < 2 ? 1 : i < 4 ? 2 : 3;
		const uint64 span = depth == 1 ? n : depth == 2 ? n * n : n * n * n;
		const uint32 nid = LE32(node.Node().inode.nids[i]);
		if (nid != 0 && firstBlock < start + span) {
			bool freed;
			status = _TruncateNode(nid, number, depth, start, firstBlock,
				&freed);
			if (status == B_OK && freed) {
				status = node.MakeWritable();
				if (status == B_OK)
					node.WritableNode().inode.nids[i] = 0;
			}
			if (status != B_OK)
				return status;
		}
		start += span;
		number += depth == 1 ? 1 : n + 1;
	}
	return B_OK;
}


/*!	Truncates the part of the file below the node \a nid, which begins with the
	block \a start. \a depth is 1 for a node with addresses, and \a number the
	offset of the node in the file.
*/
status_t
Inode::_TruncateNode(uint32 nid, uint32 number, int32 depth, uint64 start,
	uint64 firstBlock, bool* _freed)
{
	const uint64 n = F2FS_ADDRESSES_PER_NODE;
	const uint64 span = depth == 1 ? 1 : depth == 2 ? n : n * n;
	const bool all = firstBlock <= start;

	NodeBlock node(fVolume);
	status_t status = node.SetTo(nid, fID, number);
	if (status == B_ENTRY_NOT_FOUND)
		status = B_BAD_DATA;
	if (status != B_OK)
		return status;

	for (uint32 i = all ? 0 : (firstBlock - start) / span; i < n; i++) {
		// the arrays of addresses and nids are the same
		const uint32 value = LE32(node.Node().addresses[i]);
		if (value == 0)
			continue;

		bool freed = true;
		if (depth == 1)
			status = _FreeData(value);
		else {
			status = _TruncateNode(value,
				number + 1 + i * (depth == 2 ? 1 : n + 1), depth - 1,
				start + i * span, firstBlock, &freed);
		}
		if (status == B_OK && freed && !all) {
			status = node.MakeWritable();
			if (status == B_OK)
				node.WritableNode().addresses[i] = 0;
		}
		if (status != B_OK)
			return status;
	}

	*_freed = all;
	if (!all)
		return B_OK;
	fBlocks--;
	return node.Free();
}


/*!	Turns the holes in this part of the file into reserved blocks. */
status_t
Inode::_ReserveBlocks(uint64 first, uint64 end)
{
	NodeBlock node(fVolume);
	while (first < end) {
		uint32 index;
		uint32 count;
		status_t status = _GetDataNode(first, true, node, index, count);
		if (status != B_OK)
			return status;

		for (; count > 0 && first < end; count--, index++, first++) {
			if (_Address(node, index) != F2FS_NULL_ADDRESS)
				continue;
			status = _SetAddress(node, index, F2FS_NEW_ADDRESS);
			if (status != B_OK)
				return status;
			fBlocks++;
			fVolume->AddBlocks(1);
			fVolume->GetSegments().ReserveData(1);
		}
	}
	return B_OK;
}


/*!	Returns the first block from \a first on that does not exist and is not
	reserved, or \a end.
*/
uint64
Inode::_FindHole(uint64 first, uint64 end)
{
	if ((fInline & F2FS_INLINE_DATA) != 0)
		return first;

	NodeBlock node(fVolume);
	while (first < end) {
		uint32 index;
		uint32 count;
		if (_GetDataNode(first, false, node, index, count) != B_OK)
			return first;
		for (; count > 0 && first < end; count--, index++, first++) {
			if (_Address(node, index) == F2FS_NULL_ADDRESS)
				return first;
		}
	}
	return end;
}


/*!	Clears the rest of the block with \a from in it, but not from \a to on.
	When a file grows, what was in its last block behind the old end may be
	anything.
*/
status_t
Inode::_ClearTail(off_t from, off_t to)
{
	static const uint8 kZeros[F2FS_BLOCK_SIZE] = {};

	const off_t end = min_c(to, (off_t)(blocks_for(from) * F2FS_BLOCK_SIZE));
	if (from >= end)
		return B_OK;
	size_t length = end - from;
	return file_cache_write(fFileCache, NULL, from, kZeros, &length);
}


/*!	Like _ClearTail(), but the zeros are there before a checkpoint can have the
	new size. Has to be called in a transaction, for a file without inline data.
*/
status_t
Inode::_ClearTailOnDisk(off_t from)
{
	const uint32 length = from % F2FS_BLOCK_SIZE;
	if (length == 0)
		return B_OK;

	NodeBlock node(fVolume);
	uint32 index;
	uint32 count;
	status_t status = _GetDataNode(from / F2FS_BLOCK_SIZE, false, node, index,
		count);
	if (status != B_OK)
		return status == B_ENTRY_NOT_FOUND ? B_OK : status;

	uint32 address = _Address(node, index);
	if (!fVolume->IsMainBlock(address))
		return B_OK;

	uint8* buffer = (uint8*)malloc(F2FS_BLOCK_SIZE);
	MemoryDeleter deleter(buffer);
	if (buffer == NULL || _ReadBlock(address, buffer) != B_OK) {
		// no reason to give up the volume: the cache has the zeros as well
		return B_OK;
	}
	memset(buffer + length, 0, F2FS_BLOCK_SIZE - length);

	Segments& segments = fVolume->GetSegments();
	if (!segments.IsFresh(address)
		&& segments.HasRoom(kNodesPerChange, 1, true)) {
		status = _AllocateData(node, index, &address);
		if (status != B_OK)
			return status;
	}
	if (write_pos(fVolume->Device(), (off_t)address * F2FS_BLOCK_SIZE, buffer,
			F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
		return B_IO_ERROR;
	return B_OK;
}


status_t
Inode::_ShrinkInlineData(off_t size)
{
	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status == B_OK)
		status = node.MakeWritable();
	if (status != B_OK)
		return status;

	memset(_InlineData(node) + size, 0, fSize - size);
	if (size == 0)
		fInline &= ~F2FS_INLINE_DATA_EXISTS;
	return B_OK;
}


/*!	Moves data that is stored in the inode to a block. Nothing was changed if
	this returns B_DEVICE_FULL.
*/
status_t
Inode::_MoveInlineData()
{
	if (fVolume->CountFreeBlocks() == 0)
		return B_DEVICE_FULL;

	NodeBlock node(fVolume);
	status_t status = node.SetTo(fID, fID);
	if (status == B_OK)
		status = node.MakeWritable();
	if (status != B_OK)
		return status;

	uint8* block = (uint8*)calloc(1, F2FS_BLOCK_SIZE);
	if (block == NULL)
		return B_NO_MEMORY;
	MemoryDeleter blockDeleter(block);
	memcpy(block, _InlineData(node), fSize);

	memset(_InlineData(node), 0, _InlineSize());
	fInline &= ~(F2FS_INLINE_DATA | F2FS_INLINE_DATA_EXISTS);
	if (fSize > 0) {
		uint32 address;
		status = _SetAddress(node, 0, F2FS_NULL_ADDRESS);
		if (status == B_OK)
			status = _AllocateData(node, 0, &address);
		if (status != B_OK)
			return status;
		// not through the block cache, as the file cache does not use it
		if (write_pos(fVolume->Device(), (off_t)address * F2FS_BLOCK_SIZE,
				block, F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
			return B_IO_ERROR;
	}
	node.Unset();
	return WriteBack();
}


/*!	Finds out where the data at \a pos is, and how much follows there. The
	offset in \a vec is -1 for a hole.
*/
status_t
Inode::_Map(off_t pos, size_t length, file_io_vec& vec)
{
	if (IsCompressed()) {
		// only the first address of a cluster tells that it is compressed
		return B_NOT_SUPPORTED;
	}

	uint64 block = pos / F2FS_BLOCK_SIZE;
	const uint32 blockOffset = pos % F2FS_BLOCK_SIZE;

	NodeBlock node(fVolume);
	uint32 index;
	uint32 count;
	status_t status = _GetDataNode(block, false, node, index, count);
	if (status == B_ENTRY_NOT_FOUND) {
		vec.offset = -1;
		vec.length = min_c((off_t)length,
			(off_t)count * F2FS_BLOCK_SIZE - blockOffset);
		return B_OK;
	}
	if (status != B_OK)
		return status;

	const uint32 first = _Address(node, index);
	const bool hole = first == F2FS_NULL_ADDRESS || first == F2FS_NEW_ADDRESS;
	if (!hole && !fVolume->IsMainBlock(first))
		return B_BAD_DATA;

	uint32 blocks = 1;
	while (blocks < count && (off_t)blocks * F2FS_BLOCK_SIZE - blockOffset
			< (off_t)length) {
		const uint32 next = _Address(node, index + blocks);
		if (hole ? next != F2FS_NULL_ADDRESS && next != F2FS_NEW_ADDRESS
				: next != first + blocks || !fVolume->IsMainBlock(next))
			break;
		blocks++;
	}

	vec.offset = hole ? -1 : (off_t)first * F2FS_BLOCK_SIZE + blockOffset;
	vec.length = min_c((off_t)length,
		(off_t)blocks * F2FS_BLOCK_SIZE - blockOffset);
	return B_OK;
}


/*!	Finds places for up to \a length bytes at \a pos, and calls StartIO() if
	that worked. May stop early when \a maxCount is not enough.
	Returns B_ENTRY_NOT_FOUND if \a pos is behind the end of the file: the cache
	does not wait for pages that are being written when a file gets shorter.
	Such pages must not get a block, as their old contents would be back when
	the file grows again.
*/
status_t
Inode::_MapForWrite(off_t pos, size_t length, file_io_vec* vecs,
	size_t maxCount, size_t* _count, size_t* _length)
{
	Transaction transaction(fVolume);
	status_t status = transaction.Start(kNodesPerChange, 0, true);
	if (status != B_OK)
		return status;
	const off_t end = blocks_for(fSize) * F2FS_BLOCK_SIZE;
	if (pos >= end)
		return transaction.Cancel(B_ENTRY_NOT_FOUND);
	length = min_c((off_t)length, end - pos);
	if ((fInline & F2FS_INLINE_DATA) != 0) {
		status = _MoveInlineData();
		if (status == B_DEVICE_FULL)
			return transaction.Cancel(status);
		if (status != B_OK)
			return status;
	}
	if (fHasExtent) {
		status = WriteBack();
		if (status != B_OK)
			return status;
	}

	Segments& segments = fVolume->GetSegments();
	const uint64 oldBlocks = fBlocks;
	status_t result = B_OK;
		// of the block that made us stop
	size_t vecCount = 0;
	size_t done = 0;
	uint32 index = 0;
	uint32 count = 0;
	NodeBlock node(fVolume);

	while (done < length && vecCount < maxCount) {
		const uint32 blockOffset = (pos + done) % F2FS_BLOCK_SIZE;
		const size_t bytes = min_c(length - done,
			(size_t)(F2FS_BLOCK_SIZE - blockOffset));
		const uint64 block = (pos + done) / F2FS_BLOCK_SIZE;
		const bool hasRoom = segments.HasRoom(kNodesPerChange, 1, true);

		uint32 address = F2FS_NULL_ADDRESS;
		if (count == 0) {
			if (done > 0 && !hasRoom)
				break;
			status = _GetDataNode(block, false, node, index, count);
			if (status == B_ENTRY_NOT_FOUND)
				count = 0;
			else if (status != B_OK)
				return status;
		}
		if (count > 0)
			address = _Address(node, index);

		if (address == F2FS_NULL_ADDRESS) {
			// A hole that was written to via mmap(). There is no space
			// reserved for it, nor for the nodes it may need. Leave enough to
			// delete something.
			if (!segments.HasRoom(kNodesPerChange, 1, false)
				|| fVolume->CountFreeBlocks() < kNodesPerChange) {
				result = B_DEVICE_FULL;
				break;
			}
			if (count == 0) {
				status = _GetDataNode(block, true, node, index, count);
				if (status != B_OK)
					return status;
			}
		}
		const bool isBlock = address != F2FS_NULL_ADDRESS
			&& address != F2FS_NEW_ADDRESS;
		if (isBlock && !fVolume->IsMainBlock(address)) {
			result = B_BAD_DATA;
			break;
		}

		// overwrite a block of the last checkpoint only if there is no room
		if (!isBlock || (hasRoom && !segments.IsFresh(address))) {
			MemoryDeleter contents;
			if (bytes != F2FS_BLOCK_SIZE) {
				// before anything changes, so that an error is not the end of
				// the volume
				contents.SetTo(calloc(1, F2FS_BLOCK_SIZE));
				result = contents.Get() != NULL ? B_OK : B_NO_MEMORY;
				if (result == B_OK && isBlock)
					result = _ReadBlock(address, contents.Get());
				if (result != B_OK)
					break;
			}
			status = _AllocateData(node, index, &address);
			if (status == B_OK && contents.Get() != NULL
				&& write_pos(fVolume->Device(),
					(off_t)address * F2FS_BLOCK_SIZE, contents.Get(),
					F2FS_BLOCK_SIZE) != F2FS_BLOCK_SIZE)
				status = B_IO_ERROR;
			if (status != B_OK)
				return status;
		}

		const off_t offset = (off_t)address * F2FS_BLOCK_SIZE + blockOffset;
		if (vecCount > 0 && vecs[vecCount - 1].offset
				+ vecs[vecCount - 1].length == offset)
			vecs[vecCount - 1].length += bytes;
		else {
			vecs[vecCount].offset = offset;
			vecs[vecCount].length = bytes;
			vecCount++;
		}
		done += bytes;
		index++;
		count--;
	}
	node.Unset();

	if (fBlocks != oldBlocks) {
		status = WriteBack();
		if (status != B_OK)
			return status;
	}

	fChangeVersion = fVolume->Version();
		// also for a block that is overwritten: fsync() has to flush it
	transaction.Done();
	if (done == 0)
		return result != B_OK ? result : B_DEVICE_FULL;

	*_count = vecCount;
	*_length = done;
	fVolume->StartIO();
	return B_OK;
}


/*!	Reads a block of the file from the disk, to change a part of it. The page
	writer may just be writing it, so this waits for that.
*/
status_t
Inode::_ReadBlock(uint32 address, void* buffer)
{
	status_t status = fVolume->WaitForIO();
	if (status != B_OK)
		return status;
	return read_pos(fVolume->Device(), (off_t)address * F2FS_BLOCK_SIZE,
		buffer, F2FS_BLOCK_SIZE) == F2FS_BLOCK_SIZE ? B_OK : B_IO_ERROR;
}
