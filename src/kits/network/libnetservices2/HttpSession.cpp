/*
 * Copyright 2022 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Niels Sascha Reedijk, niels.reedijk@gmail.com
 */

#include <algorithm>
#include <atomic>
#include <deque>
#include <errno.h>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <string.h>
#include <vector>

#include <AutoLocker.h>
#include <DataIO.h>
#include <ErrorsExt.h>
#include <HttpFields.h>
#include <HttpRequest.h>
#include <HttpResult.h>
#include <HttpSession.h>
#include <Locker.h>
#include <Messenger.h>
#include <NetBuffer.h>
#include <NetServicesDefs.h>
#include <NetworkAddress.h>
#include <NetworkAddressResolver.h>
#include <OS.h>
#include <SecureSocket.h>
#include <Socket.h>
#include <ZlibCompressionAlgorithm.h>

#include "HttpBuffer.h"
#include "HttpParser.h"
#include "HttpResultPrivate.h"
#include "HttpSerializer.h"
#include "NetServicesPrivate.h"

using namespace std::literals;
using namespace BPrivate::Network;


/*!
	\brief Maximum size of the HTTP Header lines of the message.

	In the RFC there is no maximum, but we need to prevent the situation where we keep growing the
	internal buffer waiting for the end of line ('\r\n\') characters to occur.
*/
static constexpr ssize_t kMaxHeaderLineSize = 64 * 1024;


/*!
	\brief How long the TCP connect to the first address of a host may take when the host has an
		address of the other family to try next.

	IPv6 that is configured but does not reach the host usually does not fail: the connect hangs
	until it times out. The price is that a host whose first address needs longer than this, and
	whose other address does not work, cannot be reached. The same as in libnetservices.
*/
static constexpr bigtime_t kFallbackConnectTimeout = 5000000;


/*!
	\brief The timeout for opening the connection of a request that has no timeout.

	All connections of a session are opened by its control thread, so a server that never answers
	must not keep it forever. This is the limit the TCP stack has for a connect
	(TCP_CONNECTION_TIMEOUT); here it also applies to each wait in the TLS handshake.
*/
static constexpr bigtime_t kDefaultConnectTimeout = 75000000;


static int
port_for(const BUrl& url)
{
	if (url.HasPort())
		return url.Port();
	return url.Protocol() == "http" ? 80 : 443;
}


/*!
	\brief Whether two URLs have the same origin: scheme, host and port (RFC 6454 section 4).
*/
static bool
same_origin(const BUrl& a, const BUrl& b)
{
	return a.Protocol() == b.Protocol() && a.Host().ICompare(b.Host()) == 0
		&& port_for(a) == port_for(b);
}


/*!
	\brief Whether a failed TCP connect is worth retrying with another address of the host.
*/
static bool
is_unreachable_error(status_t error)
{
	switch (error) {
		case B_TIMED_OUT:
		case ECONNREFUSED:
		case ECONNRESET:
		case ENETUNREACH:
		case ENETDOWN:
		case EHOSTUNREACH:
		case EHOSTDOWN:
		case EADDRNOTAVAIL:
			return true;
		default:
			return false;
	}
}


/*!
	\brief BSecureSocket that does the TLS handshake separately from the TCP connect.

	Connect the socket with BSocket::Connect() first.
*/
class TlsSocket : public BSecureSocket {
public:
	status_t StartTls(const char* hostName)
	{
		if (auto status = InitCheck(); status != B_OK)
			return status;
		return _SetupConnect(hostName);
	}
};


struct CounterDeleter {
	void operator()(int32* counter) const noexcept { atomic_add(counter, -1); }
};


class BHttpSession::Request
{
public:
	Request(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer);

	Request(Request& original, const Redirect& redirect);

	// States
	enum RequestState { InitialState, Connected, RequestSent, ContentReceived };
	RequestState State() const noexcept { return fRequestStatus; }

	// Result Helpers
	std::shared_ptr<HttpResultPrivate> Result() { return fResult; }
	void SetError(std::exception_ptr e);

	// Helpers for maintaining the connection count
	std::pair<BString, int> GetHost() const;
	void SetCounter(int32* counter) noexcept;

	// Operational methods
	void ResolveHostName();
	void OpenConnection(const std::function<bool()>& isCancelled);
	void TransferRequest();
	bool ReceiveResult();
	void Disconnect() noexcept;
	void AbandonSocket() noexcept;

	// Object information
	int Socket() const noexcept { return fSocket->Socket(); }
	int32 Id() const noexcept { return fResult->id; }
	bool CanCancel() const noexcept { return fResult->CanCancel(); }

	// Inactivity timeout (the request's Timeout(), per read or write)
	bigtime_t Deadline() const noexcept { return fDeadline; }
	void ResetDeadline() noexcept;

	// Message helper
	void SendMessage(uint32 what, std::function<void(BMessage&)> dataFunc = nullptr) const;

private:
	BHttpRequest fRequest;

	// Request state/events
	RequestState fRequestStatus = InitialState;

	// Communication
	BMessenger fObserver;
	std::shared_ptr<HttpResultPrivate> fResult;

	// Connection
	BNetworkAddress fRemoteAddress;
	std::unique_ptr<BSocket> fSocket;

	// Sending and receiving
	HttpBuffer fBuffer;
	HttpSerializer fSerializer;
	HttpParser fParser;

	// Receive state
	BHttpStatus fStatus;
	BHttpFields fFields;
	bool fResponseStarted = false;

	// Redirection
	bool fMightRedirect = false;
	uint8 fRemainingRedirects;

	// Connection counter
	std::unique_ptr<int32, CounterDeleter> fConnectionCounter;

	// Inactivity timeout
	bigtime_t fDeadline = B_INFINITE_TIMEOUT;
};


class BHttpSession::Impl
{
public:
	Impl();
	~Impl() noexcept;

	BHttpResult Execute(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer);
	void Cancel(int32 identifier);
	void SetMaxConnectionsPerHost(size_t maxConnections);
	void SetMaxHosts(size_t maxConnections);

private:
		// Thread functions
	static status_t ControlThreadEntry(void* arg);
	static status_t DataThreadEntry(void* arg);
	static status_t ControlThreadFunc(void* arg);
	static status_t DataThreadFunc(void* arg);

	// Helper functions
	std::vector<BHttpSession::Request> GetRequestsForControlThread();
	void SetFailed(BError& error);

private:
		// constants (can be accessed unlocked)
	const sem_id fControlQueueSem;
	const sem_id fDataQueueSem;
	const thread_id fControlThread;
	const thread_id fDataThread;

	// locking mechanism
	BLocker fLock;
	std::atomic<bool> fQuitting = false;

	// queues & shared data
	std::list<BHttpSession::Request> fControlQueue;
	std::deque<BHttpSession::Request> fDataQueue;
	std::vector<int32> fCancelList;
	std::map<int32, bool> fConnecting;
		// the requests that the control thread took from its queue to connect
		// them, and whether they were cancelled since
	std::exception_ptr fFailure;
		// set when one of the threads ended because of an internal error

	// data owned by the controlThread
	using Host = std::pair<BString, int>;
	std::map<Host, int32> fConnectionCount;

	// data that can only be accessed atomically
	std::atomic<size_t> fMaxConnectionsPerHost = 2;
	std::atomic<size_t> fMaxHosts = 10;

	// data owned by the dataThread
	std::map<int, BHttpSession::Request> connectionMap;
	std::vector<object_wait_info> objectList;
};


struct BHttpSession::Redirect {
	BUrl url;
	bool redirectToGet;
};


// #pragma mark -- BHttpSession::Impl


BHttpSession::Impl::Impl()
	:
	fControlQueueSem(create_sem(0, "http:control")),
	fDataQueueSem(create_sem(0, "http:data")),
	fControlThread(spawn_thread(ControlThreadEntry, "http:control", B_NORMAL_PRIORITY, this)),
	fDataThread(spawn_thread(DataThreadEntry, "http:data", B_NORMAL_PRIORITY, this))
{
	// check initialization of semaphores
	if (fControlQueueSem < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create control queue semaphore");
	if (fDataQueueSem < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create data queue semaphore");

	// set up internal threads
	if (fControlThread < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create control thread");
	if (resume_thread(fControlThread) != B_OK)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot resume control thread");

	if (fDataThread < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create data thread");
	if (resume_thread(fDataThread) != B_OK)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot resume data thread");
}


BHttpSession::Impl::~Impl() noexcept
{
	fQuitting.store(true);
	delete_sem(fControlQueueSem);
	delete_sem(fDataQueueSem);
	status_t threadResult;
	while (wait_for_thread(fControlThread, &threadResult) == B_INTERRUPTED)
		;
		// The control thread waits for the data thread
}


BHttpResult
BHttpSession::Impl::Execute(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer)
{
	auto wRequest = Request(std::move(request), std::move(target), observer);

	auto retval = BHttpResult(wRequest.Result());
	auto lock = AutoLocker<BLocker>(fLock);
	if (fFailure) {
		wRequest.SetError(fFailure);
		return retval;
	}
	fControlQueue.push_back(std::move(wRequest));
	release_sem(fControlQueueSem);
	return retval;
}


void
BHttpSession::Impl::Cancel(int32 identifier)
{
	auto lock = AutoLocker<BLocker>(fLock);
	// Check if the item is on the control queue
	fControlQueue.remove_if([&identifier](auto& request) {
		if (request.Id() == identifier) {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
			} catch (...) {
				request.SetError(std::current_exception());
			}
			return true;
		}
		return false;
	});

	// The control thread may be connecting it; the data thread does not know it then
	if (auto it = fConnecting.find(identifier); it != fConnecting.end()) {
		it->second = true;
		return;
	}

	// Get it on the list for deletion in the data queue
	fCancelList.push_back(identifier);
	release_sem(fDataQueueSem);
}


void
BHttpSession::Impl::SetMaxConnectionsPerHost(size_t maxConnections)
{
	if (maxConnections <= 0 || maxConnections >= INT32_MAX) {
		throw BRuntimeError(
			__PRETTY_FUNCTION__, "MaxConnectionsPerHost must be between 1 and INT32_MAX");
	}
	fMaxConnectionsPerHost.store(maxConnections, std::memory_order_relaxed);
}


void
BHttpSession::Impl::SetMaxHosts(size_t maxConnections)
{
	if (maxConnections <= 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "MaxHosts must be 1 or more");
	fMaxHosts.store(maxConnections, std::memory_order_relaxed);
}


/*!
	\brief Put the session in the failed state, after an internal error ended one of its threads.

	The requests in the queues get the error, and so do all later ones.
*/
void
BHttpSession::Impl::SetFailed(BError& error)
{
	status_t status = B_ERROR;
	if (auto systemError = dynamic_cast<BSystemError*>(&error))
		status = systemError->Error();

	auto lock = AutoLocker<BLocker>(fLock);
	if (!fFailure) {
		fFailure = std::make_exception_ptr(BNetworkRequestError(__PRETTY_FUNCTION__,
			BNetworkRequestError::SystemError, status, error.DebugMessage()));
	}

	for (auto& request: fControlQueue)
		request.SetError(fFailure);
	fControlQueue.clear();
	for (auto& request: fDataQueue)
		request.SetError(fFailure);
	fDataQueue.clear();
}


/*static*/ status_t
BHttpSession::Impl::ControlThreadEntry(void* arg)
{
	BHttpSession::Impl* impl = static_cast<BHttpSession::Impl*>(arg);
	try {
		return ControlThreadFunc(arg);
	} catch (BError& error) {
		impl->SetFailed(error);
	}

	// The data thread finishes the requests that are already connected. The
	// destructor only waits for this thread, so it must not end first.
	status_t threadResult;
	while (wait_for_thread(impl->fDataThread, &threadResult) == B_INTERRUPTED)
		;
	return B_ERROR;
}


/*static*/ status_t
BHttpSession::Impl::DataThreadEntry(void* arg)
{
	BHttpSession::Impl* impl = static_cast<BHttpSession::Impl*>(arg);
	try {
		return DataThreadFunc(arg);
	} catch (BError& error) {
		impl->SetFailed(error);
	}

	// fFailure does not change once it is set
	for (auto& entry: impl->connectionMap)
		entry.second.SetError(impl->fFailure);
	impl->connectionMap.clear();
	return B_ERROR;
}


/*static*/ status_t
BHttpSession::Impl::ControlThreadFunc(void* arg)
{
	BHttpSession::Impl* impl = static_cast<BHttpSession::Impl*>(arg);

	// Outer loop to use the fControlQueueSem when new items have entered the queue
	while (true) {
		if (auto status = acquire_sem(impl->fControlQueueSem); status == B_INTERRUPTED)
			continue;
		else if (status != B_OK) {
			// Most likely B_BAD_SEM_ID indicating that the sem was deleted; go to cleanup
			break;
		}

		// Check if we have woken up because we are quitting
		if (impl->fQuitting.load())
			break;

		// Get items to process (locking done by the helper)
		auto requests = impl->GetRequestsForControlThread();
		if (requests.size() == 0)
			continue;

		for (auto& request: requests) {
			auto isCancelled = [impl, id = request.Id()]() {
				auto lock = AutoLocker<BLocker>(impl->fLock);
				return impl->fQuitting.load() || impl->fConnecting[id];
			};

			std::exception_ptr error;
			try {
				if (!isCancelled())
					request.ResolveHostName();
				if (!isCancelled())
					request.OpenConnection(isCancelled);
			} catch (...) {
				error = std::current_exception();
			}

			impl->fLock.Lock();
			if (impl->fQuitting.load() || impl->fConnecting[request.Id()]) {
				error = std::make_exception_ptr(BNetworkRequestError(
					__PRETTY_FUNCTION__, BNetworkRequestError::Canceled));
			} else if (!error && impl->fFailure) {
				// The data thread is gone
				error = impl->fFailure;
			}
			// From here on Cancel() leaves the request to the data thread
			impl->fConnecting.erase(request.Id());
			if (!error)
				impl->fDataQueue.push_back(std::move(request));
			impl->fLock.Unlock();

			if (error) {
				request.SetError(error);
				// Do not add the request back to the queue; release the sem to do another round
				// in case there is another item waiting because the limits of concurrent requests
				// were reached
				release_sem(impl->fControlQueueSem);
				continue;
			}

			release_sem(impl->fDataQueueSem);
		}
	}

	// Clean up and make sure we are quitting
	if (impl->fQuitting.load()) {
		// First wait for the data thread to complete. The destructor can
		// interrupt this, as its wait_for_thread() also resumes this thread.
		status_t threadResult;
		while (wait_for_thread(impl->fDataThread, &threadResult) == B_INTERRUPTED)
			;
		// Cancel all requests, including those that were connected after the
		// data thread stopped reading its queue
		try {
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
		} catch (...) {
			for (auto& request: impl->fControlQueue)
				request.SetError(std::current_exception());
			for (auto& request: impl->fDataQueue)
				request.SetError(std::current_exception());
		}
		// The requests in the data queue still count as connections in
		// fConnectionCount, which is destroyed before the queue.
		impl->fDataQueue.clear();
	} else {
		throw BRuntimeError(
			__PRETTY_FUNCTION__, "Unknown reason that the controlQueueSem is deleted");
	}

	// Cleanup: wait for data thread
	return B_OK;
}


static constexpr uint16 EVENT_CANCELLED = 0x4000;
static constexpr uint16 EVENT_TIMED_OUT = 0x2000;


/*static*/ status_t
BHttpSession::Impl::DataThreadFunc(void* arg)
{
	BHttpSession::Impl* data = static_cast<BHttpSession::Impl*>(arg);

	// initial initialization of wait list
	data->objectList.push_back(
		object_wait_info{data->fDataQueueSem, B_OBJECT_TYPE_SEMAPHORE, B_EVENT_ACQUIRE_SEMAPHORE});

	while (true) {
		// Wake up for the earliest inactivity deadline, if there is one
		bigtime_t deadline = B_INFINITE_TIMEOUT;
		for (const auto& entry: data->connectionMap)
			deadline = std::min(deadline, entry.second.Deadline());

		ssize_t status;
		if (deadline == B_INFINITE_TIMEOUT) {
			status = wait_for_objects(data->objectList.data(),
				data->objectList.size());
		} else {
			status = wait_for_objects_etc(data->objectList.data(),
				data->objectList.size(), B_ABSOLUTE_TIMEOUT, deadline);
		}
		if (status == B_INTERRUPTED)
			continue;
		else if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
			// Nothing happened; the expired requests are handled below
			for (auto& item: data->objectList)
				item.events = 0;
		} else if (status < 0) {
			// Something went inexplicably wrong
			throw BSystemError("wait_for_objects()", status);
		}

		// First check if the change is in acquiring the sem, meaning that
		// there are new requests to be scheduled
		if (data->objectList[0].events == B_EVENT_ACQUIRE_SEMAPHORE) {
			if (auto status = acquire_sem(data->fDataQueueSem); status == B_INTERRUPTED)
				continue;
			else if (status != B_OK) {
				// Most likely B_BAD_SEM_ID indicating that the sem was deleted
				break;
			}

			// Process the cancelList and dataQueue. Note that there might
			// be a situation where a request is cancelled and added in the
			// same iteration, but that is taken care by this algorithm.
			data->fLock.Lock();
			while (!data->fDataQueue.empty()) {
				auto request = std::move(data->fDataQueue.front());
				data->fDataQueue.pop_front();
				auto socket = request.Socket();
				request.ResetDeadline();

				data->connectionMap.insert(std::make_pair(socket, std::move(request)));

				// Add to objectList
				data->objectList.push_back(
					object_wait_info{socket, B_OBJECT_TYPE_FD, B_EVENT_WRITE});
			}

			for (auto id: data->fCancelList) {
				// To cancel, we set a special event status on the
				// object_wait_info list so that we can handle it below.
				// Find the entry by socket: new requests are appended to the
				// list, so it need not be in connectionMap (socket) order.
				for (auto it = data->connectionMap.cbegin(); it != data->connectionMap.cend();
					it++) {
					if (it->second.Id() != id)
						continue;
					for (auto& item: data->objectList) {
						if (item.type == B_OBJECT_TYPE_FD && item.object == it->first) {
							item.events = EVENT_CANCELLED;
							break;
						}
					}
					break;
				}
			}
			data->fCancelList.clear();
			data->fLock.Unlock();
		} else if ((data->objectList[0].events & B_EVENT_INVALID) == B_EVENT_INVALID) {
			// The semaphore has been deleted. Start the cleanup
			break;
		}

		// Requests with nothing to do past their deadline have timed out
		bigtime_t now = system_time();
		for (auto& item: data->objectList) {
			if (item.type != B_OBJECT_TYPE_FD || item.events != 0)
				continue;
			auto it = data->connectionMap.find(item.object);
			if (it != data->connectionMap.end() && it->second.Deadline() <= now)
				item.events = EVENT_TIMED_OUT;
		}

		// Process all objects that are ready
		bool resizeObjectList = false;
		for (auto& item: data->objectList) {
			if (item.type != B_OBJECT_TYPE_FD)
				continue;
			if ((item.events & B_EVENT_WRITE) == B_EVENT_WRITE) {
				auto& request = data->connectionMap.find(item.object)->second;
				auto error = false;
				try {
					request.TransferRequest();
				} catch (...) {
					request.SetError(std::current_exception());
					error = true;
				}

				if (!error)
					request.ResetDeadline();

				// End failed writes
				if (error) {
					request.Disconnect();
					data->connectionMap.erase(item.object);
					release_sem(data->fControlQueueSem);
						// wake up control thread; there may queued requests unblocked.
					resizeObjectList = true;
				}
			} else if ((item.events & B_EVENT_READ) == B_EVENT_READ) {
				auto& request = data->connectionMap.find(item.object)->second;
				auto finished = false;
				try {
					if (request.CanCancel())
						finished = true;
					else
						finished = request.ReceiveResult();
				} catch (const Redirect& r) {
					// Request is redirected, send back to the controlThread
					// Move existing request into a new request and hand over to the control queue
					try {
						auto lock = AutoLocker<BLocker>(data->fLock);
						if (data->fFailure)
							std::rethrow_exception(data->fFailure);
						data->fControlQueue.emplace_back(request, r);
						release_sem(data->fControlQueueSem);
					} catch (...) {
						// The new URL cannot be used (SetUrl() threw, for
						// example for an ftp: URL). The sibling handler below
						// does not catch what is thrown in this one.
						request.SetError(std::current_exception());
					}

					finished = true;
				} catch (...) {
					request.SetError(std::current_exception());
					finished = true;
				}

				if (!finished)
					request.ResetDeadline();

				if (finished) {
					// Clean up finished requests; including redirected requests
					request.Disconnect();
					data->connectionMap.erase(item.object);
					release_sem(data->fControlQueueSem);
						// wake up control thread; there may queued requests unblocked.
					resizeObjectList = true;
				}
			} else if ((item.events & B_EVENT_DISCONNECTED) == B_EVENT_DISCONNECTED) {
				auto& request = data->connectionMap.find(item.object)->second;
				try {
					throw BNetworkRequestError(
						__PRETTY_FUNCTION__, BNetworkRequestError::NetworkError);
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(item.object);
				resizeObjectList = true;
			} else if ((item.events & EVENT_CANCELLED) == EVENT_CANCELLED) {
				auto& request = data->connectionMap.find(item.object)->second;
				request.Disconnect();
				try {
					throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(item.object);
				release_sem(data->fControlQueueSem);
					// wake up control thread; there may queued requests unblocked.
				resizeObjectList = true;
			} else if ((item.events & EVENT_TIMED_OUT) == EVENT_TIMED_OUT) {
				auto& request = data->connectionMap.find(item.object)->second;
				request.Disconnect();
				try {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::NetworkError, B_TIMED_OUT);
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(item.object);
				release_sem(data->fControlQueueSem);
					// wake up control thread; there may queued requests unblocked.
				resizeObjectList = true;
			} else if (item.events == 0) {
				// No events for this item, skip
				continue;
			} else {
				// Likely to be B_EVENT_INVALID: something else in the team
				// closed the socket. Only this request fails. The descriptor
				// number may be in use again, so it must not be closed here.
				auto& request = data->connectionMap.find(item.object)->second;
				request.AbandonSocket();
				try {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::SystemError, B_FILE_ERROR,
						"Socket was deleted at an unexpected time");
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(item.object);
				release_sem(data->fControlQueueSem);
					// wake up control thread; there may be queued requests unblocked.
				resizeObjectList = true;
			}
		}

		// Reset objectList
		data->objectList[0].events = B_EVENT_ACQUIRE_SEMAPHORE;
		if (resizeObjectList)
			data->objectList.resize(data->connectionMap.size() + 1);

		auto i = 1;
		for (auto it = data->connectionMap.cbegin(); it != data->connectionMap.cend(); it++) {
			data->objectList[i].object = it->first;
			if (it->second.State() == Request::InitialState)
				throw BRuntimeError(__PRETTY_FUNCTION__, "Invalid state of request");
			else if (it->second.State() == Request::Connected)
				data->objectList[i].events = B_EVENT_WRITE | B_EVENT_DISCONNECTED;
			else
				data->objectList[i].events = B_EVENT_READ | B_EVENT_DISCONNECTED;
			i++;
		}
	}
	// Clean up and make sure we are quitting
	if (data->fQuitting.load()) {
		// Cancel all requests
		for (auto it = data->connectionMap.begin(); it != data->connectionMap.end(); it++) {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
			} catch (...) {
				it->second.SetError(std::current_exception());
			}
		}
	} else {
		throw BRuntimeError(__PRETTY_FUNCTION__, "Unknown reason that the dataQueueSem is deleted");
	}

	return B_OK;
}


/*!
	\brief Internal helper that filters the lists of requests to guard against the concurrent
		requests limit.

	This method will do the locking of the internal structure.
*/
std::vector<BHttpSession::Request>
BHttpSession::Impl::GetRequestsForControlThread()
{
	std::vector<BHttpSession::Request> requests;

	// Clean up connection list if it is at the max number of hosts
	if (fConnectionCount.size() >= fMaxHosts.load()) {
		for (auto it = fConnectionCount.begin(); it != fConnectionCount.end();) {
			if (atomic_get(std::addressof(it->second)) == 0) {
				it = fConnectionCount.erase(it);
			} else {
				it++;
			}
		}
	}

	// Process the list of pending requests and review if they can be started.
	auto lock = AutoLocker<BLocker>(fLock);
	fControlQueue.remove_if([this, &requests](auto& request) {
		auto host = request.GetHost();
		auto it = fConnectionCount.find(host);
		if (it != fConnectionCount.end()) {
			if (static_cast<size_t>(atomic_get(std::addressof(it->second)))
				>= fMaxConnectionsPerHost.load(std::memory_order_relaxed)) {
				request.SendMessage(UrlEvent::DebugMessage, [](BMessage& msg) {
					msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugWarning);
					msg.AddString(UrlEventData::DebugMessage,
						"Request is queued: too many active connections for host");
				});
				return false;
			} else {
				atomic_add(std::addressof(it->second), 1);
				request.SetCounter(std::addressof(it->second));
			}
		} else {
			if (fConnectionCount.size() == fMaxHosts.load()) {
				request.SendMessage(UrlEvent::DebugMessage, [](BMessage& msg) {
					msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugWarning);
					msg.AddString(UrlEventData::DebugMessage,
						"Request is queued: maximum number of concurrent hosts");
				});
				return false;
			}
			auto [newIt, success] = fConnectionCount.insert({host, 1});
			if (!success) {
				// Cannot happen, the host was not found above
				request.SetError(std::make_exception_ptr(BNetworkRequestError(
					__PRETTY_FUNCTION__, BNetworkRequestError::SystemError, B_ERROR,
					"Cannot insert into fConnectionCount")));
				return true;
			}
			request.SetCounter(std::addressof(newIt->second));
		}
		fConnecting[request.Id()] = false;
		requests.emplace_back(std::move(request));
		return true;
	});
	return requests;
}


// #pragma mark -- BHttpSession (public interface)


BHttpSession::BHttpSession()
{
	fImpl = std::make_shared<BHttpSession::Impl>();
}


BHttpSession::~BHttpSession() = default;


BHttpSession::BHttpSession(const BHttpSession&) noexcept = default;


BHttpSession& BHttpSession::operator=(const BHttpSession&) noexcept = default;


BHttpResult
BHttpSession::Execute(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer)
{
	return fImpl->Execute(std::move(request), std::move(target), observer);
}


void
BHttpSession::Cancel(int32 identifier)
{
	fImpl->Cancel(identifier);
}


void
BHttpSession::Cancel(const BHttpResult& request)
{
	fImpl->Cancel(request.Identity());
}


void
BHttpSession::SetMaxConnectionsPerHost(size_t maxConnections)
{
	fImpl->SetMaxConnectionsPerHost(maxConnections);
}


void
BHttpSession::SetMaxHosts(size_t maxConnections)
{
	fImpl->SetMaxHosts(maxConnections);
}


// #pragma mark -- BHttpSession::Request (helpers)
BHttpSession::Request::Request(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer)
	:
	fRequest(std::move(request)),
	fObserver(observer)
{
	auto identifier = get_netservices_request_identifier();

	// interpret the remaining redirects
	fRemainingRedirects = fRequest.MaxRedirections();

	// create shared data
	fResult = std::make_shared<HttpResultPrivate>(identifier);

	// check if there is a target
	if (target.HasValue())
		fResult->bodyTarget = std::move(target);
	fParser.SetLimitDecompressedBody(!fResult->bodyTarget.HasValue());

	// inform the parser when we do a HEAD request, so not to expect content
	if (fRequest.Method() == BHttpMethod::Head)
		fParser.SetNoContent();
}


BHttpSession::Request::Request(Request& original, const BHttpSession::Redirect& redirect)
	:
	fRequest(std::move(original.fRequest)),
	fObserver(original.fObserver),
	fResult(original.fResult)
{
	// The credentials and cookies set for the original URL are not for another origin.
	if (!same_origin(fRequest.Url(), redirect.url)) {
		fRequest.ClearAuthentication();
		BHttpFields fields = fRequest.Fields();
		fields.RemoveField("Authorization"sv);
		fields.RemoveField("Cookie"sv);
		fRequest.SetFields(fields);
	}

	// update the original request with the new location
	fRequest.SetUrl(redirect.url);

	if (redirect.redirectToGet
		&& (fRequest.Method() != BHttpMethod::Head && fRequest.Method() != BHttpMethod::Get)) {
		fRequest.SetMethod(BHttpMethod::Get);
		fRequest.ClearRequestBody();
	}

	fRemainingRedirects = original.fRemainingRedirects - 1;
	fParser.SetLimitDecompressedBody(!fResult->bodyTarget.HasValue());

	// inform the parser when we do a HEAD request, so not to expect content
	if (fRequest.Method() == BHttpMethod::Head)
		fParser.SetNoContent();
}


/*!
	\brief Helper that sets the error in the result to \a e and notifies the listeners.
*/
void
BHttpSession::Request::SetError(std::exception_ptr e)
{
	fResult->SetError(e);
	SendMessage(UrlEvent::DebugMessage, [&e](BMessage& msg) {
		msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugError);
		try {
			std::rethrow_exception(e);
		} catch (BError& error) {
			msg.AddString(UrlEventData::DebugMessage, error.DebugMessage());
		} catch (std::exception& error) {
			msg.AddString(UrlEventData::DebugMessage, error.what());
		} catch (...) {
			msg.AddString(UrlEventData::DebugMessage, "Unknown exception");
		}
	});
	SendMessage(UrlEvent::RequestCompleted,
		[](BMessage& msg) { msg.AddBool(UrlEventData::Success, false); });
}


std::pair<BString, int>
BHttpSession::Request::GetHost() const
{
	return {fRequest.Url().Host(), fRequest.Url().Port()};
}


void
BHttpSession::Request::SetCounter(int32* counter) noexcept
{
	fConnectionCounter = std::unique_ptr<int32, CounterDeleter>(counter);
}


/*!
	\brief Resolve the hostname for a request
*/
void
BHttpSession::Request::ResolveHostName()
{
	int port;
	if (fRequest.Url().HasPort())
		port = fRequest.Url().Port();
	else if (fRequest.Url().Protocol() == "https")
		port = 443;
	else
		port = 80;

	// TODO: proxy
	if (auto status = fRemoteAddress.SetTo(fRequest.Url().Host(), port); status != B_OK) {
		throw BNetworkRequestError(
			"BNetworkAddress::SetTo()", BNetworkRequestError::HostnameError, status);
	}

	SendMessage(UrlEvent::HostNameResolved,
		[this](BMessage& msg) { msg.AddString(UrlEventData::HostName, fRequest.Url().Host()); });
}


/*!
	\brief Open the connection and make the socket non-blocking after opening it

	BNetworkAddress prefers IPv6, which may be configured without working. When the host cannot be
	reached at fRemoteAddress, this tries its first address of the other family, unless the request
	was cancelled by then. Only a failed TCP connect does that: once the TCP connection is up, the
	host can be reached, and TLS would only fail there again. A request that was cancelled during the
	connect does not start the TLS handshake; the caller has to check for that.

	This blocks the control thread, and with it all requests that are not connected yet, for at most
	kFallbackConnectTimeout plus the timeout of the request (kDefaultConnectTimeout if it has none),
	and for https also that timeout for each wait in the TLS handshake.
*/
void
BHttpSession::Request::OpenConnection(const std::function<bool()>& isCancelled)
{
	bigtime_t timeout = fRequest.Timeout();
	if (timeout <= 0 || timeout == B_INFINITE_TIMEOUT)
		timeout = kDefaultConnectTimeout;

	// The host's first address of the other family, if it has one. This asks the cached resolver
	// that ResolveHostName() used: a lookup for that family only would query DNS again.
	const BString hostName = fRemoteAddress.HostName();
	const int otherFamily = fRemoteAddress.Family() == AF_INET6 ? AF_INET : AF_INET6;
	auto resolver = BNetworkAddressResolver::Resolve(hostName.String(), fRemoteAddress.Port());
	BNetworkAddress other;
	uint32 cookie = 0;
	bool canFallBack = resolver.IsSet()
		&& resolver->GetNextAddress(otherFamily, &cookie, other) == B_OK;

	TlsSocket* tlsSocket = nullptr;
	while (true) {
		// Set up the socket
		if (fRequest.Url().Protocol() == "https") {
			// To do: secure socket with callbacks to check certificates
			tlsSocket = new TlsSocket();
			fSocket.reset(tlsSocket);
		} else
			fSocket = std::make_unique<BSocket>();

		// Open the TCP connection only, also for https
		auto status = fSocket->BSocket::Connect(fRemoteAddress,
			canFallBack ? std::min(timeout, kFallbackConnectTimeout) : timeout);
		if (status == B_OK)
			break;

		// The socket blocks, so B_WOULD_BLOCK means that the connect timed out
		if (status == B_WOULD_BLOCK)
			status = B_TIMED_OUT;

		if (!canFallBack || !is_unreachable_error(status) || isCancelled()) {
			// TODO: inform listeners that the connection failed
			throw BNetworkRequestError(
				"BSocket::Connect()", BNetworkRequestError::NetworkError, status);
		}

		SendMessage(UrlEvent::DebugMessage, [this, &other, status](BMessage& msg) {
			BString text;
			text.SetToFormat("Cannot connect to %s: %s. Trying %s instead.",
				fRemoteAddress.ToString().String(), strerror(status), other.ToString().String());
			msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugWarning);
			msg.AddString(UrlEventData::DebugMessage, text);
		});
		fRemoteAddress = other;
		canFallBack = false;
	}

	if (tlsSocket != nullptr) {
		// The control thread sets the error of a cancelled request
		if (isCancelled())
			return;

		// The handshake gets the whole timeout, not what was set for the connect
		fSocket->SetTimeout(timeout);
		if (auto status = tlsSocket->StartTls(hostName.String()); status != B_OK) {
			throw BNetworkRequestError(
				"BSecureSocket::Connect()", BNetworkRequestError::NetworkError, status);
		}
	}

	// Make the rest of the interaction non-blocking
	auto flags = fcntl(fSocket->Socket(), F_GETFL, 0);
	if (flags == -1)
		throw BRuntimeError("fcntl()", "Error getting socket flags");
	if (fcntl(fSocket->Socket(), F_SETFL, flags | O_NONBLOCK) != 0)
		throw BRuntimeError("fcntl()", "Error setting non-blocking flag on socket");

	SendMessage(UrlEvent::ConnectionOpened);

	fRequestStatus = Connected;
}


/*!
	\brief Transfer data from the request to the socket.

	\returns \c true if the request is complete, or false if there is more.
*/
void
BHttpSession::Request::TransferRequest()
{
	// Assert that we are in the right state
	if (fRequestStatus != Connected)
		throw BRuntimeError(
			__PRETTY_FUNCTION__, "Write request for object that is not in the Connected state");

	if (!fSerializer.IsInitialized())
		fSerializer.SetTo(fBuffer, fRequest);

	auto currentBytesWritten = fSerializer.Serialize(fBuffer, fSocket.get());

	if (currentBytesWritten > 0) {
		SendMessage(UrlEvent::UploadProgress, [this](BMessage& msg) {
			msg.AddInt64(UrlEventData::NumBytes, fSerializer.BodyBytesTransferred());
			if (auto totalSize = fSerializer.BodyBytesTotal())
				msg.AddInt64(UrlEventData::TotalBytes, totalSize.value());
		});
	}

	if (fSerializer.Complete())
		fRequestStatus = RequestSent;
}


/*!
	\brief Transfer data from the socket and parse the result.

	\returns \c true if the request is complete, or false if there is more.
*/
bool
BHttpSession::Request::ReceiveResult()
{
	// A status or field line can only be parsed once it is all in the buffer.
	// If the buffer is full without a complete line, make room for a longer
	// one, up to kMaxHeaderLineSize.
	if (fParser.State() == HttpInputStreamState::StatusLine
		|| fParser.State() == HttpInputStreamState::Fields) {
		fBuffer.Flush();
		if (fBuffer.RemainingBytes() == fBuffer.Capacity()) {
			if (fBuffer.Capacity() >= static_cast<size_t>(kMaxHeaderLineSize)) {
				throw BNetworkRequestError(__PRETTY_FUNCTION__,
					BNetworkRequestError::ProtocolError,
					"A status or header line is too long");
			}
			fBuffer.Reserve(std::min(fBuffer.Capacity() * 2,
				static_cast<size_t>(kMaxHeaderLineSize)));
		}
	}

	// First: stream data from the socket
	auto bytesRead = fBuffer.ReadFrom(fSocket.get());

	if (bytesRead == B_WOULD_BLOCK || bytesRead == B_INTERRUPTED)
		return false;

	auto readEnd = bytesRead == 0;

	// Parse the content in the buffer
parseResponse:
	switch (fParser.State()) {
		case HttpInputStreamState::StatusLine:
		{
			if (!fResponseStarted && fBuffer.RemainingBytes() > 0) {
				// The first bytes of the response have arrived. Not again for
				// the final response after an interim (1xx) one.
				fResponseStarted = true;
				SendMessage(UrlEvent::ResponseStarted);
			}

			if (fParser.ParseStatus(fBuffer, fStatus)) {
				// the status headers are now received, decide what to do next

				// Determine if we can handle redirects; else notify of receiving status
				if (fRemainingRedirects > 0) {
					switch (fStatus.StatusCode()) {
						case BHttpStatusCode::MovedPermanently:
						case BHttpStatusCode::TemporaryRedirect:
						case BHttpStatusCode::PermanentRedirect:
							// These redirects require the request body to be sent again. It this is
							// possible, BHttpRequest::RewindBody() will return true in which case
							// we can handle the redirect.
							if (!fRequest.RewindBody())
								break;
							[[fallthrough]];
						case BHttpStatusCode::Found:
						case BHttpStatusCode::SeeOther:
							// These redirects redirect to GET, so we don't care if we can rewind
							// the body; in this case redirect
							fMightRedirect = true;
							break;
						default:
							break;
					}
				}

				if ((fStatus.StatusClass() == BHttpStatusClass::ClientError
						|| fStatus.StatusClass() == BHttpStatusClass::ServerError)
					&& fRequest.StopOnError()) {
					fRequestStatus = ContentReceived;
					fResult->SetStatus(std::move(fStatus));
					fResult->SetFields(BHttpFields());
					fResult->SetBody();
					SendMessage(UrlEvent::RequestCompleted,
						[](BMessage& msg) { msg.AddBool(UrlEventData::Success, true); });
					return true;
				}

				const bool interim
					= fStatus.StatusClass() == BHttpStatusClass::Informational;
				if (!fMightRedirect && !interim) {
					// we are not redirecting and there is no error, so inform listeners
					SendMessage(UrlEvent::HttpStatus, [this](BMessage& msg) {
						msg.AddInt16(UrlEventData::HttpStatusCode, fStatus.code);
					});
					fResult->SetStatus(BHttpStatus{fStatus.code, std::move(fStatus.text)});
				}
			} else {
				// We do not have enough data for the status line yet
				if (readEnd) {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::ProtocolError,
						"Response did not include a complete status line");
				}
				return false;
			}
			[[fallthrough]];
		}
		case HttpInputStreamState::Fields:
		{
			if (!fParser.ParseFields(fBuffer, fFields)) {
				// there may be more headers to receive, throw an error if there will be no more
				if (readEnd) {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::ProtocolError,
						"Response did not include a complete header section");
				}
				break;
			}

			if (fParser.State() == HttpInputStreamState::StatusLine) {
				// That was an interim (1xx) response: drop its fields and parse
				// the final response, which may already be in the buffer, so do
				// not wait for the socket.
				fFields.MakeEmpty();
				goto parseResponse;
			}

			// The headers have been received, now set up the rest of the response handling

			// Handle redirects
			if (fMightRedirect) {
				auto redirectToGet = false;
				switch (fStatus.StatusCode()) {
					case BHttpStatusCode::Found:
					case BHttpStatusCode::SeeOther:
						// 302 and 303 redirections convert all requests to GET request, except for
						// HEAD
						redirectToGet = true;
						[[fallthrough]];
					case BHttpStatusCode::MovedPermanently:
					case BHttpStatusCode::TemporaryRedirect:
					case BHttpStatusCode::PermanentRedirect:
					{
						auto locationField = fFields.FindField("Location");
						if (locationField == fFields.end()) {
							throw BNetworkRequestError(__PRETTY_FUNCTION__,
								BNetworkRequestError::ProtocolError,
								"Redirect; the Location field must be present and cannot be found");
						}
						auto locationString = BString(
							(*locationField).Value().data(), (*locationField).Value().size());
						auto redirect = BHttpSession::Redirect{
							BUrl(fRequest.Url(), locationString), redirectToGet};
						if (!redirect.url.IsValid()) {
							throw BNetworkRequestError(__PRETTY_FUNCTION__,
								BNetworkRequestError::ProtocolError,
								"Redirect; invalid URL in the Location field");
						}

						// Notify of redirect
						SendMessage(UrlEvent::HttpRedirect, [&locationString](BMessage& msg) {
							msg.AddString(UrlEventData::HttpRedirectUrl, locationString);
						});
						throw redirect;
					}
					default:
						// ignore other status codes and continue regular processing
						SendMessage(UrlEvent::HttpStatus, [this](BMessage& msg) {
							msg.AddInt16(UrlEventData::HttpStatusCode, fStatus.code);
						});
						fResult->SetStatus(BHttpStatus{fStatus.code, std::move(fStatus.text)});
						break;
				}
			}

			// TODO: Parse received cookies

			// Move headers to the result and inform listener
			fResult->SetFields(std::move(fFields));
			SendMessage(UrlEvent::HttpFields);

			if (!fParser.HasContent()) {
				// Any requests with not content are finished
				fResult->SetBody();
				SendMessage(UrlEvent::RequestCompleted,
					[](BMessage& msg) { msg.AddBool(UrlEventData::Success, true); });
				fRequestStatus = ContentReceived;
				return true;
			}
			[[fallthrough]];
		}
		case HttpInputStreamState::Body:
		{
			size_t bytesWrittenToBody = 0;
				// The bytesWrittenToBody may differ from the bytes parsed from the buffer when
				// there is compression on the incoming stream.
			bytesRead = fParser.ParseBody(
				fBuffer,
				[this, &bytesWrittenToBody](const std::byte* buffer, size_t size) {
					size_t bytesWritten = fResult->WriteToBody(buffer, size);
					bytesWrittenToBody += bytesWritten;
					return bytesWritten;
				},
				readEnd);

			SendMessage(UrlEvent::DownloadProgress, [this, bytesRead](BMessage& msg) {
				msg.AddInt64(UrlEventData::NumBytes, bytesRead);
				if (fParser.BodyBytesTotal())
					msg.AddInt64(UrlEventData::TotalBytes, fParser.BodyBytesTotal().value());
			});

			if (bytesWrittenToBody > 0) {
				SendMessage(UrlEvent::BytesWritten, [bytesWrittenToBody](BMessage& msg) {
					msg.AddInt64(UrlEventData::NumBytes, bytesWrittenToBody);
				});
			}

			if (fParser.Complete()) {
				fResult->SetBody();
				SendMessage(UrlEvent::RequestCompleted,
					[](BMessage& msg) { msg.AddBool(UrlEventData::Success, true); });
				fRequestStatus = ContentReceived;
				return true;
			} else if (readEnd) {
				// the parsing of the body is not complete but we are at the end of the data
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::ProtocolError,
					"Unexpected end of data: more data was expected");
			}

			break;
		}
		default:
			throw BRuntimeError(__PRETTY_FUNCTION__, "Not reachable");
	}

	// There is more to receive
	return false;
}


/*!
	\brief Disconnect the socket. Does not validate if it actually succeeded.
*/
void
BHttpSession::Request::Disconnect() noexcept
{
	fSocket->Disconnect();
}


/*!
	\brief Give up the socket without closing it, because something else closed it already.

	The descriptor number may belong to another file by now. The destructor of BSocket would
	close that one, so the object is leaked on purpose.
*/
void
BHttpSession::Request::AbandonSocket() noexcept
{
	fSocket.release();
}


/*!
	\brief Start the inactivity timeout again from now.

	The request's Timeout() is the longest it may go without being able to
	send or receive anything. An infinite or non-positive timeout means no
	limit.
*/
void
BHttpSession::Request::ResetDeadline() noexcept
{
	bigtime_t timeout = fRequest.Timeout();
	bigtime_t now = system_time();
	if (timeout <= 0 || timeout >= B_INFINITE_TIMEOUT - now)
		fDeadline = B_INFINITE_TIMEOUT;
	else
		fDeadline = now + timeout;
}


/*!
	\brief Send a message to the observer, if one is present

	\param what The code of the message to be sent
	\param dataFunc Optional function that adds additional data to the message.
*/
void
BHttpSession::Request::SendMessage(uint32 what, std::function<void(BMessage&)> dataFunc) const
{
	if (fObserver.IsValid()) {
		BMessage msg(what);
		msg.AddInt32(UrlEventData::Id, fResult->id);
		if (dataFunc)
			dataFunc(msg);
		fObserver.SendMessage(&msg);
	}
}


// #pragma mark -- Message constants


namespace BPrivate::Network::UrlEventData {
const char* HttpStatusCode = "url:httpstatuscode";
const char* SSLCertificate = "url:sslcertificate";
const char* SSLMessage = "url:sslmessage";
const char* HttpRedirectUrl = "url:httpredirecturl";
} // namespace BPrivate::Network::UrlEventData
