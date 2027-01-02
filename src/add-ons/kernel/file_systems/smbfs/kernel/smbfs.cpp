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
	NULL,	// unlink
	NULL,	// rename

	&smbfs_access,
	&smbfs_read_stat,
	NULL,	// write_stat
	NULL,	// preallocate

	// file operations
	NULL,	// create
	NULL,	// open
	NULL,	// close
	NULL,	// free_cookie
	NULL,	// read
	NULL,	// write

	// directory operations
	NULL,	// create_dir
	NULL,	// remove_dir
	NULL,	// open_dir
	NULL,	// close_dir
	NULL,	// free_dir_cookie
	NULL,	// read_dir
	NULL,	// rewind_dir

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
