/*
 * Copyright 2021 The Fuchsia Authors. All rights reserved.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef NODE_TABLE_H
#define NODE_TABLE_H


#include "f2fs.h"


class Volume;


/*!	The node address table (NAT): where the node with a certain ID is.

	There are two copies of every NAT block, and a bitmap that tells which one
	is current. The first change of a block after a checkpoint goes to the other
	copy.
*/
class NodeTable {
public:
								NodeTable(Volume* volume);
								~NodeTable();

			status_t			Init(const uint8* bitmap, uint32 bitmapSize,
									uint32 nextFree,
									const f2fs_journal& journal);
			status_t			MergeJournal();

			status_t			Get(uint32 nid, f2fs_nat_entry* _entry);
			status_t			Set(uint32 nid, const f2fs_nat_entry& entry);
			status_t			FindFree(uint32* _nid);
			uint32				CountNodes() const { return fCount; }

			// for Volume::Checkpoint()
			const uint8*		Bitmap() const { return fBitmap; }
			uint32				BitmapSize() const { return fBitmapSize; }
			uint32				NextFree() const { return fNextFree; }
			void				Committed();

private:
			uint32				_Address(uint32 index, bool second) const;

private:
			Volume*				fVolume;
			uint32				fStart;
			uint32				fCount;
			uint8*				fBitmap;
			uint8*				fCheckpointBitmap;
			uint32				fBitmapSize;
			uint32				fNextFree;
			f2fs_journal		fJournal;
};


/*!	A node block. It is changed in place if it was allocated after the last
	checkpoint, and otherwise moves to a new block first.
*/
class NodeBlock {
public:
								NodeBlock(Volume* volume);
								~NodeBlock();

			status_t			SetTo(uint32 nid, uint32 ino,
									uint32 offset = 0);
			status_t			SetToNew(uint32 nid, uint32 ino, uint32 offset,
									bool isDirectory);
			status_t			MakeWritable();
			status_t			Free();
			void				Unset();

			const f2fs_node&	Node() const { return *fNode; }
			f2fs_node&			WritableNode() { return *fNode; }
			uint32				ID() const { return fID; }
			uint8				Version() const { return fEntry.version; }

private:
			status_t			_Allocate(uint32 offset, bool isDirectory,
									uint32* _block);
			void				_UpdateChecksum();

private:
			Volume*				fVolume;
			f2fs_node*			fNode;
			uint32				fID;
			f2fs_nat_entry		fEntry;
			bool				fWritable;
};


#endif	// NODE_TABLE_H
