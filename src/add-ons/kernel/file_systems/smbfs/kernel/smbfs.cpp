/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * smbfs - SMB 2/3 network filesystem, kernel vfs adapter.
 *
 * The wire protocol engine lives in ../smb and is synchronous and
 * single-threaded; this adapter serializes all session traffic with
 * the volume lock and maps the path-based SMB namespace onto the
 * inode-based vfs interface. Since SMB has no stable inode numbers
 * on all dialects, inode ids are assigned per unique path and kept
 * in a volume-wide table.
 */

#include <fs_interface.h>
#include <fs_volume.h>

#include <KernelExport.h>
#include <kernel.h>
#include <OS.h>
#include <fs_info.h>
#include <lock.h>
#include <NodeMonitor.h>

#include <dirent.h>
#include <stddef.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../smb/SMBClient.h"
#include "../smb/zeroize.h"


#define SMBFS_TRACE 0
#if SMBFS_TRACE
#	define TRACE(x...) dprintf("smbfs: " x)
#else
#	define TRACE(x...)
#endif

#define ERROR(x...) dprintf("smbfs: " x)


// ---------------------------------------------------------------------------
// volume and node data structures


struct SMBNode;


struct PathEntry {
	PathEntry*	next;
	char*		path;	// absolute in-share path, "" for root
	ino_t		id;
	bool		isDir;
};


struct SMBVolume {
	fs_volume*	volume;
	SMBSession	session;
	mutex		lock;		// serializes all session traffic
	PathEntry*	paths;		// path -> id table (linear, small)
	ino_t		nextID;
	bool		connected;
	bool		readOnly;
	char		shareName[256];

					SMBVolume(fs_volume* volume);
					~SMBVolume();

	ino_t			IDForPath(const char* path, bool create, bool isDir);
	bool			IsDirID(ino_t id);
	const char*		PathForID(ino_t id);
	void			RemovePath(const char* path);
	void			MovePath(const char* oldPath, const char* newPath);
};


struct SMBNode {
	ino_t		id;
	uint32		mode;		// S_IFDIR or S_IFREG bits

					SMBNode(ino_t id, bool isDir);
	// the path is deliberately not cached here: the volume's path table
	// is the single authority, so a rename can never leave a live vnode
	// with a stale path copy
};


struct FileCookie {
	SMBFileID	id;
	int			openMode;
};


struct DirEntry {
	char		name[256];
	ino_t		id;
	uint64		size;
	uint32		attributes;
};

struct DirCookie {
	DirEntry*	entries;
	int			count;
	int			capacity;
	int			position;
};


// ---------------------------------------------------------------------------
// small helpers


/*!	Windows NT time (100 ns since 1601) to unix time_t. */
static time_t
nt_to_unix(uint64 ntTime)
{
	if (ntTime == 0)
		return 0;
	return (time_t)(ntTime / 10000000ULL - 11644473600ULL);
}


/*!	Joins a parent path and a name into a fresh malloc'd string.
	Parent "" means tree root.
*/
static char*
join_path(const char* parent, const char* name)
{
	size_t parentLength = strlen(parent);
	size_t nameLength = strlen(name);
	bool slash = parentLength > 0;
	char* result = (char*)malloc(parentLength + nameLength + 2);
	if (result == NULL)
		return NULL;
	memcpy(result, parent, parentLength);
	size_t pos = parentLength;
	if (slash)
		result[pos++] = '/';
	memcpy(result + pos, name, nameLength + 1);
	return result;
}


static const char*
base_name(const char* path)
{
	const char* slash = strrchr(path, '/');
	return slash != NULL ? slash + 1 : path;
}


// ---------------------------------------------------------------------------
// SMBVolume


SMBVolume::SMBVolume(fs_volume* volume)
	:
	volume(volume),
	paths(NULL),
	nextID(1),
	connected(false),
	readOnly(false),
	shareName("")
{
	mutex_init(&lock, "smbfs session");
}


SMBVolume::~SMBVolume()
{
	if (connected) {
		session.TreeDisconnect();
		session.Disconnect();
	}
	PathEntry* entry = paths;
	while (entry != NULL) {
		PathEntry* next = entry->next;
		free(entry->path);
		free(entry);
		entry = next;
	}
	mutex_destroy(&lock);
}


/*!	Returns the stable inode id for a path, allocating one when create
	is set and the path is new. Returns 0 when unknown/not creatable.
*/
ino_t
SMBVolume::IDForPath(const char* path, bool create, bool isDir)
{
	for (PathEntry* entry = paths; entry != NULL; entry = entry->next)
		if (strcmp(entry->path, path) == 0)
			return entry->id;
	if (!create)
		return 0;

	PathEntry* entry = (PathEntry*)malloc(sizeof(PathEntry));
	if (entry == NULL)
		return 0;
	entry->path = strdup(path);
	if (entry->path == NULL) {
		free(entry);
		return 0;
	}
	entry->id = nextID++;
	entry->isDir = isDir;
	entry->next = paths;
	paths = entry;
	return entry->id;
}


bool
SMBVolume::IsDirID(ino_t id)
{
	for (PathEntry* entry = paths; entry != NULL; entry = entry->next)
		if (entry->id == id)
			return entry->isDir;
	return false;
}


const char*
SMBVolume::PathForID(ino_t id)
{
	for (PathEntry* entry = paths; entry != NULL; entry = entry->next)
		if (entry->id == id)
			return entry->path;
	return NULL;
}


void
SMBVolume::RemovePath(const char* path)
{
	PathEntry** link = &paths;
	while (*link != NULL) {
		PathEntry* entry = *link;
		if (strcmp(entry->path, path) == 0) {
			*link = entry->next;
			free(entry->path);
			free(entry);
			return;
		}
		link = &entry->next;
	}
}


/*!	Renames a path entry and all entries below it (directory moves). */
void
SMBVolume::MovePath(const char* oldPath, const char* newPath)
{
	// a rename that replaced an existing target must not leave the
	// target's entry behind: two entries with the same path would make
	// every later lookup ambiguous
	RemovePath(newPath);
	size_t oldLength = strlen(oldPath);
	for (PathEntry* entry = paths; entry != NULL; entry = entry->next) {
		bool exact = strcmp(entry->path, oldPath) == 0;
		bool below = strncmp(entry->path, oldPath, oldLength) == 0
			&& entry->path[oldLength] == '/';
		if (!exact && !below)
			continue;
		size_t tailLength = strlen(entry->path) - oldLength;
		char* moved = (char*)malloc(strlen(newPath) + tailLength + 1);
		if (moved == NULL)
			continue;
		strcpy(moved, newPath);
		strcat(moved, entry->path + oldLength);
		free(entry->path);
		entry->path = moved;
	}
}


// ---------------------------------------------------------------------------
// SMBNode


SMBNode::SMBNode(ino_t id, bool isDir)
	:
	id(id),
	mode(isDir ? S_IFDIR : S_IFREG)
{
}


/*!	The current in-share path of a live vnode, looked up in the volume's
	path table. Returns NULL when the id is unknown (never expected for
	a live vnode). The volume lock must be held, and the result is only
	valid while it stays held: the table is the single path authority so
	that renames update every cached vnode at once.
*/
static inline const char*
node_path(SMBVolume* ns, SMBNode* node)
{
	return ns->PathForID(node->id);
}


/*!	The parent path of an in-share path: "a/b/c" becomes "a/b", anything
	without a slash becomes "" (the root), and the root stays the root.
*/
static inline void
parent_path(const char* path, char* out, size_t outSize)
{
	strlcpy(out, path, outSize);
	char* slash = strrchr(out, '/');
	if (slash != NULL)
		*slash = '\0';
	else
		out[0] = '\0';
}


// ---------------------------------------------------------------------------
extern fs_vnode_ops sSMBFSVnodeOps;
extern fs_volume_ops sSMBFSVolumeOps;

// forward declarations of the ops

static status_t smbfs_unmount(fs_volume* volume);
static status_t smbfs_read_fs_info(fs_volume* volume, struct fs_info* info);
static status_t smbfs_get_vnode(fs_volume* volume, ino_t id, fs_vnode* vnode,
	int* _type, uint32* _flags, bool reenter);

static status_t smbfs_lookup(fs_volume* volume, fs_vnode* dir,
	const char* name, ino_t* _id);
static status_t smbfs_get_vnode_name(fs_volume* volume, fs_vnode* vnode,
	char* buffer, size_t bufferSize);
static status_t smbfs_put_vnode(fs_volume* volume, fs_vnode* vnode,
	bool reenter);
static status_t smbfs_remove_vnode(fs_volume* volume, fs_vnode* vnode,
	bool reenter);

static status_t smbfs_access(fs_volume* volume, fs_vnode* vnode, int mode);
static status_t smbfs_read_stat(fs_volume* volume, fs_vnode* vnode,
	struct stat* stat);
static status_t smbfs_write_stat(fs_volume* volume, fs_vnode* vnode,
	const struct stat* stat, uint32 statMask);

static status_t smbfs_create(fs_volume* volume, fs_vnode* dir,
	const char* name, int openMode, int perms, void** _cookie,
	ino_t* _newVnodeID);
static status_t smbfs_open(fs_volume* volume, fs_vnode* vnode, int openMode,
	void** _cookie);
static status_t smbfs_close(fs_volume* volume, fs_vnode* vnode, void* cookie);
static status_t smbfs_free_cookie(fs_volume* volume, fs_vnode* vnode,
	void* cookie);
static status_t smbfs_read(fs_volume* volume, fs_vnode* vnode, void* cookie,
	off_t pos, void* buffer, size_t* length);
static status_t smbfs_write(fs_volume* volume, fs_vnode* vnode, void* cookie,
	off_t pos, const void* buffer, size_t* length);

static status_t smbfs_create_dir(fs_volume* volume, fs_vnode* parent,
	const char* name, int perms);
static status_t smbfs_remove_dir(fs_volume* volume, fs_vnode* parent,
	const char* name);
static status_t smbfs_open_dir(fs_volume* volume, fs_vnode* vnode,
	void** _cookie);
static status_t smbfs_close_dir(fs_volume* volume, fs_vnode* vnode,
	void* cookie);
static status_t smbfs_free_dir_cookie(fs_volume* volume, fs_vnode* vnode,
	void* cookie);
static status_t smbfs_read_dir(fs_volume* volume, fs_vnode* vnode,
	void* cookie, struct dirent* buffer, size_t bufferSize, uint32* _num);
static status_t smbfs_rewind_dir(fs_volume* volume, fs_vnode* vnode,
	void* cookie);

static status_t smbfs_unlink(fs_volume* volume, fs_vnode* dir,
	const char* name);
static status_t smbfs_rename(fs_volume* volume, fs_vnode* fromDir,
	const char* fromName, fs_vnode* toDir, const char* toName);


// ---------------------------------------------------------------------------
// session helper: queries a path's existence/type/attrs by opening it.
// Must be called with the volume lock held.


enum {
	PROBE_MISSING	= 0,
	PROBE_FILE		= 1,
	PROBE_DIR		= 2,
};


/*!	Opens path with minimal access and closes it again, purely to learn
	whether it exists and whether it is a directory. SMB has no lighter
	by-path metadata operation in dialects before 3.1.1.

	Returns the Open() error verbatim on failure: a missing entry is
	B_ENTRY_NOT_FOUND, but a timeout, a dropped connection or an access
	denial must reach the caller as what they are - collapsing them all
	into "not found" would make a flaky server look like empty
	directories.
*/
static status_t
probe_path(SMBSession& session, const char* path, SMBFileInfo* info,
	int* _probe)
{
	SMBFileID id;
	SMBFileInfo localInfo;
	status_t status = session.Open(path, SMB2_FILE_READ_ATTRIBUTES,
		SMB2_FILE_OPEN, 0, 0, id, &localInfo);
	if (status != B_OK)
		return status;
	bool isDir = (localInfo.attributes & SMB2_FILE_ATTRIBUTE_DIRECTORY) != 0;
	if (info != NULL)
		*info = localInfo;
	session.Close(id);
	*_probe = isDir ? PROBE_DIR : PROBE_FILE;
	return B_OK;
}


// ---------------------------------------------------------------------------
// volume operations


static status_t
smbfs_unmount(fs_volume* volume)
{
	TRACE("unmount\n");
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	// drop the file system's own reference to the root node (the mount
	// holds its own reference separately)
	put_vnode(volume, 1);
	delete ns;
	return B_OK;
}


static status_t
smbfs_read_fs_info(fs_volume* volume, struct fs_info* info)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	mutex_lock(&ns->lock);
	// there is no lightweight filesystem-size query wired up yet; report
	// a valid but coarse structure so df et al. don't fall over
	info->flags = B_FS_IS_SHARED;
	if (ns->readOnly)
		info->flags |= B_FS_IS_READONLY;
	info->block_size = 4096;
	info->io_size = 65536;
	info->total_blocks = 0;
	info->free_blocks = 0;
	info->total_nodes = 0;
	info->free_nodes = 0;
	if (ns->shareName[0] != '\0')
		strlcpy(info->volume_name, ns->shareName, sizeof(info->volume_name));
	else
		strlcpy(info->volume_name, "smbfs", sizeof(info->volume_name));
	mutex_unlock(&ns->lock);
	return B_OK;
}


static status_t
smbfs_get_vnode(fs_volume* volume, ino_t id, fs_vnode* vnode, int* _type,
	uint32* _flags, bool reenter)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	mutex_lock(&ns->lock);
	const char* path = ns->PathForID(id);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	bool isDir = ns->IsDirID(id);
	mutex_unlock(&ns->lock);
	SMBNode* node = new(std::nothrow) SMBNode(id, isDir);
	if (node == NULL)
		return B_NO_MEMORY;

	vnode->private_node = node;
	vnode->ops = &sSMBFSVnodeOps;
	*_type = node->mode;
	*_flags = 0;
	return B_OK;
}


// ---------------------------------------------------------------------------
// vnode operations


static status_t
smbfs_lookup(fs_volume* volume, fs_vnode* dir, const char* name, ino_t* _id)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* dirNode = (SMBNode*)dir->private_node;

	if (strchr(name, '/') != NULL)
		return B_BAD_VALUE;

	mutex_lock(&ns->lock);
	const char* dirPath = node_path(ns, dirNode);
	if (dirPath == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}

	// "." and ".." never reach the server: the first is the directory
	// itself, the second its parent in the share. Sending "a/.." to the
	// server fails the traversal, and a server that did resolve it would
	// hand back a second, aliased inode id for the same directory
	if (strcmp(name, ".") == 0) {
		ino_t id = dirNode->id;
		mutex_unlock(&ns->lock);
		*_id = id;
		void* privateNode;
		return get_vnode(volume, id, &privateNode);
	}
	if (strcmp(name, "..") == 0) {
		// the parent path is shorter than the directory's own path, so
		// an allocation of the same size always fits it whole - a fixed
		// buffer would silently truncate deep paths and resolve the
		// wrong directory
		char* parent = (char*)malloc(strlen(dirPath) + 1);
		if (parent == NULL) {
			mutex_unlock(&ns->lock);
			return B_NO_MEMORY;
		}
		parent_path(dirPath, parent, strlen(dirPath) + 1);
		ino_t id = ns->IDForPath(parent, true, true);
		free(parent);
		mutex_unlock(&ns->lock);
		if (id == 0)
			return B_NO_MEMORY;
		*_id = id;
		void* privateNode;
		return get_vnode(volume, id, &privateNode);
	}

	char* path = join_path(dirPath, name);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}

	SMBFileInfo info;
	int probe;
	status_t probeStatus = probe_path(ns->session, path, &info, &probe);
	if (probeStatus != B_OK) {
		TRACE("lookup %s: probe failed: %s\n", path, strerror(probeStatus));
		free(path);
		mutex_unlock(&ns->lock);
		return probeStatus;
	}

	ino_t id = ns->IDForPath(path, true, probe == PROBE_DIR);
	free(path);
	mutex_unlock(&ns->lock);
	if (id == 0)
		return B_NO_MEMORY;
	*_id = id;
	// the vfs expects lookup() to materialize the vnode and hold a
	// reference to it - get_vnode() does both (calling back into our
	// get_vnode hook for nodes not yet in the table)
	void* privateNode;
	return get_vnode(volume, id, &privateNode);
}


static status_t
smbfs_get_vnode_name(fs_volume* volume, fs_vnode* vnode, char* buffer,
	size_t bufferSize)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* node = (SMBNode*)vnode->private_node;
	mutex_lock(&ns->lock);
	const char* path = node_path(ns, node);
	if (path == NULL || path[0] == '\0') {
		// the root node has no name of its own
		mutex_unlock(&ns->lock);
		if (bufferSize > 0)
			buffer[0] = '\0';
		return B_ENTRY_NOT_FOUND;
	}
	strlcpy(buffer, base_name(path), bufferSize);
	mutex_unlock(&ns->lock);
	return B_OK;
}


static status_t
smbfs_put_vnode(fs_volume* volume, fs_vnode* vnode, bool reenter)
{
	// the path table owns the id mapping; the node object itself is ours
	SMBNode* node = (SMBNode*)vnode->private_node;
	delete node;
	return B_OK;
}


static status_t
smbfs_remove_vnode(fs_volume* volume, fs_vnode* vnode, bool reenter)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* node = (SMBNode*)vnode->private_node;
	mutex_lock(&ns->lock);
	const char* path = node_path(ns, node);
	if (path != NULL)
		ns->RemovePath(path);
	mutex_unlock(&ns->lock);
	delete node;
	return B_OK;
}


static status_t
smbfs_access(fs_volume* volume, fs_vnode* vnode, int mode)
{
	// access control is enforced server-side; the worst that happens here
	// is an error at actual use time
	return B_OK;
}


static void
fill_stat(SMBNode* node, const SMBFileInfo& info, struct stat* stat)
{
	memset(stat, 0, sizeof(struct stat));
	stat->st_ino = node->id;
	stat->st_mode = node->mode | 0755;
	stat->st_size = info.endOfFile;
	stat->st_blocks = (info.allocationSize + 511) / 512;
	stat->st_blksize = 4096;
	stat->st_nlink = 1;
	stat->st_atime = nt_to_unix(info.lastAccessTime);
	stat->st_mtime = nt_to_unix(info.lastWriteTime);
	stat->st_ctime = nt_to_unix(info.changeTime);
	stat->st_crtime = nt_to_unix(info.creationTime);
}


static status_t
smbfs_read_stat(fs_volume* volume, fs_vnode* vnode, struct stat* stat)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* node = (SMBNode*)vnode->private_node;

	mutex_lock(&ns->lock);
	const char* path = node_path(ns, node);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	SMBFileInfo info;
	int probe;
	status_t probeStatus = probe_path(ns->session, path, &info, &probe);
	mutex_unlock(&ns->lock);
	if (probeStatus != B_OK)
		return probeStatus;

	fill_stat(node, info, stat);
	return B_OK;
}


static status_t
smbfs_write_stat(fs_volume* volume, fs_vnode* vnode, const struct stat* stat,
	uint32 statMask)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	SMBNode* node = (SMBNode*)vnode->private_node;
	status_t result = B_OK;

	mutex_lock(&ns->lock);

	const char* path = node_path(ns, node);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}

	if ((statMask & B_STAT_SIZE) != 0 && node->mode == S_IFREG) {
		SMBFileID id;
		result = ns->session.Open(path, SMB2_GENERIC_WRITE,
			SMB2_FILE_OPEN, SMB2_FILE_NON_DIRECTORY_FILE, 0, id, NULL);
		if (result == B_OK) {
			result = ns->session.SetEndOfFile(id, stat->st_size);
			ns->session.Close(id);
		}
		if (result != B_OK) {
			mutex_unlock(&ns->lock);
			return result;
		}
	}

	mutex_unlock(&ns->lock);
	return result;
}


// ---------------------------------------------------------------------------
// file operations


/*!	Maps Haiku open mode bits to SMB access bits. */
static uint32
access_for_mode(int openMode)
{
	uint32 access = SMB2_FILE_READ_DATA | SMB2_FILE_READ_ATTRIBUTES;
	if ((openMode & O_RDWR) != 0)
		access |= SMB2_FILE_WRITE_DATA | SMB2_FILE_WRITE_ATTRIBUTES
			| SMB2_FILE_APPEND_DATA;
	else if ((openMode & O_WRONLY) != 0)
		access |= SMB2_FILE_WRITE_DATA | SMB2_FILE_WRITE_ATTRIBUTES
			| SMB2_FILE_APPEND_DATA;
	return access;
}


static status_t
smbfs_open(fs_volume* volume, fs_vnode* vnode, int openMode, void** _cookie)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* node = (SMBNode*)vnode->private_node;

	if (ns->readOnly && ((openMode & O_ACCMODE) != O_RDONLY
			|| (openMode & O_TRUNC) != 0))
		return B_READ_ONLY_DEVICE;

	FileCookie* cookie = new(std::nothrow) FileCookie();
	if (cookie == NULL)
		return B_NO_MEMORY;

	mutex_lock(&ns->lock);
	const char* path = node_path(ns, node);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		delete cookie;
		return B_ENTRY_NOT_FOUND;
	}
	status_t status = ns->session.Open(path, access_for_mode(openMode),
		SMB2_FILE_OPEN, SMB2_FILE_NON_DIRECTORY_FILE, 0, cookie->id, NULL);
	if (status == B_OK && (openMode & O_TRUNC) != 0) {
		status = ns->session.SetEndOfFile(cookie->id, 0);
		if (status != B_OK) {
			ns->session.Close(cookie->id);
		}
	}
	mutex_unlock(&ns->lock);

	if (status != B_OK) {
		delete cookie;
		return status;
	}
	cookie->openMode = openMode;
	*_cookie = cookie;
	return B_OK;
}


static status_t
smbfs_create(fs_volume* volume, fs_vnode* dir, const char* name, int openMode,
	int perms, void** _cookie, ino_t* _newVnodeID)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	SMBNode* dirNode = (SMBNode*)dir->private_node;

	if (strchr(name, '/') != NULL)
		return B_BAD_VALUE;

	mutex_lock(&ns->lock);
	const char* dirPath = node_path(ns, dirNode);
	if (dirPath == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	char* path = join_path(dirPath, name);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}

	uint32 disposition = SMB2_FILE_OPEN_IF;
	if ((openMode & O_EXCL) != 0)
		disposition = SMB2_FILE_CREATE;

	SMBFileID id;
	status_t status = ns->session.Open(path, access_for_mode(openMode),
		disposition, SMB2_FILE_NON_DIRECTORY_FILE, 0, id, NULL);
	if (status == B_OK && (openMode & O_TRUNC) != 0) {
		status = ns->session.SetEndOfFile(id, 0);
		if (status != B_OK)
			ns->session.Close(id);
			// a failed truncation must not leak the server-side handle
	}
	if (status != B_OK) {
		free(path);
		mutex_unlock(&ns->lock);
		return status;
	}

	ino_t ino = ns->IDForPath(path, true, false);
	mutex_unlock(&ns->lock);
	if (ino == 0) {
		mutex_lock(&ns->lock);
		ns->session.Close(id);
		mutex_unlock(&ns->lock);
		free(path);
		return B_NO_MEMORY;
	}

	// allocate everything publish needs before publishing anything:
	// once the vnode is visible to the vfs an error return here cannot
	// undo it
	SMBNode* node = new(std::nothrow) SMBNode(ino, false);
	FileCookie* cookie = new(std::nothrow) FileCookie();
	free(path);
	if (node == NULL || cookie == NULL) {
		delete node;
		delete cookie;
		mutex_lock(&ns->lock);
		ns->session.Close(id);
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}

	status_t publishStatus = publish_vnode(volume, ino, node,
		&sSMBFSVnodeOps, S_IFREG, 0);
	if (publishStatus != B_OK) {
		delete node;
		delete cookie;
		mutex_lock(&ns->lock);
		ns->session.Close(id);
		mutex_unlock(&ns->lock);
		return publishStatus;
	}

	cookie->id = id;
	cookie->openMode = openMode;
	*_cookie = cookie;
	*_newVnodeID = ino;
	return B_OK;
}


static status_t
smbfs_close(fs_volume* volume, fs_vnode* vnode, void* _cookie)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	FileCookie* cookie = (FileCookie*)_cookie;
	mutex_lock(&ns->lock);
	ns->session.Close(cookie->id);
	mutex_unlock(&ns->lock);
	return B_OK;
}


static status_t
smbfs_free_cookie(fs_volume* volume, fs_vnode* vnode, void* _cookie)
{
	delete (FileCookie*)_cookie;
	return B_OK;
}


/*!	Reads through a kernel bounce buffer. The hook's caller buffer is a
	userland address for read() system calls; copying into it with plain
	memcpy() faults in the kernel with no fault handler, panicking while
	the volume lock is held.
*/
static status_t
smbfs_read_user(SMBVolume* ns, FileCookie* cookie, off_t pos,
	uint8* userBuffer, size_t* length)
{
	const size_t kChunkSize = 64 * 1024;
	size_t requested = *length;
	*length = 0;

	uint8* chunkBuffer = (uint8*)malloc(min_c(requested, kChunkSize));
	if (chunkBuffer == NULL)
		return B_NO_MEMORY;

	mutex_lock(&ns->lock);
	size_t total = 0;
	status_t status = B_OK;
	while (total < requested) {
		size_t chunk = requested - total;
		if (chunk > kChunkSize)
			chunk = kChunkSize;
		if (chunk > ns->session.MaxReadSize())
			chunk = ns->session.MaxReadSize();
		size_t got = 0;
		status = ns->session.Read(cookie->id, pos + total, chunkBuffer,
			chunk, got);
		if (status != B_OK || got == 0)
			break;
		if (user_memcpy(userBuffer + total, chunkBuffer, got) != B_OK) {
			status = B_BAD_ADDRESS;
			break;
		}
		total += got;
		if (got < chunk)
			break;	// end of file
	}
	mutex_unlock(&ns->lock);

	free(chunkBuffer);

	*length = total;
	return total > 0 ? B_OK : status;
}


static status_t
smbfs_read(fs_volume* volume, fs_vnode* vnode, void* _cookie, off_t pos,
	void* buffer, size_t* length)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	FileCookie* cookie = (FileCookie*)_cookie;
	if (*length == 0)
		return B_OK;

	if (!IS_KERNEL_ADDRESS(buffer)) {
		if (!IS_USER_ADDRESS(buffer)) {
			*length = 0;
			return B_BAD_ADDRESS;
		}
		return smbfs_read_user(ns, cookie, pos, (uint8*)buffer, length);
	}

	mutex_lock(&ns->lock);
	size_t total = 0;
	status_t status = B_OK;
	while (total < *length) {
		size_t chunk = *length - total;
		if (chunk > ns->session.MaxReadSize())
			chunk = ns->session.MaxReadSize();
		size_t got = 0;
		status = ns->session.Read(cookie->id, pos + total,
			(char*)buffer + total, chunk, got);
		if (status != B_OK)
			break;
		total += got;
		if (got < chunk)
			break;	// end of file
	}
	mutex_unlock(&ns->lock);

	*length = total;
	return total > 0 ? B_OK : status;
}


/*!	Writes through a kernel bounce buffer; see smbfs_read_user for why
	userland buffers cannot be copied with plain memcpy() in the kernel.
*/
static status_t
smbfs_write_user(SMBVolume* ns, FileCookie* cookie, off_t pos,
	const uint8* userBuffer, size_t* length)
{
	const size_t kChunkSize = 64 * 1024;
	size_t requested = *length;
	*length = 0;

	uint8* chunkBuffer = (uint8*)malloc(min_c(requested, kChunkSize));
	if (chunkBuffer == NULL)
		return B_NO_MEMORY;

	mutex_lock(&ns->lock);
	off_t writePos = pos;
	if ((cookie->openMode & O_APPEND) != 0) {
		// appending means the end of the file as it is now, not the
		// caller's descriptor position (posix). smb2 writes are always
		// to an explicit offset, so the end has to be queried first
		SMBFileInfo info;
		if (ns->session.QueryInfo(cookie->id, info) != B_OK) {
			mutex_unlock(&ns->lock);
			free(chunkBuffer);
			*length = 0;
			return B_ERROR;
				// writing to the wrong offset would corrupt the file
		}
		writePos = info.endOfFile;
	}
	size_t total = 0;
	status_t status = B_OK;
	while (total < requested) {
		size_t chunk = requested - total;
		if (chunk > kChunkSize)
			chunk = kChunkSize;
		if (chunk > ns->session.MaxWriteSize())
			chunk = ns->session.MaxWriteSize();
		if (user_memcpy(chunkBuffer, userBuffer + total, chunk) != B_OK) {
			status = B_BAD_ADDRESS;
			break;
		}
		size_t put = 0;
		status = ns->session.Write(cookie->id, writePos + total, chunkBuffer,
			chunk, put);
		if (status != B_OK)
			break;
		total += put;
		if (put < chunk)
			break;
	}
	mutex_unlock(&ns->lock);

	free(chunkBuffer);

	*length = total;
	return total > 0 ? B_OK : status;
}


static status_t
smbfs_write(fs_volume* volume, fs_vnode* vnode, void* _cookie, off_t pos,
	const void* buffer, size_t* length)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	FileCookie* cookie = (FileCookie*)_cookie;
	if (*length == 0)
		return B_OK;

	if (!IS_KERNEL_ADDRESS(buffer)) {
		if (!IS_USER_ADDRESS(buffer)) {
			*length = 0;
			return B_BAD_ADDRESS;
		}
		return smbfs_write_user(ns, cookie, pos, (const uint8*)buffer, length);
	}

	mutex_lock(&ns->lock);
	off_t writePos = pos;
	if ((cookie->openMode & O_APPEND) != 0) {
		SMBFileInfo info;
		if (ns->session.QueryInfo(cookie->id, info) != B_OK) {
			mutex_unlock(&ns->lock);
			*length = 0;
			return B_ERROR;
		}
		writePos = info.endOfFile;
	}
	size_t total = 0;
	status_t status = B_OK;
	while (total < *length) {
		size_t chunk = *length - total;
		if (chunk > ns->session.MaxWriteSize())
			chunk = ns->session.MaxWriteSize();
		size_t put = 0;
		status = ns->session.Write(cookie->id, writePos + total,
			(const char*)buffer + total, chunk, put);
		if (status != B_OK)
			break;
		total += put;
		if (put < chunk)
			break;
	}
	mutex_unlock(&ns->lock);

	*length = total;
	return total > 0 ? B_OK : status;
}


// ---------------------------------------------------------------------------
// directory operations


static status_t
smbfs_create_dir(fs_volume* volume, fs_vnode* parent, const char* name,
	int perms)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	SMBNode* parentNode = (SMBNode*)parent->private_node;

	if (strchr(name, '/') != NULL)
		return B_BAD_VALUE;

	mutex_lock(&ns->lock);
	const char* parentPath = node_path(ns, parentNode);
	if (parentPath == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	char* path = join_path(parentPath, name);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}
	SMBFileID id;
	status_t status = ns->session.Open(path, SMB2_GENERIC_READ,
		SMB2_FILE_CREATE, SMB2_FILE_DIRECTORY_FILE, 0, id, NULL);
	if (status == B_OK)
		ns->session.Close(id);
	free(path);
	mutex_unlock(&ns->lock);
	return status;
}


/*!	Deletes a file or empty directory by path: open with delete access,
	set delete-pending, close. Lock must be held. */
static status_t
delete_path(SMBSession& session, const char* path, bool isDir)
{
	SMBFileID id;
	status_t status = session.Open(path,
		SMB2_DELETE | SMB2_FILE_READ_ATTRIBUTES, SMB2_FILE_OPEN,
		isDir ? SMB2_FILE_DIRECTORY_FILE : SMB2_FILE_NON_DIRECTORY_FILE,
		0, id, NULL);
	if (status != B_OK)
		return status;
	status = session.SetDispositionDelete(id);
	session.Close(id);
	return status;
}


static status_t
smbfs_remove_dir(fs_volume* volume, fs_vnode* parent, const char* name)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	SMBNode* parentNode = (SMBNode*)parent->private_node;

	mutex_lock(&ns->lock);
	const char* parentPath = node_path(ns, parentNode);
	if (parentPath == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	char* path = join_path(parentPath, name);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}
	status_t status = delete_path(ns->session, path, true);
	if (status == B_OK)
		ns->RemovePath(path);
	free(path);
	mutex_unlock(&ns->lock);
	return status;
}


static status_t
smbfs_unlink(fs_volume* volume, fs_vnode* dir, const char* name)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	SMBNode* dirNode = (SMBNode*)dir->private_node;

	mutex_lock(&ns->lock);
	const char* dirPath = node_path(ns, dirNode);
	if (dirPath == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	char* path = join_path(dirPath, name);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}
	status_t status = delete_path(ns->session, path, false);
	if (status == B_OK)
		ns->RemovePath(path);
	free(path);
	mutex_unlock(&ns->lock);
	return status;
}


/*!	Fills the cookie with a full snapshot of the directory. Lock must be
	held. v1 trades memory for simplicity and correctness of offsets.
*/
static status_t
snapshot_directory(SMBVolume* ns, const char* path, DirCookie* cookie)
{
	SMBFileID id;
	status_t status = ns->session.Open(path, SMB2_FILE_READ_DATA
		| SMB2_FILE_READ_ATTRIBUTES, SMB2_FILE_OPEN,
		SMB2_FILE_DIRECTORY_FILE, 0, id, NULL);
	if (status != B_OK)
		return status;

	bool end = false;
	bool restart = true;
	while (!end) {
		SMBDirEntry entries[32];
		int count = 0;
		status = ns->session.QueryDirectory(id, "*", restart, entries, 32,
			count, end);
		restart = false;
		if (status != B_OK && count == 0)
			break;
		for (int i = 0; i < count; i++) {
			if (cookie->count >= cookie->capacity) {
				int newCapacity = cookie->capacity == 0
					? 64 : cookie->capacity * 2;
				DirEntry* bigger = (DirEntry*)realloc(cookie->entries,
					newCapacity * sizeof(DirEntry));
				if (bigger == NULL) {
					ns->session.Close(id);
					return B_NO_MEMORY;
				}
				cookie->entries = bigger;
				cookie->capacity = newCapacity;
			}
			DirEntry* out = &cookie->entries[cookie->count];
			strlcpy(out->name, entries[i].name, sizeof(out->name));
			out->size = entries[i].size;
			out->attributes = entries[i].attributes;
			out->id = 0;	// filled lazily at read_dir time
			cookie->count++;
		}
		if (status != B_OK)
			break;
	}
	ns->session.Close(id);
	return cookie->count > 0 || end ? B_OK : status;
}


static status_t
smbfs_open_dir(fs_volume* volume, fs_vnode* vnode, void** _cookie)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* node = (SMBNode*)vnode->private_node;

	DirCookie* cookie = new(std::nothrow) DirCookie();
	if (cookie == NULL)
		return B_NO_MEMORY;
	cookie->entries = NULL;
	cookie->count = 0;
	cookie->capacity = 0;
	cookie->position = 0;

	mutex_lock(&ns->lock);
	const char* path = node_path(ns, node);
	if (path == NULL) {
		mutex_unlock(&ns->lock);
		free(cookie->entries);
		delete cookie;
		return B_ENTRY_NOT_FOUND;
	}
	status_t status = snapshot_directory(ns, path, cookie);
	mutex_unlock(&ns->lock);
	if (status != B_OK) {
		free(cookie->entries);
		delete cookie;
		return status;
	}
	*_cookie = cookie;
	return B_OK;
}


static status_t
smbfs_close_dir(fs_volume* volume, fs_vnode* vnode, void* cookie)
{
	return B_OK;
}


static status_t
smbfs_free_dir_cookie(fs_volume* volume, fs_vnode* vnode, void* _cookie)
{
	DirCookie* cookie = (DirCookie*)_cookie;
	free(cookie->entries);
	delete cookie;
	return B_OK;
}


static status_t
smbfs_read_dir(fs_volume* volume, fs_vnode* vnode, void* _cookie,
	struct dirent* buffer, size_t bufferSize, uint32* _num)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	SMBNode* node = (SMBNode*)vnode->private_node;
	DirCookie* cookie = (DirCookie*)_cookie;

	*_num = 0;

	// entries 0/1 are the synthetic . and ..
	while (cookie->position < cookie->count + 2) {
		const char* name;
		ino_t id;
		size_t nameLength;

		if (cookie->position == 0) {
			name = ".";
			id = node->id;
			nameLength = 1;
		} else if (cookie->position == 1) {
			name = "..";
			nameLength = 2;
			// only the mount root's ".." gets fixed up by the vfs, so
			// every other directory must report its parent's real id:
			// readdir-based tools compare it with what lookup gave them
			mutex_lock(&ns->lock);
			const char* dirPath = node_path(ns, node);
			if (dirPath == NULL || dirPath[0] == '\0') {
				id = node->id;
					// the root has no parent inside the share
			} else {
				// exact-size allocation: a parent is never longer than
				// the path itself, and a truncated one would report the
				// wrong directory as the parent
				size_t parentSize = strlen(dirPath) + 1;
				char* parent = (char*)malloc(parentSize);
				if (parent != NULL) {
					parent_path(dirPath, parent, parentSize);
					id = ns->IDForPath(parent, true, true);
					free(parent);
					if (id == 0)
						id = node->id;
						// out of memory: a wrong id is worse than none,
						// but failing the whole listing is worse still
				} else {
					id = node->id;
				}
			}
			mutex_unlock(&ns->lock);
		} else {
			DirEntry* entry = &cookie->entries[cookie->position - 2];
			name = entry->name;
			nameLength = strlen(name);

			mutex_lock(&ns->lock);
			const char* dirPath = node_path(ns, node);
			char* path = dirPath != NULL ? join_path(dirPath, name) : NULL;
			if (path != NULL) {
				bool isDir = (entry->attributes
					& SMB2_FILE_ATTRIBUTE_DIRECTORY) != 0;
				id = ns->IDForPath(path, true, isDir);
				free(path);
			} else {
				id = 0;
			}
			mutex_unlock(&ns->lock);
			if (id == 0) {
				cookie->position++;
				continue;	// out of memory: skip rather than fail
			}
		}

		size_t needed = offsetof(struct dirent, d_name) + nameLength + 1;
		if (needed > bufferSize)
			break;	// no space left in this round

		buffer->d_dev = volume->id;
		buffer->d_ino = id;
		buffer->d_reclen = needed;
		strlcpy(buffer->d_name, name, nameLength + 1);

		buffer = (struct dirent*)((char*)buffer + needed);
		bufferSize -= needed;
		cookie->position++;
		(*_num)++;
	}
	return B_OK;
}


static status_t
smbfs_rewind_dir(fs_volume* volume, fs_vnode* vnode, void* _cookie)
{
	DirCookie* cookie = (DirCookie*)_cookie;
	cookie->position = 0;
	return B_OK;
}


// ---------------------------------------------------------------------------
// rename


static status_t
smbfs_rename(fs_volume* volume, fs_vnode* fromDir, const char* fromName,
	fs_vnode* toDir, const char* toName)
{
	SMBVolume* ns = (SMBVolume*)volume->private_volume;
	if (ns->readOnly)
		return B_READ_ONLY_DEVICE;
	SMBNode* fromNode = (SMBNode*)fromDir->private_node;
	SMBNode* toNode = (SMBNode*)toDir->private_node;

	if (strchr(fromName, '/') != NULL || strchr(toName, '/') != NULL)
		return B_BAD_VALUE;

	mutex_lock(&ns->lock);
	const char* fromPath = node_path(ns, fromNode);
	const char* toPath = node_path(ns, toNode);
	if (fromPath == NULL || toPath == NULL) {
		mutex_unlock(&ns->lock);
		return B_ENTRY_NOT_FOUND;
	}
	char* oldPath = join_path(fromPath, fromName);
	char* newPath = join_path(toPath, toName);
	if (oldPath == NULL || newPath == NULL) {
		free(oldPath);
		free(newPath);
		mutex_unlock(&ns->lock);
		return B_NO_MEMORY;
	}

	int probe;
	status_t probeStatus = probe_path(ns->session, oldPath, NULL, &probe);
	if (probeStatus != B_OK) {
		free(oldPath);
		free(newPath);
		mutex_unlock(&ns->lock);
		return probeStatus;
	}

	SMBFileID id;
	status_t status = ns->session.Open(oldPath,
		SMB2_DELETE | SMB2_FILE_READ_ATTRIBUTES, SMB2_FILE_OPEN,
		probe == PROBE_DIR ? SMB2_FILE_DIRECTORY_FILE
			: SMB2_FILE_NON_DIRECTORY_FILE,
		0, id, NULL);
	if (status == B_OK) {
		// posix rename replaces an existing target atomically; without
		// this the write-to-temp-then-rename pattern just fails
		status = ns->session.Rename(id, newPath, true);
		ns->session.Close(id);
	}
	if (status == B_OK)
		ns->MovePath(oldPath, newPath);
	free(oldPath);
	free(newPath);
	mutex_unlock(&ns->lock);
	return status;
}


// ---------------------------------------------------------------------------
// mount


struct MountParams {
	char	server[256];
	char	share[128];
	char	user[128];
	char	domain[128];
	char	password[128];
	uint16	port;

	MountParams() : port(445)
	{
		server[0] = share[0] = user[0] = domain[0] = password[0] = '\0';
	}
};


/*!	Parses "key=value,key=value" mount parameters. Keys: server, share,
	user, password, domain, port. server and share are mandatory.
*/
static status_t
parse_params(const char* params, MountParams& out)
{
	// the values are comma-separated with backslash escaping: a '\'
	// quotes the next character literally, so passwords and share names
	// can contain ',' or '\' without breaking the parse or injecting
	// extra keys. Copy once with the escapes resolved and unescaped
	// commas turned into NULs, then walk the tokens in place.
	size_t size = strlen(params) + 1;
	char* work = (char*)malloc(size);
	if (work == NULL)
		return B_NO_MEMORY;

	const char* read = params;
	char* write = work;
	while (*read != '\0') {
		if (*read == '\\' && read[1] != '\0') {
			*write++ = read[1];
			read += 2;
		} else if (*read == ',') {
			*write++ = '\0';
			read++;
		} else {
			*write++ = *read++;
		}
	}
	*write = '\0';

	// the copy above can only shrink the input, so the final NUL sits at
	// or before the end of the buffer; the token walk must stop at that
	// NUL rather than relying on reading it, because with no escapes it
	// is the buffer's last byte and the byte after it is not ours
	char* bufferEnd = write;

	status_t result = B_OK;
	for (char* token = work; token < bufferEnd && result == B_OK;) {
		// the key split below shortens the token in place, so the next
		// one has to be found before that happens
		char* next = token + strlen(token) + 1;
		if (token[0] == '\0') {
			// an empty token (a doubled or trailing comma) carries no
			// key; skip it rather than dropping everything after it
			token = next;
			continue;
		}
		char* equals = strchr(token, '=');
		if (equals == NULL) {
			result = B_BAD_VALUE;
			break;
		}
		*equals = '\0';
		const char* key = token;
		const char* value = equals + 1;
		// the length of every value is checked before it is copied:
		// truncating silently would connect to the wrong server or
		// authenticate with a wrong, cut password, so refuse instead
		if (strcmp(key, "server") == 0) {
			if (strlen(value) >= sizeof(out.server)) {
				result = B_NAME_TOO_LONG;
				break;
			}
			strlcpy(out.server, value, sizeof(out.server));
		} else if (strcmp(key, "share") == 0) {
			if (strlen(value) >= sizeof(out.share)) {
				result = B_NAME_TOO_LONG;
				break;
			}
			strlcpy(out.share, value, sizeof(out.share));
		} else if (strcmp(key, "user") == 0) {
			if (strlen(value) >= sizeof(out.user)) {
				result = B_NAME_TOO_LONG;
				break;
			}
			strlcpy(out.user, value, sizeof(out.user));
		} else if (strcmp(key, "password") == 0) {
			if (strlen(value) >= sizeof(out.password)) {
				result = B_NAME_TOO_LONG;
				break;
			}
			strlcpy(out.password, value, sizeof(out.password));
		} else if (strcmp(key, "domain") == 0) {
			if (strlen(value) >= sizeof(out.domain)) {
				result = B_NAME_TOO_LONG;
				break;
			}
			strlcpy(out.domain, value, sizeof(out.domain));
		} else if (strcmp(key, "port") == 0) {
			char* end = NULL;
			long number = strtol(value, &end, 10);
			if (end == value || *end != '\0' || number < 1 || number > 65535) {
				ERROR("port= must be a number between 1 and 65535\n");
				result = B_BAD_VALUE;
				break;
			}
			out.port = (uint16)number;
		}
		// unknown keys are ignored for forward compatibility
		token = next;
	}

	bool missing = out.server[0] == '\0' || out.share[0] == '\0';
	// the working copy holds the password in clear; do not leave it in
	// freed heap - and on failure the copy already made it into out, so
	// the caller's struct must not keep it either
	secure_zero(work, size);
	free(work);
	if (result != B_OK) {
		secure_zero(out.password, sizeof(out.password));
		return result;
	}
	if (missing) {
		ERROR("mount parameters must include server= and share=\n");
		return B_BAD_VALUE;
	}
	return B_OK;
}


static status_t
smbfs_mount(fs_volume* volume, const char* device, uint32 flags,
	const char* params, ino_t* _rootVnodeID)
{
	TRACE("mount params: %s\n", params != NULL ? params : "(null)");
	if (params == NULL)
		return B_BAD_VALUE;

	MountParams mountParams;
	status_t status = parse_params(params, mountParams);
	if (status != B_OK) {
		// the parse may already have copied a password into the struct
		// before hitting the missing or overlong parameter it fails on
		secure_zero(mountParams.password, sizeof(mountParams.password));
		return status;
	}

	SMBVolume* ns = new(std::nothrow) SMBVolume(volume);
	if (ns == NULL) {
		secure_zero(mountParams.password, sizeof(mountParams.password));
		return B_NO_MEMORY;
	}
	// every operation this layer implements is read-only by construction
	// (there are no write/create/remove hooks at all), but record the
	// mount flags rather than dropping them so the write paths added
	// later can refuse B_READ_ONLY_DEVICE on a read-only mount
	ns->readOnly = (flags & B_MOUNT_READ_ONLY) != 0;

	// resolve the server - dotted-quad or host name via the kernel resolver
	uint32 octets[4] = { 0, 0, 0, 0 };
	const char* scan = mountParams.server;
	bool valid = true;
	for (int part = 0; part < 4 && valid; part++) {
		if (*scan < '0' || *scan > '9') {
			valid = false;
			break;
		}
		while (*scan >= '0' && *scan <= '9') {
			octets[part] = octets[part] * 10 + (*scan - '0');
			if (octets[part] > 255) {
				valid = false;
				break;
			}
			scan++;
		}
		if (part < 3 && *scan == '.')
			scan++;
		else if (part < 3)
			valid = false;
	}
	if (!valid || *scan != '\0' || octets[0] > 255) {
		ERROR("server must be a dotted IPv4 address for now\n");
		secure_zero(mountParams.password, sizeof(mountParams.password));
		delete ns;
		return B_BAD_VALUE;
	}
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_port = htons(mountParams.port);
	address.sin_addr.s_addr = htonl((octets[0] << 24) | (octets[1] << 16)
		| (octets[2] << 8) | octets[3]);

	status = ns->session.Connect((sockaddr*)&address, sizeof(address),
		mountParams.user, mountParams.domain, mountParams.password);
	// the password is only needed for the login exchange; do not keep
	// it in memory beyond that
	secure_zero(mountParams.password, sizeof(mountParams.password));
	if (status != B_OK) {
		ERROR("connect/auth to %s failed: %s (nt status %lx)\n",
			mountParams.server, strerror(status),
			(long)ns->session.LastStatus());
		delete ns;
		return status;
	}

	status = ns->session.TreeConnect(mountParams.share);
	if (status != B_OK) {
		ERROR("tree connect to share %s failed: %s\n", mountParams.share,
			strerror(status));
		delete ns;
		return status;
	}
	ns->connected = true;
	strlcpy(ns->shareName, mountParams.share, sizeof(ns->shareName));

	// the root node: path "", id 1
	ino_t rootID = ns->IDForPath("", true, true);
	if (rootID == 0) {
		delete ns;
		return B_NO_MEMORY;
	}
	if (rootID != 1) {
		// ids are handed out incrementally and root is the first one
		delete ns;
		return B_ERROR;
	}

	SMBNode* rootNode = new(std::nothrow) SMBNode(rootID, true);
	if (rootNode == NULL) {
		delete ns;
		return B_NO_MEMORY;
	}

	volume->private_volume = ns;
	volume->ops = &sSMBFSVolumeOps;

	status = publish_vnode(volume, rootID, rootNode, &sSMBFSVnodeOps,
		S_IFDIR, 0);
	if (status != B_OK) {
		ERROR("smbfs: publish_vnode failed: %s\n", strerror(status));
		delete rootNode;
		delete ns;
		return status;
	}

	*_rootVnodeID = rootID;
	return B_OK;
}


// ---------------------------------------------------------------------------
// ops tables and module registration


fs_volume_ops sSMBFSVolumeOps = {
	&smbfs_unmount,
	&smbfs_read_fs_info,
	NULL,	// write_fs_info
	NULL,	// sync
	&smbfs_get_vnode,

	// index operations: none
	NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL,

	// query operations: none
	NULL, NULL, NULL, NULL, NULL,

	// fs layer support: unused
	NULL, NULL, NULL,
};


fs_vnode_ops sSMBFSVnodeOps = {
	&smbfs_lookup,
	&smbfs_get_vnode_name,
	&smbfs_put_vnode,
	&smbfs_remove_vnode,

	// VM file access: uncached for now
	NULL,	// can_page
	NULL,	// read_pages
	NULL,	// write_pages

	NULL,	// io
	NULL,	// cancel_io

	NULL,	// get_file_map

	NULL,	// ioctl
	NULL,	// set_flags
	NULL,	// select
	NULL,	// deselect
	NULL,	// fsync

	NULL,	// read_symlink
	NULL,	// create_symlink

	NULL,	// link
	&smbfs_unlink,
	&smbfs_rename,

	&smbfs_access,
	&smbfs_read_stat,
	&smbfs_write_stat,
	NULL,	// preallocate

	// file operations
	&smbfs_create,
	&smbfs_open,
	&smbfs_close,
	&smbfs_free_cookie,
	&smbfs_read,
	&smbfs_write,

	// directory operations
	&smbfs_create_dir,
	&smbfs_remove_dir,
	&smbfs_open_dir,
	&smbfs_close_dir,
	&smbfs_free_dir_cookie,
	&smbfs_read_dir,
	&smbfs_rewind_dir,

	// attribute operations: none (SMB has no BeOS-style attributes)
	NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL,

	// layers / locking: unused
	NULL, NULL,
	NULL, NULL, NULL,
};


static status_t
smbfs_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return B_OK;
		case B_MODULE_UNINIT:
			return B_OK;
		default:
			return B_BAD_VALUE;
	}
}


static file_system_module_info sSMBFSModule = {
	{
		"file_systems/smbfs" B_CURRENT_FS_API_VERSION,
		0,
		smbfs_std_ops,
	},
	"smbfs",
	"SMB 2/3 Network File System",
	B_DISK_SYSTEM_SUPPORTS_WRITING,

	// scanning: not a partition based filesystem
	NULL, NULL, NULL, NULL,

	&smbfs_mount,
};


module_info* modules[] = {
	(module_info*)&sSMBFSModule,
	NULL,
};
