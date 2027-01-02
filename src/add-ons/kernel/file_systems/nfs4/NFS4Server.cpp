/*
 * Copyright 2012 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Paweł Dziepak, pdziepak@quarnos.org
 */


#include "NFS4Server.h"

#include <AutoDeleter.h>

#include "FileSystem.h"
#include "Inode.h"
#include "Request.h"
#include "VnodeToInode.h"
#include "WorkQueue.h"


NFS4Server::NFS4Server(RPC::Server* serv)
	:
	fThreadCancel(true),
	fWaitCancel(create_sem(0, NULL)),
	fLeaseTime(0),
	fClientIdLastUse(0),
	fUseCount(0),
	fServer(serv)
{
	ASSERT(serv != NULL);

	mutex_init(&fClientIdLock, NULL);
	mutex_init(&fFSLock, NULL);
	mutex_init(&fThreadStartLock, NULL);

}


NFS4Server::~NFS4Server()
{
	fThreadCancel = true;
	fUseCount = 0;
	release_sem(fWaitCancel);
	status_t result;
	wait_for_thread(fThread, &result);

	delete_sem(fWaitCancel);
	mutex_destroy(&fClientIdLock);
	mutex_destroy(&fFSLock);
	mutex_destroy(&fThreadStartLock);
}


uint64
NFS4Server::ServerRebooted(uint64 clientId)
{
	if (clientId != fClientId)
		return fClientId;

	fClientId = ClientId(clientId, true);

	// reclaim all opened files and held locks from all filesystems
	//
	// the close path acquires fOpenLock first and then fFSLock (through
	// RemoveOpenFile() -> DecUsage()), so this walk must not hold fFSLock
	// while locking fOpenLock: that inversion deadlocks against any
	// concurrent close, the reclaim never completes, and every later
	// open or close wedges behind the locks the renewal thread then
	// holds forever. collect the filesystems under fFSLock alone, then
	// validate each pointer - by comparison only, never dereferenced -
	// before locking it; reclaims are idempotent per OpenState since
	// they early-out once fClientID matches, so any filesystem added or
	// skipped meanwhile is simply covered by the next reboot pass.
	int32 count = 0;
	{
		MutexLocker _(fFSLock);
		for (FileSystem* fs = fFileSystems.Head(); fs != NULL;
				fs = fFileSystems.GetNext(fs))
			count++;
	}
	if (count == 0)
		return fClientId;

	FileSystem** list = new(std::nothrow) FileSystem*[count];
	if (list == NULL)
		return fClientId;
	{
		MutexLocker _(fFSLock);
		int32 i = 0;
		for (FileSystem* fs = fFileSystems.Head(); fs != NULL && i < count;
				fs = fFileSystems.GetNext(fs))
			list[i++] = fs;
		count = i;
	}

	for (int32 i = 0; i < count; i++) {
		FileSystem* fs = list[i];

		// the count check alone does not pin the object: the last file
		// can close right after it, and the volume's destruction then
		// frees the FileSystem before fOpenLock is even taken. Removal
		// from the list runs under fFSLock, so membership validated and
		// the open-files lock acquired inside one fFSLock critical
		// section is what actually keeps the object alive. The lock is
		// only trylocked because the close path acquires fFSLock while
		// holding it (RemoveOpenFile() -> DecUsage()), which makes any
		// blocking acquisition here the same ABBA deadlock this walk
		// exists to avoid. Contention only comes from list updates that
		// take microseconds, so brief retries suffice; if they somehow
		// do not, the filesystem is skipped and its opens error out,
		// which is still better than deadlocking the renewer.
		bool locked = false;
		for (int32 attempt = 0; attempt < 100 && !locked; attempt++) {
			{
				MutexLocker _(fFSLock);
				for (FileSystem* f = fFileSystems.Head(); f != NULL;
						f = fFileSystems.GetNext(f)) {
					if (f == fs) {
						if (fs->OpenFilesCount() > 0
							&& mutex_trylock(&fs->OpenFilesMutex())
								== B_OK)
							locked = true;
						break;
					}
				}
			}
			if (!locked)
				snooze(1000);
		}
		if (!locked)
			continue;

		DoublyLinkedList<OpenState>::Iterator iterator
			= fs->OpenFiles().GetIterator();
		OpenState* current = iterator.Next();
		while (current != NULL) {
			current->Reclaim(fClientId);

			current = iterator.Next();
		}
		fs->OpenFilesUnlock();
	}

	delete[] list;

	return fClientId;
}


void
NFS4Server::AddFileSystem(FileSystem* fs)
{
	ASSERT(fs != NULL);

	MutexLocker _(fFSLock);
	fFileSystems.Add(fs);

	fUseCount += fs->OpenFilesCount();
	if (fs->OpenFilesCount() > 0)
		_StartRenewing();
}


void
NFS4Server::RemoveFileSystem(FileSystem* fs)
{
	ASSERT(fs != NULL);

	MutexLocker _(fFSLock);
	fFileSystems.Remove(fs);
	fUseCount -= fs->OpenFilesCount();
}


uint64
NFS4Server::ClientId(uint64 prevId, bool forceNew)
{
	MutexLocker _(fClientIdLock);
	if ((fUseCount == 0 && fClientIdLastUse + (time_t)LeaseTime() < time(NULL))
		|| (forceNew && fClientId == prevId)) {

		Request request(fServer, NULL, geteuid(), getegid());
		request.Builder().SetClientID(fServer);

		status_t result = request.Send();
		if (result != B_OK)
			return fClientId;

		uint64 ver;
		result = request.Reply().SetClientID(&fClientId, &ver);
		if (result != B_OK)
			return fClientId;

		request.Reset(geteuid(), getegid());
		request.Builder().SetClientIDConfirm(fClientId, ver);

		result = request.Send();
		if (result != B_OK)
			return fClientId;

		result = request.Reply().SetClientIDConfirm();
		if (result != B_OK)
			return fClientId;
	}

	fClientIdLastUse = time(NULL);
	return fClientId;
}


status_t
NFS4Server::FileSystemMigrated()
{
	// reclaim all opened files and held locks from all filesystems
	MutexLocker _(fFSLock);
	FileSystem* fs = fFileSystems.Head();
	while (fs != NULL) {
		fs->Migrate(fServer);
		fs = fFileSystems.GetNext(fs);
	}

	return B_OK;
}


status_t
NFS4Server::_GetLeaseTime()
{
	Request request(fServer, NULL, geteuid(), getegid());
	request.Builder().PutRootFH();
	Attribute attr[] = { FATTR4_LEASE_TIME };
	request.Builder().GetAttr(attr, sizeof(attr) / sizeof(Attribute));

	status_t result = request.Send();
	if (result != B_OK)
		return result;

	ReplyInterpreter& reply = request.Reply();

	reply.PutRootFH();

	AttrValue* values;
	uint32 count;
	result = reply.GetAttr(&values, &count);
	if (result != B_OK)
		return result;
	ArrayDeleter<AttrValue> valuesDeleter(values);

	// FATTR4_LEASE_TIME is mandatory
	if (count < 1 || values[0].fAttribute != FATTR4_LEASE_TIME)
		return B_BAD_VALUE;

	fLeaseTime = values[0].fData.fValue32;

	return B_OK;
}


status_t
NFS4Server::_StartRenewing()
{
	if (!fThreadCancel)
		return B_OK;

	MutexLocker _(fThreadStartLock);

	if (!fThreadCancel)
		return B_OK;

	if (fLeaseTime == 0) {
		status_t result = _GetLeaseTime();
		if (result != B_OK)
			return result;
	}

	fThreadCancel = false;
	fThread = spawn_kernel_thread(&NFS4Server::_RenewalThreadStart,
		"NFSv4 Renewal", B_NORMAL_PRIORITY, this);
	if (fThread < B_OK)
		return fThread;

	status_t result = resume_thread(fThread);
	if (result != B_OK) {
		kill_thread(fThread);
		return result;
	}

	return B_OK;
}


status_t
NFS4Server::_Renewal()
{
	while (!fThreadCancel) {
		// TODO: operations like OPEN, READ, CLOSE, etc also renew leases
		status_t result = acquire_sem_etc(fWaitCancel, 1,
			B_RELATIVE_TIMEOUT, sSecToBigTime(fLeaseTime - 2));
		if (result != B_TIMED_OUT) {
			if (result == B_OK)
				release_sem(fWaitCancel);
			return result;
		}

		uint64 clientId = fClientId;

		if (fUseCount == 0) {
			MutexLocker _(fFSLock);
			if (fUseCount == 0) {
				fThreadCancel = true;
				return B_OK;
			}
		}

		Request request(fServer, NULL, geteuid(), getegid());
		request.Builder().Renew(clientId);
		result = request.Send();
		if (result != B_OK)
			continue;

		switch (request.Reply().NFS4Error()) {
			case NFS4ERR_CB_PATH_DOWN:
				RecallAll();
				break;
			case NFS4ERR_STALE_CLIENTID:
				ServerRebooted(clientId);
				break;
			case NFS4ERR_LEASE_MOVED:
				FileSystemMigrated();
				break;
		}
	}

	return B_OK;
}


status_t
NFS4Server::_RenewalThreadStart(void* ptr)
{
	ASSERT(ptr != NULL);
	NFS4Server* server = reinterpret_cast<NFS4Server*>(ptr);
	return server->_Renewal();
}


status_t
NFS4Server::ProcessCallback(RPC::CallbackRequest* request,
	Connection* connection)
{
	ASSERT(request != NULL);
	ASSERT(connection != NULL);

	RequestInterpreter req(request);
	ReplyBuilder reply(request->XID());

	status_t result;
	uint32 count = req.OperationCount();

	for (uint32 i = 0; i < count; i++) {
		switch (req.Operation()) {
			case OpCallbackGetAttr:
				result = CallbackGetAttr(&req, &reply);
				break;
			case OpCallbackRecall:
				result = CallbackRecall(&req, &reply);
				break;
			default:
				result = B_NOT_SUPPORTED;
		}

		if (result != B_OK)
			break;
	}

	XDR::WriteStream& stream = reply.Reply()->Stream();
	connection->Send(stream.Buffer(), stream.Size());

	return B_OK;
}


status_t
NFS4Server::CallbackRecall(RequestInterpreter* request, ReplyBuilder* reply)
{
	ASSERT(request != NULL);
	ASSERT(reply != NULL);

	uint32 stateID[3];
	uint32 stateSeq;
	bool truncate;
	FileHandle handle;

	status_t result = request->Recall(&handle, truncate, &stateSeq, stateID);
	if (result != B_OK)
		return result;

	// The lookup result is not usable beyond the lookup: once the locks
	// are dropped a concurrent local recall or eviction can delete the
	// delegation and free the inode before this thread pins anything.
	// What survives is what is copied out here -- the volume and the
	// inode id -- and the vnode is then re-resolved by id.
	fs_volume* volume = NULL;
	ino_t inodeID = 0;
	{
		MutexLocker locker(fFSLock);

		Delegation* delegation = NULL;
		FileSystem* current = fFileSystems.Head();
		while (current != NULL) {
			delegation = current->GetDelegation(handle);
			if (delegation != NULL) {
				Inode* lookupInode = delegation->GetInode();
				volume = current->Volume();
				inodeID = lookupInode->ID();
				break;
			}

			current = fFileSystems.GetNext(current);
		}
	}

	if (volume == NULL) {
		reply->Recall(B_ENTRY_NOT_FOUND);
		return B_ENTRY_NOT_FOUND;
	}

	// The vnode reference is taken before anything else: eviction during
	// the lockless flush would otherwise free the inode under this
	// thread. On a successful enqueue the reference becomes the job's;
	// on every other path it is dropped here.
	void* privateNode = NULL;
	if (get_vnode(volume, inodeID, &privateNode) != B_OK) {
		// The vnode is already being evicted, and eviction returns the
		// delegation on its own - the server gets it back either way.
		reply->Recall(B_OK);
		return B_OK;
	}

	// The pinned vnode's node is the inode to work with. Whether its
	// delegation still exists does not matter: PrepareDelegationRecall()
	// simply finds nothing to do when a local return beat this recall,
	// which is correct -- the delegation is back with the server either
	// way.
	Inode* inode = ((VnodeToInode*)privateNode)->Get();
	if (inode == NULL) {
		put_vnode(volume, inodeID);
		reply->Recall(B_OK);
		return B_OK;
	}

	// The job is only enqueued when this recall actually initiated the
	// return. It carries the Inode* with the vnode reference rather than
	// the Delegation*: a local open upgrade can legally return and delete
	// the delegation while the job is still queued, and the job would
	// otherwise dereference freed memory. RecallDelegationAsync() then
	// simply finds nothing left to do, which is correct -- the delegation
	// is back with the server either way.
	bool referenceWithJob = false;
	if (inode->PrepareDelegationRecall(truncate)) {
		if (gWorkQueue->EnqueueDelegationRecall(inode, truncate) == B_OK) {
			referenceWithJob = true;
		} else {
			// The recall is already marked, so a retry of it would be
			// answered without ever returning the delegation. Rare as an
			// allocation failure is, finish the return synchronously here:
			// the flush already happened in PrepareDelegationRecall().
			inode->RecallDelegationAsync(truncate);
		}
	}
	// when PrepareDelegationRecall() returns false another recall is
	// already running, and that recall owns the return: nothing to do.
	if (!referenceWithJob)
		put_vnode(volume, inode->ID());

	reply->Recall(B_OK);

	return B_OK;
}


status_t
NFS4Server::CallbackGetAttr(RequestInterpreter* request, ReplyBuilder* reply)
{
	ASSERT(request != NULL);
	ASSERT(reply != NULL);

	FileHandle handle;
	int mask;

	status_t result = request->GetAttr(&handle, &mask);
	if (result != B_OK)
		return result;

	MutexLocker locker(fFSLock);

	Delegation* delegation = NULL;
	FileSystem* current = fFileSystems.Head();
	while (current != NULL) {
		delegation = current->GetDelegation(handle);
		if (delegation != NULL)
			break;

		current = fFileSystems.GetNext(current);
	}
	locker.Unlock();

	if (delegation == NULL) {
		reply->GetAttr(B_ENTRY_NOT_FOUND, 0, 0, 0);
		return B_ENTRY_NOT_FOUND;
	}

	struct stat st;
	delegation->GetInode()->Stat(&st);

	uint64 change;
	change = delegation->GetInode()->Change();
	if (delegation->GetInode()->Dirty())
		change++;
	reply->GetAttr(B_OK, mask, st.st_size, change);

	return B_OK;
}


struct RecallTarget {
	fs_volume*	volume;
	ino_t		id;
};


status_t
NFS4Server::RecallAll()
{
	// get_vnode() retries a busy vnode for seconds at a time, and the
	// eviction it waits for needs the very delegation mutex this walk
	// holds -- collecting first and resolving after the locks are
	// dropped is what keeps this from stalling (or deadlocking) the
	// delegations it is trying to return
	RecallTarget* targets = NULL;
	size_t count = 0;

	{
		MutexLocker _(fFSLock);
		size_t capacity = 0;
		FileSystem* fs = fFileSystems.Head();
		while (fs != NULL) {
			DoublyLinkedList<Delegation>& list = fs->DelegationsLock();
			DoublyLinkedList<Delegation>::Iterator iterator
				= list.GetIterator();

			Delegation* current = iterator.Next();
			while (current != NULL) {
				if (count == capacity) {
					size_t newCapacity = capacity == 0 ? 16 : capacity * 2;
					RecallTarget* resized = (RecallTarget*)realloc(targets,
						newCapacity * sizeof(RecallTarget));
					if (resized == NULL) {
						// out of memory: return what was collected so far
						// rather than nothing at all
						fs->DelegationsUnlock();
						goto collect;
					}
					targets = resized;
					capacity = newCapacity;
				}
				targets[count].volume = fs->Volume();
				targets[count].id = current->GetInode()->ID();
				count++;

				current = iterator.Next();
			}
			fs->DelegationsUnlock();

			fs = fFileSystems.GetNext(fs);
		}
	}

collect:
	for (size_t i = 0; i < count; i++) {
		// the enqueue consumes a caller-held vnode reference; a vnode
		// already being evicted returns its delegations itself
		void* privateNode = NULL;
		if (get_vnode(targets[i].volume, targets[i].id, &privateNode) != B_OK)
			continue;
		Inode* inode = ((VnodeToInode*)privateNode)->Get();
		if (inode == NULL
			|| gWorkQueue->EnqueueDelegationRecall(inode, false) != B_OK)
			put_vnode(targets[i].volume, targets[i].id);
	}

	free(targets);
	return B_OK;
}

