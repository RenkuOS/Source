/*
 * SPDX-FileCopyrightText: 2026 R5OS Contributors
 * SPDX-License-Identifier: MIT
 */

#include "Inode.h"
#include "exfat_update.h"

#include <file_systems/fs_ops_support.h>


extern fs_vnode_ops gExfatVnodeOps;


static exfat_time
current_time()
{
	exfat_time time;
	memset(&time, 0, sizeof(time));
	time.unix_seconds = real_time_clock();
#ifdef _KERNEL_MODE
	int32 seconds = get_timezone_offset();
#else
	// the fs_shell has no time zone; store UTC, as Inode reads it there
	int32 seconds = 0;
#endif
	if (seconds % (15 * 60) == 0) {
		time.offset_minutes = (int16)(seconds / 60);
		time.offset_valid = true;
	}
	return time;
}


static void
fill_node(Inode* inode, exfat_node* node, exfat_node* up)
{
	memset(node, 0, sizeof(*node));
	node->entry_cluster = inode->ID() == 1 ? 0 : (uint32)inode->Cluster();
	node->entry_index = inode->ID() == 1 ? 0 : inode->Offset();
	node->first_cluster = inode->StartCluster();
	node->data_length = (uint64)inode->Size();
	node->valid_length = inode->CommittedValid();
	node->attributes = inode->Attributes();
	node->name_hash = inode->NameHash();
	node->previous_cluster = inode->StartCluster();
	node->last_cluster = inode->LastCluster();
	node->last_index = inode->LastIndex();
	node->check_cluster = true;
	node->detached = inode->IsDeleted();
	node->flags = inode->StreamFlags();
	node->secondary_count = inode->ChunkCount();
	node->root = inode->ID() == 1;
	node->is_dir = inode->IsDirectory();
	node->up = up;
}


static void
adopt(Inode* inode, const exfat_node* node, Inode* holder)
{
	ino_t parent = holder != NULL ? holder->ID() : inode->Parent();
	inode->AdoptStream(node->first_cluster, node->data_length,
		node->valid_length, node->flags, node->attributes,
		node->secondary_count, node->entry_cluster, node->entry_index,
		node->name_hash, false, node->primary);
	inode->SetLastCluster(node->last_cluster, node->last_index);
	if (inode->ID() == 1)
		return;
	inode->GetVolume()->MoveNode(inode->ID(), node->entry_cluster,
		node->entry_index, parent);
	if (holder != NULL) {
		inode->GetVolume()->SetDir(inode->ID(), holder->StartCluster(),
			(uint64)holder->Size(), holder->StreamFlags(), holder->ID() == 1);
	}
}


static void
note_disk(Volume* volume, status_t status)
{
	if (status == B_BAD_DATA || !volume->Disk()->can_write)
		volume->MarkReadOnly();
}


struct held_parent {
	Inode*		inode;
	exfat_node	node;
	bool		held;
};


static void
release_parent(Volume* volume, held_parent* held)
{
	if (held->held && held->inode != NULL)
		put_vnode(volume->FSVolume(), held->inode->ID());
	held->held = false;
	held->inode = NULL;
}


static status_t
hold_parent(Volume* volume, Inode* child, held_parent* parent,
	held_parent* grand)
{
	memset(parent, 0, sizeof(*parent));
	memset(grand, 0, sizeof(*grand));
	if (child->ID() == 1)
		return B_OK;
	// The folder of a deleted file can be gone. The file has no entry to
	// update anymore, so it does not need it.
	status_t status = get_vnode(volume->FSVolume(), child->Parent(),
		(void**)&parent->inode);
	if (status != B_OK)
		return child->IsDeleted() ? B_OK : status;
	parent->held = true;
	if (parent->inode->ID() != 1) {
		status = get_vnode(volume->FSVolume(), parent->inode->Parent(),
			(void**)&grand->inode);
		if (status != B_OK) {
			release_parent(volume, parent);
			return child->IsDeleted() ? B_OK : status;
		}
		grand->held = true;
	}
	return B_OK;
}


static bool
parents_current(Inode* child, const held_parent* parent,
	const held_parent* grand)
{
	if (parent->held && child->Parent() != parent->inode->ID())
		return false;
	if (grand->held && parent->held
		&& parent->inode->Parent() != grand->inode->ID())
		return false;
	return true;
}


static status_t
rehold_parent(Volume* volume, Inode* child, held_parent* parent,
	held_parent* grand, MutexLocker& allocation)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		status_t status = hold_parent(volume, child, parent, grand);
		if (status != B_OK)
			return status;
		child->MetaLock();
		allocation.Lock();
		if (parents_current(child, parent, grand))
			return B_OK;
		allocation.Unlock();
		child->MetaUnlock();
		release_parent(volume, grand);
		release_parent(volume, parent);
	}
	return B_BUSY;
}


status_t
exfat_lookup_id(Volume* volume, Inode* directory, const char* name, ino_t* _id)
{
	if (strcmp(name, ".") == 0) {
		*_id = directory->ID();
		return B_OK;
	}
	if (strcmp(name, "..") == 0) {
		*_id = directory->ID() == 1 ? directory->ID() : directory->Parent();
		return B_OK;
	}
	if (directory->LookupCacheFind(name, _id)) {
		struct node_key key;
		ino_t parent;
		uint32 dirCluster;
		uint64 dirLength;
		uint8 dirFlags;
		bool dirRoot;
		if (volume->GetNode(*_id, key, parent, dirCluster, dirLength,
				dirFlags, dirRoot)) {
			return B_OK;
		}
	}
	exfat_node dir;
	fill_node(directory, &dir, NULL);
	exfat_node found;
	status_t status = exfat_lookup(volume->Store(), volume->Disk(), &dir, name,
		&found);
	if (status == B_BAD_DATA) {
		// the entry may be just being written
		MutexLocker allocation(volume->AllocLock());
		status = exfat_lookup(volume->Store(), volume->Disk(), &dir, name,
			&found);
	}
	if (status != B_OK)
		return status;
	*_id = volume->GetIno(found.entry_cluster, found.entry_index,
		directory->ID(), directory->StartCluster(), (uint64)directory->Size(),
		directory->StreamFlags(), directory->ID() == 1);
	if (*_id == 0)
		return B_NO_MEMORY;
	directory->LookupCacheStore(name, *_id);
	return B_OK;
}


static status_t
publish_new(Volume* volume, Inode* directory, const exfat_node* created,
	int openMode, void** _cookie, ino_t* _id)
{
	ino_t id = volume->GetIno(created->entry_cluster, created->entry_index,
		directory->ID(), directory->StartCluster(), (uint64)directory->Size(),
		directory->StreamFlags(), directory->ID() == 1);
	if (id == 0)
		return B_NO_MEMORY;
	Inode* inode = new(std::nothrow) Inode(volume, id);
	if (inode == NULL)
		return B_NO_MEMORY;
	if (inode->InitCheck() != B_OK) {
		status_t status = inode->InitCheck();
		delete inode;
		return status;
	}
	status_t status = publish_vnode(volume->FSVolume(), id, inode,
		&gExfatVnodeOps, inode->Mode(), 0);
	if (status == B_OK)
		inode->EnsureCache();
	if (status != B_OK) {
		delete inode;
		return status;
	}
	if (_cookie != NULL) {
		file_cookie* cookie = new(std::nothrow) file_cookie;
		if (cookie == NULL) {
			volume->ForgetIno(id);
			remove_vnode(volume->FSVolume(), id);
			put_vnode(volume->FSVolume(), id);
			return B_NO_MEMORY;
		}
		cookie->open_mode = openMode & EXFAT_OPEN_MODE_USER_MASK;
		cookie->last_size = inode->Size();
		cookie->last_notification = system_time();
		*_cookie = cookie;
	}
	if (_id != NULL)
		*_id = id;
	return B_OK;
}


static status_t
create_entry(Volume* volume, Inode* directory, const char* name,
	bool asDirectory, uint16 attributes, int openMode, void** _cookie,
	ino_t* _id)
{
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (strchr(name, '/') != NULL)
		return B_BAD_VALUE;

	held_parent grand;
	memset(&grand, 0, sizeof(grand));
	if (directory->ID() != 1) {
		status_t status = get_vnode(volume->FSVolume(), directory->Parent(),
			(void**)&grand.inode);
		if (status != B_OK)
			return directory->IsDeleted() ? B_ENTRY_NOT_FOUND : status;
		grand.held = true;
	}
	exfat_node dir;
	exfat_time time = current_time();
	exfat_node created;
	MutexLocker allocation(volume->AllocLock());
	// a program can still be in a folder that another one removed
	if (directory->IsDeleted()) {
		allocation.Unlock();
		release_parent(volume, &grand);
		return B_ENTRY_NOT_FOUND;
	}
	if (grand.held)
		fill_node(grand.inode, &grand.node, NULL);
	fill_node(directory, &dir, grand.held ? &grand.node : NULL);
	status_t status = exfat_create(volume->Store(), volume->Disk(),
		grand.held ? &grand.node : NULL, &dir, name, asDirectory, attributes,
		&time, &created);
	note_disk(volume, status);
	// also after an error: the folder can have grown before it
	adopt(directory, &dir, grand.held ? grand.inode
		: (directory->ID() != 1 ? volume->RootNode() : NULL));
	if (grand.held)
		adopt(grand.inode, &grand.node, NULL);
	allocation.Unlock();
	if (status != B_OK) {
		release_parent(volume, &grand);
		return status;
	}
	status = publish_new(volume, directory, &created, openMode, _cookie, _id);
	if (status == B_OK) {
		notify_entry_created(volume->ID(), directory->ID(), name, *_id);
	} else {
		MutexLocker again(volume->AllocLock());
		exfat_deactivate(volume->Store(), volume->Disk(), &dir,
			created.entry_index, (uint32)created.secondary_count + 1);
		if (created.first_cluster >= 2) {
			exfat_free_allocation(volume->Store(), volume->Disk(),
				created.first_cluster, created.data_length, created.flags);
		}
	}
	release_parent(volume, &grand);
	return status;
}


status_t
exfat_create_file(fs_volume* _volume, fs_vnode* _directory, const char* name,
	int openMode, int perms, void** _cookie, ino_t* _newID)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;
	if (!directory->IsDirectory())
		return B_NOT_A_DIRECTORY;
	uint16 attributes = 0;
	if ((perms & S_IWUSR) == 0)
		attributes = 0x01;
	rw_lock_write_lock(directory->Lock());
	status_t status = create_entry(volume, directory, name, false, attributes,
		openMode, _cookie, _newID);
	rw_lock_write_unlock(directory->Lock());
	return status;
}


status_t
exfat_create_dir(fs_volume* _volume, fs_vnode* _directory, const char* name,
	int perms)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;
	(void)perms;
	rw_lock_write_lock(directory->Lock());
	ino_t id = 0;
	status_t status = create_entry(volume, directory, name, true, 0, 0, NULL,
		&id);
	rw_lock_write_unlock(directory->Lock());
	if (status == B_OK)
		put_vnode(volume->FSVolume(), id);
	return status;
}


static status_t
unlink_name(Volume* volume, Inode* directory, const char* name, bool directoryOnly)
{
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return B_NOT_ALLOWED;

	held_parent grand;
	memset(&grand, 0, sizeof(grand));
	if (directory->ID() != 1) {
		status_t status = get_vnode(volume->FSVolume(), directory->Parent(),
			(void**)&grand.inode);
		if (status != B_OK)
			return status;
		grand.held = true;
	}
	exfat_node dir;
	exfat_node found;
	MutexLocker allocation(volume->AllocLock());
	if (grand.held)
		fill_node(grand.inode, &grand.node, NULL);
	fill_node(directory, &dir, grand.held ? &grand.node : NULL);
	status_t status = exfat_lookup(volume->Store(), volume->Disk(), &dir, name,
		&found);
	allocation.Unlock();
	if (status != B_OK) {
		release_parent(volume, &grand);
		return status;
	}
	if (directoryOnly && !found.is_dir) {
		release_parent(volume, &grand);
		return B_NOT_A_DIRECTORY;
	}
	if (!directoryOnly && found.is_dir) {
		release_parent(volume, &grand);
		return B_IS_A_DIRECTORY;
	}
	ino_t id = volume->GetIno(found.entry_cluster, found.entry_index,
		directory->ID(), directory->StartCluster(), (uint64)directory->Size(),
		directory->StreamFlags(), directory->ID() == 1);
	if (id == 0) {
		release_parent(volume, &grand);
		return B_NO_MEMORY;
	}
	Inode* inode = NULL;
	status = get_vnode(volume->FSVolume(), id, (void**)&inode);
	if (status != B_OK) {
		release_parent(volume, &grand);
		return status;
	}
	allocation.Lock();
	if (grand.held)
		fill_node(grand.inode, &grand.node, NULL);
	fill_node(directory, &dir, grand.held ? &grand.node : NULL);
	status = exfat_remove_entry(volume->Store(), volume->Disk(),
		grand.held ? &grand.node : NULL, &dir, name, &found);
	note_disk(volume, status);
	if (status == B_OK) {
		adopt(directory, &dir, grand.held ? grand.inode
			: (directory->ID() != 1 ? volume->RootNode() : NULL));
		// with the lock held, so that nothing is created in it anymore
		inode->SetDeleted();
	}
	allocation.Unlock();
	if (status == B_OK)
		directory->ApplyCacheSize();
	release_parent(volume, &grand);
	if (status != B_OK) {
		put_vnode(volume->FSVolume(), id);
		return status;
	}
	volume->ForgetIno(id);
	notify_entry_removed(volume->ID(), directory->ID(), name, id);
	remove_vnode(volume->FSVolume(), id);
	put_vnode(volume->FSVolume(), id);
	return B_OK;
}


status_t
exfat_unlink(fs_volume* _volume, fs_vnode* _directory, const char* name)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;
	rw_lock_write_lock(directory->Lock());
	status_t status = unlink_name(volume, directory, name, false);
	rw_lock_write_unlock(directory->Lock());
	return status;
}


status_t
exfat_remove_dir(fs_volume* _volume, fs_vnode* _directory, const char* name)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;
	rw_lock_write_lock(directory->Lock());
	status_t status = unlink_name(volume, directory, name, true);
	rw_lock_write_unlock(directory->Lock());
	return status;
}


status_t
exfat_remove_vnode(fs_volume* _volume, fs_vnode* _node, bool /*reenter*/)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	volume->ForgetIno(inode->ID());
	if (inode->IsDeleted() && inode->ID() != 1) {
		MutexLocker allocation(volume->AllocLock());
		status_t freed = exfat_free_allocation(volume->Store(), volume->Disk(),
			inode->StartCluster(), (uint64)inode->Size(), inode->StreamFlags());
		if (freed == B_BAD_DATA)
			volume->MarkReadOnly();
	}
	delete inode;
	return B_OK;
}


static status_t
unlock_pair(Inode* first, Inode* second, status_t status)
{
	if (first != second)
		rw_lock_write_unlock(second->Lock());
	rw_lock_write_unlock(first->Lock());
	return status;
}


static status_t
same_tree(Volume* volume, ino_t parent, ino_t child)
{
	ino_t cursor = parent;
	for (int guard = 0; guard < 256 && cursor > 1; guard++) {
		if (cursor == child)
			return B_BAD_VALUE;
		Inode* inode = NULL;
		status_t status = get_vnode(volume->FSVolume(), cursor, (void**)&inode);
		if (status != B_OK)
			return status;
		ino_t next = inode->Parent();
		put_vnode(volume->FSVolume(), cursor);
		cursor = next;
	}
	if (cursor > 1)
		return B_BAD_VALUE;
	return B_OK;
}


status_t
exfat_rename_vnode(fs_volume* _volume, fs_vnode* _fromDir, const char* fromName,
	fs_vnode* _toDir, const char* toName)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* fromDir = (Inode*)_fromDir->private_node;
	Inode* toDir = (Inode*)_toDir->private_node;
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (strcmp(fromName, ".") == 0 || strcmp(fromName, "..") == 0
		|| strcmp(toName, ".") == 0 || strcmp(toName, "..") == 0) {
		return B_NOT_ALLOWED;
	}

	// Rename locks the moved item while it holds both folders, and
	// same_tree() needs a tree that does not change.
	MutexLocker renameLocker(volume->RenameLock());

	Inode* first = fromDir->ID() <= toDir->ID() ? fromDir : toDir;
	Inode* second = first == fromDir ? toDir : fromDir;
	rw_lock_write_lock(first->Lock());
	first->LookupCacheClear();
	if (first != second) {
		rw_lock_write_lock(second->Lock());
		second->LookupCacheClear();
	}

	held_parent fromGrand;
	held_parent toGrand;
	memset(&fromGrand, 0, sizeof(fromGrand));
	memset(&toGrand, 0, sizeof(toGrand));
	if (fromDir->ID() != 1) {
		status_t held = get_vnode(volume->FSVolume(), fromDir->Parent(),
			(void**)&fromGrand.inode);
		if (held != B_OK)
			return unlock_pair(first, second, held);
		fromGrand.held = true;
	}
	if (toDir != fromDir && toDir->ID() != 1) {
		status_t held = get_vnode(volume->FSVolume(), toDir->Parent(),
			(void**)&toGrand.inode);
		if (held != B_OK) {
			release_parent(volume, &fromGrand);
			return unlock_pair(first, second,
				toDir->IsDeleted() ? B_ENTRY_NOT_FOUND : held);
		}
		toGrand.held = true;
	}
	exfat_node fromNode;
	exfat_node toNode;
	exfat_node source;
	exfat_node dest;
	bool replace = false;
	ino_t sourceID = 0;
	ino_t destID = 0;
	exfat_node* dirTo = fromDir != toDir ? &toNode : &fromNode;
	MutexLocker allocation(volume->AllocLock());
	fill_node(fromDir, &fromNode, NULL);
	if (fromDir != toDir)
		fill_node(toDir, &toNode, NULL);
	status_t status = exfat_lookup(volume->Store(), volume->Disk(), &fromNode,
		fromName, &source);
	if (status == B_OK) {
		sourceID = volume->GetIno(source.entry_cluster, source.entry_index,
			fromDir->ID(), fromDir->StartCluster(), (uint64)fromDir->Size(),
			fromDir->StreamFlags(), fromDir->ID() == 1);
		if (sourceID == 0)
			status = B_NO_MEMORY;
	}
	if (status == B_OK) {
		status = exfat_lookup(volume->Store(), volume->Disk(), dirTo, toName,
			&dest);
		if (status == B_ENTRY_NOT_FOUND)
			status = B_OK;
		else if (status == B_OK) {
			destID = volume->GetIno(dest.entry_cluster, dest.entry_index,
				toDir->ID(), toDir->StartCluster(), (uint64)toDir->Size(),
				toDir->StreamFlags(), toDir->ID() == 1);
			if (destID == 0)
				status = B_NO_MEMORY;
			else if (destID != sourceID) {
				if (source.is_dir != dest.is_dir)
					status = dest.is_dir ? B_IS_A_DIRECTORY : B_NOT_A_DIRECTORY;
				else
					replace = true;
			}
		}
	}
	allocation.Unlock();

	/* Acquire the vnodes outside AllocLock to avoid VFS eviction deadlock.
	   Both entries stay where they are because of the write locks taken at
	   the top of this function: all directory mutators (create, unlink,
	   rmdir, rename) take that write lock, in-place child metadata updates
	   never relocate entries, and get_vnode() only reads the entry set. */
	if (status == B_OK && source.is_dir)
		status = same_tree(volume, toDir->ID(), sourceID);
	Inode* live = NULL;
	Inode* replaced = NULL;
	if (status == B_OK) {
		status = get_vnode(volume->FSVolume(), sourceID, (void**)&live);
		if (status != B_OK)
			live = NULL;
	}
	if (status == B_OK && replace) {
		status = get_vnode(volume->FSVolume(), destID, (void**)&replaced);
		if (status != B_OK)
			replaced = NULL;
	}

	if (status == B_OK) {
		// Both locks stay held until everything is done: a write to the moved
		// item must not see its old entry, toDir must not be removed, and a
		// folder that is replaced must stay empty.
		live->MetaLock();
		allocation.Lock();
		if (fromGrand.held)
			fill_node(fromGrand.inode, &fromGrand.node, NULL);
		if (toGrand.held)
			fill_node(toGrand.inode, &toGrand.node, NULL);
		fill_node(fromDir, &fromNode, fromGrand.held ? &fromGrand.node : NULL);
		if (fromDir != toDir)
			fill_node(toDir, &toNode, toGrand.held ? &toGrand.node : NULL);
		exfat_time time = current_time();
		exfat_node moved;
		bool renamed = false;
		if (toDir->IsDeleted())
			status = B_ENTRY_NOT_FOUND;
		else {
			status = exfat_rename(volume->Store(), volume->Disk(),
				fromGrand.held ? &fromGrand.node : NULL, &fromNode, fromName,
				toDir == fromDir ? (fromGrand.held ? &fromGrand.node : NULL)
					: (toGrand.held ? &toGrand.node : NULL),
				dirTo, toName, &time, &moved);
			note_disk(volume, status);
			renamed = status == B_OK;
			// also after an error, see create_entry()
			adopt(fromDir, &fromNode, fromGrand.held ? fromGrand.inode
				: (fromDir->ID() != 1 ? volume->RootNode() : NULL));
			if (fromDir != toDir)
				adopt(toDir, dirTo, toGrand.held ? toGrand.inode
					: (toDir->ID() != 1 ? volume->RootNode() : NULL));
			// exfat_rename() does not change the parents of the two folders,
			// and their copies can be older than fromDir or toDir themselves
		}
		if (renamed && replace) {
			status = exfat_deactivate(volume->Store(), volume->Disk(), dirTo,
				dest.entry_index, (uint32)dest.secondary_count + 1);
			note_disk(volume, status);
			if (status == B_OK)
				replaced->SetDeleted();
		}
		if (renamed) {
			volume->MoveNode(sourceID, moved.entry_cluster, moved.entry_index,
				toDir->ID());
			volume->SetDir(sourceID, toDir->StartCluster(),
				(uint64)toDir->Size(), toDir->StreamFlags(), toDir->ID() == 1);
			if (replace && status == B_OK)
				volume->ForgetIno(destID);
			live->AdoptStream(moved.first_cluster, moved.data_length,
				moved.valid_length, moved.flags, moved.attributes,
				moved.secondary_count, moved.entry_cluster,
				moved.entry_index, moved.name_hash, true, moved.primary);
			live->SetParent(toDir->ID());
		}
		allocation.Unlock();
		live->MetaUnlock();
	}
	// The size of the moved item stays the same. Its file cache must not be
	// touched: a write that is going on could just be adding pages to it.
	if (live != NULL)
		put_vnode(volume->FSVolume(), sourceID);
	if (replaced != NULL) {
		if (status == B_OK)
			remove_vnode(volume->FSVolume(), destID);
		put_vnode(volume->FSVolume(), destID);
	}
	release_parent(volume, &fromGrand);
	release_parent(volume, &toGrand);
	if (status == B_OK) {
		notify_entry_moved(volume->ID(), fromDir->ID(), fromName, toDir->ID(),
			toName, sourceID);
	}
	return unlock_pair(first, second, status);
}


status_t
exfat_set_file_size(Inode* inode, off_t size)
{
	Volume* volume = inode->GetVolume();
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (inode->IsDirectory())
		return B_IS_A_DIRECTORY;
	if (size < 0)
		return B_BAD_VALUE;
	inode->WriteLock();
	held_parent parent;
	held_parent grand;
	status_t status = hold_parent(volume, inode, &parent, &grand);
	if (status != B_OK) {
		inode->WriteUnlock();
		return status;
	}
	off_t oldSize = inode->Size();
	if (size < oldSize && inode->FileCache() != NULL) {
		status = file_cache_sync(inode->FileCache());
		if (status != B_OK) {
			inode->WriteUnlock();
			release_parent(volume, &grand);
			release_parent(volume, &parent);
			return status;
		}
	}
	exfat_node node;
	exfat_time time = current_time();
	inode->MetaLock();
	MutexLocker allocation(volume->AllocLock());
	if (!parents_current(inode, &parent, &grand)) {
		allocation.Unlock();
		inode->MetaUnlock();
		release_parent(volume, &grand);
		release_parent(volume, &parent);
		status = rehold_parent(volume, inode, &parent, &grand, allocation);
		if (status != B_OK) {
			inode->WriteUnlock();
			return status;
		}
	}
	if (parent.held)
		fill_node(parent.inode, &parent.node, NULL);
	if (grand.held)
		fill_node(grand.inode, &grand.node, NULL);
	fill_node(inode, &node, parent.held ? &parent.node : NULL);
	// exfat_write_pages() can move the valid length until the MetaLock()
	uint64 memoryValid = (uint64)inode->ValidSize();
	uint64 valid = inode->CommittedValid();
	if (size < oldSize && (uint64)size < valid)
		valid = (uint64)size;
	status = exfat_set_size(volume->Store(), volume->Disk(),
		parent.held ? &parent.node : NULL, &node, (uint64)size, valid,
		&time, true);
	note_disk(volume, status);
	if (status == B_OK) {
		adopt(inode, &node, parent.held ? parent.inode : volume->RootNode());
		if (parent.held)
			adopt(parent.inode, &parent.node, grand.held ? grand.inode
				: (parent.inode->ID() != 1 ? volume->RootNode() : NULL));
		if (grand.held)
			adopt(grand.inode, &grand.node, NULL);
		uint64 memory = memoryValid;
		if (size < oldSize && (uint64)size < memory)
			memory = (uint64)size;
		if (memory > (uint64)inode->ValidSize())
			inode->SetValidLength(memory);
	}
	allocation.Unlock();
	inode->MetaUnlock();
	if (status == B_OK)
		inode->ApplyCacheSize(oldSize);
	inode->WriteUnlock();
	release_parent(volume, &grand);
	release_parent(volume, &parent);
	if (status == B_OK)
		notify_stat_changed(volume->ID(), inode->Parent(), inode->ID(),
			B_STAT_SIZE | B_STAT_MODIFICATION_TIME);
	return status;
}


status_t	exfat_commit_inode(Inode* inode, bool flushDrive);


status_t
exfat_write_stat(fs_volume* _volume, fs_vnode* _node, const struct stat* stat,
	uint32 mask)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if ((mask & (B_STAT_SIZE | B_STAT_MODE | B_STAT_MODIFICATION_TIME
			| B_STAT_CREATION_TIME | B_STAT_ACCESS_TIME
			| B_STAT_CHANGE_TIME)) == 0) {
		return B_OK;
	}
	inode->WriteLock();
	status_t status = B_OK;
	if ((mask & B_STAT_SIZE) != 0)
		status = exfat_set_file_size(inode, stat->st_size);
	// Committing the data sets the times to now. Do it first, or closing the
	// file would do it later, over the times set here.
	if (status == B_OK && (mask & (B_STAT_MODIFICATION_TIME
			| B_STAT_ACCESS_TIME)) != 0) {
		status = exfat_commit_inode(inode, false);
	}
	if (status == B_OK && !inode->IsDeleted() && (mask & (B_STAT_MODE
		| B_STAT_MODIFICATION_TIME
			| B_STAT_CREATION_TIME | B_STAT_ACCESS_TIME
			| B_STAT_CHANGE_TIME)) != 0) {
		held_parent parent;
		held_parent grand;
		status = hold_parent(volume, inode, &parent, &grand);
		if (status != B_OK) {
			inode->WriteUnlock();
			return status;
		}
		exfat_node node;
		inode->MetaLock();
		MutexLocker allocation(volume->AllocLock());
		if (!parents_current(inode, &parent, &grand)) {
			allocation.Unlock();
			inode->MetaUnlock();
			release_parent(volume, &grand);
			release_parent(volume, &parent);
			status = rehold_parent(volume, inode, &parent, &grand, allocation);
			if (status != B_OK) {
				inode->WriteUnlock();
				return status;
			}
		}
		if (parent.held)
			fill_node(parent.inode, &parent.node, NULL);
		if (grand.held)
			fill_node(grand.inode, &grand.node, NULL);
		fill_node(inode, &node, parent.held ? &parent.node : NULL);
		// a directory keeps its read-only attribute as it is, see
		// Inode::Mode()
		if (status == B_OK && (mask & B_STAT_MODE) != 0
			&& (node.attributes & EXFAT_ENTRY_ATTRIB_SUBDIR) == 0) {
			uint16 attributes = node.attributes;
			if ((stat->st_mode & S_IWUSR) == 0)
				attributes |= 0x01;
			else
				attributes = (uint16)(attributes & ~0x01);
			status = exfat_set_attributes(volume->Store(), volume->Disk(),
				parent.held ? &parent.node : NULL, &node, attributes);
		}
		exfat_time accessTime = current_time();
		exfat_time modifyTime = accessTime;
		exfat_time createTime = accessTime;
		accessTime.unix_seconds = stat->st_atim.tv_sec;
		accessTime.nanoseconds = (uint32)stat->st_atim.tv_nsec;
		modifyTime.unix_seconds = stat->st_mtim.tv_sec;
		modifyTime.nanoseconds = (uint32)stat->st_mtim.tv_nsec;
		createTime.unix_seconds = stat->st_crtim.tv_sec;
		createTime.nanoseconds = (uint32)stat->st_crtim.tv_nsec;
		if (status == B_OK && (mask & B_STAT_MODIFICATION_TIME) != 0)
			status = exfat_set_times(volume->Store(), volume->Disk(),
				parent.held ? &parent.node : NULL, &node, EXFAT_TIME_MODIFY,
				&modifyTime);
		if (status == B_OK && (mask & B_STAT_ACCESS_TIME) != 0)
			status = exfat_set_times(volume->Store(), volume->Disk(),
				parent.held ? &parent.node : NULL, &node, EXFAT_TIME_ACCESS,
				&accessTime);
		if (status == B_OK && (mask & B_STAT_CREATION_TIME) != 0)
			status = exfat_set_times(volume->Store(), volume->Disk(),
				parent.held ? &parent.node : NULL, &node, EXFAT_TIME_CREATE,
				&createTime);
		note_disk(volume, status);
		if (status == B_OK) {
			// node carries the committed valid length; data still only in
			// the file cache must stay valid until the inode is committed.
			uint64 memoryValid = (uint64)inode->ValidSize();
			adopt(inode, &node, parent.held ? parent.inode
				: volume->RootNode());
			if (memoryValid > (uint64)inode->ValidSize())
				inode->SetValidLength(memoryValid);
			if (parent.held)
				adopt(parent.inode, &parent.node, grand.held ? grand.inode
					: (parent.inode->ID() != 1 ? volume->RootNode() : NULL));
			if (grand.held)
				adopt(grand.inode, &grand.node, NULL);
		}
		allocation.Unlock();
		inode->MetaUnlock();
		if (status == B_OK)
			inode->ApplyCacheSize();
		release_parent(volume, &grand);
		release_parent(volume, &parent);
		if (status == B_OK)
			notify_stat_changed(volume->ID(), inode->Parent(), inode->ID(),
				mask);
	}
	inode->WriteUnlock();
	return status;
}


static status_t meta_lock_zeroed(Inode* inode, off_t pos);


status_t
exfat_write(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	const void* buffer, size_t* length)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	file_cookie* cookie = (file_cookie*)_cookie;
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (inode->IsDirectory())
		return B_IS_A_DIRECTORY;
	if (inode->FileCache() == NULL)
		return B_BAD_VALUE;
	// the open mode decides, as exfat_open() checked the permissions: the
	// descriptor that created a read-only file may still write to it
	if ((cookie->open_mode & O_RWMASK) == O_RDONLY)
		return B_NOT_ALLOWED;
	if (pos < 0)
		return B_BAD_VALUE;
	inode->WriteLock();
	if ((cookie->open_mode & O_APPEND) != 0)
		pos = inode->Size();
	if (*length > 0 && pos > OFF_MAX - (off_t)*length) {
		inode->WriteUnlock();
		return B_DEVICE_FULL;
	}
	off_t end = pos + (off_t)*length;
	uint64 limit = (uint64)volume->Disk()->cluster_count * volume->ClusterSize();
	if (end < 0 || (uint64)end > limit) {
		inode->WriteUnlock();
		return B_DEVICE_FULL;
	}
	off_t oldData = inode->Size();
	status_t status = B_OK;
	if (end > oldData) {
		held_parent parent;
		held_parent grand;
		status = hold_parent(volume, inode, &parent, &grand);
		if (status == B_OK) {
			inode->MetaLock();
			MutexLocker allocation(volume->AllocLock());
			bool locked = true;
			if (!parents_current(inode, &parent, &grand)) {
				allocation.Unlock();
				inode->MetaUnlock();
				release_parent(volume, &grand);
				release_parent(volume, &parent);
				status = rehold_parent(volume, inode, &parent, &grand,
					allocation);
				locked = status == B_OK;
			}
			if (status == B_OK) {
				if (parent.held)
					fill_node(parent.inode, &parent.node, NULL);
				if (grand.held)
					fill_node(grand.inode, &grand.node, NULL);
				exfat_node node;
				fill_node(inode, &node, parent.held ? &parent.node : NULL);
				status = exfat_set_size(volume->Store(), volume->Disk(),
					parent.held ? &parent.node : NULL, &node, (uint64)end,
					inode->CommittedValid(), NULL, false);
				note_disk(volume, status);
				if (status == B_OK) {
					uint64 memoryValid = (uint64)inode->ValidSize();
					adopt(inode, &node, parent.held ? parent.inode
						: volume->RootNode());
					if (memoryValid > (uint64)inode->ValidSize())
						inode->SetValidLength(memoryValid);
					if (parent.held)
						adopt(parent.inode, &parent.node,
							grand.held ? grand.inode
							: (parent.inode->ID() != 1 ? volume->RootNode()
								: NULL));
					if (grand.held)
						adopt(grand.inode, &grand.node, NULL);
				}
			}
			if (locked) {
				allocation.Unlock();
				inode->MetaUnlock();
			}
		}
		if (status == B_OK)
			inode->ApplyCacheSize(oldData);
		release_parent(volume, &grand);
		release_parent(volume, &parent);
	}
	if (status == B_OK) {
		// Reads would return what the reused clusters held before. Not
		// through the file cache: that would also clear what a program wrote
		// there through a mapping.
		status = meta_lock_zeroed(inode, pos);
		if (status == B_OK)
			inode->MetaUnlock();
	}
	size_t written = *length;
	if (status == B_OK && written > 0)
		status = file_cache_write(inode->FileCache(), NULL, pos, buffer, &written);
	if (status == B_OK) {
		// exfat_write_pages() can have moved the valid length further
		inode->MetaLock();
		if (pos + (off_t)written > inode->ValidSize())
			inode->SetValidLength((uint64)(pos + (off_t)written));
		if (written > 0)
			inode->SetDataDirty(true);
		inode->MetaUnlock();
	}
	// Do not leave the file larger than what was written, or appending again
	// would leave a hole.
	off_t reached = status == B_OK && written > 0
		? pos + (off_t)written : oldData;
	if (end > oldData && reached < end && inode->Size() == end)
		exfat_set_file_size(inode, max_c(reached, oldData));
	inode->WriteUnlock();
	if (status != B_OK) {
		*length = 0;
		return status;
	}
	*length = written;
	notify_stat_changed(volume->ID(), inode->Parent(), inode->ID(),
		B_STAT_SIZE | B_STAT_MODIFICATION_TIME);
	return B_OK;
}


static status_t
device_range(int fd, bool write, off_t offset, void* buffer, size_t length)
{
	file_io_vec fileVec;
	fileVec.offset = offset;
	fileVec.length = (off_t)length;
	iovec vec;
	vec.iov_base = buffer;
	vec.iov_len = length;
	uint32 index = 0;
	size_t vecOffset = 0;
	size_t bytes = length;
	status_t status = write
		? write_file_io_vec_pages(fd, &fileVec, 1, &vec, 1, &index, &vecOffset,
			&bytes)
		: read_file_io_vec_pages(fd, &fileVec, 1, &vec, 1, &index, &vecOffset,
			&bytes);
	if (status == B_OK && bytes != length)
		status = B_IO_ERROR;
	return status;
}


// The page hooks get the buffer of the program when the file cache is disabled
// or memory is low.
static status_t
copy_buffer(void* to, const void* from, size_t bytes)
{
	if (IS_USER_ADDRESS(to) || IS_USER_ADDRESS(from))
		return user_memcpy(to, from, bytes);
	memcpy(to, from, bytes);
	return B_OK;
}


// the most one pass of exfat_device_transfer() moves
static const size_t kMaxTransfer = 256 * 1024;


status_t
exfat_device_transfer(Volume* volume, Inode* inode, off_t pos,
	const iovec* vecs, size_t count, size_t* _numBytes, bool write)
{
	size_t todo = *_numBytes;
	size_t done = 0;
	uint32 vecIndex = 0;
	size_t vecOff = 0;
	status_t status = B_OK;
	uint32 bsize = volume->BlockSize();
	if (bsize == 0 || (bsize & (bsize - 1)) != 0)
		return B_BAD_VALUE;
	uint8* bounce = NULL;
	while (done < todo && vecIndex < count && status == B_OK) {
		if (vecOff >= vecs[vecIndex].iov_len) {
			vecIndex++;
			vecOff = 0;
			continue;
		}
		off_t physical = 0;
		off_t run = 0;
		status = inode->FindBlock(pos + (off_t)done, physical, &run,
			(off_t)(todo - done));
		if (status != B_OK)
			break;
		size_t avail = todo - done;
		if ((off_t)avail > run)
			avail = (size_t)run;
		// one pass moves at most 256 KiB; discarding the rest of a long run
		// in every pass made large writes quadratic
		if (avail > kMaxTransfer)
			avail = kMaxTransfer;

		// Metadata goes through the block cache, file data does not. A
		// cluster that held a directory and now holds file data can still
		// have dirty blocks in the cache, which would be written over the
		// data later; drop them first.
		if (write) {
			off_t first = physical / bsize;
			off_t last = (physical + (off_t)avail + bsize - 1) / bsize;
			block_cache_discard(volume->BlockCache(), first,
				(size_t)(last - first));
		}

		/* Fast path: sector-aligned scatter-gather transfer across multiple
		   iovecs in a single device call (up to 256 KiB per call). */
		uint32 skip = (uint32)((uint64)physical & (bsize - 1));
		if (skip == 0 && avail >= bsize) {
			size_t aligned = avail & ~((size_t)bsize - 1);
			file_io_vec fileVec;
			fileVec.offset = physical;
			fileVec.length = (off_t)aligned;
			size_t transferred = aligned;
			// The helpers do not always move the vec position on (a read
			// that starts at the beginning of a vec returns early without
			// it), so work on a copy and advance it here.
			uint32 index = vecIndex;
			size_t offset = vecOff;
			status = write
				? write_file_io_vec_pages(volume->Device(), &fileVec, 1,
					vecs, count, &index, &offset, &transferred)
				: read_file_io_vec_pages(volume->Device(), &fileVec, 1,
					vecs, count, &index, &offset, &transferred);
			if (status == B_OK && transferred == 0)
				status = B_IO_ERROR;
			if (status != B_OK)
				break;
			done += transferred;
			for (size_t left = transferred; left > 0 && vecIndex < count;) {
				size_t step = min_c(left, vecs[vecIndex].iov_len - vecOff);
				vecOff += step;
				left -= step;
				if (vecOff >= vecs[vecIndex].iov_len) {
					vecIndex++;
					vecOff = 0;
				}
			}
			continue;
		}

		/* Slow path: unaligned head or tail sector via bounce buffer. */
		size_t room = vecs[vecIndex].iov_len - vecOff;
		size_t piece = bsize - skip;
		if (piece > avail)
			piece = avail;
		if (piece > room)
			piece = room;
		if (bounce == NULL) {
			bounce = (uint8*)malloc(bsize);
			if (bounce == NULL) {
				status = B_NO_MEMORY;
				break;
			}
		}
		off_t sector = physical - (off_t)skip;
		uint8* dest = (uint8*)vecs[vecIndex].iov_base + vecOff;
		if (write && piece != bsize) {
			status = device_range(volume->Device(), false, sector, bounce,
				bsize);
			if (status != B_OK)
				break;
		}
		if (write) {
			status = copy_buffer(bounce + skip, dest, piece);
			if (status == B_OK) {
				status = device_range(volume->Device(), true, sector, bounce,
					bsize);
			}
		} else {
			status = device_range(volume->Device(), false, sector, bounce,
				bsize);
			if (status == B_OK)
				status = copy_buffer(dest, bounce + skip, piece);
		}
		if (status != B_OK)
			break;
		done += piece;
		vecOff += piece;
		if (vecOff >= vecs[vecIndex].iov_len) {
			vecIndex++;
			vecOff = 0;
		}
	}
	free(bounce);
	if (write)
		volume->CountWrite();
	if (status == B_ENTRY_NOT_FOUND && done > 0)
		status = B_OK;
	*_numBytes = done;
	if (status != B_OK) {
		static int32 sTransferReport = 0;
		if (atomic_add(&sTransferReport, 1) == 0) {
			dprintf("exfat: device io ino %" B_PRIdINO " pos %" B_PRIdOFF
				" write %d: %s\n", inode->ID(), pos, write ? 1 : 0,
				strerror(status));
		}
		return status;
	}
	return B_OK;
}


/*!	Calls \a function for a buffer of a program, one piece at a time, with that
	piece locked in memory. The buffer can be a mapping of the same file: a page
	fault on it while \a function holds the lock of the inode would wait for
	that lock in exfat_read_pages().
*/
status_t
exfat_transfer_user(exfat_transfer_func function, Volume* volume, Inode* inode,
	off_t pos, const iovec* vecs, size_t count, size_t* _numBytes,
	uint32 lockFlags)
{
	size_t left = *_numBytes;
	*_numBytes = 0;
	for (size_t i = 0; i < count && left > 0; i++) {
		uint8* buffer = (uint8*)vecs[i].iov_base;
		size_t length = min_c(vecs[i].iov_len, left);
		left -= length;
		while (length > 0) {
			iovec vec;
			vec.iov_base = buffer;
			vec.iov_len = min_c(length,
				kMaxTransfer - (size_t)(pos % (off_t)kMaxTransfer));
			status_t status = lock_memory(buffer, vec.iov_len, lockFlags);
			if (status != B_OK)
				return status == B_NO_MEMORY ? status : B_BAD_ADDRESS;
			size_t bytes = vec.iov_len;
			status = function(volume, inode, pos, &vec, 1, &bytes);
			unlock_memory(buffer, vec.iov_len, lockFlags);
			if (status == B_ENTRY_NOT_FOUND && *_numBytes > 0)
				return B_OK;
			if (status != B_OK)
				return status;
			*_numBytes += bytes;
			if (bytes < vec.iov_len)
				return B_OK;
			buffer += bytes;
			pos += bytes;
			length -= bytes;
		}
	}
	return B_OK;
}


/*!	Zeroes the disk from the valid length up to \a pos (or the end of the
	file), and moves the valid length there. What the file cache has of that
	part is either zero as well, or was changed through a mapping and is written
	later.
	Returns with the MetaLock() held if it succeeds. The lock is taken for each
	piece, so that a large gap does not block stat() and reading for minutes.
*/
static status_t
meta_lock_zeroed(Inode* inode, off_t pos)
{
	static const uint8 kZeros[4096] = {};
	static const size_t kVecCount = 16;
	iovec vecs[kVecCount];
	for (size_t i = 0; i < kVecCount; i++) {
		vecs[i].iov_base = (void*)kZeros;
		vecs[i].iov_len = sizeof(kZeros);
	}
	while (true) {
		inode->MetaLock();
		off_t at = inode->ValidSize();
		off_t end = min_c(pos, inode->Size());
		if (at >= end)
			return B_OK;
		// end each piece at a sector: only the first one can start inside of
		// one, and needs to read it
		off_t pieceEnd = at + (off_t)(kVecCount * sizeof(kZeros));
		pieceEnd -= pieceEnd % inode->GetVolume()->BlockSize();
		size_t bytes = (size_t)(min_c(end, pieceEnd) - at);
		status_t status = exfat_device_transfer(inode->GetVolume(), inode, at,
			vecs, kVecCount, &bytes, true);
		if (status == B_OK && bytes == 0)
			status = B_IO_ERROR;
		if (status == B_OK)
			inode->SetValidLength((uint64)(at + (off_t)bytes));
		inode->MetaUnlock();
		if (status != B_OK)
			return status;
	}
}


static status_t
write_pages(Volume* volume, Inode* inode, off_t pos, const iovec* vecs,
	size_t count, size_t* _numBytes)
{
	inode->ReadLock();
	if (min_c(pos + (off_t)*_numBytes, inode->Size()) <= inode->ValidSize()) {
		status_t status = exfat_device_transfer(volume, inode, pos, vecs,
			count, _numBytes, true);
		inode->ReadUnlock();
		return status;
	}
	inode->ReadUnlock();

	// Pages past the valid length: the program changed them through a mapping
	// of the file, or exfat_write() is not done yet. They would read back as
	// zeros if the valid length stayed where it is.
	status_t status = meta_lock_zeroed(inode, pos);
	if (status != B_OK)
		return status;
	status = exfat_device_transfer(volume, inode, pos, vecs, count, _numBytes,
		true);
	if (status == B_OK) {
		off_t end = min_c(pos + (off_t)*_numBytes, inode->Size());
		if (end > inode->ValidSize())
			inode->SetValidLength((uint64)end);
	}
	inode->MetaUnlock();
	return status;
}


status_t
exfat_write_pages(fs_volume* _volume, fs_vnode* _node, void*,
	off_t pos, const iovec* vecs, size_t count, size_t* _numBytes)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (inode->Map() == NULL)
		return B_BAD_VALUE;

	if (count > 0 && IS_USER_ADDRESS(vecs[0].iov_base)) {
		return exfat_transfer_user(write_pages, volume, inode, pos, vecs,
			count, _numBytes, 0);
	}
	return write_pages(volume, inode, pos, vecs, count, _numBytes);
}


status_t
exfat_commit_inode(Inode* inode, bool flushDrive)
{
	if (!inode->NeedsCommit())
		return B_OK;
	Volume* volume = inode->GetVolume();
	if (volume->IsReadOnly())
		return B_READ_ONLY_DEVICE;
	inode->WriteLock();
	if (!inode->NeedsCommit()) {
		inode->WriteUnlock();
		return B_OK;
	}
	if (inode->FileCache() != NULL) {
		status_t status = file_cache_sync(inode->FileCache());
		if (status != B_OK) {
			inode->WriteUnlock();
			return status;
		}
	}
	if (flushDrive) {
		status_t flushed = volume->FlushDrive();
		if (flushed != B_OK) {
			inode->WriteUnlock();
			return flushed;
		}
	}
	held_parent parent;
	held_parent grand;
	memset(&parent, 0, sizeof(parent));
	memset(&grand, 0, sizeof(grand));
	status_t status = hold_parent(volume, inode, &parent, &grand);
	if (status != B_OK) {
		inode->WriteUnlock();
		return status;
	}
	inode->MetaLock();
	MutexLocker allocation(volume->AllocLock());
	if (!parents_current(inode, &parent, &grand)) {
		allocation.Unlock();
		inode->MetaUnlock();
		release_parent(volume, &grand);
		release_parent(volume, &parent);
		status = rehold_parent(volume, inode, &parent, &grand, allocation);
		if (status != B_OK) {
			inode->WriteUnlock();
			return status;
		}
	}
	if (parent.held)
		fill_node(parent.inode, &parent.node, NULL);
	if (grand.held)
		fill_node(grand.inode, &grand.node, NULL);
	exfat_node node;
	fill_node(inode, &node, parent.held ? &parent.node : NULL);
	exfat_time time = current_time();
	status = exfat_set_size(volume->Store(), volume->Disk(),
		parent.held ? &parent.node : NULL, &node, (uint64)inode->Size(),
		(uint64)inode->ValidSize(), &time, true);
	note_disk(volume, status);
	if (status == B_OK) {
		adopt(inode, &node, parent.held ? parent.inode : volume->RootNode());
		inode->SetDataDirty(false);
		if (parent.held)
			adopt(parent.inode, &parent.node, grand.held ? grand.inode
				: (parent.inode->ID() != 1 ? volume->RootNode() : NULL));
	}
	allocation.Unlock();
	inode->MetaUnlock();
	inode->WriteUnlock();
	release_parent(volume, &grand);
	release_parent(volume, &parent);
	return status;
}


status_t
exfat_commit(fs_volume* _volume, fs_vnode* _node)
{
	return exfat_commit_inode((Inode*)_node->private_node, false);
}


status_t
exfat_fsync(fs_volume* _volume, fs_vnode* _node, bool /*dataOnly*/)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	inode->WriteLock();
	status_t status = B_OK;
	if (inode->FileCache() != NULL)
		status = file_cache_sync(inode->FileCache());
	// the kernel calls this for each node that it frees, also if it was only
	// read
	int64 writes = volume->Writes();
	if (status == B_OK && !inode->NeedsCommit()
		&& writes == volume->FlushedWrites()) {
		inode->WriteUnlock();
		return B_OK;
	}
	// exfat_commit_inode() does it before it writes the entry
	if (status == B_OK && !inode->NeedsCommit())
		status = volume->FlushDrive();
	inode->WriteUnlock();
	if (status == B_OK)
		status = exfat_commit_inode(inode, true);
	if (status == B_OK)
		status = block_cache_sync(volume->BlockCache());
	if (status == B_OK)
		status = volume->FlushDrive();
	if (status == B_OK)
		volume->SetFlushedWrites(writes);
	return status;
}


status_t
exfat_sync_volume(fs_volume* _volume)
{
	Volume* volume = (Volume*)_volume->private_volume;
	status_t status = volume->SyncDisk();
	// If the medium is gone, there is nothing left to save, and with an error
	// fs_unmount() would give up, even if it is forced.
	return volume->IsReadOnly() ? B_OK : status;
}


status_t
exfat_zero_past_valid(Inode* inode, off_t pos, const iovec* vecs, size_t count,
	size_t bytes)
{
	off_t valid = inode->ValidSize();
	size_t skip = 0;
	if (pos < valid) {
		if (pos + (off_t)bytes <= valid)
			return B_OK;
		skip = (size_t)(valid - pos);
	}
	size_t left = bytes - skip;
	size_t index = 0;
	size_t offset = 0;
	while (index < count && skip > 0) {
		size_t room = vecs[index].iov_len - offset;
		if (skip < room) {
			offset += skip;
			skip = 0;
			break;
		}
		skip -= room;
		offset = 0;
		index++;
	}
	while (index < count && left > 0) {
		size_t room = vecs[index].iov_len - offset;
		size_t piece = room < left ? room : left;
		uint8* buffer = (uint8*)vecs[index].iov_base + offset;
		if (IS_USER_ADDRESS(buffer)) {
			status_t status = user_memset(buffer, 0, piece);
			if (status != B_OK)
				return status;
		} else
			memset(buffer, 0, piece);
		left -= piece;
		offset = 0;
		index++;
	}
	return B_OK;
}
