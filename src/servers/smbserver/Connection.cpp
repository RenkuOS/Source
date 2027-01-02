/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "Connection.h"

#include "FileSystemBridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>

#include <sys/stat.h>

#include <vector>


// hard cap on one incoming transport frame. The io sizes offered in
// NEGOTIATE are 64 KiB, so legitimate requests are small; compounding
// can inflate them, but anything past 1 MiB is abuse, not a client
// with real work. Together with the connection limit in smbserver.cpp
// this bounds what an unauthenticated client can make the server
// allocate: four framing bytes can no longer cost megabytes per
// connection at will.
static const size_t kMaxFrameSize = 1024 * 1024;

// receive timeout: drops connections whose clients go silent, so a
// dead or hostile peer cannot pin a thread and a descriptor forever.
// Five minutes is generous -- healthy clients talk far more often.
static const int kReceiveTimeoutSeconds = 300;
static const int kSendTimeoutSeconds = 60;

// per-connection resource bounds. Every tree connect and every open
// file costs memory and, for files, a descriptor; without limits one
// guest opening the same folder in a loop would exhaust the server's
// descriptors and starve every other client. Both numbers are far
// beyond what a real client session uses.
static const size_t kMaxTreesPerConnection = 16;
// the server's whole fd table defaults to 256 entries, and some of
// those are the listener and the system's own: one connection may
// never come close to eating them all. 32 per connection with a 128
// global ceiling keeps one guest from locking everyone else out while
// leaving headroom for the server itself.
static const size_t kMaxOpenFilesPerConnection = 32;
static const int32 kMaxOpenFilesGlobal = 128;
static int32 sOpenFilesGlobalCount = 0;


// one collected directory entry on the way to the wire; file scope
// because gcc 2.95 cannot use function-local types as template
// arguments
struct CollectedEntry {
	BString		name;
	BString		path;
	uint32		size;
};

// stable arbitrary server guid for this implementation
static const uint8 kServerGuid[16] = {
	'R', 'E', 'N', 'K', 'U', 'O', 'S', 'S', 'M', 'B', 0, 0, 0, 0, 0, 1
};

// NTLMSSP signature bytes
static const char kNtlmsspSignature[] = "NTLMSSP";


Connection::Connection(int fd, BPrivate::BShareRegistry* registry)
	:
	fRegistry(registry),
	fNextTreeId(1),
	fNextFileId(1),
	fFd(fd),
	fNegotiated(false),
	fSessionEstablished(false),
	fDialect(0),
	fNextSessionSerial(0x1000)
{
	struct timeval timeout;
	timeout.tv_sec = kReceiveTimeoutSeconds;
	timeout.tv_usec = 0;
	setsockopt(fFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	// a client that stops reading must not hold its thread and slot
	// forever either
	timeout.tv_sec = kSendTimeoutSeconds;
	setsockopt(fFd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}


Connection::~Connection()
{
	for (std::map<uint64, OpenFile>::iterator it = fOpenFiles.begin();
			it != fOpenFiles.end(); ++it) {
		_CloseOpenFile(it->second);
	}
	for (std::map<uint32, TreeConnection>::iterator it = fTrees.begin();
			it != fTrees.end(); ++it) {
		delete it->second.bridge;
	}
	if (fFd >= 0)
		close(fFd);
}


status_t
Connection::_CloseOpenFile(OpenFile& file)
{
	if (file.dirHandle != NULL)
		closedir(file.dirHandle);
	if (file.fileFd >= 0)
		close(file.fileFd);
	if (file.dirHandle != NULL || file.fileFd >= 0)
		atomic_add(&sOpenFilesGlobalCount, -1);
	status_t deleteStatus = B_OK;
	if (file.deleteOnClose && file.writeAccess) {
		// write access was verified when the handle was opened; the
		// path is inside the share because it passed ResolvePath then.
		// failure matters: a non-empty directory must not report a
		// deletion that never happened
		if (file.isDirectory)
			deleteStatus = rmdir(file.absolutePath.String()) == 0 ? B_OK : errno;
		else
			deleteStatus = unlink(file.absolutePath.String()) == 0 ? B_OK : errno;
	}
	file.dirHandle = NULL;
	file.fileFd = -1;
	return deleteStatus;
}


void
Connection::_CloseFilesOfTree(uint32 treeId)
{
	// a tree disconnect invalidates every handle opened through it;
	// clients must not keep reading or writing past the disconnect
	for (std::map<uint64, OpenFile>::iterator it = fOpenFiles.begin();
			it != fOpenFiles.end();) {
		if (it->second.treeId == treeId) {
			_CloseOpenFile(it->second);
			// gcc 2.95's map::erase returns nothing, hence the classic
			// post-increment form instead of the C++11 one
			fOpenFiles.erase(it++);
		} else {
			++it;
		}
	}
}


void
Connection::_CloseAllFilesAndTrees()
{
	for (std::map<uint64, OpenFile>::iterator it = fOpenFiles.begin();
			it != fOpenFiles.end(); ++it) {
		_CloseOpenFile(it->second);
	}
	fOpenFiles.clear();
	for (std::map<uint32, TreeConnection>::iterator it = fTrees.begin();
			it != fTrees.end(); ++it) {
		delete it->second.bridge;
	}
	fTrees.clear();
}


int32
Connection::_ThreadEntry(void* arg)
{
	// the connection slot was already reserved by the accept loop
	// before this thread was spawned
	Connection* self = (Connection*)arg;
	self->Run();
	delete self;
	atomic_add(&gActiveConnections, -1);
	return 0;
}


bool
Connection::_ReadExact(void* buffer, size_t bytes)
{
	uint8* out = (uint8*)buffer;
	size_t done = 0;
	while (done < bytes) {
		ssize_t got = recv(fFd, out + done, bytes - done, 0);
		if (got <= 0)
			return false;
		done += got;
	}
	return true;
}


bool
Connection::_WriteExact(const void* buffer, size_t bytes)
{
	const uint8* in = (const uint8*)buffer;
	size_t done = 0;
	while (done < bytes) {
		ssize_t sent = send(fFd, in + done, bytes - done, MSG_NOSIGNAL);
		if (sent <= 0)
			return false;
		done += sent;
	}
	return true;
}


// DER helper: append a one-byte-length tag wrap. All SPNEGO blobs built
// here stay well under 128 bytes of content, so short-form lengths are
// correct.
static void
der_put_wrap(WireWriter& out, uint8 tag, const uint8* content, size_t size)
{
	out.Put(&tag, 1);
	uint8 len = (uint8)size;
	out.Put(&len, 1);
	out.Put(content, size);
}



// MARK: tree connect

void
Connection::_HandleTreeConnect(const uint8* body, size_t size, uint64 sessionId,
	WireWriter& response, uint32& statusInOut, uint32& treeIdOut)
{
	statusInOut = NT_STATUS_BAD_NETWORK_NAME;
	treeIdOut = 0;

	if (size < 8)
		return;
	uint16 pathOffset = get_le16(body + 4);
	uint16 pathLength = get_le16(body + 6);
	if (pathOffset < SMB2_HEADER_SIZE
		|| (size_t)(pathOffset - SMB2_HEADER_SIZE) + pathLength > size) {
		statusInOut = NT_STATUS_INVALID_PARAMETER;
		return;
	}

	BString pathUtf8;
	if (!FileSystemBridge::Utf16ToUtf8(body + (pathOffset - SMB2_HEADER_SIZE),
			pathLength, pathUtf8)) {
		statusInOut = NT_STATUS_INVALID_PARAMETER;
		return;
	}

	// the path is \\server\share; only the final component matters --
	// clients may canonicalise the server part however they like
	int32 lastBackslash = pathUtf8.FindLast('\\');
	if (lastBackslash < 0)
		lastBackslash = pathUtf8.FindLast('/');
	BString shareName;
	if (lastBackslash >= 0)
		shareName = pathUtf8.String() + lastBackslash + 1;
	else
		shareName = pathUtf8;
	if (shareName.Length() == 0)
		return;

	BPrivate::BShareInfo info;
	if (fRegistry->GetShare(shareName.String(), info) != B_OK)
		return;

	// all sessions are guest sessions for now; a share that does not
	// allow guests is therefore unreachable until real auth lands
	if (!info.guestAccess) {
		statusInOut = NT_STATUS_ACCESS_DENIED;
		return;
	}

	struct stat st;
	if (stat(info.path.String(), &st) != 0 || !S_ISDIR(st.st_mode))
		return;

	FileSystemBridge* bridge = new(std::nothrow) FileSystemBridge(info.path.String());
	if (bridge == NULL) {
		statusInOut = NT_STATUS_INSUFFICIENT_RESOURCES;
		return;
	}

	if (fTrees.size() >= kMaxTreesPerConnection) {
		delete bridge;
		statusInOut = NT_STATUS_INSUFFICIENT_RESOURCES;
		return;
	}

	uint32 treeId = fNextTreeId++;
	TreeConnection tree;
	tree.bridge = bridge;
	tree.writeAccess = info.writeAccess;
	fTrees[treeId] = tree;
	treeIdOut = treeId;
	statusInOut = NT_STATUS_SUCCESS;

	// MS-SMB2 2.2.10: structure size 16, share type, flags, capabilities,
	// maximal access
	response.Put16(16);
	response.Put8(1); // share type: disk
	response.Put8(0); // reserved
	response.Put32(0); // share flags
	response.Put32(0); // capabilities
	response.Put32(0x001f01ff); // maximal access: full, pragmatically
}


// MARK: create

void
Connection::_HandleCreate(const uint8* body, size_t size, uint32 treeId,
	WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;

	std::map<uint32, TreeConnection>::iterator treeIt = fTrees.find(treeId);
	if (treeIt == fTrees.end()) {
		statusInOut = NT_STATUS_NETWORK_NAME_DELETED;
		return;
	}

	if (size < 56)
		return;
	// MS-SMB2 2.2.13 layout: two u64s (create flags, reserved) sit at
	// 8..23, so the access mask is at 24 and the small fields follow at
	// 36/40/44/46 -- the layout is dense, there is no padding anywhere
	uint32 desiredAccess = get_le32(body + 24);
	uint32 createDisposition = get_le32(body + 36);
	uint32 createOptions = get_le32(body + 40);
	uint16 nameOffset = get_le16(body + 44);
	uint16 nameLength = get_le16(body + 46);

	BString relativeUtf8;
	if (nameLength > 0) {
		if (nameOffset < SMB2_HEADER_SIZE
			|| (size_t)(nameOffset - SMB2_HEADER_SIZE) + nameLength > size) {
			return;
		}
		if (!FileSystemBridge::Utf16ToUtf8(body + (nameOffset - SMB2_HEADER_SIZE),
				nameLength, relativeUtf8)) {
			return;
		}
	}

	BString absolute;
	status_t resolve = treeIt->second.bridge->ResolvePath(relativeUtf8.String(),
		absolute);
	if (resolve != B_OK) {
		statusInOut = NT_STATUS_OBJECT_NAME_NOT_FOUND;
		return;
	}

	if (fOpenFiles.size() >= kMaxOpenFilesPerConnection) {
		statusInOut = NT_STATUS_INSUFFICIENT_RESOURCES;
		return;
	}

	struct stat st;
	bool exists = stat(absolute.String(), &st) == 0;

	// write intent: either explicitly requested access or a disposition
	// that creates or truncates
	bool writeIntent = (desiredAccess & (SMB2_FILE_WRITE_DATA_ACCESS
			| 0x00000004 // FILE_APPEND_DATA
			| 0x40000000 // GENERIC_WRITE
			| 0x10000000)) != 0 // GENERIC_ALL
		|| createDisposition != SMB2_FILE_OPEN;
	if (writeIntent && !treeIt->second.writeAccess) {
		statusInOut = NT_STATUS_MEDIA_WRITE_PROTECTED;
		return;
	}

	// delete-on-close is how SMB clients delete at all; it is a write
	// operation in disguise, so it requires write access just like
	// creating or truncating does
	bool deleteOnClose = (createOptions & 0x00001000) != 0;
		// SMB2_FILE_DELETE_ON_CLOSE
	if (deleteOnClose && !treeIt->second.writeAccess) {
		statusInOut = NT_STATUS_MEDIA_WRITE_PROTECTED;
		return;
	}
	if (deleteOnClose && absolute == treeIt->second.bridge->RootPath()) {
		// an empty name opens the root of the share; deleting it would
		// unshare the folder by destroying it, which no client may ever
		// do through this protocol
		statusInOut = NT_STATUS_ACCESS_DENIED;
		return;
	}

	bool wantDirectory = (createOptions & SMB2_FILE_DIRECTORY_FILE_OPTION) != 0;
	bool wantFile = (createOptions & SMB2_FILE_NON_DIRECTORY_FILE_OPTION) != 0;

	// dispositions, MS-SMB2 2.2.13 semantics. createAction reports back
	// what actually happened
	uint32 createAction = 1; // FILE_OPENED
	bool mustCreate = false;
	bool mustTruncate = false;
	switch (createDisposition) {
		case 0: // FILE_SUPERSEDE
			mustTruncate = exists;
			mustCreate = !exists;
			createAction = exists ? 0 : 2;
			break;
		case SMB2_FILE_OPEN:
			if (!exists) {
				statusInOut = NT_STATUS_OBJECT_NAME_NOT_FOUND;
				return;
			}
			createAction = 1;
			break;
		case 2: // FILE_CREATE
			if (exists) {
				statusInOut = NT_STATUS_OBJECT_NAME_COLLISION;
				return;
			}
			mustCreate = true;
			createAction = 2;
			break;
		case SMB2_FILE_OPEN_IF:
			mustCreate = !exists;
			createAction = exists ? 1 : 2;
			break;
		case 4: // FILE_OVERWRITE
			if (!exists) {
				statusInOut = NT_STATUS_OBJECT_NAME_NOT_FOUND;
				return;
			}
			mustTruncate = true;
			createAction = 3;
			break;
		case 5: // FILE_OVERWRITE_IF
			mustTruncate = exists;
			mustCreate = !exists;
			createAction = exists ? 3 : 2;
			break;
		default:
			statusInOut = NT_STATUS_INVALID_PARAMETER;
			return;
	}

	OpenFile opened;
	opened.writeAccess = treeIt->second.writeAccess;
	opened.dirHandle = NULL;
	opened.fileFd = -1;
	opened.absolutePath = absolute;
	opened.treeId = treeId;
	opened.deleteOnClose = deleteOnClose;
	opened.entriesScanned = 0;
	opened.entriesEmitted = 0;

	// reserve a place in the global descriptor budget before anything
	// touches the disk. atomic_add returns the value before the
	// addition, so reaching the ceiling means this reservation is one
	// too many and goes back at once; every failure path before the
	// store hands it back too, and once the handle is in fOpenFiles the
	// place belongs to it until _CloseOpenFile() releases it. reserving
	// first and checking the result is what keeps concurrent CREATEs
	// from all passing the check at once -- the accept loop counts
	// connections the same way. this must run before mustCreate: a
	// create that makes the file and is then refused for the limit
	// leaves the object on disk, and the client's FILE_CREATE retry
	// collides with it instead of succeeding
	if (atomic_add(&sOpenFilesGlobalCount, 1) >= kMaxOpenFilesGlobal) {
		atomic_add(&sOpenFilesGlobalCount, -1);
		statusInOut = NT_STATUS_INSUFFICIENT_RESOURCES;
		return;
	}

	if (mustCreate) {
		if (wantDirectory) {
			if (mkdir(absolute.String(), 0755) != 0) {
				// a full disk is not a permission problem; the client
				// stops retrying a write that can never succeed
				statusInOut = errno == ENOSPC
					? NT_STATUS_DISK_FULL : NT_STATUS_ACCESS_DENIED;
				atomic_add(&sOpenFilesGlobalCount, -1);
				return;
			}
			exists = stat(absolute.String(), &st) == 0;
		} else {
			int created = ::open(absolute.String(),
				O_WRONLY | O_CREAT | O_EXCL, 0644);
			if (created < 0) {
				statusInOut = errno == ENOSPC
					? NT_STATUS_DISK_FULL : NT_STATUS_ACCESS_DENIED;
				atomic_add(&sOpenFilesGlobalCount, -1);
				return;
			}
			// close and let the regular open path below attach the fd
			// with the right access mode -- creation only needed the
			// exclusive-create semantics
			close(created);
			exists = stat(absolute.String(), &st) == 0;
		}
	}
	if (!exists) {
		statusInOut = NT_STATUS_OBJECT_NAME_NOT_FOUND;
		atomic_add(&sOpenFilesGlobalCount, -1);
		return;
	}

	opened.isDirectory = S_ISDIR(st.st_mode);

	if (wantDirectory && !opened.isDirectory) {
		statusInOut = NT_STATUS_NOT_A_DIRECTORY;
		if (opened.fileFd >= 0)
			close(opened.fileFd);
		atomic_add(&sOpenFilesGlobalCount, -1);
		return;
	}
	if (wantFile && opened.isDirectory) {
		statusInOut = NT_STATUS_FILE_IS_A_DIRECTORY;
		if (opened.fileFd >= 0)
			close(opened.fileFd);
		atomic_add(&sOpenFilesGlobalCount, -1);
		return;
	}

	if (opened.isDirectory) {
		opened.dirHandle = opendir(absolute.String());
		if (opened.dirHandle == NULL) {
			statusInOut = NT_STATUS_ACCESS_DENIED;
			atomic_add(&sOpenFilesGlobalCount, -1);
			return;
		}
	} else if (opened.fileFd < 0) {
		// GENERIC_READ/GENERIC_ALL imply read access just as much as
		// FILE_READ_DATA does; missing that would hand out handles that
		// open but can never be read
		bool readAccess = (desiredAccess & (SMB2_FILE_READ_DATA_ACCESS
				| 0x80000000 // GENERIC_READ
				| 0x10000000)) != 0; // GENERIC_ALL
		int flags;
		if (writeIntent && !readAccess)
			flags = O_WRONLY;
		else if (writeIntent)
			flags = O_RDWR;
		else
			flags = O_RDONLY;
		if (mustTruncate)
			flags |= O_TRUNC;
		opened.fileFd = ::open(absolute.String(), flags);
		if (opened.fileFd < 0) {
			statusInOut = NT_STATUS_ACCESS_DENIED;
			atomic_add(&sOpenFilesGlobalCount, -1);
			return;
		}
	}

	uint64 fileId = fNextFileId++;
	fOpenFiles[fileId] = opened;
	statusInOut = NT_STATUS_SUCCESS;

	// MS-SMB2 2.2.14: structure size 89
	response.Put16(89);
	response.Put8(0); // oplock level: none
	response.Put8(0); // flags
	response.Put32(createAction);
	response.Put64(FileSystemBridge::UnixToNtTime(st.st_mtime)); // creation
		// time: no birth time in POSIX stat; mtime is the honest fallback
	response.Put64(FileSystemBridge::UnixToNtTime(st.st_atime));
	response.Put64(FileSystemBridge::UnixToNtTime(st.st_mtime));
	response.Put64(FileSystemBridge::UnixToNtTime(st.st_mtime)); // change time
	response.Put64((uint64)st.st_size); // allocation size, approximate
	response.Put64((uint64)st.st_size); // end of file
	const char* leaf = strrchr(absolute.String(), '/');
	leaf = leaf != NULL ? leaf + 1 : absolute.String();
	response.Put32(FileSystemBridge::AttributesFor(st, leaf));
	response.Put32(0); // reserved2
	response.Put64(0); // persistent file id: no durability claims yet
	response.Put64(fileId); // volatile file id
	response.Put32(0); // create contexts offset
	response.Put32(0); // create contexts length
}


// MARK: close

void
Connection::_HandleClose(const uint8* body, size_t size, uint32 treeId,
	WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;
	if (size < 24)
		return;

	uint64 volatileId = get_le64(body + 16);
	std::map<uint64, OpenFile>::iterator it = fOpenFiles.find(volatileId);
	if (it == fOpenFiles.end() || it->second.treeId != treeId)
		return;
	status_t deleteStatus = _CloseOpenFile(it->second);
	fOpenFiles.erase(it);
	if (deleteStatus != B_OK) {
		statusInOut = deleteStatus == ENOTEMPTY
			? NT_STATUS_DIRECTORY_NOT_EMPTY : NT_STATUS_ACCESS_DENIED;
	} else {
		statusInOut = NT_STATUS_SUCCESS;
	}

	// MS-SMB2 2.2.16: structure size 60, attributes optional -- zeroed
	response.Put16(60);
	response.Put16(0); // reserved
	for (int i = 0; i < 56 / 4; i++)
		response.Put32(0);
}




// MARK: write

void
Connection::_HandleWrite(const uint8* body, size_t size, uint32 treeId,
	WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;
	// MS-SMB2 2.2.21: fixed part 48 bytes, data where DataOffset says
	if (size < 48)
		return;

	uint16 dataOffset = get_le16(body + 2);
	uint32 length = get_le32(body + 4);
	uint64 offset = get_le64(body + 8);
	uint64 volatileId = get_le64(body + 24);

	std::map<uint64, OpenFile>::iterator it = fOpenFiles.find(volatileId);
	if (it == fOpenFiles.end() || it->second.treeId != treeId)
		return;
	OpenFile& open = it->second;
	if (open.isDirectory) {
		statusInOut = NT_STATUS_FILE_IS_A_DIRECTORY;
		return;
	}
	if (!open.writeAccess) {
		statusInOut = NT_STATUS_MEDIA_WRITE_PROTECTED;
		return;
	}

	if (dataOffset < SMB2_HEADER_SIZE || dataOffset > SMB2_HEADER_SIZE + size
		|| (size_t)(dataOffset - SMB2_HEADER_SIZE) + length > size) {
		statusInOut = NT_STATUS_INVALID_PARAMETER;
		return;
	}
	if (length > 1024 * 1024) {
		statusInOut = NT_STATUS_INVALID_PARAMETER;
		return;
	}

	const uint8* data = body + (dataOffset - SMB2_HEADER_SIZE);
	ssize_t written = pwrite(open.fileFd, data, length, (off_t)offset);
	if (written < 0) {
		// the client deserves the real failure class: a full disk is
		// not a permission problem, and the difference decides whether
		// it retries or gives up
		if (errno == ENOSPC)
			statusInOut = NT_STATUS_DISK_FULL;
		else if (errno == EACCES || errno == EROFS)
			statusInOut = NT_STATUS_MEDIA_WRITE_PROTECTED;
		else
			statusInOut = NT_STATUS_UNEXPECTED_IO_ERROR;
		return;
	}

	statusInOut = NT_STATUS_SUCCESS;

	// MS-SMB2 2.2.22: structure size 17
	response.Put16(17);
	response.Put16(0); // reserved
	response.Put32((uint32)written);
	response.Put32(0); // remaining
	response.Put16(0); // channel info offset
	response.Put16(0); // channel info length
}


// MARK: flush

void
Connection::_HandleFlush(const uint8* body, size_t size, uint32 treeId,
	WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;
	if (size < 24)
		return;
	uint64 volatileId = get_le64(body + 16);
	std::map<uint64, OpenFile>::iterator it = fOpenFiles.find(volatileId);
	if (it == fOpenFiles.end() || it->second.treeId != treeId)
		return;
	// FLUSH is the client's durability contract: reporting success when
	// the disk never confirmed the write would be lying
	if (!it->second.isDirectory && it->second.fileFd >= 0
		&& fsync(it->second.fileFd) != 0) {
		statusInOut = NT_STATUS_UNEXPECTED_IO_ERROR;
		return;
	}
	statusInOut = NT_STATUS_SUCCESS;

	response.Put16(4); // structure size
	response.Put16(0); // reserved
}

// MARK: read

void
Connection::_HandleRead(const uint8* body, size_t size, uint32 treeId,
	WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;
	// MS-SMB2 2.2.19: the fixed part is 48 bytes
	if (size < 48)
		return;

	uint32 length = get_le32(body + 4);
	uint64 offset = get_le64(body + 8);
	uint64 volatileId = get_le64(body + 24);
		// file id pair at 16..31, volatile half at 24

	std::map<uint64, OpenFile>::iterator it = fOpenFiles.find(volatileId);
	if (it == fOpenFiles.end() || it->second.treeId != treeId)
		return;
	OpenFile& open = it->second;
	if (open.isDirectory) {
		statusInOut = NT_STATUS_FILE_IS_A_DIRECTORY;
		return;
	}

	// never return more than NEGOTIATE advertised as MaxReadSize: the
	// client sizes its receive expectations by what was offered, and
	// oversized answers also multiply inside compounded frames
	if (length > 65536)
		length = 65536;

	uint8* buffer = (uint8*)malloc(length == 0 ? 1 : length);
	if (buffer == NULL) {
		statusInOut = NT_STATUS_INSUFFICIENT_RESOURCES;
		return;
	}
	ssize_t bytesRead = pread(open.fileFd, buffer, length, (off_t)offset);
	if (bytesRead < 0) {
		free(buffer);
		if ((uint64)lseek(open.fileFd, 0, SEEK_END) <= offset)
			statusInOut = NT_STATUS_END_OF_FILE;
		else
			statusInOut = NT_STATUS_INVALID_PARAMETER;
		return;
	}
	if (bytesRead == 0 && length > 0) {
		free(buffer);
		statusInOut = NT_STATUS_END_OF_FILE;
		return;
	}

	statusInOut = NT_STATUS_SUCCESS;

	// MS-SMB2 2.2.20: structure size 17, data offset measured from the
	// header start -- 64 header + 16 fixed response bytes
	response.Put16(17);
	response.Put8(SMB2_HEADER_SIZE + 16);
	response.Put8(0); // reserved
	response.Put32((uint32)bytesRead);
	response.Put32(0); // data remaining
	response.Put32(0); // reserved2
	response.Put(buffer, (size_t)bytesRead);
	free(buffer);
}


// MARK: query info

void
Connection::_HandleQueryInfo(const uint8* body, size_t size, uint32 treeId,
	WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;
	if (size < 40)
		return;

	uint8 infoType = body[2];
	uint8 infoClass = body[3];
	uint32 outputBufferLength = get_le32(body + 4);
	uint64 volatileId = get_le64(body + 32);
		// file id pair at 24..39

	if (infoType != 0x01) { // file information; volume/security later
		statusInOut = NT_STATUS_NOT_SUPPORTED;
		return;
	}

	std::map<uint64, OpenFile>::iterator it = fOpenFiles.find(volatileId);
	if (it == fOpenFiles.end() || it->second.treeId != treeId)
		return;
	OpenFile& open = it->second;

	struct stat st;
	if (stat(open.absolutePath.String(), &st) != 0) {
		statusInOut = NT_STATUS_OBJECT_NAME_NOT_FOUND;
		return;
	}
	const char* leaf = strrchr(open.absolutePath.String(), '/');
	leaf = leaf != NULL ? leaf + 1 : open.absolutePath.String();

	WireWriter info;
	size_t expected = 0;
	if (infoClass == SMB2_FILE_BASIC_INFORMATION
		|| infoClass == SMB2_FILE_ALL_INFORMATION) {
		// MS-FSCC 2.4.7: four times, attributes, reserved -- 40 bytes
		info.Put64(FileSystemBridge::UnixToNtTime(st.st_mtime));
		info.Put64(FileSystemBridge::UnixToNtTime(st.st_atime));
		info.Put64(FileSystemBridge::UnixToNtTime(st.st_mtime));
		info.Put64(FileSystemBridge::UnixToNtTime(st.st_mtime));
		info.Put32(FileSystemBridge::AttributesFor(st, leaf));
		info.Put32(0);
	}
	if (infoClass == SMB2_FILE_STANDARD_INFORMATION
		|| infoClass == SMB2_FILE_ALL_INFORMATION) {
		// MS-FSCC 2.4.38: allocation, eof, links, delete pending,
		// directory flag, reserved -- 24 bytes
		info.Put64((uint64)st.st_size);
		info.Put64((uint64)st.st_size);
		info.Put32((uint32)st.st_nlink);
		info.Put8(0);
		info.Put8(S_ISDIR(st.st_mode) ? 1 : 0);
		info.Put16(0);
	}
	if (infoClass == SMB2_FILE_ALL_INFORMATION) {
		// MS-FSCC 2.4.2 continues: internal, ea, access, position, mode,
		// alignment, name length, then the UTF-16 name itself
		info.Put64((uint64)st.st_ino); // internal information: index number
		info.Put32(0); // ea size
		info.Put32(0x001f01ff); // access flags, pragmatically full
		info.Put64(0); // current byte offset
		info.Put32(0); // mode
		info.Put32(0); // alignment requirement
		std::string utf16;
		FileSystemBridge::Utf8ToUtf16(leaf, utf16);
		info.Put32((uint32)utf16.size());
		info.Put((const uint8*)utf16.data(), utf16.size());
	}

	if (info.Size() == 0) {
		statusInOut = NT_STATUS_NOT_SUPPORTED;
		return;
	}
	expected = info.Size();
	if (expected > outputBufferLength) {
		// the honest partial-answer rules are fiddly; clients size their
		// buffers generously in practice, so treat a short buffer as the
		// caller's problem. INFO_LENGTH_MISMATCH rather than
		// BUFFER_OVERFLOW because nothing was written at all -- the
		// latter would tell the client it holds a partial answer
		statusInOut = NT_STATUS_INFO_LENGTH_MISMATCH;
		return;
	}

	statusInOut = NT_STATUS_SUCCESS;

	response.Put16(9); // structure size
	response.Put16((uint16)(SMB2_HEADER_SIZE + 8)); // output buffer offset
	size_t lengthPos = response.Size();
	response.Put32(0); // output buffer length: a u32, patched below
	size_t blobStart = response.Size();
	response.Put(info.Data(), info.Size());
	response.SetAt32(lengthPos, (uint32)(response.Size() - blobStart));
	(void)expected;
}

// MARK: query directory

void
Connection::_FillDirEntry(WireWriter& out, uint8 infoClass, const char* name,
	const char* absolutePath, uint32& entrySizeOut)
{
	// lstat, not stat: a symlink inside the share must expose its own
	// metadata, never the size and dates of a target outside the share
	struct stat st;
	bool haveStat = lstat(absolutePath, &st) == 0;
	if (!haveStat)
		memset(&st, 0, sizeof(st));

	std::string utf16;
	FileSystemBridge::Utf8ToUtf16(name, utf16);
	size_t nameBytes = utf16.size();

	bool withFileId = infoClass == SMB2_FILE_ID_BOTH_DIRECTORY_INFORMATION;
	size_t fixed = withFileId ? 104 : 94;

	entrySizeOut = 0;

	// the fixed part is built on the stack and appended wholesale:
	// writing into the writer's buffer directly would escape its
	// failure tracking, the same hazard the skeleton hardening removed
	uint8 fixedBuffer[104];
	memset(fixedBuffer, 0, sizeof(fixedBuffer));
	put_le64(fixedBuffer + 8, FileSystemBridge::UnixToNtTime(st.st_mtime));
		// creation time: no birth time in POSIX stat, mtime fallback
	put_le64(fixedBuffer + 16, FileSystemBridge::UnixToNtTime(st.st_atime));
	put_le64(fixedBuffer + 24, FileSystemBridge::UnixToNtTime(st.st_mtime));
	put_le64(fixedBuffer + 32, FileSystemBridge::UnixToNtTime(st.st_mtime));
	put_le64(fixedBuffer + 40, (uint64)st.st_size); // end of file
	put_le64(fixedBuffer + 48, (uint64)st.st_size); // allocation
	put_le32(fixedBuffer + 56, FileSystemBridge::AttributesFor(st, name));
	put_le32(fixedBuffer + 60, (uint32)nameBytes);
	// ea size at 64, short name at 68..93 stay zero: no 8.3 aliases
	if (withFileId)
		put_le64(fixedBuffer + 96, (uint64)st.st_ino);
	if (!out.Put(fixedBuffer, fixed))
		return;
	if (!out.Put((const uint8*)utf16.data(), nameBytes))
		return;

	entrySizeOut = (uint32)(fixed + nameBytes);
}


void
Connection::_HandleQueryDirectory(const uint8* body, size_t size,
	uint32 treeId, WireWriter& response, uint32& statusInOut)
{
	statusInOut = NT_STATUS_INVALID_PARAMETER;
	if (size < 32)
		return;

	uint8 infoClass = body[2];
	uint8 flags = body[3];
	uint64 volatileId = get_le64(body + 16);
		// the file id is a 16 byte pair at 8..23; the volatile half is
		// what this server hands out, sitting at offset 16
	uint16 patternOffset = get_le16(body + 24);
	uint16 patternLength = get_le16(body + 26);
	uint32 outputBufferLength = get_le32(body + 28);

	if (infoClass != SMB2_FILE_BOTH_DIRECTORY_INFORMATION
		&& infoClass != SMB2_FILE_ID_BOTH_DIRECTORY_INFORMATION) {
		statusInOut = NT_STATUS_NOT_SUPPORTED;
		return;
	}

	std::map<uint64, OpenFile>::iterator it = fOpenFiles.find(volatileId);
	if (it == fOpenFiles.end() || it->second.treeId != treeId
		|| !it->second.isDirectory) {
		return;
	}
	OpenFile& open = it->second;

	BString patternUtf8;
	if (patternLength > 0) {
		if (patternOffset < SMB2_HEADER_SIZE
			|| (size_t)(patternOffset - SMB2_HEADER_SIZE) + patternLength > size) {
			return;
		}
		if (!FileSystemBridge::Utf16ToUtf8(body + (patternOffset - SMB2_HEADER_SIZE),
				patternLength, patternUtf8)) {
			return;
		}
	}
	if (patternUtf8.Length() == 0)
		patternUtf8 = "*";

	if ((flags & SMB2_RESTART_SCANS) != 0 || patternUtf8 != open.pattern) {
		rewinddir(open.dirHandle);
		open.pattern = patternUtf8;
	}

	size_t cap = outputBufferLength;
	if (cap > 64 * 1024)
		cap = 64 * 1024;

	// collection pass: gather the entries that fit this response. The
	// directory stream position is transactional thanks to telldir --
	// an entry that no longer fits is pushed back by seekdir, so the
	// next QUERY_DIRECTORY call sees it first.
	std::vector<CollectedEntry> collected;
	size_t accumulated = 0;

	while (true) {
		long position = telldir(open.dirHandle);
		struct dirent* ent = readdir(open.dirHandle);
		if (ent == NULL)
			break;
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		if (!FileSystemBridge::NameMatchesPattern(ent->d_name, open.pattern))
			continue;

		BString childPath;
		childPath << open.absolutePath << '/' << ent->d_name;

		WireWriter probe;
		uint32 entrySize = 0;
		_FillDirEntry(probe, infoClass, ent->d_name, childPath.String(),
			entrySize);
		uint32 padded = (entrySize + 7) & ~7u;

		if (accumulated + padded > cap && !collected.empty()) {
			seekdir(open.dirHandle, position);
			break;
		}
		if (entrySize > cap && collected.empty()) {
			// even the very first entry cannot fit the offered buffer
			statusInOut = NT_STATUS_BUFFER_OVERFLOW;
			seekdir(open.dirHandle, position);
			return;
		}

		CollectedEntry item;
		item.name = ent->d_name;
		item.path = childPath;
		item.size = entrySize;
		collected.push_back(item);
		accumulated += padded;

		if ((flags & SMB2_RETURN_SINGLE_ENTRY) != 0)
			break;
	}

	if (collected.empty()) {
		// end of the listing, or a pattern that matches nothing: both
		// are NO_MORE_FILES after at least one successful page, and also
		// on the first call -- clients treat the two cases alike
		statusInOut = NT_STATUS_NO_MORE_FILES;
		return;
	}

	// serialisation pass: entries are 8-byte aligned, NextEntryOffset
	// points from one entry start to the next, zero in the last
	WireWriter entries;
	for (size_t i = 0; i < collected.size(); i++) {
		size_t entryStart = entries.Size();
		uint32 entrySize = 0;
		_FillDirEntry(entries, infoClass, collected[i].name.String(),
			collected[i].path.String(), entrySize);
		uint32 padded = (entrySize + 7) & ~7u;
		if (i + 1 < collected.size()) {
			entries.SetAt32(entryStart, padded);
			entries.PutZero(padded - entrySize);
		} else {
			// last entry: offset stays zero, no padding is emitted
		}
	}
	if (entries.Failed()) {
		// out of memory mid-serialisation: better one clean error than
		// a write through a dead pointer
		statusInOut = NT_STATUS_INSUFFICIENT_RESOURCES;
		return;
	}

	statusInOut = NT_STATUS_SUCCESS;

	response.Put16(9); // structure size
	response.Put16((uint16)(SMB2_HEADER_SIZE + 8)); // output buffer offset
	size_t lengthPos = response.Size();
	response.Put32(0); // output buffer length: a u32, patched below
	size_t blobStart = response.Size();
	response.Put(entries.Data(), entries.Size());
	response.SetAt32(lengthPos, (uint32)(response.Size() - blobStart));
}

void
Connection::_AppendSpnegoInitialBlob(WireWriter& response)
{
	// GSS-API InitialContextToken: SPNEGO NegTokenInit advertising only
	// the NTLMSSP mechanism (1.3.6.1.4.1.311.2.2.10)
	static const uint8 spnegoOid[] = { 0x06, 0x06, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x02 };
	static const uint8 ntlmOid[] = { 0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01,
		0x82, 0x37, 0x02, 0x02, 0x0a };

	WireWriter mechList;
	mechList.Put(ntlmOid, sizeof(ntlmOid));
	WireWriter mechTypes;
	der_put_wrap(mechTypes, 0x30, mechList.Data(), mechList.Size());
	WireWriter mechTypesCtx;
	der_put_wrap(mechTypesCtx, 0xa0, mechTypes.Data(), mechTypes.Size());
	WireWriter negTokenInit;
	der_put_wrap(negTokenInit, 0x30, mechTypesCtx.Data(), mechTypesCtx.Size());
	WireWriter negTokenInitCtx;
	der_put_wrap(negTokenInitCtx, 0xa0, negTokenInit.Data(), negTokenInit.Size());

	WireWriter content;
	content.Put(spnegoOid, sizeof(spnegoOid));
	content.Put(negTokenInitCtx.Data(), negTokenInitCtx.Size());
	der_put_wrap(response, 0x60, content.Data(), content.Size());
}


void
Connection::_AppendSpnegoResponseToken(WireWriter& response, const uint8* token,
	size_t tokenSize, uint8 state)
{
	// SPNEGO NegTokenResp: negState + optional responseToken
	WireWriter inner;
	uint8 stateBytes[3] = { 0x0a, 0x01, state };
	der_put_wrap(inner, 0xa0, stateBytes, sizeof(stateBytes));
	if (tokenSize > 0) {
		WireWriter octetString;
		der_put_wrap(octetString, 0x04, token, tokenSize);
		WireWriter tokenCtx;
		der_put_wrap(tokenCtx, 0xa2, octetString.Data(), octetString.Size());
		inner.Put(tokenCtx.Data(), tokenCtx.Size());
	}
	WireWriter sequence;
	der_put_wrap(sequence, 0x30, inner.Data(), inner.Size());
	der_put_wrap(response, 0xa1, sequence.Data(), sequence.Size());
}


void
Connection::_AppendNtlmChallenge(WireWriter& response, uint32 clientFlags)
{
	// NTLMSSP CHALLENGE (type 2) with a random server challenge and the
	// server name in the target info. Verification of the client's
	// answer is the auth PR's job; this structure is final.
	uint8 challenge[8];
	{
		int randomFd = open("/dev/urandom", O_RDONLY);
		if (randomFd >= 0) {
			ssize_t got = read(randomFd, challenge, sizeof(challenge));
			close(randomFd);
			if (got != (ssize_t)sizeof(challenge)) {
				// urandom is never expected to fail; a partial read is
				// padded rather than fatal, the challenge only needs to
				// not repeat predictably
				for (size_t i = 0; i < sizeof(challenge); i++)
					challenge[i] ^= (uint8)(system_time() >> (i * 8));
			}
		} else {
			for (size_t i = 0; i < sizeof(challenge); i++)
				challenge[i] = (uint8)(system_time() >> (i * 8));
		}
	}

	const char* serverName = "RENKUOS";
	uint16 nameLen = (uint16)(strlen(serverName) * 2);

	// layout: fixed part through the target-info fields is 48 bytes,
	// the version field occupies 48-55, so the target-info payload
	// starts at 56. Target name is left empty, which the format permits.
	uint16 avSize = 2 + 2 + nameLen + 4;
	uint32 targetInfoOffset = 56;

	WireWriter token;
	token.Put((const uint8*)kNtlmsspSignature, 8);
		// includes the terminator byte the signature is defined with
	token.Put32(2); // message type
	// target name: empty, offset harmless
	token.Put16(0);
	token.Put16(0);
	token.Put32(targetInfoOffset);
	uint32 flags = 0x00000001 // NEGOTIATE_UNICODE
		| 0x00000200 // NEGOTIATE_NTLM
		| 0x00080000 // NEGOTIATE_EXTENDED_SESSION_SECURITY
		| 0x00020000 // TARGET_TYPE_SERVER
		| 0x00800000 // NEGOTIATE_TARGET_INFO
		| 0x02000000; // NEGOTIATE_VERSION
	// the key-size and key-exchange bits are negotiated: clients that
	// offer them expect them echoed (modern NTLM acceptors hard-require
	// 128-bit), servers that never seal are still free to agree, since
	// the bits only constrain the session-key derivation we do not use
	// for signing yet
	flags |= clientFlags & (0x20000000 // NEGOTIATE_128
		| 0x80000000 // NEGOTIATE_56
		| 0x40000000 // NEGOTIATE_KEY_EXCH
		| 0x00000010 // NEGOTIATE_SIGN
		| 0x00008000); // NEGOTIATE_ALWAYS_SIGN
	// the sign bits are echoed as well: the client must be able to sign
	// the final SESSION_SETUP (MS-SMB2 signs it even when signing is not
	// otherwise enforced). Verifying those signatures is a later PR; the
	// skeleton accepts them unchecked, which the header's zero signature
	// field already reflects on the response side
	token.Put32(flags);
	token.Put(challenge, 8);
	token.PutZero(8); // reserved
	token.Put16(avSize);
	token.Put16(avSize);
	token.Put32(targetInfoOffset);
	// version: major(1) minor(1) build(2) reserved(3) revision(1) --
	// 10.0.0 build 0, revision 15
	token.Put16(10); // major 10, minor 0
	token.Put16(0); // build 0
	uint8 revisionBytes[4] = { 0, 0, 0, 0x0f };
	token.Put(revisionBytes, 4);
	// target info: MsvAvNbComputerName + utf16 name + MsvAvEOL
	token.Put16(0x0001);
	token.Put16(nameLen);
	for (const char* c = serverName; *c != '\0'; c++)
		token.Put16((unsigned char)*c);
	token.Put32(0);

	_AppendSpnegoResponseToken(response, token.Data(), token.Size(), 1);
		// accept-incomplete
}


void
Connection::_WriteResponseHeader(WireWriter& response, uint16 command,
	uint32 status, uint64 messageId, uint32 treeId, uint64 sessionId, uint16 credits)
{
	// written sequentially rather than into the buffer directly: every
	// byte then goes through the writer's own failure tracking, and
	// nothing ever writes next to the allocation
	uint32 protocol = SMB2_PROTOCOL_ID;
	uint8 bytes[4];
	put_le32(bytes, protocol);
	response.Put(bytes, 4);
	response.Put16(SMB2_HEADER_SIZE);
	response.Put16(0); // credit charge
	response.Put32(status);
	response.Put16(command);
	response.Put16(credits);
	response.Put32(SMB2_FLAGS_SERVER_TO_REDIR);
	response.Put32(0); // next command; patched when compounding
	response.Put64(messageId);
	response.Put32(0); // reserved
	response.Put32(treeId);
	response.Put64(sessionId);
	response.PutZero(16); // signature stays zero: signing not in use yet
}


bool
Connection::_HandleNegotiate(const uint8* body, size_t size, WireWriter& response)
{
	if (size < 36)
		return false; // caller's STATUS_NOT_SUPPORTED stands

	uint16 dialectCount = get_le16(body + 2);

	// pick the highest dialect both sides implement; capped at 3.0.2 so
	// that no 3.1.1 negotiate-context handling is needed yet
	static const uint16 supported[] = {
		SMB2_DIALECT_302, SMB2_DIALECT_30, SMB2_DIALECT_21, SMB2_DIALECT_202
	};
	uint16 chosen = 0;
	for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]) && chosen == 0;
			i++) {
		for (uint16 d = 0; d < dialectCount; d++) {
			if ((size_t)(36 + 2 * d + 2) > size)
				break;
			if (get_le16(body + 36 + 2 * d) == supported[i]) {
				chosen = supported[i];
				break;
			}
		}
	}
	if (chosen == 0)
		return false;

	fDialect = chosen;
	fNegotiated = true;

	// fixed part is 64 bytes, then the security blob. The security
	// buffer offset is measured from the start of the SMB2 header, so
	// it is 64 (header) + 64 (fixed) = 128 regardless of position.
	response.Put16(65); // structure size
	response.Put16(SMB2_NEGOTIATE_SIGNING_ENABLED);
	response.Put16(chosen);
	response.Put16(0); // negotiate context count / reserved
	response.Put(kServerGuid, 16);
	response.Put32(0); // capabilities: no dfs/leasing/encryption yet
	response.Put32(65536); // max transact size
	response.Put32(65536); // max read size
	response.Put32(65536); // max write size
	struct timeval now;
	gettimeofday(&now, NULL);
	uint64 filetime = ((uint64)now.tv_sec + 11644473600LL) * 10000000LL
		+ now.tv_usec * 10;
	response.Put64(filetime); // system time
	response.Put64(filetime); // server start time
	response.Put16((uint16)(SMB2_HEADER_SIZE + 64)); // security blob offset
	size_t lengthPos = response.Size();
	response.Put16(0); // blob length, patched after writing the blob
	response.Put32(0); // reserved2

	size_t blobStart = response.Size();
	_AppendSpnegoInitialBlob(response);
	response.SetAt(lengthPos, (uint16)(response.Size() - blobStart));
	return true;
}


void
Connection::_HandleSessionSetup(const uint8* body, size_t size, uint64 sessionId,
	WireWriter& response, SessionSetupResult& result)
{
	result.status = NT_STATUS_INVALID_PARAMETER;
	result.sessionId = sessionId;

	if (size < 16)
		return;
	uint16 securityOffset = get_le16(body + 12);
	uint16 securityLength = get_le16(body + 14);

	// offsets are measured from the start of the SMB2 header; the body
	// pointer sits SMB2_HEADER_SIZE bytes into the message, so the blob
	// is at (securityOffset - SMB2_HEADER_SIZE) within the body
	if (securityOffset < SMB2_HEADER_SIZE
		|| (size_t)(securityOffset - SMB2_HEADER_SIZE) + securityLength > size
		|| securityLength == 0) {
		return;
	}
	const uint8* token = body + (securityOffset - SMB2_HEADER_SIZE);

	// classify the embedded NTLM token type by scanning the SPNEGO blob
	// for the NTLMSSP signature -- sufficient here because the only
	// mechanism offered is NTLMSSP, and documented as such
	int32 tokenType = 0;
	uint32 clientFlags = 0;
	for (size_t i = 0; i + 12 <= securityLength; i++) {
		if (memcmp(token + i, kNtlmsspSignature, 7) == 0) {
			tokenType = get_le32(token + i + 8);
			if (tokenType == 1 && i + 16 <= securityLength)
				clientFlags = get_le32(token + i + 12);
			break;
		}
	}

	if (tokenType != 1 && tokenType != 3) {
		result.status = NT_STATUS_LOGON_FAILURE;
		return;
	}

	if (tokenType == 1) {
		// negotiation leg: allocate a session id and send the challenge
		if (result.sessionId == 0)
			result.sessionId = ((uint64)0x524b4f53 << 32) | fNextSessionSerial++;
			// 'RKOS' high bits are implementation-local uniqueness
		result.status = NT_STATUS_MORE_PROCESSING_REQUIRED;
	} else {
		// authenticate leg: verification of the response hash against a
		// user database is the auth PR. The skeleton establishes the
		// session as a guest session -- nothing can be reached through
		// it yet either way, since TREE_CONNECT is not implemented.
		result.status = NT_STATUS_SUCCESS;
	}

	// fixed part is 8 bytes, then the response blob; security buffer
	// offset is 64 (header) + 8 (fixed) = 72
	response.Put16(9); // structure size
	if (tokenType == 3)
		response.Put16(SMB2_SESSION_FLAG_IS_GUEST);
	else
		response.Put16(0);
	response.Put16((uint16)(SMB2_HEADER_SIZE + 8)); // security blob offset
	size_t lengthPos = response.Size();
	response.Put16(0);

	size_t blobStart = response.Size();
	if (tokenType == 1) {
		_AppendNtlmChallenge(response, clientFlags);
	} else {
		_AppendSpnegoResponseToken(response, NULL, 0, 0);
			// accept-completed
	}
	response.SetAt(lengthPos, (uint16)(response.Size() - blobStart));
}


void
Connection::_HandleMessage(const uint8* message, size_t size, WireWriter& response)
{
	if (size < SMB2_HEADER_SIZE)
		return;

	uint16 command = get_le16(message + 12);
	uint64 messageId = get_le64(message + 24);
	uint32 treeId = get_le32(message + 36);
	uint64 sessionId = get_le64(message + 40);
	uint16 creditCharge = get_le16(message + 6);
	if (creditCharge == 0)
		creditCharge = 1;

	const uint8* body = message + SMB2_HEADER_SIZE;
	size_t bodySize = size - SMB2_HEADER_SIZE;

	uint32 status = NT_STATUS_NOT_SUPPORTED;
	size_t headerStart = response.Size();

	// ordering rules: NEGOTIATE must come first, and every command that
	// operates inside a session requires one to be established. ECHO is
	// exempted like the specification's own servers do: it is the
	// liveness probe clients use before and between everything.
	if (command != SMB2_NEGOTIATE && !fNegotiated)
		status = NT_STATUS_INVALID_PARAMETER;
	else if (command != SMB2_NEGOTIATE && command != SMB2_SESSION_SETUP
		&& command != SMB2_ECHO && !fSessionEstablished) {
		status = NT_STATUS_USER_SESSION_DELETED;
	}

	switch (status == NT_STATUS_NOT_SUPPORTED ? command : (uint16)0xffff) {
		case SMB2_NEGOTIATE: {
			_WriteResponseHeader(response, command, NT_STATUS_NOT_SUPPORTED,
				messageId, treeId, sessionId, creditCharge);
			bool negotiated = _HandleNegotiate(body, bodySize, response);
			if (negotiated)
				response.SetAt32(headerStart + 8, NT_STATUS_SUCCESS);
			break;
		}
		case SMB2_SESSION_SETUP: {
			SessionSetupResult result;
			// write the header after the handler decides the session id:
			// handled by writing a provisional header then patching
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleSessionSetup(body, bodySize, sessionId, response, result);
			if (result.status == NT_STATUS_SUCCESS)
				fSessionEstablished = true;
			response.SetAt32(headerStart + 8, result.status);
			response.SetAt64(headerStart + 40, result.sessionId);
			break;
		}
		case SMB2_TREE_CONNECT: {
			uint32 treeStatus = NT_STATUS_BAD_NETWORK_NAME;
			uint32 newTreeId = 0;
			_WriteResponseHeader(response, command, NT_STATUS_BAD_NETWORK_NAME,
				messageId, treeId, sessionId, creditCharge);
			_HandleTreeConnect(body, bodySize, sessionId, response, treeStatus,
				newTreeId);
			response.SetAt32(headerStart + 8, treeStatus);
			response.SetAt32(headerStart + 36, newTreeId);
			break;
		}
		case SMB2_CREATE: {
			uint32 createStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleCreate(body, bodySize, treeId, response, createStatus);
			response.SetAt32(headerStart + 8, createStatus);
			break;
		}
		case SMB2_CLOSE: {
			uint32 closeStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleClose(body, bodySize, treeId, response, closeStatus);
			response.SetAt32(headerStart + 8, closeStatus);
			break;
		}
		case SMB2_WRITE: {
			uint32 writeStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleWrite(body, bodySize, treeId, response, writeStatus);
			response.SetAt32(headerStart + 8, writeStatus);
			break;
		}
		case SMB2_FLUSH: {
			uint32 flushStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleFlush(body, bodySize, treeId, response, flushStatus);
			response.SetAt32(headerStart + 8, flushStatus);
			break;
		}
		case SMB2_READ: {
			uint32 readStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleRead(body, bodySize, treeId, response, readStatus);
			response.SetAt32(headerStart + 8, readStatus);
			break;
		}
		case SMB2_QUERY_INFO: {
			uint32 infoStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleQueryInfo(body, bodySize, treeId, response, infoStatus);
			response.SetAt32(headerStart + 8, infoStatus);
			break;
		}
		case SMB2_QUERY_DIRECTORY: {
			uint32 queryStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			_HandleQueryDirectory(body, bodySize, treeId, response, queryStatus);
			response.SetAt32(headerStart + 8, queryStatus);
			break;
		}
		case SMB2_ECHO:
			_WriteResponseHeader(response, command, NT_STATUS_SUCCESS,
				messageId, treeId, sessionId, creditCharge);
			response.Put16(4); // structure size
			response.Put16(0); // reserved
			break;
		case SMB2_TREE_DISCONNECT: {
			std::map<uint32, TreeConnection>::iterator treeIt =
				fTrees.find(treeId);
			uint32 discStatus = NT_STATUS_INVALID_PARAMETER;
			_WriteResponseHeader(response, command, NT_STATUS_INVALID_PARAMETER,
				messageId, treeId, sessionId, creditCharge);
			if (treeIt != fTrees.end()) {
				_CloseFilesOfTree(treeId);
				delete treeIt->second.bridge;
				fTrees.erase(treeIt);
				discStatus = NT_STATUS_SUCCESS;
			}
			response.SetAt32(headerStart + 8, discStatus);
			response.Put16(4); // structure size
			response.Put16(0); // reserved
			break;
		}
		case SMB2_LOGOFF:
			// logging off invalidates everything the session ever
			// opened: handles must not outlive the session they belong
			// to (with guest sessions this is nearly theoretical, but
			// the lifetime rules are the same ones real auth will need)
			_CloseAllFilesAndTrees();
			fSessionEstablished = false;
			_WriteResponseHeader(response, command, NT_STATUS_SUCCESS,
				messageId, treeId, sessionId, creditCharge);
			response.Put16(4); // structure size
			response.Put16(0); // reserved
			break;
		default:
			_WriteResponseHeader(response, command, status, messageId, treeId,
				sessionId, creditCharge);
			break;
	}
	// note: when the ordering rules above set an error status, the
	// switch sees the pseudo-command 0xffff and lands here with exactly
	// that error -- one response shape for every protocol violation

	// spec-correct error bodies (MS-SMB2 2.2.2): when a command fails and
	// the handler produced no body, emit the minimal ERROR structure --
	// clients parse error responses unconditionally, and an empty body
	// leaves strict implementations unable to even decode the failure
	if (!response.Failed() && response.Data() != NULL) {
		uint32 finalStatus = get_le32(response.Data() + headerStart + 8);
		if ((finalStatus & 0xc0000000) == 0xc0000000
			&& response.Size() == headerStart + SMB2_HEADER_SIZE) {
			response.Put16(9); // structure size
			response.Put8(0); // error context count
			response.Put8(0); // reserved
			response.Put32(0); // byte count
		}
	}
}


status_t
Connection::Run()
{
	for (;;) {
		uint8 framing[4];
		if (!_ReadExact(framing, 4))
			break;
		uint32 payloadSize = get_be24(framing);
		if (payloadSize == 0 || payloadSize > kMaxFrameSize)
			break;

		uint8* payload = (uint8*)malloc(payloadSize);
		if (payload == NULL)
			break;
		if (!_ReadExact(payload, payloadSize)) {
			free(payload);
			break;
		}

		// process the compounded message chain inside the frame, and
		// compound the responses the same way (MS-SMB2 3.3.5.2.7)
		WireWriter responseFrame;
		size_t offset = 0;
		bool malformed = false;
		while (offset + SMB2_HEADER_SIZE <= payloadSize) {
			const uint8* message = payload + offset;
			size_t remaining = payloadSize - offset;

			// every message must carry the protocol id, and the chain
			// link must be sane: a multiple of 8, at least one header,
			// and strictly inside what remains of the frame. Anything
			// else is a protocol violation -- unchecked, a huge link
			// could wrap the offset and loop the same messages forever
			if (get_le32(message + 0) != SMB2_PROTOCOL_ID) {
				malformed = true;
				break;
			}
			uint32 nextCommand = get_le32(message + 20);
			if (nextCommand != 0
				&& (nextCommand % 8 != 0 || nextCommand < SMB2_HEADER_SIZE
					|| nextCommand >= remaining)) {
				malformed = true;
				break;
			}
			size_t messageSize = nextCommand != 0 ? nextCommand : remaining;

			size_t responseStart = responseFrame.Size();
			_HandleMessage(message, messageSize, responseFrame);

			if (responseFrame.Failed()) {
				// allocation failure or the response cap: nothing that
				// partial answers could make better -- drop the client
				malformed = true;
				break;
			}

			if (nextCommand != 0) {
				// pad this response to 8 bytes and link it to the next
				size_t length = responseFrame.Size() - responseStart;
				size_t padded = (length + 7) & ~(size_t)7;
				if (padded != length)
					responseFrame.PutZero(padded - length);
				responseFrame.SetAt32(responseStart + 20, (uint32)padded);
				offset += nextCommand;
				// a nonzero link promises another whole message; if
				// what remains cannot even hold a header, the frame is
				// corrupt rather than finished
				if (offset + SMB2_HEADER_SIZE > payloadSize) {
					malformed = true;
					break;
				}
			} else {
				break;
			}
		}
		free(payload);
		if (malformed)
			break;

		if (responseFrame.Size() == 0)
			continue;
		uint8 framingOut[4];
		put_be24(framingOut, (uint32)responseFrame.Size());
		if (!_WriteExact(framingOut, 4)
			|| !_WriteExact(responseFrame.Data(), responseFrame.Size())) {
			break;
		}
	}
	return B_OK;
}
