/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefer.de>
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <string.h>

#include <fs_info.h>
#include <fs_interface.h>
#include <KernelExport.h>
#include <NodeMonitor.h>

#include <vfs.h>

#include <AutoDeleterDrivers.h>

#include "DebugSupport.h"
#include "kernel_interface.h"
#include "Node.h"
#include "Volume.h"


/*!	\brief Binds an arbitrary folder to a given path (which must be that of a
	folder, too). All requests to the mounted path will be passed to the
	corresponding node of the bound (source) filesystem.

	Mount parameters:
	- "source": the folder to bind (required)
	- "include": comma-separated list of patterns; only matching entries in
	  the mount root are visible
	- "exclude": comma-separated list of patterns; matching entries in the
	  mount root are hidden

	Patterns support '*' and '?'. The filter applies to names directly below
	the mount root; once a directory is visible, its whole subtree is visible.
	Hidden directories are also rejected by get_vnode(), so they cannot be
	opened by (device, inode) and their subtrees remain unreachable.
	This makes it possible to expose a subset of /dev, for example:

		source=/dev;include=null,zero,full,random,urandom,tty,ptmx,pt,tt,fd

	TODO: node monitoring!

	TODO: Since the source node IDs are used for our nodes, this doesn't work
		  for source trees with submounts.

	TODO: There's no file cache support (required for mmap()). We implement the
		  hooks, but they aren't used.
*/


// #pragma mark - helper macros


#define FETCH_SOURCE_NODE(PREFIX, SOURCE_VOLUME, NODE_ID)			\
	vnode* PREFIX##Vnode;											\
	error = vfs_get_vnode(SOURCE_VOLUME->id,						\
		NODE_ID, true, &PREFIX##Vnode);								\
	if (error != B_OK)												\
		RETURN_ERROR(error);										\
	VnodePutter PREFIX##VnodePutterutter(PREFIX##Vnode);			\
	fs_vnode* PREFIX##Node = vfs_fsnode_for_vnode(PREFIX##Vnode);	\
	if (PREFIX##Node == NULL)										\
		RETURN_ERROR(B_ERROR);


#define FETCH_SOURCE_VOLUME_AND_NODE(volume, nodeID)				\
	fs_volume* sourceVolume = volume->SourceFSVolume();				\
	if (sourceVolume == NULL)										\
		RETURN_ERROR(B_ERROR);										\
	status_t error;													\
	FETCH_SOURCE_NODE(source, sourceVolume, nodeID);


/*!	Like FETCH_SOURCE_VOLUME_AND_NODE(), but also fails with
	B_ENTRY_NOT_FOUND if the source node with \a node's ID is no longer the
	one \a node was created for. See check_source_identity().
*/
#define FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node)			\
	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());				\
	error = check_source_identity(fsVolume, volume, node, sourceVolume,	\
		sourceNode);												\
	if (error != B_OK)												\
		RETURN_ERROR(error);


/*!	Checks that \a sourceNode is still the source node \a node was created
	for.

	Our nodes use the source node IDs, and an unused node does not keep its
	source vnode referenced. The source file system can therefore delete the
	source node and give its ID to a new node, while the VFS still caches our
	node for that ID. The VFS then hands out the cached node, with the old
	type, without calling bindfs_get_vnode(), which checks whether a
	directory may be seen through a filtered mount.

	If the source node has changed, the cached node is marked removed, so
	that the VFS frees it as soon as it is no longer used, and the next access
	gets a new node through bindfs_get_vnode().
*/
static status_t
check_source_identity(fs_volume* fsVolume, Volume* volume, Node* node,
	fs_volume* sourceVolume, fs_vnode* sourceNode)
{
	if (node == volume->RootNode())
		return B_OK;

	struct stat st;
	status_t error = sourceNode->ops->read_stat(sourceVolume, sourceNode, &st);
	if (error != B_OK)
		return error;

	if (node->MatchesSource(st))
		return B_OK;

	remove_vnode(fsVolume, node->ID());
	return B_ENTRY_NOT_FOUND;
}


/*!	Returns whether \a name should be hidden in directory \a dir.

	The filter only applies to entries directly below the mount root. Deeper
	directories are passed through unchanged.
*/
static bool
is_name_filtered(Volume* volume, Node* dir, const char* name)
{
	return volume->IsFiltered() && dir == volume->RootNode()
		&& !volume->IsAllowed(name);
}


/*!	Returns the name of \a childNode, whose source ID is \a childID and which
	is an entry in \a parentNode.
*/
static status_t
get_source_child_name(fs_volume* sourceVolume, fs_vnode* parentNode,
	fs_vnode* childNode, ino_t childID, char* buffer, size_t bufferSize)
{
	// Prefer the optional hook, which is cheap and does not require read
	// access to the parent directory.
	if (childNode->ops->get_vnode_name != NULL) {
		status_t error = childNode->ops->get_vnode_name(sourceVolume,
			childNode, buffer, bufferSize);
		if (error == B_OK)
			return B_OK;
	}

	// Several file systems do not implement get_vnode_name(). Fall back to
	// looking the child up by its ID in the parent directory.
	if (parentNode->ops->open_dir == NULL
		|| parentNode->ops->read_dir == NULL
		|| parentNode->ops->close_dir == NULL)
		return B_NOT_SUPPORTED;

	void* cookie;
	status_t error = parentNode->ops->open_dir(sourceVolume, parentNode,
		&cookie);
	if (error != B_OK)
		return error;

	char entryBuffer[sizeof(struct dirent) + B_FILE_NAME_LENGTH + 1];
	while (true) {
		uint32 count = 1;
		error = parentNode->ops->read_dir(sourceVolume, parentNode, cookie,
			(struct dirent*)entryBuffer, sizeof(entryBuffer), &count);
		if (error != B_OK)
			break;
		if (count == 0) {
			error = B_ENTRY_NOT_FOUND;
			break;
		}

		struct dirent* entry = (struct dirent*)entryBuffer;
		if (entry->d_reclen == 0 || entry->d_reclen > sizeof(entryBuffer)) {
			error = B_BAD_VALUE;
			break;
		}
		if (entry->d_ino == childID) {
			if (strlcpy(buffer, entry->d_name, bufferSize) >= bufferSize)
				error = B_NAME_TOO_LONG;
			else
				error = B_OK;
			break;
		}
	}

	parentNode->ops->close_dir(sourceVolume, parentNode, cookie);
	if (parentNode->ops->free_dir_cookie != NULL)
		parentNode->ops->free_dir_cookie(sourceVolume, parentNode, cookie);

	return error;
}


/*!	Returns whether the source directory \a sourceNode may be exposed through
	this bind mount.

	The filter is applied to the names directly below the mount root, but a
	hidden directory's whole subtree must be unreachable as well: without
	this check, a directory could be opened by (device, inode) alone, without
	a lookup, and its descendants could then be accessed through it. Walk up
	via ".." until the mount root or the file system root is reached, and
	check the name of the mount root's child.
*/
static bool
is_source_directory_visible(Volume* volume, fs_volume* sourceVolume,
	fs_vnode* sourceNode, ino_t vnid)
{
	if (!volume->IsFiltered())
		return true;

	ino_t rootID = volume->RootNode()->ID();
	if (vnid == rootID)
		return true;

	ino_t currentID = vnid;
	fs_vnode* currentNode = sourceNode;
	VnodePutter currentVnodePutter;

	// A path cannot have more components than this, so a tree that is deeper
	// is either corrupted or contains a loop. In either case, don't expose it.
	for (int depth = 0; depth < B_PATH_NAME_LENGTH; depth++) {
		ino_t parentID;
		status_t error = currentNode->ops->lookup(sourceVolume, currentNode,
			"..", &parentID);
		if (error != B_OK)
			return false;

		// lookup() gave us a reference to the parent vnode, which we don't
		// need unless we continue walking upwards.
		vnode* parentVnode;
		if (vfs_lookup_vnode(sourceVolume->id, parentID, &parentVnode) == B_OK)
			vfs_put_vnode(parentVnode);

		if (parentID == currentID) {
			// We reached the source file system's root without encountering
			// the mount root, so this node is not part of the bind mount.
			return false;
		}

		if (parentID == rootID) {
			// The current node is a direct child of the mount root.
			vnode* rootVnode;
			error = vfs_get_vnode(sourceVolume->id, rootID, true, &rootVnode);
			if (error != B_OK)
				return false;
			VnodePutter rootVnodePutter(rootVnode);
			fs_vnode* rootNode = vfs_fsnode_for_vnode(rootVnode);
			if (rootNode == NULL)
				return false;

			char name[B_FILE_NAME_LENGTH + 1];
			error = get_source_child_name(sourceVolume, rootNode, currentNode,
				currentID, name, sizeof(name));
			if (error != B_OK)
				return false;

			return volume->IsAllowed(name);
		}

		error = vfs_get_vnode(sourceVolume->id, parentID, true, &parentVnode);
		if (error != B_OK)
			return false;
		currentVnodePutter.SetTo(parentVnode);
		currentNode = vfs_fsnode_for_vnode(parentVnode);
		if (currentNode == NULL)
			return false;
		currentID = parentID;
	}

	return false;
}


// #pragma mark - Volume


static status_t
bindfs_mount(fs_volume* fsVolume, const char* device, uint32 flags,
	const char* parameters, ino_t* _rootID)
{
	FUNCTION("fsVolume: %p, device: \"%s\", flags: %#" B_PRIx32 ", "
			"parameters: \"%s\"\n",
		fsVolume, device, flags, parameters);

	// create a Volume object
	Volume* volume = new(std::nothrow) Volume(fsVolume);
	if (volume == NULL)
		RETURN_ERROR(B_NO_MEMORY);
	ObjectDeleter<Volume> volumeDeleter(volume);

	status_t error = volume->Mount(parameters);
	if (error != B_OK)
		return error;

	// set return values
	*_rootID = volume->RootNode()->ID();
	fsVolume->private_volume = volumeDeleter.Detach();
	fsVolume->ops = &gBindFSVolumeOps;

	return B_OK;
}


static status_t
bindfs_unmount(fs_volume* fsVolume)
{
	Volume* volume = (Volume*)fsVolume->private_volume;

	FUNCTION("volume: %p\n", volume);

	volume->Unmount();
	delete volume;

	return B_OK;
}


static status_t
bindfs_read_fs_info(fs_volume* fsVolume, struct fs_info* info)
{
	Volume* volume = (Volume*)fsVolume->private_volume;

	FUNCTION("volume: %p, info: %p\n", volume, info);

	fs_volume* sourceVolume = volume->SourceFSVolume();

	if (sourceVolume->ops->read_fs_info != NULL) {
		status_t error = sourceVolume->ops->read_fs_info(sourceVolume, info);
		if (error != B_OK)
			RETURN_ERROR(error);
	} else {
		info->block_size = 512;
		info->io_size = 64 * 1024;
	}

	info->dev = volume->ID();
	info->root = volume->RootNode()->ID();
	info->total_blocks = info->free_blocks = 0;
	info->total_nodes = info->free_nodes = 0;

	strlcpy(info->volume_name, volume->Name(), sizeof(info->volume_name));

	return B_OK;
}


// #pragma mark - VNodes


static status_t
bindfs_lookup(fs_volume* fsVolume, fs_vnode* fsDir, const char* entryName,
	ino_t* _vnid)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsDir->private_node;

	FUNCTION("volume: %p, dir: %p (%" B_PRIdINO "), entry: \"%s\"\n",
		volume, node, node->ID(), entryName);

	if (is_name_filtered(volume, node, entryName))
		RETURN_ERROR(B_ENTRY_NOT_FOUND);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->lookup(sourceVolume, sourceNode, entryName, _vnid);
	if (error != B_OK)
		RETURN_ERROR(error);

	// lookup() on the source gave us a reference, which we drop below
	vnode* sourceChildVnode;
	if (vfs_lookup_vnode(sourceVolume->id, *_vnid, &sourceChildVnode) != B_OK)
		sourceChildVnode = NULL;

	Node* childNode;
	error = get_vnode(fsVolume, *_vnid, (void**)&childNode);

	fs_vnode* sourceChildNode = sourceChildVnode != NULL
		? vfs_fsnode_for_vnode(sourceChildVnode) : NULL;
	if (error == B_OK && sourceChildNode != NULL) {
		error = check_source_identity(fsVolume, volume, childNode,
			sourceVolume, sourceChildNode);
		if (error != B_OK) {
			put_vnode(fsVolume, *_vnid);
			if (error == B_ENTRY_NOT_FOUND) {
				// The cached node was for a deleted source node whose ID has
				// been reused. It is marked removed now, so once we let go of
				// it, we get a new node.
				error = get_vnode(fsVolume, *_vnid, NULL);
			}
		}
	}

	if (sourceChildVnode != NULL)
		vfs_put_vnode(sourceChildVnode);

	return error;
}


static status_t
bindfs_get_vnode(fs_volume* fsVolume, ino_t vnid, fs_vnode* fsNode,
	int* _type, uint32* _flags, bool reenter)
{
	Volume* volume = (Volume*)fsVolume->private_volume;

	FUNCTION("volume: %p, vnid: %" B_PRIdINO "\n", volume, vnid);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, vnid);

	struct stat st;
	error = sourceNode->ops->read_stat(sourceVolume, sourceNode, &st);
	if (error != B_OK)
		RETURN_ERROR(error);

	if (S_ISDIR(st.st_mode)
		&& !is_source_directory_visible(volume, sourceVolume, sourceNode,
			vnid)) {
		RETURN_ERROR(B_ENTRY_NOT_FOUND);
	}

	Node* node = new(std::nothrow) Node(vnid, st.st_mode);
	if (node == NULL)
		RETURN_ERROR(B_NO_MEMORY);
	node->SetCreationTime(st.st_crtim);

	fsNode->private_node = node;
	fsNode->ops = const_cast<fs_vnode_ops*>(volume->VnodeOps());
	*_type = node->Mode() & S_IFMT;
	*_flags = 0;

	return B_OK;
}


static status_t
bindfs_get_vnode_name(fs_volume* fsVolume, fs_vnode* fsNode, char* buffer,
	size_t bufferSize)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p\n", volume, node);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->get_vnode_name(sourceVolume, sourceNode, buffer,
		bufferSize);
}

static status_t
bindfs_put_vnode(fs_volume* fsVolume, fs_vnode* fsNode, bool reenter)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p\n", volume, node);
	TOUCH(volume);

	delete node;

	return B_OK;
}


static status_t
bindfs_remove_vnode(fs_volume* fsVolume, fs_vnode* fsNode, bool reenter)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p\n", volume, node);
	TOUCH(volume);

	// We only remove our own node, when check_source_identity() found that
	// its source node is gone. The source file system removes its own nodes.
	delete node;

	return B_OK;
}


// #pragma mark - VM access


// TODO: These hooks are obsolete. Since we don't create a file cache, they
// aren't needed anyway.


static bool
bindfs_can_page(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->can_page(sourceVolume, sourceNode, cookie);
}


static status_t
bindfs_read_pages(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	off_t pos, const iovec* vecs, size_t count, size_t* _numBytes)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, "
			"pos: %" B_PRIdOFF ", vecs: %p, count: %ld\n",
		volume, node, node->ID(), cookie, pos, vecs, count);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->read_pages(sourceVolume, sourceNode, cookie, pos,
		vecs, count, _numBytes);
}


static status_t
bindfs_write_pages(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	off_t pos, const iovec* vecs, size_t count, size_t* _numBytes)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, "
			"pos: %" B_PRIdOFF ", vecs: %p, count: %ld\n",
		volume, node, node->ID(), cookie, pos, vecs, count);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->write_pages(sourceVolume, sourceNode, cookie, pos,
		vecs, count, _numBytes);
}


// #pragma mark - Request I/O


// TODO: Since we don't create a file cache, these hooks aren't needed.


static status_t
bindfs_io(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	io_request* request)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, request: %p\n",
		volume, node, node->ID(), cookie, request);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->io(sourceVolume, sourceNode, cookie, request);
}


static status_t
bindfs_cancel_io(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	io_request* request)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, request: %p\n",
		volume, node, node->ID(), cookie, request);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->cancel_io(sourceVolume, sourceNode, cookie,
		request);
}


// #pragma mark - File Map


static status_t
bindfs_get_file_map(fs_volume* fsVolume, fs_vnode* fsNode, off_t offset,
	size_t size, struct file_io_vec* vecs, size_t* _count)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), offset: %" B_PRIdOFF ", "
			"size: %ld, vecs: %p\n",
		volume, node, node->ID(), offset, size, vecs);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->get_file_map(sourceVolume, sourceNode, offset, size,
		vecs, _count);
}


// #pragma mark - Special


static status_t
bindfs_ioctl(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie, uint32 op,
	void* buffer, size_t length)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, "
			"op: %" B_PRIx32 ", buffer: %p, length: %ld\n",
		volume, node, node->ID(), cookie, op, buffer, length);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->ioctl(sourceVolume, sourceNode, cookie, op, buffer,
		length);
}


static status_t
bindfs_set_flags(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie, int flags)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, flags: %x\n",
		volume, node, node->ID(), cookie, flags);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->set_flags(sourceVolume, sourceNode, cookie, flags);
}


static status_t
bindfs_select(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie, uint8 event,
	selectsync* sync)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, event: %x, "
			"sync: %p\n",
		volume, node, node->ID(), cookie, event, sync);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->select(sourceVolume, sourceNode, cookie, event,
		sync);
}


static status_t
bindfs_deselect(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	uint8 event, selectsync* sync)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, event: %x, "
			"sync: %p\n",
		volume, node, node->ID(), cookie, event, sync);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->deselect(sourceVolume, sourceNode, cookie, event,
		sync);
}


static status_t
bindfs_fsync(fs_volume* fsVolume, fs_vnode* fsNode, bool dataOnly)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO ")\n",
		volume, node, node->ID());

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->fsync(sourceVolume, sourceNode, dataOnly);
}


// #pragma mark - Nodes


static status_t
bindfs_read_symlink(fs_volume* fsVolume, fs_vnode* fsNode, char* buffer,
	size_t* _bufferSize)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO ")\n",
		volume, node, node->ID());

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->read_symlink(sourceVolume, sourceNode, buffer,
		_bufferSize);
}


static status_t
bindfs_create_symlink(fs_volume* fsVolume, fs_vnode* fsNode, const char* name,
	const char* path, int mode)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), "
			"name: %s, path: %s, mode: %x\n",
		volume, node, node->ID(), name, path, mode);

	if (is_name_filtered(volume, node, name))
		RETURN_ERROR(B_NOT_ALLOWED);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->create_symlink(sourceVolume, sourceNode, name, path,
		mode);
}


static status_t
bindfs_link(fs_volume* fsVolume, fs_vnode* fsNode, const char* name,
	fs_vnode* toNode)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), "
			"name: %s, tonode: %p\n",
		volume, node, node->ID(), name, toNode);

	if (is_name_filtered(volume, node, name))
		RETURN_ERROR(B_NOT_ALLOWED);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->link(sourceVolume, sourceNode, name, toNode);
}


static status_t
bindfs_unlink(fs_volume* fsVolume, fs_vnode* fsNode, const char* name)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), name: %s\n",
		volume, node, node->ID(), name);

	if (is_name_filtered(volume, node, name))
		RETURN_ERROR(B_ENTRY_NOT_FOUND);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->unlink(sourceVolume, sourceNode, name);
}


static status_t
bindfs_rename(fs_volume* fsVolume, fs_vnode* fromDir, const char* fromName,
	fs_vnode* toDir, const char* toName)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* fromNode = (Node*)fromDir->private_node;
	Node* toNode = (Node*)toDir->private_node;

	FUNCTION("volume: %p, fromDir: %p (%" B_PRIdINO "), "
			"from: %s, toDir: %p, to: %s\n",
		volume, fromDir, fromNode->ID(), fromName, toDir, toName);

	if (is_name_filtered(volume, fromNode, fromName))
		RETURN_ERROR(B_ENTRY_NOT_FOUND);
	if (is_name_filtered(volume, toNode, toName))
		RETURN_ERROR(B_NOT_ALLOWED);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, fromNode);
	FETCH_SOURCE_NODE(toSource, sourceVolume, toNode->ID());
	error = check_source_identity(fsVolume, volume, toNode, sourceVolume,
		toSourceNode);
	if (error != B_OK)
		RETURN_ERROR(error);

	return sourceNode->ops->rename(sourceVolume, sourceNode, fromName,
		toSourceNode, toName);
}


static status_t
bindfs_access(fs_volume* fsVolume, fs_vnode* fsNode, int mode)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO" )\n",
		volume, node, node->ID());

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->access(sourceVolume, sourceNode, mode);
}


static status_t
bindfs_read_stat(fs_volume* fsVolume, fs_vnode* fsNode, struct stat* st)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO ")\n",
		volume, node, node->ID());

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	error = sourceNode->ops->read_stat(sourceVolume, sourceNode, st);
	if (error != B_OK)
		RETURN_ERROR(error);

	// the same check as check_source_identity(), without a second read_stat()
	if (node != volume->RootNode() && !node->MatchesSource(*st)) {
		remove_vnode(fsVolume, node->ID());
		RETURN_ERROR(B_ENTRY_NOT_FOUND);
	}

	st->st_dev = volume->ID();

	return B_OK;
}


static status_t
bindfs_write_stat(fs_volume* fsVolume, fs_vnode* fsNode,
	const struct stat* _st, uint32 statMask)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO ")\n",
		volume, node, node->ID());

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	struct stat st;
	memcpy(&st, _st, sizeof(st));
	st.st_dev = sourceVolume->id;

	error = sourceNode->ops->write_stat(sourceVolume, sourceNode, &st,
		statMask);
	if (error == B_OK && (statMask & B_STAT_CREATION_TIME) != 0) {
		// Remember the new creation time, as the source stores it, so that
		// check_source_identity() still recognizes the node.
		if (sourceNode->ops->read_stat(sourceVolume, sourceNode, &st) == B_OK)
			node->SetCreationTime(st.st_crtim);
	}

	return error;
}


static status_t
bindfs_preallocate(fs_volume* fsVolume, fs_vnode* fsNode, off_t pos,
	off_t length)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), pos: %" B_PRIdOFF ", "
			"length: %" B_PRIdOFF "\n",
		volume, node, node->ID(), pos, length);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->preallocate(sourceVolume, sourceNode, pos, length);
}


// #pragma mark - Files


static status_t
bindfs_create(fs_volume* fsVolume, fs_vnode* fsNode, const char* name,
	int openMode, int perms, void** _cookie, ino_t* _newVnodeID)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), "
			"name: %s, openMode %#x, perms: %x\n",
		volume, node, node->ID(), name, openMode, perms);

	if (is_name_filtered(volume, node, name))
		RETURN_ERROR(B_NOT_ALLOWED);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->create(sourceVolume, sourceNode, name, openMode,
		perms, _cookie, _newVnodeID);
	if (error != B_OK)
		return error;

	// create() on the source gave us a reference, which we drop below
	vnode* newSourceVnode;
	if (vfs_lookup_vnode(sourceVolume->id, *_newVnodeID, &newSourceVnode)
			!= B_OK) {
		newSourceVnode = NULL;
	}

	Node* newNode = NULL;
	error = get_vnode(fsVolume, *_newVnodeID, (void**)&newNode);

	fs_vnode* newSourceNode = newSourceVnode != NULL
		? vfs_fsnode_for_vnode(newSourceVnode) : NULL;
	if (error == B_OK && newSourceNode != NULL) {
		error = check_source_identity(fsVolume, volume, newNode, sourceVolume,
			newSourceNode);
		if (error != B_OK) {
			put_vnode(fsVolume, *_newVnodeID);
			if (error == B_ENTRY_NOT_FOUND) {
				// The new source node got the ID of a deleted one, for which
				// we still had a node cached. See bindfs_lookup().
				error = get_vnode(fsVolume, *_newVnodeID, (void**)&newNode);
			}
		}
	}

	// on error remove the newly created source entry
	if (error != B_OK)
		sourceNode->ops->unlink(sourceVolume, sourceNode, name);

	// The VFS uses the cookie returned by create() directly for the new file
	// descriptor, so open() will not be called for it. Keep the source vnode
	// referenced for the cookie's lifetime, just like bindfs_open() does.
	if (newSourceVnode != NULL) {
		if (error == B_OK)
			newNode->AcquireSourceVnode(newSourceVnode);
		vfs_put_vnode(newSourceVnode);
	}

	return error;

}


static status_t
bindfs_open(fs_volume* fsVolume, fs_vnode* fsNode, int openMode,
	void** _cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), openMode %#x\n",
		volume, node, node->ID(), openMode);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->open(sourceVolume, sourceNode, openMode, _cookie);
	if (error == B_OK)
		node->AcquireSourceVnode(sourceVnode);

	return error;
}


static status_t
bindfs_close(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->close(sourceVolume, sourceNode, cookie);
}


static status_t
bindfs_free_cookie(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	status_t status = sourceNode->ops->free_cookie(sourceVolume, sourceNode,
		cookie);
	node->ReleaseSourceVnode();

	return status;
}


static status_t
bindfs_read(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	off_t offset, void* buffer, size_t* bufferSize)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, "
			"offset: %" B_PRIdOFF ", buffer: %p, size: %lu\n",
		volume, node, node->ID(), cookie, offset, buffer, *bufferSize);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->read(sourceVolume, sourceNode, cookie, offset,
		buffer, bufferSize);
}


static status_t
bindfs_write(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	off_t offset, const void* buffer, size_t* bufferSize)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p, "
			"offset: %" B_PRIdOFF ", buffer: %p, size: %lu\n",
		volume, node, node->ID(), cookie, offset, buffer, *bufferSize);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->write(sourceVolume, sourceNode, cookie, offset,
		buffer, bufferSize);
}


// #pragma mark - Directories


static status_t
bindfs_create_dir(fs_volume* fsVolume, fs_vnode* fsNode, const char* name,
	int perms)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), name: %s, perms: %x\n",
		volume, node, node->ID(), name, perms);

	if (is_name_filtered(volume, node, name))
		RETURN_ERROR(B_NOT_ALLOWED);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->create_dir(sourceVolume, sourceNode, name, perms);
}


static status_t
bindfs_remove_dir(fs_volume* fsVolume, fs_vnode* fsNode, const char* name)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), name: %s\n", volume, node,
		node->ID(), name);

	if (is_name_filtered(volume, node, name))
		RETURN_ERROR(B_ENTRY_NOT_FOUND);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->remove_dir(sourceVolume, sourceNode, name);
}


static status_t
bindfs_open_dir(fs_volume* fsVolume, fs_vnode* fsNode, void** _cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO ")\n",
		volume, node, node->ID());

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->open_dir(sourceVolume, sourceNode, _cookie);
	if (error == B_OK)
		node->AcquireSourceVnode(sourceVnode);

	return error;
}


static status_t
bindfs_close_dir(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->close_dir(sourceVolume, sourceNode, cookie);
}


static status_t
bindfs_free_dir_cookie(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	status_t status = sourceNode->ops->free_dir_cookie(sourceVolume, sourceNode,
		cookie);
	node->ReleaseSourceVnode();

	return status;
}


static status_t
bindfs_read_dir(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	struct dirent* buffer, size_t bufferSize, uint32* _count)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	if (!volume->IsFiltered() || node != volume->RootNode()) {
		return sourceNode->ops->read_dir(sourceVolume, sourceNode, cookie,
			buffer, bufferSize, _count);
	}

	// Drop filtered entries from the result. Since the caller must not see
	// them at all, keep reading from the source until at least one entry
	// remains or the directory is exhausted.
	//
	// *_count is an in/out parameter: the caller passes the maximum number of
	// entries it wants, and the source file system must not return more. Keep
	// that limit for every batch, since "count" is reset per source call.
	uint32 maxCount = *_count;
	while (true) {
		uint32 count = maxCount;
		status_t status = sourceNode->ops->read_dir(sourceVolume, sourceNode,
			cookie, buffer, bufferSize, &count);
		if (status != B_OK)
			return status;
		if (count == 0) {
			*_count = 0;
			return B_OK;
		}

		char* base = (char*)buffer;
		char* end = base + bufferSize;
		char* read = base;
		char* write = base;
		uint32 kept = 0;

		for (uint32 i = 0; i < count; i++) {
			struct dirent* entry = (struct dirent*)read;
			if (entry->d_reclen == 0 || read + entry->d_reclen > end)
				return B_BAD_VALUE;

			if (volume->IsAllowed(entry->d_name)) {
				if (write != read)
					memmove(write, read, entry->d_reclen);
				write += entry->d_reclen;
				kept++;
			}

			read += entry->d_reclen;
		}

		if (kept > 0) {
			*_count = kept;
			return B_OK;
		}
	}
}


static status_t
bindfs_rewind_dir(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->rewind_dir(sourceVolume, sourceNode, cookie);
}


// #pragma mark - Attribute Directories


status_t
bindfs_open_attr_dir(fs_volume* fsVolume, fs_vnode* fsNode, void** _cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO ")\n",
		volume, node, node->ID());

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->open_attr_dir(sourceVolume, sourceNode, _cookie);
	if (error == B_OK)
		node->AcquireSourceVnode(sourceVnode);

	return error;
}


status_t
bindfs_close_attr_dir(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->close_attr_dir(sourceVolume, sourceNode, cookie);
}


status_t
bindfs_free_attr_dir_cookie(fs_volume* fsVolume, fs_vnode* fsNode,
	void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	status_t status = sourceNode->ops->free_attr_dir_cookie(sourceVolume,
		sourceNode, cookie);
	node->ReleaseSourceVnode();

	return status;
}


status_t
bindfs_read_attr_dir(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	struct dirent* buffer, size_t bufferSize, uint32* _count)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->read_attr_dir(sourceVolume, sourceNode, cookie,
		buffer, bufferSize, _count);
}


status_t
bindfs_rewind_attr_dir(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->rewind_attr_dir(sourceVolume, sourceNode, cookie);
}


// #pragma mark - Attribute Operations


status_t
bindfs_create_attr(fs_volume* fsVolume, fs_vnode* fsNode, const char* name,
	uint32 type, int openMode, void** _cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), name: \"%s\", "
			"type: %" B_PRIx32 ", openMode %#x\n",
		volume, node, node->ID(), name, type, openMode);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->create_attr(sourceVolume, sourceNode, name, type,
		openMode, _cookie);
	if (error == B_OK)
		node->AcquireSourceVnode(sourceVnode);

	return error;
}


status_t
bindfs_open_attr(fs_volume* fsVolume, fs_vnode* fsNode, const char* name,
	int openMode, void** _cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), name: \"%s\", "
			"openMode %#x\n",
		volume, node, node->ID(), name, openMode);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	error = sourceNode->ops->open_attr(sourceVolume, sourceNode, name, openMode,
		_cookie);
	if (error == B_OK)
		node->AcquireSourceVnode(sourceVnode);

	return error;
}


status_t
bindfs_close_attr(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->close_attr(sourceVolume, sourceNode, cookie);
}


status_t
bindfs_free_attr_cookie(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	status_t status = sourceNode->ops->free_attr_cookie(sourceVolume,
		sourceNode, cookie);
	node->ReleaseSourceVnode();

	return status;
}


status_t
bindfs_read_attr(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	off_t offset, void* buffer, size_t* bufferSize)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->read_attr(sourceVolume, sourceNode, cookie, offset,
		buffer, bufferSize);
}


status_t
bindfs_write_attr(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	off_t offset, const void* buffer, size_t* bufferSize)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	return sourceNode->ops->write_attr(sourceVolume, sourceNode, cookie, offset,
		buffer, bufferSize);
}


status_t
bindfs_read_attr_stat(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	struct stat* st)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	error
		= sourceNode->ops->read_attr_stat(sourceVolume, sourceNode, cookie, st);
	if (error != B_OK)
		RETURN_ERROR(error);

	st->st_dev = volume->ID();

	return B_OK;
}


status_t
bindfs_write_attr_stat(fs_volume* fsVolume, fs_vnode* fsNode, void* cookie,
	const struct stat* _st, int statMask)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO"), cookie: %p\n",
		volume, node, node->ID(), cookie);

	FETCH_SOURCE_VOLUME_AND_NODE(volume, node->ID());

	struct stat st;
	memcpy(&st, _st, sizeof(st));
	st.st_dev = sourceVolume->id;

	return sourceNode->ops->write_attr_stat(sourceVolume, sourceNode, cookie,
		&st, statMask);
}


static status_t
bindfs_rename_attr(fs_volume* fsVolume, fs_vnode* fsNode, const char* fromName,
	fs_vnode* toDir, const char* toName)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), from: %s, toDir: %p, "
			"to: %s\n",
		volume, node, node->ID(), fromName, toDir, toName);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->rename_attr(sourceVolume, sourceNode, fromName,
		toDir, toName);
}


static status_t
bindfs_remove_attr(fs_volume* fsVolume, fs_vnode* fsNode, const char* name)
{
	Volume* volume = (Volume*)fsVolume->private_volume;
	Node* node = (Node*)fsNode->private_node;

	FUNCTION("volume: %p, node: %p (%" B_PRIdINO "), name: %s\n",
		volume, node, node->ID(), name);

	FETCH_CHECKED_SOURCE_VOLUME_AND_NODE(volume, node);

	return sourceNode->ops->remove_attr(sourceVolume, sourceNode, name);
}


// #pragma mark - Module Interface


static status_t
bindfs_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		{
			init_debugging();
			PRINT("bindfs_std_ops(): B_MODULE_INIT\n");

			return B_OK;
		}

		case B_MODULE_UNINIT:
		{
			PRINT("bind_std_ops(): B_MODULE_UNINIT\n");
			exit_debugging();
			return B_OK;
		}

		default:
			return B_ERROR;
	}
}


static file_system_module_info sBindFSModuleInfo = {
	{
		"file_systems/bindfs" B_CURRENT_FS_API_VERSION,
		0,
		bindfs_std_ops,
	},

	"bindfs",				// short_name
	"Bind File System",		// pretty_name
	0,						// DDM flags


	// scanning
	NULL,	// identify_partition,
	NULL,	// scan_partition,
	NULL,	// free_identify_partition_cookie,
	NULL,	// free_partition_content_cookie()

	&bindfs_mount
};


fs_volume_ops gBindFSVolumeOps = {
	&bindfs_unmount,
	&bindfs_read_fs_info,
	NULL,	// write_fs_info,
	NULL,	// sync,

	&bindfs_get_vnode

	// TODO: index operations
	// TODO: query operations
	// TODO: FS layer operations
};


fs_vnode_ops gBindFSVnodeOps = {
	// vnode operations
	&bindfs_lookup,
	&bindfs_get_vnode_name,
	&bindfs_put_vnode,
	&bindfs_remove_vnode,

	// VM file access
	&bindfs_can_page,
	&bindfs_read_pages,
	&bindfs_write_pages,

	&bindfs_io,
	&bindfs_cancel_io,

	&bindfs_get_file_map,

	&bindfs_ioctl,
	&bindfs_set_flags,
	&bindfs_select,
	&bindfs_deselect,
	&bindfs_fsync,

	&bindfs_read_symlink,
	&bindfs_create_symlink,

	&bindfs_link,
	&bindfs_unlink,
	&bindfs_rename,

	&bindfs_access,
	&bindfs_read_stat,
	&bindfs_write_stat,
	&bindfs_preallocate,

	// file operations
	&bindfs_create,
	&bindfs_open,
	&bindfs_close,
	&bindfs_free_cookie,
	&bindfs_read,
	&bindfs_write,

	// directory operations
	&bindfs_create_dir,
	&bindfs_remove_dir,
	&bindfs_open_dir,
	&bindfs_close_dir,
	&bindfs_free_dir_cookie,
	&bindfs_read_dir,
	&bindfs_rewind_dir,

	// attribute directory operations
	&bindfs_open_attr_dir,
	&bindfs_close_attr_dir,
	&bindfs_free_attr_dir_cookie,
	&bindfs_read_attr_dir,
	&bindfs_rewind_attr_dir,

	// attribute operations
	&bindfs_create_attr,
	&bindfs_open_attr,
	&bindfs_close_attr,
	&bindfs_free_attr_cookie,
	&bindfs_read_attr,
	&bindfs_write_attr,

	&bindfs_read_attr_stat,
	&bindfs_write_attr_stat,
	&bindfs_rename_attr,
	&bindfs_remove_attr,

	// TODO: FS layer operations
};


module_info *modules[] = {
	(module_info *)&sBindFSModuleInfo,
	NULL,
};
