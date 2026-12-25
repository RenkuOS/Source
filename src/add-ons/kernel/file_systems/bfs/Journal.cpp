/*
 * Copyright 2001-2026, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2026, R5 Operating System Contributors.
 * This file may be used under the terms of the MIT License.
 */


//! Transaction and logging


#include <StackOrHeapArray.h>

#include "Journal.h"

#include "Debug.h"
#include "Inode.h"


static const uint32 kMinLogSize = 10;
	// Journal::fMaxTransactionSize would wrap around below that


struct run_array {
	int32		count;
	int32		max_runs;
	block_run	runs[0];

	void Init(int32 blockSize);
	void Insert(block_run& run);

	int32 CountRuns() const { return BFS_ENDIAN_TO_HOST_INT32(count); }
	int32 MaxRuns() const { return BFS_ENDIAN_TO_HOST_INT32(max_runs) - 1; }
		// that -1 accounts for an off-by-one error in Be's BFS implementation
	const block_run& RunAt(int32 i) const { return runs[i]; }

	static int32 MaxRuns(int32 blockSize);

private:
	static int _Compare(block_run& a, block_run& b);
	int32 _FindInsertionIndex(block_run& run);
};

class RunArrays {
public:
							RunArrays(Journal* journal);
							~RunArrays();

			status_t		Insert(off_t blockNumber, const void* data);

			run_array*		ArrayAt(int32 i) { return fArrays.Array()[i]; }
			const void**	DataAt(int32 i) { return fData.Array()[i]; }
				// the contents to log for each run of the array
			int32			CountArrays() const { return fArrays.CountItems(); }

			uint32			CountBlocks() const { return fBlockCount; }
			uint32			LogEntryLength() const
								{ return CountBlocks() + CountArrays(); }

			int32			MaxArrayLength();

private:
			status_t		_AddArray();
			bool			_ContainsRun(block_run& run);
			bool			_AddRun(block_run& run);

			Journal*		fJournal;
			uint32			fBlockCount;
			Stack<run_array*> fArrays;
			Stack<const void**> fData;
			run_array*		fLastArray;
};

class LogEntry : public DoublyLinkedListLinkImpl<LogEntry> {
public:
							LogEntry(Journal* journal, uint32 logStart,
								uint32 length);
							~LogEntry();

			uint32			Start() const { return fStart; }
			uint32			Length() const { return fLength; }

			void			SetSequence(uint32 sequence)
								{ fSequence = sequence; }
			uint32			Sequence() const { return fSequence; }

			// states, changed under the journal's fEntriesLock
			enum {
				kInLog,
					// the blocks are not all written back in place yet
				kWritten,
					// they are, but may still be in the drive's cache
				kFlushing
					// a drive cache flush that covers them has started
			};
			int32			State() const { return fState; }
			void			SetState(int32 state) { fState = state; }

#ifdef BFS_DEBUGGER_COMMANDS
			void			SetTransactionID(int32 id) { fTransactionID = id; }
			int32			TransactionID() const { return fTransactionID; }
#endif

			Journal*		GetJournal() { return fJournal; }

private:
			Journal*		fJournal;
			uint32			fStart;
			uint32			fLength;
			uint32			fSequence;
			int32			fState;
#ifdef BFS_DEBUGGER_COMMANDS
			int32			fTransactionID;
#endif
};


#if BFS_TRACING && !defined(FS_SHELL) && !defined(_BOOT_MODE)
namespace BFSJournalTracing {

class LogEntry : public AbstractTraceEntry {
public:
	LogEntry(::LogEntry* entry, off_t logPosition, bool started)
		:
		fEntry(entry),
#ifdef BFS_DEBUGGER_COMMANDS
		fTransactionID(entry->TransactionID()),
#endif
		fStart(entry->Start()),
		fLength(entry->Length()),
		fLogPosition(logPosition),
		fStarted(started)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
#ifdef BFS_DEBUGGER_COMMANDS
		out.Print("bfs:j:%s entry %p id %ld, start %lu, length %lu, log %s "
			"%lu\n", fStarted ? "Started" : "Written", fEntry,
			fTransactionID, fStart, fLength,
			fStarted ? "end" : "start", fLogPosition);
#else
		out.Print("bfs:j:%s entry %p start %lu, length %lu, log %s %lu\n",
			fStarted ? "Started" : "Written", fEntry, fStart, fLength,
			fStarted ? "end" : "start", fLogPosition);
#endif
	}

private:
	::LogEntry*	fEntry;
#ifdef BFS_DEBUGGER_COMMANDS
	int32		fTransactionID;
#endif
	uint32		fStart;
	uint32		fLength;
	uint32		fLogPosition;
	bool		fStarted;
};

}	// namespace BFSJournalTracing

#	define T(x) new(std::nothrow) BFSJournalTracing::x;
#else
#	define T(x) ;
#endif


//	#pragma mark -


static void
add_to_iovec(iovec* vecs, int32& index, int32 max, const void* address,
	size_t size)
{
	if (index > 0 && (addr_t)vecs[index - 1].iov_base
			+ vecs[index - 1].iov_len == (addr_t)address) {
		// the iovec can be combined with the previous one
		vecs[index - 1].iov_len += size;
		return;
	}

	if (index == max)
		panic("no more space for iovecs!");

	// we need to start a new iovec
	vecs[index].iov_base = const_cast<void*>(address);
	vecs[index].iov_len = size;
	index++;
}


//	#pragma mark - LogEntry


LogEntry::LogEntry(Journal* journal, uint32 start, uint32 length)
	:
	fJournal(journal),
	fStart(start),
	fLength(length),
	fSequence(0),
	fState(kInLog)
{
}


LogEntry::~LogEntry()
{
}


//	#pragma mark - run_array


/*!	The run_array's size equals the block size of the BFS volume, so we
	cannot use a (non-overridden) new.
	This makes a freshly allocated run_array ready to run.
*/
void
run_array::Init(int32 blockSize)
{
	memset(this, 0, blockSize);
	count = 0;
	max_runs = HOST_ENDIAN_TO_BFS_INT32(MaxRuns(blockSize));
}


/*!	Inserts the block_run into the array. You will have to make sure the
	array is large enough to contain the entry before calling this function.
*/
void
run_array::Insert(block_run& run)
{
	int32 index = _FindInsertionIndex(run);
	if (index == -1) {
		// add to the end
		runs[CountRuns()] = run;
	} else {
		// insert at index
		memmove(&runs[index + 1], &runs[index],
			(CountRuns() - index) * sizeof(off_t));
		runs[index] = run;
	}

	count = HOST_ENDIAN_TO_BFS_INT32(CountRuns() + 1);
}


/*static*/ int32
run_array::MaxRuns(int32 blockSize)
{
	// For whatever reason, BFS restricts the maximum array size
	uint32 maxCount = (blockSize - sizeof(run_array)) / sizeof(block_run);
	if (maxCount < 128)
		return maxCount;

	return 127;
}


/*static*/ int
run_array::_Compare(block_run& a, block_run& b)
{
	int cmp = a.AllocationGroup() - b.AllocationGroup();
	if (cmp == 0)
		return a.Start() - b.Start();

	return cmp;
}


int32
run_array::_FindInsertionIndex(block_run& run)
{
	int32 min = 0, max = CountRuns() - 1;
	int32 i = 0;
	if (max >= 8) {
		while (min <= max) {
			i = (min + max) / 2;

			int cmp = _Compare(runs[i], run);
			if (cmp < 0)
				min = i + 1;
			else if (cmp > 0)
				max = i - 1;
			else
				return -1;
		}

		if (_Compare(runs[i], run) < 0)
			i++;
	} else {
		for (; i <= max; i++) {
			if (_Compare(runs[i], run) > 0)
				break;
		}
		if (i == count)
			return -1;
	}

	return i;
}


//	#pragma mark - RunArrays


RunArrays::RunArrays(Journal* journal)
	:
	fJournal(journal),
	fBlockCount(0),
	fArrays(),
	fLastArray(NULL)
{
}


RunArrays::~RunArrays()
{
	run_array* array;
	while (fArrays.Pop(&array))
		free(array);

	const void** data;
	while (fData.Pop(&data))
		free(data);
}


bool
RunArrays::_ContainsRun(block_run& run)
{
	for (int32 i = 0; i < CountArrays(); i++) {
		run_array* array = ArrayAt(i);

		for (int32 j = 0; j < array->CountRuns(); j++) {
			block_run& arrayRun = array->runs[j];
			if (run.AllocationGroup() != arrayRun.AllocationGroup())
				continue;

			if (run.Start() >= arrayRun.Start()
				&& run.Start() + run.Length()
					<= arrayRun.Start() + arrayRun.Length())
				return true;
		}
	}

	return false;
}


/*!	Adds the specified block_run into the array.
	Note: it doesn't support overlapping - it must only be used
	with block_runs of length 1!
*/
bool
RunArrays::_AddRun(block_run& run)
{
	ASSERT(run.length == 1);

	// Be's BFS log replay routine can only deal with block_runs of size 1
	// A pity, isn't it? Too sad we have to be compatible.

	if (fLastArray == NULL || fLastArray->CountRuns() == fLastArray->MaxRuns())
		return false;

	fLastArray->Insert(run);
	fBlockCount++;
	return true;
}


status_t
RunArrays::_AddArray()
{
	int32 blockSize = fJournal->GetVolume()->BlockSize();

	run_array* array = (run_array*)malloc(blockSize);
	if (array == NULL)
		return B_NO_MEMORY;

	const void** data = (const void**)malloc(
		run_array::MaxRuns(blockSize) * sizeof(void*));
	if (data == NULL || fData.Push(data) != B_OK) {
		free(data);
		free(array);
		return B_NO_MEMORY;
	}

	if (fArrays.Push(array) != B_OK) {
		fData.Pop(&data);
		free(data);
		free(array);
		return B_NO_MEMORY;
	}

	array->Init(blockSize);
	fLastArray = array;
	return B_OK;
}


/*!	Adds a block to the log entry. \a data is what the log gets for it, and must
	stay valid as long as this object is used.
*/
status_t
RunArrays::Insert(off_t blockNumber, const void* data)
{
	Volume* volume = fJournal->GetVolume();
	block_run run = volume->ToBlockRun(blockNumber);

	if (fLastArray != NULL) {
		// check if the block is already in the array
		if (_ContainsRun(run))
			return B_OK;
	}

	// insert block into array

	if (!_AddRun(run)) {
		// array is full
		if (_AddArray() != B_OK || !_AddRun(run))
			return B_NO_MEMORY;
	}

	// The runs of an array are sorted, and their data is in the same order
	int32 index = 0;
	while (fLastArray->RunAt(index) != run) {
		index++;
		ASSERT(index < fLastArray->CountRuns());
	}

	const void** lastData = DataAt(CountArrays() - 1);
	memmove(&lastData[index + 1], &lastData[index],
		(fLastArray->CountRuns() - 1 - index) * sizeof(void*));
	lastData[index] = data;

	return B_OK;
}


int32
RunArrays::MaxArrayLength()
{
	int32 max = 0;
	for (int32 i = 0; i < CountArrays(); i++) {
		if (ArrayAt(i)->CountRuns() > max)
			max = ArrayAt(i)->CountRuns();
	}

	return max;
}


//	#pragma mark - Journal


Journal::Journal(Volume* volume)
	:
	fVolume(volume),
	fOwner(NULL),
	fLogSize(volume->Log().Length()),
	fMaxTransactionSize(fLogSize / 2 - 5),
	fUsed(0),
	fUnwrittenTransactions(0),
	fHasSubtransaction(false),
	fSeparateSubTransactions(false),
	fFailed(false),
	fPendingFreesAtStart(0),
	fPendingFreesAtBatchStart(0),
	fNextSequence(1),
	fRetiredPending(1),
	fRetiredBelow(1),
	fRetireRequested(0),
	fFlushRequested(0)
{
	_WrapLogPositions();

	recursive_lock_init(&fLock, "bfs journal");
	mutex_init(&fEntriesLock, "bfs journal entries");
	mutex_init(&fRetireLock, "bfs journal retire");

	fLogFlusherSem = create_sem(0, "bfs log flusher");
	fLogFlusher = spawn_kernel_thread(&Journal::_LogFlusher, "bfs log flusher",
		B_NORMAL_PRIORITY, this);
	if (fLogFlusher > 0)
		resume_thread(fLogFlusher);
}


/*!	Uninit() must have been called, and the block cache must be gone: it
	calls _TransactionWritten() for the entries that are still in the log.
*/
Journal::~Journal()
{
	while (LogEntry* entry = fEntries.RemoveHead())
		delete entry;

	recursive_lock_destroy(&fLock);
	mutex_destroy(&fEntriesLock);
	mutex_destroy(&fRetireLock);
}


/*!	Stops the log flusher, and writes back the log and all blocks. If that
	fails, log entries remain that the block cache may still write back, and
	notify the journal about, until it is deleted.
*/
void
Journal::Uninit()
{
	// Stop the log flusher first; the last flush retires the remaining log
	// entries itself.
	sem_id logFlusher = fLogFlusherSem;
	fLogFlusherSem = -1;
	delete_sem(logFlusher);
	wait_for_thread(fLogFlusher, NULL);

	FlushLogAndBlocks();
	if (fUnwrittenTransactions != 0) {
		// Only a part of it may have fit into the log
		FlushLogAndBlocks();
	}

	if (fUnwrittenTransactions != 0) {
		// The last transaction could not be written, for example because a
		// block could not be read, or the log is too small for it. The block
		// cache must not be deleted while it is open.
		FATAL(("dropping a transaction that could not be written!\n"));
		AbortUnwrittenChanges();

		// This retires the log entries that are written back now
		FlushLogAndBlocks();
	}
}


status_t
Journal::InitCheck()
{
	return B_OK;
}


/*!	\brief Does a very basic consistency check of the run array.
	It will check the maximum run count as well as if all of the runs fall
	within a the volume.
*/
status_t
Journal::_CheckRunArray(const run_array* array)
{
	int32 maxRuns = run_array::MaxRuns(fVolume->BlockSize()) - 1;
		// the -1 works around an off-by-one bug in Be's BFS implementation,
		// same as in run_array::MaxRuns()
	if (array->MaxRuns() != maxRuns
		|| array->CountRuns() > maxRuns
		|| array->CountRuns() <= 0) {
		dprintf("run count: %d, array max: %d, max runs: %d\n",
			(int)array->CountRuns(), (int)array->MaxRuns(), (int)maxRuns);
		FATAL(("Log entry has broken header!\n"));
		return B_ERROR;
	}

	for (int32 i = 0; i < array->CountRuns(); i++) {
		if (fVolume->ValidateBlockRun(array->RunAt(i)) != B_OK)
			return B_ERROR;
	}

	PRINT(("Log entry has %" B_PRId32 " entries\n", array->CountRuns()));
	return B_OK;
}


/*!	Replays an entry in the log.
	\a _start points to the entry in the log, and will be bumped to the next
	one if replaying succeeded.
*/
status_t
Journal::_ReplayRunArray(int32* _start)
{
	PRINT(("ReplayRunArray(start = %" B_PRId32 ")\n", *_start));

	off_t logOffset = fVolume->ToBlock(fVolume->Log());
	off_t firstBlockNumber = *_start % fLogSize;

	CachedBlock cachedArray(fVolume);

	status_t status = cachedArray.SetTo(logOffset + firstBlockNumber);
	if (status != B_OK)
		return status;

	const run_array* array = (const run_array*)cachedArray.Block();
	if (_CheckRunArray(array) < B_OK)
		return B_BAD_DATA;

	// First pass: check integrity of the blocks in the run array

	CachedBlock cached(fVolume);

	firstBlockNumber = (firstBlockNumber + 1) % fLogSize;
	off_t blockNumber = firstBlockNumber;
	int32 blockSize = fVolume->BlockSize();

	for (int32 index = 0; index < array->CountRuns(); index++) {
		const block_run& run = array->RunAt(index);

		off_t offset = fVolume->ToOffset(run);
		for (int32 i = 0; i < run.Length(); i++) {
			status = cached.SetTo(logOffset + blockNumber);
			if (status != B_OK)
				RETURN_ERROR(status);

			// TODO: eventually check other well known offsets, like the
			// root and index dirs
			if (offset == 0) {
				// This log entry writes over the superblock - check if
				// it's valid!
				if (Volume::CheckSuperBlock(cached.Block()) != B_OK) {
					FATAL(("Log contains invalid superblock!\n"));
					RETURN_ERROR(B_BAD_DATA);
				}
			}

			blockNumber = (blockNumber + 1) % fLogSize;
			offset += blockSize;
		}
	}

	// Second pass: write back its blocks

	blockNumber = firstBlockNumber;
	int32 count = 1;

	for (int32 index = 0; index < array->CountRuns(); index++) {
		const block_run& run = array->RunAt(index);
		INFORM(("replay block run %u:%u:%u in log at %" B_PRIdOFF "!\n",
			(int)run.AllocationGroup(), run.Start(), run.Length(), blockNumber));

		off_t offset = fVolume->ToOffset(run);
		for (int32 i = 0; i < run.Length(); i++) {
			status = cached.SetTo(logOffset + blockNumber);
			if (status != B_OK)
				RETURN_ERROR(status);

			ssize_t written = write_pos(fVolume->Device(), offset,
				cached.Block(), blockSize);
			if (written != blockSize)
				RETURN_ERROR(B_IO_ERROR);

			blockNumber = (blockNumber + 1) % fLogSize;
			offset += blockSize;
			count++;
		}
	}

	*_start += count;
	return B_OK;
}


/*!	Replays all log entries - this will put the disk into a
	consistent and clean state, if it was not correctly unmounted
	before.
	This method is called by Journal::InitCheck() if the log start
	and end pointer don't match.
*/
status_t
Journal::ReplayLog()
{
	// TODO: this logic won't work whenever the size of the pending transaction
	//	equals the size of the log (happens with the original BFS only)
	// Older versions could store a log end equal to the log size (when an
	// entry ended exactly at the end of the log), so compare positions
	// modulo the log size.
	if (fLogSize < kMinLogSize) {
		// Only a damaged or crafted disk has such a small log. Changes would
		// seem to succeed, but may not fit into it, and get lost when
		// unmounting. Volume::Mount() then mounts the volume read-only.
		FATAL(("log of %" B_PRIu32 " blocks is too small!\n", fLogSize));
		return B_BAD_DATA;
	}
	int32 logEnd = fVolume->LogEnd() % fLogSize;
	if ((int32)(fVolume->LogStart() % fLogSize) == logEnd)
		return B_OK;

	INFORM(("Replay log, disk was not correctly unmounted...\n"));

	if (fVolume->SuperBlock().flags != SUPER_BLOCK_DISK_DIRTY) {
		INFORM(("log_start and log_end differ, but disk is marked clean - "
			"trying to replay log...\n"));
	}

	if (fVolume->IsReadOnly())
		return B_READ_ONLY_DEVICE;

	int32 start = fVolume->LogStart() % fLogSize;
	int32 lastStart = -1;
	while (true) {
		// stop if the log is completely flushed
		if (start == logEnd)
			break;

		if (start == lastStart) {
			// strange, flushing the log hasn't changed the log_start pointer
			return B_ERROR;
		}
		lastStart = start;

		status_t status = _ReplayRunArray(&start);
		if (status != B_OK) {
			FATAL(("replaying log entry from %d failed: %s\n", (int)start,
				strerror(status)));
			return B_ERROR;
		}
		start = start % fLogSize;
	}

	PRINT(("replaying worked fine!\n"));

	// The replayed blocks must be on disk before the log is marked as empty,
	// or a crash could lose them without another replay. If that call fails,
	// we can't do anything about it anyway.
	ioctl(fVolume->Device(), B_FLUSH_DRIVE_CACHE);

	fVolume->SuperBlock().log_start = HOST_ENDIAN_TO_BFS_INT64(logEnd);
	fVolume->SuperBlock().log_end = HOST_ENDIAN_TO_BFS_INT64(logEnd);
	fVolume->LogStart() = logEnd;
	fVolume->LogEnd() = logEnd;
	fVolume->SuperBlock().flags = HOST_ENDIAN_TO_BFS_INT32(
		SUPER_BLOCK_DISK_CLEAN);

	return fVolume->WriteSuperBlock();
}


size_t
Journal::CurrentTransactionSize() const
{
	if (_HasSubTransaction()) {
		return cache_blocks_in_sub_transaction(fVolume->BlockCache(),
			fTransactionID);
	}

	return cache_blocks_in_main_transaction(fVolume->BlockCache(),
		fTransactionID);
}


bool
Journal::CurrentTransactionTooLarge() const
{
	return CurrentTransactionSize() >= fLogSize;
}


/*!	This is a callback function that is called by the cache, whenever
	all blocks of a transaction have been flushed to disk.
	It runs in the block cache's notifier thread, with the cache's global
	lock held, so it must not wait for anything that could need the block
	cache: the drive cache flush that has to come before the log start can
	move past the entry may be an fsync() of an image file on another BFS
	volume, which waits for that volume's journal. So it only marks the entry
	written, and leaves the rest to _RetireWrittenEntries().
*/
/*static*/ void
Journal::_TransactionWritten(int32 transactionID, int32 event, void* _logEntry)
{
	LogEntry* logEntry = (LogEntry*)_logEntry;

	PRINT(("Log entry %p has been finished, transaction ID = %" B_PRId32 "\n",
		logEntry, transactionID));

	Journal* journal = logEntry->GetJournal();

	mutex_lock(&journal->fEntriesLock);
	logEntry->SetState(LogEntry::kWritten);
	mutex_unlock(&journal->fEntriesLock);

	atomic_set(&journal->fRetireRequested, 1);
	release_sem_etc(journal->fLogFlusherSem, 1, B_DO_NOT_RESCHEDULE);
}


/*!	Frees the log entries whose blocks have all been written back in place,
	and moves the log start past them, if possible. Note, the transactions
	may not be completed in the order they were written.
	The blocks may still sit in the drive's cache. They must be on disk
	before the log start moves past the entry, or a crash could leave a
	transaction that is neither replayed nor complete on disk; so the drive's
	cache is flushed first, and only the entries marked written before the
	flush are freed. The flush also brings the log start written last time
	to the disk, so the entries it retired can no longer be replayed.
	Must not be called from the block cache's notifier thread, nor with the
	journal's fEntriesLock held.
*/
void
Journal::_RetireWrittenEntries()
{
	MutexLocker retireLocker(fRetireLock);

	mutex_lock(&fEntriesLock);
	bool found = false;
	LogEntryList::Iterator iterator = fEntries.GetIterator();
	while (LogEntry* entry = iterator.Next()) {
		if (entry->State() == LogEntry::kWritten) {
			entry->SetState(LogEntry::kFlushing);
			found = true;
		}
	}
	uint32 flushedRetired = fRetiredPending;
	mutex_unlock(&fEntriesLock);

	if (!found)
		return;

	ioctl(fVolume->Device(), B_FLUSH_DRIVE_CACHE);
	atomic_set(&fRetiredBelow, (int32)flushedRetired);

	// Set log_start pointer if possible...

	disk_super_block& superBlock = fVolume->SuperBlock();
	LogEntryList retired;
	bool update = false;
	uint32 retiredBelow = 0;

	mutex_lock(&fEntriesLock);

	iterator = fEntries.GetIterator();
	while (LogEntry* entry = iterator.Next()) {
		if (entry->State() != LogEntry::kFlushing)
			continue;

		if (entry == fEntries.First()) {
			LogEntry* next = fEntries.GetNext(entry);
			if (next != NULL) {
				superBlock.log_start = HOST_ENDIAN_TO_BFS_INT64(next->Start()
					% fLogSize);
				retiredBelow = next->Sequence();
			} else {
				superBlock.log_start = HOST_ENDIAN_TO_BFS_INT64(
					fVolume->LogEnd());
				retiredBelow = fNextSequence;
			}

			update = true;
		}

		T(LogEntry(entry, superBlock.LogStart(), false));

		fUsed -= entry->Length();
		iterator.Remove();
		retired.Add(entry);
	}

	// update the superblock, and change the disk's state, if necessary
	// (still under fEntriesLock, so that this cannot interleave with
	// _WriteTransactionToLog() publishing a new entry)

	if (update) {
		if (superBlock.log_start == superBlock.log_end)
			superBlock.flags = HOST_ENDIAN_TO_BFS_INT32(SUPER_BLOCK_DISK_CLEAN);

		status_t status = fVolume->WriteSuperBlock();
		if (status != B_OK) {
			FATAL(("_RetireWrittenEntries: could not write back superblock: "
				"%s\n", strerror(status)));
		} else
			fRetiredPending = retiredBelow;

		fVolume->LogStart() = superBlock.LogStart();
	}
	mutex_unlock(&fEntriesLock);

	while (LogEntry* entry = retired.RemoveHead())
		delete entry;
}


/*!	Listens to TRANSACTION_IDLE events, and flushes the log when that happens */
/*static*/ void
Journal::_TransactionIdle(int32 transactionID, int32 event, void* _journal)
{
	// The current transaction seems to be idle - flush it. (We can't do this
	// in this thread, as flushing the log can produce new transaction events.)
	Journal* journal = (Journal*)_journal;
	atomic_set(&journal->fFlushRequested, 1);
	release_sem(journal->fLogFlusherSem);
}


/*static*/ status_t
Journal::_LogFlusher(void* _journal)
{
	Journal* journal = (Journal*)_journal;
	while (journal->fLogFlusherSem >= 0) {
		if (acquire_sem(journal->fLogFlusherSem) != B_OK)
			continue;

		if (atomic_get_and_set(&journal->fRetireRequested, 0) != 0)
			journal->_RetireWrittenEntries();
		if (atomic_get_and_set(&journal->fFlushRequested, 0) != 0)
			journal->_FlushLog(false, false);
	}
	return B_OK;
}


/*!	Writes the blocks that are part of current transaction into the log,
	and ends the current transaction.
	If the current transaction is too large to fit into the log, it will
	try to detach an existing sub-transaction.
	When not all the blocks freed so far fit into the entry, it writes more
	entries for them, one after the other.
*/
status_t
Journal::_WriteTransactionToLog(bool* _flushed)
{
	bool moreFrees;
	status_t status = _WriteLogEntry(_flushed, &moreFrees);

	while (moreFrees) {
		int32 id = cache_start_transaction(fVolume->BlockCache());
		if (id < B_OK)
			break;

		fTransactionID = id;
		fUnwrittenTransactions = 1;
		// The changes that freed the remaining runs are in the log
		// already: if this entry fails, the runs it did not get to
		// stay pending. The ones it applied are lost until the next
		// checkfs then, as after any failed log write: they are
		// taken off the list before the write.
		fPendingFreesAtStart = fVolume->Allocator().CountPendingFrees();
		fPendingFreesAtBatchStart = fPendingFreesAtStart;
		if (_WriteLogEntry(NULL, &moreFrees) != B_OK
			&& fUnwrittenTransactions != 0) {
			// Only this entry failed: abort it here, as the caller's
			// changes are in the log already, and must not be
			// reverted. Not TransactionAborted(): the allocation
			// state it restores is from before the first entry.
			// The abort marks the runs applied in this entry used
			// again (see above).
			_TransactionDone(false);
			break;
		}
		// An entry that ended may leave more freed blocks for another one
	}

	return status;
}


/*!	Writes one log entry for _WriteTransactionToLog(). \a _moreFrees is set
	when the entry ended the transaction, and there are freed blocks left
	that did not fit into it.
*/
status_t
Journal::_WriteLogEntry(bool* _flushed, bool* _moreFrees)
{
	*_moreFrees = false;

	// TODO: in case of a failure, we need a backup plan like writing all
	//	changed blocks back to disk immediately (hello disk corruption!)

	if (fFailed)
		return B_READ_ONLY_DEVICE;

	bool detached = false;

	if (_TransactionSize() >= fLogSize) {
		// The current transaction won't fit into the log anymore (an entry
		// must leave at least one block free, see below), try to
		// detach the current sub-transaction
		if (_HasSubTransaction() && cache_blocks_in_main_transaction(
				fVolume->BlockCache(), fTransactionID) < (int32)fLogSize - 1) {
			detached = true;
		} else {
			// We created a transaction larger than one we can write back to
			// disk - the only option we have (besides risking disk corruption
			// by writing it back anyway), is to let it fail.
			dprintf("transaction too large (%d blocks, log size %d)!\n",
				(int)_TransactionSize(), (int)fLogSize);
			return B_BUFFER_OVERFLOW;
		}
	}

	fHasSubtransaction = false;

	bool moreFrees = false;
	if (!detached) {
		// Mark the blocks freed by this transaction free in the bitmap now,
		// so that they become usable only once the transaction is in the
		// log (see BlockAllocator::Free()). If the current sub-transaction
		// is detached, the runs freed in it would end up in the new
		// transaction, so they are all kept for the next write then.
		Transaction transaction;
		transaction.fJournal = this;
		status_t freeStatus
			= fVolume->Allocator().ApplyPendingFrees(transaction, true);
		transaction.fJournal = NULL;
		moreFrees = freeStatus == B_OK
			&& fVolume->Allocator().HasUnappliedFrees();
		if (freeStatus != B_OK) {
			FATAL(("could not free blocks: %s\n", strerror(freeStatus)));
				// they stay allocated until the next write; nothing is lost
		}
	}
	// From now on, the blocks allocated so far have an owner in the state
	// the log describes, and must not be reused right away when freed.
	// (Forgetting them also for a detached sub-transaction only delays
	// their reuse.)
	fVolume->Allocator().ForgetBatchAllocations();
	_KeepAppliedFrees();

	int32 blockShift = fVolume->BlockShift();
	off_t logOffset = fVolume->ToBlock(fVolume->Log()) << blockShift;
	off_t logStart = fVolume->LogEnd() % fLogSize;
	off_t logPosition = logStart;
	status_t status;

	// create run_array structures for all changed blocks

	RunArrays runArrays(this);

	// The contents come from the transaction and not from block_cache_get(),
	// which returns the newest ones. When the sub-transaction is detached,
	// those include its changes, which belong to the next entry.
	// The blocks stay in the cache as long as the transaction is open, and
	// nobody else changes them while the journal is locked.
	off_t blockNumber;
	void* data;
	long cookie = 0;
	while (cache_next_block_in_transaction(fVolume->BlockCache(),
			fTransactionID, detached, &cookie, &blockNumber, &data,
			NULL) == B_OK) {
		status = runArrays.Insert(blockNumber, data);
		if (status < B_OK) {
			FATAL(("filling log entry failed!"));
			return status;
		}
	}

	if (runArrays.CountBlocks() == 0) {
		// nothing has changed during this transaction
		if (detached) {
			int32 id = cache_detach_sub_transaction(fVolume->BlockCache(),
				fTransactionID, NULL, NULL);
			if (id < B_OK)
				return _Fail(id);
			fTransactionID = id;
			fUnwrittenTransactions = 1;
			fPendingFreesAtBatchStart = fPendingFreesAtStart;
		} else {
			status = cache_end_transaction(fVolume->BlockCache(),
				fTransactionID, NULL, NULL);
			if (status != B_OK)
				return _Fail(status);
			fUnwrittenTransactions = 0;
		}
		return B_OK;
	}

	// If necessary, flush the log, so that we have enough space for this
	// transaction. The entry must not fill the log completely: the log end
	// would then equal the log start, which means "empty", so a crash would
	// replay nothing, and later entries would overwrite pending ones.
	if (runArrays.LogEntryLength() >= FreeLogBlocks()) {
		cache_sync_transaction(fVolume->BlockCache(), fTransactionID);
		_RetireWrittenEntries();
		if (runArrays.LogEntryLength() >= FreeLogBlocks()) {
			panic("no space in log after sync (%ld for %ld blocks)!",
				(long)FreeLogBlocks(), (long)runArrays.LogEntryLength());
		}
	}

	// Write log entries to disk

	int32 maxVecs = runArrays.MaxArrayLength() + 1;
		// one extra for the index block

	status_t logStatus = B_OK;
	BStackOrHeapArray<iovec, 8> vecs(maxVecs);
	if (!vecs.IsValid()) {
		// TODO: write back log entries directly?
		return B_NO_MEMORY;
	}

	for (int32 k = 0; k < runArrays.CountArrays(); k++) {
		run_array* array = runArrays.ArrayAt(k);
		int32 index = 0, count = 1;
		int32 wrap = fLogSize - logStart;

		add_to_iovec(vecs, index, maxVecs, (void*)array, fVolume->BlockSize());

		// add block runs (they all have a length of 1, see _AddRun())

		for (int32 i = 0; i < array->CountRuns(); i++) {
			if (count >= wrap) {
				// We need to write back the first half of the entry
				// directly as the log wraps around
				if (writev_pos(fVolume->Device(), logOffset
						+ (logStart << blockShift), vecs, index) < 0) {
					FATAL(("could not write log area!\n"));
					logStatus = B_IO_ERROR;
				}

				logPosition = logStart + count;
				logStart = 0;
				wrap = fLogSize;
				count = 0;
				index = 0;
			}

			add_to_iovec(vecs, index, maxVecs, runArrays.DataAt(k)[i],
				fVolume->BlockSize());
			count++;
		}

		// write back the rest of the log entry
		if (count > 0) {
			logPosition = logStart + count;
			if (writev_pos(fVolume->Device(), logOffset
					+ (logStart << blockShift), vecs, index) < 0) {
				FATAL(("could not write log area: %s!\n", strerror(errno)));
				logStatus = B_IO_ERROR;
			}
		}

		logStart = logPosition % fLogSize;
	}

	// Without its log entry, the transaction must not reach the disk.
	if (logStatus != B_OK)
		return _Fail(logStatus);

	// An entry can end exactly at the end of the log; the next one, and so
	// the log end, then starts at the beginning of the log.
	logPosition %= fLogSize;

	LogEntry* logEntry = new(std::nothrow) LogEntry(this, fVolume->LogEnd(),
		runArrays.LogEntryLength());
	if (logEntry == NULL) {
		FATAL(("no memory to allocate log entries!"));
		return B_NO_MEMORY;
	}

#ifdef BFS_DEBUGGER_COMMANDS
	logEntry->SetTransactionID(fTransactionID);
#endif

	// The log entry must be on disk before the superblock points to it,
	// or a crash could leave a log end that covers garbage, which would then
	// be "replayed". If that call fails, we can't do anything about it anyway.
	ioctl(fVolume->Device(), B_FLUSH_DRIVE_CACHE);

	// Update the log end pointer in the superblock. Add the entry to the
	// list at the same time, under the lock _TransactionWritten() holds: it
	// moves the log start to the next listed entry, or to the log end if
	// there is none, so the entry must never be missing from the list once
	// the log end includes it, or the log start could skip over it.
	// Holding the lock also keeps the superblock writes from both places
	// from overlapping.

	mutex_lock(&fEntriesLock);
	fVolume->SuperBlock().flags = SUPER_BLOCK_DISK_DIRTY;
	fVolume->SuperBlock().log_end = HOST_ENDIAN_TO_BFS_INT64(logPosition);

	status = fVolume->WriteSuperBlock();
	if (status != B_OK) {
		// Nothing points to the entry; keep it that way, should the super
		// block still be written when an earlier entry is retired.
		fVolume->SuperBlock().log_end
			= HOST_ENDIAN_TO_BFS_INT64(fVolume->LogEnd());
		mutex_unlock(&fEntriesLock);
		delete logEntry;
		return _Fail(status);
	}

	logEntry->SetSequence(fNextSequence++);
	fEntries.Add(logEntry);
	fUsed += logEntry->Length();

	fVolume->LogEnd() = logPosition;
	T(LogEntry(logEntry, fVolume->LogEnd(), true));
	uint32 flushedRetired = fRetiredPending;
	mutex_unlock(&fEntriesLock);

	// The superblock must be on disk before any block of this transaction
	// is written back in place (that can start once it has ended).
	if (ioctl(fVolume->Device(), B_FLUSH_DRIVE_CACHE) == 0 && _flushed != NULL)
		*_flushed = true;
	atomic_set(&fRetiredBelow, (int32)flushedRetired);

	if (!detached) {
		// The blocks freed so far are in this entry or earlier ones; they
		// can be used for file data once it is retired (see
		// BlockAllocator::Free()).
		fVolume->Allocator().AssignBusyRuns(logEntry->Sequence());
	}

	// at this point, we can finally end the transaction - we're in
	// a guaranteed valid state

	if (detached) {
		int32 id = cache_detach_sub_transaction(fVolume->BlockCache(),
			fTransactionID, _TransactionWritten, logEntry);
		if (id < B_OK)
			status = id;
		else
			fTransactionID = id;
	} else {
		status = cache_end_transaction(fVolume->BlockCache(), fTransactionID,
			_TransactionWritten, logEntry);
	}
	if (status != B_OK) {
		// The transaction is still open, and _TransactionWritten() will
		// never be called for this entry.
		mutex_lock(&fEntriesLock);
		fEntries.Remove(logEntry);
		fUsed -= logEntry->Length();
		mutex_unlock(&fEntriesLock);
		delete logEntry;
		return _Fail(status);
	}

	if (detached) {
		fUnwrittenTransactions = 1;
		fPendingFreesAtBatchStart = fPendingFreesAtStart;
			// the detached sub-transaction is all that is not in the log

		if (_TransactionSize() >= fLogSize) {
			// If the transaction is too large after writing, there is no way to
			// recover, so let this transaction fail.
			dprintf("transaction too large (%d blocks, log size %d)!\n",
				(int)_TransactionSize(), (int)fLogSize);
			return B_BUFFER_OVERFLOW;
		}
	} else {
		fUnwrittenTransactions = 0;

		// Not all freed blocks fit into this entry: the caller writes
		// another one
		*_moreFrees = moreFrees;
	}

	return B_OK;
}


/*!	Called when a transaction could not be written to the log or ended,
	usually because the device has gone away: the transaction is still open
	in the block cache, and writing anything to this volume again could
	damage it. The volume is made read-only, so that the file system refuses
	further changes, and no transaction will be written again. The open
	transaction has to be aborted by its owner (or by _FlushLog()).
*/
status_t
Journal::_Fail(status_t status)
{
	if (!fFailed) {
		FATAL(("writing the log failed (%s), the volume is now read-only\n",
			strerror(status)));
		fFailed = true;
		fVolume->SetReadOnly();
	}
	return status;
}


/*!	Flushes the current log entry to disk. If \a flushBlocks is \c true it will
	also write back all dirty blocks for this volume. If \a alreadyLocked is \c
	true, we allow the lock to be held when the function is called.
*/
status_t
Journal::_FlushLog(bool canWait, bool flushBlocks, bool alreadyLocked,
	bool* _flushed)
{
	if (_flushed != NULL)
		*_flushed = false;

	status_t status = canWait ? recursive_lock_lock(&fLock)
		: recursive_lock_trylock(&fLock);
	if (status != B_OK)
		return status;

	int32 allowedLocks = alreadyLocked ? 2 : 1;
	if (recursive_lock_get_recursion(&fLock) > allowedLocks) {
		// whoa, FlushLogAndBlocks() was called from inside a transaction
		recursive_lock_unlock(&fLock);
		return B_OK;
	}

	// write the current log entry to disk

	if (fUnwrittenTransactions != 0) {
		status = _WriteTransactionToLog(_flushed);
		if (status < B_OK)
			FATAL(("writing current log entry failed: %s\n", strerror(status)));
		if (fFailed && fUnwrittenTransactions != 0) {
			// nobody owns the open transaction, so it is aborted here, see
			// _Fail()
			_TransactionDone(false);
		}
	}

	if (fFailed) {
		// There is nothing that could be written anymore. A sync succeeds, to
		// let the volume be unmounted, but FlushLog() must not tell fsync()
		// that the changes are on disk.
		recursive_lock_unlock(&fLock);
		return flushBlocks ? B_OK : B_IO_ERROR;
	}

	if (flushBlocks) {
		status = fVolume->FlushDevice();
		// the log entries of the blocks just written back can go now
		_RetireWrittenEntries();
		if (status == B_OK)
			_FlushAndPromoteRetired();
	}

	recursive_lock_unlock(&fLock);
	return status;
}


/*!	Flushes the drive's cache, so that the log start written last is on
	disk, and the log entries before it are retired for good.
*/
void
Journal::_FlushAndPromoteRetired()
{
	mutex_lock(&fEntriesLock);
	uint32 flushedRetired = fRetiredPending;
	mutex_unlock(&fEntriesLock);

	if ((uint32)atomic_get(&fRetiredBelow) == flushedRetired)
		return;

	ioctl(fVolume->Device(), B_FLUSH_DRIVE_CACHE);
	atomic_set(&fRetiredBelow, (int32)flushedRetired);
}


/*!	Writes the current log entry to disk, so that all changes made so far
	survive a crash (they will be replayed from the log). Writing it ends
	with flushing the drive's cache; \a _flushed tells whether that happened
	(there may have been nothing to write, or nothing that changed blocks).
	Pass \a alreadyLocked if the caller holds the journal lock, but is not in
	a transaction; otherwise, nothing is written then.
*/
status_t
Journal::FlushLog(bool* _flushed, bool alreadyLocked)
{
	return _FlushLog(true, false, alreadyLocked, _flushed);
}


/*!	Flushes the current log entry to disk, and also writes back all dirty
	blocks for this volume (completing all open transactions).
*/
status_t
Journal::FlushLogAndBlocks()
{
	return _FlushLog(true, true);
}


/*!	Undoes all changes that are not in the log yet. There must be no owner of
	the current transaction anymore.
*/
void
Journal::AbortUnwrittenChanges()
{
	RecursiveLocker locker(fLock);

	if (fUnwrittenTransactions == 0)
		return;

	fHasSubtransaction = false;
	_TransactionDone(false);
}


/*!	Locks the journal, in addition to flushing the log and blocks. A return
	value of \c B_OK indicates that the operation was successful, and that
	the journal is locked.
	Fails with \c B_READ_ONLY_DEVICE once the journal has failed: its
	callers take \c B_OK to mean that everything is on disk, which can't be
	true then, even though _FlushLog() succeeds to let the volume be
	unmounted.
*/
status_t
Journal::FlushLogAndLockJournal()
{
	status_t status = Lock(NULL, true);
	if (status != B_OK)
		return status;

	status = _FlushLog(true, true, true);
	if (status == B_OK && fFailed)
		status = B_READ_ONLY_DEVICE;

	if (status != B_OK)
		Unlock(NULL, true);

	return status;
}


status_t
Journal::Lock(Transaction* owner, bool separateSubTransactions)
{
	status_t status = recursive_lock_lock(&fLock);
	if (status != B_OK)
		return status;

	if (!fSeparateSubTransactions && recursive_lock_get_recursion(&fLock) > 1) {
		// we'll just use the current transaction again
		return B_OK;
	}

	if (separateSubTransactions)
		fSeparateSubTransactions = true;

	if (owner != NULL)
		owner->SetParent(fOwner);

	fOwner = owner;

	// TODO: we need a way to find out how big the current transaction is;
	//	we need to be able to either detach the latest sub transaction on
	//	demand, as well as having some kind of fall back plan in case the
	//	sub transaction itself grows bigger than the log.
	//	For that, it would be nice to have some call-back interface in the
	//	cache transaction API...

	if (fOwner != NULL) {
		if (fUnwrittenTransactions > 0) {
			// start a sub transaction
			cache_start_sub_transaction(fVolume->BlockCache(), fTransactionID);
			fHasSubtransaction = true;
		} else
			fTransactionID = cache_start_transaction(fVolume->BlockCache());

		if (fTransactionID < B_OK) {
			recursive_lock_unlock(&fLock);
			return fTransactionID;
		}

		fVolume->Allocator().TransactionStarted();

		// Blocks freed earlier in this transaction stay free if only the new
		// part is aborted
		_KeepAppliedFrees();
		fPendingFreesAtStart = fVolume->Allocator().CountPendingFrees();
		if (!fHasSubtransaction)
			fPendingFreesAtBatchStart = fPendingFreesAtStart;

		cache_add_transaction_listener(fVolume->BlockCache(), fTransactionID,
			TRANSACTION_IDLE, _TransactionIdle, this);
	}
	return B_OK;
}


status_t
Journal::Unlock(Transaction* owner, bool success)
{
	if (fSeparateSubTransactions || recursive_lock_get_recursion(&fLock) == 1) {
		// we only end the transaction if we would really unlock it
		// TODO: what about failing transactions that do not unlock?
		// (they must make the parent fail, too)
		if (owner != NULL) {
			status_t status = _TransactionDone(success);
			if (status != B_OK)
				return status;

			if (!success)
				fVolume->Allocator().TransactionAborted();

			// Unlocking the inodes might trigger new transactions, but we
			// cannot reuse the current one anymore, as this one is already
			// closed.
			bool separateSubTransactions = fSeparateSubTransactions;
			fSeparateSubTransactions = true;
			owner->NotifyListeners(success);
			fSeparateSubTransactions = separateSubTransactions;

			fOwner = owner->Parent();
		} else
			fOwner = NULL;

		fTimestamp = system_time();

		if (fSeparateSubTransactions
			&& recursive_lock_get_recursion(&fLock) == 1)
			fSeparateSubTransactions = false;
	} else if (owner != NULL)
		owner->MoveListenersTo(fOwner);

	recursive_lock_unlock(&fLock);
	return B_OK;
}


uint32
Journal::_TransactionSize() const
{
	int32 count = cache_blocks_in_transaction(fVolume->BlockCache(),
		fTransactionID);
	if (count <= 0)
		return 0;

	// take the number of array blocks in this transaction into account
	uint32 maxRuns = run_array::MaxRuns(fVolume->BlockSize());
	uint32 arrayBlocks = (count + maxRuns - 1) / maxRuns;
	return count + arrayBlocks;
}


/*!	The pending frees applied so far stay applied (see
	BlockAllocator::KeepAppliedFrees()). They are taken off the start of the
	allocator's list, so the positions remembered for an abort move down.
*/
void
Journal::_KeepAppliedFrees()
{
	int32 kept = fVolume->Allocator().KeepAppliedFrees();
	fPendingFreesAtStart = max_c(fPendingFreesAtStart - kept, 0);
	fPendingFreesAtBatchStart = max_c(fPendingFreesAtBatchStart - kept, 0);
}


/*!	Returns whether the current transaction can grow by \a blocks. If it is
	not written to the log right away (\a forLog), there must be enough room
	left for the rest of it.
*/
bool
Journal::HasRoomFor(uint32 blocks, bool forLog) const
{
	// the entry may need one more array block, and must not fill the log
	return _TransactionSize() + blocks + 2
		< (forLog ? fLogSize : fMaxTransactionSize);
}


status_t
Journal::_TransactionDone(bool success)
{
	if (!success) {
		// The blocks freed by the aborted changes are still in use. If
		// there is no sub-transaction (also after a failed log write),
		// everything since the last log write is undone.
		fVolume->Allocator().DiscardPendingFrees(_HasSubTransaction()
			? fPendingFreesAtStart : fPendingFreesAtBatchStart);

		if (_HasSubTransaction()) {
			cache_abort_sub_transaction(fVolume->BlockCache(), fTransactionID);
			// We can continue to use the parent transaction afterwards
		} else {
			cache_abort_transaction(fVolume->BlockCache(), fTransactionID);
			fUnwrittenTransactions = 0;
		}

		return B_OK;
	}

	// A transaction that started after the log failed cannot be written;
	// its owner aborts it (see Transaction::~Transaction()).
	if (fFailed)
		return B_READ_ONLY_DEVICE;

	// Up to a maximum size, we will just batch several
	// transactions together to improve speed
	uint32 size = _TransactionSize();
	if (size < fMaxTransactionSize) {
		// Flush the log from time to time, so that we have enough space
		// for this transaction
		if (size >= FreeLogBlocks()) {
			cache_sync_transaction(fVolume->BlockCache(), fTransactionID);
			_RetireWrittenEntries();
		}

		fUnwrittenTransactions++;
		return B_OK;
	}

	return _WriteTransactionToLog();
}


/*!	Takes over the volume's new journal size; the journal must be locked
	and empty.
*/
void
Journal::LogResized()
{
	fLogSize = fVolume->Log().Length();
	fMaxTransactionSize = fLogSize / 2 - 5;
	_WrapLogPositions();
}


/*!	The super block may have the log's first block as log start and end, or a
	position past the log, see disk_super_block::IsValid(). FreeLogBlocks()
	needs positions within the log.
*/
void
Journal::_WrapLogPositions()
{
	if (fLogSize == 0)
		return;

	fVolume->LogStart() = fVolume->LogStart() % fLogSize;
	fVolume->LogEnd() = fVolume->LogEnd() % fLogSize;
}


/*!	Returns whether every log entry has been written back and freed, so
	that the log holds nothing a replay would need.
*/
bool
Journal::IsEmpty()
{
	MutexLocker _(fEntriesLock);
	return fEntries.IsEmpty() && fVolume->LogStart() == fVolume->LogEnd();
}


status_t
Journal::MoveLog(block_run newLog)
{
	block_run oldLog = fVolume->Log();
	if (newLog == oldLog)
		return B_OK;

	off_t newEnd = newLog.Start() + newLog.Length();
	off_t oldEnd = oldLog.Start() + oldLog.Length();

	// make sure the new log position is ok
	if (newLog.AllocationGroup() != 0)
		return B_BAD_VALUE;

	if (fVolume->ValidateBlockRun(newLog) != B_OK)
		return B_BAD_VALUE;

	if (newLog.Start() < 1 + fVolume->NumBitmapBlocks())
		return B_BAD_VALUE;

	if (newEnd > fVolume->NumBlocks())
		return B_BAD_VALUE;

	status_t status;
	block_run allocatedRun = {};

	BlockAllocator& allocator = fVolume->Allocator();

	// allocate blocks if necessary
	if (newEnd > oldEnd) {
		if (oldEnd > newLog.Start())
			allocatedRun.SetTo(newLog.AllocationGroup(), oldEnd, newEnd - oldEnd);
		else
			allocatedRun = newLog;

		Transaction transaction(fVolume, 0);

		status = allocator.AllocateBlockRun(transaction, allocatedRun);
		if (status != B_OK) {
			FATAL(("MoveLog: Could not allocate space to move log area!\n"));
			return status;
		}

		status = transaction.Done();
		if (status != B_OK)
			return status;
	}

	MutexLocker volumeLock(fVolume->Lock());

	status = FlushLogAndLockJournal();
	if (status != B_OK)
		return status;

	// update references to the log location and size
	fVolume->SuperBlock().log_blocks = newLog;
	status = fVolume->WriteSuperBlock();
	if (status != B_OK) {
		fVolume->SuperBlock().log_blocks = oldLog;

		Unlock(NULL, true);

		// if we had to allocate some blocks, try to free them
		if (!allocatedRun.IsZero()) {
			Transaction transaction(fVolume, 0);
			status_t freeStatus = allocator.Free(transaction, allocatedRun);
			if (freeStatus == B_OK)
				freeStatus = transaction.Done();

			// don't really care if we fail
			if (freeStatus != B_OK)
				REPORT_ERROR(freeStatus);
		}

		return status;
	}

	fLogSize = newLog.Length();
	fMaxTransactionSize = fLogSize / 2 - 5;

	Unlock(NULL, true);
	volumeLock.Unlock();

	// at this point, the log is moved and functional in its new location

	// free blocks if necessary
	if (newEnd < oldEnd) {
		block_run runToFree = block_run::Run(0, newEnd, oldEnd - newEnd);

		Transaction transaction(fVolume, 0);

		status = allocator.Free(transaction, runToFree);
		if (status == B_OK)
			status = transaction.Done();

		// we've already moved the log, no sense in failing just because we
		// couldn't free a couple of blocks
		if (status != B_OK)
			REPORT_ERROR(status);
	}

	return B_OK;
}


//	#pragma mark - debugger commands


#ifdef BFS_DEBUGGER_COMMANDS


void
Journal::Dump()
{
	kprintf("Journal %p\n", this);
	kprintf("  log start:            %" B_PRId32 "\n", fVolume->LogStart());
	kprintf("  log end:              %" B_PRId32 "\n", fVolume->LogEnd());
	kprintf("  owner:                %p\n", fOwner);
	kprintf("  log size:             %" B_PRIu32 "\n", fLogSize);
	kprintf("  max transaction size: %" B_PRIu32 "\n", fMaxTransactionSize);
	kprintf("  used:                 %" B_PRIu32 "\n", fUsed);
	kprintf("  unwritten:            %" B_PRId32 "\n", fUnwrittenTransactions);
	kprintf("  timestamp:            %" B_PRId64 "\n", fTimestamp);
	kprintf("  transaction ID:       %" B_PRId32 "\n", fTransactionID);
	kprintf("  has subtransaction:   %d\n", fHasSubtransaction);
	kprintf("  separate sub-trans.:  %d\n", fSeparateSubTransactions);
	kprintf("entries:\n");
	kprintf("  address        id  start length\n");

	LogEntryList::Iterator iterator = fEntries.GetIterator();

	while (iterator.HasNext()) {
		LogEntry* entry = iterator.Next();

		kprintf("  %p %6" B_PRId32 " %6" B_PRIu32 " %6" B_PRIu32 "\n", entry,
			entry->TransactionID(), entry->Start(), entry->Length());
	}
}


int
dump_journal(int argc, char** argv)
{
	if (argc != 2 || !strcmp(argv[1], "--help")) {
		kprintf("usage: %s <ptr-to-volume>\n", argv[0]);
		return 0;
	}

	Volume* volume = (Volume*)parse_expression(argv[1]);
	Journal* journal = volume->GetJournal(0);

	journal->Dump();
	return 0;
}


#endif	// BFS_DEBUGGER_COMMANDS


//	#pragma mark - TransactionListener


TransactionListener::TransactionListener()
{
}


TransactionListener::~TransactionListener()
{
}


//	#pragma mark - Transaction


status_t
Transaction::Start(Volume* volume, off_t refBlock)
{
	// has it already been started?
	if (fJournal != NULL)
		return B_OK;

	fJournal = volume->GetJournal(refBlock);
	if (fJournal != NULL && fJournal->Lock(this, false) == B_OK)
		return B_OK;

	fJournal = NULL;
	return B_ERROR;
}


void
Transaction::AddListener(TransactionListener* listener)
{
	if (fJournal == NULL)
		panic("Transaction is not running!");

	fListeners.Add(listener);
}


void
Transaction::RemoveListener(TransactionListener* listener)
{
	if (fJournal == NULL)
		panic("Transaction is not running!");

	fListeners.Remove(listener);
	listener->RemovedFromTransaction();
}


void
Transaction::NotifyListeners(bool success)
{
	while (TransactionListener* listener = fListeners.RemoveHead()) {
		listener->TransactionDone(success);
		listener->RemovedFromTransaction();
	}
}


/*!	Move the inodes into the parent transaction. This is needed only to make
	sure they will still be reverted in case the transaction is aborted.
*/
void
Transaction::MoveListenersTo(Transaction* transaction)
{
	while (TransactionListener* listener = fListeners.RemoveHead()) {
		transaction->fListeners.Add(listener);
	}
}
