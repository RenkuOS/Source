/*
 * Copyright 2008-2010, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Distributed under the terms of the MIT License.
 */

// included by vfs.cpp


//#define TRACE_VFS_REQUEST_IO
#ifdef TRACE_VFS_REQUEST_IO
#	define TRACE_RIO(x...) dprintf(x)
#else
#	define TRACE_RIO(x...) do {} while (false)
#endif


#include <condition_variable.h>
#include <heap.h>
#include <AutoDeleterDrivers.h>


// #pragma mark - AsyncIOCallback


AsyncIOCallback::~AsyncIOCallback()
{
}


/* static */ void
AsyncIOCallback::IORequestCallback(void* data, io_request* request,
	status_t status, bool partialTransfer, generic_size_t bytesTransferred)
{
	((AsyncIOCallback*)data)->IOFinished(status, partialTransfer,
		bytesTransferred);
}


// #pragma mark - StackableAsyncIOCallback


StackableAsyncIOCallback::StackableAsyncIOCallback(AsyncIOCallback* next)
	:
	fNextCallback(next)
{
}


// #pragma mark -


struct iterative_io_cookie {
	struct vnode*					vnode;
	file_descriptor*				descriptor;
	iterative_io_get_vecs			get_vecs;
	iterative_io_finished			finished;
	void*							cookie;
	off_t							request_offset;
	off_t							request_end;
	io_request_finished_callback	next_finished_callback;
	void*							next_finished_cookie;
	int32							reference_count;
	int32							iteration_state;
	bool							iterate_in_caller;
	ConditionVariable				iteration_condition;
};

// iterative_io_cookie::iteration_state
enum {
	ITERATION_IDLE = 0,
	ITERATION_RUNNING,
	ITERATION_AGAIN,
	ITERATION_FINISHED
		// only used with iterate_in_caller
};


static void
put_iterative_io_cookie(iterative_io_cookie* cookie)
{
	if (atomic_add(&cookie->reference_count, -1) == 1)
		delete cookie;
}


class DoIO {
public:
	DoIO(bool write)
		:
		fWrite(write)
	{
	}

	virtual	~DoIO()
	{
	}

	virtual status_t IO(off_t offset, void* buffer, size_t* length) = 0;

protected:
	bool	fWrite;
};


class CallbackIO : public DoIO {
public:
	CallbackIO(bool write,
			status_t (*doIO)(void* cookie, off_t offset, void* buffer,
				size_t* length),
			void* cookie)
		:
		DoIO(write),
		fDoIO(doIO),
		fCookie(cookie)
	{
	}

	virtual status_t IO(off_t offset, void* buffer, size_t* length)
	{
		return fDoIO(fCookie, offset, buffer, length);
	}

private:
	status_t (*fDoIO)(void*, off_t, void*, size_t*);
	void*		fCookie;
};


class VnodeIO : public DoIO {
public:
	VnodeIO(bool write, struct vnode* vnode, void* cookie)
		:
		DoIO(write),
		fVnode(vnode),
		fCookie(cookie)
	{
	}

	virtual status_t IO(off_t offset, void* buffer, size_t* length)
	{
		iovec vec;
		vec.iov_base = buffer;
		vec.iov_len = *length;

		// We need to use write_pages (if it exists) to bypass caches.

		if (fWrite) {
			if (!HAS_FS_CALL(fVnode, write_pages))
				return FS_CALL(fVnode, write, fCookie, offset, buffer, length);
			return FS_CALL(fVnode, write_pages, fCookie, offset, &vec, 1,
				length);
		}

		if (!HAS_FS_CALL(fVnode, read_pages))
			return FS_CALL(fVnode, read, fCookie, offset, buffer, length);
		return FS_CALL(fVnode, read_pages, fCookie, offset, &vec, 1, length);
	}

private:
	struct vnode*	fVnode;
	void*			fCookie;
};


static status_t
do_iterative_fd_io_iterate_once(iterative_io_cookie* cookie,
	io_request* request, bool* _partialTransfer)
{
	TRACE_RIO("[%ld] do_iterative_fd_io_iterate_once(request: %p)\n",
		find_thread(NULL), request);

	static const size_t kMaxSubRequests = 8;

	// The request can finish while the io() hooks of this iteration run: a
	// hook may finish a sub request itself, and the last one finishes the
	// request. do_iterative_fd_io_finish() then puts the cookie's reference to
	// the descriptor, even though do_iterative_fd_io_iterate() keeps the cookie
	// itself. Keep the descriptor until the hooks have returned (see
	// do_iterative_fd_io()).
	inc_fd_ref_count(cookie->descriptor);
	FileDescriptorPutter descriptorPutter(cookie->descriptor);

	request->DeleteSubRequests();

	off_t requestOffset = cookie->request_offset;
	size_t requestLength = request->Length()
		- (requestOffset - request->Offset());

	// get the next file vecs
	file_io_vec vecs[kMaxSubRequests];
	size_t vecCount = kMaxSubRequests;
	status_t error = cookie->get_vecs(cookie->cookie, request, requestOffset,
		requestLength, vecs, &vecCount);
	if (error != B_OK && error != B_BUFFER_OVERFLOW)
		return error;
	if (vecCount == 0) {
		*_partialTransfer = true;
		return B_OK;
	}
	TRACE_RIO("[%ld]  got %zu file vecs\n", find_thread(NULL), vecCount);

	// Reset the error code for the loop below
	error = B_OK;

	// create subrequests for the file vecs we've got
	size_t subRequestCount = 0;
	for (size_t i = 0;
		i < vecCount && subRequestCount < kMaxSubRequests && error == B_OK;
		i++) {
		off_t vecOffset = vecs[i].offset;
		off_t vecLength = min_c(vecs[i].length, (off_t)requestLength);
		TRACE_RIO("[%ld]    vec %lu offset: %lld, length: %lld\n",
			find_thread(NULL), i, vecOffset, vecLength);

		// Special offset -1 means that this is part of sparse file that is
		// zero. We fill it in right here.
		if (vecOffset == -1) {
			if (request->IsWrite()) {
				panic("do_iterative_fd_io_iterate(): write to sparse file "
					"vector");
				error = B_BAD_VALUE;
				break;
			}

			error = request->ClearData(requestOffset, vecLength);
			if (error != B_OK)
				break;

			requestOffset += vecLength;
			requestLength -= vecLength;
			continue;
		}

		while (vecLength > 0 && subRequestCount < kMaxSubRequests) {
			TRACE_RIO("[%ld]    creating subrequest: offset: %lld, length: "
				"%lld\n", find_thread(NULL), vecOffset, vecLength);
			IORequest* subRequest;
			error = request->CreateSubRequest(requestOffset, vecOffset,
				vecLength, subRequest);
			if (error != B_OK)
				break;

			subRequestCount++;

			size_t lengthProcessed = subRequest->Length();
			vecOffset += lengthProcessed;
			vecLength -= lengthProcessed;
			requestOffset += lengthProcessed;
			requestLength -= lengthProcessed;
		}
	}

	// Only if we couldn't create any subrequests, we fail.
	if (error != B_OK && subRequestCount == 0)
		return error;

	// Reset the error code for the loop below
	error = B_OK;

	request->Advance(requestOffset - cookie->request_offset);
	cookie->request_offset = requestOffset;

	// If we don't have any sub requests at this point, that means all that
	// remained were zeroed sparse file vectors. So the request is done now.
	if (subRequestCount == 0) {
		ASSERT(request->RemainingBytes() == 0);
		request->SetStatusAndNotify(B_OK);
		return B_OK;
	}

	// Schedule the subrequests.
	IORequest* nextSubRequest = request->FirstSubRequest();
	while (nextSubRequest != NULL) {
		IORequest* subRequest = nextSubRequest;
		nextSubRequest = request->NextSubRequest(subRequest);

		if (error == B_OK) {
			TRACE_RIO("[%ld]  scheduling subrequest: %p\n", find_thread(NULL),
				subRequest);
			error = vfs_vnode_io(cookie->vnode, cookie->descriptor->cookie,
				subRequest);
		} else {
			// Once scheduling a subrequest failed, we cancel all subsequent
			// subrequests.
			subRequest->SetStatusAndNotify(B_CANCELED);
		}
	}

	// TODO: Cancel the subrequests that were scheduled successfully.

	return B_OK;
}


/*!	The iteration callback of the request. When the file vecs scheduled by a
	call have all been transferred, IORequest::NotifyFinished() calls it again
	for the next ones. A device that has no io() hook transfers them
	synchronously, so that happens while the call that scheduled them is still
	running: calling the next iteration from there would nest one level deeper
	for every kMaxSubRequests vecs, and a fragmented file overflowed the kernel
	stack. Instead, the call that is running does the next iteration once it
	is done, also when the sub requests finished on another thread.

	If the file vecs are in a regular file (a mounted image file), the call that
	started the request also waits for the sub requests, and does all
	iterations (iterate_in_caller). The io() hook of a file system may have to
	wait for a lock that is only released when other I/O has finished, so it
	must not be called from the I/O scheduler's notifier thread that reports
	the finished I/O.
*/
static status_t
do_iterative_fd_io_iterate(void* _cookie, io_request* request,
	bool* _partialTransfer)
{
	iterative_io_cookie* cookie = (iterative_io_cookie*)_cookie;

	// The request may finish while we schedule its sub requests, or once the
	// running call knows about the next iteration, which puts the request's
	// reference to the cookie.
	atomic_add(&cookie->reference_count, 1);

	while (true) {
		int32 state = atomic_get(&cookie->iteration_state);
		if (state == ITERATION_IDLE) {
			if (atomic_test_and_set(&cookie->iteration_state,
					ITERATION_RUNNING, ITERATION_IDLE) == ITERATION_IDLE) {
				break;
			}
		} else if (atomic_test_and_set(&cookie->iteration_state,
				ITERATION_AGAIN, state) == state) {
			// leave the next iteration to the call that is running
			if (cookie->iterate_in_caller)
				cookie->iteration_condition.NotifyAll();
			put_iterative_io_cookie(cookie);
			return B_OK;
		}
	}

	status_t error;
	while (true) {
		error = do_iterative_fd_io_iterate_once(cookie, request,
			_partialTransfer);
		if (error != B_OK || *_partialTransfer) {
			// no sub requests are pending, the caller notifies the request
			atomic_set(&cookie->iteration_state, ITERATION_IDLE);
			break;
		}

		if (cookie->iterate_in_caller) {
			// Once everything is scheduled, there is no next iteration.
			if (cookie->request_offset >= cookie->request_end)
				break;

			ConditionVariableEntry entry;
			cookie->iteration_condition.Add(&entry);
			if (atomic_get(&cookie->iteration_state) == ITERATION_RUNNING)
				entry.Wait();

			// The request is already finished if a sub request failed.
			if (atomic_get(&cookie->iteration_state) == ITERATION_FINISHED)
				break;
		} else if (atomic_test_and_set(&cookie->iteration_state,
				ITERATION_IDLE, ITERATION_RUNNING) == ITERATION_RUNNING) {
			break;
		}

		// The sub requests were all finished, and the request wants the next
		// file vecs.
		atomic_set(&cookie->iteration_state, ITERATION_RUNNING);
	}

	put_iterative_io_cookie(cookie);
	return error;
}


static void
do_iterative_fd_io_finish(void* _cookie, io_request* request, status_t status,
	bool partialTransfer, generic_size_t bytesTransferred)
{
	iterative_io_cookie* cookie = (iterative_io_cookie*)_cookie;

	if (cookie->finished != NULL) {
		cookie->finished(cookie->cookie, request, status, partialTransfer,
			bytesTransferred);
	}

	put_fd(cookie->descriptor);

	if (cookie->iterate_in_caller) {
		atomic_set(&cookie->iteration_state, ITERATION_FINISHED);
		cookie->iteration_condition.NotifyAll();
	}

	if (cookie->next_finished_callback != NULL) {
		cookie->next_finished_callback(cookie->next_finished_cookie, request,
			status, partialTransfer, bytesTransferred);
	}

	put_iterative_io_cookie(cookie);
}


static status_t
do_synchronous_iterative_vnode_io(struct vnode* vnode, void* openCookie,
	io_request* request, iterative_io_get_vecs getVecs,
	iterative_io_finished finished, void* cookie)
{
	IOBuffer* buffer = request->Buffer();
	VnodeIO io(request->IsWrite(), vnode, openCookie);

	iovec vector;
	void* virtualVecCookie = NULL;
	off_t offset = request->Offset();
	generic_size_t length = request->Length();

	status_t error = B_OK;
	bool partial = false;

	for (; error == B_OK && length > 0 && !partial
			&& buffer->GetNextVirtualVec(virtualVecCookie, vector) == B_OK;) {
		uint8* vecBase = (uint8*)vector.iov_base;
		generic_size_t vecLength = min_c(vector.iov_len, length);

		while (error == B_OK && vecLength > 0) {
			file_io_vec fileVecs[8];
			size_t fileVecCount = 8;
			if (getVecs != NULL) {
				error = getVecs(cookie, request, offset, vecLength, fileVecs,
					&fileVecCount);
			} else {
				fileVecs[0].offset = offset;
				fileVecs[0].length = vecLength;
				fileVecCount = 1;
			}
			if (error != B_OK)
				break;
			if (fileVecCount == 0) {
				partial = true;
				break;
			}

			for (size_t i = 0; i < fileVecCount; i++) {
				const file_io_vec& fileVec = fileVecs[i];
				size_t toTransfer = min_c(fileVec.length, (off_t)length);
				size_t transferred = toTransfer;
				error = io.IO(fileVec.offset, vecBase, &transferred);
				if (error != B_OK)
					break;

				offset += transferred;
				length -= transferred;
				vecBase += transferred;
				vecLength -= transferred;

				if (transferred != toTransfer) {
					partial = true;
					break;
				}
			}
		}
	}

	buffer->FreeVirtualVecCookie(virtualVecCookie);

	partial = (partial || length > 0);
	size_t bytesTransferred = request->Length() - length;
	request->SetTransferredBytes(partial, bytesTransferred);
	if (finished != NULL)
		finished(cookie, request, error, partial, bytesTransferred);
	request->SetStatusAndNotify(error);
	return error;
}


static status_t
synchronous_io(io_request* request, DoIO& io)
{
	TRACE_RIO("[%" B_PRId32 "] synchronous_io(request: %p (offset: %" B_PRIdOFF
		", length: %" B_PRIuGENADDR "))\n", find_thread(NULL), request,
		request->Offset(), request->Length());

	IOBuffer* buffer = request->Buffer();

	iovec vector;
	void* virtualVecCookie = NULL;
	off_t offset = request->Offset();
	generic_size_t length = request->Length();

	status_t status = B_OK;
	while (length > 0) {
		status = buffer->GetNextVirtualVec(virtualVecCookie, vector);
		if (status != B_OK)
			break;

		void* vecBase = (void*)(addr_t)vector.iov_base;
		size_t vecLength = min_c(vector.iov_len, length);

		TRACE_RIO("[%ld]   I/O: offset: %lld, vecBase: %p, length: %lu\n",
			find_thread(NULL), offset, vecBase, vecLength);

		size_t transferred = vecLength;
		status = io.IO(offset, vecBase, &transferred);
		if (status != B_OK)
			break;

		offset += transferred;
		length -= transferred;

		if (transferred != vecLength)
			break;
	}

	TRACE_RIO("[%ld] synchronous_io() finished: %#lx\n",
		find_thread(NULL), status);

	buffer->FreeVirtualVecCookie(virtualVecCookie);
	request->SetTransferredBytes(length > 0, request->Length() - length);
	request->SetStatusAndNotify(status);
	return status;
}


// #pragma mark - kernel private API


status_t
vfs_vnode_io(struct vnode* vnode, void* cookie, io_request* request)
{
	status_t result = B_ERROR;
	if (!HAS_FS_CALL(vnode, io)
		|| (result = FS_CALL(vnode, io, cookie, request)) == B_UNSUPPORTED) {
		// no io() call -- fall back to synchronous I/O
		VnodeIO io(request->IsWrite(), vnode, cookie);
		return synchronous_io(request, io);
	}

	return result;
}


status_t
vfs_synchronous_io(io_request* request,
	status_t (*doIO)(void* cookie, off_t offset, void* buffer, size_t* length),
	void* cookie)
{
	CallbackIO io(request->IsWrite(), doIO, cookie);
	return synchronous_io(request, io);
}


status_t
vfs_asynchronous_read_pages(struct vnode* vnode, void* cookie, off_t pos,
	const generic_io_vec* vecs, size_t count, generic_size_t numBytes,
	uint32 flags, AsyncIOCallback* callback)
{
	IORequest* request = IORequest::Create((flags & B_VIP_IO_REQUEST) != 0);
	if (request == NULL) {
		callback->IOFinished(B_NO_MEMORY, true, 0);
		return B_NO_MEMORY;
	}

	status_t status = request->Init(pos, vecs, count, numBytes, false,
		flags | B_DELETE_IO_REQUEST);
	if (status != B_OK) {
		delete request;
		callback->IOFinished(status, true, 0);
		return status;
	}

	request->SetFinishedCallback(&AsyncIOCallback::IORequestCallback,
		callback);

	return vfs_vnode_io(vnode, cookie, request);
}


status_t
vfs_asynchronous_write_pages(struct vnode* vnode, void* cookie, off_t pos,
	const generic_io_vec* vecs, size_t count, generic_size_t numBytes,
	uint32 flags, AsyncIOCallback* callback)
{
	IORequest* request = IORequest::Create((flags & B_VIP_IO_REQUEST) != 0);
	if (request == NULL) {
		callback->IOFinished(B_NO_MEMORY, true, 0);
		return B_NO_MEMORY;
	}

	status_t status = request->Init(pos, vecs, count, numBytes, true,
		flags | B_DELETE_IO_REQUEST);
	if (status != B_OK) {
		delete request;
		callback->IOFinished(status, true, 0);
		return status;
	}

	request->SetFinishedCallback(&AsyncIOCallback::IORequestCallback,
		callback);

	return vfs_vnode_io(vnode, cookie, request);
}


// #pragma mark - public API


status_t
do_fd_io(int fd, io_request* request)
{
	return do_iterative_fd_io(fd, request, NULL, NULL, NULL);
}


status_t
do_iterative_fd_io(int fd, io_request* request, iterative_io_get_vecs getVecs,
	iterative_io_finished finished, void* cookie)
{
	TRACE_RIO("[%" B_PRId32 "] do_iterative_fd_io(fd: %d, request: %p "
		"(offset: %" B_PRIdOFF ", length: %" B_PRIuGENADDR "))\n",
		find_thread(NULL), fd, request, request->Offset(), request->Length());

	struct vnode* vnode;
	file_descriptor* descriptor = get_fd_and_vnode(fd, &vnode, true);
	FileDescriptorPutter descriptorPutter(descriptor);
	if (descriptor != NULL && (request->IsWrite()
			? (descriptor->open_mode & O_RWMASK) == O_RDONLY
			: (descriptor->open_mode & O_RWMASK) == O_WRONLY)) {
		descriptor = NULL;
	}

	if (descriptor == NULL) {
		if (finished != NULL)
			finished(cookie, request, B_FILE_ERROR, true, 0);
		request->SetStatusAndNotify(B_FILE_ERROR);
		return B_FILE_ERROR;
	}

	if (!HAS_FS_CALL(vnode, io)) {
		// no io() call -- fall back to synchronous I/O
		return do_synchronous_iterative_vnode_io(vnode, descriptor->cookie,
			request, getVecs, finished, cookie);
	}

	iterative_io_cookie* iterationCookie
		= (request->Flags() & B_VIP_IO_REQUEST) != 0
			? new(malloc_flags(HEAP_PRIORITY_VIP)) iterative_io_cookie
			: new(std::nothrow) iterative_io_cookie;
	if (iterationCookie == NULL) {
		// no memory -- fall back to synchronous I/O
		return do_synchronous_iterative_vnode_io(vnode, descriptor->cookie,
			request, getVecs, finished, cookie);
	}

	iterationCookie->vnode = vnode;
	iterationCookie->descriptor = descriptor;
	iterationCookie->get_vecs = getVecs;
	iterationCookie->finished = finished;
	iterationCookie->cookie = cookie;
	iterationCookie->request_offset = request->Offset();
	iterationCookie->request_end = request->Offset() + request->Length();
	iterationCookie->reference_count = 1;
		// the request's, put by do_iterative_fd_io_finish()
	iterationCookie->iteration_state = ITERATION_IDLE;
	iterationCookie->iterate_in_caller = S_ISREG(vnode->Type());
	iterationCookie->iteration_condition.Init(iterationCookie,
		"iterative I/O");
	iterationCookie->next_finished_callback = request->FinishedCallback(
		&iterationCookie->next_finished_cookie);

	request->SetFinishedCallback(&do_iterative_fd_io_finish, iterationCookie);
	if (getVecs != NULL)
		request->SetIterationCallback(&do_iterative_fd_io_iterate, iterationCookie);

	inc_fd_ref_count(descriptor);
		// The finish callback puts this reference. Ours is kept until the io()
		// hook has returned: the hook can finish the request itself, and if
		// putting the last reference closes a device, that can unload the
		// driver whose hook is still running.

	if (getVecs != NULL) {
		bool partialTransfer = false;
		status_t error = do_iterative_fd_io_iterate(iterationCookie, request,
			&partialTransfer);
		if (error != B_OK || partialTransfer) {
			if (partialTransfer) {
				request->SetTransferredBytes(partialTransfer,
					request->TransferredBytes());
			}

			request->SetStatusAndNotify(error);
			return error;
		}
	} else {
		return vfs_vnode_io(vnode, descriptor->cookie, request);
	}

	return B_OK;
}
