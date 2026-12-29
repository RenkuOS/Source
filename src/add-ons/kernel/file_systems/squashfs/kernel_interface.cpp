/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


//!	Read-only SquashFS 4.0 file system, with extended attributes.


#include <dirent.h>
#include <new>
#include <stdlib.h>
#include <string.h>

#include <fs_cache.h>
#include <fs_info.h>
#include <fs_interface.h>
#include <kernel.h>
#include <KernelExport.h>

#include <AutoDeleter.h>
#include <KDiskDevice.h>
#include <KDiskDeviceManager.h>
#include <KDiskDeviceUtils.h>
#include <KFileDiskDevice.h>
#include <file_systems/fs_ops_support.h>

#include "Attribute.h"
#include "DirectoryIterator.h"
#include "Inode.h"
#include "Volume.h"

extern "C" {
#include "xz/xz.h"
}


#define ERROR(x...) dprintf("squashfs: " x)


extern fs_volume_ops gSquashfsVolumeOps;
extern fs_vnode_ops gSquashfsVnodeOps;


//	#pragma mark - Scanning


/*!	SquashFS has no volume label. An image file registered as a disk device
	(by diskimage, mountvolume or mount) is named after the file, without
	its extension; anything else is called "SquashFS".
*/
static void
get_volume_name(partition_id id, char* name, size_t size)
{
	strlcpy(name, "SquashFS", size);

	KDiskDeviceManager* manager = KDiskDeviceManager::Default();
	ManagerLocker locker(manager);
	KPartition* partition = manager->FindPartition(id);
	if (partition == NULL || !partition->IsDevice())
		return;

	KFileDiskDevice* device = dynamic_cast<KFileDiskDevice*>(partition->Device());
	if (device == NULL)
		return;

	const char* path = device->FilePath();
	if (path == NULL)
		return;
	const char* fileName = strrchr(path, '/');
	fileName = fileName != NULL ? fileName + 1 : path;

	char buffer[B_FILE_NAME_LENGTH];
	strlcpy(buffer, fileName, sizeof(buffer));
	char* extension = strrchr(buffer, '.');
	if (extension != NULL && extension != buffer)
		*extension = '\0';
	if (buffer[0] != '\0')
		strlcpy(name, buffer, size);
}


static float
squashfs_identify_partition(int fd, partition_data* partition, void** _cookie)
{
	squashfs_super_block* superBlock = new(std::nothrow) squashfs_super_block;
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
squashfs_scan_partition(int fd, partition_data* partition, void* _cookie)
{
	squashfs_super_block* superBlock = (squashfs_super_block*)_cookie;

	partition->status = B_PARTITION_VALID;
	partition->flags |= B_PARTITION_FILE_SYSTEM | B_PARTITION_READ_ONLY;
	partition->content_size = superBlock->bytes_used;
	partition->block_size = superBlock->block_size;
	char name[B_FILE_NAME_LENGTH];
	get_volume_name(partition->id, name, sizeof(name));
	partition->content_name = strdup(name);

	return partition->content_name != NULL ? B_OK : B_NO_MEMORY;
}


static void
squashfs_free_identify_partition_cookie(partition_data* partition,
	void* _cookie)
{
	delete (squashfs_super_block*)_cookie;
}


//	#pragma mark - Volume


static status_t
squashfs_mount(fs_volume* _volume, const char* device, uint32 flags,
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
	_volume->ops = &gSquashfsVolumeOps;
	get_volume_name(_volume->partition, volume->Name(), B_FILE_NAME_LENGTH);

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
squashfs_unmount(fs_volume* _volume)
{
	Volume* volume = (Volume*)_volume->private_volume;
	put_vnode(_volume, volume->RootID());
	delete volume;
	return B_OK;
}


static status_t
squashfs_read_fs_info(fs_volume* _volume, struct fs_info* info)
{
	Volume* volume = (Volume*)_volume->private_volume;

	info->flags = B_FS_IS_PERSISTENT | B_FS_IS_READONLY;
	info->block_size = volume->BlockSize();
	info->io_size = volume->BlockSize();
	info->total_blocks = (volume->SuperBlock().bytes_used
		+ volume->BlockSize() - 1) / volume->BlockSize();
	info->free_blocks = 0;
	info->total_nodes = volume->SuperBlock().inode_count;
	info->free_nodes = 0;
	strlcpy(info->volume_name, volume->Name(), sizeof(info->volume_name));
	strlcpy(info->fsh_name, "squashfs", sizeof(info->fsh_name));

	return B_OK;
}


static status_t
squashfs_get_vnode(fs_volume* _volume, ino_t id, fs_vnode* _node, int* _type,
	uint32* _flags, bool reenter)
{
	Volume* volume = (Volume*)_volume->private_volume;

	Inode* inode = new(std::nothrow) Inode(volume, id);
	if (inode == NULL)
		return B_NO_MEMORY;

	status_t status = inode->Init();
	if (status != B_OK) {
		ERROR("could not read inode %" B_PRIdINO ": %s\n", id,
			strerror(status));
		delete inode;
		return status;
	}

	_node->private_node = inode;
	_node->ops = &gSquashfsVnodeOps;
	*_type = inode->Mode();
	*_flags = 0;
	return B_OK;
}


//	#pragma mark - Vnodes


static status_t
squashfs_put_vnode(fs_volume* _volume, fs_vnode* _node, bool reenter)
{
	delete (Inode*)_node->private_node;
	return B_OK;
}


static status_t
squashfs_lookup(fs_volume* _volume, fs_vnode* _directory, const char* name,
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
		// ".." is only missing while the parent is unknown (no export
		// table, directory opened by node_ref); it may be found later
		if (status == B_ENTRY_NOT_FOUND && strcmp(name, "..") != 0)
			entry_cache_add_missing(volume->ID(), directory->ID(), name);
		return status;
	}

	entry_cache_add(volume->ID(), directory->ID(), name, *_id);
	return get_vnode(_volume, *_id, NULL);
}


static bool
squashfs_can_page(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return true;
}


/*!	When memory is low, the file cache passes on the buffer of the caller, which
	may be in userland. Such a buffer is written to while the volume is not
	locked, as accessing it can cause a page fault that needs this volume.
*/
static status_t
squashfs_read_pages(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	off_t pos, const iovec* vecs, size_t count, size_t* _numBytes)
{
	Inode* inode = (Inode*)_node->private_node;

	size_t bounceSize = 64 * 1024;
	uint8* bounceBuffer = NULL;
	MemoryDeleter bounceDeleter;

	size_t bytesLeft = *_numBytes;
	*_numBytes = 0;

	for (size_t i = 0; i < count && bytesLeft > 0; i++) {
		uint8* buffer = (uint8*)vecs[i].iov_base;
		size_t vecLeft = min_c(vecs[i].iov_len, bytesLeft);
		const bool isUser = IS_USER_ADDRESS(buffer);

		if (isUser && bounceBuffer == NULL) {
			bounceBuffer = (uint8*)malloc(bounceSize);
			if (bounceBuffer == NULL) {
				bounceSize = B_PAGE_SIZE;
				bounceBuffer = (uint8*)malloc(bounceSize);
				if (bounceBuffer == NULL)
					return B_NO_MEMORY;
			}
			bounceDeleter.SetTo(bounceBuffer);
		}

		while (vecLeft > 0) {
			const size_t length = isUser ? min_c(vecLeft, bounceSize) : vecLeft;
			size_t bytes = length;
			status_t status = inode->ReadAt(pos, isUser ? bounceBuffer : buffer,
				&bytes);
			if (status != B_OK)
				return status;
			if (isUser && user_memcpy(buffer, bounceBuffer, bytes) != B_OK)
				return B_BAD_ADDRESS;

			*_numBytes += bytes;
			if (bytes < length)
				return B_OK;

			pos += bytes;
			buffer += bytes;
			bytesLeft -= bytes;
			vecLeft -= bytes;
		}
	}

	return B_OK;
}


static status_t
squashfs_read_stat(fs_volume* _volume, fs_vnode* _node, struct stat* stat)
{
	((Inode*)_node->private_node)->FillStat(*stat);
	return B_OK;
}


static status_t
squashfs_access(fs_volume* _volume, fs_vnode* _node, int accessMode)
{
	return ((Inode*)_node->private_node)->CheckPermissions(accessMode);
}


static status_t
squashfs_read_link(fs_volume* _volume, fs_vnode* _node, char* buffer,
	size_t* _bufferSize)
{
	return ((Inode*)_node->private_node)->ReadLink(buffer, _bufferSize);
}


//	#pragma mark - Files


static status_t
squashfs_open(fs_volume* _volume, fs_vnode* _node, int openMode,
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
squashfs_close(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
squashfs_free_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
squashfs_read(fs_volume* _volume, fs_vnode* _node, void* _cookie, off_t pos,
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
squashfs_open_dir(fs_volume* _volume, fs_vnode* _node, void** _cookie)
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
squashfs_close_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
squashfs_free_dir_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (DirectoryIterator*)_cookie;
	return B_OK;
}


static status_t
squashfs_read_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie,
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
squashfs_rewind_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return ((DirectoryIterator*)_cookie)->Rewind();
}


//	#pragma mark - Attributes


static status_t
squashfs_open_attr_dir(fs_volume* _volume, fs_vnode* _node, void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;
	status_t status = inode->CheckPermissions(R_OK);
	if (status != B_OK)
		return status;

	AttributeIterator* iterator
		= new(std::nothrow) AttributeIterator(inode);
	if (iterator == NULL)
		return B_NO_MEMORY;

	*_cookie = iterator;
	return B_OK;
}


static status_t
squashfs_close_attr_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
squashfs_free_attr_dir_cookie(fs_volume* _volume, fs_vnode* _node,
	void* _cookie)
{
	delete (AttributeIterator*)_cookie;
	return B_OK;
}


static status_t
squashfs_read_attr_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	struct dirent* dirent, size_t bufferSize, uint32* _num)
{
	AttributeIterator* iterator = (AttributeIterator*)_cookie;

	AttributeIterator previous = *iterator;
	Attribute attribute;
	status_t status = iterator->GetNext(attribute);
	if (status == B_ENTRY_NOT_FOUND) {
		*_num = 0;
		return B_OK;
	}
	if (status != B_OK)
		return status;

	size_t length = strlen(attribute.name);
	if (bufferSize < offsetof(struct dirent, d_name) + length + 1) {
		// keep the entry for the next call
		*iterator = previous;
		return B_BUFFER_OVERFLOW;
	}

	strcpy(dirent->d_name, attribute.name);
	dirent->d_dev = ((Volume*)_volume->private_volume)->ID();
	dirent->d_ino = ((Inode*)_node->private_node)->ID();
	next_dirent(dirent, length, bufferSize);
	*_num = 1;
	return B_OK;
}


static status_t
squashfs_rewind_attr_dir(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return ((AttributeIterator*)_cookie)->Rewind();
}


static status_t
squashfs_open_attr(fs_volume* _volume, fs_vnode* _node, const char* name,
	int openMode, void** _cookie)
{
	Inode* inode = (Inode*)_node->private_node;

	if ((openMode & O_RWMASK) != O_RDONLY || (openMode & O_TRUNC) != 0)
		return B_READ_ONLY_DEVICE;

	status_t status = inode->CheckPermissions(R_OK);
	if (status != B_OK)
		return status;

	Attribute* attribute = new(std::nothrow) Attribute;
	if (attribute == NULL)
		return B_NO_MEMORY;

	status = AttributeIterator(inode).Find(name, *attribute);
	if (status != B_OK) {
		delete attribute;
		return status;
	}

	*_cookie = attribute;
	return B_OK;
}


static status_t
squashfs_close_attr(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	return B_OK;
}


static status_t
squashfs_free_attr_cookie(fs_volume* _volume, fs_vnode* _node, void* _cookie)
{
	delete (Attribute*)_cookie;
	return B_OK;
}


static status_t
squashfs_read_attr(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	off_t pos, void* buffer, size_t* _length)
{
	return ((Attribute*)_cookie)->Read((Volume*)_volume->private_volume, pos,
		buffer, _length);
}


static status_t
squashfs_read_attr_stat(fs_volume* _volume, fs_vnode* _node, void* _cookie,
	struct stat* stat)
{
	Attribute* attribute = (Attribute*)_cookie;
	stat->st_type = attribute->type;
	stat->st_size = attribute->size;
	return B_OK;
}


//	#pragma mark -


fs_volume_ops gSquashfsVolumeOps = {
	&squashfs_unmount,
	&squashfs_read_fs_info,
	NULL,	// write_fs_info()
	NULL,	// sync()
	&squashfs_get_vnode,
};


fs_vnode_ops gSquashfsVnodeOps = {
	// vnode operations
	&squashfs_lookup,
	NULL,	// get_vnode_name()
	&squashfs_put_vnode,
	NULL,	// remove_vnode()

	// VM file access
	&squashfs_can_page,
	&squashfs_read_pages,
	NULL,	// write_pages()

	NULL,	// io()
	NULL,	// cancel_io()

	NULL,	// get_file_map()

	NULL,	// ioctl()
	NULL,	// set_flags()
	NULL,	// select()
	NULL,	// deselect()
	NULL,	// fsync()

	&squashfs_read_link,
	NULL,	// create_symlink()

	NULL,	// link()
	NULL,	// unlink()
	NULL,	// rename()

	&squashfs_access,
	&squashfs_read_stat,
	NULL,	// write_stat()
	NULL,	// preallocate()

	// file operations
	NULL,	// create()
	&squashfs_open,
	&squashfs_close,
	&squashfs_free_cookie,
	&squashfs_read,
	NULL,	// write()

	// directory operations
	NULL,	// create_dir()
	NULL,	// remove_dir()
	&squashfs_open_dir,
	&squashfs_close_dir,
	&squashfs_free_dir_cookie,
	&squashfs_read_dir,
	&squashfs_rewind_dir,

	// attribute directory operations
	&squashfs_open_attr_dir,
	&squashfs_close_attr_dir,
	&squashfs_free_attr_dir_cookie,
	&squashfs_read_attr_dir,
	&squashfs_rewind_attr_dir,

	// attribute operations
	NULL,	// create_attr()
	&squashfs_open_attr,
	&squashfs_close_attr,
	&squashfs_free_attr_cookie,
	&squashfs_read_attr,
	NULL,	// write_attr()
	&squashfs_read_attr_stat,
};


static status_t
squashfs_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			// the CRC table is shared by all volumes: fill it once
			xz_crc32_init();
			return B_OK;
		case B_MODULE_UNINIT:
			return B_OK;
		default:
			return B_ERROR;
	}
}


static file_system_module_info sSquashfsFileSystem = {
	{
		"file_systems/squashfs" B_CURRENT_FS_API_VERSION,
		0,
		squashfs_std_ops,
	},

	"squashfs",						// short_name
	"SquashFS File System",			// pretty_name
	0,								// DDM flags

	// scanning
	squashfs_identify_partition,
	squashfs_scan_partition,
	squashfs_free_identify_partition_cookie,
	NULL,	// free_partition_content_cookie()

	&squashfs_mount,
};


module_info* modules[] = {
	(module_info*)&sSquashfsFileSystem,
	NULL,
};
