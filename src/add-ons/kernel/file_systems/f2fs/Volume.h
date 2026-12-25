/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VOLUME_H
#define VOLUME_H


#include "f2fs.h"
#include "NodeTable.h"
#include "Segments.h"


class DeviceOpener;


/*!	A mounted volume.

	F2FS never overwrites what the last checkpoint uses: changed blocks go to
	free ones, and a new checkpoint makes them valid all at once. After a crash
	the volume is therefore as the last checkpoint left it. The driver keeps
	that up by only writing in place to blocks it allocated since then, see
	Segments::IsFresh().

	Locking: Lock() protects all metadata, and is write locked by Transaction.
	Never call the file cache or get/put a vnode with it, as these can wait for
	a page or a vnode whose owner is waiting for the lock. An inode's
	WriteLock() comes before it.
*/
class Volume {
public:
								Volume(fs_volume* volume);
								~Volume();

	static	status_t			Identify(int fd, f2fs_super_block* superBlock);
	static	void				GetName(const f2fs_super_block& superBlock,
									char* buffer, size_t size);

			status_t			Mount(const char* device, uint32 flags);
			status_t			Unmount();

			dev_t				ID() const { return fFSVolume->id; }
			fs_volume*			FSVolume() const { return fFSVolume; }
			ino_t				RootID() const
									{ return LE32(fSuperBlock.root_ino); }
			int					Device() const { return fDevice; }
			void*				BlockCache() const { return fBlockCache; }
			int32				CacheTransaction() const
									{ return fCacheTransaction; }
			const f2fs_super_block& SuperBlock() const { return fSuperBlock; }
			bool				HasFeature(uint32 feature) const
									{ return (LE32(fSuperBlock.features)
										& feature) != 0; }
			bool				IsReadOnly() const { return fReadOnly; }

			rw_lock*			Lock() { return &fLock; }
			Segments&			GetSegments() { return fSegments; }
			NodeTable&			Nodes() { return fNodes; }

			bool				IsMainBlock(uint32 block) const;

			uint64				CountBlocks() const { return fUserBlocks; }
			uint64				CountFreeBlocks() const
									{ return fUserBlocks - min_c(fUserBlocks,
										fValidBlocks); }
			uint32				CountInodes() const { return fValidInodes; }

			// these need the write lock
			void				AddBlocks(int32 count)
									{ fValidBlocks += count; }
			void				AddNodes(int32 count)
									{ fValidNodes += count;
										fValidBlocks += count; }
			void				AddInodes(int32 count)
									{ fValidInodes += count; }
			status_t			AddOrphan(ino_t id);
			void				RemoveOrphan(ino_t id);
			status_t			Checkpoint();
			uint64				Version() const { return fVersion; }
									// of the last checkpoint on the disk
			void				Fail(status_t status);

			// Data that is being transferred outside of the lock. A checkpoint
			// waits for it, and so must everything that reads a block of a file
			// from the disk to change it.
			void				StartIO() { rw_lock_read_lock(&fIOLock); }
			void				EndIO() { rw_lock_read_unlock(&fIOLock); }
			status_t			WaitForIO();

private:
	friend class Transaction;

			status_t			_ReadCheckpoint();
			status_t			_ReadCheckpointPack(uint32 start,
									uint8* buffer);
			status_t			_ReadSummaries(f2fs_summary_block* summaries,
									bool nodes);
			bool				_HasFsyncedNodes();
			status_t			_DeleteOrphans();
			status_t			_Reserve(uint32 nodes, uint32 data,
									bool urgent);
			status_t			_WriteBlocks(uint32 block, const void* buffer,
									uint32 count);
	static	status_t			_CommitThread(void* data);

private:
			fs_volume*			fFSVolume;
			DeviceOpener*		fOpener;
			int					fDevice;
			void*				fBlockCache;
			int32				fCacheTransaction;
									// all blocks changed since the last
									// checkpoint
			f2fs_super_block	fSuperBlock;
			uint8*				fCheckpoint;
									// the checkpoint block and its payload
			uint32				fCheckpointStart;
			uint64				fVersion;
			bool				fReadOnly;
			bool				fFailed;

			rw_lock				fLock;
			rw_lock				fIOLock;

			Segments			fSegments;
			NodeTable			fNodes;

			uint64				fUserBlocks;
			uint64				fValidBlocks;
			uint32				fValidNodes;
			uint32				fValidInodes;
			uint32*				fOrphans;
			uint32				fOrphanCount;
			bool				fDirty;

			bigtime_t			fMountTime;
			uint64				fElapsedTime;

			sem_id				fCommitSem;
			thread_id			fCommitThread;
};


/*!	Write locks the volume for a change of its metadata.

	Between Start() and Done() nothing may fail: if the object goes away before
	Done(), the change is half made. The volume then stops writing, and what is
	on the disk stays at the last checkpoint. So look for expected errors before
	the first change, and call Cancel() for these.
*/
class Transaction {
public:
								Transaction(Volume* volume);
								~Transaction();

			// how many nodes and data blocks may need a new block
			status_t			Start(uint32 nodes, uint32 data = 0,
									bool urgent = false);
			void				Done() { fStarted = false; }
			status_t			Cancel(status_t status)
									{ fStarted = false; return status; }

private:
			Volume*				fVolume;
			bool				fStarted;
};


#endif	// VOLUME_H
