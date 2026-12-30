/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "Volume.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AutoDeleter.h>
#include <util/AutoLock.h>
#include <util/Lz4.h>

#include <zlib.h>
#ifdef ZSTD_ENABLED
#	include <zstd.h>
#endif

#include "DeviceOpener.h"
#include "decompress.h"

extern "C" {
#include "xz/xz.h"
}


#define ERROR(x...) dprintf("squashfs: " x)


Volume::Volume(fs_volume* volume)
	:
	fFSVolume(volume),
	fDevice(-1),
	fBlockSize(0),
	fRootID(0),
	fIDBlocks(NULL),
	fFragmentBlocks(NULL),
	fExportBlocks(NULL),
	fAttributeBlocks(NULL),
	fAttributeStart(0),
	fAttributeCount(0),
	fUseCounter(0),
	fReadBuffer(NULL),
	fReadBufferSize(0),
	fXZ(NULL),
	fLZMA(NULL),
	fZstd(NULL)
{
	fName[0] = '\0';
	memset(&fSuperBlock, 0, sizeof(fSuperBlock));
	memset(fMetadataCache, 0, sizeof(fMetadataCache));
	memset(fDataCache, 0, sizeof(fDataCache));
	mutex_init(&fLock, "squashfs volume");
	mutex_init(&fDirectoryLock, "squashfs directories");
}


Volume::~Volume()
{
	_FreeCache(fMetadataCache, kMetadataCacheSize);
	_FreeCache(fDataCache, kDataCacheSize);
	free(fReadBuffer);
	free(fIDBlocks);
	free(fFragmentBlocks);
	free(fExportBlocks);
	free(fAttributeBlocks);
	if (fXZ != NULL)
		xz_dec_end(fXZ);
	if (fLZMA != NULL)
		xz_dec_microlzma_end(fLZMA);
#ifdef ZSTD_ENABLED
	ZSTD_freeDCtx(fZstd);
#endif
	if (fDevice >= 0)
		close(fDevice);
	mutex_destroy(&fLock);
	mutex_destroy(&fDirectoryLock);
}


status_t
Volume::Mount(const char* deviceName)
{
	DeviceOpener opener(deviceName, O_RDONLY);
	if (opener.Device() < B_OK) {
		ERROR("could not open %s\n", deviceName);
		return opener.Device();
	}

	off_t deviceSize;
	status_t status = opener.GetSize(&deviceSize);
	if (status != B_OK)
		return status;

	fDevice = opener.Device();
	status = _Mount(deviceSize);
	if (status != B_OK) {
		fDevice = -1;
			// the opener closes it
		return status;
	}

	opener.Keep();
	return B_OK;
}


status_t
Volume::_Mount(off_t deviceSize)
{
	status_t status = Identify(fDevice, &fSuperBlock);
	if (status != B_OK)
		return status;
	if (fSuperBlock.bytes_used > (uint64)deviceSize) {
		ERROR("the image is larger than the device\n");
		return B_BAD_DATA;
	}

	fBlockSize = fSuperBlock.block_size;
	fRootID = squashfs_vnode_id(fSuperBlock.root_inode);

	switch (fSuperBlock.compressor) {
		case SQUASHFS_COMPRESSOR_GZIP:
		case SQUASHFS_COMPRESSOR_LZO:
		case SQUASHFS_COMPRESSOR_LZ4:
			break;
		case SQUASHFS_COMPRESSOR_LZMA:
			// a block never refers back further than the block itself
			fLZMA = xz_dec_microlzma_alloc(XZ_PREALLOC,
				max_c(fBlockSize, SQUASHFS_METADATA_SIZE));
			if (fLZMA == NULL)
				return B_NO_MEMORY;
			break;
		case SQUASHFS_COMPRESSOR_XZ:
			// mksquashfs uses a dictionary no larger than the block size,
			// and at least 8 KiB for metadata blocks
			fXZ = xz_dec_init(XZ_PREALLOC,
				max_c(fBlockSize, SQUASHFS_METADATA_SIZE));
			if (fXZ == NULL)
				return B_NO_MEMORY;
			break;
#ifdef ZSTD_ENABLED
		case SQUASHFS_COMPRESSOR_ZSTD:
			fZstd = ZSTD_createDCtx();
			if (fZstd == NULL)
				return B_NO_MEMORY;
			break;
#endif
		default:
			ERROR("compressor %u is not supported\n",
				fSuperBlock.compressor);
			return B_NOT_SUPPORTED;
	}

	fReadBufferSize = max_c(fBlockSize, SQUASHFS_METADATA_SIZE + 2);
	fReadBuffer = (uint8*)malloc(fReadBufferSize);
	if (fReadBuffer == NULL)
		return B_NO_MEMORY;

	status = _InitCache(fMetadataCache, kMetadataCacheSize,
		SQUASHFS_METADATA_SIZE);
	if (status == B_OK)
		status = _InitCache(fDataCache, kDataCacheSize, fBlockSize);
	if (status == B_OK) {
		status = _LoadTable(fSuperBlock.id_table, fSuperBlock.id_count,
			sizeof(uint32), &fIDBlocks);
	}
	if (status == B_OK && fSuperBlock.fragment_count > 0) {
		status = _LoadTable(fSuperBlock.fragment_table,
			fSuperBlock.fragment_count, sizeof(squashfs_fragment_entry),
			&fFragmentBlocks);
	}
	if (status == B_OK && fSuperBlock.export_table != SQUASHFS_INVALID_TABLE) {
		status = _LoadTable(fSuperBlock.export_table, fSuperBlock.inode_count,
			sizeof(uint64), &fExportBlocks);
	}
	if (status == B_OK && fSuperBlock.xattr_table != SQUASHFS_INVALID_TABLE) {
		// the xattr ID table has a header in front of its block list
		squashfs_xattr_table table;
		if (fSuperBlock.xattr_table >= fSuperBlock.bytes_used
			|| read_pos(fDevice, fSuperBlock.xattr_table, &table,
				sizeof(table)) != (ssize_t)sizeof(table))
			return B_BAD_DATA;
		fAttributeStart = B_LENDIAN_TO_HOST_INT64(table.kv_start);
		fAttributeCount = B_LENDIAN_TO_HOST_INT32(table.count);
		if (fAttributeStart >= fSuperBlock.bytes_used)
			return B_BAD_DATA;
		if (fAttributeCount > 0) {
			status = _LoadTable(fSuperBlock.xattr_table + sizeof(table),
				fAttributeCount, sizeof(squashfs_xattr_id), &fAttributeBlocks);
		}
	}
	return status;
}


status_t
Volume::InodePosition(ino_t id, MetadataPosition* _position) const
{
	uint64 reference = squashfs_reference(id);
	uint64 block = squashfs_inode_block(reference);
	uint32 offset = squashfs_inode_offset(reference);
	if (block >= fSuperBlock.directory_table - fSuperBlock.inode_table
		|| offset >= SQUASHFS_METADATA_SIZE)
		return B_BAD_DATA;

	_position->block = fSuperBlock.inode_table + block;
	_position->offset = offset;
	return B_OK;
}


status_t
Volume::DirectoryPosition(uint32 blockIndex, uint32 offset,
	MetadataPosition* _position) const
{
	if (fSuperBlock.directory_table + blockIndex >= fSuperBlock.bytes_used
		|| offset >= SQUASHFS_METADATA_SIZE)
		return B_BAD_DATA;

	_position->block = fSuperBlock.directory_table + blockIndex;
	_position->offset = offset;
	return B_OK;
}


/*!	Reads \a length bytes of metadata at \a position into \a buffer, which
	must be in kernel memory, and moves \a position past them. Metadata may
	continue in the next metadata block. A \a buffer of \c NULL skips the
	bytes.
*/
status_t
Volume::ReadMetadata(MetadataPosition& position, void* _buffer, size_t length)
{
	uint8* buffer = (uint8*)_buffer;
	MutexLocker locker(fLock);

	while (length > 0) {
		if (position.block + 2 > fSuperBlock.bytes_used)
			return B_BAD_DATA;

		CachedBlock* block;
		status_t status = _GetBlock(fMetadataCache, kMetadataCacheSize,
			position.block, 0, true, SQUASHFS_METADATA_SIZE, &block);
		if (status != B_OK)
			return status;

		if (position.offset >= block->size) {
			if (position.offset > block->size)
				return B_BAD_DATA;
			// the data starts in the next block
			position.block = block->next;
			position.offset = 0;
			continue;
		}

		size_t bytes = min_c(length, block->size - position.offset);
		if (buffer != NULL) {
			memcpy(buffer, block->data + position.offset, bytes);
			buffer += bytes;
		}
		length -= bytes;
		position.offset += bytes;
		if (position.offset == block->size) {
			position.block = block->next;
			position.offset = 0;
		}
	}

	return B_OK;
}


/*!	Reads \a length bytes at \a offset of the uncompressed contents of the
	data block at disk position \a position into \a buffer, which must be in
	kernel memory. \a sizeField is the size word of the block as stored in
	the file inode or the fragment table.
*/
status_t
Volume::ReadData(uint64 position, uint32 sizeField, uint32 offset,
	void* buffer, size_t length)
{
	uint32 diskSize = sizeField & SQUASHFS_BLOCK_SIZE_MASK;
	if (diskSize == 0 || diskSize > fBlockSize
		|| position > fSuperBlock.bytes_used
		|| diskSize > fSuperBlock.bytes_used - position)
		return B_BAD_DATA;

	MutexLocker locker(fLock);

	CachedBlock* block;
	status_t status = _GetBlock(fDataCache, kDataCacheSize, position, diskSize,
		(sizeField & SQUASHFS_BLOCK_UNCOMPRESSED) == 0, fBlockSize, &block);
	if (status != B_OK)
		return status;

	if (offset > block->size || length > block->size - offset)
		return B_BAD_DATA;

	memcpy(buffer, block->data + offset, length);
	return B_OK;
}


status_t
Volume::GetFragment(uint32 index, uint64* _position, uint32* _sizeField)
{
	squashfs_fragment_entry entry;
	status_t status = _ReadTableEntry(fFragmentBlocks,
		fSuperBlock.fragment_count, index, sizeof(entry), &entry);
	if (status != B_OK)
		return status;

	*_position = B_LENDIAN_TO_HOST_INT64(entry.start);
	*_sizeField = B_LENDIAN_TO_HOST_INT32(entry.size);
	return B_OK;
}


status_t
Volume::GetID(uint16 index, uint32* _id)
{
	uint32 id;
	status_t status = _ReadTableEntry(fIDBlocks, fSuperBlock.id_count, index,
		sizeof(id), &id);
	if (status != B_OK)
		return status;

	*_id = B_LENDIAN_TO_HOST_INT32(id);
	return B_OK;
}


/*!	Returns where the key/value pairs of the xattr ID \a index start and how
	many there are.
*/
status_t
Volume::GetAttributes(uint32 index, MetadataPosition* _start, uint32* _count)
{
	squashfs_xattr_id entry;
	status_t status = _ReadTableEntry(fAttributeBlocks, fAttributeCount,
		index, sizeof(entry), &entry);
	if (status != B_OK)
		return status;

	*_count = B_LENDIAN_TO_HOST_INT32(entry.count);
	return AttributeValuePosition(B_LENDIAN_TO_HOST_INT64(entry.reference),
		_start);
}


//!	Turns a reference into the key/value area into a metadata position.
status_t
Volume::AttributeValuePosition(uint64 reference,
	MetadataPosition* _position) const
{
	uint64 block = squashfs_inode_block(reference);
	uint32 offset = squashfs_inode_offset(reference);
	if (block >= fSuperBlock.bytes_used - fAttributeStart
		|| offset >= SQUASHFS_METADATA_SIZE)
		return B_BAD_DATA;

	_position->block = fAttributeStart + block;
	_position->offset = offset;
	return B_OK;
}


void
Volume::RememberDirectory(uint32 number, ino_t id)
{
	MutexLocker locker(fDirectoryLock);
	fDirectories.Insert(number, id);
		// fails when the directory is already known, which is fine
}


status_t
Volume::GetDirectoryID(uint32 number, ino_t* _id)
{
	{
		MutexLocker locker(fDirectoryLock);
		AVLTreeMap<uint32, ino_t>::Iterator iterator
			= fDirectories.Find(number);
		if (iterator.HasCurrent()) {
			*_id = iterator.Current();
			return B_OK;
		}
	}

	// The parent was never loaded, for example when a directory is opened
	// by node_ref. The export table, if there is one, maps inode numbers
	// to inode references.
	if (fExportBlocks == NULL || number == 0)
		return B_ENTRY_NOT_FOUND;

	uint64 reference;
	status_t status = _ReadTableEntry(fExportBlocks, fSuperBlock.inode_count,
		number - 1, sizeof(reference), &reference);
	if (status != B_OK)
		return status;

	*_id = squashfs_vnode_id(B_LENDIAN_TO_HOST_INT64(reference));
	return B_OK;
}


/*static*/ status_t
Volume::Identify(int fd, squashfs_super_block* superBlock)
{
	if (read_pos(fd, 0, superBlock, sizeof(*superBlock))
			!= (ssize_t)sizeof(*superBlock))
		return B_IO_ERROR;

	squashfs_super_block& sb = *superBlock;
	sb.magic = B_LENDIAN_TO_HOST_INT32(sb.magic);
	if (sb.magic != SQUASHFS_MAGIC)
		return B_BAD_VALUE;

	sb.inode_count = B_LENDIAN_TO_HOST_INT32(sb.inode_count);
	sb.modification_time = B_LENDIAN_TO_HOST_INT32(sb.modification_time);
	sb.block_size = B_LENDIAN_TO_HOST_INT32(sb.block_size);
	sb.fragment_count = B_LENDIAN_TO_HOST_INT32(sb.fragment_count);
	sb.compressor = B_LENDIAN_TO_HOST_INT16(sb.compressor);
	sb.block_log = B_LENDIAN_TO_HOST_INT16(sb.block_log);
	sb.flags = B_LENDIAN_TO_HOST_INT16(sb.flags);
	sb.id_count = B_LENDIAN_TO_HOST_INT16(sb.id_count);
	sb.version_major = B_LENDIAN_TO_HOST_INT16(sb.version_major);
	sb.version_minor = B_LENDIAN_TO_HOST_INT16(sb.version_minor);
	sb.root_inode = B_LENDIAN_TO_HOST_INT64(sb.root_inode);
	sb.bytes_used = B_LENDIAN_TO_HOST_INT64(sb.bytes_used);
	sb.id_table = B_LENDIAN_TO_HOST_INT64(sb.id_table);
	sb.xattr_table = B_LENDIAN_TO_HOST_INT64(sb.xattr_table);
	sb.inode_table = B_LENDIAN_TO_HOST_INT64(sb.inode_table);
	sb.directory_table = B_LENDIAN_TO_HOST_INT64(sb.directory_table);
	sb.fragment_table = B_LENDIAN_TO_HOST_INT64(sb.fragment_table);
	sb.export_table = B_LENDIAN_TO_HOST_INT64(sb.export_table);

	if (sb.version_major != 4 || sb.version_minor != 0) {
		ERROR("version %u.%u is not supported\n", sb.version_major,
			sb.version_minor);
		return B_NOT_SUPPORTED;
	}

	// Only the values everything else depends on are checked here; table
	// contents are checked when they are used.
	if (sb.block_size < 4096 || sb.block_size > 1024 * 1024
		|| sb.block_log >= 32 || (1U << sb.block_log) != sb.block_size
		|| sb.id_count == 0
		|| sb.inode_table < sizeof(squashfs_super_block)
		|| sb.directory_table <= sb.inode_table
		|| sb.directory_table >= sb.bytes_used
		|| sb.id_table >= sb.bytes_used) {
		ERROR("invalid super block\n");
		return B_BAD_DATA;
	}

	return B_OK;
}


status_t
Volume::_InitCache(CachedBlock* cache, uint32 count, size_t size)
{
	for (uint32 i = 0; i < count; i++) {
		cache[i].position = SQUASHFS_INVALID_TABLE;
		cache[i].data = (uint8*)malloc(size);
		if (cache[i].data == NULL)
			return B_NO_MEMORY;
	}
	return B_OK;
}


void
Volume::_FreeCache(CachedBlock* cache, uint32 count)
{
	for (uint32 i = 0; i < count; i++)
		free(cache[i].data);
}


/*!	Loads the array of metadata block positions of a lookup table (the ID,
	fragment or export table) with \a count entries of \a entrySize bytes.
*/
status_t
Volume::_LoadTable(uint64 position, uint64 count, uint32 entrySize,
	uint64** _blocks)
{
	uint64 blockCount = (count * entrySize + SQUASHFS_METADATA_SIZE - 1)
		/ SQUASHFS_METADATA_SIZE;
	if (position >= fSuperBlock.bytes_used
		|| blockCount > (fSuperBlock.bytes_used - position) / sizeof(uint64))
		return B_BAD_DATA;

	uint64* blocks = (uint64*)malloc(blockCount * sizeof(uint64));
	if (blocks == NULL)
		return B_NO_MEMORY;
	MemoryDeleter blocksDeleter(blocks);

	size_t size = blockCount * sizeof(uint64);
	if (read_pos(fDevice, position, blocks, size) != (ssize_t)size)
		return B_IO_ERROR;

	for (uint64 i = 0; i < blockCount; i++) {
		blocks[i] = B_LENDIAN_TO_HOST_INT64(blocks[i]);
		if (blocks[i] >= fSuperBlock.bytes_used)
			return B_BAD_DATA;
	}

	*_blocks = (uint64*)blocksDeleter.Detach();
	return B_OK;
}


status_t
Volume::_ReadTableEntry(const uint64* blocks, uint64 count, uint64 index,
	uint32 entrySize, void* entry)
{
	if (blocks == NULL || index >= count)
		return B_BAD_DATA;

	uint64 offset = index * entrySize;
	MetadataPosition position;
	position.block = blocks[offset / SQUASHFS_METADATA_SIZE];
	position.offset = offset % SQUASHFS_METADATA_SIZE;
	return ReadMetadata(position, entry, entrySize);
}


/*!	Returns the uncompressed block at disk position \a position from
	\a cache, reading it first if needed. A \a diskSize of 0 means that the
	block is a metadata block, which starts with its own size header.
	The caller must hold fLock.
*/
status_t
Volume::_GetBlock(CachedBlock* cache, uint32 count, uint64 position,
	uint32 diskSize, bool compressed, size_t capacity, CachedBlock** _block)
{
	fUseCounter++;

	CachedBlock* victim = &cache[0];
	for (uint32 i = 0; i < count; i++) {
		if (cache[i].position == position) {
			cache[i].lastUse = fUseCounter;
			*_block = &cache[i];
			return B_OK;
		}
		if (cache[i].lastUse < victim->lastUse)
			victim = &cache[i];
	}

	uint64 dataPosition = position;
	if (diskSize == 0) {
		// a metadata block: read the header and the largest possible block
		// at once
		size_t length = min_c(SQUASHFS_METADATA_SIZE + 2,
			fSuperBlock.bytes_used - position);
		if (read_pos(fDevice, position, fReadBuffer, length)
				!= (ssize_t)length)
			return B_IO_ERROR;

		uint16 header = B_LENDIAN_TO_HOST_INT16(*(uint16*)fReadBuffer);
		diskSize = header & ~SQUASHFS_METADATA_UNCOMPRESSED;
		compressed = (header & SQUASHFS_METADATA_UNCOMPRESSED) == 0;
		if (diskSize == 0 || diskSize > SQUASHFS_METADATA_SIZE
			|| diskSize + 2 > length)
			return B_BAD_DATA;

		memmove(fReadBuffer, fReadBuffer + 2, diskSize);
		dataPosition += 2;
	} else if (read_pos(fDevice, position, fReadBuffer, diskSize)
			!= (ssize_t)diskSize) {
		return B_IO_ERROR;
	}

	victim->position = SQUASHFS_INVALID_TABLE;
	size_t size = diskSize;
	if (compressed) {
		status_t status = _Decompress(fReadBuffer, diskSize, victim->data,
			capacity, &size);
		if (status != B_OK)
			return status;
	} else
		memcpy(victim->data, fReadBuffer, diskSize);

	victim->position = position;
	victim->next = dataPosition + diskSize;
	victim->size = size;
	victim->lastUse = fUseCounter;
	*_block = victim;
	return B_OK;
}


status_t
Volume::_Decompress(uint8* input, size_t inputLength, uint8* output,
	size_t capacity, size_t* _outputLength)
{
	switch (fSuperBlock.compressor) {
		case SQUASHFS_COMPRESSOR_GZIP:
		{
			uLongf length = capacity;
			if (uncompress(output, &length, input, inputLength) != Z_OK)
				break;
			*_outputLength = length;
			return B_OK;
		}

		case SQUASHFS_COMPRESSOR_LZMA:
		{
			// An LZMA "alone" stream: properties, dictionary size and
			// uncompressed size, then the range coder data, which always
			// starts with a zero byte. MicroLZMA keeps the inverted
			// properties in that byte instead, so put them there.
			const size_t kHeaderSize = 13;
			if (inputLength <= kHeaderSize)
				break;
			uint64 size;
			memcpy(&size, input + 5, sizeof(size));
			size = B_LENDIAN_TO_HOST_INT64(size);
			if (size > capacity)
				break;
			uint8* stream = input + kHeaderSize;
			size_t streamLength = inputLength - kHeaderSize;
			stream[0] = ~input[0];

			// the size is not exact: the stream may end with an end
			// marker after the data
			xz_dec_microlzma_reset(fLZMA, streamLength, size, false);
			struct xz_buf buffer = { stream, 0, streamLength, output, 0,
				(size_t)size };
			if (xz_dec_microlzma_run(fLZMA, &buffer) != XZ_STREAM_END)
				break;
			*_outputLength = buffer.out_pos;
			return B_OK;
		}

		case SQUASHFS_COMPRESSOR_LZO:
			if (lzo1x_decompress(input, inputLength, output, capacity,
					_outputLength) != B_OK)
				break;
			return B_OK;

		case SQUASHFS_COMPRESSOR_LZ4:
		{
			ssize_t length = lz4_decompress(input, inputLength, output,
				capacity);
			if (length < 0)
				break;
			*_outputLength = length;
			return B_OK;
		}

		case SQUASHFS_COMPRESSOR_XZ:
		{
			xz_dec_reset(fXZ);
			struct xz_buf buffer = { input, 0, inputLength, output, 0,
				capacity };
			if (xz_dec_run(fXZ, &buffer) != XZ_STREAM_END)
				break;
			*_outputLength = buffer.out_pos;
			return B_OK;
		}

#ifdef ZSTD_ENABLED
		case SQUASHFS_COMPRESSOR_ZSTD:
		{
			size_t length = ZSTD_decompressDCtx(fZstd, output, capacity,
				input, inputLength);
			if (ZSTD_isError(length))
				break;
			*_outputLength = length;
			return B_OK;
		}
#endif
	}

	ERROR("could not decompress a block\n");
	return B_BAD_DATA;
}
