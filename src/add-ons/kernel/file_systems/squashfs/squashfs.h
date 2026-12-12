/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef SQUASHFS_H
#define SQUASHFS_H

// On-disk structures of SquashFS 4.0, as described in "SquashFS Binary
// Format" (squashfs-tools-ng, doc/format.adoc). All values are little endian.

#include <ByteOrder.h>
#include <SupportDefs.h>


#define SQUASHFS_MAGIC				0x73717368		// "hsqs"
#define SQUASHFS_METADATA_SIZE		8192
#define SQUASHFS_INVALID_TABLE		0xffffffffffffffffULL
#define SQUASHFS_INVALID_FRAGMENT	0xffffffff

#define SQUASHFS_METADATA_UNCOMPRESSED	0x8000
#define SQUASHFS_BLOCK_UNCOMPRESSED		(1 << 24)
#define SQUASHFS_BLOCK_SIZE_MASK		0x00ffffff

#define SQUASHFS_MAX_NAME_LENGTH	256

enum {
	SQUASHFS_COMPRESSOR_GZIP = 1,
	SQUASHFS_COMPRESSOR_LZMA = 2,
	SQUASHFS_COMPRESSOR_LZO = 3,
	SQUASHFS_COMPRESSOR_XZ = 4,
	SQUASHFS_COMPRESSOR_LZ4 = 5,
	SQUASHFS_COMPRESSOR_ZSTD = 6
};

enum {
	SQUASHFS_DIRECTORY = 1,
	SQUASHFS_FILE,
	SQUASHFS_SYMLINK,
	SQUASHFS_BLOCK_DEVICE,
	SQUASHFS_CHAR_DEVICE,
	SQUASHFS_FIFO,
	SQUASHFS_SOCKET,
	SQUASHFS_EXTENDED_DIRECTORY,
	SQUASHFS_EXTENDED_FILE,
	SQUASHFS_EXTENDED_SYMLINK,
	SQUASHFS_EXTENDED_BLOCK_DEVICE,
	SQUASHFS_EXTENDED_CHAR_DEVICE,
	SQUASHFS_EXTENDED_FIFO,
	SQUASHFS_EXTENDED_SOCKET
};


struct squashfs_super_block {
	uint32	magic;
	uint32	inode_count;
	uint32	modification_time;
	uint32	block_size;
	uint32	fragment_count;
	uint16	compressor;
	uint16	block_log;
	uint16	flags;
	uint16	id_count;
	uint16	version_major;
	uint16	version_minor;
	uint64	root_inode;
	uint64	bytes_used;
	uint64	id_table;
	uint64	xattr_table;
	uint64	inode_table;
	uint64	directory_table;
	uint64	fragment_table;
	uint64	export_table;
} _PACKED;


struct squashfs_inode_header {
	uint16	type;
	uint16	permissions;
	uint16	uid;
	uint16	gid;
	uint32	modification_time;
	uint32	inode_number;
} _PACKED;

struct squashfs_directory_inode {
	uint32	block_index;
	uint32	link_count;
	uint16	file_size;
	uint16	block_offset;
	uint32	parent_inode;
} _PACKED;

struct squashfs_extended_directory_inode {
	uint32	link_count;
	uint32	file_size;
	uint32	block_index;
	uint32	parent_inode;
	uint16	index_count;
	uint16	block_offset;
	uint32	xattr;
} _PACKED;

struct squashfs_file_inode {
	uint32	blocks_start;
	uint32	fragment;
	uint32	fragment_offset;
	uint32	file_size;
} _PACKED;

struct squashfs_extended_file_inode {
	uint64	blocks_start;
	uint64	file_size;
	uint64	sparse;
	uint32	link_count;
	uint32	fragment;
	uint32	fragment_offset;
	uint32	xattr;
} _PACKED;

struct squashfs_symlink_inode {
	uint32	link_count;
	uint32	target_size;
} _PACKED;

struct squashfs_device_inode {
	uint32	link_count;
	uint32	device;
} _PACKED;


struct squashfs_directory_header {
	uint32	count;
	uint32	start;
	uint32	inode_number;
} _PACKED;

struct squashfs_directory_entry {
	uint16	offset;
	int16	inode_offset;
	uint16	type;
	uint16	name_size;
} _PACKED;


struct squashfs_xattr_table {
	uint64	kv_start;
	uint32	count;
	uint32	unused;
} _PACKED;

struct squashfs_xattr_id {
	uint64	reference;
	uint32	count;
	uint32	size;
} _PACKED;

struct squashfs_xattr_key {
	uint16	type;
	uint16	name_size;
} _PACKED;

#define SQUASHFS_XATTR_PREFIX_MASK		0x00ff
#define SQUASHFS_XATTR_VALUE_OUT_OF_LINE	0x0100
#define SQUASHFS_INVALID_XATTR			0xffffffff


struct squashfs_fragment_entry {
	uint64	start;
	uint32	size;
	uint32	unused;
} _PACKED;


// A metadata reference (to an inode or an xattr value): the position of the
// metadata block, relative to the start of its table, and the offset in that
// block.
static inline uint64
squashfs_inode_block(uint64 reference)
{
	return reference >> 16;
}


static inline uint32
squashfs_inode_offset(uint64 reference)
{
	return reference & 0xffff;
}


#endif	// SQUASHFS_H
