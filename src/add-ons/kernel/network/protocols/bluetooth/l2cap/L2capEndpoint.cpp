/*
 * Copyright 2008, Oliver Ruiz Dorantes. All rights reserved.
 * Copyright 2024, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#include "L2capEndpoint.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <Errors.h>
#include <NetBufferUtilities.h>
#include <bluetooth/HCI/btHCI_command.h>

#include "L2capEndpointManager.h"
#include "SupportDefs.h"
#include "l2cap_command.h"
#include "l2cap_internal.h"
#include "l2cap_signal.h"
#include <btDebug.h>


static l2cap_qos sDefaultQOS = {
	.flags = 0x0,
	.service_type = 1,
	.token_rate = 0xffffffff, /* maximum */
	.token_bucket_size = 0xffffffff, /* maximum */
	.peak_bandwidth = 0x00000000, /* maximum */
	.access_latency = 0xffffffff, /* don't care */
	.delay_variation = 0xffffffff /* don't care */
};


static inline status_t
posix_error(status_t error)
{
	if (error == B_TIMED_OUT)
		return B_WOULD_BLOCK;

	return error;
}


// #pragma mark - endpoint


L2capEndpoint::L2capEndpoint(net_socket* socket)
	:
	ProtocolSocket(socket),
	fAcceptSemaphore(-1),
	fState(CLOSED),
	fConnection(NULL),
	fFixedChannel(false),
	fChannelID(L2CAP_NULL_CID),
	fDestinationChannelID(L2CAP_NULL_CID)
{
	CALLED();

	mutex_init(&fLock, "l2cap endpoint");
	fCommandWait.Init(this, "l2cap endpoint command");
	fSendWait.Init(this, "l2cap endpoint send");

	// Set MTU and flow control settings to defaults
	fChannelConfig.incoming_mtu = L2CAP_MTU_DEFAULT;
	memcpy(&fChannelConfig.incoming_flow, &sDefaultQOS, sizeof(l2cap_qos));

	fChannelConfig.outgoing_mtu = L2CAP_MTU_DEFAULT;
	memcpy(&fChannelConfig.outgoing_flow, &sDefaultQOS, sizeof(l2cap_qos));

	fChannelConfig.flush_timeout = L2CAP_FLUSH_TIMEOUT_DEFAULT;
	fChannelConfig.link_timeout  = L2CAP_LINK_TIMEOUT_DEFAULT;

	fConfigState = {};
	fConfigIdent = L2CAP_NULL_IDENT;
	fConfigRetries = 0;
	fConfigPending = false;
	fSecurityDeadline = 0;
	fSecurityAskAt = 0;
	fSecuring = false;
	fSecuringAborted = false;
	fPendingIdent = L2CAP_NULL_IDENT;

	gStackModule->init_fifo(&fReceiveQueue, "l2cap recv", L2CAP_MTU_MAXIMUM);
	gStackModule->init_fifo(&fSendQueue, "l2cap send", L2CAP_MTU_MAXIMUM);
	gStackModule->init_timer(&fSendTimer, L2capEndpoint::_SendTimer, this);
	gStackModule->init_timer(&fConfigTimer, L2capEndpoint::_ConfigTimer, this);
}


L2capEndpoint::~L2capEndpoint()
{
	CALLED();

	gStackModule->cancel_timer(&fConfigTimer);
	gStackModule->wait_for_timer(&fConfigTimer);
	// the send timer goes off again while the device has no room: stopped
	// before its queue goes away
	gStackModule->cancel_timer(&fSendTimer);
	gStackModule->wait_for_timer(&fSendTimer);

	mutex_lock(&fLock);
	mutex_destroy(&fLock);

	ASSERT(fState == CLOSED);

	fCommandWait.NotifyAll(B_ERROR);
	fSendWait.NotifyAll(B_ERROR);

	gStackModule->uninit_fifo(&fReceiveQueue);
	gStackModule->uninit_fifo(&fSendQueue);
}


status_t
L2capEndpoint::_WaitForStateChange(bigtime_t absoluteTimeout)
{
	channel_status state = fState;
	while (fState == state) {
		status_t status = fCommandWait.Wait(&fLock,
			B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, absoluteTimeout);
		if (status != B_OK)
			return posix_error(status);
	}

	return B_OK;
}


status_t
L2capEndpoint::Open()
{
	CALLED();
	return ProtocolSocket::Open();
}


status_t
L2capEndpoint::Shutdown()
{
	CALLED();
	MutexLocker locker(fLock);

	if (fState == CLOSED) {
		// Nothing to do, unless a connect() still waits for its link.
		if (fSecuring) {
			fSecuringAborted = true;
			fCommandWait.NotifyAll();
		}
		return B_OK;
	}
	if (fState == LISTEN) {
		delete_sem(fAcceptSemaphore);
		fAcceptSemaphore = -1;
		gSocketModule->set_max_backlog(socket, 0);
		fState = BOUND;
		locker.Unlock();
		return Unbind();
	}

	if (fFixedChannel) {
		// A fixed channel is open as long as its link: closing the socket
		// just unbinds it, there is no signaling for it on the wire.
		_MarkClosed();
		fCommandWait.NotifyAll();
		return B_OK;
	}

	if (fState == WAIT_FOR_CONNECTION_RSP || fDestinationChannelID == 0) {
		// The remote side never gave us a channel: there is nothing to
		// disconnect. A late response finds the endpoint closed.
		_MarkClosed();
		fCommandWait.NotifyAll();
		return B_OK;
	}

	status_t status;
	bigtime_t timeout;
	if (gStackModule->is_restarted_syscall())
		timeout = gStackModule->restore_syscall_restart_timeout();
	else
		timeout = gStackModule->set_syscall_restart_timeout(socket->receive.timeout);

	// A device that does not answer must not keep the socket from closing
	if (timeout == B_INFINITE_TIMEOUT)
		timeout = system_time() + 5000000;

	// FIXME: If we are currently waiting for a connection or configuration,
	// we need to wait for that command to return (and free its ident on timeout.)

	while (fState > OPEN) {
		status = _WaitForStateChange(timeout);
		if (status != B_OK)
			return status;
	}
	if (fState == CLOSED)
		return B_OK;

	uint8 ident = btCoreData->allocate_command_ident(fConnection, this);
	if (ident == L2CAP_NULL_IDENT)
		return ENOBUFS;
	gSocketModule->acquire_socket(socket);

	status = send_l2cap_disconnection_req(fConnection, ident,
		fDestinationChannelID, fChannelID);
	if (status != B_OK) {
		btCoreData->free_command_ident(fConnection, ident);
		gSocketModule->release_socket(socket);
		return status;
	}

	fState = WAIT_FOR_DISCONNECTION_RSP;

	while (fState != CLOSED) {
		status = _WaitForStateChange(timeout);
		if (status != B_OK) {
			// no answer: the channel is gone for us anyway
			_MarkClosed();
			return status;
		}
	}

	return B_OK;
}


status_t
L2capEndpoint::Close()
{
	return Shutdown();
}


status_t
L2capEndpoint::Free()
{
	CALLED();

	return B_OK;
}


status_t
L2capEndpoint::Bind(const struct sockaddr* _address)
{
	const sockaddr_l2cap* address
		= reinterpret_cast<const sockaddr_l2cap*>(_address);
	if (AddressModule()->is_empty_address(_address, true))
		return B_OK; // We don't need to bind to empty.
	if (!AddressModule()->is_same_family(_address))
		return EAFNOSUPPORT;
	if (address->l2cap_len != sizeof(struct sockaddr_l2cap)
		&& address->l2cap_len != offsetof(struct sockaddr_l2cap, l2cap_cid)) {
		// the older layout, without l2cap_cid, is still taken
		return EAFNOSUPPORT;
	}

	CALLED();
	MutexLocker _(fLock);

	if (fState != CLOSED || fSecuring)
		return EISCONN;

	status_t status = gL2capEndpointManager.Bind(this, *address);
	if (status != B_OK)
		return status;

	fState = BOUND;
	return B_OK;
}


status_t
L2capEndpoint::Unbind()
{
	CALLED();
	MutexLocker _(fLock);

	if (LocalAddress().IsEmpty(true))
		return EINVAL;

	status_t status = gL2capEndpointManager.Unbind(this);
	if (status != B_OK)
		return status;

	if (fState == BOUND)
		fState = CLOSED;
	return B_OK;
}


status_t
L2capEndpoint::Listen(int backlog)
{
	CALLED();
	MutexLocker _(fLock);

	if (fState != BOUND)
		return B_BAD_VALUE;

	fAcceptSemaphore = create_sem(0, "l2cap accept");
	if (fAcceptSemaphore < B_OK) {
		ERROR("%s: Semaphore could not be created\n", __func__);
		return ENOBUFS;
	}

	gSocketModule->set_max_backlog(socket, backlog);

	fState = LISTEN;
	return B_OK;
}


status_t
L2capEndpoint::Connect(const struct sockaddr* _address)
{
	const sockaddr_l2cap* address
		= reinterpret_cast<const sockaddr_l2cap*>(_address);
	if (!AddressModule()->is_same_family(_address))
		return EAFNOSUPPORT;
	if (address->l2cap_len != sizeof(struct sockaddr_l2cap)
		&& address->l2cap_len != offsetof(struct sockaddr_l2cap, l2cap_cid)) {
		// the older layout, without l2cap_cid, is still taken
		return EAFNOSUPPORT;
	}

	TRACE("l2cap: connect(\"%s\")\n",
		ConstSocketAddress(AddressModule(), _address).AsString().Data());
	MutexLocker _(fLock);

	status_t status;
	bigtime_t timeout;
	if (gStackModule->is_restarted_syscall()) {
		timeout = gStackModule->restore_syscall_restart_timeout();

		while (fState != CLOSED && fState != OPEN) {
			status = _WaitForStateChange(timeout);
			if (status != B_OK)
				return status;
		}
		return (fState == OPEN) ? B_OK : ECONNREFUSED;
	} else {
		timeout = gStackModule->set_syscall_restart_timeout(socket->send.timeout);
	}

	if (fState == LISTEN)
		return EINVAL;
	if (fState == OPEN)
		return EISCONN;
	if (fState != CLOSED || fSecuring)
		return EALREADY;

	// PSM 0 and a channel ID: bind to that fixed channel (ATT, SMP) of the
	// existing link, which was open with it. There is nothing to exchange,
	// and nobody to wait for: the link is there, or the connect fails.
	// (Only an address of the new, longer layout can carry a channel ID.)
	uint16 fixedChannelID = 0;
	if (address->l2cap_len >= (int)sizeof(struct sockaddr_l2cap))
		fixedChannelID = address->l2cap_cid;
	if (address->l2cap_psm == 0 && fixedChannelID != 0) {
		if (fixedChannelID >= L2CAP_FIRST_CID
			|| fixedChannelID == L2CAP_SIGNALING_CID
			|| fixedChannelID == L2CAP_CONNECTIONLESS_CID
			|| fixedChannelID == L2CAP_LE_SIGNALING_CID) {
			// not a fixed channel, or one the stack keeps for itself
			return EINVAL;
		}

		// an existing link only: making one is not L2CAP's job
		hci_id hid = btCoreData->RouteConnection(address->l2cap_bdaddr);
		if (hid <= 0)
			return ENOTCONN;

		// The manager looks the link up and binds to it in one step, and
		// sets fConnection: a connection pointer held across the bind could
		// be freed under us, the link has no reference count.
		status = gL2capEndpointManager.BindToFixedChannel(this,
			address->l2cap_bdaddr, hid, fixedChannelID);
		if (status != B_OK)
			return status;

		fFixedChannel = true;
		fDestinationChannelID = fixedChannelID;
		// No configuration either: frames pass through whole, as the
		// channel's minimum (23 bytes on LE) and anything negotiated above
		// us (the ATT MTU) are no business of this layer.
		fChannelConfig.outgoing_mtu = L2CAP_MTU_MAXIMUM;

		sockaddr_l2cap* peer = (sockaddr_l2cap*)&socket->peer;
		memset(peer, 0, sizeof(sockaddr_l2cap));
		peer->l2cap_len = sizeof(sockaddr_l2cap);
		peer->l2cap_family = AF_BLUETOOTH;
		peer->l2cap_bdaddr = address->l2cap_bdaddr;
		peer->l2cap_cid = fixedChannelID;

		fState = OPEN;
		return B_OK;
	}

	// Set up route.
	hci_id hid = btCoreData->RouteConnection(address->l2cap_bdaddr);
	if (hid <= 0)
		return ENETUNREACH;

	TRACE("l2cap: %" B_PRId32 " for route %02X:%02X:%02X:%02X:%02X:%02X\n", hid,
		address->l2cap_bdaddr.b[5], address->l2cap_bdaddr.b[4], address->l2cap_bdaddr.b[3],
		address->l2cap_bdaddr.b[2], address->l2cap_bdaddr.b[1], address->l2cap_bdaddr.b[0]);

	fConnection = btCoreData->ConnectionByDestination(
		address->l2cap_bdaddr, hid);
	if (fConnection == NULL)
		return EHOSTUNREACH;

	memcpy(&socket->peer, _address, sizeof(struct sockaddr_l2cap));
	{
		// not a fixed channel; and an address of the older layout brought
		// no l2cap_cid at all
		sockaddr_l2cap* peer = (sockaddr_l2cap*)&socket->peer;
		peer->l2cap_len = sizeof(struct sockaddr_l2cap);
		peer->l2cap_cid = 0;
	}

	status = gL2capEndpointManager.BindToChannel(this);
	if (status != B_OK)
		return status;

	fConfigState = {};
	fConfigIdent = L2CAP_NULL_IDENT;
	fConfigRetries = 0;

	// Security mode 4: the channel of a service other than SDP opens on an
	// encrypted link only. The server secures the links it opens; on a link
	// the device opened nobody may, then we ask for it.
	if (psm_needs_security(address->l2cap_psm) && !fConnection->encrypted) {
		ERROR("l2cap: connecting to PSM %d waits for the link to be "
			"secured\n", address->l2cap_psm);
		_StartSecurity();
		// the lock is released while waiting: nobody else may connect or
		// bind this socket, and closing it ends the wait
		fSecuring = true;
		fSecuringAborted = false;
		while (true) {
			status_t error = B_OK;
			link_security security = _LinkSecurity();
			if (fSecuringAborted)
				error = ECONNABORTED;
			else if (security == LINK_SECURE)
				break;
			else if (security == LINK_NOT_SECURE) {
				ERROR("l2cap: link not secured, channel to PSM %d refused\n",
					address->l2cap_psm);
				error = EACCES;
			} else {
				// not interrupted: a restarted connect() would find no
				// request
				status = fCommandWait.Wait(&fLock, B_RELATIVE_TIMEOUT, 100000);
				if (status != B_OK && status != B_TIMED_OUT)
					error = posix_error(status);
				else if (fConnection == NULL)
					error = ENOTCONN;
				else if (system_time() >= timeout)
					error = ETIMEDOUT;
			}
			if (error != B_OK) {
				// the channel is not to be: its identifier is free again,
				// unless the link went away meanwhile and LinkLost() did it
				fSecuring = false;
				if (fChannelID != 0)
					gL2capEndpointManager.UnbindFromChannel(this);
				return error;
			}
		}
		fSecuring = false;
	}

	uint8 ident = btCoreData->allocate_command_ident(fConnection, this);
	if (ident == L2CAP_NULL_IDENT)
		return ENOBUFS;
	gSocketModule->acquire_socket(socket);

	status = send_l2cap_connection_req(fConnection, ident,
		address->l2cap_psm, fChannelID);
	if (status != B_OK) {
		btCoreData->free_command_ident(fConnection, ident);
		gSocketModule->release_socket(socket);
		return status;
	}

	fState = WAIT_FOR_CONNECTION_RSP;

	while (fState != CLOSED && fState != OPEN) {
		status = _WaitForStateChange(timeout);
		if (status != B_OK)
			return status;
	}
	return (fState == OPEN) ? B_OK : ECONNREFUSED;
}


status_t
L2capEndpoint::Accept(net_socket** _acceptedSocket)
{
	CALLED();
	MutexLocker locker(fLock);

	status_t status;
	bigtime_t timeout;
	if (gStackModule->is_restarted_syscall())
		timeout = gStackModule->restore_syscall_restart_timeout();
	else
		timeout = gStackModule->set_syscall_restart_timeout(socket->receive.timeout);

	do {
		locker.Unlock();

		status = acquire_sem_etc(fAcceptSemaphore, 1, B_ABSOLUTE_TIMEOUT
			| B_CAN_INTERRUPT, timeout);
		if (status != B_OK) {
			if (status == B_TIMED_OUT && socket->receive.timeout == 0)
				return B_WOULD_BLOCK;

			return status;
		}

		locker.Lock();
		status = gSocketModule->dequeue_connected(socket, _acceptedSocket);
	} while (status != B_OK);

	return status;
}


ssize_t
L2capEndpoint::ReadData(size_t numBytes, uint32 flags, net_buffer** _buffer)
{
	CALLED();
	MutexLocker locker(fLock);

	*_buffer = NULL;

	bigtime_t timeout = 0;
	if ((flags & MSG_DONTWAIT) == 0) {
		if (gStackModule->is_restarted_syscall())
			timeout = gStackModule->restore_syscall_restart_timeout();
		else
			timeout = gStackModule->set_syscall_restart_timeout(socket->receive.timeout);
	}

	if (fState == CLOSED)
		flags |= MSG_DONTWAIT;

	locker.Unlock();
	ssize_t bytes = gStackModule->fifo_dequeue_buffer(&fReceiveQueue, flags, timeout, _buffer);
	if (bytes == B_WOULD_BLOCK && fState == CLOSED)
		return ENOTCONN;
	if (bytes == B_OK && (*_buffer)->size == 0 && fState == CLOSED) {
		// the mark _WakeReaders() left: leave it for the other readers
		gStackModule->fifo_enqueue_buffer(&fReceiveQueue, *_buffer);
		*_buffer = NULL;
		return ENOTCONN;
	}
	return bytes;
}


status_t
L2capEndpoint::SendData(net_buffer* buffer)
{
	CALLED();
	MutexLocker locker(fLock);

	if (buffer == NULL)
		return ENOBUFS;

	if (fState != OPEN)
		return ENOTCONN;

	if (buffer->size > fChannelConfig.outgoing_mtu)
		return EMSGSIZE;

	// A full queue made send() fail with ENOBUFS: a writer faster than the
	// link, as an audio stream is, waits for room instead, as long as the
	// socket allows.
	bigtime_t timeout = socket->send.timeout;
	if ((buffer->msg_flags & MSG_DONTWAIT) != 0)
		timeout = 0;
	bigtime_t deadline = B_INFINITE_TIMEOUT;
	if (timeout != B_INFINITE_TIMEOUT && timeout != 0)
		deadline = system_time() + timeout;
	while (true) {
		{
			MutexLocker fifoLocker(fSendQueue.lock);
			if (fSendQueue.current_bytes + buffer->size
					<= fSendQueue.max_bytes)
				break;
		}
		if (timeout == 0)
			return B_WOULD_BLOCK;
		status_t status = fSendWait.Wait(&fLock,
			B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, deadline);
		if (status == B_TIMED_OUT)
			return B_WOULD_BLOCK;
		if (status != B_OK)
			return posix_error(status);
		if (fState != OPEN)
			return ENOTCONN;
	}

	status_t status = gStackModule->fifo_enqueue_buffer(&fSendQueue, buffer);
	if (status != B_OK)
		return status;

	if (!gStackModule->is_timer_active(&fSendTimer))
		gStackModule->set_timer(&fSendTimer, 0);

	return B_OK;
}


/*!	On success the buffer belongs to the endpoint; on error, it is still the
	caller's. With a \a connection, the data came on a channel: it is accepted
	only on an open channel, and from the link the channel was opened on.
*/
status_t
L2capEndpoint::ReceiveData(net_buffer* buffer, HciConnection* connection)
{
	CALLED();
	if (connection != NULL) {
		MutexLocker locker(fLock);
		if (fState != OPEN || fConnection != connection)
			return ENOTCONN;
	}

	// FIXME: Check address specified in net_buffer!
	status_t status = gStackModule->fifo_enqueue_buffer(&fReceiveQueue, buffer);

	if (status == B_OK)
		gSocketModule->notify(socket, B_SELECT_READ, Receivable());

	return status;
}


/*static*/ void
L2capEndpoint::_ConfigTimer(net_timer* timer, void* _endpoint)
{
	L2capEndpoint* endpoint = (L2capEndpoint*)_endpoint;
	net_socket* socket = endpoint->socket;

	// Ending the channel unbinds it. Once its listener is closed, that
	// binding can be the only reference left to a child not yet accepted,
	// and the endpoint would be deleted right there, on this thread, with
	// fLock held (the destructor locks it again). A reference of ours,
	// released with the lock dropped, keeps it until then. It fails if the
	// socket is already going away: its teardown waits for this timer.
	if (!gSocketModule->acquire_socket(socket))
		return;

	// A channel the device opened, refused before it was ever accepted:
	// nobody would close it, and it would keep a place of the listener's
	// backlog. Aborted as TCP does it, with the lock dropped: the parent's
	// reference goes with set_aborted().
	if (endpoint->_ConfigTimeout() && gSocketModule->has_parent(socket))
		gSocketModule->set_aborted(socket);

	gSocketModule->release_socket(socket);
}


/*!	The work of the configuration timer, under fLock. Returns whether the
	channel was refused for the security of its link.
*/
bool
L2capEndpoint::_ConfigTimeout()
{
	MutexLocker locker(fLock);
	if (!locker.IsLocked())
		return false;

	if (fState == WAIT_FOR_SECURITY)
		return _SecurityWait();
	if (fState != CONFIGURATION)
		return false;

	if (fConfigState.out < ConfigState::SENT)
		_SendChannelConfig();
	else if (fConfigState.out == ConfigState::SENT) {
		if (fConfigPending)
			_GiveUpConfiguration("still pending after ERTX");
		else if (fConfigRetries++ < 3)
			_SendChannelConfig();
		else
			_GiveUpConfiguration("not answered");
	}
	return false;
}


/*!	The channel will not open: our configuration request was not answered,
	or refused. A request still out kept the socket, until now for as long as
	the channel lived; the one who waits for the channel learns it failed.
*/
void
L2capEndpoint::_GiveUpConfiguration(const char* reason)
{
	ASSERT_LOCKED_MUTEX(&fLock);
	ERROR("l2cap: configuration of channel %d %s, giving up\n", fChannelID,
		reason);
	gStackModule->cancel_timer(&fConfigTimer);
	fConfigPending = false;

	if (fConfigIdent != L2CAP_NULL_IDENT) {
		// the reference is ours to release only if the ident was: its
		// answer, coming at the same time, may have freed it
		bool freed = fConnection != NULL
			&& btCoreData->free_command_ident(fConnection, fConfigIdent);
		fConfigIdent = L2CAP_NULL_IDENT;
		// A channel not yet accepted may hold its socket by this reference
		// alone: dropped here, from the timer, the socket went while still
		// its parent's ("socket still has a parent!"). The parent's teardown
		// frees it then.
		if (freed && !gSocketModule->has_parent(socket))
			gSocketModule->release_socket(socket);
	}

	// tell the other side, without waiting: it may be gone. The ident leads
	// to no endpoint, the answer is dropped and frees it.
	if (fConnection != NULL) {
		uint8 ident = btCoreData->allocate_command_ident(fConnection, NULL);
		if (ident != L2CAP_NULL_IDENT
			&& send_l2cap_disconnection_req(fConnection, ident,
				fDestinationChannelID, fChannelID) != B_OK) {
			btCoreData->free_command_ident(fConnection, ident);
		}
	}

	_MarkClosed();
	socket->error = ETIMEDOUT;
	fCommandWait.NotifyAll();
}


/*static*/ void
L2capEndpoint::_SendTimer(net_timer* timer, void* _endpoint)
{
	L2capEndpoint* endpoint = (L2capEndpoint*)_endpoint;

	MutexLocker locker(endpoint->fLock);
	if (!locker.IsLocked() || gStackModule->is_timer_active(timer))
		return;

	endpoint->_SendQueued();
}


void
L2capEndpoint::_SendQueued()
{
	CALLED();
	ASSERT_LOCKED_MUTEX(&fLock);

	if (fState != OPEN)
		return;

	bool sent = false;
	bool noRoom = false;
	net_buffer* buffer;
	while (true) {
		// only what the device takes: what it refused was lost
		{
			MutexLocker fifoLocker(fSendQueue.lock);
			net_buffer* next
				= (net_buffer*)list_get_first_item(&fSendQueue.buffers);
			if (next == NULL)
				break;
			if (!_DeviceHasRoom(next->size + sizeof(l2cap_basic_header))) {
				noRoom = true;
				break;
			}
		}
		if (gStackModule->fifo_dequeue_buffer(&fSendQueue, MSG_DONTWAIT, 0,
				&buffer) < 0)
			break;
		sent = true;

		NetBufferPrepend<l2cap_basic_header> header(buffer);
		if (header.Status() != B_OK) {
			ERROR("%s: header could not be prepended!\n", __func__);
			gBufferModule->free(buffer);
			continue;
		}

		header->length = B_HOST_TO_LENDIAN_INT16(buffer->size - sizeof(l2cap_basic_header));
		header->dcid = B_HOST_TO_LENDIAN_INT16(fDestinationChannelID);

		buffer->type = fConnection->handle;
		// Hid is the device index, and is set even before the connection
		// complete event gives the connection its ndevice
		// PostACL() frees the buffer if it fails
		btDevices->PostACL(fConnection->Hid, buffer);
	}

	if (noRoom)
		gStackModule->set_timer(&fSendTimer, 5000);

	if (sent) {
		fSendWait.NotifyAll();
		size_t room;
		{
			MutexLocker fifoLocker(fSendQueue.lock);
			room = fSendQueue.max_bytes - fSendQueue.current_bytes;
		}
		gSocketModule->notify(socket, B_SELECT_WRITE, room);
	}
}


bool
L2capEndpoint::_DeviceHasRoom(size_t size)
{
	if (fConnection == NULL || fConnection->ndevice == NULL)
		return true;
	bluetooth_device* device = fConnection->ndevice;
	int32 room = device->aclRoom;
	if (room < 0 || device->mtu == 0)
		return true;
	// the HCI layer cuts it in packets of the device's size
	int32 packets = (size + device->mtu - 1) / device->mtu;
	return packets <= room;
}


/*!	Whether the channel was opened on \a connection: channel IDs are not per
	link here, so a command from another link must not reach it.
*/
bool
L2capEndpoint::IsOnConnection(HciConnection* connection)
{
	MutexLocker locker(fLock);
	return fConnection != NULL && fConnection == connection;
}


ssize_t
L2capEndpoint::Sendable()
{
	CALLED();
	MutexLocker locker(fLock);

	if (fState != OPEN) {
		if (_IsEstablishing())
			return 0;
		return EPIPE;
	}

	MutexLocker fifoLocker(fSendQueue.lock);
	return (fSendQueue.max_bytes - fSendQueue.current_bytes);
}


ssize_t
L2capEndpoint::Receivable()
{
	CALLED();
	MutexLocker locker(fLock);

	// a listening socket is readable while connections wait for accept(),
	// as with TCP: select() and poll() see one that came before they were
	// called, not only one that comes while they wait
	if (fState == LISTEN)
		return gSocketModule->count_connected(socket);

	MutexLocker fifoLocker(fReceiveQueue.lock);
	return fReceiveQueue.current_bytes;
}


void
L2capEndpoint::_HandleCommandRejected(uint8 ident, uint16 reason,
	const l2cap_command_reject_data& data)
{
	CALLED();
	MutexLocker locker(fLock);

	switch (fState) {
		case WAIT_FOR_CONNECTION_RSP:
			// Connection request was rejected. Reset state.
			fState = CLOSED;
			socket->error = ECONNREFUSED;
		break;

		case CONFIGURATION:
			// TODO: Adjust and resend configuration request.
		break;

	default:
		ERROR("l2cap: unknown command unexpectedly rejected (ident %d)\n", ident);
		break;
	}

	fCommandWait.NotifyAll();
}


void
L2capEndpoint::_HandleConnectionReq(HciConnection* connection,
	uint8 ident, uint16 psm, uint16 scid)
{
	MutexLocker locker(fLock);
	if (fState != LISTEN) {
		send_l2cap_connection_rsp(connection, ident, 0, scid,
			l2cap_connection_rsp::RESULT_PSM_NOT_SUPPORTED, 0);
		return;
	}
	locker.Unlock();

	net_socket* newSocket;
	status_t status = gSocketModule->spawn_pending_socket(socket, &newSocket);
	if (status != B_OK) {
		ERROR("l2cap: could not spawn child for endpoint: %s\n", strerror(status));
		send_l2cap_connection_rsp(connection, ident, 0, scid,
			l2cap_connection_rsp::RESULT_NO_RESOURCES, 0);
		return;
	}

	L2capEndpoint* endpoint = (L2capEndpoint*)newSocket->first_protocol;
	MutexLocker newEndpointLocker(endpoint->fLock);

	status = gL2capEndpointManager.BindToChannel(endpoint);
	if (status != B_OK) {
		ERROR("l2cap: could not allocate channel for endpoint: %s\n", strerror(status));
		send_l2cap_connection_rsp(connection, ident, 0, scid,
			l2cap_connection_rsp::RESULT_NO_RESOURCES, 0);
		return;
	}

	endpoint->fAcceptSemaphore = fAcceptSemaphore;

	endpoint->fConnection = connection;
	endpoint->fState = CONFIGURATION;
	endpoint->fConfigState = {};
	endpoint->fConfigIdent = L2CAP_NULL_IDENT;
	endpoint->fConfigRetries = 0;

	// accept() reports the device that opened the channel
	sockaddr_l2cap* peer = (sockaddr_l2cap*)&newSocket->peer;
	memset(peer, 0, sizeof(sockaddr_l2cap));
	peer->l2cap_len = sizeof(sockaddr_l2cap);
	peer->l2cap_family = AF_BLUETOOTH;
	peer->l2cap_psm = psm;
	peer->l2cap_bdaddr = connection->destination;

	endpoint->fDestinationChannelID = scid;

	if (psm_needs_security(psm) && !connection->encrypted) {
		// Security mode 4: "pending" until the link is encrypted, by the
		// device or at our request, then the final answer (_SecurityWait())
		ERROR("l2cap: channel %d to PSM %d waits for the link to be "
			"secured\n", endpoint->fChannelID, psm);
		endpoint->fState = WAIT_FOR_SECURITY;
		endpoint->fPendingIdent = ident;
		endpoint->_StartSecurity();
		send_l2cap_connection_rsp(connection, ident, endpoint->fChannelID,
			scid, l2cap_connection_rsp::RESULT_PENDING,
			l2cap_connection_rsp::STATUS_AUTHENTICATION_PENDING);
		gStackModule->set_timer(&endpoint->fConfigTimer, 100000);
		return;
	}

	send_l2cap_connection_rsp(connection, ident, endpoint->fChannelID, scid,
		l2cap_connection_rsp::RESULT_SUCCESS, 0);

	// Both sides configure the channel. The device usually sends its
	// request first, and some (an Xbox controller) ignore ours when it comes
	// right after the response; others wait for ours: send it if theirs
	// does not come soon.
	gStackModule->set_timer(&endpoint->fConfigTimer, 200000);
}


void
L2capEndpoint::_HandleConnectionRsp(uint8 ident, const l2cap_connection_rsp& response)
{
	CALLED();
	MutexLocker locker(fLock);
	fCommandWait.NotifyAll();


	if (fState != WAIT_FOR_CONNECTION_RSP) {
		ERROR("l2cap: unexpected connection response, scid=%d, state=%d\n",
			response.scid, fState);
		send_l2cap_command_reject(fConnection, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, response.scid, response.dcid);
		return;
	}

	if (fChannelID != response.scid) {
		ERROR("l2cap: invalid connection response, mismatched SCIDs (%d, %d)\n",
			fChannelID, response.scid);
		send_l2cap_command_reject(fConnection, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, response.scid, response.dcid);
		return;
	}

	if (response.result == l2cap_connection_rsp::RESULT_PENDING) {
		// The connection is still pending on the remote end.
		// We will receive another CONNECTION_RSP later.

		// TODO: Increase/reset timeout? (We don't have any timeouts presently.)
		return;
	} else if (response.result != l2cap_connection_rsp::RESULT_SUCCESS) {
		// Some error response.
		// TODO: Translate `result` if possible?
		socket->error = ECONNREFUSED;

		fState = CLOSED;
		fCommandWait.NotifyAll();
		return;
	}

	// Success: channel is now open for configuration.
	fState = CONFIGURATION;
	fDestinationChannelID = response.dcid;

	_SendChannelConfig();
}


void
L2capEndpoint::_SendChannelConfig()
{
	uint16* mtu = NULL;
	if (fChannelConfig.incoming_mtu != L2CAP_MTU_DEFAULT)
		mtu = &fChannelConfig.incoming_mtu;

	uint16* flush_timeout = NULL;
	if (fChannelConfig.flush_timeout != L2CAP_FLUSH_TIMEOUT_DEFAULT)
		flush_timeout = &fChannelConfig.flush_timeout;

	l2cap_qos* flow = NULL;
	if (memcmp(&sDefaultQOS, &fChannelConfig.outgoing_flow,
			sizeof(fChannelConfig.outgoing_flow)) != 0) {
		flow = &fChannelConfig.outgoing_flow;
	}

	// The reference for the new request is taken before the one of the
	// previous request goes: dropped first, it could be the last, from the
	// timer, while the socket of a connection not yet accepted still has a
	// parent. And the previous one is released only if its ident was still
	// ours: its answer, coming at the same time, may have freed it.
	uint8 ident = btCoreData->allocate_command_ident(fConnection, this);
	if (ident != L2CAP_NULL_IDENT)
		gSocketModule->acquire_socket(socket);

	if (fConfigIdent != L2CAP_NULL_IDENT) {
		// sent again: the previous request will not be answered anymore
		if (btCoreData->free_command_ident(fConnection, fConfigIdent))
			gSocketModule->release_socket(socket);
		fConfigIdent = L2CAP_NULL_IDENT;
	}

	if (ident == L2CAP_NULL_IDENT) {
		// TODO: Retry later?
		return;
	}

	status_t status = send_l2cap_configuration_req(fConnection, ident,
		fDestinationChannelID, 0, flush_timeout, mtu, flow);
	if (status != B_OK) {
		btCoreData->free_command_ident(fConnection, ident);
		gSocketModule->release_socket(socket);
		socket->error = status;
		return;
	}

	fConfigIdent = ident;
	fConfigState.out = ConfigState::SENT;

	// A request sent while the link starts its encryption can get lost:
	// send it again if no answer comes (the RTX timer of the specification)
	gStackModule->set_timer(&fConfigTimer, 1000000);
}


void
L2capEndpoint::_HandleConfigurationReq(uint8 ident, uint16 flags,
	uint16* mtu, uint16* flush_timeout, l2cap_qos* flow)
{
	CALLED();
	MutexLocker locker(fLock);
	fCommandWait.NotifyAll();

	if (fState != CONFIGURATION && fState != OPEN) {
		ERROR("l2cap: unexpected configuration req: invalid channel state (cid=%d, state=%d)\n",
			fChannelID, fState);
		send_l2cap_configuration_rsp(fConnection, ident, fDestinationChannelID, 0,
			l2cap_configuration_rsp::RESULT_REJECTED, NULL);
		return;
	}

	if (fState == OPEN) {
		// Re-configuration.
		fConfigState = {};
		fState = CONFIGURATION;
	}

	// What we cannot take is answered with what we can, and nothing of the
	// request is used: the other side sends a new one.
	uint16 minimumMtu = L2CAP_MTU_MINIMUM;
	bool mtuTooSmall = mtu != NULL && *mtu < L2CAP_MTU_MINIMUM;
	l2cap_qos bestEffort;
	bool guaranteed = flow != NULL
		&& flow->service_type == HCI_SERVICE_TYPE_GUARANTEED;
	if (guaranteed) {
		// nothing here reserves bandwidth on the link
		bestEffort = *flow;
		bestEffort.service_type = HCI_SERVICE_TYPE_BEST_EFFORT;
	}
	if (mtuTooSmall || guaranteed) {
		net_buffer* options = make_l2cap_configuration_options(
			mtuTooSmall ? &minimumMtu : NULL, NULL,
			guaranteed ? &bestEffort : NULL);
		send_l2cap_configuration_rsp(fConnection, ident, fDestinationChannelID,
			0, l2cap_configuration_rsp::RESULT_UNACCEPTABLE_PARAMS, options);
		if (options != NULL)
			gBufferModule->free(options);
		return;
	}

	// Process options: any flush timeout will do, the data is sent with the
	// controller's automatic flushing as asked.
	if (mtu != NULL && *mtu != fChannelConfig.outgoing_mtu)
		fChannelConfig.outgoing_mtu = *mtu;
	if (flush_timeout != NULL && *flush_timeout != fChannelConfig.flush_timeout)
		fChannelConfig.flush_timeout = *flush_timeout;
	if (flow != NULL)
		fChannelConfig.incoming_flow = *flow;

	send_l2cap_configuration_rsp(fConnection, ident, fDestinationChannelID, 0,
		l2cap_configuration_rsp::RESULT_SUCCESS, NULL);

	if ((flags & L2CAP_CFG_FLAG_CONTINUATION) != 0) {
		// More options are coming, just keep waiting.
		return;
	}

	// We now have all options.
	fConfigState.in = ConfigState::DONE;

	if (fConfigState.out < ConfigState::SENT) {
		// not right after our response: some devices miss it
		gStackModule->set_timer(&fConfigTimer, 100000);
	} else if (fConfigState.out == ConfigState::DONE)
		_MarkEstablished();
}


void
L2capEndpoint::_HandleConfigurationRsp(uint8 ident, uint16 scid, uint16 flags,
	uint16 result, uint16* mtu, uint16* flush_timeout, l2cap_qos* flow)
{
	CALLED();
	MutexLocker locker(fLock);
	fCommandWait.NotifyAll();

	if (fState != CONFIGURATION) {
		ERROR("l2cap: unexpected configuration rsp: invalid channel state (cid=%d, state=%d)\n",
			fChannelID, fState);
		send_l2cap_command_reject(fConnection, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, scid, fChannelID);
		return;
	}
	if (scid != fChannelID) {
		ERROR("l2cap: unexpected configuration rsp: invalid source channel (cid=%d, scid=%d)\n",
			fChannelID, scid);
		send_l2cap_command_reject(fConnection, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, scid, fChannelID);
		return;
	}

	// the answer to our request: its ident is freed by the caller
	if (ident == fConfigIdent && result != l2cap_configuration_rsp::RESULT_PENDING
		&& (flags & L2CAP_CFG_FLAG_CONTINUATION) == 0)
		fConfigIdent = L2CAP_NULL_IDENT;

	if (result == l2cap_configuration_rsp::RESULT_PENDING) {
		// The final answer comes later: no resending meanwhile, the ERTX
		// timer of the specification (at most 300 s, 60 s here) instead.
		fConfigPending = true;
		gStackModule->set_timer(&fConfigTimer, 60000000);
		return;
	}
	fConfigPending = false;

	if (result == l2cap_configuration_rsp::RESULT_UNACCEPTABLE_PARAMS) {
		// The acceptable parameters are specified in options: taken only if
		// valid, and not forever, as both sides could insist.
		if ((mtu != NULL && *mtu < L2CAP_MTU_MINIMUM)
			|| fConfigRetries++ >= 3) {
			_GiveUpConfiguration("not agreed");
			return;
		}
		if (mtu != NULL && *mtu != fChannelConfig.incoming_mtu)
			fChannelConfig.incoming_mtu = *mtu;
		if (flush_timeout != NULL && *flush_timeout != fChannelConfig.flush_timeout)
			fChannelConfig.flush_timeout = *flush_timeout;
	} else if (result == l2cap_configuration_rsp::RESULT_FLOW_SPEC_REJECTED) {
		if (fConfigRetries++ >= 3) {
			_GiveUpConfiguration("not agreed");
			return;
		}
		if (flow != NULL)
			fChannelConfig.outgoing_flow = *flow;
	} else if (result != l2cap_configuration_rsp::RESULT_SUCCESS) {
		// rejected, or an option it does not know: the channel will not
		// open, as it stood it would hang until closed
		ERROR("l2cap: configuration response %d\n", result);
		_GiveUpConfiguration("refused");
		return;
	}

	if ((flags & L2CAP_CFG_FLAG_CONTINUATION) != 0) {
		// More options are coming, just keep waiting.
		return;
	}

	if (result != l2cap_configuration_rsp::RESULT_SUCCESS) {
		// Resend configuration request to try again.
		_SendChannelConfig();
		return;
	}

	// We now have all options.
	fConfigState.out = ConfigState::DONE;

	if (fConfigState.in == ConfigState::DONE)
		_MarkEstablished();
}


status_t
L2capEndpoint::_MarkEstablished()
{
	CALLED();
	ASSERT_LOCKED_MUTEX(&fLock);

	fState = OPEN;
	fCommandWait.NotifyAll();

	status_t error = B_OK;
	if (gSocketModule->has_parent(socket)) {
		error = gSocketModule->set_connected(socket);
		if (error == B_OK) {
			release_sem(fAcceptSemaphore);
			fAcceptSemaphore = -1;
		} else {
			ERROR("%s: could not set endpoint %p connected: %s\n", __func__, this,
				strerror(error));
		}
	}

	return error;
}


void
L2capEndpoint::_HandleDisconnectionReq(uint8 ident, uint16 scid)
{
	CALLED();
	MutexLocker locker(fLock);
	fCommandWait.NotifyAll();

	if (scid != fDestinationChannelID) {
		ERROR("l2cap: unexpected disconnection req: invalid source channel (cid=%d, scid=%d)\n",
			fChannelID, scid);
		// the request's channel IDs, ours (its DCID) first
		send_l2cap_command_reject(fConnection, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, fChannelID, scid);
		return;
	}

	if (fState != WAIT_FOR_DISCONNECTION_RSP)
		fState = RECEIVED_DISCONNECTION_REQ;

	// The dcid/scid are the same as in the REQ command.
	status_t status = send_l2cap_disconnection_rsp(fConnection, ident, fChannelID, scid);
	if (status != B_OK) {
		// TODO?
		return;
	}

	_MarkClosed();
}


void
L2capEndpoint::_HandleDisconnectionRsp(uint8 ident, uint16 dcid, uint16 scid)
{
	CALLED();
	MutexLocker locker(fLock);
	fCommandWait.NotifyAll();

	if (fState != WAIT_FOR_DISCONNECTION_RSP) {
		ERROR("l2cap: unexpected disconnection rsp (cid=%d, scid=%d)\n",
			fChannelID, scid);
		send_l2cap_command_reject(fConnection, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, scid, fChannelID);
		return;
	}

	if (dcid != fDestinationChannelID && scid != fChannelID) {
		ERROR("l2cap: unexpected disconnection rsp: mismatched CIDs (dcid=%d, scid=%d)\n",
			dcid, scid);
		return;
	}

	_MarkClosed();
}


void
L2capEndpoint::_MarkClosed()
{
	CALLED();
	ASSERT_LOCKED_MUTEX(&fLock);

	fState = CLOSED;

	socket->error = ENOTCONN;
	gSocketModule->notify(socket, B_SELECT_ERROR, ENOTCONN);
	_WakeReaders();
	fSendWait.NotifyAll();

	if (fChannelID != 0) {
		if (fFixedChannel)
			gL2capEndpointManager.UnbindFromFixedChannel(this);
		else
			gL2capEndpointManager.UnbindFromChannel(this);
	}
}


/*!	A reader waiting for data would wait forever on a closed channel: an empty
	buffer behind the data still queued tells it the channel is gone.
*/
void
L2capEndpoint::_WakeReaders()
{
	net_buffer* mark = gBufferModule->create(0);
	if (mark == NULL)
		return;
	if (gStackModule->fifo_enqueue_buffer(&fReceiveQueue, mark) != B_OK)
		gBufferModule->free(mark);
}


/*!	The link under the channel is gone, without any disconnection on the
	channel itself: the device went out of range or off, or the controller
	went away.
*/
void
L2capEndpoint::LinkLost()
{
	MutexLocker locker(fLock);

	fConnection = NULL;
	if (fState == CLOSED)
		return;

	_MarkClosed();
	fCommandWait.NotifyAll();
}


/*!	The security level of a service (security mode 4) is a policy: level 2,
	an encrypted link, for all but SDP, which needs none, and HID, at level 1
	as Linux has it: input devices open their channels while they pair, and
	ask for the security they need themselves.
*/
bool
psm_needs_security(uint16 psm)
{
	switch (psm) {
		case L2CAP_PSM_SDP:
		case L2CAP_PSM_HID_CTRL:
		case L2CAP_PSM_HID_INT:
			return false;
		default:
			return true;
	}
}


static void
send_hci_command(HciConnection* connection, uint16 ocf, const void* params,
	uint8 length)
{
	net_buffer* buffer = gBufferModule->create(16);
	if (buffer == NULL)
		return;
	struct hci_command_header header;
	header.opcode = B_HOST_TO_LENDIAN_INT16(PACK_OPCODE(OGF_LINK_CONTROL, ocf));
	header.clen = length;
	if (gBufferModule->append(buffer, &header, sizeof(header)) == B_OK
		&& gBufferModule->append(buffer, params, length) == B_OK)
		btDevices->PostCommand(connection->Hid, buffer);
	// the driver copied it
	gBufferModule->free(buffer);
}


void
L2capEndpoint::_StartSecurity()
{
	bigtime_t now = system_time();
	// a person may have to confirm the pairing
	fSecurityDeadline = now + 60000000;
	// the server, or the device, usually starts at once
	fSecurityAskAt = now + 2000000;
}


/*!	Where the security of the link stands; asks for it when nobody does.
	Called with the lock held, from a thread that may send.
*/
L2capEndpoint::link_security
L2capEndpoint::_LinkSecurity()
{
	ASSERT_LOCKED_MUTEX(&fLock);

	HciConnection* connection = fConnection;
	if (connection == NULL)
		return LINK_NOT_SECURE;
	// encrypted after all, by a new pairing after a refused key
	if (connection->encrypted)
		return LINK_SECURE;
	if (connection->securityFailed)
		return LINK_NOT_SECURE;

	bigtime_t now = system_time();
	if (now >= fSecurityDeadline)
		return LINK_NOT_SECURE;
	if (now < fSecurityAskAt
		|| now < atomic_get64(&connection->authenticatingUntil))
		return LINK_SECURING;

	if (connection->authenticated) {
		// authenticated without encryption, as a device may leave it; asked
		// again once, a command can get lost while another one runs
		if (connection->encryptionRequests < 2) {
			connection->encryptionRequests++;
			struct hci_cp_set_conn_encrypt command;
			command.handle = B_HOST_TO_LENDIAN_INT16(connection->handle);
			command.encrypt = 1;
			send_hci_command(connection, OCF_SET_CONN_ENCRYPT, &command,
				sizeof(command));
		}
	} else if (connection->securityRequests < 2) {
		// asked again once: a command can get lost while another one runs
		connection->securityRequests++;
		struct hci_cp_auth_requested command;
		command.handle = B_HOST_TO_LENDIAN_INT16(connection->handle);
		send_hci_command(connection, OCF_AUTH_REQUESTED, &command,
			sizeof(command));
	}
	fSecurityAskAt = now + 5000000;
	return LINK_SECURING;
}


/*!	The timer of a channel the device opened, while it waits for the
	security of the link: the final answer to its request, once known.
*/
bool
L2capEndpoint::_SecurityWait()
{
	ASSERT_LOCKED_MUTEX(&fLock);

	link_security security = _LinkSecurity();
	if (security == LINK_SECURING) {
		gStackModule->set_timer(&fConfigTimer, 100000);
		return false;
	}

	uint8 ident = fPendingIdent;
	fPendingIdent = L2CAP_NULL_IDENT;

	if (security == LINK_NOT_SECURE) {
		ERROR("l2cap: link not secured, channel %d refused\n", fChannelID);
		if (fConnection != NULL) {
			send_l2cap_connection_rsp(fConnection, ident, fChannelID,
				fDestinationChannelID,
				l2cap_connection_rsp::RESULT_SECURITY_BLOCK, 0);
		}
		_MarkClosed();
		return true;
	}

	ERROR("l2cap: link secured, channel %d accepted\n", fChannelID);
	fState = CONFIGURATION;
	send_l2cap_connection_rsp(fConnection, ident, fChannelID,
		fDestinationChannelID, l2cap_connection_rsp::RESULT_SUCCESS, 0);
	// as for a channel accepted at once
	gStackModule->set_timer(&fConfigTimer, 200000);
	return false;
}
