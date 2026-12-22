/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


//!	Read-only EROFS file system, for images without compression.


#include <dirent.h>
#include <new>
#include <string.h>

#include <fs_cache.h>
#include <fs_info.h>
#include <fs_interface.h>
#include <KernelExport.h>

#include <AutoDeleter.h>
#include <file_systems/fs_ops_support.h>

#include "DirectoryIterator.h"
#include "Inode.h"
#include "Volume.h"


#define ERROR(x...) dprintf("erofs: " x)


extern fs_volume_ops gErofsVolumeOps;
extern fs_vnode_ops gErofsVnodeOps;


//	#pragma mark - Scanning


static float
erofs_identify_partition(int fd, partition_data* partition, void** _cookie)
{
	erofs_super_block* superBlock = new(std::nothrow) erofs_super_block;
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
erofs_scan_partition(int fd, partition_data* partition, void* _cookie)
{
	erofs_super_block* superBlock = (erofs_super_block*)_cookie;

	partition->status = B_PARTITION_VALID;
	partition->flags |= B_PARTITION_FILE_SYSTEM | B_PARTITION_READ_ONLY;
	partition->content_size = (off_t)superBlock->blocks
		<< superBlock->block_bits;
	partition->block_size = 1 << superBlock->block_bits;
	char name[B_FILE_NAME_LENGTH];
	Volume::GetName(*superBlock, name, sizeof(name));
	partition->content_name = strdup(name);

	return partition->content_name != NULL ? B_OK : B_NO_MEMORY;
}


static void
erofs_free_identify_partition_cookie(partition_data* partition,
	void* _cookie)
{
	delete (erofs_super_block*)_cookie;
}


//	#pragma mark - Volume


static status_t
erofs_mount(fs_volume* _volume, const char* device, uint32 flags,
	const char* args, ino_t* _rootID)
{
	Volume* volume = new(std::nothrow) Volume(_volume);
	if (volume == NULL)
		return B_NO_MEMORY;
	ObjectDeleter<Volume> volumeDeleter(volume);

	status_t status = volume->Mount(device);
	if (status != B_OK)
		return status;

	_volume->private_volume = volume;
	_volume->ops = &gErofsVolumeOps;

	// The VFS expects the file system to hold a reference to its root node
	// until unmount() (fs_mount() panics otherwise).
	void* root;
	status = get_vnode(_volume, volume->RootID(), &root);
	if (status != B_OK) {
		ERROR("could not read the root directory\n");
		return status;
	}

	*_rootID = volume->RootID();
	volumeDeleter.Detach();
	return B_OK;
}


static status_t
erofs_unmount(fs_volume* _volume)
{
	Volume* volume = (Volume*)_volume->private_volume;
	put_vnode(_volume, volume->RootID());
	delete volume;
	return B_OK;
}


static status_t
erofs_read_fs_info(fs_volume* _volume, struct fs_info* info)
{
	Volume* volume = (Volume*)_volume->private_volume;

	info->flags = B_FS_IS_PERSISTENT | B_FS_IS_READONLY;
	info->block_size = volume->BlockSize();
	info->io_size = volume->BlockSize();
	info->total_blocks = volume->SuperBlock().blocks;
	info->free_blocks = 0;
	info->total_nodes = volume->SuperBlock().inode_count;
	info->free_nodes = 0;
	Volume::GetName(volume->SuperBlock(), info->volume_name,
		sizeof(info->volume_name));
	strlcpy(info->fsh_name, "erofs", sizeof(info->fsh_name));

	return B_OK;
}


static status_t
erofs_get_vnode(fs_volume* _volume, ino_t id, fs_vnode* _node, int* _type,
	uint32* _flags, bool reenter)
{
	Volume* volume = (Volume*)_volume->private_volume;

	Inode* inode = new(std::nothrow) Inode(volume, id);
	if (inode == NULL)
		return B_NO_MEMORY;

	status_t status = inode->Init();
	// the VFS does not check this when it mounts the volume
	if (status == B_OK && id == volume->RootID() && !inode->IsDirectory())
		status = B_BAD_DATA;
	if (status != B_OK) {
		ERROR("could not read inode %" B_PRIdINO ": %s\n", id,
			strerror(status));
		delete inode;
		return status;
	}

	_node->private_node = inode;
	_node->ops = &gErofsVnodeOps;
	*_type = inode->Mode();
	*_flags = 0;
	return B_OK;
}


//	#pragma mark - Vnodes


static status_t
erofs_put_vnode(fs_volume* _volume, fs_vnode* _node, bool reenter)
{
	delete (Inode*)_node->private_node;
	return B_OK;
}


static status_t
erofs_lookup(fs_volume* _volume, fs_vnode* _directory, const char* name,
	ino_t* _id)
{
	Volume* volume = (Volume*)_volume->private_volume;
	Inode* directory = (Inode*)_directory->private_node;

	if (!directory->IsDirectory())
		return B_NOT_A_DIRECTORY;

	status_t status = directory->CheckPermissions(X_OK);
	if (status != B_OK)
		return status;

	DirectoryIterator iterator(directory);
	status = iterator.Lookup(name, _id);
	if (status != B_OK) {
		if (status == B_ENTRY_NOT_FOUND)
			entry_cache_add_missing(volume->ID(), directory->ID(), name);
		return status;
	}

	entry_cache_add(volume->ID(), directory->ID(), name, *_id);
	return get_vnode(_volume, *_id, NULL);
}


static bool
erofs_can_page(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return true;
}


static status_t
erofs_read_pages(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	off_t pos, const iovec* vecs, size_t count, size_t* _numBytes)
{
	return ((Inode*)_node->private_node)->ReadPages(pos, vecs, count,
		_numBytes);
}


static status_t
erofs_read_stat(fs_volume* _volume, fs_vnode* _node, struct stat* stat)
{
	((Inode*)_node->private_node)->FillStat(*stat);
	return B_OK;
}


static status_t
erofs_access(fs_volume* _volume, fs_vnode* _node, int accessMode)
{
	return ((Inode*)_node->private_node)->CheckPermissions(accessMode);
}


static status_t
erofs_read_link(fs_volume* _volume, fs_vnode* _node, char* buffer,
	size_t* _bufferSize)
{
	Inode* inode = (Inode*)_node->private_node;
	if (!inode->IsSymLink())
		return B_BAD_VALUE;

	status_t status = inode->ReadCached(0, buffer,
		min_c(*_bufferSize, (size_t)inode->Size()));
	if (status == B_OK)
		*_bufferSize = inode->Size();
	return status;
}


//	#pragma mark - Files


static status_t
erofs_open(fs_volume* _volume, fs_vnode* _node, int openMode,
	void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;

	if ((openMode & O_RWMASK) != O_RDONLY
		|| (openMode & (O_TRUNC | O_CREAT)) != 0)
		return inode->IsDirectory() ? B_IS_A_DIRECTORY : B_READ_ONLY_DEVICE;

	status_t status = inode->CheckPermissions(R_OK);
	if (status != B_OK)
		return status;

	*_cookie = NULL;
	return B_OK;
}


static status_t
erofs_close(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
erofs_free_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
erofs_read(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
	void* buffer, size_t* _length)
{
	Inode* inode = (Inode*)_node->private_node;

	if (!inode->IsFile()) {
		*_length = 0;
		return inode->IsDirectory() ? B_IS_A_DIRECTORY : B_BAD_VALUE;
	}

	return file_cache_read(inode->FileCache(), _cookie, pos, buffer, _length);
}


//	#pragma mark - Directories


static status_t
erofs_open_dir(fs_volume* _volume, fs_vnode* _node, void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;

	if (!inode->IsDirectory())
		return B_NOT_A_DIRECTORY;

	status_t status = inode->CheckPermissions(R_OK);
	if (status != B_OK)
		return status;

	DirectoryIterator* iterator = new(std::nothrow) DirectoryIterator(inode);
	if (iterator == NULL)
		return B_NO_MEMORY;

	*_cookie = iterator;
	return B_OK;
}


static status_t
erofs_close_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
erofs_free_dir_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (DirectoryIterator*)_cookie;
	return B_OK;
}


static status_t
erofs_read_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	struct dirent* dirent, size_t bufferSize, uint32* _num)
{
	DirectoryIterator* iterator = (DirectoryIterator*)_cookie;
	Volume* volume = (Volume*)_volume->private_volume;

	uint32 maxCount = *_num;
	uint32 count = 0;

	while (count < maxCount && dirent != NULL
		&& bufferSize > sizeof(struct dirent)) {
		size_t length = bufferSize - offsetof(struct dirent, d_name);
		ino_t id;
		status_t status = iterator->GetNext(dirent->d_name, &length, &id);
		if (status == B_ENTRY_NOT_FOUND)
			break;
		if (status == B_BUFFER_OVERFLOW) {
			if (count == 0)
				return B_BUFFER_OVERFLOW;
			break;
		}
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
erofs_rewind_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	((DirectoryIterator*)_cookie)->Rewind();
	return B_OK;
}


//	#pragma mark -


fs_volume_ops gErofsVolumeOps = {
	&erofs_unmount,
	&erofs_read_fs_info,
	NULL,	// write_fs_info()
	NULL,	// sync()
	&erofs_get_vnode,
};


fs_vnode_ops gErofsVnodeOps = {
	// vnode operations
	&erofs_lookup,
	NULL,	// get_vnode_name()
	&erofs_put_vnode,
	NULL,	// remove_vnode()

	// VM file access
	&erofs_can_page,
	&erofs_read_pages,
	NULL,	// write_pages()

	NULL,	// io()
	NULL,	// cancel_io()

	NULL,	// get_file_map()

	NULL,	// ioctl()
	NULL,	// set_flags()
	NULL,	// select()
	NULL,	// deselect()
	NULL,	// fsync()

	&erofs_read_link,
	NULL,	// create_symlink()

	NULL,	// link()
	NULL,	// unlink()
	NULL,	// rename()

	&erofs_access,
	&erofs_read_stat,
	NULL,	// write_stat()
	NULL,	// preallocate()

	// file operations
	NULL,	// create()
	&erofs_open,
	&erofs_close,
	&erofs_free_cookie,
	&erofs_read,
	NULL,	// write()

	// directory operations
	NULL,	// create_dir()
	NULL,	// remove_dir()
	&erofs_open_dir,
	&erofs_close_dir,
	&erofs_free_dir_cookie,
	&erofs_read_dir,
	&erofs_rewind_dir,
};


static status_t
erofs_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		case B_MODULE_UNINIT:
			return B_OK;
		default:
			return B_ERROR;
	}
}


static file_system_module_info sErofsFileSystem = {
	{
		"file_systems/erofs" B_CURRENT_FS_API_VERSION,
		0,
		erofs_std_ops,
	},

	"erofs",						// short_name
	"EROFS File System",			// pretty_name
	0,								// DDM flags

	// scanning
	erofs_identify_partition,
	erofs_scan_partition,
	erofs_free_identify_partition_cookie,
	NULL,	// free_partition_content_cookie()

	&erofs_mount,
};


module_info* modules[] = {
	(module_info*)&sErofsFileSystem,
	NULL,
};
