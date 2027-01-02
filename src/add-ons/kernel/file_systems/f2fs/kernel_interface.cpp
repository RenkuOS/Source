/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


//!	F2FS, the Flash-Friendly File System of Linux


#include "Attributes.h"
#include "Inode.h"
#include "Volume.h"

#include <file_systems/fs_ops_support.h>


#define ERROR(x...) dprintf("f2fs: " x)


extern fs_volume_ops gF2FSVolumeOps;
extern fs_vnode_ops gF2FSVnodeOps;


/*!	The names of the attributes at the time of the first read or the last
	rewind, so that attributes can be removed between two reads. It is
	protected by the volume's write lock.
*/
struct attr_dir_cookie {
	attr_dir_cookie()
		:
		names(NULL),
		size(0),
		position(0)
	{
	}

	~attr_dir_cookie()
	{
		free(names);
	}

	char*	names;
	size_t	size;
	size_t	position;
};


struct attr_cookie {
	char	name[B_ATTR_NAME_LENGTH];
	uint32	type;
};


static const uint32 kNodesForEntry = 16;
	// for adding, replacing and removing an entry: a new inode, and for up to
	// three directories an inode and the nodes on the way to a block
static const uint32 kBlocksForEntry = 6;


//	#pragma mark - Helpers


/*!	Gets the inode of the entry \a name. This cannot be done with the volume
	locked, so the caller has to look the entry up again after locking it.
*/
class EntryGetter {
public:
	EntryGetter(Volume* volume)
		:
		fVolume(volume),
		fInode(NULL)
	{
	}

	~EntryGetter()
	{
		Unset();
	}

	status_t SetTo(Inode* directory, const char* name)
	{
		Unset();

		// the inode can be gone because the entry was just removed, but not
		// each time
		for (int32 tries = 0; tries < 5; tries++) {
			ReadLocker locker(fVolume->Lock());
			ino_t id;
			status_t status = directory->Lookup(name, &id);
			locker.Unlock();
			if (status != B_OK)
				return status;

			status = get_vnode(fVolume->FSVolume(), id, (void**)&fInode);
			if (status == B_OK)
				return B_OK;
			fInode = NULL;
			if (status != B_ENTRY_NOT_FOUND)
				return status;
		}
		return B_BAD_DATA;
	}

	/*!	Whether \a name is still the same; needs the lock. */
	bool IsCurrent(Inode* directory, const char* name)
	{
		ino_t id;
		status_t status = directory->Lookup(name, &id);
		return fInode != NULL ? status == B_OK && id == fInode->ID()
			: status == B_ENTRY_NOT_FOUND;
	}

	void Unset()
	{
		if (fInode != NULL)
			put_vnode(fVolume->FSVolume(), fInode->ID());
		fInode = NULL;
	}

	Inode* Get() const { return fInode; }

private:
	Volume*	fVolume;
	Inode*	fInode;
};


static status_t
check_name(const char* name)
{
	if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return B_NOT_ALLOWED;
	return strlen(name) > F2FS_NAME_LENGTH ? B_NAME_TOO_LONG : B_OK;
}


/*!	The part of create_inode() that needs the vnode to be removed again when it
	fails.
*/
static status_t
fill_inode(Transaction& transaction, Inode* directory, Inode* inode,
	const char* name, mode_t mode, const char* path)
{
	status_t status = S_ISREG(mode) ? inode->CreateFileCache() : B_OK;
	if (status != B_OK)
		return transaction.Cancel(status);

	status = directory->AddEntry(name, inode->ID(), mode);
	if (status == B_FILE_TOO_LARGE)
		return transaction.Cancel(status);
	if (status == B_OK)
		status = inode->InitNew(directory, name, mode);
	if (status == B_OK && path != NULL)
		status = inode->SetLink(path);
	if (status == B_OK && S_ISDIR(mode)) {
		directory->ChangeLinkCount(1);
		status = directory->WriteBack();
	}
	if (status == B_OK) {
		status = publish_vnode(inode->GetVolume()->FSVolume(), inode->ID(),
			inode, &gF2FSVnodeOps, inode->Mode(), 0);
	}
	return status;
}


/*!	Creates a file, directory or symbolic link (then \a path is set). The
	caller gets a reference to the vnode.
*/
static status_t
create_inode(Volume* volume, Inode* directory, const char* name, mode_t mode,
	const char* path, ino_t* _id)
{
	if (!directory->IsDirectory())
		return B_NOT_A_DIRECTORY;
	status_t status = check_name(name);
	if (status != B_OK)
		return status == B_NOT_ALLOWED ? B_FILE_EXISTS : status;

	Transaction transaction(volume);
	status = directory->CheckPermissions(W_OK);
	if (status != B_OK)
		return status;
	if (directory->LinkCount() == 0)
		return B_ENTRY_NOT_FOUND;

	ino_t id;
	status = directory->Lookup(name, &id);
	if (status == B_OK)
		return B_FILE_EXISTS;
	if (status != B_ENTRY_NOT_FOUND)
		return status;

	status = transaction.Start(kNodesForEntry, kBlocksForEntry);
	if (status != B_OK)
		return status;
	uint32 nid;
	status = volume->Nodes().FindFree(&nid);
	if (status != B_OK)
		return transaction.Cancel(status);

	Inode* inode = new(std::nothrow) Inode(volume, nid);
	if (inode == NULL)
		return transaction.Cancel(B_NO_MEMORY);
	ObjectDeleter<Inode> inodeDeleter(inode);

	status = new_vnode(volume->FSVolume(), nid, inode, &gF2FSVnodeOps);
	if (status != B_OK)
		return transaction.Cancel(status);
	status = fill_inode(transaction, directory, inode, name, mode, path);
	if (status != B_OK) {
		// was not published yet, so this does not call our hooks
		remove_vnode(volume->FSVolume(), nid);
		return status;
	}
	inodeDeleter.Detach();

	transaction.Done();
	entry_cache_add(volume->ID(), directory->ID(), name, nid);
	notify_entry_created(volume->ID(), directory->ID(), name, nid);
	*_id = nid;
	return B_OK;
}


/*!	Has to be called before the first change of a transaction that calls
	unlink_inode(), as it can fail: remove_vnode() does for a directory that
	another volume is mounted on.
*/
static status_t
prepare_unlink(Volume* volume, Inode* inode)
{
	if (!inode->IsDirectory() && inode->LinkCount() > 1)
		return B_OK;

	status_t status = volume->AddOrphan(inode->ID());
	if (status != B_OK)
		return status;
	status = remove_vnode(volume->FSVolume(), inode->ID());
	if (status != B_OK)
		volume->RemoveOrphan(inode->ID());
	return status;
}


/*!	One name less for \a inode; without any it is deleted by the last
	put_vnode().
*/
static status_t
unlink_inode(Inode* inode)
{
	inode->ChangeLinkCount(inode->IsDirectory() ? -(int32)inode->LinkCount()
		: -1);
	inode->Touch(false);
	return inode->WriteBack();
}


static status_t
remove_entry(fs_volume* _volume, fs_vnode* _directory, const char* name,
	bool isDirectory)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;

	if (!directory->IsDirectory())
		return B_NOT_A_DIRECTORY;
	status_t status = check_name(name);
	if (status != B_OK)
		return status;

	EntryGetter entry(volume);
		// is put after the lock was released
	while (true) {
		status = entry.SetTo(directory, name);
		if (status != B_OK)
			return status;
		Inode* inode = entry.Get();

		Transaction transaction(volume);
		if (!entry.IsCurrent(directory, name))
			continue;
		status = directory->CheckPermissions(W_OK);
		if (status != B_OK)
			return status;
		if (inode->IsDirectory() != isDirectory)
			return isDirectory ? B_NOT_A_DIRECTORY : B_IS_A_DIRECTORY;
		if (isDirectory) {
			status = inode->IsEmpty();
			if (status != B_OK)
				return status;
		}
		if (inode->LinkCount() == 0)
			return B_BAD_DATA;
		if (inode->IsProtected())
			return B_NOT_ALLOWED;

		status = transaction.Start(kNodesForEntry, kBlocksForEntry, true);
		if (status != B_OK)
			return status;
		status = prepare_unlink(volume, inode);
		if (status != B_OK)
			return transaction.Cancel(status);
		status = directory->RemoveEntry(name);
		if (status == B_OK && isDirectory) {
			directory->ChangeLinkCount(-1);
			status = directory->WriteBack();
		}
		if (status == B_OK)
			status = unlink_inode(inode);
		if (status != B_OK)
			return status;
		transaction.Done();

		entry_cache_remove(volume->ID(), directory->ID(), name);
		if (isDirectory)
			entry_cache_remove(volume->ID(), inode->ID(), "..");
		notify_entry_removed(volume->ID(), directory->ID(), name,
			inode->ID());
		return B_OK;
	}
}


//	#pragma mark - Scanning


static float
f2fs_identify_partition(int fd, partition_data* partition, void** _cookie)
{
	f2fs_super_block* superBlock = new(std::nothrow) f2fs_super_block;
	if (superBlock == NULL)
		return -1;

	if (Volume::Identify(fd, superBlock) != B_OK) {
		delete superBlock;
		return -1;
	}

	*_cookie = superBlock;
	return 0.8f;
}


static status_t
f2fs_scan_partition(int fd, partition_data* partition, void* _cookie)
{
	f2fs_super_block* superBlock = (f2fs_super_block*)_cookie;

	partition->status = B_PARTITION_VALID;
	partition->flags |= B_PARTITION_FILE_SYSTEM;
	partition->content_size = LE64(superBlock->block_count) * F2FS_BLOCK_SIZE;
	partition->block_size = F2FS_BLOCK_SIZE;
	char name[B_FILE_NAME_LENGTH];
	Volume::GetName(*superBlock, name, sizeof(name));
	partition->content_name = strdup(name);

	return partition->content_name != NULL ? B_OK : B_NO_MEMORY;
}


static void
f2fs_free_identify_partition_cookie(partition_data* partition, void* _cookie)
{
	delete (f2fs_super_block*)_cookie;
}


//	#pragma mark - Volume


static status_t
f2fs_mount(fs_volume* _volume, const char* device, uint32 flags,
	const char* args, ino_t* _rootID)
{
	Volume* volume = new(std::nothrow) Volume(_volume);
	if (volume == NULL)
		return B_NO_MEMORY;

	status_t status = volume->Mount(device, flags);
	if (status != B_OK) {
		delete volume;
		return status;
	}

	_volume->private_volume = volume;
	_volume->ops = &gF2FSVolumeOps;

	{
		// check this first, as there is no way back from get_vnode()
		ReadLocker locker(volume->Lock());
		Inode root(volume, volume->RootID());
		status = root.Init();
		if (status == B_OK && !root.IsDirectory())
			status = B_BAD_DATA;
	}

	// The VFS expects the file system to hold a reference to its root node
	// until unmount()
	if (status == B_OK)
		status = get_vnode(_volume, volume->RootID(), NULL);
	if (status != B_OK) {
		ERROR("could not read the root directory\n");
		volume->Unmount();
		delete volume;
		return status;
	}

	*_rootID = volume->RootID();
	return B_OK;
}


static status_t
f2fs_unmount(fs_volume* _volume)
{
	Volume* volume = (Volume*)_volume->private_volume;
	put_vnode(_volume, volume->RootID());
	status_t status = volume->Unmount();
	delete volume;
	return status;
}


static status_t
f2fs_read_fs_info(fs_volume* _volume, struct fs_info* info)
{
	Volume* volume = (Volume*)_volume->private_volume;
	ReadLocker locker(volume->Lock());

	info->flags = B_FS_IS_PERSISTENT | B_FS_HAS_ATTR
		| (volume->IsReadOnly() ? B_FS_IS_READONLY : 0);
	info->block_size = F2FS_BLOCK_SIZE;
	info->io_size = 65536;
	info->total_blocks = volume->CountBlocks();
	info->free_blocks = volume->CountFreeBlocks();
	info->total_nodes = volume->Nodes().CountNodes();
	info->free_nodes = info->total_nodes - volume->CountInodes();
	Volume::GetName(volume->SuperBlock(), info->volume_name,
		sizeof(info->volume_name));
	strlcpy(info->fsh_name, "f2fs", sizeof(info->fsh_name));
	return B_OK;
}


static status_t
f2fs_sync(fs_volume* _volume)
{
	Volume* volume = (Volume*)_volume->private_volume;
	WriteLocker locker(volume->Lock());
	return volume->Checkpoint();
}


static status_t
f2fs_get_vnode(fs_volume* _volume, ino_t id, fs_vnode* _node, int* _type,
	uint32* _flags, bool reenter)
{
	Volume* volume = (Volume*)_volume->private_volume;

	Inode* inode = new(std::nothrow) Inode(volume, id);
	if (inode == NULL)
		return B_NO_MEMORY;

	ReadLocker locker(volume->Lock());
	status_t status = inode->Init();
	locker.Unlock();
	if (status == B_OK && inode->IsFile())
		status = inode->CreateFileCache();
	if (status != B_OK) {
		ERROR("could not read inode %" B_PRIdINO ": %s\n", id,
			strerror(status));
		delete inode;
		return status;
	}

	_node->private_node = inode;
	_node->ops = &gF2FSVnodeOps;
	*_type = inode->Mode();
	*_flags = 0;
	return B_OK;
}


//	#pragma mark - Vnodes


static status_t
f2fs_put_vnode(fs_volume* _volume, fs_vnode* _node, bool reenter)
{
	delete (Inode*)_node->private_node;
	return B_OK;
}


static status_t
f2fs_remove_vnode(fs_volume* _volume, fs_vnode* _node, bool reenter)
{
	Inode* inode = (Inode*)_node->private_node;
	status_t status = inode->Delete();
	delete inode;
	return status;
}


static status_t
f2fs_lookup(fs_volume* _volume, fs_vnode* _directory, const char* name,
	ino_t* _id)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;

	if (!directory->IsDirectory())
		return B_NOT_A_DIRECTORY;

	status_t status = directory->CheckPermissions(X_OK);
	if (status != B_OK)
		return status;

	ReadLocker locker(volume->Lock());
	status = directory->Lookup(name, _id);
	if (status == B_OK)
		entry_cache_add(volume->ID(), directory->ID(), name, *_id);
	else if (status == B_ENTRY_NOT_FOUND)
		entry_cache_add_missing(volume->ID(), directory->ID(), name);
	locker.Unlock();

	return status == B_OK ? get_vnode(_volume, *_id, NULL) : status;
}


static bool
f2fs_can_page(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return true;
}


static status_t
f2fs_read_pages(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	const iovec* vecs, size_t count, size_t* _numBytes)
{
	return ((Inode*)_node->private_node)->ReadPages(pos, vecs, count,
		_numBytes);
}


static status_t
f2fs_write_pages(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	const iovec* vecs, size_t count, size_t* _numBytes)
{
	return ((Inode*)_node->private_node)->WritePages(pos, vecs, count,
		_numBytes);
}


#ifndef FS_SHELL
static status_t
f2fs_io(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	io_request* request)
{
	return ((Inode*)_node->private_node)->IO(request);
}
#endif


static status_t
f2fs_set_flags(fs_volume* _volume, fs_vnode* _node, void* _cookie, int flags)
{
	// the cookie of a directory may be the one of open_dir()
	if (!((Inode*)_node->private_node)->IsDirectory()) {
		int* openMode = (int*)_cookie;
		*openMode = (*openMode & ~O_APPEND) | (flags & O_APPEND);
	}
	return B_OK;
}


static status_t
f2fs_fsync(fs_volume* _volume, fs_vnode* _node, bool dataOnly)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	if (inode->FileCache() != NULL) {
		status_t status = file_cache_sync(inode->FileCache());
		if (status != B_OK)
			return status;
	}

	// The VFS also calls this for every vnode it frees, so do not write a
	// checkpoint each time. The lock waits for one that is being written.
	ReadLocker locker(volume->Lock());
	const bool isDirty = inode->IsDirty();
	locker.Unlock();
	return isDirty ? f2fs_sync(_volume) : B_OK;
}


static status_t
f2fs_read_stat(fs_volume* _volume, fs_vnode* _node, struct stat* stat)
{
	Volume* volume = (Volume*)_volume->private_volume;
	ReadLocker locker(volume->Lock());
	((Inode*)_node->private_node)->FillStat(*stat);
	return B_OK;
}


static status_t
f2fs_write_stat(fs_volume* _volume, fs_vnode* _node, const struct stat* stat,
	uint32 mask)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;

	status_t status = inode->CheckWritable();
	if (status != B_OK)
		return status;
	struct stat old;
	f2fs_read_stat(_volume, _node, &old);
	status = check_write_stat_permissions(old.st_gid, old.st_uid, old.st_mode,
		mask, stat);
	if (status != B_OK)
		return status;

	if ((mask & B_STAT_SIZE) != 0) {
		if (inode->IsDirectory())
			return B_IS_A_DIRECTORY;
		if (!inode->IsFile())
			return B_BAD_VALUE;
		status = inode->SetSize(stat->st_size);
		if (status != B_OK)
			return status;
	}

	if ((mask & (B_STAT_MODE | B_STAT_UID | B_STAT_GID | B_STAT_ACCESS_TIME
			| B_STAT_MODIFICATION_TIME | B_STAT_CHANGE_TIME)) != 0) {
		Transaction transaction(volume);
		status = transaction.Start(1, 0, true);
		if (status == B_OK)
			status = inode->UpdateStat(*stat, mask);
		if (status != B_OK)
			return status;
		transaction.Done();
	}

	notify_stat_changed(volume->ID(), -1, inode->ID(), mask);
	return B_OK;
}


static status_t
f2fs_access(fs_volume* _volume, fs_vnode* _node, int accessMode)
{
	return ((Inode*)_node->private_node)->CheckPermissions(accessMode);
}


static status_t
f2fs_read_link(fs_volume* _volume, fs_vnode* _node, char* buffer,
	size_t* _bufferSize)
{
	Volume* volume = (Volume*)_volume->private_volume;
	ReadLocker locker(volume->Lock());
	return ((Inode*)_node->private_node)->ReadLink(buffer, _bufferSize);
}


static status_t
f2fs_create_symlink(fs_volume* _volume, fs_vnode* _directory, const char* name,
	const char* path, int mode)
{
	const size_t length = strlen(path);
	if (length == 0)
		return B_BAD_VALUE;
	if (length >= F2FS_BLOCK_SIZE)
		return B_NAME_TOO_LONG;

	ino_t id;
	status_t status = create_inode((Volume*)_volume->private_volume,
		(Inode*)_directory->private_node, name, S_IFLNK | 0777, path, &id);
	if (status == B_OK)
		put_vnode(_volume, id);
	return status;
}


static status_t
f2fs_link(fs_volume* _volume, fs_vnode* _directory, const char* name,
	fs_vnode* _node)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;
	Inode* inode = (Inode*)_node->private_node;

	if (!directory->IsDirectory())
		return B_NOT_A_DIRECTORY;
	if (inode->IsDirectory())
		return B_NOT_ALLOWED;
	status_t status = check_name(name);
	if (status != B_OK)
		return status == B_NOT_ALLOWED ? B_FILE_EXISTS : status;

	Transaction transaction(volume);
	status = directory->CheckPermissions(W_OK);
	if (status != B_OK)
		return status;
	if (directory->LinkCount() == 0 || inode->LinkCount() == 0)
		return B_ENTRY_NOT_FOUND;
	if (inode->IsProtected())
		return B_NOT_ALLOWED;
	ino_t id;
	status = directory->Lookup(name, &id);
	if (status != B_ENTRY_NOT_FOUND)
		return status == B_OK ? B_FILE_EXISTS : status;

	status = transaction.Start(kNodesForEntry, kBlocksForEntry);
	if (status != B_OK)
		return status;
	status = directory->AddEntry(name, inode->ID(), inode->Mode());
	if (status == B_FILE_TOO_LARGE)
		return transaction.Cancel(status);
	if (status == B_OK) {
		inode->ChangeLinkCount(1);
		inode->Touch(false);
		status = inode->WriteBack();
	}
	if (status != B_OK)
		return status;
	transaction.Done();

	entry_cache_add(volume->ID(), directory->ID(), name, inode->ID());
	notify_entry_created(volume->ID(), directory->ID(), name, inode->ID());
	return B_OK;
}


static status_t
f2fs_unlink(fs_volume* _volume, fs_vnode* _directory, const char* name)
{
	return remove_entry(_volume, _directory, name, false);
}


/*!	Whether \a directory is \a parent or somewhere below it. */
static status_t
check_not_below(Volume* volume, ino_t directory, ino_t parent)
{
	// On a damaged volume this can go in a circle. It then comes back to
	// \c seen, which moves on after 1, 2, 4, ... steps.
	ino_t seen = directory;
	for (uint32 step = 1; ; step++) {
		if (directory == parent)
			return B_BAD_VALUE;
		if (directory == volume->RootID())
			return B_OK;

		Inode inode(volume, directory);
		status_t status = inode.Init();
		if (status == B_OK && !inode.IsDirectory())
			status = B_BAD_DATA;
		if (status == B_OK)
			status = inode.Lookup("..", &directory);
		if (status != B_OK)
			return status;
		if (directory == seen)
			return B_BAD_DATA;
		if ((step & (step - 1)) == 0)
			seen = directory;
	}
}


static status_t
f2fs_rename(fs_volume* _volume, fs_vnode* _oldDirectory, const char* oldName,
	fs_vnode* _newDirectory, const char* newName)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* oldDirectory = (Inode*)_oldDirectory->private_node;
	Inode* newDirectory = (Inode*)_newDirectory->private_node;
	const bool move = oldDirectory != newDirectory;

	if (!oldDirectory->IsDirectory() || !newDirectory->IsDirectory())
		return B_NOT_A_DIRECTORY;
	status_t status = check_name(oldName);
	if (status == B_OK)
		status = check_name(newName);
	if (status != B_OK)
		return status;

	EntryGetter entry(volume);
	EntryGetter replaced(volume);
	while (true) {
		status = entry.SetTo(oldDirectory, oldName);
		if (status != B_OK)
			return status;
		status = replaced.SetTo(newDirectory, newName);
		if (status != B_OK && status != B_ENTRY_NOT_FOUND)
			return status;
		Inode* inode = entry.Get();
		Inode* target = replaced.Get();

		Transaction transaction(volume);
		if (!entry.IsCurrent(oldDirectory, oldName)
			|| !replaced.IsCurrent(newDirectory, newName))
			continue;

		status = oldDirectory->CheckPermissions(W_OK);
		if (status == B_OK)
			status = newDirectory->CheckPermissions(W_OK);
		if (status == B_OK && move && inode->IsDirectory()) {
			// its entry ".." changes
			status = inode->CheckWritable();
		}
		if (status != B_OK)
			return status;
		if (newDirectory->LinkCount() == 0)
			return B_ENTRY_NOT_FOUND;
		if (target == inode)
			return B_OK;
		if (inode->IsProtected() || (target != NULL && target->IsProtected()))
			return B_NOT_ALLOWED;
		if (move && inode->IsDirectory()) {
			status = check_not_below(volume, newDirectory->ID(), inode->ID());
			if (status != B_OK)
				return status;
		}
		if (target != NULL) {
			if (target->IsDirectory() != inode->IsDirectory()) {
				return target->IsDirectory()
					? B_IS_A_DIRECTORY : B_NOT_A_DIRECTORY;
			}
			if (target->LinkCount() == 0)
				return B_BAD_DATA;
			if (target->IsDirectory()) {
				status = target->IsEmpty();
				if (status != B_OK)
					return status;
			}
		}

		status = transaction.Start(kNodesForEntry, kBlocksForEntry);
		if (status != B_OK)
			return status;

		if (target != NULL) {
			status = prepare_unlink(volume, target);
			if (status != B_OK)
				return transaction.Cancel(status);
			status = newDirectory->ReplaceEntry(newName, inode->ID(),
				inode->Mode());
		} else {
			status = newDirectory->AddEntry(newName, inode->ID(),
				inode->Mode());
			if (status == B_FILE_TOO_LARGE)
				return transaction.Cancel(status);
		}
		if (status == B_OK)
			status = oldDirectory->RemoveEntry(oldName);
		if (status == B_OK && inode->IsDirectory()) {
			// each directory has a link for the ".." of the ones in it
			oldDirectory->ChangeLinkCount(-1);
			if (target == NULL)
				newDirectory->ChangeLinkCount(1);
			status = oldDirectory->WriteBack();
			if (status == B_OK && move) {
				status = newDirectory->WriteBack();
				if (status == B_OK) {
					status = inode->ReplaceEntry("..", newDirectory->ID(),
						newDirectory->Mode());
				}
			}
		}
		if (status == B_OK && target != NULL)
			status = unlink_inode(target);
		if (status == B_OK)
			status = inode->SetName(newDirectory->ID(), newName);
		if (status != B_OK)
			return status;
		transaction.Done();

		entry_cache_remove(volume->ID(), oldDirectory->ID(), oldName);
		entry_cache_add(volume->ID(), newDirectory->ID(), newName,
			inode->ID());
		if (target != NULL && target->IsDirectory())
			entry_cache_remove(volume->ID(), target->ID(), "..");
		if (move && inode->IsDirectory()) {
			entry_cache_add(volume->ID(), inode->ID(), "..",
				newDirectory->ID());
		}
		if (target != NULL) {
			notify_entry_removed(volume->ID(), newDirectory->ID(), newName,
				target->ID());
		}
		notify_entry_moved(volume->ID(), oldDirectory->ID(), oldName,
			newDirectory->ID(), newName, inode->ID());
		return B_OK;
	}
}


//	#pragma mark - Files


static status_t
f2fs_open(fs_volume* _volume, fs_vnode* _node, int openMode, void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;

	if (inode->IsDirectory() && (openMode & O_RWMASK) != O_RDONLY)
		return B_IS_A_DIRECTORY;

	int accessMode = open_mode_to_access(openMode);
	if ((openMode & O_TRUNC) != 0)
		accessMode |= W_OK;
	status_t status = inode->CheckPermissions(accessMode);
	if (status != B_OK)
		return status;
	if (inode->IsEncrypted() && inode->IsFile())
		return B_NOT_ALLOWED;
	if (inode->IsCompressed())
		return B_NOT_SUPPORTED;

	int* cookie = new(std::nothrow) int(openMode);
	if (cookie == NULL)
		return B_NO_MEMORY;

	if ((openMode & O_TRUNC) != 0 && inode->IsFile()) {
		status = inode->SetSize(0);
		if (status != B_OK) {
			delete cookie;
			return status;
		}
	}

	*_cookie = cookie;
	return B_OK;
}


static status_t
f2fs_create(fs_volume* _volume, fs_vnode* _directory, const char* name,
	int openMode, int mode, void** _cookie, ino_t* _id)
{
	int* cookie = new(std::nothrow) int(openMode);
	if (cookie == NULL)
		return B_NO_MEMORY;

	status_t status = create_inode((Volume*)_volume->private_volume,
		(Inode*)_directory->private_node, name, S_IFREG | (mode & S_IUMSK),
		NULL, _id);
	if (status != B_OK) {
		delete cookie;
		return status;
	}

	*_cookie = cookie;
	return B_OK;
}


static status_t
f2fs_close(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
f2fs_free_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (int*)_cookie;
	return B_OK;
}


static status_t
f2fs_read(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	void* buffer, size_t* _length)
{
	Inode* inode = (Inode*)_node->private_node;

	if (!inode->IsFile()) {
		*_length = 0;
		return inode->IsDirectory() ? B_IS_A_DIRECTORY : B_BAD_VALUE;
	}
	return file_cache_read(inode->FileCache(), _cookie, pos, buffer, _length);
}


static status_t
f2fs_write(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	const void* buffer, size_t* _length)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;

	if (!inode->IsFile()) {
		*_length = 0;
		return inode->IsDirectory() ? B_IS_A_DIRECTORY : B_BAD_VALUE;
	}

	const off_t oldSize = inode->Size();
	const int openMode = *(int*)_cookie;
	status_t status = inode->Write(_cookie, pos, buffer, _length,
		(openMode & O_APPEND) != 0);
	if (status == B_OK && inode->Size() != oldSize) {
		notify_stat_changed(volume->ID(), -1, inode->ID(),
			B_STAT_SIZE | B_STAT_MODIFICATION_TIME | B_STAT_INTERIM_UPDATE);
	}
	return status;
}


//	#pragma mark - Directories


static status_t
f2fs_create_dir(fs_volume* _volume, fs_vnode* _directory, const char* name,
	int mode)
{
	ino_t id;
	status_t status = create_inode((Volume*)_volume->private_volume,
		(Inode*)_directory->private_node, name, S_IFDIR | (mode & S_IUMSK),
		NULL, &id);
	if (status == B_OK)
		put_vnode(_volume, id);
	return status;
}


static status_t
f2fs_remove_dir(fs_volume* _volume, fs_vnode* _directory, const char* name)
{
	return remove_entry(_volume, _directory, name, true);
}


static status_t
f2fs_open_dir(fs_volume* _volume, fs_vnode* _node, void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;

	if (!inode->IsDirectory())
		return B_NOT_A_DIRECTORY;
	status_t status = inode->CheckPermissions(R_OK);
	if (status != B_OK)
		return status;
	if (inode->IsEncrypted())
		return B_NOT_ALLOWED;

	uint32* position = new(std::nothrow) uint32(0);
	if (position == NULL)
		return B_NO_MEMORY;
	*_cookie = position;
	return B_OK;
}


static status_t
f2fs_free_dir_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (uint32*)_cookie;
	return B_OK;
}


static status_t
f2fs_read_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	struct dirent* dirent, size_t bufferSize, uint32* _num)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	uint32* position = (uint32*)_cookie;

	ReadLocker locker(volume->Lock());
	const uint32 maxCount = *_num;
	uint32 count = 0;

	while (count < maxCount && dirent != NULL
		&& bufferSize > sizeof(struct dirent)) {
		size_t length = bufferSize - offsetof(struct dirent, d_name);
		ino_t id;
		status_t status = inode->GetNextEntry(*position, dirent->d_name,
			&length, &id);
		if (status == B_ENTRY_NOT_FOUND)
			break;
		if (status == B_BUFFER_OVERFLOW && count > 0)
			break;
		if (status != B_OK)
			return status;

		dirent->d_dev = volume->ID();
		dirent->d_ino = id;
		dirent = next_dirent(dirent, length, bufferSize);
		count++;
	}

	*_num = count;
	return B_OK;
}


static status_t
f2fs_rewind_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	*(uint32*)_cookie = 0;
	return B_OK;
}


//	#pragma mark - Attributes


static status_t
f2fs_open_attr_dir(fs_volume* _volume, fs_vnode* _node, void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;
	status_t status = inode->CheckPermissions(R_OK);
	if (status != B_OK)
		return status;

	*_cookie = new(std::nothrow) attr_dir_cookie;
	return *_cookie != NULL ? B_OK : B_NO_MEMORY;
}


static status_t
f2fs_free_attr_dir_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (attr_dir_cookie*)_cookie;
	return B_OK;
}


static status_t
f2fs_rewind_attr_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	attr_dir_cookie* cookie = (attr_dir_cookie*)_cookie;
	WriteLocker locker(((Volume*)_volume->private_volume)->Lock());
	free(cookie->names);
	cookie->names = NULL;
	return B_OK;
}


static status_t
read_attribute_names(Inode* inode, attr_dir_cookie* cookie)
{
	Attributes attributes(inode);
	status_t status = attributes.Load();
	if (status != B_OK)
		return status;

	// first count the bytes, then copy
	char* names = NULL;
	size_t size = 0;
	while (true) {
		Attribute attribute;
		uint32 position = 0;
		size = 0;
		while ((status = attributes.GetNext(position, attribute)) == B_OK) {
			const size_t length = strlen(attribute.name) + 1;
			if (names != NULL)
				memcpy(names + size, attribute.name, length);
			size += length;
		}
		if (status != B_ENTRY_NOT_FOUND) {
			free(names);
			return status;
		}
		if (names != NULL)
			break;
		names = (char*)malloc(size + 1);
		if (names == NULL)
			return B_NO_MEMORY;
	}

	cookie->names = names;
	cookie->size = size;
	cookie->position = 0;
	return B_OK;
}


static status_t
f2fs_read_attr_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	struct dirent* dirent, size_t bufferSize, uint32* _num)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;

	attr_dir_cookie* cookie = (attr_dir_cookie*)_cookie;

	WriteLocker locker(volume->Lock());
	if (cookie->names == NULL) {
		status_t status = read_attribute_names(inode, cookie);
		if (status != B_OK)
			return status;
	}
	if (cookie->position == cookie->size) {
		*_num = 0;
		return B_OK;
	}

	const char* name = cookie->names + cookie->position;
	const size_t length = strlen(name);
	if (offsetof(struct dirent, d_name) + length + 1 > bufferSize)
		return B_BUFFER_OVERFLOW;
	dirent->d_dev = volume->ID();
	dirent->d_ino = inode->ID();
	memcpy(dirent->d_name, name, length + 1);
	next_dirent(dirent, length, bufferSize);

	cookie->position += length + 1;
	*_num = 1;
	return B_OK;
}


static status_t
f2fs_open_attr(fs_volume* _volume, fs_vnode* _node, const char* name,
	int openMode, void** _cookie)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;

	status_t status = inode->CheckPermissions(open_mode_to_access(openMode));
	if (status != B_OK)
		return status;

	Attribute attribute;
	{
		ReadLocker locker(volume->Lock());
		Attributes attributes(inode);
		status = attributes.Load();
		if (status == B_OK)
			status = attributes.Find(name, attribute);
		if (status != B_OK)
			return status;
	}

	attr_cookie* cookie = new(std::nothrow) attr_cookie;
	if (cookie == NULL)
		return B_NO_MEMORY;
	strlcpy(cookie->name, attribute.name, sizeof(cookie->name));
	cookie->type = attribute.type;
	*_cookie = cookie;
	return B_OK;
}


/*!	Changes the attribute \a name: writes \a buffer, which must be in kernel
	memory, at \a pos.
*/
static status_t
write_attribute(Volume* volume, Inode* inode, const char* name, uint32 type,
	bool truncate, off_t pos, const void* buffer, size_t length)
{
	if (pos < 0)
		return B_BAD_VALUE;
	if (pos > 65535 || length > 65535 - (size_t)pos)
		return B_DEVICE_FULL;

	Transaction transaction(volume);
	Attributes attributes(inode);
	status_t status = attributes.Load();
	if (status != B_OK)
		return status;

	Attribute old;
	old.data = NULL;
	status = attributes.Find(name, old);
	const bool created = status == B_ENTRY_NOT_FOUND;
	if (status != B_OK && !created)
		return status;
	const size_t oldSize = created || truncate ? 0 : old.size;

	const size_t size = max_c(oldSize, (size_t)pos + length);
	uint8* value = (uint8*)calloc(1, size + 1);
	if (value == NULL)
		return B_NO_MEMORY;
	MemoryDeleter deleter(value);
	memcpy(value, old.data, oldSize);
	memcpy(value + pos, buffer, length);

	status = attributes.Set(name, type, value, size);
	if (status != B_OK)
		return status;
	status = transaction.Start(3);
	if (status == B_OK)
		status = attributes.Store();
	if (status != B_OK)
		return status;
	transaction.Done();

	notify_attribute_changed(volume->ID(), -1, inode->ID(), name,
		created ? B_ATTR_CREATED : B_ATTR_CHANGED);
	return B_OK;
}


static status_t
f2fs_create_attr(fs_volume* _volume, fs_vnode* _node, const char* name,
	uint32 type, int openMode, void** _cookie)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;

	status_t status = inode->CheckPermissions(W_OK);
	if (status != B_OK)
		return status;

	status = f2fs_open_attr(_volume, _node, name, openMode, _cookie);
	const bool exists = status == B_OK;
	if (!exists && status != B_ENTRY_NOT_FOUND)
		return status;
	if (exists && (openMode & O_EXCL) != 0) {
		delete (attr_cookie*)*_cookie;
		return B_FILE_EXISTS;
	}

	attr_cookie* cookie = exists ? (attr_cookie*)*_cookie
		: new(std::nothrow) attr_cookie;
	if (cookie == NULL)
		return B_NO_MEMORY;
	if (strlcpy(cookie->name, name, sizeof(cookie->name))
			>= sizeof(cookie->name)) {
		delete cookie;
		return B_NAME_TOO_LONG;
	}

	if (!exists || (openMode & O_TRUNC) != 0 || cookie->type != type) {
		cookie->type = type;
		status = write_attribute(volume, inode, name, type,
			(openMode & O_TRUNC) != 0, 0, NULL, 0);
		if (status != B_OK) {
			delete cookie;
			return status;
		}
	}

	*_cookie = cookie;
	return B_OK;
}


static status_t
f2fs_free_attr_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (attr_cookie*)_cookie;
	return B_OK;
}


static status_t
f2fs_read_attr(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	void* buffer, size_t* _length)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	attr_cookie* cookie = (attr_cookie*)_cookie;

	if (pos < 0)
		return B_BAD_VALUE;

	ReadLocker locker(volume->Lock());
	Attributes attributes(inode);
	Attribute attribute;
	status_t status = attributes.Load();
	if (status == B_OK)
		status = attributes.Find(cookie->name, attribute);
	locker.Unlock();
	if (status != B_OK)
		return status;

	if (pos >= (off_t)attribute.size) {
		*_length = 0;
		return B_OK;
	}
	*_length = min_c(*_length, attribute.size - (size_t)pos);
	return user_memcpy(buffer, attribute.data + pos, *_length);
}


static status_t
f2fs_write_attr(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	const void* buffer, size_t* _length)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	attr_cookie* cookie = (attr_cookie*)_cookie;

	if (*_length > F2FS_BLOCK_SIZE + 1024)
		return B_DEVICE_FULL;
	void* copy = malloc(*_length + 1);
	if (copy == NULL)
		return B_NO_MEMORY;
	MemoryDeleter deleter(copy);
	status_t status = user_memcpy(copy, buffer, *_length);
	if (status != B_OK)
		return status;
	return write_attribute(volume, inode, cookie->name, cookie->type, false,
		pos, copy, *_length);
}


static status_t
f2fs_read_attr_stat(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	struct stat* stat)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;
	attr_cookie* cookie = (attr_cookie*)_cookie;

	ReadLocker locker(volume->Lock());
	Attributes attributes(inode);
	Attribute attribute;
	status_t status = attributes.Load();
	if (status == B_OK)
		status = attributes.Find(cookie->name, attribute);
	if (status != B_OK)
		return status;

	stat->st_type = attribute.type;
	stat->st_size = attribute.size;
	return B_OK;
}


static status_t
f2fs_remove_attr(fs_volume* _volume, fs_vnode* _node, const char* name)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* inode = (Inode*)_node->private_node;

	status_t status = inode->CheckPermissions(W_OK);
	if (status != B_OK)
		return status;

	Transaction transaction(volume);
	Attributes attributes(inode);
	status = attributes.Load();
	if (status == B_OK)
		status = attributes.Remove(name);
	if (status == B_OK)
		status = transaction.Start(3, 0, true);
	if (status == B_OK)
		status = attributes.Store();
	if (status != B_OK)
		return status;
	transaction.Done();

	notify_attribute_changed(volume->ID(), -1, inode->ID(), name,
		B_ATTR_REMOVED);
	return B_OK;
}


//	#pragma mark -


fs_volume_ops gF2FSVolumeOps = {
	&f2fs_unmount,
	&f2fs_read_fs_info,
	NULL,	// write_fs_info()
	&f2fs_sync,
	&f2fs_get_vnode,
};


fs_vnode_ops gF2FSVnodeOps = {
	// vnode operations
	&f2fs_lookup,
	NULL,	// get_vnode_name()
	&f2fs_put_vnode,
	&f2fs_remove_vnode,

	// VM file access
	&f2fs_can_page,
	&f2fs_read_pages,
	&f2fs_write_pages,

#ifndef FS_SHELL
	&f2fs_io,
#else
	NULL,
#endif
	NULL,	// cancel_io()

	NULL,	// get_file_map()

	NULL,	// ioctl()
	&f2fs_set_flags,
	NULL,	// select()
	NULL,	// deselect()
	&f2fs_fsync,

	&f2fs_read_link,
	&f2fs_create_symlink,

	&f2fs_link,
	&f2fs_unlink,
	&f2fs_rename,

	&f2fs_access,
	&f2fs_read_stat,
	&f2fs_write_stat,
	NULL,	// preallocate()

	// file operations
	&f2fs_create,
	&f2fs_open,
	&f2fs_close,
	&f2fs_free_cookie,
	&f2fs_read,
	&f2fs_write,

	// directory operations
	&f2fs_create_dir,
	&f2fs_remove_dir,
	&f2fs_open_dir,
	&f2fs_close,
	&f2fs_free_dir_cookie,
	&f2fs_read_dir,
	&f2fs_rewind_dir,

	// attribute directory operations
	&f2fs_open_attr_dir,
	&f2fs_close,
	&f2fs_free_attr_dir_cookie,
	&f2fs_read_attr_dir,
	&f2fs_rewind_attr_dir,

	// attribute operations
	&f2fs_create_attr,
	&f2fs_open_attr,
	&f2fs_close,
	&f2fs_free_attr_cookie,
	&f2fs_read_attr,
	&f2fs_write_attr,
	&f2fs_read_attr_stat,
	NULL,	// write_attr_stat()
	NULL,	// rename_attr()
	&f2fs_remove_attr,
};


static status_t
f2fs_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		case B_MODULE_UNINIT:
			return B_OK;
		default:
			return B_ERROR;
	}
}


static file_system_module_info sF2FSFileSystem = {
	{
		"file_systems/f2fs" B_CURRENT_FS_API_VERSION,
		0,
		f2fs_std_ops,
	},

	"f2fs",							// short_name
	"F2FS File System",				// pretty_name
	// DDM flags
	B_DISK_SYSTEM_SUPPORTS_WRITING,

	// scanning
	f2fs_identify_partition,
	f2fs_scan_partition,
	f2fs_free_identify_partition_cookie,
	NULL,	// free_partition_content_cookie()

	&f2fs_mount,
};


module_info* modules[] = {
	(module_info*)&sF2FSFileSystem,
	NULL,
};
