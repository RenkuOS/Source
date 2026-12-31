/*
 * Copyright 2001-2025, Axel Dörfler, axeld@pinc-software.de.
 * This file may be used under the terms of the MIT License.
 */
#ifndef BLOCK_ALLOCATOR_H
#define BLOCK_ALLOCATOR_H


#include "system_dependencies.h"


class AllocationGroup;
class CheckVisitor;
class Inode;
class Transaction;
class Volume;
struct disk_super_block;
struct block_run;


//#define DEBUG_ALLOCATION_GROUPS
//#define DEBUG_FRAGMENTER


class BlockAllocator {
public:
							BlockAllocator(Volume* volume);
							~BlockAllocator();

			status_t		Initialize(bool full = true);
			status_t		InitializeAndClearBitmap(Transaction& transaction);
			status_t		Reinitialize();

			void			Uninitialize();

			void			SetAllowedRange(off_t beginBlock, off_t endBlock);
			bool			IsCompletelyInsideAllowedRange(block_run run) const;
			bool			IsCompletelyOutsideAllowedRange(block_run run) const;

			status_t		AllocateForInode(Transaction& transaction,
								const block_run* parent, mode_t type,
								block_run& run);
			status_t		Allocate(Transaction& transaction, Inode* inode,
								off_t numBlocks, block_run& run,
								uint16 minimum = 1);

			status_t		AllocateBlocks(Transaction& transaction,
								int32 group, uint16 start, uint16 numBlocks,
								uint16 minimum, block_run& run,
								bool forData = false);
			status_t		AllocateBlockRun(Transaction& transaction,
									  block_run run);

			status_t		Free(Transaction& transaction, block_run run);

			void			SaveGroup(AllocationGroup& group);
			void			TransactionStarted();
			void			TransactionAborted();
			void			RebuildGroups();

			status_t		ApplyPendingFrees(Transaction& transaction,
								bool forLog = false);
			int32			KeepAppliedFrees();
			int32			CountPendingFrees() const
								{ return fNumPendingFrees; }
			bool			HasUnappliedFrees() const
								{ return fNumPendingFrees > fNumAppliedFrees; }
			int32			CountUnappliedFrees() const
								{ return fNumPendingFrees - fNumAppliedFrees; }
			block_run		UnappliedFreeAt(int32 index) const;
			void			DiscardPendingFrees(int32 keep);
			void			ForgetBatchAllocations();
			void			AssignBusyRuns(uint32 sequence);
			bool			HasDelayedFrees();
			void			PrepareDataAllocation(off_t blocks);

			status_t		Trim(uint64 offset, uint64 size,
								uint64& trimmedSize);

			status_t		CheckBlocks(off_t start, off_t length,
								bool allocated = true,
								off_t* firstError = NULL);
			status_t		CheckBlockRun(block_run run,
								const char* type = NULL,
								bool allocated = true);
			bool			IsValidBlockRun(block_run run,
								const char* type = NULL);

			recursive_lock&	Lock() { return fLock; }

#ifdef BFS_DEBUGGER_COMMANDS
			void			Dump(int32 index);
#endif
#ifdef DEBUG_FRAGMENTER
			void			Fragment();
#endif

private:
#ifdef DEBUG_ALLOCATION_GROUPS
			void			_CheckGroup(int32 group) const;
#endif
			bool			_AddTrim(fs_trim_data& trimData, uint32 maxRanges,
								uint64 offset, uint64 size);
			status_t		_TrimNext(fs_trim_data& trimData, uint32 maxRanges,
								uint64 offset, uint64 size, bool force,
								uint64& trimmedSize);
			void			_NoteCheckChange(block_run run);
			::CheckVisitor*	_CheckingThreadVisitor() const;

			void			_SaveUsedBlocks();
			void			_SetUsedBlocks(off_t usedBlocks);
			status_t		_AllocateBlocks(Transaction& transaction,
								int32 group, uint16 start, uint16 numBlocks,
								uint16 minimum, block_run& run, bool forData);
			status_t		_FreeNow(Transaction& transaction, block_run run);
			void			_RecordBatchAllocation(block_run run,
								bool forData);
			bool			_AllocatedInBatch(block_run run,
								bool forDataOnly = false) const;

			status_t		_ReserveBusyRun(block_run run);
			status_t		_GroupsAdded(int32 numGroups);
			void			_AddBusyRun(block_run run);
			bool			_SetBusyBits(block_run run);
			void			_PruneBusyRuns();
			const uint8*	_BusyBits(int32 group) const
								{ return fBusyBits != NULL
									&& group < fNumBusyGroups
										? fBusyBits[group] : NULL; }

	static	status_t		_Initialize(BlockAllocator* self);
			status_t		_InitializeAndRepair();
			off_t			_ReservedBlocks() const;

private:
			Volume*			fVolume;
			recursive_lock	fLock;
			AllocationGroup* fGroups;
			AllocationGroup* fSavedGroups;
								// changed by the last transaction
			off_t			fSavedUsedBlocks;
								// before the last transaction changed it
			bool			fUsedBlocksSaved;
			int32			fNumGroups;
			uint32			fBlocksPerGroup;
			uint32			fNumBitmapBlocks;

			off_t			fAllowedBeginBlock;
			off_t			fAllowedEndBlock;

			// Runs freed since the current transaction was last written to
			// the log; their bits are cleared only when it is written.
			block_run*		fPendingFrees;
			int32			fNumPendingFrees;
			off_t			fPendingBlocks;
			off_t			fBusyBlocks;
				// the number of blocks in fPendingFrees and fBusyRuns
			int32			fMaxPendingFrees;
			int32			fNumAppliedFrees;
				// runs at the start of fPendingFrees already marked free in
				// the current (sub-)transaction (see ApplyPendingFrees())

			// Blocks allocated since the last log write, one bitmap per
			// allocation group (NULL if none). Those were free in the state
			// the log describes, so they may be reused at once when freed
			// again (like preallocated blocks trimmed on close).
			uint8**			fBatchAllocations;
			uint8**			fBatchDataAllocations;
				// the subset allocated for file data
			int32			fNumBatchGroups;

			// Freed runs that a log entry still in the log may hold an older
			// copy of (as metadata); replaying it would overwrite file data
			// written to them in place. They are free in the bitmap, but not
			// used for file data until that entry is retired. One bitmap per
			// allocation group (NULL if none) for the lookup.
			struct busy_run;
			busy_run*		fBusyRuns;
			int32			fNumBusyRuns;
			int32			fMaxBusyRuns;
			uint8**			fBusyBits;
			int32*			fBusyRunCounts;
								// busy runs per group; a bitmap is freed at 0
			int32			fNumBusyGroups;
			uint32			fBusyPrunedAt;
			int32			fNumOverlappingRuns;
								// busy runs added over an older one
};

#ifdef BFS_DEBUGGER_COMMANDS
#if BFS_TRACING
int dump_block_allocator_blocks(int argc, char** argv);
#endif
int dump_block_allocator(int argc, char** argv);
#endif

#endif	// BLOCK_ALLOCATOR_H
