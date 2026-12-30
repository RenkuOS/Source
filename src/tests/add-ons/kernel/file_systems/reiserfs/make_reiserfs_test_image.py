#!/usr/bin/env python3
# Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Writes a small ReiserFS 3.6 image (4 KiB blocks, r5 hash, a single leaf
# node as the tree root) for testing the read-only ReiserFS driver, on a host
# without mkreiserfs (reiserfsprogs is gone from most distributions, and
# Linux removed the file system in 6.13). The on-disk structures are written
# directly from the documented format: superblock at 64 KiB, one bitmap
# block, an empty journal area, and a leaf holding stat data, directory,
# direct (tail) and indirect items. The image has not been checked with
# reiserfsck or mounted on Linux.
#
# Contents:
#   /hello.txt          direct item (file tail stored in the leaf)
#   /big.bin            indirect item, 3 data blocks (10000 bytes)
#   /sub/inner.txt      direct item in a subdirectory
#
# Usage: make_reiserfs_test_image.py <image> ; prints the sha256 of each
# file. reiserfs_read_unmount_test.sh has the same checksums.
import hashlib
import struct
import sys

BS = 4096
BLOCKS = 32768
SUPER_BLOCK = 16                # 64 KiB / 4 KiB
BITMAP_BLOCK = 17
JOURNAL_BLOCK = 18
JOURNAL_SIZE = 8192
LEAF_BLOCK = JOURNAL_BLOCK + JOURNAL_SIZE + 1
DATA_BLOCK = LEAF_BLOCK + 1

TYPE_STAT, TYPE_INDIRECT, TYPE_DIRECT, TYPE_DIRENTRY = 0, 1, 2, 3
KEY_FORMAT_3_6 = 1
DEH_VISIBLE = 1 << 2
NOW = 1797500000


def r5_hash(name):
	a = 0
	for b in name.encode():
		c = b - 256 if b > 127 else b          # signed char
		a = (a + (c << 4)) & 0xffffffff
		a = (a + (c >> 4)) & 0xffffffff
		a = (a * 11) & 0xffffffff
	return a


def name_offset(name):
	if name == '.':
		return 1
	if name == '..':
		return 2
	h = r5_hash(name) & 0x7fffff80
	return h if h else 128


def key(dir_id, objectid, offset, type_):
	return struct.pack('<IIQ', dir_id, objectid, (type_ << 60) | offset)


# Linux always writes directory items with a 3.5 format key (32 bit offset,
# 32 bit uniqueness 500) and item version 0, also on a 3.6 file system
# (reiserfs_new_directory(): make_le_item_head(..., KEY_FORMAT_3_5,
# DOT_OFFSET, TYPE_DIRENTRY, ...)). "--dir-keys-3.6" writes them in the 3.6
# format instead, which Linux never does; the driver then lists the root
# directory but cannot open the subdirectory.
DIR_KEYS_3_5 = '--dir-keys-3.6' not in sys.argv
KEY_FORMAT_3_5 = 0
DIRENTRY_UNIQUENESS = 500


def dir_key(dir_id, objectid, offset):
	if DIR_KEYS_3_5:
		return struct.pack('<IIII', dir_id, objectid, offset,
			DIRENTRY_UNIQUENESS)
	return key(dir_id, objectid, offset, TYPE_DIRENTRY)


def stat_v2(mode, nlink, size, blocks):
	return struct.pack('<HHIQIIIIIII', mode, 0, nlink, size, 0, 0,
		NOW, NOW, NOW, blocks, 0)


def dir_item(entries):
	# entries: list of (name, dir_id, objectid), sorted by hash offset
	entries = sorted(entries, key=lambda e: name_offset(e[0]))
	names = []
	for name, _, _ in entries:
		raw = name.encode()
		raw += b'\0' * ((8 - len(raw) % 8) % 8)
		names.append(raw)
	headerSize = 16 * len(entries)
	total = headerSize + sum(len(n) for n in names)
	heads = b''
	location = total
	for (name, dirID, objectID), raw in zip(entries, names):
		location -= len(raw)
		heads += struct.pack('<IIIHH', name_offset(name), dirID, objectID,
			location, DEH_VISIBLE)
	body = heads
	for raw in reversed(names):
		body += raw
	assert len(body) == total
	return body, len(entries)


def main():
	path = [a for a in sys.argv[1:] if not a.startswith('--')][0]
	hello = b'Hello from a ReiserFS 3.6 test image.\n'
	inner = b'inner file in /sub on ReiserFS\n'
	big = bytes((i * 7 + 3) % 251 for i in range(10000))

	ROOT_DIR, ROOT = 1, 2
	HELLO, SUB, INNER, BIG = 4, 5, 6, 7

	rootDir, rootCount = dir_item([('.', ROOT_DIR, ROOT), ('..', 0, ROOT_DIR),
		('hello.txt', ROOT, HELLO), ('sub', ROOT, SUB), ('big.bin', ROOT, BIG)])
	subDir, subCount = dir_item([('.', ROOT, SUB), ('..', ROOT_DIR, ROOT),
		('inner.txt', SUB, INNER)])
	bigBlocks = [DATA_BLOCK, DATA_BLOCK + 1, DATA_BLOCK + 2]

	# (key, body, entry count / free space, ) in key order
	items = [
		(key(ROOT_DIR, ROOT, 0, TYPE_STAT),
			stat_v2(0o40755, 3, len(rootDir), 1), 0),
		(dir_key(ROOT_DIR, ROOT, 1), rootDir, rootCount),
		(key(ROOT, HELLO, 0, TYPE_STAT),
			stat_v2(0o100644, 1, len(hello), 1), 0),
		(key(ROOT, HELLO, 1, TYPE_DIRECT), hello, 0),
		(key(ROOT, SUB, 0, TYPE_STAT), stat_v2(0o40755, 2, len(subDir), 1), 0),
		(dir_key(ROOT, SUB, 1), subDir, subCount),
		(key(ROOT, BIG, 0, TYPE_STAT),
			stat_v2(0o100644, 1, len(big), 3 * BS // 512), 0),
		(key(ROOT, BIG, 1, TYPE_INDIRECT),
			struct.pack('<3I', *bigBlocks), 0),
		(key(SUB, INNER, 0, TYPE_STAT),
			stat_v2(0o100644, 1, len(inner), 1), 0),
		(key(SUB, INNER, 1, TYPE_DIRECT), inner, 0),
	]
	def sortKey(it):
		dirID, objectID, rest = struct.unpack('<IIQ', it[0])
		if it[2] > 0 and DIR_KEYS_3_5:
			return (dirID, objectID, rest & 0xffffffff, TYPE_DIRENTRY)
		return (dirID, objectID, rest & ((1 << 60) - 1), rest >> 60)
	assert items == sorted(items, key=sortKey)

	leaf = bytearray(BS)
	end = BS
	headers = b''
	for k, body, count in items:
		end -= len(body)
		leaf[end:end + len(body)] = body
		headers += k + struct.pack('<HHHH', count, len(body), end,
			KEY_FORMAT_3_5 if count > 0 and DIR_KEYS_3_5 else KEY_FORMAT_3_6)
	free = end - 24 - len(headers)
	assert free >= 0
	leaf[0:24] = struct.pack('<HHHH', 1, len(items), free, 0) + b'\0' * 16
	leaf[24:24 + len(headers)] = headers

	used = DATA_BLOCK + 3
	sb = struct.pack('<IIIIIIIIIII', BLOCKS, BLOCKS - used, LEAF_BLOCK,
		JOURNAL_BLOCK, 0, JOURNAL_SIZE, 1024, JOURNAL_SIZE, 900, 30, 30)
	sb += struct.pack('<HHHH', BS, (BS - 204) // 4 * 2, 2, 1)
	sb += b'ReIsEr2Fs\0\0\0'
	sb += struct.pack('<IHHHH', 3, 2, 1, 2, 0)       # r5, height, bmaps, 3.6
	sb += struct.pack('<II', 0, 0) + b'\x11' * 16 + b'rfs-test'.ljust(16,
		b'\0')
	sb += struct.pack('<HHII', 0, 0xffff, NOW, 0) + b'\0' * 76
	assert len(sb) == 204
	# objectid map: used ids [1, 8) as one interval
	sb += struct.pack('<II', 1, 8)

	bitmap = bytearray(BS)
	for b in range(used):
		bitmap[b // 8] |= 1 << (b % 8)

	with open(path, 'wb') as f:
		f.truncate(BLOCKS * BS)
		f.seek(SUPER_BLOCK * BS)
		f.write(sb)
		f.seek(BITMAP_BLOCK * BS)
		f.write(bitmap)
		f.seek(LEAF_BLOCK * BS)
		f.write(leaf)
		for i, block in enumerate(bigBlocks):
			f.seek(block * BS)
			f.write(big[i * BS:(i + 1) * BS])
	for name, data in (('hello.txt', hello), ('big.bin', big),
			('sub/inner.txt', inner)):
		print(hashlib.sha256(data).hexdigest(), name, len(data))


if __name__ == '__main__':
	main()
