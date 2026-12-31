/*
 * Copyright 2002-2012, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2012, Andreas Henriksson, sausageboy@gmail.com
 * This file may be used under the terms of the MIT License.
 */
#ifndef CHECK_VISITOR_H
#define CHECK_VISITOR_H


#include "system_dependencies.h"


#include "bfs_control.h"
#include "FileSystemVisitor.h"


class BlockAllocator;
class BPlusTree;
struct check_index;

typedef Stack<check_index*> IndexStack;


class CheckVisitor : public FileSystemVisitor {
public:
								CheckVisitor(Volume* volume);
	virtual						~CheckVisitor();

			check_control&		Control() { return control; }
			IndexStack&			Indices() { return indices; }
			uint32				Pass() { return control.pass; }

			status_t			StartBitmapPass();
			status_t			WriteBackCheckBitmap();
			status_t			StartIndexPass();
			status_t			StopChecking();

	virtual status_t			VisitDirectoryEntry(Inode* inode,
									Inode* parent, const char* treeName);
	virtual status_t			VisitInode(Inode* inode, const char* treeName);

	virtual status_t			OpenInodeFailed(status_t reason, ino_t id,
									Inode* parent, char* treeName,
									TreeIterator* iterator);
	virtual status_t			OpenRemovedInodeFailed(status_t reason,
									Inode* inode);
	virtual status_t			DuplicateDirectoryFound(block_run run,
									Inode* parent, const char* treeName);
	virtual status_t			OpenBPlusTreeFailed(Inode* inode);
	virtual status_t			TreeIterationFailed(status_t reason,
									Inode* parent);
			status_t			IncompleteStatus() const
									{ return fIncompleteStatus; }
			status_t			RepairStatus() const
									{ return fRepairStatus; }

			void				NoteChangedRun(block_run run);

private:
			status_t			_RemoveInvalidNode(Inode* parent,
									BPlusTree* tree, Inode* inode,
									const char* name);
			void				_RepairFailed(status_t status);

			bool				_ControlValid();
			bool				_CheckBitmapIsUsedAt(off_t block) const;
			void				_SetCheckBitmapAt(off_t block);
			status_t			_WriteCheckBitmap();
			void				_MarkUnappliedFrees(off_t first, off_t end);
			bool				_IsFreePending(off_t block) const;
			status_t			_ApplyChangedRuns();
			status_t			_CheckInodeBlocks(Inode* inode,
									const char* name);
			status_t			_CheckAllocated(block_run run,
									const char* type);

			size_t				_BitmapSize() const;

			status_t			_PrepareIndices();
			void				_FreeIndices();
			status_t			_AddInodeToIndex(Inode* inode);

private:
			check_control		control;
			IndexStack			indices;

			uint32*				fCheckBitmap;
			status_t			fIncompleteStatus;
									// why fCheckBitmap lacks blocks in use,
									// or B_OK
			status_t			fRepairStatus;
									// why the first failed repair of an
									// entry failed, or B_OK

			Stack<block_run>	fChangedRuns;
									// runs the checking thread itself
									// allocated in the bitmap pass
			bool				fChangedRunsApplied;
			bool				fUsedBlocksTooLow;
};


#endif	// CHECK_VISITOR_H
