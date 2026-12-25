#!/usr/bin/env python3
#
# Copyright 2026 Akakor. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
"""Damages an F2FS image in one specific way, for host_test.sh.

damage_image.py <image> <case>

The image must have been written by our driver last (so that the journals are
empty), without inode checksums, and contain the directory "dir" with the
directory "sub" and the files "big" (with nodes of its own) and "victim".
"""

import struct
import sys

BLOCK = 4096
SEGMENT = 512
SUPER = 1024


class Image:
    def __init__(self, path):
        self.file = open(path, 'r+b')
        (self.cp, self.sit, self.nat, self.ssa, self.main) \
            = struct.unpack('<5I', self.read(SUPER + 76, 20))
        self.main_segments = struct.unpack('<I', self.read(SUPER + 68, 4))[0]
        self.root = struct.unpack('<I', self.read(SUPER + 96, 4))[0]
        packs = [self.cp, self.cp + SEGMENT]
        self.pack = max(packs, key=lambda b: self.u64(b * BLOCK))

    def read(self, offset, size):
        self.file.seek(offset)
        return self.file.read(size)

    def write(self, offset, data):
        self.file.seek(offset)
        self.file.write(data)

    def u32(self, offset):
        return struct.unpack('<I', self.read(offset, 4))[0]

    def u64(self, offset):
        return struct.unpack('<Q', self.read(offset, 8))[0]

    def set_u32(self, offset, value):
        self.write(offset, struct.pack('<I', value))

    def nat_entry(self, nid):
        """The offset of the entry; it is version, ino, address"""
        index = nid // 455
        sit_size, _ = struct.unpack('<2I',
            self.read(self.pack * BLOCK + 156, 8))
        bitmap = self.read(self.pack * BLOCK + 192 + sit_size + index // 8, 1)
        second = bitmap[0] >> (7 - index % 8) & 1
        block = (self.nat + index // SEGMENT * 2 * SEGMENT
            + second * SEGMENT + index % SEGMENT)
        return block * BLOCK + nid % 455 * 9

    def node(self, nid):
        return self.u32(self.nat_entry(nid) + 5) * BLOCK

    def find(self, directory, name):
        """The number of the inode, and the offset of its number in the entry.
        Only for directories with one block, or with the entries inline."""
        inode = self.node(directory)
        if self.read(inode + 3, 1)[0] & 4:
            inline = 4 * (923 - 50 - 1)
            count = inline * 8 // (19 * 8 + 1)
            end = inode + 360 + 4 + inline
        else:
            count = 214
            end = (self.u32(inode + 360) + 1) * BLOCK
        entries = end - count * 19
        names = end - count * 8
        for slot in range(count):
            _, ino, length, _ = struct.unpack('<IIHB',
                self.read(entries + slot * 11, 11))
            if length == len(name) \
                    and self.read(names + slot * 8, length) == name:
                return ino, entries + slot * 11 + 4
        raise SystemExit('no %s in the image' % name)

    def change_checkpoint(self, change):
        """Calls change() with the block, and fixes its checksum"""
        for pack in (self.cp, self.cp + SEGMENT):
            data = bytearray(self.read(pack * BLOCK, BLOCK))
            total = struct.unpack_from('<I', data, 136)[0]
            if not 2 < total <= SEGMENT:
                continue
            change(data)
            crc = 0xf2f52010
            for byte in data[:4092]:
                crc ^= byte
                for _ in range(8):
                    crc = crc >> 1 ^ (0xedb88320 if crc & 1 else 0)
            struct.pack_into('<I', data, 4092, crc)
            total = struct.unpack_from('<I', data, 136)[0]
            self.write(pack * BLOCK, data)
            self.write((pack + total - 1) * BLOCK, data)


def own_node(image):
    """The first node with addresses is the inode itself."""
    directory = image.find(image.root, b'dir')[0]
    big = image.find(directory, b'big')[0]
    image.set_u32(image.node(big) + 4052, big)


def other_node(image):
    """The second node with addresses is the first one."""
    directory = image.find(image.root, b'dir')[0]
    inode = image.node(image.find(directory, b'big')[0])
    image.set_u32(inode + 4056, image.u32(inode + 4052))


def volume_name(image):
    """No terminating 0, and half of a surrogate pair at the end."""
    for block in (0, 1):
        image.write(block * BLOCK + SUPER + 124,
            'A'.encode('utf-16-le') * 200 + b'\x00\xd8' * 312)


def missing_inode(image):
    """The name is there, but not the inode."""
    directory = image.find(image.root, b'dir')[0]
    victim = image.find(directory, b'victim')[0]
    image.set_u32(image.nat_entry(victim) + 5, 0)


def parent_is_file(image):
    """".." of a directory is a file, with an endless number of levels."""
    directory = image.find(image.root, b'dir')[0]
    victim = image.find(directory, b'victim')[0]
    sub = image.find(directory, b'sub')[0]
    image.set_u32(image.find(sub, b'..')[1], victim)
    image.set_u32(image.node(victim) + 72, 0xffffffff)


def parent_is_child(image):
    """".." of a directory is the directory itself."""
    directory = image.find(image.root, b'dir')[0]
    sub = image.find(directory, b'sub')[0]
    image.set_u32(image.find(sub, b'..')[1], sub)


def root_is_file(image):
    inode = image.node(image.root)
    image.write(inode, struct.pack('<H', 0o100644))
    image.write(inode + 3, b'\x01')


def synced_circle(image):
    """Two nodes behind the checkpoint that refer to each other."""
    def change(data):
        flags = struct.unpack_from('<I', data, 132)[0]
        struct.pack_into('<I', data, 132, flags & ~1)
    image.change_checkpoint(change)

    pack = image.pack * BLOCK
    segment = image.u32(pack + 36 + 4)
    offset = struct.unpack('<H', image.read(pack + 68 + 2, 2))[0]
    first = image.main + segment * SEGMENT + offset
    version = image.u64(pack) | image.u32(pack + 4092) << 32
    for block, after in ((first, first + 1), (first + 1, first)):
        image.write(block * BLOCK + 4072,
            struct.pack('<IIIQI', 100, 100, 0, version, after))


def missing_orphan(image):
    """A deleted file that was still open, but its inode is not there."""
    for pack in (image.cp, image.cp + SEGMENT):
        start = pack + image.u32(pack * BLOCK + 140)
        summaries = image.read(start * BLOCK, 6 * BLOCK)
        orphans = bytearray(BLOCK)
        struct.pack_into('<I', orphans, 0, 1000)
        struct.pack_into('<HHI', orphans, 4084, 1, 1, 1)
        image.write(start * BLOCK, orphans + summaries)

    def change(data):
        flags, total, start = struct.unpack_from('<3I', data, 132)
        struct.pack_into('<3I', data, 132, flags | 2, total + 1, start + 1)
    image.change_checkpoint(change)


def block_count(image):
    """More blocks than there are on the volume."""
    def change(data):
        struct.pack_into('<Q', data, 8, 1 << 60)
    image.change_checkpoint(change)


if __name__ == '__main__':
    cases = {name: function for name, function in list(globals().items())
        if callable(function) and name.islower()}
    cases[sys.argv[2]](Image(sys.argv[1]))
