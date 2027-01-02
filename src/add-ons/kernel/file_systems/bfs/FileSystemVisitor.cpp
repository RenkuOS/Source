/*
 * Copyright 2002-2012, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2012, Andreas Henriksson, sausageboy@gmail.com
 * This file may be used under the terms of the MIT License.
 */


//! Traversing the file system


#include "FileSystemVisitor.h"

#include "BPlusTree.h"
#include "Debug.h"
#include "Inode.h"
#include "Volume.h"


FileSystemVisitor::FileSystemVisitor(Volume* volume)
	:
	fVolume(volume),
	fIterator(NULL),
	fPushed(NULL),
	fPushedSlots(0),
	fPushedCount(0)
{
}


FileSystemVisitor::~FileSystemVisitor()
{
	Stop();
}


//	#pragma mark - file system traversal


/*! Visit the next inode.

	\return
	- \c B_ENTRY_NOT_FOUND : All nodes specified in Start() have been
	  traversed
	- Any error code returned by the overridable functions
*/
status_t
FileSystemVisitor::Next()
{
	status_t status;

	while (true) {
		const char* name = NULL;
		char treeName[B_FILE_NAME_LENGTH];
		Inode* inode;
		Vnode vnode;

		if (fIterator == NULL) {
			stack_node node;
			if (!fStack.Pop(&node)) {
				// we're done
				return B_ENTRY_NOT_FOUND;
			}
			fCurrent = node.run;

			// open inode
			vnode.SetTo(fVolume, fCurrent);
			status = vnode.Get(&inode);

			// release the reference we acquired when pushing the node to
			// the stack
			if (node.referenced)
				put_vnode(fVolume->FSVolume(), fVolume->ToVnode(fCurrent));

			if (status != B_OK) {
				if (inode != NULL && inode->IsDeleted())
					continue;

				// Return to the caller even if traversal goes on, so that it
				// can report the error before the next inode is visited.
				return OpenInodeFailed(status, fVolume->ToBlock(fCurrent),
					NULL, NULL, NULL);
			}

			// An index only gets here if it was removed but is still in use,
			// for example by a query. The nodes in it are not its children:
			// do not go into it, only visit the index itself.
			if (inode->IsContainer() && !inode->IsIndex()) {
				// open directory
				BPlusTree* tree = inode->Tree();
				if (tree == NULL) {
					status = OpenBPlusTreeFailed(inode);
					if (status == B_OK)
						continue;
					return status;
				}

				fParent = inode;

				// get iterator for the next directory
				fIterator = new(std::nothrow) TreeIterator(tree);
				if (fIterator == NULL)
					RETURN_ERROR(B_NO_MEMORY);

				// the inode must stay locked in memory until the iterator
				// is freed
				vnode.Keep();
			}
		} else {
			uint16 length;
			ino_t id;

			status_t status = fIterator->GetNextEntry(treeName, &length,
				B_FILE_NAME_LENGTH, &id);
			if (status != B_OK) {
				// we no longer need this iterator
				delete fIterator;
				fIterator = NULL;

				// unlock the directory's inode from memory
				put_vnode(fVolume->FSVolume(),
					fVolume->ToVnode(fCurrent));

				if (status == B_ENTRY_NOT_FOUND) {
					// We iterated over all entries already, just go on
					// to the next
					continue;
				}

				// iterating over the B+tree failed
				//return TreeIterationFailed(status, fParent);
				status = TreeIterationFailed(status, fParent);
				if (status == B_OK)
					continue;
				return status;
			}

			// ignore "." and ".." entries
			if (!strcmp(treeName, ".") || !strcmp(treeName, ".."))
				continue;

			vnode.SetTo(fVolume, id);
			status = vnode.Get(&inode);
			if (status != B_OK) {
				// Return to the caller even if traversal goes on, so that it
				// can report the error before the next entry is visited.
				return OpenInodeFailed(status, id, fParent, treeName,
					fIterator);
			}

			status = VisitDirectoryEntry(inode, fParent, treeName);
			if (status != B_OK)
				return status;

			if (inode->IsContainer() && !inode->IsIndex()) {
				if (_AlreadyPushed(inode->BlockRun())) {
					// Only one entry may refer to a directory; another one
					// is damage, and may even be a cycle that would keep us
					// here forever. The directory is (or was) visited
					// through the entry we found first.
					return DuplicateDirectoryFound(inode->BlockRun(), fParent,
						treeName);
				}

				// push the directory on the stack, it will be visited after
				// its children
				status = _Push(inode->BlockRun(), true);
				if (status != B_OK)
					return status;

				// the inode may be deleted behind our back, we keep a
				// reference so we can check for this
				vnode.Keep();
				continue;
			}

			name = treeName;
		}

		// If the inode has an attribute directory that we want to visit,
		// push it on the stack
		if ((fFlags & VISIT_ATTRIBUTE_DIRECTORIES)
				&& !inode->Attributes().IsZero()) {
			status = _PushAttributeDirectory(inode);
			if (status != B_OK)
				return status;
		}

		bool visitingCurrentDirectory = inode->BlockRun() == fCurrent;

		status = VisitInode(inode, name);

		// the inode id is allowed to change in the VisitInode() call, so we
		// may need to change the inode reference
		if (visitingCurrentDirectory)
			fCurrent = inode->BlockRun();

		return status;
	}
	// is never reached
}


/*! Start/restart traversal. \a flags is used to specify the nodes visited:
	- \c VISIT_REGULAR :	Visit the nodes that are reachable by traversing
							the file system from the root directory.
	- \c VISIT_INDICES :	Visit the index directory and indices
	- \c VISIT_REMOVED :	Visit removed vnodes
	- \c VISIT_ATTRIBUTE_DIRECTORIES :	Visit the attribute directory and
										attributes of files that have them.
*/
status_t
FileSystemVisitor::Start(uint32 flags)
{
	// initialize state
	Stop();
	fCurrent.SetTo(0, 0, 0);
	fParent = NULL;
	fStack.MakeEmpty();

	fFlags = flags;

	if (fFlags & VISIT_REGULAR) {
		Vnode vnode(fVolume, fVolume->Root());
		if (vnode.InitCheck() != B_OK)
			return vnode.InitCheck();

		status_t status = _Push(fVolume->Root(), true);
		if (status != B_OK)
			return status;
		vnode.Keep();
		_AlreadyPushed(fVolume->Root());
	}

	if (fFlags & VISIT_INDICES) {
		status_t status = _AcquireAndPush(fVolume->Indices());
		if (status != B_OK)
			return status;
		_AlreadyPushed(fVolume->Indices());
	}

	if (fFlags & VISIT_REMOVED) {
		// Put removed vnodes to the stack -- they are not reachable by
		// traversing the file system anymore.
		InodeList::Iterator iterator = fVolume->RemovedInodes().GetIterator();
		while (Inode* inode = iterator.Next()) {
			Vnode vnode(fVolume, inode->ID());
			if (vnode.InitCheck() == B_OK) {
				// Stop() releases this reference: the node may be closed during
				// the traversal, and the last reference frees its blocks.
				status_t status = fRemoved.Push(inode->BlockRun());
				if (status != B_OK)
					return status;
				vnode.Keep();

				status = _Push(inode->BlockRun(), false);
				if (status != B_OK)
					return status;
				continue;
			}

			// The VFS is freeing this vnode already, but the inode still owns
			// its blocks and attributes: bfs_remove_vnode() frees them, and
			// removes the inode from the list, in a transaction.
			status_t status = OpenRemovedInodeFailed(vnode.InitCheck(), inode);
			if (status != B_OK)
				return status;

			if ((fFlags & VISIT_ATTRIBUTE_DIRECTORIES) != 0
				&& !inode->Attributes().IsZero()) {
				status = _PushAttributeDirectory(inode);
				if (status != B_OK)
					return status;
			}
		}
	}

	return B_OK;
}


/*! Free aquired resources. This function is called from the destructor.
*/
void
FileSystemVisitor::Stop()
{
	if (fIterator != NULL) {
		delete fIterator;
		fIterator = NULL;

		// the current directory inode is still locked in memory
		put_vnode(fVolume->FSVolume(), fVolume->ToVnode(fCurrent));
	}

	// release the references to the vnodes on the stack
	stack_node node;
	while (fStack.Pop(&node)) {
		if (node.referenced)
			put_vnode(fVolume->FSVolume(), fVolume->ToVnode(node.run));
	}

	// removed nodes that were closed in the meantime are deleted here
	block_run run;
	while (fRemoved.Pop(&run))
		put_vnode(fVolume->FSVolume(), fVolume->ToVnode(run));

	free(fPushed);
	fPushed = NULL;
	fPushedSlots = 0;
	fPushedCount = 0;
}


/*!	Remembers that the directory at \a run is pushed on the stack, and
	returns whether it had been already during this traversal. If memory
	runs out, it returns \c false, and traversal goes on as if every
	directory had only one entry.
*/
bool
FileSystemVisitor::_AlreadyPushed(block_run run)
{
	if (fPushedCount >= fPushedSlots / 2) {
		// grow the table, keep it at most half full
		uint32 slots = fPushedSlots == 0 ? 64 : fPushedSlots * 2;
		off_t* pushed = (off_t*)calloc(slots, sizeof(off_t));
		if (pushed == NULL)
			return false;

		for (uint32 i = 0; i < fPushedSlots; i++) {
			if (fPushed[i] == 0)
				continue;

			uint32 index = (uint32)fPushed[i] & (slots - 1);
			while (pushed[index] != 0)
				index = (index + 1) & (slots - 1);
			pushed[index] = fPushed[i];
		}

		free(fPushed);
		fPushed = pushed;
		fPushedSlots = slots;
	}

	off_t key = fVolume->ToBlock(run) + 1;
	uint32 index = (uint32)key & (fPushedSlots - 1);
	while (fPushed[index] != 0) {
		if (fPushed[index] == key)
			return true;
		index = (index + 1) & (fPushedSlots - 1);
	}

	fPushed[index] = key;
	fPushedCount++;
	return false;
}


//	#pragma mark - overrideable actions


/*! Called when an inode is opened while iterating through its parent
	directory. Note that this function is not called for inodes which
	don't have a proper parent directory, namely:
	- The root directory
	- The index directory
	- Attribute directories
	- Removed nodes

	Return \c B_OK to continue traversing, any other error code to stop
	traversal and propagate the error to the caller of Next(). In the
	latter case, VisitInode() will never be called for this inode.
*/
status_t
FileSystemVisitor::VisitDirectoryEntry(Inode* inode, Inode* parent,
	const char* treeName)
{
	return B_OK;
}


/*! Called for every inode, some time after VisitDirectoryEntry(). For
	directories, all subdirectories will be traversed before this
	function is called.

	Unless traversal has been stopped by an error handling function, all
	calls to Next() end by invoking this function, and the return value
	is passed along to the caller.

	This call may change the inode ID.
*/
status_t
FileSystemVisitor::VisitInode(Inode* inode, const char* treeName)
{
	return B_OK;
}


/*! Called when opening an inode fails. If the failure happened while
	iterating through a directory, \a parent, \a treeName and \a iterator
	will be provided. Otherwise, they will be \c NULL.

	\return
	- \c B_OK : The traversal continues with the next inode. If the inode
	  was a directory entry, Next() returns \c B_OK right away, so that the
	  caller can report the failure; VisitInode() is not called for it.
	- Other : The traversal stops and the error code is propagated to the
	  caller of Next().
*/
status_t
FileSystemVisitor::OpenInodeFailed(status_t reason, ino_t id, Inode* parent,
	char* treeName, TreeIterator* iterator)
{
	return B_OK;
}


/*!	Called by Start() for a removed inode whose vnode cannot be opened anymore,
	because the VFS is freeing it. The inode is only valid during this call, and
	only while the volume's journal is locked.
*/
status_t
FileSystemVisitor::OpenRemovedInodeFailed(status_t reason, Inode* inode)
{
	return B_OK;
}


/*!	Called when a directory is found that another directory entry or inode
	refers to already. It is visited only once.
	For a directory entry, \a treeName is its name in \a parent, and Next()
	returns to its caller afterwards, without calling VisitInode(). For an
	attribute directory, \a parent is the inode that refers to it, and
	\a treeName is \c NULL.

	\return
	- \c B_OK : The traversal continues
	- Other : The traversal stops and the error code is propagated to the
	  caller of Next().
*/
status_t
FileSystemVisitor::DuplicateDirectoryFound(block_run run, Inode* parent,
	const char* treeName)
{
	return B_OK;
}


/*! Called when opening a b+tree fails.

	\return
	- \c B_OK : The traversal continues to the next inode
	- Other : The traversal stops and the error code is propagated to the
	  caller of Next().
*/
status_t
FileSystemVisitor::OpenBPlusTreeFailed(Inode* inode)
{
	return B_OK;
}


/*! Called if we failed to get the next node while iterating a container.

	\return
	- \c B_OK : The traversal continues to the next inode
	- Other : The traversal stops and the error code is propagated to the
	  caller of Next().
*/
status_t
FileSystemVisitor::TreeIterationFailed(status_t reason, Inode* parent)
{
	return B_OK;
}


//	#pragma mark - private


/*!	Pushes \a run on the stack. \a referenced tells whether the caller has
	acquired a reference to the vnode, which the stack then owns if this
	succeeds. If it fails, the traversal must stop, as it would miss a whole
	directory; the caller keeps its reference then.
*/
status_t
FileSystemVisitor::_Push(block_run run, bool referenced)
{
	stack_node node;
	node.run = run;
	node.referenced = referenced;
	return fStack.Push(node);
}


/*!	Pushes \a run on the stack with a reference of its own. If the inode cannot
	be opened, it is pushed without one: Next() then tries again, and calls
	OpenInodeFailed() if that fails as well.
*/
status_t
FileSystemVisitor::_AcquireAndPush(block_run run)
{
	Vnode vnode(fVolume, run);
	bool referenced = vnode.InitCheck() == B_OK;
	status_t status = _Push(run, referenced);
	if (status == B_OK)
		vnode.Keep();

	return status;
}


status_t
FileSystemVisitor::_PushAttributeDirectory(Inode* inode)
{
	// another inode may have referred to it already
	if (_AlreadyPushed(inode->Attributes()))
		return DuplicateDirectoryFound(inode->Attributes(), inode, NULL);

	return _AcquireAndPush(inode->Attributes());
}
