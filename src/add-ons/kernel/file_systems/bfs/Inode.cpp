/*
 * Copyright 2001-2025, Axel Dörfler, axeld@pinc-software.de.
 * This file may be used under the terms of the MIT License.
 */


//! Inode access functions


#include "Debug.h"
#include "Inode.h"
#include "BPlusTree.h"
#include "Index.h"


#if BFS_TRACING && !defined(FS_SHELL) && !defined(_BOOT_MODE)
namespace BFSInodeTracing {

class Create : public AbstractTraceEntry {
public:
	Create(Inode* inode, Inode* parent, const char* name, int32 mode,
			int openMode, uint32 type)
		:
		fInode(inode),
		fID(inode->ID()),
		fParent(parent),
		fParentID(parent != NULL ? parent->ID() : 0),
		fMode(mode),
		fOpenMode(openMode),
		fType(type)
	{
		if (name != NULL)
			strlcpy(fName, name, sizeof(fName));
		else
			fName[0] = '\0';

		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("bfs:Create %lld (%p), parent %lld (%p), \"%s\", "
			"mode %lx, omode %x, type %lx", fID, fInode, fParentID,
			fParent, fName, fMode, fOpenMode, fType);
	}

private:
	Inode*	fInode;
	ino_t	fID;
	Inode*	fParent;
	ino_t	fParentID;
	char	fName[32];
	int32	fMode;
	int		fOpenMode;
	uint32	fType;
};

class Remove : public AbstractTraceEntry {
public:
	Remove(Inode* inode, const char* name)
		:
		fInode(inode),
		fID(inode->ID())
	{
		strlcpy(fName, name, sizeof(fName));
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("bfs:Remove %lld (%p), \"%s\"", fID, fInode, fName);
	}

private:
	Inode*	fInode;
	ino_t	fID;
	char	fName[32];
};

class Action : public AbstractTraceEntry {
public:
	Action(const char* action, Inode* inode)
		:
		fInode(inode),
		fID(inode->ID())
	{
		strlcpy(fAction, action, sizeof(fAction));
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("bfs:%s %lld (%p)\n", fAction, fID, fInode);
	}

private:
	Inode*	fInode;
	ino_t	fID;
	char	fAction[16];
};

class Resize : public AbstractTraceEntry {
public:
	Resize(Inode* inode, off_t oldSize, off_t newSize, bool trim)
		:
		fInode(inode),
		fID(inode->ID()),
		fOldSize(oldSize),
		fNewSize(newSize),
		fTrim(trim)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("bfs:%s %lld (%p), %lld -> %lld", fTrim ? "Trim" : "Resize",
			fID, fInode, fOldSize, fNewSize);
	}

private:
	Inode*	fInode;
	ino_t	fID;
	off_t	fOldSize;
	off_t	fNewSize;
	bool	fTrim;
};

}	// namespace BFSInodeTracing

#	define T(x) new(std::nothrow) BFSInodeTracing::x;
#else
#	define T(x) ;
#endif


/*!	A helper class used by Inode::Create() to keep track of the belongings
	of an inode creation in progress.
	This class will make sure everything is cleaned up properly.
*/
class InodeAllocator {
public:
							InodeAllocator(Transaction& transaction);
							~InodeAllocator();

			status_t		New(block_run* parentRun, mode_t mode, uint32 flags,
								block_run& run, fs_vnode_ops* vnodeOps,
								Inode** _inode);
			status_t		CreateTree();
			status_t		Keep(fs_vnode_ops* vnodeOps, uint32 publishFlags);

private:
			Transaction*	fTransaction;
			block_run		fRun;
			Inode*			fInode;
};


InodeAllocator::InodeAllocator(Transaction& transaction)
	:
	fTransaction(&transaction),
	fInode(NULL)
{
}


InodeAllocator::~InodeAllocator()
{
	if (fTransaction != NULL) {
		Volume* volume = fTransaction->GetVolume();

		if (fInode != NULL) {
			fInode->Node().flags &= ~HOST_ENDIAN_TO_BFS_INT32(INODE_IN_USE);
				// this unblocks any pending bfs_read_vnode() calls
			fInode->Free(*fTransaction);

			if (fInode->fTree != NULL)
				fTransaction->RemoveListener(fInode->fTree);
			fTransaction->RemoveListener(fInode);

			// While the volume is initialized, New() made no vnode, and
			// there is no fs_volume to remove one from. If Keep() could not
			// publish it, the VFS freed it already.
			if (!volume->IsInitializing() && !fInode->fVnodeGone)
				remove_vnode(volume->FSVolume(), fInode->ID());
		} else
			volume->Free(*fTransaction, fRun);
	}

	delete fInode;
}


status_t
InodeAllocator::New(block_run* parentRun, mode_t mode, uint32 publishFlags,
	block_run& run, fs_vnode_ops* vnodeOps, Inode** _inode)
{
	Volume* volume = fTransaction->GetVolume();

	status_t status = volume->AllocateForInode(*fTransaction, parentRun, mode,
		fRun);
	if (status < B_OK) {
		// don't free the space in the destructor, because
		// the allocation failed
		fTransaction = NULL;
		RETURN_ERROR(status);
	}

	// A damaged block bitmap can mark the block of an inode in use as free.
	// Publishing a second vnode with that ID would panic the VFS. The vnode of
	// a removed inode is fine: bfs_remove_vnode() frees the block before the VFS
	// forgets the vnode, and new_vnode() waits for that.
	// The VFS also has a vnode while get_vnode() tries to load an inode that has
	// been removed in the meantime. It goes away once bfs_get_vnode() has
	// failed, so look again for up to two seconds.
	bool removed = false;
	for (int32 tries = 400; !volume->IsInitializing()
			&& get_vnode_removed(volume->FSVolume(), volume->ToVnode(fRun),
				&removed) == B_OK && !removed; tries--) {
		if (tries == 0) {
			FATAL(("InodeAllocator::New(): block %" B_PRIdOFF " is free in "
				"the bitmap, but inode %" B_PRIdINO " is in use there!\n",
				volume->ToBlock(fRun), volume->ToVnode(fRun)));
			RETURN_ERROR(B_BAD_DATA);
		}
		snooze(5000);
	}

	run = fRun;
	fInode = new(std::nothrow) Inode(volume, *fTransaction,
		volume->ToVnode(run), mode, run);
	if (fInode == NULL)
		RETURN_ERROR(B_NO_MEMORY);
	if (fInode->Node().magic1 != HOST_ENDIAN_TO_BFS_INT32(INODE_MAGIC1)) {
		// The constructor could not get the block of the inode (no memory)
		delete fInode;
		fInode = NULL;
		RETURN_ERROR(B_NO_MEMORY);
	}

	if (!volume->IsInitializing()
		&& (publishFlags & BFS_DO_NOT_PUBLISH_VNODE) == 0) {
		status = new_vnode(volume->FSVolume(), fInode->ID(), fInode,
			vnodeOps != NULL ? vnodeOps : &gBFSVnodeOps);
		if (status < B_OK) {
			delete fInode;
			fInode = NULL;
			RETURN_ERROR(status);
		}
	}

	fInode->WriteLockInTransaction(*fTransaction);
	*_inode = fInode;
	return B_OK;
}


status_t
InodeAllocator::CreateTree()
{
	Volume* volume = fTransaction->GetVolume();

	// force S_STR_INDEX to be set, if no type is set
	if ((fInode->Mode() & S_INDEX_TYPES) == 0)
		fInode->Node().mode |= HOST_ENDIAN_TO_BFS_INT32(S_STR_INDEX);

	BPlusTree* tree = new(std::nothrow) BPlusTree(*fTransaction, fInode);
	if (tree == NULL)
		return B_ERROR;

	status_t status = tree->InitCheck();
	if (status != B_OK) {
		delete tree;
		return status;
	}

	fInode->fTree = tree;

	if (fInode->IsRegularNode()) {
		if (tree->Insert(*fTransaction, ".", fInode->ID()) < B_OK
			|| tree->Insert(*fTransaction, "..",
					volume->ToVnode(fInode->Parent())) < B_OK)
			return B_ERROR;
	}
	return B_OK;
}


status_t
InodeAllocator::Keep(fs_vnode_ops* vnodeOps, uint32 publishFlags)
{
	ASSERT(fInode != NULL && fTransaction != NULL);
	Volume* volume = fTransaction->GetVolume();

	status_t status = fInode->WriteBack(*fTransaction);
	if (status < B_OK) {
		FATAL(("writing new inode %" B_PRIdINO " failed!\n", fInode->ID()));
		return status;
	}

	// Symbolic links are not published -- the caller needs to do this once
	// the contents have been written.
	if (!fInode->IsSymLink() && !volume->IsInitializing()
		&& (publishFlags & BFS_DO_NOT_PUBLISH_VNODE) == 0) {
		status = publish_vnode(volume->FSVolume(), fInode->ID(), fInode,
			vnodeOps != NULL ? vnodeOps : &gBFSVnodeOps, fInode->Mode(),
			publishFlags);
		if (status != B_OK) {
			// The destructor frees the inode, as after any other error. New()
			// made the vnode busy and unpublished, with this inode, so this
			// only fails when the VFS cannot create its sub vnodes (a FIFO,
			// for example), and then the VFS has freed the vnode: there is
			// no reference left to put, and nothing to remove. (Looking for
			// the vnode would race with a get_vnode() that makes a new one.)
			fInode->fVnodeGone = true;
			return status;
		}
	}

	if (!volume->IsInitializing()
		&& (publishFlags & BFS_DO_NOT_PUBLISH_VNODE) == 0) {
		// The caller may still fail after this, and abort the transaction:
		// then the inode has to go again (see Inode::TransactionDone()).
		fInode->fCreatedInTransaction = true;
	}

	fTransaction = NULL;
	fInode = NULL;

	return status;
}


//	#pragma mark -


static bool
is_valid_stream_size(Volume* volume, off_t size)
{
	return size >= 0 && (size >> volume->BlockShift()) <= volume->NumBlocks();
}


status_t
bfs_inode::InitCheck(Volume* volume) const
{
	if (Magic1() != INODE_MAGIC1
		|| !(Flags() & INODE_IN_USE)
		|| inode_num.Length() != 1
		// matches inode size?
		|| (uint32)InodeSize() != volume->InodeSize()
		// parent resides on disk?
		|| parent.AllocationGroup() >= int32(volume->AllocationGroups())
		|| parent.AllocationGroup() < 0
		|| parent.Start() > (1L << volume->AllocationGroupShift())
		|| parent.Length() != 1
		// attributes, too?
		|| attributes.AllocationGroup() >= int32(volume->AllocationGroups())
		|| attributes.AllocationGroup() < 0
		|| attributes.Start() > (1L << volume->AllocationGroupShift()))
		RETURN_ERROR(B_BAD_DATA);

	// The data stream's sizes come from the disk, and are used to compute
	// offsets and block counts: BFS files have no holes, so none of them
	// can exceed the volume. A short symlink keeps its target there instead.
	if (!S_ISLNK(Mode()) || (Flags() & INODE_LONG_SYMLINK) != 0) {
		if (!is_valid_stream_size(volume, data.Size())
			|| !is_valid_stream_size(volume, data.MaxDirectRange())
			|| !is_valid_stream_size(volume, data.MaxIndirectRange())
			|| !is_valid_stream_size(volume, data.MaxDoubleIndirectRange()))
			RETURN_ERROR(B_BAD_DATA);
	}

	if (Flags() & INODE_DELETED)
		return B_NOT_ALLOWED;

	// The small_data items must lie within the inode, and their names must
	// be terminated: their sizes come from the disk, and the code that
	// walks, compares and removes them trusts them.
	// Size() includes a byte after the data. BeOS leaves it out if the last
	// item fills the inode, so only the data has to be in the inode.
	const small_data* item = const_cast<bfs_inode*>(this)->SmallDataStart();
	while (!item->IsLast(this)) {
		if ((addr_t)item + item->Size() - 1 > (addr_t)this + InodeSize()
			|| item->Name()[item->NameSize()] != '\0')
			RETURN_ERROR(B_BAD_DATA);
		item = item->Next();
	}

	// TODO: Add some tests to check the integrity of the other stuff here,
	// especially for the data_stream!

	return B_OK;
}


//	#pragma mark - Inode


Inode::Inode(Volume* volume, ino_t id)
	:
	fVolume(volume),
	fID(id),
	fTree(NULL),
	fAttributes(NULL),
	fCache(NULL),
	fMap(NULL),
	fCreatedInTransaction(false),
	fOpenCount(0),
	fDataWritten(0),
	fDataSynced(0)
{
	PRINT(("Inode::Inode(volume = %p, id = %" B_PRIdINO ") @ %p\n",
		volume, id, this));

	rw_lock_init(&fLock, "bfs inode");
	rw_lock_init(&fGapLock, "bfs inode gap");
	recursive_lock_init(&fSmallDataLock, "bfs inode small data");
	fVnodeGone = false;

	memset(&fNode, 0, sizeof(fNode));
	if (UpdateNodeFromDisk() != B_OK) {
		// TODO: the error code gets eaten; InitCheck() notices the empty node
		return;
	}

	// these two will help to maintain the indices
	fOldSize = Size();
	fOldLastModified = LastModified();

	if (IsContainer())
		fTree = new(std::nothrow) BPlusTree(this);
	if (NeedsFileCache()) {
		SetFileCache(file_cache_create(fVolume->ID(), ID(), Size()));
		SetMap(file_map_create(volume->ID(), ID(), Size()));
	}
}


Inode::Inode(Volume* volume, Transaction& transaction, ino_t id, mode_t mode,
		block_run& run)
	:
	fVolume(volume),
	fID(id),
	fTree(NULL),
	fAttributes(NULL),
	fCache(NULL),
	fMap(NULL),
	fCreatedInTransaction(false),
	fOpenCount(0),
	fDataWritten(0),
	fDataSynced(0)
{
	PRINT(("Inode::Inode(volume = %p, transaction = %p, id = %" B_PRIdINO
		") @ %p\n", volume, &transaction, id, this));

	rw_lock_init(&fLock, "bfs inode");
	rw_lock_init(&fGapLock, "bfs inode gap");
	recursive_lock_init(&fSmallDataLock, "bfs inode small data");
	fVnodeGone = false;

	// (InodeAllocator::New() sees from the magic if this failed)
	memset(&fNode, 0, sizeof(bfs_inode));

	NodeGetter node(volume);
	status_t status = node.SetToWritable(transaction, this, true);
	if (status != B_OK) {
		FATAL(("Could not read inode block %" B_PRId64 ": %s!\n", BlockNumber(),
			strerror(status)));
		return;
	}

	// Initialize the bfs_inode structure -- it's not written back to disk
	// here, because it will be done so already when the inode could be
	// created completely.

	Node().magic1 = HOST_ENDIAN_TO_BFS_INT32(INODE_MAGIC1);
	Node().inode_num = run;
	Node().mode = HOST_ENDIAN_TO_BFS_INT32(mode);
	Node().flags = HOST_ENDIAN_TO_BFS_INT32(INODE_IN_USE);

	Node().create_time = Node().last_modified_time = Node().status_change_time
		= HOST_ENDIAN_TO_BFS_INT64(bfs_inode::ToInode(real_time_clock_usecs()));

	Node().inode_size = HOST_ENDIAN_TO_BFS_INT32(volume->InodeSize());

	// these two will help to maintain the indices
	fOldSize = Size();
	fOldLastModified = LastModified();
}


Inode::~Inode()
{
	PRINT(("Inode::~Inode() @ %p\n", this));

	file_cache_delete(FileCache());
	file_map_delete(Map());
	delete fTree;

	rw_lock_destroy(&fLock);
	rw_lock_destroy(&fGapLock);
	recursive_lock_destroy(&fSmallDataLock);
}


status_t
Inode::InitCheck(bool checkNode) const
{
	// test inode magic and flags
	if (checkNode) {
		// Check the inode in its block: fNode does not have the small_data
		// section. It is empty if the constructor could not read the block.
		NodeGetter node(fVolume);
		status_t status = B_BAD_DATA;
		if (Node().Magic1() == INODE_MAGIC1)
			status = node.SetTo(this);
		if (status == B_OK)
			status = node.Node()->InitCheck(fVolume);
		if (status == B_BUSY)
			return B_BUSY;

		if (status != B_OK) {
			FATAL(("inode at block %" B_PRIdOFF " corrupt!\n", BlockNumber()));
			RETURN_ERROR(B_BAD_DATA);
		}

		// see bfs_get_vnode()
		if (Node().inode_num != fVolume->ToBlockRun(BlockNumber())) {
			FATAL(("inode at block %" B_PRIdOFF " has another block_run!\n",
				BlockNumber()));
			RETURN_ERROR(B_BAD_DATA);
		}
	}

	if (IsContainer()) {
		// inodes that have a B+tree
		if (fTree == NULL)
			RETURN_ERROR(B_NO_MEMORY);

		status_t status = fTree->InitCheck();
		if (status != B_OK) {
			FATAL(("inode tree at block %" B_PRIdOFF " corrupt!\n",
				BlockNumber()));
			RETURN_ERROR(B_BAD_DATA);
		}
	}

	if (NeedsFileCache() && (fCache == NULL || fMap == NULL))
		return B_NO_MEMORY;

	return B_OK;
}


void
Inode::SetFileCache(void* cache)
{
	fCache = cache;

	// The data of an attribute is always written in a transaction that may
	// have write locked inodes with modified pages: the file the attribute
	// belongs to (when its attribute directory is created, or by a rename
	// that moves an attribute out of the small_data section), a file the
	// rename replaces. The page writer needs the read lock of an inode to
	// write its pages (see bfs_io()), so the write must not wait for it to
	// get the device under its modified page quota. A regular file's data is
	// written before its inode is locked in the transaction, and the inode
	// that is written is never locked by it meanwhile (see WriteAt()).
	if (cache != NULL && IsAttribute())
		file_cache_set_write_throttled(cache, false);
}


/*!	Adds this inode to the specified transaction. This means that the inode will
	be write locked until the transaction ended.
	To ensure that the inode will stay valid until that point, an extra reference
	is acquired to it as long as this transaction stays active.
*/
void
Inode::WriteLockInTransaction(Transaction& transaction)
{
	// These flags can only change while holding the transaction lock
	if ((Flags() & INODE_IN_TRANSACTION) != 0)
		return;

	// We share the same list link with the removed list, so we have to remove
	// the inode from that list here (and add it back when we no longer need it)
	if ((Flags() & INODE_DELETED) != 0)
		fVolume->RemovedInodes().Remove(this);

	if (!fVolume->IsInitializing() && this != fVolume->IndicesNode())
		acquire_vnode(fVolume->FSVolume(), ID());

	rw_lock_write_lock(&Lock());
	Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_IN_TRANSACTION);

	// The index updates in the transaction change these, so they must be
	// restored if it is aborted (see TransactionDone())
	fTransactionOldSize = fOldSize;
	fTransactionOldLastModified = fOldLastModified;
	fTransactionOldDeleted = IsDeleted();

	transaction.AddListener(this);
}


status_t
Inode::WriteBack(Transaction& transaction)
{
	NodeGetter node(fVolume);
	status_t status = node.SetToWritable(transaction, this);
	if (status != B_OK)
		return status;

	memcpy(node.WritableNode(), &Node(), sizeof(bfs_inode));
	return B_OK;
}


status_t
Inode::UpdateNodeFromDisk()
{
	NodeGetter node(fVolume);
	status_t status = node.SetTo(this);
	if (status != B_OK) {
		FATAL(("Failed to read block %" B_PRId64 " from disk: %s!\n",
			BlockNumber(), strerror(status)));
		return status;
	}

	memcpy(&fNode, node.Node(), sizeof(bfs_inode));
	fNode.flags &= HOST_ENDIAN_TO_BFS_INT32(INODE_PERMANENT_FLAGS);

	if (fCache != NULL)
		file_cache_set_size(fCache, fNode.data.Size());
	if (fMap != NULL) {
		file_map_set_size(fMap, fNode.data.Size());
		file_map_invalidate(fMap, 0, fNode.data.Size());
	}

	return B_OK;
}


status_t
Inode::CheckPermissions(int accessMode) const
{
	// you never have write access to a read-only volume
	if ((accessMode & W_OK) != 0 && fVolume->IsReadOnly())
		return B_READ_ONLY_DEVICE;

	return check_access_permissions(accessMode, Mode(), (gid_t)fNode.GroupID(),
		(uid_t)fNode.UserID());
}


//	#pragma mark - attributes


void
Inode::_AddIterator(AttributeIterator* iterator)
{
	RecursiveLocker _(fSmallDataLock);
	fIterators.Add(iterator);
}


void
Inode::_RemoveIterator(AttributeIterator* iterator)
{
	RecursiveLocker _(fSmallDataLock);
	fIterators.Remove(iterator);
}


/*!	Tries to free up "bytes" space in the small_data section by moving
	attributes to real files. Used for system attributes like the name.
	If that is not possible, nothing is moved, and B_DEVICE_FULL is returned.
	You need to hold the fSmallDataLock when you call this method
*/
status_t
Inode::_MakeSpaceForSmallData(Transaction& transaction, bfs_inode* node,
	const char* name, int32 bytes)
{
	ASSERT_LOCKED_RECURSIVE(&fSmallDataLock);

	// Check first if moving all attributes we may move would be enough, so
	// that we don't move any in vain
	int32 movable = 0;
	for (small_data* item = node->SmallDataStart(); !item->IsLast(node);
			item = item->Next()) {
		if (*item->Name() != FILE_NAME_NAME && strcmp(name, item->Name()))
			movable += item->Size();
	}
	if (movable < bytes)
		return B_DEVICE_FULL;

	while (bytes > 0) {
		// Move the first attribute that is large enough, or the largest one
		// if none is
		small_data* item = node->SmallDataStart();
		small_data* max = NULL;
		int32 index = 0, maxIndex = 0;
		for (; !item->IsLast(node); item = item->Next(), index++) {
			// should not remove those
			if (*item->Name() == FILE_NAME_NAME || !strcmp(name, item->Name()))
				continue;

			if (max == NULL || max->Size() < item->Size()) {
				maxIndex = index;
				max = item;
			}

			if (bytes < (int32)item->Size())
				break;
		}

		if (max == NULL)
			return B_DEVICE_FULL;

		bytes -= max->Size();

		// Move the attribute to a real attribute file
		// Luckily, this doesn't cause any index updates

		Inode* attribute;
		status_t status = CreateAttribute(transaction, max->Name(),
			max->Type(), &attribute);
		if (status != B_OK)
			RETURN_ERROR(status);

		size_t length = max->DataSize();
		status = attribute->WriteAt(transaction, 0, max->Data(), &length);

		ReleaseAttribute(attribute);

		if (status != B_OK) {
			Vnode vnode(fVolume, Attributes());
			Inode* attributes;
			if (vnode.Get(&attributes) < B_OK
				|| attributes->Remove(transaction, max->Name()) < B_OK) {
				FATAL(("Could not remove newly created attribute!\n"));
			}

			RETURN_ERROR(status);
		}

		_RemoveSmallData(node, max, maxIndex);
	}
	return B_OK;
}


/*!	Returns the end of the items in the small_data section, where \a last is
	the location after the last one. This can be a byte after the inode, see
	bfs_inode::InitCheck(), and must not be accessed then.
*/
static uint8*
small_data_end(bfs_inode* node, small_data* last)
{
	return min_c((uint8*)last, (uint8*)node + node->InodeSize());
}


/*!	Private function which removes the given attribute from the small_data
	section.
	You need to hold the fSmallDataLock when you call this method
*/
status_t
Inode::_RemoveSmallData(bfs_inode* node, small_data* item, int32 index)
{
	ASSERT_LOCKED_RECURSIVE(&fSmallDataLock);

	small_data* next = item->Next();
	if (!next->IsLast(node)) {
		// find the last attribute
		small_data* last = next;
		while (!last->IsLast(node))
			last = last->Next();

		int32 size = small_data_end(node, last) - (uint8*)next;
		if (size < 0)
			return B_BAD_DATA;

		memmove(item, next, size);

		// Move the "last" one to its new location and
		// correctly terminate the small_data section
		last = (small_data*)((uint8*)item + size);
		memset(last, 0, (uint8*)node + node->InodeSize() - (uint8*)last);
	} else
		memset(item, 0, small_data_end(node, next) - (uint8*)item);

	// update all current iterators
	SinglyLinkedList<AttributeIterator>::ConstIterator iterator
		= fIterators.GetIterator();
	while (iterator.HasNext()) {
		iterator.Next()->Update(index, -1);
	}

	return B_OK;
}


//!	Removes the given attribute from the small_data section.
status_t
Inode::_RemoveSmallData(Transaction& transaction, NodeGetter& nodeGetter,
	const char* name)
{
	if (name == NULL)
		return B_BAD_VALUE;

	bfs_inode* node = nodeGetter.WritableNode();
	RecursiveLocker locker(fSmallDataLock);

	// search for the small_data item

	small_data* item = node->SmallDataStart();
	int32 index = 0;
	while (!item->IsLast(node) && strcmp(item->Name(), name)) {
		item = item->Next();
		index++;
	}

	if (item->IsLast(node))
		return B_ENTRY_NOT_FOUND;

	status_t status = nodeGetter.MakeWritable(transaction);
	if (status != B_OK)
		return status;

	status = _RemoveSmallData(node, item, index);
	if (status == B_OK) {
		Node().status_change_time = HOST_ENDIAN_TO_BFS_INT64(
			bfs_inode::ToInode(real_time_clock_usecs()));

		status = WriteBack(transaction);
	}

	return status;
}


/*!	Try to place the given attribute in the small_data section - if the
	new attribute is too big to fit in that section, it returns B_DEVICE_FULL.
	In that case, the attribute should be written to a real attribute file;
	it's the caller's responsibility to remove any existing attributes in the
	small data section if that's the case.

	Note that you need to write back the inode yourself after having called that
	method - it's a bad API decision that it needs a transaction but enforces
	you to write back the inode all by yourself, but it's just more efficient
	in most cases...
*/
status_t
Inode::_AddSmallData(Transaction& transaction, NodeGetter& nodeGetter,
	const char* name, uint32 type, off_t pos, const uint8* data, size_t length,
	bool force)
{
	bfs_inode* node = nodeGetter.WritableNode();

	if (node == NULL || name == NULL || data == NULL)
		return B_BAD_VALUE;

	// reject any requests that can't fit into the small_data section
	uint32 nameLength = strlen(name);
	uint32 spaceNeeded = sizeof(small_data) + nameLength + 3 + pos + length + 1;
	if (spaceNeeded > fVolume->InodeSize() - sizeof(bfs_inode))
		return B_DEVICE_FULL;

	status_t status = nodeGetter.MakeWritable(transaction);
	if (status != B_OK)
		return status;

	RecursiveLocker locker(fSmallDataLock);

	// Find the last item or one with the same name we have to add
	small_data* item = node->SmallDataStart();
	int32 index = 0;
	while (!item->IsLast(node) && strcmp(item->Name(), name)) {
		item = item->Next();
		index++;
	}

	// is the attribute already in the small_data section?
	// then just replace the data part of that one
	if (!item->IsLast(node)) {
		// find last attribute
		small_data* last = item;
		while (!last->IsLast(node))
			last = last->Next();

		// A write at the start replaces the attribute, any other write only
		// changes a part of it, and keeps what follows.
		size_t newDataSize = pos + length;
		if (pos > 0 && newDataSize < item->DataSize())
			newDataSize = item->DataSize();

		// try to change the attributes value
		if (item->data_size > pos + length
			|| force
			|| (small_data_end(node, last) + pos + length - item->DataSize())
					<= ((uint8*)node + fVolume->InodeSize())) {
			// Make room for the new attribute if needed (and we are forced
			// to do so)
			// This includes the byte the last item may lack: moving items
			// frees a byte less than their sizes in this case, and the file
			// name must be terminated within the inode.
			if (force && ((uint8*)last + pos + length - item->DataSize())
					> ((uint8*)node + fVolume->InodeSize())) {
				// We also take the free space at the end of the small_data
				// section into account, and request only what's really needed
				uint32 needed = pos + length - item->DataSize() -
					(uint32)((uint8*)node + fVolume->InodeSize()
						- (uint8*)last);

				status = _MakeSpaceForSmallData(transaction, node, name,
					needed);
				if (status != B_OK)
					return status;

				// reset our pointers
				item = node->SmallDataStart();
				index = 0;
				while (!item->IsLast(node) && strcmp(item->Name(), name)) {
					item = item->Next();
					index++;
				}

				last = item;
				while (!last->IsLast(node))
					last = last->Next();
			}

			size_t oldDataSize = item->DataSize();

			// Normally, we can just overwrite the attribute data as the size
			// is specified by the type and does not change that often
			if (newDataSize != item->DataSize()) {
				// move the attributes after the current one
				small_data* next = item->Next();
				size_t size = 0;
				if (!next->IsLast(node)) {
					size = small_data_end(node, last) - (uint8*)next;
					memmove((uint8*)item + spaceNeeded, next, size);
				}

				// Move the "last" one to its new location and
				// correctly terminate the small_data section
				last = (small_data*)((uint8*)item + spaceNeeded + size);
				if ((uint8*)last < (uint8*)node + fVolume->BlockSize()) {
					memset(last, 0, (uint8*)node + fVolume->BlockSize()
						- (uint8*)last);
				}

				item->data_size = HOST_ENDIAN_TO_BFS_INT16(newDataSize);
			}

			item->type = HOST_ENDIAN_TO_BFS_INT32(type);

			if ((uint64)oldDataSize < (uint64)pos) {
				// Fill gap with zeros
				memset(item->Data() + oldDataSize, 0, pos - oldDataSize);
			}
			if (user_memcpy(item->Data() + pos, data, length) < B_OK)
				return B_BAD_ADDRESS;
			if (item->Data() + newDataSize
					< (uint8*)node + fVolume->InodeSize()) {
				item->Data()[newDataSize] = '\0';
			}

			return B_OK;
		}

		return B_DEVICE_FULL;
	}

	// try to add the new attribute!

	if ((uint8*)item + spaceNeeded > (uint8*)node + fVolume->InodeSize()) {
		// there is not enough space for it!
		if (!force)
			return B_DEVICE_FULL;

		// make room for the new attribute, and for the byte the last item
		// may lack
		status = _MakeSpaceForSmallData(transaction, node, name,
			spaceNeeded + ((uint8*)item - small_data_end(node, item)));
		if (status != B_OK)
			return status;

		// get new last item!
		item = node->SmallDataStart();
		index = 0;
		while (!item->IsLast(node)) {
			item = item->Next();
			index++;
		}
	}

	memset(item, 0, spaceNeeded);
	item->type = HOST_ENDIAN_TO_BFS_INT32(type);
	item->name_size = HOST_ENDIAN_TO_BFS_INT16(nameLength);
	item->data_size = HOST_ENDIAN_TO_BFS_INT16(pos + length);
	strcpy(item->Name(), name);
	if (user_memcpy(item->Data() + pos, data, length) < B_OK)
		return B_BAD_ADDRESS;

	// correctly terminate the small_data section
	item = item->Next();
	if (!item->IsLast(node))
		memset(item, 0, (uint8*)node + fVolume->InodeSize() - (uint8*)item);

	// update all current iterators
	SinglyLinkedList<AttributeIterator>::ConstIterator iterator
		= fIterators.GetIterator();
	while (iterator.HasNext()) {
		iterator.Next()->Update(index, 1);
	}

	return B_OK;
}


/*!	Iterates through the small_data section of an inode.
	To start at the beginning of this section, you let smallData
	point to NULL, like:
		small_data* data = NULL;
		while (inode->GetNextSmallData(&data) { ... }

	This function is reentrant and doesn't allocate any memory;
	you can safely stop calling it at any point (you don't need
	to iterate through the whole list).
	You need to hold the fSmallDataLock when you call this method
*/
status_t
Inode::_GetNextSmallData(bfs_inode* node, small_data** _smallData) const
{
	if (node == NULL)
		RETURN_ERROR(B_BAD_VALUE);

	ASSERT_LOCKED_RECURSIVE(&fSmallDataLock);

	small_data* data = *_smallData;

	// begin from the start?
	if (data == NULL)
		data = node->SmallDataStart();
	else
		data = data->Next();

	// is already last item?
	if (data->IsLast(node))
		return B_ENTRY_NOT_FOUND;

	*_smallData = data;

	return B_OK;
}


/*!	Finds the attribute "name" in the small data section, and
	returns a pointer to it (or NULL if it doesn't exist).
	You need to hold the fSmallDataLock when you call this method
*/
small_data*
Inode::FindSmallData(const bfs_inode* node, const char* name) const
{
	ASSERT_LOCKED_RECURSIVE(&fSmallDataLock);

	small_data* smallData = NULL;
	while (_GetNextSmallData(const_cast<bfs_inode*>(node), &smallData)
			== B_OK) {
		if (!strcmp(smallData->Name(), name))
			return smallData;
	}
	return NULL;
}


/*!	Returns a pointer to the node's name if present in the small data
	section, NULL otherwise.
	A name that is not terminated is treated as missing: such an inode must
	still be accessible, so that checkfs can restore its name from the parent
	directory.
	You need to hold the fSmallDataLock when you call this method
*/
const char*
Inode::Name(const bfs_inode* node) const
{
	ASSERT_LOCKED_RECURSIVE(&fSmallDataLock);

	small_data* smallData = NULL;
	while (_GetNextSmallData((bfs_inode*)node, &smallData) == B_OK) {
		if (*smallData->Name() == FILE_NAME_NAME
			&& smallData->NameSize() == FILE_NAME_NAME_LENGTH) {
			// The null byte may be missing if the item fills the inode
			const uint8* end = smallData->Data() + smallData->DataSize();
			if (end >= (const uint8*)node + node->InodeSize() || *end != '\0')
				return NULL;
			return (const char*)smallData->Data();
		}
	}
	return NULL;
}


/*!	Copies the node's name into the provided buffer.
	The buffer should be B_FILE_NAME_LENGTH bytes large.
*/
status_t
Inode::GetName(char* buffer, size_t size) const
{
	NodeGetter node(fVolume);
	status_t status = node.SetTo(this);
	if (status != B_OK)
		return status;

	RecursiveLocker locker(fSmallDataLock);

	const char* name = Name(node.Node());
	if (name == NULL)
		return B_ENTRY_NOT_FOUND;

	strlcpy(buffer, name, size);
	return B_OK;
}


/*!	Changes or set the name of a file: in the inode small_data section only, it
	doesn't change it in the parent directory's b+tree.
	Note that you need to write back the inode yourself after having called
	that method. It suffers from the same API decision as AddSmallData() does
	(and for the same reason).
*/
status_t
Inode::SetName(Transaction& transaction, const char* name)
{
	if (name == NULL || *name == '\0')
		return B_BAD_VALUE;

	NodeGetter node(fVolume);
	status_t status = node.SetToWritable(transaction, this);
	if (status != B_OK)
		return status;

	const char nameTag[2] = {FILE_NAME_NAME, 0};

	return _AddSmallData(transaction, node, nameTag, FILE_NAME_TYPE, 0,
		(uint8*)name, strlen(name), true);
}


status_t
Inode::_RemoveAttribute(Transaction& transaction, const char* name,
	bool hasIndex, Index* index)
{
	// remove the attribute file if it exists
	Vnode vnode(fVolume, Attributes());
	Inode* attributes;
	status_t status = vnode.Get(&attributes);
	if (status < B_OK)
		return status;

	// update index
	if (index != NULL) {
		Inode* attribute;
		if ((hasIndex || fVolume->CheckForLiveQuery(name))
			&& GetAttribute(name, &attribute) == B_OK) {
			uint8 data[MAX_INDEX_KEY_LENGTH];
			size_t length = MAX_INDEX_KEY_LENGTH;
			if (attribute->ReadAt(0, data, &length) == B_OK) {
				index->Update(transaction, name, attribute->Type(), data,
					length, NULL, 0, this);
			}

			ReleaseAttribute(attribute);
		}
	}

	if ((status = attributes->Remove(transaction, name)) < B_OK)
		return status;

	if (attributes->IsEmpty()) {
		attributes->WriteLockInTransaction(transaction);

		// remove attribute directory (don't fail if that can't be done)
		if (remove_vnode(fVolume->FSVolume(), attributes->ID()) == B_OK) {
			// update the inode, so that no one will ever doubt it's deleted :-)
			attributes->Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_DELETED);
			if (attributes->WriteBack(transaction) == B_OK) {
				Attributes().SetTo(0, 0, 0);
				WriteBack(transaction);
			} else {
				unremove_vnode(fVolume->FSVolume(), attributes->ID());
				attributes->Node().flags
					&= ~HOST_ENDIAN_TO_BFS_INT32(INODE_DELETED);
			}
		}
	}

	return status;
}


/*!	Reads data from the specified attribute.
	This is a high-level attribute function that understands attributes
	in the small_data section as well as real attribute files.
*/
status_t
Inode::ReadAttribute(const char* name, int32 type, off_t pos, uint8* buffer,
	size_t* _length)
{
	if (pos < 0)
		pos = 0;

	// search in the small_data section (which has to be locked first)
	{
		NodeGetter node(fVolume);
		status_t status = node.SetTo(this);
		if (status != B_OK)
			return status;

		RecursiveLocker locker(fSmallDataLock);

		small_data* smallData = FindSmallData(node.Node(), name);
		if (smallData != NULL) {
			size_t length = *_length;
			if (pos >= smallData->data_size) {
				*_length = 0;
				return B_OK;
			}
			if (length + pos > smallData->DataSize())
				length = smallData->DataSize() - pos;

			status_t error = user_memcpy(buffer, smallData->Data() + pos,
				length);
			*_length = length;
			return error;
		}
	}

	// search in the attribute directory
	Inode* attribute;
	status_t status = GetAttribute(name, &attribute);
	if (status == B_OK) {
		// Like read(), wait for a write that grows the attribute. An attribute
		// file only grows inside a transaction that is already running
		// (WriteAttribute(), or _MakeSpaceForSmallData() moving it out of the
		// small_data section), so its gap lock is only held exclusively by the
		// owner of the journal; callers in a transaction (CheckVisitor) can
		// wait for it, too.
		status = attribute->ReadFileAt(pos, (uint8*)buffer, _length);

		ReleaseAttribute(attribute);
	}

	RETURN_ERROR(status);
}


/*!	Writes data to the specified attribute.
	This is a high-level attribute function that understands attributes
	in the small_data section as well as real attribute files.
*/
status_t
Inode::WriteAttribute(Transaction& transaction, const char* name, int32 type,
	off_t pos, const uint8* buffer, size_t* _length, bool* _created)
{
	if (pos < 0)
		return B_BAD_VALUE;

	// needed to maintain the index
	uint8 oldBuffer[MAX_INDEX_KEY_LENGTH];
	uint8* oldData = NULL;
	size_t oldLength = 0;
	bool created = false;

	// TODO: we actually depend on that the contents of "buffer" are constant.
	// If they get changed during the write (hey, user programs), we may mess
	// up our index trees!
	// TODO: for attribute files, we need to log the first
	// MAX_INDEX_KEY_LENGTH bytes of the data stream, or the same as above
	// might happen.

	Index index(fVolume);
	bool hasIndex = index.SetTo(name) == B_OK;

	Inode* attribute = NULL;
	status_t status = B_OK;

	if (GetAttribute(name, &attribute) != B_OK) {
		// No attribute inode exists yet

		// save the old attribute data
		NodeGetter node(fVolume);
		status = node.SetToWritable(transaction, this);
		if (status != B_OK)
			return status;

		recursive_lock_lock(&fSmallDataLock);

		small_data* smallData = FindSmallData(node.Node(), name);
		if (smallData != NULL) {
			oldLength = smallData->DataSize();
			if (oldLength > 0) {
				if (oldLength > MAX_INDEX_KEY_LENGTH)
					oldLength = MAX_INDEX_KEY_LENGTH;
				memcpy(oldData = oldBuffer, smallData->Data(), oldLength);
			}
		} else
			created = true;

		recursive_lock_unlock(&fSmallDataLock);

		// if the attribute doesn't exist yet (as a file), try to put it in the
		// small_data section first - if that fails (due to insufficent space),
		// create a real attribute file
		status = _AddSmallData(transaction, node, name, type, pos, buffer,
			*_length);
		if (status == B_DEVICE_FULL) {
			status = CreateAttribute(transaction, name, type, &attribute);
			if (status != B_OK)
				RETURN_ERROR(status);

			if (smallData != NULL) {
				// There is no space left for the new data in the small data
				// section: remove the old attribute from it. Unless this write
				// replaces the attribute, its file gets the old data first.
				// Only the owner of the journal changes the small data section,
				// so smallData is still valid.
				if (pos > 0) {
					size_t keptLength = smallData->DataSize();
					status = attribute->WriteAt(transaction, 0,
						smallData->Data(), &keptLength);
				}
				if (status == B_OK)
					status = _RemoveSmallData(transaction, node, name);
				if (status != B_OK) {
					ReleaseAttribute(attribute);
					RETURN_ERROR(status);
				}
			}
		} else if (status == B_OK) {
			// Update status time on attribute write
			Node().status_change_time = HOST_ENDIAN_TO_BFS_INT64(
				bfs_inode::ToInode(real_time_clock_usecs()));

			status = WriteBack(transaction);
		}
	}

	if (attribute != NULL) {
		WriteLocker writeLocker(attribute->fLock);

		if (pos == 0 && (hasIndex || fVolume->CheckForLiveQuery(name))) {
			// Save the old attribute data (if this fails, oldLength will
			// reflect it). The index is only updated for a write at the
			// start, see below. An attribute that was just created with the
			// old data must not be read here: it is locked by the transaction.
			while (attribute->Size() > 0) {
				bigtime_t oldModified = attribute->LastModified();
				writeLocker.Unlock();

				oldLength = MAX_INDEX_KEY_LENGTH;
				if (attribute->ReadAt(0, oldBuffer, &oldLength) == B_OK)
					oldData = oldBuffer;

				writeLocker.Lock();

				// Read until the data hasn't changed in between
				if (oldModified == attribute->LastModified())
					break;

				oldLength = 0;
			}
		}

		// Check if the data fits into the small_data section again. Only a
		// write at the start may move the attribute back, as it replaces it:
		// the rest of the file would be lost with any other write.
		NodeGetter node(fVolume);
		status = node.SetToWritable(transaction, this);
		if (status != B_OK) {
			writeLocker.Unlock();
			ReleaseAttribute(attribute);
			return status;
		}

		status = B_DEVICE_FULL;
		if (pos == 0) {
			status = _AddSmallData(transaction, node, name, type, pos, buffer,
				*_length);
		}

		if (status == B_OK) {
			// it does - remove its file
			writeLocker.Unlock();
			WriteLockInTransaction(transaction);
				// _RemoveAttribute() may change our attributes run
			status = _RemoveAttribute(transaction, name, false, NULL);
		} else {
			// The attribute type might have been changed - we need to
			// adopt the new one
			attribute->Node().type = HOST_ENDIAN_TO_BFS_INT32(type);
			status = attribute->WriteBack(transaction);
			writeLocker.Unlock();

			if (status == B_OK) {
				status = attribute->WriteAt(transaction, pos, buffer,
					_length);
			}
		}

		if (status == B_OK) {
			// Update status time on attribute write
			Node().status_change_time = HOST_ENDIAN_TO_BFS_INT64(
				bfs_inode::ToInode(real_time_clock_usecs()));

			status = WriteBack(transaction);
		}

		attribute->WriteLockInTransaction(transaction);
		ReleaseAttribute(attribute);
	}

	// TODO: find a better way than this "pos" thing (the begin of the old key
	//	must be copied to the start of the new one for a comparison)
	if (status == B_OK && pos == 0) {
		// Index only the first MAX_INDEX_KEY_LENGTH bytes
		uint16 length = *_length;
		if (length > MAX_INDEX_KEY_LENGTH)
			length = MAX_INDEX_KEY_LENGTH;

		uint8 indexBuffer[MAX_INDEX_KEY_LENGTH];
		// _AddSmallData() already read the buffer
		user_memcpy(indexBuffer, buffer, length);

		// Update index. Note, Index::Update() may be called even if
		// initializing the index failed - it will just update the live
		// queries in this case
		if (pos < length || (uint64)pos < (uint64)oldLength) {
			status = index.Update(transaction, name, type, oldData, oldLength,
				indexBuffer, length, this);
			if (status == B_BAD_INDEX)
				status = B_OK;
		}
	}

	if (_created != NULL)
		*_created = created;

	return status;
}


/*!	Removes the specified attribute from the inode.
	This is a high-level attribute function that understands attributes
	in the small_data section as well as real attribute files.
*/
status_t
Inode::RemoveAttribute(Transaction& transaction, const char* name)
{
	Index index(fVolume);
	bool hasIndex = index.SetTo(name) == B_OK;
	NodeGetter node(fVolume);
	status_t status = node.SetTo(this);
	if (status != B_OK)
		return status;

	// update index for attributes in the small_data section
	{
		RecursiveLocker _(fSmallDataLock);

		small_data* smallData = FindSmallData(node.Node(), name);
		if (smallData != NULL) {
			uint32 length = smallData->DataSize();
			if (length > MAX_INDEX_KEY_LENGTH)
				length = MAX_INDEX_KEY_LENGTH;
			status = index.Update(transaction, name, smallData->Type(),
				smallData->Data(), length, NULL, 0, this);
			if (status != B_OK && status != B_BAD_INDEX)
				return status;
		}
	}

	status = _RemoveSmallData(transaction, node, name);
	if (status == B_ENTRY_NOT_FOUND && !Attributes().IsZero()) {
		// remove the attribute file if it exists
		status = _RemoveAttribute(transaction, name, hasIndex, &index);
		if (status == B_OK) {
			Node().status_change_time = HOST_ENDIAN_TO_BFS_INT64(
				bfs_inode::ToInode(real_time_clock_usecs()));
			WriteBack(transaction);
		}
	}

	return status;
}


/*!	Returns the attribute inode with the specified \a name, in case it exists.
	This method can only return real attribute files; the attributes in the
	small data section are ignored.
*/
status_t
Inode::GetAttribute(const char* name, Inode** _attribute)
{
	// does this inode even have attributes?
	if (Attributes().IsZero())
		return B_ENTRY_NOT_FOUND;

	Vnode vnode(fVolume, Attributes());
	Inode* attributes;
	if (vnode.Get(&attributes) < B_OK) {
		FATAL(("get_vnode() failed in Inode::GetAttribute(name = \"%s\")\n",
			name));
		return B_ERROR;
	}

	BPlusTree* tree = attributes->Tree();
	if (tree == NULL)
		return B_BAD_VALUE;

	InodeReadLocker locker(attributes);

	ino_t id;
	status_t status = tree->Find((uint8*)name, (uint16)strlen(name), &id);
	if (status == B_OK) {
		Vnode vnode(fVolume, id);
		Inode* inode;
		// Check if the attribute is really an attribute
		if (vnode.Get(&inode) != B_OK || !inode->IsAttribute())
			return B_ERROR;

		*_attribute = inode;
		vnode.Keep();
		return B_OK;
	}

	return status;
}


void
Inode::ReleaseAttribute(Inode* attribute)
{
	if (attribute == NULL)
		return;

	put_vnode(fVolume->FSVolume(), attribute->ID());
}


status_t
Inode::CreateAttribute(Transaction& transaction, const char* name, uint32 type,
	Inode** attribute)
{
	// do we need to create the attribute directory first?
	if (Attributes().IsZero()) {
		status_t status = Inode::Create(transaction, this, NULL,
			S_ATTR_DIR | S_DIRECTORY | 0666, 0, 0, NULL);
		if (status < B_OK)
			RETURN_ERROR(status);
	}
	Vnode vnode(fVolume, Attributes());
	Inode* attributes;
	if (vnode.Get(&attributes) < B_OK)
		return B_ERROR;

	// Inode::Create() locks the inode for us
	return Inode::Create(transaction, attributes, name,
		S_ATTR | S_FILE | 0666, 0, type, NULL, NULL, attribute);
}


//	#pragma mark - directory tree


bool
Inode::IsEmpty()
{
	TreeIterator iterator(fTree);

	uint32 count = 0;
	char name[MAX_INDEX_KEY_LENGTH + 1];
	uint16 length;
	ino_t id;
	while (iterator.GetNextEntry(name, &length, MAX_INDEX_KEY_LENGTH + 1,
			&id) == B_OK) {
		if ((Mode() & (S_ATTR_DIR | S_INDEX_DIR)) != 0)
			return false;

		// Unlike index and attribute directories, directories
		// for standard files always contain ".", and "..", so
		// we need to ignore those two
		if (++count > 2 || (strcmp(".", name) != 0 && strcmp("..", name) != 0))
			return false;
	}
	return true;
}


status_t
Inode::ContainerContentsChanged(Transaction& transaction)
{
	ASSERT(!InLastModifiedIndex());

	Node().last_modified_time = Node().status_change_time
		= HOST_ENDIAN_TO_BFS_INT64(bfs_inode::ToInode(real_time_clock_usecs()));

	return WriteBack(transaction);
}


//	#pragma mark - data stream


/*!	Computes the number of bytes this inode occupies in the file system.
	This includes the file meta blocks used for maintaining its data stream.

	TODO: However, the attributes in extra files are not really accounted for;
	depending on the speed penalty, this should be changed, though (the value
	could be cached in the inode structure or Inode object, though).
*/
off_t
Inode::AllocatedSize() const
{
	if (IsSymLink() && (Flags() & INODE_LONG_SYMLINK) == 0) {
		// This symlink does not have a data stream
		return Node().InodeSize();
	}

	const data_stream& data = Node().data;
	uint32 blockSize = fVolume->BlockSize();
	off_t size = blockSize;

	if (data.MaxDoubleIndirectRange() != 0) {
		off_t doubleIndirectSize = data.MaxDoubleIndirectRange()
			- data.MaxIndirectRange();
		int32 indirectSize = double_indirect_max_indirect_size(
			data.double_indirect.Length(), fVolume->BlockSize());
		if (indirectSize <= 0) {
			// damaged: a double indirect range, but no run for it
			return size;
		}

		size += (2 * data.double_indirect.Length()
				+ doubleIndirectSize / indirectSize)
			* blockSize + data.MaxDoubleIndirectRange();
	} else if (data.MaxIndirectRange() != 0)
		size += data.indirect.Length() + data.MaxIndirectRange();
	else
		size += data.MaxDirectRange();

	if (!Node().attributes.IsZero()) {
		// TODO: to make this exact, we'd had to count all attributes
		size += 2 * blockSize;
			// 2 blocks, one for the attributes inode, one for its B+tree
	}

	return size;
}


/*!	Finds the block_run where "pos" is located in the data_stream of
	the inode.
	If successful, "offset" will then be set to the file offset
	of the block_run returned; so "pos - offset" is for the block_run
	what "pos" is for the whole stream.
	The caller has to make sure that "pos" is inside the stream.
*/
status_t
Inode::FindBlockRun(off_t pos, block_run& run, off_t& offset)
{
	data_stream* data = &Node().data;

	// find matching block run

	if (data->MaxIndirectRange() > 0 && pos >= data->MaxDirectRange()) {
		if (data->MaxDoubleIndirectRange() > 0
			&& pos >= data->MaxIndirectRange()) {
			// access to double indirect blocks

			CachedBlock cached(fVolume);

			int32 runsPerBlock;
			int32 directSize;
			int32 indirectSize;
			get_double_indirect_sizes(data->double_indirect.Length(),
				fVolume->BlockSize(), runsPerBlock, directSize, indirectSize);
			if (directSize <= 0 || indirectSize <= 0)
				RETURN_ERROR(B_BAD_DATA);

			off_t start = pos - data->MaxIndirectRange();
			int32 index = start / indirectSize;

			status_t status = cached.SetTo(fVolume->ToBlock(
				data->double_indirect) + index / runsPerBlock);
			if (status != B_OK)
				RETURN_ERROR(status);

			block_run* indirect = (block_run*)cached.Block();
			int32 current = (start % indirectSize) / directSize;

			status = cached.SetTo(fVolume->ToBlock(indirect[
				index % runsPerBlock]) + current / runsPerBlock);
			if (status != B_OK)
				RETURN_ERROR(status);

			indirect = (block_run*)cached.Block();
			run = indirect[current % runsPerBlock];
			if (run.Length() != data->double_indirect.Length())
				RETURN_ERROR(B_BAD_DATA);

			offset = data->MaxIndirectRange() + (index * indirectSize)
				+ (current * directSize);
		} else {
			// access to indirect blocks

			int32 runsPerBlock = fVolume->BlockSize() / sizeof(block_run);
			off_t runBlockEnd = data->MaxDirectRange();

			CachedBlock cached(fVolume);
			off_t block = fVolume->ToBlock(data->indirect);

			for (int32 i = 0; i < data->indirect.Length(); i++) {
				status_t status = cached.SetTo(block + i);
				if (status != B_OK)
					RETURN_ERROR(status);

				block_run* indirect = (block_run*)cached.Block();
				int32 current = -1;
				while (++current < runsPerBlock) {
					if (indirect[current].IsZero())
						break;

					runBlockEnd += (uint32)indirect[current].Length()
						<< cached.BlockShift();
					if (runBlockEnd > pos) {
						run = indirect[current];
						offset = runBlockEnd - ((uint32)run.Length()
							<< cached.BlockShift());
						return fVolume->ValidateBlockRun(run);
					}
				}
			}
			RETURN_ERROR(B_ERROR);
		}
	} else {
		// access from direct blocks

		off_t runBlockEnd = 0LL;
		int32 current = -1;

		while (++current < NUM_DIRECT_BLOCKS) {
			if (data->direct[current].IsZero())
				break;

			runBlockEnd += (uint32)data->direct[current].Length()
				<< fVolume->BlockShift();
			if (runBlockEnd > pos) {
				run = data->direct[current];
				offset = runBlockEnd
					- ((uint32)run.Length() << fVolume->BlockShift());
				return fVolume->ValidateBlockRun(run);
			}
		}

		return B_ENTRY_NOT_FOUND;
	}
	return fVolume->ValidateBlockRun(run);
}


status_t
Inode::ReadAt(off_t pos, uint8* buffer, size_t* _length)
{
	return file_cache_read(FileCache(), NULL, pos, buffer, _length);
}


/*!	Reads file data for read(). Unlike ReadAt(), it waits for a write that
	grows the file: such a write raises the size and allocates the new blocks
	before its data is in the file cache, and a read in between would get the
	old contents of those blocks from the disk, which may be the data of a
	deleted file.
	The caller must not hold fLock or be in a transaction: a growing write
	holds fGapLock while it waits for both.
*/
status_t
Inode::ReadFileAt(off_t pos, uint8* buffer, size_t* _length)
{
	rw_lock_read_lock(&fGapLock);
	status_t status = ReadAt(pos, buffer, _length);
	rw_lock_read_unlock(&fGapLock);
	return status;
}


status_t
Inode::WriteAt(Transaction& transaction, off_t pos, const uint8* buffer,
	size_t* _length)
{
	InodeReadLocker locker(this);

	// update the last modification time in memory, it will be written
	// back to the inode, and the index when the file is closed
	// TODO: should update the internal last modified time only at this point!
	Node().last_modified_time = Node().status_change_time
		= HOST_ENDIAN_TO_BFS_INT64(bfs_inode::ToInode(real_time_clock_usecs()));

	// TODO: support INODE_LOGGED!

	size_t length = *_length;
	bool changeSize = (uint64)pos + (uint64)length > (uint64)Size();

	// set/check boundaries for pos/length
	if (pos < 0)
		return B_BAD_VALUE;

	locker.Unlock();

	// A write that grows the file zeroes the gap between the old end and
	// its position after it has released fLock (the file cache's I/O takes
	// fLock itself). Another write that sees the new size must not land in
	// that gap before it is zeroed, or the zeroes overwrite it (concurrent
	// writers, like QEMU's I/O threads on a growing disk image, lost data
	// that way). fGapLock keeps them apart: exclusive for a growing write,
	// shared for the others, and always taken before fLock.
	bool gapLockedExclusively = changeSize;
	if (gapLockedExclusively)
		rw_lock_write_lock(&fGapLock);
	else
		rw_lock_read_lock(&fGapLock);

	// the transaction doesn't have to be started already
	if (changeSize && !transaction.IsStarted())
		transaction.Start(fVolume, BlockNumber());

	WriteLocker writeLocker(fLock);

	// Work around possible race condition: Someone might have shrunken the file
	// while we had no lock.
	if ((uint64)pos + (uint64)length > (uint64)Size()) {
		if (!gapLockedExclusively) {
			// this write grows the file after all: it needs fGapLock
			// exclusively, which comes before fLock
			writeLocker.Unlock();
			rw_lock_read_unlock(&fGapLock);
			rw_lock_write_lock(&fGapLock);
			gapLockedExclusively = true;
			writeLocker.Lock();
		}
		if (!transaction.IsStarted()) {
			writeLocker.Unlock();
			transaction.Start(fVolume, BlockNumber());
			writeLocker.Lock();
		}
	}

	off_t oldSize = Size();
	status_t status = B_OK;

	bool grown = false;
	if ((uint64)pos + (uint64)length > (uint64)oldSize) {
		// let's grow the data stream to the size needed
		status = SetFileSize(transaction, pos + length);
		if (status != B_OK) {
			*_length = 0;
			writeLocker.Unlock();
		} else {
			grown = true;

			// TODO: In theory we would need to update the file size
			// index here as part of the current transaction - this might
			// just be a bit too expensive, but worth a try.

			// we need to write back the inode here because it has to
			// go into this transaction (we cannot wait until the file
			// is closed)
			status = WriteBack(transaction);
			writeLocker.Unlock();
		}
	} else
		writeLocker.Unlock();

	// An inode that was created in this transaction is still locked by it, and
	// must not be while its data is written: this thread may have to read a
	// page it writes only a part of, or write pages back when memory is low.
	// bfs_io() hands its read lock over to the thread that finishes the I/O,
	// which cannot be done with a read lock that is nested in our write lock.
	// As the transaction is started, no other thread can have set the flag.
	const bool lockedInTransaction = transaction.IsStarted()
		&& (Flags() & INODE_IN_TRANSACTION) != 0;
	if (lockedInTransaction)
		rw_lock_write_unlock(&fLock);

	if (status == B_OK) {
		if (oldSize < pos && gapLockedExclusively)
			status = FillGapWithZeros(oldSize, pos);

		// If we don't want to write anything, we can now return (we may
		// just have changed the file size using the position parameter)
		if (status == B_OK && length != 0)
			status = file_cache_write(FileCache(), NULL, pos, buffer, _length);
	}

	if (lockedInTransaction)
		rw_lock_write_lock(&fLock);

	// A growing write that did not get all its data into the file must not
	// keep the new size: the part it did not write would read what its new
	// blocks held before, data of deleted files, for example. Take the size
	// back to the end of what was written, or to the old size on an error
	// (the caller aborts the transaction then, but readers must not see the
	// new size until it has), while fGapLock still keeps other writers out.
	if (grown) {
		off_t keepSize = status == B_OK
			? max_c(oldSize, pos + (off_t)*_length) : oldSize;
		if (keepSize < pos + (off_t)length) {
			writeLocker.Lock();
			if (Size() > keepSize) {
				status_t shrinkStatus = SetFileSize(transaction, keepSize);
				if (status == B_OK)
					status = shrinkStatus;
			}
			writeLocker.Unlock();
		}
	}

	if (gapLockedExclusively)
		rw_lock_write_unlock(&fGapLock);
	else
		rw_lock_read_unlock(&fGapLock);

	if (transaction.IsStarted())
		WriteLockInTransaction(transaction);

	if (status != B_OK)
		RETURN_ERROR(status);
	return B_OK;
}


/*!	Writes at the end of the file (O_APPEND). Holding fGapLock exclusively
	from reading the size to the end of the write keeps another write from
	growing the file in between: two appending writers would otherwise both
	write at the same old end (POSIX.1-2017 XSH write(): no modification
	between moving to the end and writing). WriteAt() takes fGapLock again,
	which its write holder may do.
*/
status_t
Inode::Append(Transaction& transaction, const uint8* buffer, size_t* _length)
{
	WriteLocker gapLocker(fGapLock);

	off_t pos;
	{
		InodeReadLocker locker(this);
		pos = Size();
	}

	return WriteAt(transaction, pos, buffer, _length);
}


/*!	Fills the gap between the old file size and the new file size
	with zeros.
	It's more or less a copy of Inode::WriteAt() but it can handle
	length differences of more than just 4 GB, and it never uses
	the log, even if the INODE_LOGGED flag is set.
*/
status_t
Inode::FillGapWithZeros(off_t pos, off_t newSize)
{
	while (pos < newSize) {
		size_t size;
		if (newSize > pos + 1024 * 1024 * 1024)
			size = 1024 * 1024 * 1024;
		else
			size = newSize - pos;

		status_t status = file_cache_write(FileCache(), NULL, pos, NULL, &size);
		if (status < B_OK)
			return status;

		pos += size;
	}

	return B_OK;
}


/*!	Allocates \a length blocks, and clears their contents. Growing
	the indirect and double indirect range uses this method.
	The allocated block_run is saved in "run"
*/
status_t
Inode::_AllocateBlockArray(Transaction& transaction, block_run& run,
	size_t length, bool variableSize)
{
	if (!run.IsZero())
		return B_BAD_VALUE;

	status_t status = fVolume->Allocate(transaction, this, length, run,
		variableSize ? 1 : length);
	if (status != B_OK)
		return status;

	// make sure those blocks are empty
	CachedBlock cached(fVolume);
	off_t block = fVolume->ToBlock(run);

	for (int32 i = 0; i < run.Length(); i++) {
		status = cached.SetToWritable(transaction, block + i, true);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


/*! Adds \a run to \a data, allocating indirection blocks if necessary.
	If the block run cannot be added as is, due to constraints on block run
	size in the double indirect range, \a rest is set to the number of blocks
	that need to be shaved off the run and the function returns.

	If the physical stream size ends up larger than \a targetSize, the stream
	size is set to the target file size.
*/
status_t
Inode::_AddBlockRun(Transaction& transaction, data_stream* data, block_run run,
	off_t targetSize, int32* rest, off_t beginBlock, off_t endBlock)
{
	status_t status;

	if (rest)
		*rest = 0;

	bool cutSize = targetSize < data->Size()
		+ (run.Length() << fVolume->BlockShift());
		// if adding this block_run means overshooting the target stream size,
		// we need to set data->size to targetSize.

	// Direct block range

	if (data->Size() <= data->MaxDirectRange()) {
		// let's try to put them into the direct block range
		int32 free = 0;
		for (; free < NUM_DIRECT_BLOCKS; free++) {
			if (data->direct[free].IsZero())
				break;
		}

		if (free < NUM_DIRECT_BLOCKS) {
			// can we merge the last allocated run with the new one?
			int32 last = free - 1;
			if (free > 0 && data->direct[last].MergeableWith(run)) {
				data->direct[last].length = HOST_ENDIAN_TO_BFS_INT16(
					data->direct[last].Length() + run.Length());
			} else
				data->direct[free] = run;

			data->max_direct_range = HOST_ENDIAN_TO_BFS_INT64(
				data->MaxDirectRange()
				+ run.Length() * fVolume->BlockSize());
			data->size = cutSize ? HOST_ENDIAN_TO_BFS_INT64(targetSize)
				: data->max_direct_range;
			return B_OK;
		}
	}

	// Indirect block range

	if (data->Size() <= data->MaxIndirectRange()
		|| !data->MaxIndirectRange()) {
		CachedBlock cached(fVolume);
		block_run* runs = NULL;
		uint32 free = 0;
		off_t block;

		// if there is no indirect block yet, create one
		if (data->indirect.IsZero()) {
			status = _AllocateBlockArray(transaction, data->indirect,
				NUM_ARRAY_BLOCKS, true);
			if (status != B_OK)
				return status;

			data->max_indirect_range = data->max_direct_range;
			// insert the block_run in the first block
			status = cached.SetTo(data->indirect);
			if (status != B_OK)
				return status;

			runs = (block_run*)cached.Block();
		} else {
			uint32 numberOfRuns = fVolume->BlockSize() / sizeof(block_run);
			block = fVolume->ToBlock(data->indirect);

			// search first empty entry
			int32 i = 0;
			for (; i < data->indirect.Length(); i++) {
				status = cached.SetTo(block + i);
				if (status != B_OK)
					return status;

				runs = (block_run*)cached.Block();
				for (free = 0; free < numberOfRuns; free++)
					if (runs[free].IsZero())
						break;

				if (free < numberOfRuns)
					break;
			}
			if (i == data->indirect.Length())
				runs = NULL;
		}

		if (runs != NULL) {
			// try to insert the run to the last one - note that this
			// doesn't take block borders into account, so it could be
			// further optimized
			cached.MakeWritable(transaction);

			int32 last = free - 1;
			if (free > 0 && runs[last].MergeableWith(run)) {
				runs[last].length = HOST_ENDIAN_TO_BFS_INT16(
					runs[last].Length() + run.Length());
			} else
				runs[free] = run;

			data->max_indirect_range = HOST_ENDIAN_TO_BFS_INT64(
				data->MaxIndirectRange()
				+ (run.Length() << fVolume->BlockShift()));
			data->size = cutSize ? HOST_ENDIAN_TO_BFS_INT64(targetSize)
				: data->max_indirect_range;
			return B_OK;
		}
	}

	// Double indirect block range

	if (data->Size() <= data->MaxDoubleIndirectRange()
		|| !data->max_double_indirect_range) {
		// We make sure here that we have this minimum allocated, so if
		// the allocation succeeds, we don't run into an endless loop.
		uint16 doubleIndirectBlockLength;
		if (!data->max_double_indirect_range)
			doubleIndirectBlockLength = _DoubleIndirectBlockLength();
		else
			doubleIndirectBlockLength = data->double_indirect.Length();

		if ((run.Length() % doubleIndirectBlockLength) != 0) {
			// The number of allocated blocks isn't a multiple of
			// 'doubleIndirectBlockLength', so we return and let the caller
			// change this. This can happen the first time the stream grows
			// into the double indirect range.
			if (rest) {
				*rest = run.Length() % doubleIndirectBlockLength;
				return B_OK;
			}

			// the caller didn't expect rest
			return B_BAD_VALUE;
		}

		// if there is no double indirect block yet, create one
		if (data->double_indirect.IsZero()) {
			status = _AllocateBlockArray(transaction,
				data->double_indirect, _DoubleIndirectBlockLength());
			if (status != B_OK)
				return status;

			data->max_double_indirect_range = data->max_indirect_range;
		}

		// calculate the index where to insert the new blocks

		int32 runsPerBlock;
		int32 directSize;
		int32 indirectSize;
		get_double_indirect_sizes(data->double_indirect.Length(),
			fVolume->BlockSize(), runsPerBlock, directSize, indirectSize);
		if (directSize <= 0 || indirectSize <= 0)
			return B_BAD_DATA;

		off_t start = data->MaxDoubleIndirectRange()
			- data->MaxIndirectRange();
		int32 indirectIndex = start / indirectSize;
		int32 index = (start % indirectSize) / directSize;
		int32 runsPerArray = runsPerBlock * doubleIndirectBlockLength;

		// distribute the blocks to the array and allocate
		// new array blocks when needed

		CachedBlock cached(fVolume);
		CachedBlock cachedDirect(fVolume);
		block_run* array = NULL;
		uint32 runLength = run.Length();

		while (run.length != 0) {
			// get the indirect array block
			if (array == NULL) {
				uint32 block = indirectIndex / runsPerBlock;
				if (block >= doubleIndirectBlockLength)
					return EFBIG;

				status = cached.SetTo(fVolume->ToBlock(
					data->double_indirect) + block);
				if (status != B_OK)
					return status;

				array = (block_run*)cached.Block();
			}

			do {
				// do we need a new array block?
				if (array[indirectIndex % runsPerBlock].IsZero()) {
					cached.MakeWritable(transaction);

					status = _AllocateBlockArray(transaction,
						array[indirectIndex % runsPerBlock],
						data->double_indirect.Length());
						if (status != B_OK)
							return status;
				}

				status = cachedDirect.SetToWritable(transaction,
					fVolume->ToBlock(array[indirectIndex
						% runsPerBlock]) + index / runsPerBlock);
				if (status != B_OK)
					return status;

				block_run* runs = (block_run*)cachedDirect.Block();

				do {
					// insert the block_run into the array
					runs[index % runsPerBlock] = run;
					runs[index % runsPerBlock].length
						= HOST_ENDIAN_TO_BFS_INT16(doubleIndirectBlockLength);

					// alter the remaining block_run
					run.start = HOST_ENDIAN_TO_BFS_INT16(run.Start()
						+ doubleIndirectBlockLength);
					run.length = HOST_ENDIAN_TO_BFS_INT16(run.Length()
						- doubleIndirectBlockLength);
				} while ((++index % runsPerBlock) != 0 && run.length);
			} while ((index % runsPerArray) != 0 && run.length);

			if (index == runsPerArray)
				index = 0;
			if (++indirectIndex % runsPerBlock == 0) {
				array = NULL;
				index = 0;
			}
		}

		data->max_double_indirect_range = HOST_ENDIAN_TO_BFS_INT64(
			data->MaxDoubleIndirectRange()
			+ (runLength << fVolume->BlockShift()));
		data->size = cutSize ? HOST_ENDIAN_TO_BFS_INT64(targetSize)
			: data->max_double_indirect_range;

		return B_OK;
	}

	RETURN_ERROR(EFBIG);
}


/*!	Grows the stream to \a size, and fills the direct/indirect/double indirect
	ranges with the runs.
	This method will also determine the size of the preallocation, if any.
*/
status_t
Inode::_GrowStream(Transaction& transaction, off_t size)
{
	data_stream* data = &Node().data;

	// is the data stream already large enough to hold the new size?
	// (can be the case with preallocated blocks)
	if (size < data->MaxDirectRange()
		|| size < data->MaxIndirectRange()
		|| size < data->MaxDoubleIndirectRange()) {
		data->size = HOST_ENDIAN_TO_BFS_INT64(size);
		return B_OK;
	}

	// how many bytes are still needed? (unused ranges are always zero)
	uint16 minimum = 1;
	off_t bytes;
	if (data->Size() < data->MaxDoubleIndirectRange()) {
		bytes = size - data->MaxDoubleIndirectRange();
		// The double indirect range can only handle multiples of
		// its base length
		minimum = data->double_indirect.Length();
	} else if (data->Size() < data->MaxIndirectRange())
		bytes = size - data->MaxIndirectRange();
	else if (data->Size() < data->MaxDirectRange())
		bytes = size - data->MaxDirectRange();
	else {
		// no preallocation left to be used
		bytes = size - data->Size();
		if (data->MaxDoubleIndirectRange() > 0)
			minimum = data->double_indirect.Length();
	}

	// do we have enough free blocks on the disk?
	off_t blocksNeeded = (bytes + fVolume->BlockSize() - 1)
		>> fVolume->BlockShift();
	if (blocksNeeded > fVolume->FreeBlocks())
		return B_DEVICE_FULL;

	off_t blocksRequested = blocksNeeded;
		// because of preallocations and partial allocations, the number of
		// blocks we need to allocate may be different from the one we request
		// from the block allocator

	// Should we preallocate some blocks?
	// Attributes, attribute directories, and long symlinks usually won't get
	// that big, and should stay close to the inode - preallocating could be
	// counterproductive.
	// Also, if free disk space is tight, don't preallocate.
	if (!IsAttribute() && !IsAttributeDirectory() && !IsSymLink()
		&& fVolume->FreeBlocks() > 128) {
		off_t roundTo = 0;
		if (IsFile()) {
			// Request preallocated blocks depending on the file size and growth
			if (size < 1 * 1024 * 1024 && bytes < 512 * 1024) {
				// Preallocate 64 KB for file sizes <1 MB and grow rates <512 KB
				roundTo = 65536 >> fVolume->BlockShift();
			} else if (size < 32 * 1024 * 1024 && bytes <= 1 * 1024 * 1024) {
				// Preallocate 512 KB for file sizes between 1 MB and 32 MB, and
				// grow rates smaller than 1 MB
				roundTo = (512 * 1024) >> fVolume->BlockShift();
			} else {
				// Preallocate 1/16 of the file size (ie. 4 MB for 64 MB,
				// 64 MB for 1 GB)
				roundTo = size >> (fVolume->BlockShift() + 4);
			}
		} else if (IsIndex()) {
			// Always preallocate 64 KB for index directories
			roundTo = 65536 >> fVolume->BlockShift();
		} else {
			// Preallocate only 4 KB - directories only get trimmed when their
			// vnode is flushed, which might not happen very often.
			roundTo = 4096 >> fVolume->BlockShift();
		}
		if (roundTo > 1) {
			// Round to next "roundTo" block count
			blocksRequested = ((blocksNeeded + roundTo) / roundTo) * roundTo;
		}
	}

	while (blocksNeeded > 0) {
		// the requested blocks do not need to be returned with a
		// single allocation, so we need to iterate until we have
		// enough blocks allocated

		// If data has a double_indirect block, we're adding block_run:s to
		// the double indirect range.
		if (!data->double_indirect.IsZero())
			minimum = data->double_indirect.Length();

		if (minimum > 1) {
			// make sure that "blocks" is a multiple of minimum
			blocksRequested = round_up(blocksRequested, minimum);
		}

		block_run run;
		status_t status = fVolume->Allocate(transaction, this, blocksRequested,
			run, minimum);
		if (status != B_OK)
			return status;

		// okay, we have the needed blocks, so just distribute them to the
		// different ranges of the stream (direct, indirect & double indirect)

		blocksNeeded -= run.Length();
		// don't preallocate if the first allocation was already too small
		blocksRequested = blocksNeeded;

		int32 rest;
		status = _AddBlockRun(transaction, data, run, size, &rest);
		if (status != B_OK)
			return status;

		if (rest != 0) {
			// We've entered the double indirect range, and the number of
			// allocated blocks isn't a multiple of 'doubleIndirectBlockLength'

			minimum = _DoubleIndirectBlockLength();

			// Free the remaining blocks that don't fit into this multiple.
			run.length = HOST_ENDIAN_TO_BFS_INT16(run.Length() - rest);

			status = fVolume->Free(transaction,
				block_run::Run(run.AllocationGroup(),
				run.Start() + run.Length(), rest));
			if (status != B_OK)
				return status;

			blocksNeeded += rest;
			blocksRequested = round_up(blocksNeeded, minimum);

			// Are there any blocks left in the run? If not, allocate
			// a new one
			if (run.length == 0)
				continue;

			// Add what is left of the run: blocksNeeded already counts it
			// as added, and nothing else would know about its blocks.
			status = _AddBlockRun(transaction, data, run, size, NULL);
			if (status != B_OK)
				return status;
		}
	}
	// update the size of the data stream
	data->size = HOST_ENDIAN_TO_BFS_INT64(size);

	return B_OK;
}


size_t
Inode::_DoubleIndirectBlockLength() const
{
	if (fVolume->BlockSize() > DOUBLE_INDIRECT_ARRAY_SIZE)
		return 1;

	return DOUBLE_INDIRECT_ARRAY_SIZE / fVolume->BlockSize();
}


/*!	Frees the statically sized array of the double indirect part of a data
	stream.
*/
status_t
Inode::_FreeStaticStreamArray(Transaction& transaction, int32 level,
	block_run run, off_t size, off_t offset, off_t& max)
{
	int32 indirectSize;
	if (level == 0) {
		indirectSize = double_indirect_max_indirect_size(run.Length(),
			fVolume->BlockSize());
	} else {
		indirectSize = double_indirect_max_direct_size(run.Length(),
			fVolume->BlockSize());
	}
	if (indirectSize <= 0)
		return B_BAD_DATA;

	off_t start;
	if (size > offset)
		start = size - offset;
	else
		start = 0;

	int32 index = start / indirectSize;
	int32 runsPerBlock = fVolume->BlockSize() / sizeof(block_run);

	CachedBlock cached(fVolume);
	off_t blockNumber = fVolume->ToBlock(run);

	// set the file offset to the current block run
	offset += (off_t)index * indirectSize;

	for (int32 i = index / runsPerBlock; i < run.Length(); i++) {
		status_t status = cached.SetToWritable(transaction, blockNumber + i);
		if (status != B_OK)
			RETURN_ERROR(status);

		block_run* array = (block_run*)cached.WritableBlock();

		for (index = index % runsPerBlock; index < runsPerBlock; index++) {
			if (array[index].IsZero()) {
				// we also want to break out of the outer loop
				i = run.Length();
				break;
			}

			status_t status = B_OK;
			if (level == 0) {
				status = _FreeStaticStreamArray(transaction, 1, array[index],
					size, offset, max);
				if (status == B_OK && offset >= size) {
					// nothing of this array is used anymore: free its blocks
					// as well, not only the runs it pointed to
					status = fVolume->Free(transaction, array[index]);
				}
			} else if (offset >= size)
				status = fVolume->Free(transaction, array[index]);
			else
				max = HOST_ENDIAN_TO_BFS_INT64(offset + indirectSize);

			if (status < B_OK)
				RETURN_ERROR(status);

			if (offset >= size) {
				array[index].SetTo(0, 0, 0);

				// The stream now ends before this run. When the new size
				// is on a run boundary, no run is kept to set "max" above,
				// and the stream claimed the freed runs as preallocated.
				if ((off_t)BFS_ENDIAN_TO_HOST_INT64(max) > offset)
					max = HOST_ENDIAN_TO_BFS_INT64(offset);
			}

			offset += indirectSize;
		}
		index = 0;
	}
	return B_OK;
}


/*!	Frees all block_runs in the array which come after the specified size.
	It also trims the last block_run that contain the size.
	"offset" and "max" are maintained until the last block_run that doesn't
	have to be freed - after this, the values won't be correct anymore, but
	will still assure correct function for all subsequent calls.
	"max" is considered to be in file system byte order.
*/
status_t
Inode::_FreeStreamArray(Transaction& transaction, block_run* array,
	uint32 arrayLength, off_t size, off_t& offset, off_t& max)
{
	PRINT(("FreeStreamArray: arrayLength %" B_PRId32 ", size %" B_PRIdOFF
		", offset %" B_PRIdOFF ", max %" B_PRIdOFF "\n", arrayLength, size,
		offset, max));

	off_t newOffset = offset;
	uint32 i = 0;
	for (; i < arrayLength; i++, offset = newOffset) {
		if (array[i].IsZero())
			break;

		newOffset += (off_t)array[i].Length() << fVolume->BlockShift();
		if (newOffset <= size)
			continue;

		block_run run = array[i];

		// determine the block_run to be freed
		if (newOffset > size && offset < size) {
			// free partial block_run (and update the original block_run)
			run.start = HOST_ENDIAN_TO_BFS_INT16(array[i].Start()
				+ ((size + fVolume->BlockSize() - 1 - offset)
					>> fVolume->BlockShift()));
				// round to next block
			array[i].length = HOST_ENDIAN_TO_BFS_INT16(run.Start()
				- array[i].Start());
			run.length = HOST_ENDIAN_TO_BFS_INT16(run.Length()
				- array[i].Length());

			if (run.length == 0)
				continue;

			// update maximum range
			max = HOST_ENDIAN_TO_BFS_INT64(offset + ((off_t)array[i].Length()
				<< fVolume->BlockShift()));
		} else {
			// free the whole block_run
			array[i].SetTo(0, 0, 0);

			if ((off_t)BFS_ENDIAN_TO_HOST_INT64(max) > offset)
				max = HOST_ENDIAN_TO_BFS_INT64(offset);
		}

		if (fVolume->Free(transaction, run) < B_OK)
			return B_IO_ERROR;
	}
	return B_OK;
}


status_t
Inode::_ShrinkStream(Transaction& transaction, off_t size)
{
	data_stream* data = &Node().data;
	status_t status;

	if (data->MaxDoubleIndirectRange() > size) {
		off_t maxDoubleIndirect = data->max_double_indirect_range;
			// gcc 4 work-around: "error: cannot bind packed field
			// 'data->data_stream::max_double_indirect_range' to 'off_t&'"
		status = _FreeStaticStreamArray(transaction, 0, data->double_indirect,
			size, data->MaxIndirectRange(), maxDoubleIndirect);
		if (status != B_OK)
			return status;

		data->max_double_indirect_range = maxDoubleIndirect;

		if (size <= data->MaxIndirectRange()) {
			fVolume->Free(transaction, data->double_indirect);
			data->double_indirect.SetTo(0, 0, 0);
			data->max_double_indirect_range = 0;
		}
	}

	if (data->MaxIndirectRange() > size) {
		CachedBlock cached(fVolume);
		off_t block = fVolume->ToBlock(data->indirect);
		off_t offset = data->MaxDirectRange();

		for (int32 i = 0; i < data->indirect.Length(); i++) {
			status = cached.SetToWritable(transaction, block + i);
			if (status != B_OK)
				return status;

			block_run* array = (block_run*)cached.WritableBlock();

			off_t maxIndirect = data->max_indirect_range;
			if (_FreeStreamArray(transaction, array, fVolume->BlockSize()
					/ sizeof(block_run), size, offset, maxIndirect) != B_OK)
				return B_IO_ERROR;

			data->max_indirect_range = maxIndirect;
		}
		if (data->max_direct_range == data->max_indirect_range) {
			fVolume->Free(transaction, data->indirect);
			data->indirect.SetTo(0, 0, 0);
			data->max_indirect_range = 0;
		}
	}

	if (data->MaxDirectRange() > size) {
		off_t offset = 0;
		off_t maxDirect = data->max_direct_range;
		status = _FreeStreamArray(transaction, data->direct, NUM_DIRECT_BLOCKS,
			size, offset, maxDirect);
		if (status != B_OK)
			return status;

		data->max_direct_range = maxDirect;
	}

	data->size = HOST_ENDIAN_TO_BFS_INT64(size);
	return B_OK;
}


status_t
Inode::SetFileSize(Transaction& transaction, off_t size)
{
	if (size < 0)
		return B_BAD_VALUE;

	off_t oldSize = Size();

	if (size == oldSize)
		return B_OK;

	T(Resize(this, oldSize, size, false));

	// should the data stream grow or shrink?
	status_t status;
	if (size > oldSize) {
		status = _GrowStream(transaction, size);
		if (status < B_OK) {
			// if the growing of the stream fails, the whole operation
			// fails, so we should shrink the stream to its former size
			_ShrinkStream(transaction, oldSize);
		}
	} else
		status = _ShrinkStream(transaction, size);

	if (status < B_OK)
		return status;

	file_cache_set_size(FileCache(), size);
	file_map_set_size(Map(), size);

	return WriteBack(transaction);
}


status_t
Inode::Append(Transaction& transaction, off_t bytes)
{
	return SetFileSize(transaction, Size() + bytes);
}


/*!	Checks whether or not this inode's data stream needs to be trimmed
	because of an earlier preallocation.
	Returns true if there are any blocks to be trimmed.
*/
bool
Inode::NeedsTrimming() const
{
	// We never trim preallocated index blocks to make them grow as smooth as
	// possible. There are only few indices anyway, so this doesn't hurt.
	// Also, if an inode is already in deleted state, we don't bother trimming
	// it.
	if (IsIndex() || IsDeleted()
		|| (IsSymLink() && (Flags() & INODE_LONG_SYMLINK) == 0))
		return false;

	const data_stream& data = Node().data;
	off_t roundedSize = round_up(Size(), fVolume->BlockSize());

	if (data.MaxDoubleIndirectRange() > 0
		&& Size() > data.MaxIndirectRange()) {
		// Runs in the double indirect range are not cut: the end of the
		// stream can be up to one run past the size without anything to
		// trim (or every close of the file would trim nothing).
		off_t runSize = (off_t)data.double_indirect.Length()
			<< fVolume->BlockShift();
		roundedSize = data.MaxIndirectRange()
			+ round_up(Size() - data.MaxIndirectRange(), runSize);
	}

	return data.MaxDirectRange() > roundedSize
		|| data.MaxIndirectRange() > roundedSize
		|| data.MaxDoubleIndirectRange() > roundedSize;
}


status_t
Inode::TrimPreallocation(Transaction& transaction)
{
	T(Resize(this, max_c(Node().data.MaxDirectRange(),
		Node().data.MaxIndirectRange()), Size(), true));

	status_t status = _ShrinkStream(transaction, Size());
	if (status < B_OK)
		return status;

	return WriteBack(transaction);
}


//!	Frees the file's data stream and removes all attributes
status_t
Inode::Free(Transaction& transaction)
{
	FUNCTION();

	// Perhaps there should be an implementation of Inode::ShrinkStream() that
	// just frees the data_stream, but doesn't change the inode (since it is
	// freed anyway) - that would make an undelete command possible
	if (!IsSymLink() || (Flags() & INODE_LONG_SYMLINK) != 0) {
		status_t status = SetFileSize(transaction, 0);
		if (status < B_OK)
			return status;
	}

	// Free all attributes, and remove their indices
	{
		// We have to limit the scope of AttributeIterator, so that its
		// destructor is not called after the inode is deleted
		AttributeIterator iterator(this);

		char name[B_FILE_NAME_LENGTH];
		uint32 type;
		size_t length;
		ino_t id;
		while (iterator.GetNext(name, &length, &type, &id) == B_OK) {
			RemoveAttribute(transaction, name);
		}
	}

	if (WriteBack(transaction) < B_OK)
		return B_IO_ERROR;

	return fVolume->Free(transaction, BlockRun());
}


/*!	Writes back the blocks of a run of a data stream. The run comes from the
	disk: the block cache panics for blocks that are not on the volume.
*/
static status_t
sync_block_run(Volume* volume, block_run run)
{
	if (run.AllocationGroup() < 0
		|| run.AllocationGroup() >= (int32)volume->AllocationGroups())
		RETURN_ERROR(B_BAD_DATA);

	off_t block = volume->ToBlock(run);
	if (!volume->IsValidBlockRange(block, run.Length()))
		RETURN_ERROR(B_BAD_DATA);

	return block_cache_sync_etc(volume->BlockCache(), block, run.Length());
}


/*!	Marks the data written up to generation \a written (see DataWritten()) as
	being on disk. Never goes back, if a later fsync() was faster.
*/
void
Inode::SetDataSynced(int32 written)
{
	while (true) {
		int32 synced = atomic_get(&fDataSynced);
		if ((int32)((uint32)written - (uint32)synced) <= 0)
			return;
		if (atomic_test_and_set(&fDataSynced, written, synced) == synced)
			return;
	}
}


//!	Synchronizes (writes back to disk) the file stream of the inode.
status_t
Inode::Sync()
{
	if (FileCache())
		return file_cache_sync(FileCache());

	// We may also want to flush the attribute's data stream to
	// disk here... (do we?)

	if (IsSymLink() && (Flags() & INODE_LONG_SYMLINK) == 0)
		return B_OK;

	InodeReadLocker locker(this);

	data_stream* data = &Node().data;
	status_t status = B_OK;

	// flush direct range

	for (int32 i = 0; i < NUM_DIRECT_BLOCKS; i++) {
		if (data->direct[i].IsZero())
			return B_OK;

		status = sync_block_run(fVolume, data->direct[i]);
		if (status != B_OK)
			return status;
	}

	// flush indirect range

	if (data->max_indirect_range == 0)
		return B_OK;

	CachedBlock cached(fVolume);
	off_t block = fVolume->ToBlock(data->indirect);
	int32 count = fVolume->BlockSize() / sizeof(block_run);

	for (int32 j = 0; j < data->indirect.Length(); j++) {
		status = cached.SetTo(block + j);
		if (status != B_OK)
			return status;

		block_run* runs = (block_run*)cached.Block();

		for (int32 i = 0; i < count; i++) {
			if (runs[i].IsZero())
				return B_OK;

			status = sync_block_run(fVolume, runs[i]);
			if (status != B_OK)
				return status;
		}
	}

	// flush double indirect range

	if (data->max_double_indirect_range == 0)
		return B_OK;

	off_t indirectBlock = fVolume->ToBlock(data->double_indirect);

	for (int32 l = 0; l < data->double_indirect.Length(); l++) {
		status = cached.SetTo(indirectBlock + l);
		if (status != B_OK)
			return status;

		block_run* indirectRuns = (block_run*)cached.Block();
		CachedBlock directCached(fVolume);

		for (int32 k = 0; k < count; k++) {
			if (indirectRuns[k].IsZero())
				return B_OK;

			block = fVolume->ToBlock(indirectRuns[k]);
			for (int32 j = 0; j < indirectRuns[k].Length(); j++) {
				status = directCached.SetTo(block + j);
				if (status != B_OK)
					return status;

				block_run* runs = (block_run*)directCached.Block();

				for (int32 i = 0; i < count; i++) {
					if (runs[i].IsZero())
						return B_OK;

					// TODO: combine single block_runs to bigger ones when
					// they are adjacent
					status = sync_block_run(fVolume, runs[i]);
					if (status != B_OK)
						return status;
				}
			}
		}
	}
	return B_OK;
}


//	#pragma mark - TransactionListener implementation


void
Inode::TransactionDone(bool success)
{
	if (!success) {
		const bool wasDeleted = IsDeleted();
		status_t status = B_OK;

		if (fCreatedInTransaction) {
			// The block on disk does not hold this inode anymore, it could
			// hold anything: do not read it. Leave the inode without data
			// instead, so that nothing writes to its runs, which the abort
			// has freed already.
			memset(&fNode.data, 0, sizeof(fNode.data));
			if (fCache != NULL)
				file_cache_set_size(fCache, 0);
			if (fMap != NULL)
				file_map_set_size(fMap, 0);
		} else {
			// Revert any changes made to the cached bfs_inode
			// TODO: return code gets eaten
			status = UpdateNodeFromDisk();
		}

		// The indices are reverted as well
		fOldSize = fTransactionOldSize;
		fOldLastModified = fTransactionOldLastModified;

		if (fCreatedInTransaction) {
			// The aborted transaction created this inode: its block, and its
			// entry in the parent directory are gone again, and the space is
			// free already. The vnode has been published, though, and must
			// not stay around: a new inode in the same block would get it.
			Node().flags &= ~HOST_ENDIAN_TO_BFS_INT32(INODE_IN_USE
				| INODE_DELETED);
			Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_DONT_FREE_SPACE);
			remove_vnode(fVolume->FSVolume(), ID());
		} else {
			if (status != B_OK && !fTransactionOldDeleted) {
				// We cannot read the old flags, but know that it was not
				// deleted
				Node().flags &= ~HOST_ENDIAN_TO_BFS_INT32(INODE_DELETED);
				Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_IN_USE);
			}
			if (wasDeleted && !IsDeleted()) {
				// The removal has been reverted: the node is back in its
				// directory, so the VFS must not remove it with the last
				// reference. Our own reference is only put in
				// RemovedFromTransaction().
				unremove_vnode(fVolume->FSVolume(), ID());
			}
		}
	}

	fCreatedInTransaction = false;
}


void
Inode::RemovedFromTransaction()
{
	Node().flags &= ~HOST_ENDIAN_TO_BFS_INT32(INODE_IN_TRANSACTION);

	// See AddInode() why we do this here
	if ((Flags() & INODE_DELETED) != 0)
		fVolume->RemovedInodes().Add(this);

	rw_lock_write_unlock(&Lock());

	if (!fVolume->IsInitializing() && this != fVolume->IndicesNode()
		&& !fVnodeGone)
		put_vnode(fVolume->FSVolume(), ID());
}


//	#pragma mark - creation/deletion


status_t
Inode::Remove(Transaction& transaction, const char* name, ino_t* _id,
	bool isDirectory, bool force)
{
	if (fTree == NULL)
		RETURN_ERROR(B_BAD_VALUE);

	WriteLockInTransaction(transaction);

	// does the file even exist?
	off_t id;
	if (fTree->Find((uint8*)name, (uint16)strlen(name), &id) < B_OK)
		return B_ENTRY_NOT_FOUND;

	if (_id)
		*_id = id;

	Vnode vnode(fVolume, id);
	Inode* inode;
	status_t status = vnode.Get(&inode);
	if (status < B_OK) {
		REPORT_ERROR(status);
		return fTree->Remove(transaction, name, id);
	}

	T(Remove(inode, name));
	inode->WriteLockInTransaction(transaction);

	// Inode::IsContainer() is true also for indices (furthermore, the S_IFDIR
	// bit is set for indices in BFS, not for attribute directories) - but you
	// should really be able to do whatever you want with your indices
	// without having to remove all files first :)
	if (!inode->IsIndex() && !force) {
		// if it's not of the correct type, don't delete it!
		if (inode->IsContainer() != isDirectory)
			return isDirectory ? B_NOT_A_DIRECTORY : B_IS_A_DIRECTORY;

		// only delete empty directories
		if (isDirectory && !inode->IsEmpty())
			return B_DIRECTORY_NOT_EMPTY;
	}

	// remove_vnode() allows the inode to be accessed until the last put_vnode()
	status = remove_vnode(fVolume->FSVolume(), id);
	if (status != B_OK)
		return status;

	if (fTree->Remove(transaction, name, id) != B_OK && !force) {
		unremove_vnode(fVolume->FSVolume(), id);
		RETURN_ERROR(B_ERROR);
	}

#ifdef DEBUG
	if (fTree->Find((uint8*)name, (uint16)strlen(name), &id) == B_OK) {
		DIE(("deleted entry still there"));
	}
#endif

	ContainerContentsChanged(transaction);

	// update the inode, so that no one will ever doubt it's deleted :-)
	inode->Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_DELETED);
	inode->Node().flags &= ~HOST_ENDIAN_TO_BFS_INT32(INODE_IN_USE);

	// In balance to the Inode::Create() method, the main indices
	// are updated here (name, size, & last_modified)

	Index index(fVolume);
	if (inode->InNameIndex()) {
		index.RemoveName(transaction, name, inode);
			// If removing from the index fails, it is not regarded as a
			// fatal error and will not be reported back!
			// Deleted inodes won't be visible in queries anyway.
	}

	if (inode->InSizeIndex())
		index.RemoveSize(transaction, inode);
	if (inode->InLastModifiedIndex())
		index.RemoveLastModified(transaction, inode);

	return inode->WriteBack(transaction);
}


/*!	Creates the inode with the specified \a parent directory, and automatically
	adds the created inode to that parent directory. If an attribute directory
	is created, it will also automatically  be added to the \a parent inode as
	such. However, the indices root node, and the regular root node won't be
	added to the superblock.
	It will also create the initial B+tree for the inode if it's a directory
	of any kind.
	\a name may be \c NULL, but only if no \a parent is given.
	If the "_id" or "_inode" variable is given and non-NULL to store the
	inode's ID, the inode stays locked - you have to call put_vnode() if you
	don't use it anymore.
	If the node already exists, this method will fail if \c O_EXCL is set, or
	it's a directory or a symlink. Otherwise, it will just be returned.
	If \c O_TRUNC has been specified, the file will also be truncated.
*/
status_t
Inode::Create(Transaction& transaction, Inode* parent, const char* name,
	int32 mode, int openMode, uint32 type, bool* _created, ino_t* _id,
	Inode** _inode, fs_vnode_ops* vnodeOps, uint32 publishFlags)
{
	FUNCTION_START(("name = %s, mode = %" B_PRId32 "\n", name, mode));

	block_run parentRun = parent ? parent->BlockRun() : block_run::Run(0, 0, 0);
	Volume* volume = transaction.GetVolume();
	BPlusTree* tree = NULL;

	if (parent != NULL && (mode & S_ATTR_DIR) == 0 && parent->IsContainer()) {
		// check if the file already exists in the directory
		tree = parent->Tree();
	}

	if (parent != NULL) {
		// the parent directory is locked during the whole inode creation
		parent->WriteLockInTransaction(transaction);
	}

	if (parent != NULL && !volume->IsInitializing() && parent->IsContainer()) {
		// don't create anything in removed directories
		bool removed;
		if (get_vnode_removed(volume->FSVolume(), parent->ID(), &removed)
				== B_OK && removed) {
			RETURN_ERROR(B_ENTRY_NOT_FOUND);
		}
	}

	if (tree != NULL) {
		// Does the file already exist?
		off_t offset;
		if (tree->Find((uint8*)name, (uint16)strlen(name), &offset) == B_OK) {
			// Return if the file should be a directory/link or opened in
			// exclusive mode
			if (S_ISDIR(mode) || S_ISLNK(mode) || (openMode & O_EXCL) != 0)
				return B_FILE_EXISTS;

			Vnode vnode(volume, offset);
			Inode* inode;
			status_t status = vnode.Get(&inode);
			if (status != B_OK) {
				REPORT_ERROR(status);
				return B_ENTRY_NOT_FOUND;
			}

			if (inode->IsDirectory() && (openMode & O_RWMASK) != O_RDONLY)
				return B_IS_A_DIRECTORY;
			if ((openMode & O_DIRECTORY) != 0 && !inode->IsDirectory())
				return B_NOT_A_DIRECTORY;

			// we want to open the file, so we should have the rights to do so
			if (inode->CheckPermissions(open_mode_to_access(openMode)) != B_OK)
				return B_NOT_ALLOWED;

			if ((openMode & O_TRUNC) != 0) {
				// truncate the existing file
				inode->WriteLockInTransaction(transaction);

				status_t status = inode->SetFileSize(transaction, 0);
				if (status == B_OK)
					status = inode->WriteBack(transaction);

				if (status != B_OK)
					return status;
			}

			if (_created)
				*_created = false;
			if (_id)
				*_id = inode->ID();
			if (_inode)
				*_inode = inode;

			// Only keep the vnode in memory if the _id or _inode pointer is
			// provided
			if (_id != NULL || _inode != NULL)
				vnode.Keep();

			return B_OK;
		}
	} else if (parent != NULL && (mode & S_ATTR_DIR) == 0) {
		return B_BAD_VALUE;
	} else if ((openMode & O_DIRECTORY) != 0) {
		// TODO: we might need to return B_NOT_A_DIRECTORY here
		return B_ENTRY_NOT_FOUND;
	}

	status_t status;

	// do we have the power to create new files at all?
	if (parent != NULL && (status = parent->CheckPermissions(W_OK)) != B_OK)
		RETURN_ERROR(status);

	// allocate space for the new inode
	InodeAllocator allocator(transaction);
	block_run run;
	Inode* inode;
	status = allocator.New(&parentRun, mode, publishFlags, run, vnodeOps,
		&inode);
	if (status < B_OK)
		return status;

	T(Create(inode, parent, name, mode, openMode, type));

	// Initialize the parts of the bfs_inode structure that
	// InodeAllocator::New() hasn't touched yet

	bfs_inode* node = &inode->Node();

	if (parent == NULL) {
		// we set the parent to itself in this case
		// (only happens for the root and indices node)
		node->parent = run;
	} else
		node->parent = parentRun;

	node->uid = HOST_ENDIAN_TO_BFS_INT32(geteuid());
	node->gid = HOST_ENDIAN_TO_BFS_INT32(parent
		? parent->Node().GroupID() : getegid());
		// the group ID is inherited from the parent, if available

	node->type = HOST_ENDIAN_TO_BFS_INT32(type);

	inode->WriteBack(transaction);
		// make sure the initialized node is available to others

	// only add the name to regular files, directories, or symlinks
	// don't add it to attributes, or indices
	if (tree && inode->IsRegularNode()
		&& inode->SetName(transaction, name) != B_OK)
		return B_ERROR;

	// Initialize b+tree if it's a directory (and add "." & ".." if it's
	// a standard directory for files - not for attributes or indices)
	if (inode->IsContainer()) {
		status = allocator.CreateTree();
		if (status != B_OK)
			return status;
	}

	// Add a link to the inode from the parent, depending on its type
	// (the vnode is not published yet, so it is safe to make the inode
	// accessable to the file system here)
	if (tree != NULL) {
		status = tree->Insert(transaction, name, inode->ID());
	} else if (parent != NULL && (mode & S_ATTR_DIR) != 0) {
		parent->Attributes() = run;
		status = parent->WriteBack(transaction);
	}

	// Note, we only care if the inode could be made accessable for the
	// two cases above; the root node or the indices root node must
	// handle this case on their own (or other cases where "parent" is
	// NULL)
	if (status != B_OK)
		RETURN_ERROR(status);

	// Update the main indices (name, size & last_modified)
	// (live queries might want to access us after this)

	Index index(volume);
	if (inode->InNameIndex() && name != NULL) {
		// the name index only contains regular files
		// (but not the root node where name == NULL)
		status = index.InsertName(transaction, name, inode);
		if (status != B_OK && status != B_BAD_INDEX) {
			// We have to remove the node from the parent at this point,
			// because the InodeAllocator destructor can't handle this
			// case (and if it fails, we can't do anything about it...)
			if (tree)
				tree->Remove(transaction, name, inode->ID());
			else if (parent != NULL && (mode & S_ATTR_DIR) != 0)
				parent->Node().attributes.SetTo(0, 0, 0);

			RETURN_ERROR(status);
		}
	}

	if (parent != NULL && parent->IsContainer())
		parent->ContainerContentsChanged(transaction);

	inode->UpdateOldLastModified();

	// The "size" & "last_modified" indices don't contain directories.
	// If adding to them fails (because the disk is full, for example), the
	// creation must fail, too: a failed B+tree insertion may leave the index
	// half changed, so the transaction must not be committed, and an inode
	// missing from its indices could not be updated there later.
	status_t indexStatus = B_OK;
	if (inode->InSizeIndex())
		indexStatus = index.InsertSize(transaction, inode);
	if ((indexStatus == B_OK || indexStatus == B_BAD_INDEX)
		&& inode->InLastModifiedIndex()) {
		indexStatus = index.InsertLastModified(transaction, inode);
	}
	if (indexStatus != B_OK && indexStatus != B_BAD_INDEX) {
		// As above; the transaction will be aborted
		if (inode->InNameIndex() && name != NULL)
			index.RemoveName(transaction, name, inode);
		if (tree)
			tree->Remove(transaction, name, inode->ID());
		else if (parent != NULL && (mode & S_ATTR_DIR) != 0)
			parent->Node().attributes.SetTo(0, 0, 0);

		RETURN_ERROR(indexStatus);
	}

	if (inode->NeedsFileCache()) {
		inode->SetFileCache(file_cache_create(volume->ID(), inode->ID(),
			inode->Size()));
		inode->SetMap(file_map_create(volume->ID(), inode->ID(),
			inode->Size()));

		if (inode->FileCache() == NULL || inode->Map() == NULL)
			return B_NO_MEMORY;
	}

	// Everything worked well until this point, we have a fully
	// initialized inode, and we want to keep it. If it cannot be written or
	// published, the allocator still owns it, and frees it with the
	// transaction.
	status = allocator.Keep(vnodeOps, publishFlags);
	if (status != B_OK)
		RETURN_ERROR(status);

	if (_created)
		*_created = true;
	if (_id != NULL)
		*_id = inode->ID();
	if (_inode != NULL)
		*_inode = inode;

	// if either _id or _inode is passed, we will keep the inode locked
	if (_id == NULL && _inode == NULL)
		put_vnode(volume->FSVolume(), inode->ID());

	return B_OK;
}


status_t
Inode::CopyBlockTo(Transaction& transaction, off_t targetBlock)
{
	CachedBlock target(fVolume);
	status_t status = target.SetToWritable(transaction, targetBlock, true);
	if (status != B_OK)
		RETURN_ERROR(status);

	CachedBlock source(fVolume);
	status = source.SetTo(fID);
	if (status != B_OK)
		return status;

	uint8* targetData = (uint8*)target.WritableBlock();
	const uint8* sourceData = source.Block();
	memcpy(targetData, sourceData, fVolume->BlockSize());

	// update inode ID in target block
	bfs_inode* targetNode = (bfs_inode*)target.Block();
	targetNode->inode_num = fVolume->ToBlockRun(targetBlock);

	return B_OK;
}


//	#pragma mark - AttributeIterator


AttributeIterator::AttributeIterator(Inode* inode)
	:
	fCurrentSmallData(0),
	fInode(inode),
	fAttributes(NULL),
	fIterator(NULL),
	fBuffer(NULL)
{
	inode->_AddIterator(this);
}


AttributeIterator::~AttributeIterator()
{
	if (fAttributes)
		put_vnode(fAttributes->GetVolume()->FSVolume(), fAttributes->ID());

	delete fIterator;
	fInode->_RemoveIterator(this);
}


status_t
AttributeIterator::Rewind()
{
	fCurrentSmallData = 0;

	if (fIterator != NULL)
		fIterator->Rewind();

	return B_OK;
}


status_t
AttributeIterator::GetNext(char* name, size_t* _length, uint32* _type,
	ino_t* _id)
{
	// read attributes out of the small data section

	if (fCurrentSmallData >= 0) {
		NodeGetter nodeGetter(fInode->GetVolume());
		status_t status = nodeGetter.SetTo(fInode);
		if (status != B_OK)
			return status;

		const bfs_inode* node = nodeGetter.Node();
		const small_data* item = ((bfs_inode*)node)->SmallDataStart();

		RecursiveLocker _(&fInode->SmallDataLock());

		int32 index = 0;
		for (; !item->IsLast(node); item = item->Next(), index++) {
			if (item->NameSize() == FILE_NAME_NAME_LENGTH
				&& *item->Name() == FILE_NAME_NAME)
				continue;

			if (index >= fCurrentSmallData)
				break;
		}

		if (!item->IsLast(node)) {
			strncpy(name, item->Name(), B_FILE_NAME_LENGTH);
			*_type = item->Type();
			*_length = item->NameSize();
			*_id = (ino_t)index;

			fCurrentSmallData = index + 1;
			return B_OK;
		}

		// stop traversing the small_data section
		fCurrentSmallData = -1;
	}

	// read attributes out of the attribute directory

	if (fInode->Attributes().IsZero())
		return B_ENTRY_NOT_FOUND;

	Volume* volume = fInode->GetVolume();

	// if you haven't yet access to the attributes directory, get it
	if (fAttributes == NULL) {
		if (get_vnode(volume->FSVolume(), volume->ToVnode(fInode->Attributes()),
				(void**)&fAttributes) != B_OK) {
			FATAL(("get_vnode() failed in AttributeIterator::GetNext(ino_t"
				" = %" B_PRIdINO ",name = \"%s\")\n", fInode->ID(), name));
			return B_ENTRY_NOT_FOUND;
		}

		BPlusTree* tree = fAttributes->Tree();
		if (tree == NULL
			|| (fIterator = new(std::nothrow) TreeIterator(tree)) == NULL) {
			FATAL(("could not get tree in AttributeIterator::GetNext(ino_t"
				" = %" B_PRIdINO ",name = \"%s\")\n", fInode->ID(), name));
			return B_ENTRY_NOT_FOUND;
		}
	}

	uint16 length;
	ino_t id;
	status_t status = fIterator->GetNextEntry(name, &length,
		B_FILE_NAME_LENGTH, &id);
	if (status != B_OK)
		return status;

	Vnode vnode(volume, id);
	Inode* attribute;
	if ((status = vnode.Get(&attribute)) == B_OK) {
		*_type = attribute->Type();
		*_length = length;
		*_id = id;
	}

	return status;
}


void
AttributeIterator::Update(uint16 index, int8 change)
{
	// fCurrentSmallData points already to the next item
	if (index < fCurrentSmallData)
		fCurrentSmallData += change;
}

