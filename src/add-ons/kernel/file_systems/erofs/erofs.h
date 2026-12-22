/*
 * Copyright 2017-2018 HUAWEI, Inc.
 * Copyright 2021 Alibaba Cloud
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EROFS_H
#define EROFS_H


//!	EROFS on-disk structures, from include/erofs_fs.h of erofs-utils. All
//	values are little endian.


#include <ByteOrder.h>
#include <SupportDefs.h>


#define EROFS_SUPER_BLOCK_OFFSET	1024
#define EROFS_SUPER_MAGIC			0xe0f5e1e2
#define EROFS_MIN_BLOCK_BITS		9
#define EROFS_MAX_BLOCK_BITS		16

// compatible features
#define EROFS_COMPAT_CHECKSUM		0x0001

// incompatible features
#define EROFS_INCOMPAT_CHUNKED_FILE		0x0004
#define EROFS_INCOMPAT_XATTR_PREFIXES	0x0040

struct erofs_super_block {
	uint32	magic;
	uint32	checksum;
	uint32	feature_compat;
	uint8	block_bits;
	uint8	extension_slots;
	uint16	root_nid;
	uint64	inode_count;
	uint64	epoch;
	uint32	fixed_nsec;
	uint32	blocks;
	uint32	meta_block;
	uint32	xattr_block;
	uint8	uuid[16];
	char	volume_name[16];
		// not terminated when it has 16 characters
	uint32	feature_incompat;
	uint16	compression;
		// algorithm bitmap or LZ4 window size, 0 without compression
	uint16	extra_devices;
	uint16	device_table_slot;
	uint8	directory_block_bits;
		// added to block_bits
	uint8	xattr_prefix_count;
	uint32	xattr_prefix_start;
	uint64	packed_nid;
	uint8	reserved[24];
} _PACKED;


// inodes: at the metadata area + nid * 32
#define EROFS_INODE_SLOT_BITS		5

#define EROFS_FORMAT_EXTENDED		0x0001
#define EROFS_FORMAT_LAYOUT(format)	(((format) >> 1) & 0x7)
#define EROFS_FORMAT_ALL			0x000f
	// higher bits are only used by the 48-bit layout

enum {
	EROFS_LAYOUT_FLAT_PLAIN			= 0,
	EROFS_LAYOUT_COMPRESSED_FULL	= 1,
	EROFS_LAYOUT_FLAT_INLINE		= 2,
	EROFS_LAYOUT_COMPRESSED_COMPACT	= 3,
	EROFS_LAYOUT_CHUNK_BASED		= 4
};

struct erofs_compact_inode {
	uint16	format;
	uint16	xattr_count;
	uint16	mode;
	uint16	link_count;
	uint32	size;
	uint32	modification_time;
		// added to the epoch of the super block
	uint32	data;
		// start block, device number or chunk format
	uint32	inode_number;
	uint16	uid;
	uint16	gid;
	uint32	reserved;
} _PACKED;

struct erofs_extended_inode {
	uint16	format;
	uint16	xattr_count;
	uint16	mode;
	uint16	reserved;
	uint64	size;
	uint32	data;
	uint32	inode_number;
	uint32	uid;
	uint32	gid;
	uint64	modification_time;
	uint32	modification_nsec;
	uint32	link_count;
	uint8	reserved2[16];
} _PACKED;

// the xattrs follow the inode: a 12 byte header plus 4 bytes for every
// count above 1
#define EROFS_XATTR_HEADER_SIZE		12


// chunk-based files: an array of block numbers or chunk indexes follows the
// xattrs
#define EROFS_CHUNK_BITS_MASK		0x001f
	// added to block_bits
#define EROFS_CHUNK_INDEXES			0x0020
#define EROFS_NULL_BLOCK			0xffffffff
	// a hole

struct erofs_chunk_index {
	uint16	start_block_high;
	uint16	device;
	uint32	start_block;
} _PACKED;


// Directories: every block starts with an array of entries; their names
// follow in the same order. The first name offset gives the entry count.
// Entries are sorted by name over the whole directory.
#define EROFS_NAME_LENGTH			255

struct erofs_dirent {
	uint64	nid;
	uint16	name_offset;
	uint8	file_type;
	uint8	reserved;
} _PACKED;


#endif	// EROFS_H
