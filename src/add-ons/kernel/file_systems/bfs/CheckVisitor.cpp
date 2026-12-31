/*
 * Copyright 2002-2020, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2012, Andreas Henriksson, sausageboy@gmail.com
 * This file may be used under the terms of the MIT License.
 */


//! File system error checking


#include "CheckVisitor.h"

#include "BlockAllocator.h"
#include "BPlusTree.h"
#include "Inode.h"
#include "Volume.h"


struct check_index {
	check_index()
		:
		inode(NULL)
	{
	}

	char				name[B_FILE_NAME_LENGTH];
	block_run			run;
	Inode*				inode;
};


CheckVisitor::CheckVisitor(Volume* volume)
	:
	FileSystemVisitor(volume),
	fCheckBitmap(NULL),
	fIncompleteStatus(B_OK),
	fRepairStatus(B_OK),
	fChangedRunsApplied(false),
	fUsedBlocksTooLow(false)
{
}


CheckVisitor::~CheckVisitor()
{
	free(fCheckBitmap);
}


status_t
CheckVisitor::StartBitmapPass()
{
	if (!_ControlValid())
		return B_BAD_VALUE;

	// Lock the volume's journal and block allocator
	GetVolume()->GetJournal(0)->Lock(NULL, true);
	recursive_lock_lock(&GetVolume()->Allocator().Lock());

	if (GetVolume()->IsReadOnly()) {
		// We can't fix errors on this volume
		Control().flags = 0;
	}

	size_t size = _BitmapSize();
	fCheckBitmap = (uint32*)malloc(size);
	if (fCheckBitmap == NULL) {
		recursive_lock_unlock(&GetVolume()->Allocator().Lock());
		GetVolume()->GetJournal(0)->Unlock(NULL, true);
		return B_NO_MEMORY;
	}

	fIncompleteStatus = B_OK;
	fRepairStatus = B_OK;
	fUsedBlocksTooLow = false;
	memset(&Control().stats, 0, sizeof(check_control::stats));

	// initialize bitmap
	memset(fCheckBitmap, 0, size);
	for (off_t block = GetVolume()->ToBlock(GetVolume()->Log())
		+ GetVolume()->Log().Length(); block-- > 0;) {
		_SetCheckBitmapAt(block);
	}

	Control().pass = BFS_CHECK_PASS_BITMAP;
	Control().stats.block_size = GetVolume()->BlockSize();

	// TODO: check reserved area in bitmap!

	uint32 flags = VISIT_REGULAR | VISIT_REMOVED | VISIT_ATTRIBUTE_DIRECTORIES;

	if (!GetVolume()->Indices().IsZero())
		flags |= VISIT_INDICES;

	status_t status = Start(flags);
	if (status != B_OK) {
		Stop();
		free(fCheckBitmap);
		fCheckBitmap = NULL;
		recursive_lock_unlock(&GetVolume()->Allocator().Lock());
		GetVolume()->GetJournal(0)->Unlock(NULL, true);
	}

	return status;
}


status_t
CheckVisitor::WriteBackCheckBitmap()
{
	if (fIncompleteStatus != B_OK) {
		// The blocks of an inode we could not visit would be marked free, and
		// it would be missing in a rebuilt index. For the same reason, the
		// number of blocks that could be freed is not known.
		FATAL(("not all inodes could be checked (%s), nothing more is "
			"repaired\n", strerror(fIncompleteStatus)));
		return fIncompleteStatus;
	}

	if (GetVolume()->IsReadOnly())
		return B_OK;

	// Write the log first, so that the blocks freed before are no longer
	// pending: normally, nothing is left to mark below. The journal is
	// locked by us already.
	if ((Control().flags & BFS_FIX_BITMAP_ERRORS) != 0)
		GetVolume()->GetJournal(0)->FlushLog(NULL, true);

	status_t status = _ApplyChangedRuns();
	if (status != B_OK)
		return status;

	// calculate the number of used blocks in the check bitmap; blocks freed
	// since the last log write are not in it, and the super block's
	// used_blocks does not count them either
	size_t size = _BitmapSize();
	off_t usedBlocks = 0;

	for (uint32 i = size >> 2; i-- > 0;) {
		uint32 compare = 1;
		// Count the number of bits set
		for (int16 j = 0; j < 32; j++, compare <<= 1) {
			if ((compare & fCheckBitmap[i]) != 0)
				usedBlocks++;
		}
	}

	// This can be negative, for example when several files that shared blocks
	// were deleted: used_blocks was then reduced for each of them.
	off_t freed = GetVolume()->UsedBlocks() - usedBlocks
		+ Control().stats.missing;
	if (freed < 0) {
		FATAL(("used_blocks is %" B_PRIdOFF ", but %" B_PRIdOFF " blocks are "
			"in use\n", GetVolume()->UsedBlocks(), usedBlocks));
		fUsedBlocksTooLow = true;
		freed = 0;
	}
	Control().stats.freed = freed;

	// Should we fix errors? Were there any errors we can fix?
	if ((Control().flags & BFS_FIX_BITMAP_ERRORS) != 0
		&& (GetVolume()->UsedBlocks() != usedBlocks
			|| Control().stats.missing != 0)) {
		// If so, write the check bitmap back over the original one,
		// and use transactions here to play safe - we even use several
		// transactions, so that we don't blow the maximum log size
		// on large disks, since we don't need to make this atomic.
#if 0
		// prints the blocks that differ
		off_t block = 0;
		for (int32 i = 0; i < fNumGroups; i++) {
			AllocationBlock cached(fVolume);
			for (uint32 j = 0; j < fGroups[i].NumBlocks(); j++) {
				cached.SetTo(fGroups[i], j);
				for (uint32 k = 0; k < cached.NumBlockBits(); k++) {
					if (cached.IsUsed(k) != _CheckBitmapIsUsedAt(block)) {
						dprintf("differ block %lld (should be %d)\n", block,
							_CheckBitmapIsUsedAt(block));
					}
					block++;
				}
			}
		}
#endif

		GetVolume()->SuperBlock().used_blocks
			= HOST_ENDIAN_TO_BFS_INT64(usedBlocks);

		status = _WriteCheckBitmap();

		// The allocation groups still describe the bitmap as it was before.
		// If writing it failed, parts of it can still have been replaced, and
		// used_blocks is wrong, too.
		GetVolume()->Allocator().RebuildGroups();
		return status;
	}

	return B_OK;
}


/*!	Called by the block allocator, with its lock held, when the checking
	thread itself allocates blocks during the check. No other thread can
	do that while the check holds the allocator's lock.
	Only the run is kept: a transaction that is aborted later puts the
	bitmap back without going through the block allocator, so the state of
	the run is read from the bitmap when the check bitmap is written back.
*/
void
CheckVisitor::NoteChangedRun(block_run run)
{
	if (Pass() != BFS_CHECK_PASS_BITMAP || fChangedRunsApplied)
		return;

	int32 count = fChangedRuns.CountItems();
	if (count > 0) {
		// a growing file often continues its last run
		block_run& last = fChangedRuns.Array()[count - 1];
		if (last == run)
			return;
		if (last.MergeableWith(run)) {
			last.length = HOST_ENDIAN_TO_BFS_INT16(
				last.Length() + run.Length());
			return;
		}
	}

	status_t status = fChangedRuns.Push(run);
	if (status != B_OK && fIncompleteStatus == B_OK) {
		FATAL(("no memory to note blocks allocated during the check\n"));
		fIncompleteStatus = status;
	}
}


status_t
CheckVisitor::StartIndexPass()
{
	// if we don't have indices to rebuild, this pass is done
	if (indices.IsEmpty())
		return B_ENTRY_NOT_FOUND;

	Control().pass = BFS_CHECK_PASS_INDEX;

	status_t status = _PrepareIndices();
	if (status != B_OK) {
		Control().status = status;
		return status;
	}

	status = Start(VISIT_REGULAR);
	if (status != B_OK) {
		Control().status = status;
		return status;
	}
	return Next();
}


status_t
CheckVisitor::StopChecking()
{
	if (Control().status != B_ENTRY_NOT_FOUND)
		FATAL(("CheckVisitor didn't run through\n"));

	Control().errors = fUsedBlocksTooLow ? BFS_USED_BLOCKS_TOO_LOW : 0;

	_FreeIndices();

	recursive_lock_unlock(&GetVolume()->Allocator().Lock());
	GetVolume()->GetJournal(0)->Unlock(NULL, true);
	return B_OK;
}


status_t
CheckVisitor::VisitDirectoryEntry(Inode* inode, Inode* parent,
	const char* treeName)
{
	Control().inode = inode->ID();
	Control().mode = inode->Mode();

	if (Pass() != BFS_CHECK_PASS_BITMAP)
		return B_OK;

	// check if the inode's name is the same as in the b+tree
	if (inode->IsRegularNode()) {
		RecursiveLocker locker(inode->SmallDataLock());
		NodeGetter node(GetVolume());
		status_t status = node.SetTo(inode);
		if (status != B_OK) {
			Control().errors |= BFS_COULD_NOT_OPEN;
			Control().status = status;
			return B_OK;
		}

		const char* localName = inode->Name(node.Node());
		if (localName == NULL || strcmp(localName, treeName)) {
			Control().errors |= BFS_NAMES_DONT_MATCH;
			FATAL(("Names differ: tree \"%s\", inode \"%s\"\n", treeName,
				localName));

			if ((Control().flags & BFS_FIX_NAME_MISMATCHES) != 0) {
				// Rename the inode
				Transaction transaction(GetVolume(), inode->BlockNumber());

				// Note, this may need extra blocks, but the inode will
				// only be checked afterwards, so that it won't be lost
				status_t status = inode->SetName(transaction, treeName);
				if (status == B_OK)
					status = inode->WriteBack(transaction);
				if (status == B_OK)
					status = transaction.Done();
				if (status != B_OK) {
					Control().status = status;
					_RepairFailed(status);
					return B_OK;
				}
			}
		}
	}

	// Check for the correct mode of the node (if the mode of the
	// file don't fit to its parent, there is a serious problem)
	if (((parent->Mode() & S_ATTR_DIR) != 0
			&& !inode->IsAttribute())
		|| ((parent->Mode() & S_INDEX_DIR) != 0
			&& !inode->IsIndex())
		|| (is_directory(parent->Mode())
			&& !inode->IsRegularNode())) {
		FATAL(("inode at %" B_PRIdOFF " is of wrong type: %o (parent "
			"%o at %" B_PRIdOFF ")!\n", inode->BlockNumber(),
			inode->Mode(), parent->Mode(), parent->BlockNumber()));

		// if we are allowed to fix errors, we should remove the file
		if ((Control().flags & BFS_REMOVE_WRONG_TYPES) != 0
			&& (Control().flags & BFS_FIX_BITMAP_ERRORS) != 0) {
			Control().status = _RemoveInvalidNode(parent, NULL, inode,
				treeName);
			_RepairFailed(Control().status);
		} else
			Control().status = B_ERROR;

		Control().errors |= BFS_WRONG_TYPE;
	}
	return B_OK;
}


status_t
CheckVisitor::VisitInode(Inode* inode, const char* treeName)
{
	Control().inode = inode->ID();
	Control().mode = inode->Mode();
		// (we might have set these in VisitDirectoryEntry already)

	// set name
	if (treeName == NULL) {
		if (inode->GetName(Control().name) < B_OK) {
			if (inode->IsContainer())
				strcpy(Control().name, "(dir has no name)");
			else
				strcpy(Control().name, "(node has no name)");
		}
	} else
		strcpy(Control().name, treeName);

	status_t status = B_OK;

	switch (Pass()) {
		case BFS_CHECK_PASS_BITMAP:
		{
			status = _CheckInodeBlocks(inode, NULL);
			if (status != B_OK)
				return status;

			// Check the B+tree as well
			if (inode->IsContainer()) {
				bool repairErrors = (Control().flags & BFS_FIX_BPLUSTREES) != 0;
				bool errorsFound = false;

				status = inode->Tree()->Validate(repairErrors, errorsFound);

				if (errorsFound) {
					Control().errors |= BFS_INVALID_BPLUSTREE;
					if (inode->IsIndex() && treeName != NULL && repairErrors) {
						// We completely rebuild corrupt indices
						check_index* index = new(std::nothrow) check_index;
						if (index == NULL)
							return B_NO_MEMORY;

						strlcpy(index->name, treeName, sizeof(index->name));
						index->run = inode->BlockRun();
						Indices().Push(index);
					}
				}
			}

			break;
		}

		case BFS_CHECK_PASS_INDEX:
			status = _AddInodeToIndex(inode);
			if (status != B_OK) {
				// the rebuilt index lacks this inode
				fIncompleteStatus = status;
			}
			break;
	}

	Control().status = status;
	return B_OK;
}


status_t
CheckVisitor::OpenInodeFailed(status_t reason, ino_t id, Inode* parent,
		char* treeName, TreeIterator* iterator)
{
	FATAL(("Could not open inode at %" B_PRIdOFF ": %s\n", id,
		strerror(reason)));

	if (treeName != NULL)
		strlcpy(Control().name, treeName, B_FILE_NAME_LENGTH);
	else
		strcpy(Control().name, "(node has no name)");

	Control().inode = id;
	Control().mode = 0;
	Control().errors |= BFS_COULD_NOT_OPEN;

	// TODO: check other error codes; B_IO_ERROR might be a temporary
	// issue, so it should be guarded by a force mode
	if (reason == B_BAD_VALUE || reason == B_BAD_DATA || reason == B_IO_ERROR) {
		// Remove inode from the tree if we can
		if (parent != NULL && iterator != NULL
			&& (Control().flags & BFS_REMOVE_INVALID) != 0) {
			Control().status = _RemoveInvalidNode(parent, iterator->Tree(),
				NULL, treeName);
		} else
			Control().status = B_ERROR;

		// if it stays where it is, its blocks are not known
		if (Control().status != B_OK)
			fIncompleteStatus = reason;
	} else {
		// the inode may be fine, for example if there is not enough memory
		fIncompleteStatus = reason;
		Control().status = B_OK;
	}

	return B_OK;
}


status_t
CheckVisitor::OpenRemovedInodeFailed(status_t reason, Inode* inode)
{
	// The thread that frees the inode waits for the journal, and frees the
	// inode's blocks once we are done. If they were not in our bitmap, a repair
	// would free them first, and they could be in use again by then.
	return _CheckInodeBlocks(inode, NULL);
}


status_t
CheckVisitor::DuplicateDirectoryFound(block_run run, Inode* parent,
	const char* treeName)
{
	if (Pass() != BFS_CHECK_PASS_BITMAP)
		return B_OK;

	if (treeName != NULL) {
		strlcpy(Control().name, treeName, B_FILE_NAME_LENGTH);
		FATAL(("directory %" B_PRIdOFF " has another entry \"%s\" in inode %"
			B_PRIdINO "\n", GetVolume()->ToBlock(run), treeName, parent->ID()));
	} else {
		FATAL(("attribute directory %" B_PRIdOFF " of inode %" B_PRIdINO
			" is already in use\n", GetVolume()->ToBlock(run), parent->ID()));
	}

	// The directory is not visited a second time, so its blocks have to be
	// reported here. If it is an attribute directory, VisitInode() follows for
	// the inode that refers to it, and keeps this error.
	Control().errors |= BFS_BLOCKS_ALREADY_SET;
	Control().stats.already_set += run.Length();
	return B_OK;
}


status_t
CheckVisitor::OpenBPlusTreeFailed(Inode* inode)
{
	FATAL(("Could not open b+tree from inode at %" B_PRIdOFF "\n",
		inode->ID()));

	// We don't know what is in this directory
	fIncompleteStatus = B_BAD_DATA;
	return B_OK;
}


status_t
CheckVisitor::TreeIterationFailed(status_t reason, Inode* parent)
{
	// Iterating over the B+tree failed - we let the checkfs run
	// fail completely, as we would delete all files we cannot
	// access.
	// TODO: maybe have a force parameter that actually does that.
	// TODO: we also need to be able to repair broken B+trees!
	return reason;
}


status_t
CheckVisitor::_RemoveInvalidNode(Inode* parent, BPlusTree* tree,
	Inode* inode, const char* name)
{
	// It's safe to start a transaction, because Inode::Remove()
	// won't touch the block bitmap (which we hold the lock for)
	// if we set the INODE_DONT_FREE_SPACE flag - since we fix
	// the bitmap anyway.
	Transaction transaction(GetVolume(), parent->BlockNumber());
	status_t status;

	if (inode != NULL) {
		inode->Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_DONT_FREE_SPACE);

		status = parent->Remove(transaction, name, NULL, false, true);
	} else {
		parent->WriteLockInTransaction(transaction);

		// does the file even exist?
		off_t id;
		status = tree->Find((uint8*)name, (uint16)strlen(name), &id);
		if (status == B_OK)
			status = tree->Remove(transaction, name, id);
	}

	if (status == B_OK) {
		entry_cache_remove(GetVolume()->ID(), parent->ID(), name);
		status = transaction.Done();
	}

	return status;
}


/*!	Remembers that repairing an entry failed with \a status (if it is not
	B_OK), so that the check reports it when it ends. Control().status alone
	is overwritten by the next node that is visited.
*/
void
CheckVisitor::_RepairFailed(status_t status)
{
	if (status != B_OK && fRepairStatus == B_OK)
		fRepairStatus = status;
}


bool
CheckVisitor::_ControlValid()
{
	if (Control().magic != BFS_IOCTL_CHECK_MAGIC) {
		FATAL(("invalid check_control!\n"));
		return false;
	}

	return true;
}


bool
CheckVisitor::_CheckBitmapIsUsedAt(off_t block) const
{
	size_t size = _BitmapSize();
	uint32 index = block / 32;	// 32bit resolution
	if (index > size / 4)
		return false;

	return BFS_ENDIAN_TO_HOST_INT32(fCheckBitmap[index])
		& (1UL << (block & 0x1f));
}


void
CheckVisitor::_SetCheckBitmapAt(off_t block)
{
	size_t size = _BitmapSize();
	uint32 index = block / 32;	// 32bit resolution
	if (index > size / 4)
		return;

	fCheckBitmap[index] |= HOST_ENDIAN_TO_BFS_INT32(1UL << (block & 0x1f));
}


/*!	Marks the blocks from \a first to before \a end that were freed since the
	last log write, and that the bitmap still shows as used (see
	BlockAllocator::Free()), as used in the check bitmap.
	No file refers to them anymore, but writing them back as free would let
	them be allocated again before the change that freed them is in the log;
	BlockAllocator::ApplyPendingFrees() then frees them under their new owner.
	A log write applies them, so this is called for each part of the bitmap
	right before it is written.
	The caller holds the block allocator lock.
*/
void
CheckVisitor::_MarkUnappliedFrees(off_t first, off_t end)
{
	BlockAllocator& allocator = GetVolume()->Allocator();

	for (int32 i = 0; i < allocator.CountUnappliedFrees(); i++) {
		block_run run = allocator.UnappliedFreeAt(i);
		off_t start = max_c(GetVolume()->ToBlock(run), first);
		off_t stop = min_c(GetVolume()->ToBlock(run) + run.Length(), end);
		for (off_t block = start; block < stop; block++)
			_SetCheckBitmapAt(block);
	}
}


/*!	Writes the check bitmap back over the one of the volume. It ends with
	writing the log, so that the last parts do not stay in an open transaction
	that a later failure to write the log would abort.
*/
status_t
CheckVisitor::_WriteCheckBitmap()
{
	size_t blockSize = GetVolume()->BlockSize();
	off_t numBitmapBlocks = GetVolume()->NumBitmapBlocks();
	off_t bitsPerBlock = (off_t)blockSize * 8;
	status_t status = B_OK;

	for (uint32 i = 0; i < numBitmapBlocks; i += 512) {
		Transaction transaction(GetVolume(), 1 + i);

		uint32 blocksToWrite = 512;
		if (blocksToWrite + i > numBitmapBlocks)
			blocksToWrite = numBitmapBlocks - i;

		// The transactions may write the log, which applies the pending
		// frees: mark only those that are still pending now.
		_MarkUnappliedFrees(i * bitsPerBlock,
			(i + blocksToWrite) * bitsPerBlock);

		status = transaction.WriteBlocks(1 + i,
			(uint8*)fCheckBitmap + i * blockSize, blocksToWrite);
		if (status < B_OK) {
			FATAL(("error writing bitmap: %s\n", strerror(status)));
			break;
		}

		status = transaction.Done();
		if (status != B_OK) {
			// the log could not be written: these bitmap blocks are not
			// repaired
			FATAL(("could not write bitmap: %s\n", strerror(status)));
			break;
		}
	}

	status_t flushStatus = GetVolume()->GetJournal(0)->FlushLog(NULL, true);
	return status != B_OK ? status : flushStatus;
}


/*!	Returns whether \a block was freed, but the block bitmap still shows it
	as used, because the log was not written since (see
	BlockAllocator::Free()).
	The caller holds the block allocator lock.
*/
bool
CheckVisitor::_IsFreePending(off_t block) const
{
	BlockAllocator& allocator = GetVolume()->Allocator();

	for (int32 i = 0; i < allocator.CountUnappliedFrees(); i++) {
		block_run run = allocator.UnappliedFreeAt(i);
		off_t start = GetVolume()->ToBlock(run);
		if (block >= start && block < start + run.Length())
			return true;
	}
	return false;
}


/*!	The check bitmap holds the blocks of the inodes as they were when they
	were visited. Blocks that the checking thread itself allocated since
	then, for example by writing the output of checkfs to this volume, are
	marked if the bitmap still has them in use; no other thread can change
	it during the check. Blocks it freed again are left as they are: on a
	damaged volume a visited file can own them, which the bitmap cannot
	tell, so at worst they stay in use until the next check. Those whose
	free is still pending are used in the bitmap, but no longer counted as
	used; _MarkUnappliedFrees() takes care of them when a repair is written.
	CheckBlocks() relies on the block allocator's lock, which the check
	holds.
*/
status_t
CheckVisitor::_ApplyChangedRuns()
{
	BlockAllocator& allocator = GetVolume()->Allocator();

	for (int32 i = 0; i < fChangedRuns.CountItems(); i++) {
		block_run run = fChangedRuns.Array()[i];
		off_t block = GetVolume()->ToBlock(run);
		off_t end = block + run.Length();
		bool used = true;

		while (block < end) {
			// find the end of the blocks that are all used, or all free
			off_t next = end;
			status_t status = allocator.CheckBlocks(block, end - block, used,
				&next);
			if (status == B_OK)
				next = end;
			else if (status != B_BAD_DATA)
				return status;

			for (; used && block < next; block++) {
				if (!_IsFreePending(block))
					_SetCheckBitmapAt(block);
			}
			block = next;
			used = !used;
		}
	}

	fChangedRunsApplied = true;
	return B_OK;
}


size_t
CheckVisitor::_BitmapSize() const
{
	return GetVolume()->BlockSize() * GetVolume()->NumBitmapBlocks();
}


status_t
CheckVisitor::_CheckInodeBlocks(Inode* inode, const char* name)
{
	status_t status = _CheckAllocated(inode->BlockRun(), "inode");
	if (status != B_OK)
		return status;

	if (inode->IsSymLink() && (inode->Flags() & INODE_LONG_SYMLINK) == 0) {
		// symlinks may not have a valid data stream
		if (strlen(inode->Node().short_symlink) >= SHORT_SYMLINK_NAME_LENGTH)
			return B_BAD_DATA;

		return B_OK;
	}

	data_stream* data = &inode->Node().data;

	// check the direct range

	if (data->max_direct_range) {
		for (int32 i = 0; i < NUM_DIRECT_BLOCKS; i++) {
			if (data->direct[i].IsZero())
				break;

			status = _CheckAllocated(data->direct[i], "direct");
			if (status < B_OK)
				return status;

			Control().stats.direct_block_runs++;
			Control().stats.blocks_in_direct
				+= data->direct[i].Length();
		}
	}

	CachedBlock cached(GetVolume());

	// check the indirect range

	if (data->max_indirect_range) {
		status = _CheckAllocated(data->indirect, "indirect");
		if (status != B_OK)
			return status;

		off_t block = GetVolume()->ToBlock(data->indirect);

		for (int32 i = 0; i < data->indirect.Length(); i++) {
			status = cached.SetTo(block + i);
			if (status != B_OK)
				RETURN_ERROR(status);

			block_run* runs = (block_run*)cached.Block();
			int32 runsPerBlock = GetVolume()->BlockSize() / sizeof(block_run);
			int32 index = 0;
			for (; index < runsPerBlock; index++) {
				if (runs[index].IsZero())
					break;

				status = _CheckAllocated(runs[index], "indirect->run");
				if (status < B_OK)
					return status;

				Control().stats.indirect_block_runs++;
				Control().stats.blocks_in_indirect
					+= runs[index].Length();
			}
			Control().stats.indirect_array_blocks++;

			if (index < runsPerBlock)
				break;
		}
	}

	// check the double indirect range

	if (data->max_double_indirect_range) {
		status = _CheckAllocated(data->double_indirect, "double indirect");
		if (status != B_OK)
			return status;

		int32 runsPerBlock = runs_per_block(GetVolume()->BlockSize());
		int32 runsPerArray = runsPerBlock * data->double_indirect.Length();

		CachedBlock cachedDirect(GetVolume());

		for (int32 indirectIndex = 0; indirectIndex < runsPerArray;
				indirectIndex++) {
			// get the indirect array block
			status = cached.SetTo(GetVolume()->ToBlock(data->double_indirect)
					+ indirectIndex / runsPerBlock);
			if (status != B_OK)
				return status;

			block_run* array = (block_run*)cached.Block();
			block_run indirect = array[indirectIndex % runsPerBlock];
			// are we finished yet?
			if (indirect.IsZero())
				return B_OK;

			status = _CheckAllocated(indirect, "double indirect->runs");
			if (status != B_OK)
				return status;

			int32 maxIndex
				= ((uint32)indirect.Length() << GetVolume()->BlockShift())
					/ sizeof(block_run);

			for (int32 index = 0; index < maxIndex; ) {
				status = cachedDirect.SetTo(GetVolume()->ToBlock(indirect)
						+ index / runsPerBlock);
				if (status != B_OK)
					return status;

				block_run* runs = (block_run*)cachedDirect.Block();

				do {
					// are we finished yet?
					if (runs[index % runsPerBlock].IsZero())
						return B_OK;

					status = _CheckAllocated(runs[index % runsPerBlock],
						"double indirect->runs->run");
					if (status != B_OK)
						return status;

					Control().stats.double_indirect_block_runs++;
					Control().stats.blocks_in_double_indirect
						+= runs[index % runsPerBlock].Length();
				} while ((++index % runsPerBlock) != 0);
			}

			Control().stats.double_indirect_array_blocks++;
		}
	}

	return B_OK;
}


status_t
CheckVisitor::_CheckAllocated(block_run run, const char* type)
{
	BlockAllocator& allocator = GetVolume()->Allocator();

	// make sure the block run is valid
	if (!allocator.IsValidBlockRun(run, type)) {
		Control().errors |= BFS_INVALID_BLOCK_RUN;
		return B_OK;
	}

	status_t status;

	off_t start = GetVolume()->ToBlock(run);
	off_t end = start + run.Length();

	// check if the run is allocated in the block bitmap on disk
	off_t block = start;

	while (block < end) {
		off_t firstMissing;
		status = allocator.CheckBlocks(block, end - block, true, &firstMissing);
		if (status == B_OK)
			break;
		else if (status != B_BAD_DATA)
			return status;

		off_t afterLastMissing;
		status = allocator.CheckBlocks(firstMissing, end - firstMissing, false,
			&afterLastMissing);
		if (status == B_OK)
			afterLastMissing = end;
		else if (status != B_BAD_DATA)
			return status;

		PRINT(("%s: block_run(%" B_PRId32 ", %" B_PRIu16 ", %" B_PRIu16 ")"
			": blocks %" B_PRIdOFF " - %" B_PRIdOFF " are not allocated!\n",
			type, run.AllocationGroup(), run.Start(),
			run.Length(), firstMissing, afterLastMissing - 1));

		Control().stats.missing += afterLastMissing - firstMissing;

		block = afterLastMissing;
	}

	// set bits in check bitmap, while checking if they're already set
	off_t firstSet = -1;

	for (block = start; block < end; block++) {
		if (_CheckBitmapIsUsedAt(block)) {
			if (firstSet == -1) {
				firstSet = block;
				Control().errors |= BFS_BLOCKS_ALREADY_SET;
			}
			Control().stats.already_set++;
		} else {
			if (firstSet != -1) {
				FATAL(("%s: block_run(%d, %u, %u): blocks %" B_PRIdOFF
					" - %" B_PRIdOFF " are already set!\n", type,
					(int)run.AllocationGroup(), run.Start(), run.Length(),
					firstSet, block - 1));
				firstSet = -1;
			}
			_SetCheckBitmapAt(block);
		}
	}

	return B_OK;
}


status_t
CheckVisitor::_PrepareIndices()
{
	int32 count = 0;

	for (int32 i = 0; i < Indices().CountItems(); i++) {
		check_index* index = Indices().Array()[i];
		Vnode vnode(GetVolume(), index->run);
		Inode* inode;
		status_t status = vnode.Get(&inode);
		if (status != B_OK) {
			FATAL(("check: Could not open index at %" B_PRIdOFF "\n",
				GetVolume()->ToBlock(index->run)));
			return status;
		}

		BPlusTree* tree = inode->Tree();
		if (tree == NULL) {
			// TODO: We can't yet repair those
			continue;
		}

		status = tree->MakeEmpty();
		if (status != B_OK)
			return status;

		index->inode = inode;
		vnode.Keep();
		count++;
	}

	return count == 0 ? B_ENTRY_NOT_FOUND : B_OK;
}


void
CheckVisitor::_FreeIndices()
{
	for (int32 i = 0; i < Indices().CountItems(); i++) {
		check_index* index = Indices().Array()[i];
		if (index->inode != NULL) {
			put_vnode(GetVolume()->FSVolume(),
				GetVolume()->ToVnode(index->inode->BlockRun()));
		}
		delete index;
	}
	Indices().MakeEmpty();
}


status_t
CheckVisitor::_AddInodeToIndex(Inode* inode)
{
	Transaction transaction(GetVolume(), inode->BlockNumber());

	for (int32 i = 0; i < Indices().CountItems(); i++) {
		check_index* index = Indices().Array()[i];
		if (index->inode == NULL)
			continue;

		index->inode->WriteLockInTransaction(transaction);

		BPlusTree* tree = index->inode->Tree();
		if (tree == NULL)
			return B_ERROR;

		status_t status = B_OK;

		if (!strcmp(index->name, "name")) {
			if (inode->InNameIndex()) {
				char name[B_FILE_NAME_LENGTH];
				if (inode->GetName(name, B_FILE_NAME_LENGTH) != B_OK)
					return B_ERROR;

				status = tree->Insert(transaction, name, inode->ID());
			}
		} else if (!strcmp(index->name, "last_modified")) {
			if (inode->InLastModifiedIndex()) {
				status = tree->Insert(transaction, inode->OldLastModified(),
					inode->ID());
			}
		} else if (!strcmp(index->name, "size")) {
			if (inode->InSizeIndex())
				status = tree->Insert(transaction, inode->Size(), inode->ID());
		} else {
			uint8 key[MAX_INDEX_KEY_LENGTH];
			size_t keyLength = sizeof(key);
			// A value too short for this index is not indexed (see
			// BPlusTree::IsValidKeyLength())
			if (inode->ReadAttribute(index->name, B_ANY_TYPE, 0, key,
					&keyLength) == B_OK
				&& tree->IsValidKeyLength(keyLength)) {
				status = tree->Insert(transaction, key, keyLength, inode->ID());
			}
		}

		if (status != B_OK)
			return status;
	}

	return transaction.Done();
}
