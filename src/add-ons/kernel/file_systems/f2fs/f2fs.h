/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef _F2FS_H
#define _F2FS_H


//!	On-disk structures of F2FS. All numbers are little endian.


#include "system_dependencies.h"


#define LE16(x)	B_LENDIAN_TO_HOST_INT16(x)
#define LE32(x)	B_LENDIAN_TO_HOST_INT32(x)
#define LE64(x)	B_LENDIAN_TO_HOST_INT64(x)
	// the same in both directions


#define F2FS_SUPER_MAGIC			0xf2f52010
#define F2FS_SUPER_OFFSET			1024
#define F2FS_BLOCK_SIZE				4096
#define F2FS_BLOCK_SHIFT			12
#define F2FS_BLOCKS_PER_SEGMENT		512
#define F2FS_SEGMENT_SHIFT			9

// special block addresses
#define F2FS_NULL_ADDRESS			0u
#define F2FS_NEW_ADDRESS			0xffffffffu
	// space is reserved, but no block was written yet
#define F2FS_COMPRESSED_ADDRESS		0xfffffffeu


struct f2fs_device {
	uint8	path[64];
	uint32	total_segments;
} _PACKED;

struct f2fs_super_block {
	uint32	magic;
	uint16	major_version;
	uint16	minor_version;
	uint32	log_sector_size;
	uint32	log_sectors_per_block;
	uint32	log_block_size;
	uint32	log_blocks_per_segment;
	uint32	segments_per_section;
	uint32	sections_per_zone;
	uint32	checksum_offset;
	uint64	block_count;
	uint32	section_count;
	uint32	segment_count;
	uint32	segment_count_checkpoint;
	uint32	segment_count_sit;
	uint32	segment_count_nat;
	uint32	segment_count_ssa;
	uint32	segment_count_main;
	uint32	segment0_address;
	uint32	checkpoint_address;
	uint32	sit_address;
	uint32	nat_address;
	uint32	ssa_address;
	uint32	main_address;
	uint32	root_ino;
	uint32	node_ino;
	uint32	meta_ino;
	uint8	uuid[16];
	uint16	volume_name[512];
	uint32	extension_count;
	uint8	extension_list[64][8];
	uint32	checkpoint_payload;
	uint8	version[256];
	uint8	init_version[256];
	uint32	features;
	uint8	encryption_level;
	uint8	encryption_salt[16];
	f2fs_device	devices[8];
	uint32	quota_ino[3];
	uint8	hot_extension_count;
	uint16	charset;
	uint16	charset_flags;
	uint8	stop_reason[32];
	uint8	errors[16];
	uint8	_reserved[258];
	uint32	checksum;
} _PACKED;

// f2fs_super_block::features
#define F2FS_FEATURE_ENCRYPT				0x0001
#define F2FS_FEATURE_EXTRA_ATTRIBUTES		0x0008
#define F2FS_FEATURE_PROJECT_QUOTA			0x0010
#define F2FS_FEATURE_INODE_CHECKSUM			0x0020
#define F2FS_FEATURE_FLEXIBLE_INLINE_XATTR	0x0040
#define F2FS_FEATURE_QUOTA_INO				0x0080
#define F2FS_FEATURE_CREATION_TIME			0x0100
#define F2FS_FEATURE_LOST_FOUND				0x0200
#define F2FS_FEATURE_VERITY					0x0400
#define F2FS_FEATURE_SUPER_CHECKSUM			0x0800
#define F2FS_FEATURE_CASEFOLD				0x1000
#define F2FS_FEATURE_COMPRESSION			0x2000
#define F2FS_FEATURE_READ_ONLY				0x4000

// volumes with any of the other known features are only mounted read-only
#define F2FS_FEATURES_WRITABLE \
	(F2FS_FEATURE_ENCRYPT | F2FS_FEATURE_EXTRA_ATTRIBUTES \
		| F2FS_FEATURE_INODE_CHECKSUM | F2FS_FEATURE_FLEXIBLE_INLINE_XATTR \
		| F2FS_FEATURE_CREATION_TIME | F2FS_FEATURE_LOST_FOUND \
		| F2FS_FEATURE_VERITY | F2FS_FEATURE_SUPER_CHECKSUM)
#define F2FS_FEATURES_READABLE \
	(F2FS_FEATURES_WRITABLE | F2FS_FEATURE_PROJECT_QUOTA \
		| F2FS_FEATURE_QUOTA_INO | F2FS_FEATURE_CASEFOLD \
		| F2FS_FEATURE_COMPRESSION | F2FS_FEATURE_READ_ONLY)


#define F2FS_MAX_LOGS				8

struct f2fs_checkpoint {
	uint64	version;
	uint64	user_block_count;
	uint64	valid_block_count;
	uint32	reserved_segment_count;
	uint32	overprovision_segment_count;
	uint32	free_segment_count;
	uint32	node_segment[F2FS_MAX_LOGS];
	uint16	node_offset[F2FS_MAX_LOGS];
	uint32	data_segment[F2FS_MAX_LOGS];
	uint16	data_offset[F2FS_MAX_LOGS];
	uint32	flags;
	uint32	total_block_count;
	uint32	summary_start;
	uint32	valid_node_count;
	uint32	valid_inode_count;
	uint32	next_free_nid;
	uint32	sit_bitmap_size;
	uint32	nat_bitmap_size;
	uint32	checksum_offset;
	uint64	elapsed_time;
	uint8	allocation_type[2 * F2FS_MAX_LOGS];
	// followed by the bitmaps
} _PACKED;

// f2fs_checkpoint::flags
#define F2FS_CHECKPOINT_UNMOUNTED			0x0001
#define F2FS_CHECKPOINT_ORPHANS				0x0002
#define F2FS_CHECKPOINT_COMPACT_SUMMARY		0x0004
#define F2FS_CHECKPOINT_ERROR				0x0008
#define F2FS_CHECKPOINT_NEEDS_CHECK			0x0010
#define F2FS_CHECKPOINT_FASTBOOT			0x0020
#define F2FS_CHECKPOINT_CRC_RECOVERY		0x0040
#define F2FS_CHECKPOINT_LARGE_NAT_BITMAP	0x0400
#define F2FS_CHECKPOINT_DISABLED			0x1000
#define F2FS_CHECKPOINT_RESIZING			0x4000

#define F2FS_CHECKPOINT_READ_ONLY_FLAGS \
	(F2FS_CHECKPOINT_ERROR | F2FS_CHECKPOINT_NEEDS_CHECK \
		| F2FS_CHECKPOINT_LARGE_NAT_BITMAP | F2FS_CHECKPOINT_DISABLED \
		| F2FS_CHECKPOINT_RESIZING)

#define F2FS_CHECKSUM_OFFSET		(F2FS_BLOCK_SIZE - 4)

// f2fs_checkpoint::allocation_type
#define F2FS_ALLOCATE_APPEND		0
#define F2FS_ALLOCATE_REUSE			1


#define F2FS_ORPHANS_PER_BLOCK		1020

struct f2fs_orphan_block {
	uint32	ino[F2FS_ORPHANS_PER_BLOCK];
	uint32	_reserved;
	uint16	index;
	uint16	count;
	uint32	entry_count;
	uint32	checksum;
} _PACKED;


#define F2FS_ADDRESSES_PER_INODE	923
#define F2FS_NIDS_PER_INODE			5
#define F2FS_ADDRESSES_PER_NODE		1018
#define F2FS_NAME_LENGTH			255
#define F2FS_INLINE_XATTR_ADDRESSES	50

struct f2fs_extent {
	uint32	file_block;
	uint32	address;
	uint32	length;
} _PACKED;

struct f2fs_inode {
	uint16	mode;
	uint8	advise;
	uint8	inline_flags;
	uint32	uid;
	uint32	gid;
	uint32	link_count;
	uint64	size;
	uint64	block_count;
	uint64	access_time;
	uint64	change_time;
	uint64	modification_time;
	uint32	access_nsec;
	uint32	change_nsec;
	uint32	modification_nsec;
	uint32	generation;
	uint32	directory_depth;
	uint32	xattr_nid;
	uint32	flags;
	uint32	parent;
	uint32	name_length;
	uint8	name[F2FS_NAME_LENGTH];
	uint8	directory_level;
	f2fs_extent	extent;
	uint32	addresses[F2FS_ADDRESSES_PER_INODE];
		// begins with f2fs_inode_extra if F2FS_INLINE_EXTRA is set
	uint32	nids[F2FS_NIDS_PER_INODE];
		// two direct, two indirect, one double indirect
} _PACKED;

struct f2fs_inode_extra {
	uint16	size;
	uint16	inline_xattr_size;
	uint32	project;
	uint32	checksum;
	uint64	creation_time;
	uint32	creation_nsec;
	uint64	compressed_blocks;
	uint8	compression;
	uint8	log_cluster_size;
	uint16	compression_flags;
} _PACKED;

// f2fs_inode::inline_flags
#define F2FS_INLINE_XATTR			0x01
#define F2FS_INLINE_DATA			0x02
#define F2FS_INLINE_DENTRY			0x04
#define F2FS_INLINE_DATA_EXISTS		0x08
#define F2FS_INLINE_EXTRA			0x20

// f2fs_inode::advise
#define F2FS_ADVISE_ENCRYPTED		0x04
#define F2FS_ADVISE_ENCRYPTED_NAME	0x08
#define F2FS_ADVISE_VERITY			0x40

// f2fs_inode::flags
#define F2FS_INODE_COMPRESSED		0x00000004
#define F2FS_INODE_IMMUTABLE		0x00000010
#define F2FS_INODE_APPEND_ONLY		0x00000020
#define F2FS_INODE_CASEFOLD			0x40000000

struct f2fs_node_footer {
	uint32	nid;
	uint32	ino;
	uint32	flags;
	uint64	checkpoint_version;
	uint32	next_address;
} _PACKED;

// f2fs_node_footer::flags; the rest is the offset of the node in the file
#define F2FS_NODE_COLD				0x1
	// set for everything but directories
#define F2FS_NODE_FSYNC				0x2
#define F2FS_NODE_OFFSET_SHIFT		3
#define F2FS_XATTR_NODE_OFFSET		(0xffffffffu >> F2FS_NODE_OFFSET_SHIFT)

struct f2fs_node {
	union {
		f2fs_inode	inode;
		uint32		addresses[F2FS_ADDRESSES_PER_NODE];
		uint32		nids[F2FS_ADDRESSES_PER_NODE];
		uint8		xattrs[F2FS_BLOCK_SIZE - 24];
	};
	f2fs_node_footer	footer;
} _PACKED;


// node address table
struct f2fs_nat_entry {
	uint8	version;
	uint32	ino;
	uint32	address;
} _PACKED;

#define F2FS_NAT_ENTRIES_PER_BLOCK	455


// segment information table
struct f2fs_sit_entry {
	uint16	valid_blocks;
		// and the type of the segment, see F2FS_SIT_TYPE_SHIFT
	uint8	valid_map[F2FS_BLOCKS_PER_SEGMENT / 8];
	uint64	modification_time;
} _PACKED;

#define F2FS_SIT_ENTRIES_PER_BLOCK	55
#define F2FS_SIT_TYPE_SHIFT			10
#define F2FS_SIT_BLOCKS_MASK		0x3ff

enum {
	F2FS_HOT_DATA = 0,		// directories
	F2FS_WARM_DATA,
	F2FS_COLD_DATA,
	F2FS_HOT_NODE,			// inodes and direct nodes of directories
	F2FS_WARM_NODE,			// inodes and direct nodes of everything else
	F2FS_COLD_NODE,			// indirect nodes

	F2FS_SEGMENT_TYPES
};


// segment summary: who owns the blocks of a segment
struct f2fs_summary {
	uint32	nid;
	uint8	version;
	uint16	offset;
} _PACKED;

struct f2fs_nat_journal_entry {
	uint32	nid;
	f2fs_nat_entry	entry;
} _PACKED;

struct f2fs_sit_journal_entry {
	uint32	segment;
	f2fs_sit_entry	entry;
} _PACKED;

#define F2FS_JOURNAL_SIZE			507
#define F2FS_NAT_JOURNAL_ENTRIES	38
#define F2FS_SIT_JOURNAL_ENTRIES	6

struct f2fs_journal {
	uint16	count;
	union {
		f2fs_nat_journal_entry	nat[F2FS_NAT_JOURNAL_ENTRIES];
		f2fs_sit_journal_entry	sit[F2FS_SIT_JOURNAL_ENTRIES];
		uint8	_reserved[F2FS_JOURNAL_SIZE - 2];
	};
} _PACKED;

struct f2fs_summary_block {
	f2fs_summary	entries[F2FS_BLOCKS_PER_SEGMENT];
	f2fs_journal	journal;
	uint8	type;
	uint32	checksum;
} _PACKED;

#define F2FS_SUMMARY_FOOTER_SIZE	5
#define F2FS_SUMMARY_DATA			0
#define F2FS_SUMMARY_NODE			1


// directories
struct f2fs_dir_entry {
	uint32	hash;
	uint32	ino;
	uint16	name_length;
	uint8	type;
} _PACKED;

#define F2FS_ENTRIES_PER_BLOCK		214
#define F2FS_SLOT_LENGTH			8
#define F2FS_MAX_DIRECTORY_DEPTH	63

struct f2fs_dir_block {
	uint8	bitmap[(F2FS_ENTRIES_PER_BLOCK + 7) / 8];
	uint8	_reserved[3];
	f2fs_dir_entry	entries[F2FS_ENTRIES_PER_BLOCK];
	uint8	names[F2FS_ENTRIES_PER_BLOCK][F2FS_SLOT_LENGTH];
} _PACKED;


// extended attributes
#define F2FS_XATTR_MAGIC			0xf2f52011

struct f2fs_xattr_header {
	uint32	magic;
	uint32	reference_count;
	uint32	_reserved[4];
} _PACKED;

struct f2fs_xattr_entry {
	uint8	index;
	uint8	name_length;
	uint16	value_size;
	// followed by the name and the value, padded to four bytes
} _PACKED;

#define F2FS_XATTR_USER				1
#define F2FS_XATTR_TRUSTED			4
#define F2FS_XATTR_SECURITY			6


// #pragma mark - bitmaps, first bit of a byte is the most significant one


static inline bool
f2fs_test_bit(const uint8* map, uint32 bit)
{
	return (map[bit / 8] & (0x80 >> (bit % 8))) != 0;
}


static inline void
f2fs_set_bit(uint8* map, uint32 bit)
{
	map[bit / 8] |= 0x80 >> (bit % 8);
}


static inline void
f2fs_clear_bit(uint8* map, uint32 bit)
{
	map[bit / 8] &= ~(0x80 >> (bit % 8));
}


/*!	How many units of \a size are needed for \a length. */
static inline uint32
f2fs_units(uint64 length, uint32 size)
{
	return (length + size - 1) / size;
}


uint32 f2fs_checksum(uint32 seed, const void* data, size_t length);
uint32 f2fs_name_hash(const char* name, size_t length);


#endif	// _F2FS_H
