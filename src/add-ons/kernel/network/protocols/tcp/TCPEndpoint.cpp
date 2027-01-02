/*
 * Copyright 2006-2026, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Andrew Galante, haiku.galante@gmail.com
 *		Axel Dörfler, axeld@pinc-software.de
 *		Hugo Santos, hugosantos@gmail.com
 */


#include "TCPEndpoint.h"

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <new>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <KernelExport.h>
#include <Select.h>

#include <net_buffer.h>
#include <net_datalink.h>
#include <net_policy.h>
#include <net_stat.h>
#include <NetBufferUtilities.h>
#include <NetUtilities.h>

#include <lock.h>
#include <low_resource_manager.h>
#include <team.h>
#include <tracing.h>
#include <util/AutoLock.h>
#include <util/list.h>

#include "EndpointManager.h"


// References:
//	- RFC 793 - Transmission Control Protocol
//	- RFC 813 - Window and Acknowledgement Strategy in TCP
//	- RFC 1337 - TIME_WAIT Assassination Hazards in TCP
//
// Things incomplete in this implementation:
//	- TCP Extensions for High Performance, RFC 1323 - RTTM, PAWS
//	- Congestion Control, RFC 5681
//	- Limited Transit, RFC 3042
//	- SACK, Selective Acknowledgment; RFC 2018, RFC 2883, RFC 6675
//	- NewReno Modification to TCP's Fast Recovery, RFC 2582
//
// Things this implementation currently doesn't implement:
//	- Explicit Congestion Notification (ECN), RFC 3168
//	- SYN-Cache
//	- Forward RTO-Recovery, RFC 4138
//	- Time-Wait hash instead of keeping sockets alive

#define PrintAddress(address) \
	AddressString(Domain(), address, true).Data()

//#define TRACE_TCP
//#define PROBE_TCP

#ifdef TRACE_TCP
// the space before ', ##args' is important in order for this to work with cpp 2.95
#	define TRACE(format, args...)	dprintf("%" B_PRId32 ": TCP [%" \
		B_PRIdBIGTIME "] %p (%12s) " format "\n", find_thread(NULL), \
		system_time(), this, name_for_state(fState) , ##args)
#else
#	define TRACE(args...)			do { } while (0)
#endif

#ifdef PROBE_TCP
#	define PROBE(buffer, window) \
	dprintf("TCP PROBE %" B_PRIdBIGTIME " %s %s %" B_PRIu32 " snxt %" B_PRIu32 \
		" suna %" B_PRIu32 " cw %" B_PRIu32 " sst %" B_PRIu32 " win %" \
		B_PRIu32 " swin %" B_PRIu32 " smax-suna %" B_PRIu32 " savail %" \
		B_PRIuSIZE " sqused %" B_PRIuSIZE " rto %" B_PRIdBIGTIME "\n", \
		system_time(), PrintAddress(buffer->source), \
		PrintAddress(buffer->destination), buffer->size, fSendNext.Number(), \
		fSendUnacknowledged.Number(), fCongestionWindow, fSlowStartThreshold, \
		window, fSendWindow, (fSendMax - fSendUnacknowledged).Number(), \
		fSendQueue.Available(fSendNext), fSendQueue.Used(), fRetransmitTimeout)
#else
#	define PROBE(buffer, window)	do { } while (0)
#endif

#if TCP_TRACING
namespace TCPTracing {

class Receive : public AbstractTraceEntry {
public:
	Receive(TCPEndpoint* endpoint, tcp_segment_header& segment, uint32 window,
			net_buffer* buffer)
		:
		fEndpoint(endpoint),
		fBuffer(buffer),
		fBufferSize(buffer->size),
		fSequence(segment.sequence),
		fAcknowledge(segment.acknowledge),
		fWindow(window),
		fState(endpoint->State()),
		fFlags(segment.flags)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) receive buffer %p (%" B_PRIu32 " bytes), "
			"flags %#" B_PRIx8 ", seq %" B_PRIu32 ", ack %" B_PRIu32
			", wnd %" B_PRIu32, fEndpoint, name_for_state(fState), fBuffer,
			fBufferSize, fFlags, fSequence, fAcknowledge, fWindow);
	}

protected:
	TCPEndpoint*	fEndpoint;
	net_buffer*		fBuffer;
	uint32			fBufferSize;
	uint32			fSequence;
	uint32			fAcknowledge;
	uint32			fWindow;
	tcp_state		fState;
	uint8			fFlags;
};

class Send : public AbstractTraceEntry {
public:
	Send(TCPEndpoint* endpoint, tcp_segment_header& segment, net_buffer* buffer,
			tcp_sequence firstSequence, tcp_sequence lastSequence)
		:
		fEndpoint(endpoint),
		fBuffer(buffer),
		fBufferSize(buffer->size),
		fSequence(segment.sequence),
		fAcknowledge(segment.acknowledge),
		fFirstSequence(firstSequence.Number()),
		fLastSequence(lastSequence.Number()),
		fState(endpoint->State()),
		fFlags(segment.flags)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) send buffer %p (%" B_PRIu32 " bytes), "
			"flags %#" B_PRIx8 ", seq %" B_PRIu32 ", ack %" B_PRIu32
			", first %" B_PRIu32 ", last %" B_PRIu32, fEndpoint,
			name_for_state(fState), fBuffer, fBufferSize, fFlags, fSequence,
			fAcknowledge, fFirstSequence, fLastSequence);
	}

protected:
	TCPEndpoint*	fEndpoint;
	net_buffer*		fBuffer;
	uint32			fBufferSize;
	uint32			fSequence;
	uint32			fAcknowledge;
	uint32			fFirstSequence;
	uint32			fLastSequence;
	tcp_state		fState;
	uint8			fFlags;
};

class State : public AbstractTraceEntry {
public:
	State(TCPEndpoint* endpoint)
		:
		fEndpoint(endpoint),
		fState(endpoint->State())
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) state change", fEndpoint,
			name_for_state(fState));
	}

protected:
	TCPEndpoint*	fEndpoint;
	tcp_state		fState;
};

class Spawn : public AbstractTraceEntry {
public:
	Spawn(TCPEndpoint* listeningEndpoint, TCPEndpoint* spawnedEndpoint)
		:
		fListeningEndpoint(listeningEndpoint),
		fSpawnedEndpoint(spawnedEndpoint)
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p spawns %p", fListeningEndpoint, fSpawnedEndpoint);
	}

protected:
	TCPEndpoint*	fListeningEndpoint;
	TCPEndpoint*	fSpawnedEndpoint;
};

class Error : public AbstractTraceEntry {
public:
	Error(TCPEndpoint* endpoint, const char* error, int32 line)
		:
		fEndpoint(endpoint),
		fLine(line),
		fError(error),
		fState(endpoint->State())
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) error at line %" B_PRId32 ": %s", fEndpoint,
			name_for_state(fState), fLine, fError);
	}

protected:
	TCPEndpoint*	fEndpoint;
	int32			fLine;
	const char*		fError;
	tcp_state		fState;
};

class TimerSet : public AbstractTraceEntry {
public:
	TimerSet(TCPEndpoint* endpoint, const char* which, bigtime_t timeout)
		:
		fEndpoint(endpoint),
		fWhich(which),
		fTimeout(timeout),
		fState(endpoint->State())
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) %s timer set to %" B_PRIdBIGTIME, fEndpoint,
			name_for_state(fState), fWhich, fTimeout);
	}

protected:
	TCPEndpoint*	fEndpoint;
	const char*		fWhich;
	bigtime_t		fTimeout;
	tcp_state		fState;
};

class TimerTriggered : public AbstractTraceEntry {
public:
	TimerTriggered(TCPEndpoint* endpoint, const char* which)
		:
		fEndpoint(endpoint),
		fWhich(which),
		fState(endpoint->State())
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) %s timer triggered", fEndpoint,
			name_for_state(fState), fWhich);
	}

protected:
	TCPEndpoint*	fEndpoint;
	const char*		fWhich;
	tcp_state		fState;
};

class APICall : public AbstractTraceEntry {
public:
	APICall(TCPEndpoint* endpoint, const char* which)
		:
		fEndpoint(endpoint),
		fWhich(which),
		fState(endpoint->State())
	{
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:%p (%12s) api call: %s", fEndpoint,
			name_for_state(fState), fWhich);
	}

protected:
	TCPEndpoint*	fEndpoint;
	const char*		fWhich;
	tcp_state		fState;
};

}	// namespace TCPTracing

#	define T(x)	new(std::nothrow) TCPTracing::x
#else
#	define T(x)
#endif	// TCP_TRACING


// constants for the fFlags field
enum {
	FLAG_OPTION_WINDOW_SCALE	= 0x01,
	FLAG_OPTION_TIMESTAMP		= 0x02,
	// TODO: Should FLAG_NO_RECEIVE apply as well to received connections?
	//       That is, what is expected from accept() after a shutdown()
	//       is performed on a listen()ing socket.
	FLAG_NO_RECEIVE				= 0x04,
	FLAG_CLOSED					= 0x08,
	FLAG_DELETE_ON_CLOSE		= 0x10,
	FLAG_LOCAL					= 0x20,
	FLAG_RECOVERY				= 0x40,
	FLAG_OPTION_SACK_PERMITTED	= 0x80,
	FLAG_AUTO_RECEIVE_BUFFER_SIZE = 0x100,
	FLAG_CAN_NOTIFY 			= 0x200,
	FLAG_USER_CLOSED			= 0x400,
	FLAG_SEND_ERROR_REPORTED	= 0x800,
		// a send() has reported the error that closed the connection; later
		// ones fail with EPIPE (see _ClosedSendStatus())
	FLAG_WAS_ESTABLISHED		= 0x1000,
		// this connection reached ESTABLISHED; only then does a send() once
		// it is CLOSED fail with the pending error or EPIPE, not ENOTCONN
	FLAG_WAS_RESET				= 0x40000,
		// this connection did not end orderly; reading must not report the end
		// of the stream then, not even after SO_ERROR has cleared the error
	FLAG_DELETING				= 0x2000,
	FLAG_POLICY_PENDING			= 0x4000,
		// connect()'s SYN waits for the connection policy to decide
	FLAG_AUTO_SEND_BUFFER_SIZE	= 0x8000,
		// the send buffer grows with the connection (no SO_SNDBUF set)
	FLAG_RTO_RECOVERY			= 0x10000,
		// retransmission-timeout recovery is still waiting for its recovery point
	FLAG_NO_READER				= 0x20000,
		// Close() was called, so nobody can read what is received from now on
	FLAG_ECN_ENABLED			= 0x80000,
		// negotiate ECN on connect(); cleared when a SYN retransmission
		// suggests the path cannot cope with the ECN-setup flags
	FLAG_ECN_NEGOTIATED			= 0x100000,
		// the handshake established an ECN-capable connection (RFC 3168)
	FLAG_ECN_ECHO				= 0x200000,
		// congestion was signalled to us; echo ECE until the peer sends CWR
	FLAG_ECN_CWR				= 0x400000
		// we reacted to congestion; owe the peer a CWR on new data
};

static const size_t kMaxAutoSendBufferSize = 4 * 1024 * 1024;
	// the most the send buffer grows to by itself (like Linux's tcp_wmem)


	// conversion factor between usec system time and msec tcp time

static const uint32 kReuseDelay = 1000;
	// msecs a closed connection keeps its port to itself


static inline status_t
posix_error(status_t error)
{
	if (error == B_TIMED_OUT)
		return B_WOULD_BLOCK;

	return error;
}


static inline bool
in_window(const tcp_sequence& sequence, const tcp_sequence& receiveNext,
	uint32 receiveWindow)
{
	return sequence >= receiveNext && sequence < (receiveNext + receiveWindow);
}


static inline bool
segment_in_sequence(const tcp_segment_header& segment, int size,
	const tcp_sequence& receiveNext, uint32 receiveWindow)
{
	tcp_sequence sequence(segment.sequence);
	if (size == 0) {
		if (receiveWindow == 0)
			return sequence == receiveNext;
		return in_window(sequence, receiveNext, receiveWindow);
	} else {
		if (receiveWindow == 0)
			return false;
		return in_window(sequence, receiveNext, receiveWindow)
			|| in_window(sequence + size - 1, receiveNext, receiveWindow);
	}
}


static inline bool
is_writable(tcp_state state)
{
	return state == ESTABLISHED || state == FINISH_RECEIVED;
}


static inline bool
is_establishing(tcp_state state)
{
	return state == SYNCHRONIZE_SENT || state == SYNCHRONIZE_RECEIVED;
}


static inline uint32
tcp_now()
{
	return system_time() / TCP_TIMESTAMP_FACTOR;
}


static inline uint32
tcp_diff_timestamp(uint32 base)
{
	const uint32 now = tcp_now();
	if (now >= base)
		return now - base;

	return now + UINT_MAX - base;
}


static inline bool
state_needs_finish(int32 state)
{
	return state == WAIT_FOR_FINISH_ACKNOWLEDGE
		|| state == FINISH_SENT || state == CLOSING;
}


//	#pragma mark -


TCPEndpoint::TCPEndpoint(net_socket* socket)
	:
	ProtocolSocket(socket),
	fManager(NULL),
	fListenBacklog(0),
	fSyncacheCount(0),
	fOptions(0),
	fSendWindowShift(0),
	fReceiveWindowShift(0),
	fSendUnacknowledged(0),
	fSendNext(0),
	fSendMax(0),
	fSendUrgentOffset(0),
	fSendWindow(0),
	fSendWl1(0),
	fSendWl2(0),
	fSendMaxWindow(0),
	fSendMaxSegmentSize(TCP_DEFAULT_MAX_SEGMENT_SIZE),
	fSendMaxSegments(0),
	fSendQueue(socket->send.buffer_size),
	fInitialSendSequence(0),
	fPreviousHighestAcknowledge(0),
	fDuplicateAcknowledgeCount(0),
	fPreviousFlightSize(0),
	fRecover(0),
	fRoute(NULL),
	fReceiveNext(0),
	fReceiveMaxAdvertised(0),
	fReceiveWindow(socket->receive.buffer_size),
	fReceiveMaxSegmentSize(TCP_DEFAULT_MAX_SEGMENT_SIZE),
	fReceiveQueue(socket->receive.buffer_size),
	fSmoothedRoundTripTime(-1),
	fRoundTripVariation(0),
	fSendTime(0),
	fRoundTripStartSequence(0),
	fRetransmitTimeout(TCP_SYN_RETRANSMIT_TIMEOUT),
	fRetransmitInitialCount(0),
	fPolicyTeam(-1),
	fPolicyRecheck(0),
	fReceivedTimestamp(0),
	fSendSizingTimestamp(0),
	fCongestionWindow(0),
	fSlowStartThreshold(0),
	fEcnReactionSequence(0),
	fFRTOState(FRTO_NONE),
	fFRTOPipePrevious(0),
	fFRTOEcnReactionPrevious(0),
	fFRTOEcnCwrPrevious(false),
	fFRTORetransmitEnd(0),
	fState(CLOSED),
	fFlags(FLAG_OPTION_WINDOW_SCALE | FLAG_OPTION_TIMESTAMP
		| (gEcnEnabled ? FLAG_ECN_ENABLED : 0)
		| FLAG_OPTION_SACK_PERMITTED | FLAG_AUTO_RECEIVE_BUFFER_SIZE
		| FLAG_AUTO_SEND_BUFFER_SIZE)
{
	// TODO: to be replaced with a real read/write locking strategy!
	mutex_init(&fLock, "tcp lock");

	fReceiveCondition.Init(this, "tcp receive");
	fSendCondition.Init(this, "tcp send");

	gStackModule->init_timer(&fPersistTimer, TCPEndpoint::_PersistTimer, this);
	gStackModule->init_timer(&fRetransmitTimer, TCPEndpoint::_RetransmitTimer,
		this);
	gStackModule->init_timer(&fDelayedAcknowledgeTimer,
		TCPEndpoint::_DelayedAcknowledgeTimer, this);
	gStackModule->init_timer(&fTimeWaitTimer, TCPEndpoint::_TimeWaitTimer,
		this);
	fTimeWaitStart = 0;

	T(APICall(this, "constructor"));
}


TCPEndpoint::~TCPEndpoint()
{
	mutex_lock(&fLock);

	T(APICall(this, "destructor"));

	_CancelConnectionTimers();
	gStackModule->cancel_timer(&fTimeWaitTimer);
	T(TimerSet(this, "time-wait", -1));

	// Only a connection that was never accepted can still be open here: its
	// listening socket was closed, or had its backlog reduced. Reset it, or
	// the peer would wait on it forever. In SYNCHRONIZE_RECEIVED, the peer may
	// already be connected, too.
	if (fState == SYNCHRONIZE_RECEIVED || fState == ESTABLISHED
		|| fState == FINISH_RECEIVED) {
		fState = CLOSED;
		T(State(this));
		fSendNext = fSendMax;
		_SendReset(true);
	}

	if (fManager != NULL) {
		fManager->Unbind(this);
		put_endpoint_manager(fManager);
	}

	// A hook the timer thread has already taken off its list is not stopped
	// by cancel_timer(): it is about to lock fLock. Destroying the lock first
	// left it locking a destroyed mutex, which a KDEBUG kernel panics on
	// ("using uninitialized lock" in _RetransmitTimer). Mark the endpoint
	// (the hooks return without re-arming anything), let any such hook run,
	// and only then destroy the lock. Nothing else can reach the endpoint
	// any more: it is unbound and its socket is gone.
	fFlags |= FLAG_DELETING;
	mutex_unlock(&fLock);

	gStackModule->wait_for_timer(&fRetransmitTimer);
	gStackModule->wait_for_timer(&fPersistTimer);
	gStackModule->wait_for_timer(&fDelayedAcknowledgeTimer);
	gStackModule->wait_for_timer(&fTimeWaitTimer);

	mutex_destroy(&fLock);

	gDatalinkModule->put_route(Domain(), fRoute);
}


status_t
TCPEndpoint::InitCheck() const
{
	return B_OK;
}


//	#pragma mark - protocol API


status_t
TCPEndpoint::Open()
{
	TRACE("Open()");
	T(APICall(this, "open"));

	status_t status = ProtocolSocket::Open();
	if (status < B_OK)
		return status;

	fManager = get_endpoint_manager(Domain());
	if (fManager == NULL)
		return EAFNOSUPPORT;

	return B_OK;
}


status_t
TCPEndpoint::Close()
{
	MutexLocker locker(fLock);

	TRACE("Close()");
	T(APICall(this, "close"));

	fFlags |= FLAG_NO_READER;

	if (fState == LISTEN) {
		delete_sem(fAcceptSemaphore);
		fManager->RemoveSyncacheEntries(this);
	}

	if (fState == SYNCHRONIZE_SENT || fState == LISTEN) {
		// TODO: what about linger in case of SYNCHRONIZE_SENT?
		fState = CLOSED;
		T(State(this));
		return B_OK;
	}

	// handle linger with zero timeout: an abortive close, which resets the
	// peer and discards what is queued. Unlike RFC 793 ABORT, the RST also
	// goes out in CLOSING and LAST-ACK; only CLOSED and TIME_WAIT send none.
	// The RST has to be sent through _SendReset(): _SendQueued() refuses to
	// send anything once the state is CLOSED, so a peer never learnt of the
	// abort until its next send bounced off the vanished endpoint.
	if ((socket->options & SO_LINGER) != 0 && socket->linger == 0) {
		bool sendReset = fState != CLOSED && fState != TIME_WAIT;
		fState = CLOSED;
		T(State(this));
		_CancelConnectionTimers();
		if (sendReset) {
			// The RST must carry the highest sequence sent, or an
			// RFC 5961 conformant peer would discard it.
			fSendNext = fSendMax;
			_SendReset(true);
		}
		return B_OK;
	}

	status_t status = _Disconnect(true);
	if (status != B_OK)
		return status;

	if ((socket->options & SO_LINGER) != 0) {
		TRACE("Close(): Lingering for %i secs", socket->linger);

		bigtime_t maximum = system_time() + (socket->linger * 1000000LL);

		// a reset doesn't empty the queue
		while (fState != CLOSED && fSendQueue.Used() > 0) {
			status = _WaitForCondition(fSendCondition, locker, maximum);
			if (status == B_TIMED_OUT || status == B_WOULD_BLOCK)
				break;
			else if (status < B_OK)
				return status;
		}

		TRACE("Close(): after waiting, the SendQ was left with %" B_PRIuSIZE
			" bytes.", fSendQueue.Used());
	}
	return B_OK;
}


void
TCPEndpoint::Free()
{
	MutexLocker _(fLock);

	TRACE("Free()");
	T(APICall(this, "free"));

	if (fState <= SYNCHRONIZE_SENT)
		return;

	if ((fFlags & FLAG_DELETE_ON_CLOSE) == 0) {
		// we'll be freed later when the 2MSL timer expires; FLAG_CLOSED stands
		// for this reference, whoever releases it has to clear the flag
		gSocketModule->acquire_socket(socket);
		fFlags |= FLAG_CLOSED;

		// we are only interested in the timer, not in changing state
		_EnterTimeWait();
	}
}


/*!	Creates and sends a synchronize packet to /a address, and then waits
	until the connection has been established or refused.
*/
status_t
TCPEndpoint::Connect(const sockaddr* address)
{
	if (!AddressModule()->is_same_family(address))
		return EAFNOSUPPORT;

	MutexLocker locker(fLock);

	TRACE("Connect() on address %s", PrintAddress(address));
	T(APICall(this, "connect"));

	if (gStackModule->is_restarted_syscall()) {
		bigtime_t timeout = gStackModule->restore_syscall_restart_timeout();
		status_t status = _WaitForEstablished(locker, timeout);
		TRACE("  Connect(): Connection complete: %s (timeout was %"
			B_PRIdBIGTIME ")", strerror(status), timeout);
		return posix_error(status);
	}

	// Can only call connect() from CLOSED or LISTEN states
	// otherwise endpoint is considered already connected
	if (fState == LISTEN) {
		// this socket is about to connect; remove pending connections in the backlog
		fManager->RemoveSyncacheEntries(this);
		gSocketModule->set_max_backlog(socket, 0);
	} else if (fState == ESTABLISHED) {
		return EISCONN;
	} else if (fState != CLOSED)
		return EALREADY;

	// consider destination address INADDR_ANY as INADDR_LOOPBACK
	sockaddr_storage _address;
	if (AddressModule()->is_empty_address(address, false)) {
		AddressModule()->get_loopback_address((sockaddr *)&_address);
		// for IPv4 and IPv6 the port is at the same offset
		((sockaddr_in &)_address).sin_port = ((sockaddr_in *)address)->sin_port;
		address = (sockaddr *)&_address;
	}

	status_t status = _PrepareSendPath(address);
	if (status < B_OK)
		return status;

	TRACE("  Connect(): starting 3-way handshake...");

	fFlags |= FLAG_CAN_NOTIFY;
	// forget the send-error state of any previous connection on this socket:
	// a stale, unconsumed socket->error (e.g. from an earlier failed connect)
	// would mislabel the first send() of this connection once it is CLOSED
	fFlags &= ~(FLAG_SEND_ERROR_REPORTED | FLAG_WAS_ESTABLISHED
		| FLAG_WAS_RESET);
	socket->error = B_OK;
	fState = SYNCHRONIZE_SENT;
	T(State(this));

	fPolicyTeam = team_get_current_team_id();
	switch (_CheckPolicy()) {
		case NET_POLICY_DENY:
			_Close();
			return ECONNREFUSED;

		case NET_POLICY_PENDING:
			// Not decided yet: the SYN is held back, as if it had been lost,
			// and _Retransmit() asks again. connect() waits as it would for
			// a slow peer, or returns EINPROGRESS on a non-blocking socket.
			fFlags |= FLAG_POLICY_PENDING;
			fPolicyRecheck = TCP_POLICY_RECHECK_FIRST;
			break;

		default:
			// send SYN
			status = _SendAcknowledge();
			if (status != B_OK) {
				_Close();
				return status;
			}

			// If we are running over Loopback, after _SendQueued() returns we
			// may be in ESTABLISHED already.
			if (fState == ESTABLISHED) {
				TRACE("  Connect() completed after _SendQueued()");
				return B_OK;
			}
			break;
	}

	fRetransmitInitialCount = 0;
	gStackModule->set_timer(&fRetransmitTimer,
		(fFlags & FLAG_POLICY_PENDING) != 0
			? fPolicyRecheck : fRetransmitTimeout);

	// wait until 3-way handshake is complete (if needed)
	bigtime_t timeout = min_c(socket->send.timeout, TCP_CONNECTION_TIMEOUT);
	if (timeout == 0) {
		// we're a non-blocking socket
		TRACE("  Connect() delayed, return EINPROGRESS");
		return EINPROGRESS;
	}

	bigtime_t absoluteTimeout = gStackModule->set_syscall_restart_timeout(timeout);

	status = _WaitForEstablished(locker, absoluteTimeout);
	TRACE("  Connect(): Connection complete: %s (timeout was %" B_PRIdBIGTIME
		")", strerror(status), timeout);
	return posix_error(status);
}


status_t
TCPEndpoint::Accept(struct net_socket** _acceptedSocket)
{
	MutexLocker locker(fLock);

	TRACE("Accept()");
	T(APICall(this, "accept"));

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
#ifdef TRACE_TCP
		if (status == B_OK)
			TRACE("  Accept() returning %p", (*_acceptedSocket)->first_protocol);
#endif
	} while (status != B_OK);

	return status;
}


status_t
TCPEndpoint::Bind(const sockaddr *address)
{
	if (address == NULL)
		return B_BAD_VALUE;

	MutexLocker lock(fLock);

	TRACE("Bind() on address %s", PrintAddress(address));
	T(APICall(this, "bind"));

	if (fState != CLOSED)
		return EISCONN;

	return fManager->Bind(this, address);
}


status_t
TCPEndpoint::Unbind(struct sockaddr *address)
{
	MutexLocker _(fLock);

	TRACE("Unbind()");
	T(APICall(this, "unbind"));

	return fManager->Unbind(this);
}


status_t
TCPEndpoint::Listen(int count)
{
	MutexLocker _(fLock);

	TRACE("Listen()");
	T(APICall(this, "listen"));

	if (fState != CLOSED && fState != LISTEN)
		return B_BAD_VALUE;

	if (fState == CLOSED) {
		fAcceptSemaphore = create_sem(0, "tcp accept");
		if (fAcceptSemaphore < B_OK)
			return ENOBUFS;

		status_t status = fManager->SetPassive(this);
		if (status != B_OK) {
			delete_sem(fAcceptSemaphore);
			fAcceptSemaphore = -1;
			return status;
		}
	}

	fListenBacklog = (uint32)count;
	if (fListenBacklog > 256)
		fListenBacklog = 256;

	const uint32 backlogLimit = tcp_pending_backlog_limit(fListenBacklog);
	const uint32 children
		= (uint32)gSocketModule->count_children(socket);
	fManager->RemoveSyncacheEntries(this,
		children >= backlogLimit ? 0 : backlogLimit - children);
	gSocketModule->set_max_backlog(socket, count);

	fFlags |= FLAG_CAN_NOTIFY;
	fState = LISTEN;
	T(State(this));
	return B_OK;
}


status_t
TCPEndpoint::Shutdown(int direction)
{
	MutexLocker lock(fLock);

	TRACE("Shutdown(%i)", direction);
	T(APICall(this, "shutdown"));

	if (direction == SHUT_RD || direction == SHUT_RDWR) {
		fFlags |= FLAG_NO_RECEIVE;
		// Wake anyone waiting to read: recv() now returns the end of the
		// stream, and select() and poll() report the socket readable.
		_NotifyReader();
	}

	if (direction == SHUT_WR || direction == SHUT_RDWR) {
		// TODO: That's not correct. After read/write shutting down the socket
		// one should still be able to read previously arrived data.
		_Disconnect(false);

		// Wake anyone waiting for room in the send queue: nothing more can
		// be sent, and SendData() returns EPIPE once it sees the new state.
		// Without this such a thread waits until the peer acknowledges
		// something, which it may never do.
		fSendCondition.NotifyAll();
	}

	return B_OK;
}


/*!	Puts data contained in \a buffer into send buffer */
status_t
TCPEndpoint::SendData(net_buffer *buffer)
{
	MutexLocker lock(fLock);

	TRACE("SendData(buffer %p, size %" B_PRIu32 ", flags %#" B_PRIx32
		") [total %" B_PRIuSIZE " bytes, has %" B_PRIuSIZE "]", buffer,
		buffer->size, buffer->msg_flags, fSendQueue.Size(), fSendQueue.Free());
	T(APICall(this, "senddata"));

	const uint32 flags = buffer->msg_flags;
	if ((flags & ~(MSG_DONTWAIT | MSG_OOB | MSG_EOF)) != 0)
		return EOPNOTSUPP;

	if (fState == CLOSED)
		return _ClosedSendStatus();
	if (fState == LISTEN)
		return EDESTADDRREQ;
	if (!is_writable(fState) && !is_establishing(fState))
		return EPIPE;

	size_t left = buffer->size;

	bigtime_t timeout = 0;
	if ((flags & MSG_DONTWAIT) == 0) {
		if (gStackModule->is_restarted_syscall())
			timeout = gStackModule->restore_syscall_restart_timeout();
		else
			timeout = gStackModule->set_syscall_restart_timeout(socket->send.timeout);
	}

	while (left > 0) {
		while (fSendQueue.Free() < socket->send.low_water_mark) {
			// initiate a send before waiting
			_SendQueued();

			// wait until enough space is available
			status_t status = _WaitForCondition(fSendCondition, lock, timeout);
			if (status < B_OK) {
				TRACE("  SendData() returning %s (%d)",
					strerror(posix_error(status)), (int)posix_error(status));
				return posix_error(status);
			}

			if (fState == CLOSED)
				return _ClosedSendStatus();
			if (!is_writable(fState) && !is_establishing(fState))
				return EPIPE;
		}

		size_t size = fSendQueue.Free();
		if (size < left) {
			// we need to split the original buffer
			net_buffer* clone = gBufferModule->clone(buffer, false);
				// TODO: add offset/size parameter to net_buffer::clone() or
				// even a move_data() function, as this is a bit inefficient
			if (clone == NULL)
				return ENOBUFS;

			status_t status = gBufferModule->trim(clone, size);
			if (status != B_OK) {
				gBufferModule->free(clone);
				return status;
			}

			gBufferModule->remove_header(buffer, size);
			left -= size;
			fSendQueue.Add(clone);
		} else {
			left -= buffer->size;
			fSendQueue.Add(buffer);
		}
	}

	TRACE("  SendData(): %" B_PRIuSIZE " bytes used.", fSendQueue.Used());

	bool force = false;
	if ((flags & MSG_OOB) != 0) {
		fSendUrgentOffset = fSendQueue.LastSequence();
			// RFC 961 specifies that the urgent offset points to the last
			// byte of urgent data. However, this is commonly implemented as
			// here, ie. it points to the first byte after the urgent data.
		force = true;
	}
	if ((flags & MSG_EOF) != 0)
		_Disconnect(false);

	_SendQueued(force);

	return B_OK;
}


ssize_t
TCPEndpoint::SendAvailable()
{
	MutexLocker locker(fLock);

	ssize_t available = 0;

	if (is_writable(fState))
		available = fSendQueue.Free();
	else if (is_establishing(fState))
		available = 0;
	else if ((fFlags & FLAG_CAN_NOTIFY) != 0)
		available = EPIPE;

	TRACE("SendAvailable(): %" B_PRIdSSIZE, available);
	T(APICall(this, "sendavailable"));
	return available;
}


status_t
TCPEndpoint::FillStat(net_stat *stat)
{
	MutexLocker _(fLock);

	strlcpy(stat->state, name_for_state(fState), sizeof(stat->state));
	stat->receive_queue_size = fReceiveQueue.Available();
	stat->send_queue_size = fSendQueue.Used();

	return B_OK;
}


status_t
TCPEndpoint::ReadData(size_t numBytes, uint32 flags, net_buffer** _buffer)
{
	if ((flags & ~(MSG_DONTWAIT | MSG_WAITALL | MSG_PEEK)) != 0)
		return EOPNOTSUPP;

	MutexLocker locker(fLock);

	TRACE("ReadData(%" B_PRIuSIZE " bytes, flags %#" B_PRIx32 ")", numBytes,
		flags);
	T(APICall(this, "readdata"));

	*_buffer = NULL;

	if (fState == CLOSED || fState == LISTEN) {
		// After an orderly close, what is still queued can be read below,
		// and then the end of the stream.
		status_t status = _ClosedReceiveStatus();
		if (status != B_OK)
			return status;
		if (fState == LISTEN)
			return ENOTCONN;
	}

	bigtime_t timeout = 0;
	if ((flags & MSG_DONTWAIT) == 0) {
		if (gStackModule->is_restarted_syscall())
			timeout = gStackModule->restore_syscall_restart_timeout();
		else
			timeout = gStackModule->set_syscall_restart_timeout(socket->receive.timeout);
	}

	if (fState == SYNCHRONIZE_SENT || fState == SYNCHRONIZE_RECEIVED) {
		if (flags & MSG_DONTWAIT)
			return B_WOULD_BLOCK;

		status_t status = _WaitForEstablished(locker, timeout);
		if (status < B_OK)
			return posix_error(status);
	}

	size_t dataNeeded = socket->receive.low_water_mark;

	// When MSG_WAITALL is set then the function should block
	// until the full amount of data can be returned.
	if (flags & MSG_WAITALL)
		dataNeeded = numBytes;

	// TODO: add support for urgent data (MSG_OOB)

	while (true) {
		if (fState == CLOSED) {
			// The connection was closed, or reset while we waited: hand out
			// what is still queued, then report the end or the error.
			if (fReceiveQueue.Available() > 0)
				break;
			return _ClosedReceiveStatus();
		}

		if (fState == CLOSING || fState == WAIT_FOR_FINISH_ACKNOWLEDGE
			|| fState == TIME_WAIT) {
			// ``Connection closing''.
			if (fReceiveQueue.Available() > 0)
				break;
			return B_OK;
		}

		if (fReceiveQueue.Available() > 0) {
			if (fReceiveQueue.Available() >= dataNeeded
				|| (fReceiveQueue.PushedData() > 0
					&& fReceiveQueue.PushedData() >= fReceiveQueue.Available()))
				break;
		} else if (fState == FINISH_RECEIVED) {
			// ``If no text is awaiting delivery, the RECEIVE will
			//   get a Connection closing''.
			return B_OK;
		}

		// Reading was shut down: hand out what is queued, then the end of
		// the stream, also to a caller that won't wait.
		if ((fFlags & FLAG_NO_RECEIVE) != 0) {
			if (fReceiveQueue.Available() > 0)
				break;
			return B_OK;
		}

		if (timeout == 0)
			return B_WOULD_BLOCK;

		status_t status = _WaitForCondition(fReceiveCondition, locker, timeout);
		if (status < B_OK) {
			// The Open Group base specification mentions that EINTR should be
			// returned if the recv() is interrupted before _any data_ is
			// available. So we actually check if there is data, and if so,
			// push it to the user.
			if ((status == B_TIMED_OUT || status == B_INTERRUPTED)
				&& fReceiveQueue.Available() > 0)
				break;

			return posix_error(status);
		}
	}

	TRACE("  ReadData(): %" B_PRIuSIZE " are available.",
		fReceiveQueue.Available());

	if (numBytes < fReceiveQueue.Available())
		fReceiveCondition.NotifyAll();

	bool clone = (flags & MSG_PEEK) != 0;

	ssize_t receivedBytes = fReceiveQueue.Get(numBytes, !clone, _buffer);

	TRACE("  ReadData(): %" B_PRIuSIZE " bytes kept.",
		fReceiveQueue.Available());

	if (fReceiveQueue.Available() == 0 && fState == FINISH_RECEIVED)
		socket->receive.low_water_mark = 0;

	// if we opened the window, check if we should send a window update
	if (!clone && fState != CLOSED) {
		// Only send if there's less than half the window size remaining.
		// TODO: This should use fReceiveWindow but that stays constant at present
		// due to another TODO.
		// The peer may have sent past the advertised edge (we accept what
		// fits into the queue, and the advertised window is rounded down to
		// the window shift), or the FIN took one more sequence number: then
		// no window is left, instead of a wrapped-around huge one.
		uint32 windowSizeRemaining = 0;
		if (fReceiveNext < fReceiveMaxAdvertised)
			windowSizeRemaining
				= (fReceiveMaxAdvertised - fReceiveNext).Number();
		if (windowSizeRemaining <= (fReceiveQueue.Size() / 2))
			_SendAcknowledge();
	}

	return receivedBytes;
}


ssize_t
TCPEndpoint::ReadAvailable()
{
	MutexLocker locker(fLock);

	TRACE("ReadAvailable(): %" B_PRIdSSIZE, _AvailableData());
	T(APICall(this, "readavailable"));

	return _AvailableData();
}


status_t
TCPEndpoint::SetSendBufferSize(size_t length)
{
	MutexLocker _(fLock);
	fSendQueue.SetMaxBytes(length);
	fFlags &= ~FLAG_AUTO_SEND_BUFFER_SIZE;
	return B_OK;
}


status_t
TCPEndpoint::SetReceiveBufferSize(size_t length)
{
	MutexLocker _(fLock);
	fReceiveQueue.SetMaxBytes(length);
	fFlags &= ~FLAG_AUTO_RECEIVE_BUFFER_SIZE;
	return B_OK;
}


status_t
TCPEndpoint::GetOption(int option, void* _value, int* _length)
{
	if (*_length < (int)sizeof(int))
		return B_BAD_VALUE;

	int* value = (int*)_value;

	switch (option) {
		case TCP_NODELAY:
			if ((fOptions & TCP_NODELAY) != 0)
				*value = 1;
			else
				*value = 0;
			*_length = sizeof(int);
			return B_OK;

		case TCP_MAXSEG:
			*value = fReceiveMaxSegmentSize;
			*_length = sizeof(int);
			return B_OK;

		default:
			return B_BAD_VALUE;
	}
}


status_t
TCPEndpoint::SetOption(int option, const void* _value, int length)
{
	if (option != TCP_NODELAY)
		return B_BAD_VALUE;

	if (length != sizeof(int))
		return B_BAD_VALUE;

	const int* value = (const int*)_value;

	MutexLocker _(fLock);
	if (*value)
		fOptions |= TCP_NODELAY;
	else
		fOptions &= ~TCP_NODELAY;

	return B_OK;
}


//	#pragma mark - misc


bool
TCPEndpoint::IsBound() const
{
	return !LocalAddress().IsEmpty(true);
}


bool
TCPEndpoint::IsLocal() const
{
	return (fFlags & FLAG_LOCAL) != 0;
}


/*!	Returns whether the connection has been closed on both sides for a while,
	and by the user, too, so that a new connection may use its port.
*/
bool
TCPEndpoint::IsReusable() const
{
	return (fFlags & FLAG_CLOSED) != 0
		&& (fState == TIME_WAIT || fState == CLOSED)
		&& tcp_diff_timestamp(fTimeWaitStart) >= kReuseDelay;
}


status_t
TCPEndpoint::DelayedAcknowledge()
{
	// ACKs "MUST" be generated within 500ms of the first unACKed packet, and
	// "SHOULD" be for at least every second full-size segment. (RFC 5681 § 4.2)

	bigtime_t delay = TCP_DELAYED_ACKNOWLEDGE_TIMEOUT;
	if (IsLocal()) {
		// The round trip on a local route takes microseconds: holding an
		// acknowledgement back for the full timeout only stalls a sender
		// that waits for it, for instance on a full send buffer.
		delay = TCP_LOCAL_DELAYED_ACKNOWLEDGE_TIMEOUT;
	}
	if ((fReceiveNext - fLastAcknowledgeSent) >= (fReceiveMaxSegmentSize * 2)) {
		// Trigger an immediate timeout rather than invoking Send directly,
		// allowing multiple invocations to be coalesced.
		delay = 0;
	} else if (gStackModule->is_timer_active(&fDelayedAcknowledgeTimer)) {
		return B_OK;
	}

	gStackModule->set_timer(&fDelayedAcknowledgeTimer, delay);
	T(TimerSet(this, "delayed ack", delay));
	return B_OK;
}


void
TCPEndpoint::_StartPersistTimer()
{
	gStackModule->set_timer(&fPersistTimer, TCP_PERSIST_TIMEOUT);
	T(TimerSet(this, "persist", TCP_PERSIST_TIMEOUT));
}


void
TCPEndpoint::_EnterTimeWait()
{
	TRACE("_EnterTimeWait()");

	if (fState == TIME_WAIT)
		_CancelConnectionTimers();

	_UpdateTimeWait();
}


void
TCPEndpoint::_UpdateTimeWait()
{
	fTimeWaitStart = tcp_now();
	gStackModule->set_timer(&fTimeWaitTimer, TCP_MAX_SEGMENT_LIFETIME << 1);
	T(TimerSet(this, "time-wait", TCP_MAX_SEGMENT_LIFETIME << 1));
}


void
TCPEndpoint::_CancelConnectionTimers()
{
	gStackModule->cancel_timer(&fRetransmitTimer);
	T(TimerSet(this, "retransmit", -1));
	gStackModule->cancel_timer(&fPersistTimer);
	T(TimerSet(this, "persist", -1));
	gStackModule->cancel_timer(&fDelayedAcknowledgeTimer);
	T(TimerSet(this, "delayed ack", -1));
}


/*!	Sends the FIN flag to the peer when the connection is still open.
	Moves the endpoint to the next state depending on where it was.
*/
status_t
TCPEndpoint::_Disconnect(bool closing)
{
	if (fState == SYNCHRONIZE_RECEIVED || fState == ESTABLISHED) {
		// We "should send a RST if there is any unread received data,
		// or if any new data is received" (RFC 2525 § 2.17). This
		// isn't a TCP state, so use a flag.
		if (closing && fReceiveQueue.Available() > 0)
			fFlags |= FLAG_USER_CLOSED;
		fState = FINISH_SENT;
	} else if (fState == FINISH_RECEIVED)
		fState = WAIT_FOR_FINISH_ACKNOWLEDGE;
	else
		return B_OK;

	T(State(this));

	status_t status = _SendQueued();
	if (status != B_OK) {
		// The finish stays pending in the new state: _SendQueued() arms the
		// retransmit timer on its failure paths, and the retry then attaches
		// the FIN to the end of the queue as it would have here. Reverting
		// the state instead would strand the connection -- nothing ever
		// re-enters _Disconnect(), and without the finish state no FIN is
		// attached again, so the peer waits for an end of stream that never
		// comes (issue #1929).
		return status;
	}

	// No CLOSED transition here: _SendQueued() makes it when the reset
	// really goes out. Setting it whenever the send call succeeded dropped
	// the reset (and the data past the window) whenever only part of the
	// queue could be sent.

	return B_OK;
}


void
TCPEndpoint::_MarkEstablished()
{
	fState = ESTABLISHED;
	fFlags |= FLAG_WAS_ESTABLISHED;
	T(State(this));

	gSocketModule->set_connected(socket);
	if (gSocketModule->has_parent(socket))
		release_sem_etc(fAcceptSemaphore, 1, B_DO_NOT_RESCHEDULE);

	fSendCondition.NotifyAll();
	gSocketModule->notify(socket, B_SELECT_WRITE, fSendQueue.Free());
}


status_t
TCPEndpoint::_WaitForEstablished(MutexLocker &locker, bigtime_t timeout)
{
	while (fState < ESTABLISHED) {
		if (socket->error != B_OK)
			return socket->error;
		if (fState == CLOSED)
			return ECONNREFUSED;

		status_t status = _WaitForCondition(fSendCondition, locker, timeout);
		if (status < B_OK)
			return status;
	}

	return B_OK;
}


/*!	What a send on a CLOSED endpoint returns. If the connection had reached
	ESTABLISHED, the first send after a reset reports the pending
	socket->error without a signal (ECONNRESET, or ENOTCONN for a reset in
	CLOSING or WAIT_FOR_FINISH_ACKNOWLEDGE (LAST-ACK), see _Receive()); every
	other send fails with EPIPE and raises SIGPIPE: the later ones, those
	after an orderly close, and those after getsockopt(SO_ERROR) consumed the
	error. An endpoint that never reached ESTABLISHED, including one whose
	connect() failed, reports ENOTCONN as before (Linux: EPIPE, after a still
	pending connect error). socket->error is left for the read side and
	SO_ERROR to report.
*/
status_t
TCPEndpoint::_ClosedSendStatus()
{
	if ((fFlags & FLAG_WAS_ESTABLISHED) == 0)
		return ENOTCONN;
	if ((fFlags & FLAG_SEND_ERROR_REPORTED) != 0)
		return EPIPE;

	// read it only once: SO_ERROR clears it without holding our lock
	status_t error = socket->error;
	if (error != B_OK) {
		fFlags |= FLAG_SEND_ERROR_REPORTED;
		return error;
	}
	return EPIPE;
}


//	#pragma mark - receive


/*!	Returns what reading from a closed connection reports once nothing is
	queued: \c B_OK for the end of the stream, or why there is none.
*/
status_t
TCPEndpoint::_ClosedReceiveStatus() const
{
	// read it only once: SO_ERROR clears it without holding our lock
	status_t error = socket->error;
	if (error != B_OK)
		return error;

	return (fFlags & (FLAG_WAS_ESTABLISHED | FLAG_WAS_RESET))
		== FLAG_WAS_ESTABLISHED ? B_OK : ENOTCONN;
}


void
TCPEndpoint::_Close()
{
	_CancelConnectionTimers();
	fState = CLOSED;
	T(State(this));

	fFlags |= FLAG_DELETE_ON_CLOSE;

	fSendCondition.NotifyAll();
	_NotifyReader();

	if (gSocketModule->has_parent(socket)) {
		// We still have a parent - obviously, we haven't been accepted yet,
		// so no one could ever close us.
		_CancelConnectionTimers();
		gSocketModule->set_aborted(socket);
	}
}


void
TCPEndpoint::_HandleReset(status_t error)
{
	fFlags |= FLAG_WAS_RESET;

	// This sets the error, which has to be there before _Close() wakes up a
	// program that waits in poll(), as SO_ERROR doesn't need our lock.
	gSocketModule->notify(socket, B_SELECT_ERROR, error);

	_Close();
}


static uint32
initial_congestion_window(uint32 maxSegmentSize)
{
	if (maxSegmentSize > 2190)
		return 2 * maxSegmentSize;
	if (maxSegmentSize > 1095)
		return 3 * maxSegmentSize;
	return 4 * maxSegmentSize;
}


/*!	Forward RTO-Recovery (RFC 5682) acknowledgment decision. Evaluates what
	an incoming acknowledgment implies while a retransmission timeout is
	being monitored, advances the F-RTO state, and returns the action the
	caller should take.

	The basic algorithm retransmits only the first unacknowledged segment
	after the timeout. If an acknowledgment then advances beyond data that
	was retransmitted, it must cover a pre-timeout transmission, proving the
	timeout spurious. Duplicate acknowledgments instead indicate genuine
	loss, in which case the algorithm exits and conventional RTO recovery
	continues.
*/
int32
TCPEndpoint::_FRTOAcknowledgeAction(tcp_sequence acknowledge, bool duplicate,
	bool windowOpen, bool newDataAvailable)
{
	if (fFRTOState == FRTO_FIRST_ACK) {
		if (duplicate) {
			// step 2a: no evidence either way, conventional recovery
			fFRTOState = FRTO_NONE;
			return FRTO_ACTION_CONVENTIONAL;
		}

		if (acknowledge < fFRTORetransmitEnd) {
			// step 2a: the acknowledgment does not cover all data that was
			// retransmitted after the timeout, so it provides no evidence
			// either way
			fFRTOState = FRTO_NONE;
			return FRTO_ACTION_CONVENTIONAL;
		}

		if (acknowledge >= fSendMax) {
			// step 2a: covers everything transmitted, which is the common
			// shape of a lost fast retransmission -- not enough evidence
			fFRTOState = FRTO_NONE;
			return FRTO_ACTION_CONVENTIONAL;
		}

		if (!windowOpen || !newDataAvailable) {
			// step 2b: without new data to send the pipe would stall,
			// the recommended action is conventional recovery
			fFRTOState = FRTO_NONE;
			return FRTO_ACTION_CONVENTIONAL;
		}

		// step 2b: partial advance -- transmit new segments instead of
		// continuing the retransmission, and watch the next acknowledgment
		fFRTOState = FRTO_SECOND_ACK;
		return FRTO_ACTION_SEND_NEW;
	}

	if (fFRTOState == FRTO_SECOND_ACK) {
		fFRTOState = FRTO_NONE;
		if (duplicate) {
			// step 3a: genuine loss is likely, continue conventional
			// recovery with a window reflecting the elapsed round trips
			fCongestionWindow = min_c(fCongestionWindow,
				3 * fSendMaxSegmentSize);
			return FRTO_ACTION_CONVENTIONAL;
		}

		// step 3b: only one segment was retransmitted after the timeout,
		// and it was already covered by the first acknowledgment -- so this
		// advance must acknowledge a pre-timeout transmission, which proves
		// the timeout spurious
		return FRTO_ACTION_SPURIOUS;
	}

	return FRTO_ACTION_NONE;
}


void
TCPEndpoint::_DuplicateAcknowledge(tcp_segment_header &segment)
{
	// During RTO recovery, duplicate acknowledgments do not trigger limited
	// transmit, fast retransmit, or another retransmission burst. RFC 5682
	// conventional recovery continues retransmitting the unacknowledged data
	// in slow start as the congestion window permits it; a duplicate ACK does
	// not by itself rewind SND.NXT.
	if ((fFlags & FLAG_RTO_RECOVERY) != 0)
		return;

	if (fDuplicateAcknowledgeCount == 0)
		fPreviousFlightSize = (fSendMax - fSendUnacknowledged).Number();

	if (++fDuplicateAcknowledgeCount < 3) {
		if (fSendQueue.Available(fSendMax) != 0 && fSendWindow != 0) {
			fSendNext = fSendMax;
			fCongestionWindow += fDuplicateAcknowledgeCount * fSendMaxSegmentSize;
			_SendQueued();
			TRACE("_DuplicateAcknowledge(): packet sent under limited transmit on receipt of dup ack");
			fCongestionWindow -= fDuplicateAcknowledgeCount * fSendMaxSegmentSize;
		}
	}

	if (fDuplicateAcknowledgeCount == 3) {
		if ((segment.acknowledge - 1) > fRecover || (fCongestionWindow > fSendMaxSegmentSize &&
			(fSendUnacknowledged - fPreviousHighestAcknowledge) <= 4 * fSendMaxSegmentSize)) {
			fFlags |= FLAG_RECOVERY;
			fRecover = fSendMax.Number() - 1;
			fSlowStartThreshold = max_c(fPreviousFlightSize / 2, 2 * fSendMaxSegmentSize);
			fCongestionWindow = fSlowStartThreshold + 3 * fSendMaxSegmentSize;
			fEcnReactionSequence = fSendMax;
			fFlags |= FLAG_ECN_CWR;
				// a loss-driven reduction is a congestion response like
				// the ECN one (RFC 3168 6.1.2): the peer is owed a CWR so
				// it stops echoing the marks this response answers
			fSendNext = segment.acknowledge;
			_SendQueued();
			TRACE("_DuplicateAcknowledge(): packet sent under fast restransmit on the receipt of 3rd dup ack");
		}
	} else if (fDuplicateAcknowledgeCount > 3) {
		uint32 flightSize = (fSendMax - fSendUnacknowledged).Number();
		if ((fDuplicateAcknowledgeCount - 3) * fSendMaxSegmentSize <= flightSize)
			fCongestionWindow += fSendMaxSegmentSize;
		if (fSendQueue.Available(fSendMax) != 0) {
			fSendNext = fSendMax;
			_SendQueued();
		}
	}
}


void
TCPEndpoint::_UpdateTimestamps(tcp_segment_header& segment,
	size_t segmentLength)
{
	if (fFlags & FLAG_OPTION_TIMESTAMP) {
		tcp_sequence sequence(segment.sequence);

		if (fLastAcknowledgeSent >= sequence
			&& fLastAcknowledgeSent < (sequence + segmentLength))
			fReceivedTimestamp = segment.timestamp_value;
	}
}


void
TCPEndpoint::_UpdateReceiveBuffer()
{
	if (fReceiveWindowShift == 0 || fSmoothedRoundTripTime < 0)
		return;
	if ((fFlags & FLAG_AUTO_RECEIVE_BUFFER_SIZE) == 0)
		return;

	const uint64 maxWindowSize = UINT16_MAX << fReceiveWindowShift;
	if (fReceiveQueue.Size() == maxWindowSize) {
		// The window is already as large as it could be.
		return;
	}

	if (fReceiveSizingTimestamp == 0) {
		fReceiveSizingTimestamp = tcp_now();
		fReceiveSizingReference = fReceiveNext;
		return;
	}

	const uint32 received = (fReceiveNext - fReceiveSizingReference).Number();
	if (received < (fReceiveQueue.Size() / 2))
		return;

	const uint32 since = tcp_diff_timestamp(fReceiveSizingTimestamp);
	if (since == 0 || since < ((uint32)fSmoothedRoundTripTime * 2))
		return;

	fReceiveSizingTimestamp = tcp_now();
	fReceiveSizingReference = fReceiveNext;

	// TODO: add low_resource hook to reduce window sizes.
	if (low_resource_state(B_KERNEL_RESOURCE_MEMORY) != B_NO_LOW_RESOURCE)
		return;

	// Target a window large enough to fit one second of traffic.
	const uint64 oneSecondReceive = (received * 1000LL) / since;
	if (fReceiveQueue.Size() >= oneSecondReceive)
		return;

	// Don't increase the window size too rapidly.
	uint32 newWindowSize = min_c(oneSecondReceive, UINT32_MAX);
	if (newWindowSize > (fReceiveQueue.Size() * 2))
		newWindowSize = fReceiveQueue.Size() * 2;

	// Round to the window shift and max segment size.
	uint32 newWindowShifted = newWindowSize >> fReceiveWindowShift;
	// (a large window shift can make the shifted segment size 0)
	const uint32 maxSegmentShifted
		= max_c(fReceiveMaxSegmentSize >> fReceiveWindowShift, 1);
	newWindowShifted = (newWindowShifted / maxSegmentShifted) * maxSegmentShifted;
	newWindowSize = newWindowShifted << fReceiveWindowShift;

	if (newWindowSize > maxWindowSize)
		newWindowSize = maxWindowSize;
	if (fReceiveQueue.Size() >= newWindowSize)
		return;

	fReceiveQueue.SetMaxBytes(newWindowSize);
	TRACE("TCPEndpoint: updated receive buffer size to %" B_PRIu32 "\n", newWindowSize);
}


/*!	Grows the send buffer when it, and not the network, is what limits the
	connection: everything that may be in flight has to stay in the send queue
	until it is acknowledged, so with the default 64 KiB a connection never has
	more than 64 KiB in flight, and an upload cannot go faster than 64 KiB per
	round trip (about 26 Mbit/s at 20 ms), however fast the path is.

	\a flightSize is the data that was in flight when this acknowledgment came.
	The buffer grows (at most doubling, at most once per round trip) only when
	that filled most of the queue while both the congestion window and the
	peer's window would have allowed more. A larger limit costs no memory by
	itself: the queue only holds what the application has written.
*/
void
TCPEndpoint::_UpdateSendBuffer(uint32 flightSize)
{
	if ((fFlags & FLAG_AUTO_SEND_BUFFER_SIZE) == 0 || fSmoothedRoundTripTime <= 0)
		return;

	const size_t size = fSendQueue.Size();
	if (size >= kMaxAutoSendBufferSize)
		return;

	// The queue limited what was in flight ...
	if (flightSize < size - size / 4)
		return;

	// ... and neither window did.
	if (min_c(fCongestionWindow, fSendWindow) <= flightSize)
		return;

	if (fSendSizingTimestamp != 0
		&& tcp_diff_timestamp(fSendSizingTimestamp)
			< (uint32)fSmoothedRoundTripTime) {
		return;
	}

	// TODO: add low_resource hook to reduce buffer sizes.
	if (low_resource_state(B_KERNEL_RESOURCE_MEMORY) != B_NO_LOW_RESOURCE)
		return;

	fSendSizingTimestamp = tcp_now();
	const size_t newSize = min_c(size * 2, kMaxAutoSendBufferSize);
	fSendQueue.SetMaxBytes(newSize);
	TRACE("TCPEndpoint: updated send buffer size to %" B_PRIuSIZE "\n", newSize);
}


ssize_t
TCPEndpoint::_AvailableData() const
{
	// TODO: Refer to the FLAG_NO_RECEIVE comment above regarding
	//       the application of FLAG_NO_RECEIVE in listen()ing
	//       sockets.
	if (fState == LISTEN)
		return gSocketModule->count_connected(socket);
	if (fState == SYNCHRONIZE_SENT)
		return 0;

	ssize_t availableData = fReceiveQueue.Available();

	// Reading was shut down, or both sides are done: once the queue is empty,
	// that is the end of the stream, also on an accepted socket (which has no
	// FLAG_CAN_NOTIFY).
	if (availableData == 0 && ((fFlags & FLAG_NO_RECEIVE) != 0
			|| ((fFlags & FLAG_WAS_ESTABLISHED) != 0 && !_ShouldReceive())))
		return ESHUTDOWN;
	if (availableData == 0 && !_ShouldReceive() && (fFlags & FLAG_CAN_NOTIFY) != 0)
		return ENOTCONN;
	if (availableData == 0 && (fState == FINISH_RECEIVED || fState == WAIT_FOR_FINISH_ACKNOWLEDGE))
		return ESHUTDOWN;
	return availableData;
}


void
TCPEndpoint::_NotifyReader()
{
	fReceiveCondition.NotifyAll();
	gSocketModule->notify(socket, B_SELECT_READ, _AvailableData());
}


bool
TCPEndpoint::_AddData(tcp_segment_header& segment, net_buffer* buffer)
{
	if ((segment.flags & TCP_FLAG_FINISH) != 0) {
		// Remember the position of the finish received flag
		fFinishReceived = true;
		fFinishReceivedAt = segment.sequence + buffer->size;
	}

	fReceiveQueue.Add(buffer, segment.sequence);
	fReceiveNext = fReceiveQueue.NextSequence();

	if (fFinishReceived) {
		// Set or reset the finish flag on the current segment
		if (fReceiveNext < fFinishReceivedAt)
			segment.flags &= ~TCP_FLAG_FINISH;
		else
			segment.flags |= TCP_FLAG_FINISH;
	}

	TRACE("  _AddData(): adding data, receive next = %" B_PRIu32 ". Now have %"
		B_PRIuSIZE " bytes.", fReceiveNext.Number(), fReceiveQueue.Available());

	_UpdateReceiveBuffer();

	if ((segment.flags & TCP_FLAG_PUSH) != 0)
		fReceiveQueue.SetPushPointer();

	return fReceiveQueue.Available() > 0;
}


void
TCPEndpoint::_PrepareReceivePath(tcp_segment_header& segment)
{
	fInitialReceiveSequence = segment.sequence;
	fSendWl1 = segment.sequence;
	fSendWl2 = segment.acknowledge;
	fFinishReceived = false;
	fReceiveSizingTimestamp = 0;

	// count the received SYN
	segment.sequence++;

	fReceiveNext = segment.sequence;
	fReceiveQueue.SetInitialSequence(segment.sequence);

	if ((fOptions & TCP_NOOPT) == 0) {
		if (segment.max_segment_size > 0) {
			// The maximum size of a segment that a TCP endpoint really sends,
			// the "effective send MSS", MUST be the smaller of the send MSS and
			// the largest transmission size permitted by the IP layer:
			fSendMaxSegmentSize = min_c(segment.max_segment_size,
				_MaxSegmentSize(*PeerAddress()));
			fSendMaxSegmentSize = max_c(fSendMaxSegmentSize,
				(uint32)TCP_MIN_SEND_SEGMENT_SIZE);
		}

		if (segment.options & TCP_HAS_WINDOW_SCALE) {
			fFlags |= FLAG_OPTION_WINDOW_SCALE;
			fSendWindowShift = segment.window_shift;
		} else {
			fFlags &= ~FLAG_OPTION_WINDOW_SCALE;
			fReceiveWindowShift = 0;
		}

		if (segment.options & TCP_HAS_TIMESTAMPS) {
			fFlags |= FLAG_OPTION_TIMESTAMP;
			fReceivedTimestamp = segment.timestamp_value;
		} else
			fFlags &= ~FLAG_OPTION_TIMESTAMP;

		if ((segment.options & TCP_SACK_PERMITTED) == 0) {
			fFlags &= ~FLAG_OPTION_SACK_PERMITTED;
			fFlags &= ~FLAG_AUTO_RECEIVE_BUFFER_SIZE;
		}
	}

	fCongestionWindow = initial_congestion_window(fSendMaxSegmentSize);

	fSendMaxSegments = fCongestionWindow / fSendMaxSegmentSize;
	fSlowStartThreshold = (uint32)segment.advertised_window << fSendWindowShift;

	// The initial send window is taken from the opening segment directly
	// (RFC 9293, 3.10.7.2/3.10.7.3): the segment may not carry an
	// acceptable acknowledgement, so it would not pass the update check
	// in _Receive().
	fSendWindow = segment.AdvertisedWindow(fSendWindowShift);
}


bool
TCPEndpoint::_ShouldReceive() const
{
	if ((fFlags & FLAG_NO_RECEIVE) != 0)
		return false;

	return fState == ESTABLISHED || fState == FINISH_SENT
		|| fState == FINISH_ACKNOWLEDGED || fState == FINISH_RECEIVED;
}


int32
TCPEndpoint::_Spawn(TCPEndpoint* parent, tcp_segment_header& segment,
	net_buffer* buffer)
{
	MutexLocker _(fLock);

	TRACE("Spawn()");
	// Reset local address, so we don't end up with an invalid address in case of failure
	(*LocalAddress())->sa_len = 0;

	if (ProtocolSocket::Open() != B_OK) {
		T(Error(this, "opening failed", __LINE__));
		return DROP;
	}

	fState = SYNCHRONIZE_RECEIVED;
	T(Spawn(parent, this));

	fManager = parent->fManager;

	if (fManager->BindChild(this, buffer->destination) != B_OK) {
		T(Error(this, "binding failed", __LINE__));
		fState = CLOSED;
		T(State(this));
		return DROP;
	}
	if (_PrepareSendPath(buffer->source) != B_OK) {
		T(Error(this, "prepare send faild", __LINE__));
		fState = CLOSED;
		T(State(this));
		return DROP;
	}

	fOptions = parent->fOptions;
	fAcceptSemaphore = parent->fAcceptSemaphore;
	// an SO_SNDBUF set on the listening socket applies to its connections
	fFlags = (fFlags & ~FLAG_AUTO_SEND_BUFFER_SIZE)
		| (parent->fFlags & FLAG_AUTO_SEND_BUFFER_SIZE);

	_PrepareReceivePath(segment);

	if ((fFlags & FLAG_ECN_ENABLED) != 0
		&& (segment.flags & (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
				| TCP_FLAG_CONGESTION_WINDOW_REDUCED))
			== (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
				| TCP_FLAG_CONGESTION_WINDOW_REDUCED)) {
		// the peer requests an ECN-capable connection, and the ecn
		// setting allows us to accept (RFC 3168 6.1.1). Without the
		// first condition, ecn=false would still answer every incoming
		// SYN with ECE and send the data ECT(0) - the setting exists for
		// networks that break ECN, and a server behind one of those can
		// not opt out of what its peers request
		fFlags |= FLAG_ECN_NEGOTIATED;
	}
	segment.flags &= ~(TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED);
		// these bits negotiate ECN on a SYN; they are not a congestion
		// indication or response for the connection that is being created

	// send SYN+ACK
	status_t status = _SendAcknowledge();

	// Arm the retransmit timer for it, exactly as Connect() does for the SYN
	// it sends. Without this, a lost SYN-ACK was repaired only when the peer's
	// own SYN retransmission arrived: the recovery became the peer's RTO
	// rather than ours, and a peer with a shorter connect timeout than our
	// silence took the connection with it. The timer is armed even when the
	// send itself failed -- it is then both what retries the segment and what
	// bounds the lifetime of the half-open connection.
	fRetransmitInitialCount = 0;
	gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
	T(TimerSet(this, "retransmit", fRetransmitTimeout));

	if (status != B_OK) {
		T(Error(this, "sending failed", __LINE__));
		return DROP;
	}

	segment.flags &= ~TCP_FLAG_SYNCHRONIZE;
		// we handled this flag now, it must not be set for further processing

	return _Receive(segment, buffer);
}


/*!	Materializes a completed SYN-cache entry as the endpoint accept() will
	return. The compressed entry represents work the old path did in _Spawn()
	before sending the first SYN-ACK; here that segment is already on the wire,
	so the send-side sequence state is seeded as if it had just consumed the
	SYN, while the receive path is still negotiated from a reconstruction of
	the peer's original SYN.
*/
status_t
TCPEndpoint::_SpawnFromSyncache(TCPEndpoint* parent,
	const SyncacheEntry& entry, tcp_segment_header& segment, net_buffer* buffer,
	int32& action)
{
	MutexLocker _(fLock);
	action = DROP;

	TRACE("SpawnFromSyncache()");
	// Reset the local address, so a failure cannot leave an invalid
	// address behind.
	(*LocalAddress())->sa_len = 0;

	status_t status = ProtocolSocket::Open();
	if (status != B_OK) {
		T(Error(this, "opening failed", __LINE__));
		return status;
	}

	fState = SYNCHRONIZE_RECEIVED;
	T(Spawn(parent, this));

	fManager = parent->fManager;

	status = fManager->BindChild(this, entry.LocalAddress());
	if (status != B_OK) {
		T(Error(this, "binding failed", __LINE__));
		fState = CLOSED;
		T(State(this));
		return status;
	}
	status = _PrepareSendPath(entry.PeerAddress());
	if (status != B_OK) {
		T(Error(this, "prepare send faild", __LINE__));
		fState = CLOSED;
		T(State(this));
		return status;
	}

	fOptions = parent->fOptions;
	fAcceptSemaphore = parent->fAcceptSemaphore;
	// an SO_SNDBUF set on the listening socket applies to its connections
	fFlags = (fFlags & ~FLAG_AUTO_SEND_BUFFER_SIZE)
		| (parent->fFlags & FLAG_AUTO_SEND_BUFFER_SIZE);

	uint8 synchronizeFlags = TCP_FLAG_SYNCHRONIZE;
	if ((entry.fFlags & SYNCACHE_OPTION_ECN) != 0) {
		synchronizeFlags |= TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
			| TCP_FLAG_CONGESTION_WINDOW_REDUCED;
	}

	tcp_segment_header synchronize(synchronizeFlags);
	synchronize.sequence = entry.fInitialReceiveSequence;
	synchronize.advertised_window = entry.fAdvertisedWindow;
	synchronize.max_segment_size = entry.fPeerMaxSegmentSize;
	synchronize.window_shift = entry.fPeerWindowShift;
	synchronize.timestamp_value = entry.fPeerTimestamp;
	if ((entry.fFlags & SYNCACHE_OPTIONS_ENABLED) != 0) {
		if ((entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) != 0)
			synchronize.options |= TCP_HAS_WINDOW_SCALE;
		if ((entry.fFlags & SYNCACHE_OPTION_TIMESTAMP) != 0)
			synchronize.options |= TCP_HAS_TIMESTAMPS;
		if ((entry.fFlags & SYNCACHE_OPTION_SACK_PERMITTED) != 0)
			synchronize.options |= TCP_SACK_PERMITTED;
	}

	_PrepareReceivePath(synchronize);

	// The peer only ever saw the SYN-ACK described by the entry. Reproduce
	// the receive-window scaling it carried even if the listener's buffers
	// were changed while the handshake was in flight.
	if ((entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) != 0)
		fReceiveWindowShift = entry.fReceiveWindowShift;
	else
		fReceiveWindowShift = 0;

	if ((entry.fFlags & SYNCACHE_OPTION_ECN) != 0)
		fFlags |= FLAG_ECN_NEGOTIATED;

	// The stateless SYN-ACK consumed the entry's ISS exactly as the first
	// _PrepareAndSend() in _Spawn() would have.
	fInitialSendSequence = entry.fInitialSendSequence;
	fEcnReactionSequence = fInitialSendSequence;
	fSendUnacknowledged = fInitialSendSequence;
	fSendNext = fInitialSendSequence + 1;
	fSendMax = fSendNext;
	fSendUrgentOffset = fInitialSendSequence;
	fRecover = fInitialSendSequence.Number();
	fSendQueue.SetInitialSequence(fSendNext);

	fLastAcknowledgeSent = entry.fInitialReceiveSequence + 1;
	const uint8 advertisedShift
		= (entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) != 0
			? entry.fReceiveWindowShift : 0;
	const uint32 advertisedWindow = min_c((uint32)TCP_MAX_WINDOW,
		entry.fReceiveBufferSize >> advertisedShift) << advertisedShift;
	fReceiveMaxAdvertised = fReceiveNext + advertisedWindow;

	action = _Receive(segment, buffer);
	return B_OK;
}


int32
TCPEndpoint::_ListenReceive(tcp_segment_header& segment, net_buffer* buffer)
{
	TRACE("ListenReceive()");

	SyncacheEntry syncacheEntry;
	switch (fManager->ProcessSyncacheSegment(segment, buffer, syncacheEntry)) {
		case SYNCACHE_SEGMENT_COMPLETE: {
			// The handshake is complete: only now pay for the full endpoint.
			net_socket* newSocket;
			if (gSocketModule->spawn_pending_socket(socket, &newSocket) < B_OK) {
				T(Error(this, "spawning failed", __LINE__));
				fManager->FinishSyncacheCompletion(syncacheEntry, false);
				return DROP;
			}

			TCPEndpoint* child = (TCPEndpoint*)newSocket->first_protocol;
			int32 action = DROP;
			status_t status = child->_SpawnFromSyncache(this, syncacheEntry,
				segment, buffer, action);
			fManager->FinishSyncacheCompletion(syncacheEntry, status == B_OK);
			// Defer set_aborted() until the child lock is released.
			if (child->State() == CLOSED)
				gSocketModule->set_aborted(newSocket);
			return action;
		}

		case SYNCACHE_SEGMENT_RETRANSMIT:
			fManager->SendSyncacheAcknowledge(syncacheEntry);
			return DROP;

		case SYNCACHE_SEGMENT_RESET:
			return DROP | RESET;

		case SYNCACHE_SEGMENT_DROP:
			return DROP;

		case SYNCACHE_SEGMENT_NONE:
			break;
	}

	// Essentially, we accept only TCP_FLAG_SYNCHRONIZE in this state,
	// but the error behaviour differs
	if (segment.flags & TCP_FLAG_RESET)
		return DROP;
	if (segment.flags & TCP_FLAG_ACKNOWLEDGE)
		return DROP | RESET;
	if ((segment.flags & TCP_FLAG_SYNCHRONIZE) == 0)
		return DROP;

	// TODO: drop broadcast/multicast

	if (gPolicyModule != NULL) {
		switch (gPolicyModule->check_inbound(socket,
				gSocketModule->get_owner(socket), buffer)) {
			case NET_POLICY_DENY:
				return DROP | RESET;
			case NET_POLICY_PENDING:
				// not decided yet: the peer sends its SYN again
				return DROP;
			default:
				break;
		}
	}

	// A SYN carrying data cannot be compressed without queueing the payload
	// as well. Keep the legacy eager endpoint for that corner case; ordinary
	// SYNs, including the ones a flood consists of, only allocate an entry.
	if (buffer->size == 0) {
		int receiveMaxSegmentSize = _MaxSegmentSize(buffer->source);
		net_route* route = gDatalinkModule->get_route(Domain(), buffer->source);
		if (receiveMaxSegmentSize <= 0 || route == NULL) {
			if (route != NULL)
				gDatalinkModule->put_route(Domain(), route);
			return DROP;
		}

		const bool local = (route->flags & RTF_LOCAL) != 0;
		gDatalinkModule->put_route(Domain(), route);

		uint8 receiveWindowShift = 0;
		while (receiveWindowShift < TCP_MAX_WINDOW_SHIFT
			&& (0xffffUL << receiveWindowShift) < socket->receive.buffer_size) {
			receiveWindowShift++;
		}
		if (receiveWindowShift < 8 && !local)
			receiveWindowShift = 8;

		bool duplicate = false;
		status_t status = fManager->InsertSyncache(this, segment, buffer,
			receiveMaxSegmentSize, receiveWindowShift, socket->receive.buffer_size,
			(fOptions & TCP_NOOPT) == 0, syncacheEntry, duplicate);
		if (status == B_OK || duplicate)
			fManager->SendSyncacheAcknowledge(syncacheEntry);
		return DROP;
	}

	// SYNs carrying data still use eager endpoints. Apply the same combined
	// backlog accounting to them before paying for the socket.
	const uint32 backlogLimit = tcp_pending_backlog_limit(fListenBacklog);
	const uint32 children = (uint32)gSocketModule->count_children(socket);
	if (fManager->CountSyncacheEntries(this) + children >= backlogLimit)
		return DROP;

	// spawn new endpoint for accept()
	net_socket* newSocket;
	if (gSocketModule->spawn_pending_socket(socket, &newSocket) < B_OK) {
		T(Error(this, "spawning failed", __LINE__));
		return DROP;
	}

	TCPEndpoint* child = (TCPEndpoint*)newSocket->first_protocol;
	int32 action = child->_Spawn(this, segment, buffer);
	// Defer set_aborted() until the child lock is released.
	if (child->State() == CLOSED)
		gSocketModule->set_aborted(newSocket);
	return action;
}


int32
TCPEndpoint::_SynchronizeSentReceive(tcp_segment_header &segment,
	net_buffer *buffer)
{
	TRACE("_SynchronizeSentReceive()");

	if ((segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0
		&& (fInitialSendSequence >= segment.acknowledge
			|| fSendMax < segment.acknowledge)) {
		// RFC 9293 section 3.10.7.3: an unacceptable ACK is answered with
		// <SEQ=SEG.ACK><CTL=RST> (sent by tcp_receive_data(), as we stay in
		// SYNCHRONIZE_SENT), unless it is itself a RST, which is just dropped.
		// Either way the SYN is retransmitted: such a RST typically comes
		// from a peer TIME_WAIT endpoint of an earlier connection.
		if ((segment.flags & TCP_FLAG_RESET) != 0)
			return DROP;
		return DROP | RESET;
	}

	if (segment.flags & TCP_FLAG_RESET) {
		_HandleReset(ECONNREFUSED);
		return DROP;
	}

	if ((segment.flags & TCP_FLAG_SYNCHRONIZE) == 0)
		return DROP;

	// Only an actual acknowledgement may move fSendUnacknowledged: the
	// crossing SYN of a simultaneous open carries none, and its unused
	// acknowledgement field would corrupt our send state -- the
	// acceptable-ACK check in _Receive() that later completes the handshake
	// relies on it still sitting at the ISS.
	if ((segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0)
		fSendUnacknowledged = segment.acknowledge;
	_PrepareReceivePath(segment);

	if ((fFlags & FLAG_ECN_ENABLED) != 0
		&& (segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0
		&& (segment.flags & TCP_FLAG_CONGESTION_NOTIFICATION_ECHO) != 0
		&& (segment.flags & TCP_FLAG_CONGESTION_WINDOW_REDUCED) == 0) {
		// the SYN-ACK agrees to an ECN-capable connection (RFC 3168 6.1.1)
		fFlags |= FLAG_ECN_NEGOTIATED;
	}
	segment.flags &= ~(TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED);
		// as on the passive side, these are negotiation bits on a SYN-ACK,
		// not congestion signals for the connection that is being created

	if (segment.flags & TCP_FLAG_ACKNOWLEDGE) {
		_MarkEstablished();
	} else {
		// simultaneous open
		fState = SYNCHRONIZE_RECEIVED;
		T(State(this));

		// The SYN-ACK we owe now gets its own retransmission budget and
		// schedule, as a passive child's does in _Spawn(): the SYN
		// retransmissions spent so far must not count against it.
		fRetransmitInitialCount = 0;
		fRetransmitTimeout = TCP_SYN_RETRANSMIT_TIMEOUT;
	}

	segment.flags &= ~TCP_FLAG_SYNCHRONIZE;
		// we handled this flag now, it must not be set for further processing

	return _Receive(segment, buffer) | IMMEDIATE_ACKNOWLEDGE;
}


/*!	Processes ECN state for a segment whose sequence number has been
	accepted. ECE is a congestion signal only when carried by a valid ACK;
	CE and CWR belong to the receive direction and are valid on any accepted
	segment.
*/
void
TCPEndpoint::_ProcessECN(tcp_segment_header& segment, net_buffer* buffer,
	bool validAcknowledge)
{
	if ((fFlags & FLAG_ECN_NEGOTIATED) == 0)
		return;

	// the peer acknowledges our congestion response: stop echoing
	if ((segment.flags & TCP_FLAG_CONGESTION_WINDOW_REDUCED) != 0)
		fFlags &= ~FLAG_ECN_ECHO;

	if ((buffer->buffer_flags & NET_BUFFER_CONGESTION_EXPERIENCED) != 0) {
		// data we received was marked by a congested router: echo the
		// indication back to the sender until it answers with CWR
		fFlags |= FLAG_ECN_ECHO;
	}

	if (!validAcknowledge
		|| (segment.flags & TCP_FLAG_CONGESTION_NOTIFICATION_ECHO) == 0
		|| (fFlags & FLAG_RECOVERY) != 0
		|| (fFlags & FLAG_ECN_CWR) != 0
		|| fSendUnacknowledged < fEcnReactionSequence) {
		return;
	}

	// the peer echoes congestion on data we sent: react like for a loss
	// indication, but at most once per window of data -- the echo persists
	// until our CWR, so the sequence and pending-CWR guards prevent one mark
	// from halving the window repeatedly while no new data is available
	uint32 flightSize = (fSendMax - fSendUnacknowledged).Number();
	fSlowStartThreshold = max_c(flightSize / 2, 2 * fSendMaxSegmentSize);
	if (fCongestionWindow > fSlowStartThreshold)
		fCongestionWindow = fSlowStartThreshold;
	fEcnReactionSequence = fSendMax;
	fFlags |= FLAG_ECN_CWR;
	TRACE("Receive(): ECN congestion echo, window reduced to %"
		B_PRIu32, fCongestionWindow);
}


int32
TCPEndpoint::_Receive(tcp_segment_header& segment, net_buffer* buffer)
{
	// PAWS processing takes precedence over regular TCP acceptability check
	if ((fFlags & FLAG_OPTION_TIMESTAMP) != 0 && (segment.flags & TCP_FLAG_RESET) == 0) {
		if ((segment.options & TCP_HAS_TIMESTAMPS) == 0)
			return DROP;
		if ((int32)(fReceivedTimestamp - segment.timestamp_value) > 0
			&& (fReceivedTimestamp - segment.timestamp_value) <= INT32_MAX)
			return DROP | IMMEDIATE_ACKNOWLEDGE;
	}

	uint32 advertisedWindow = segment.AdvertisedWindow(fSendWindowShift);
	size_t segmentLength = buffer->size;
	tcp_sequence segmentSequence = segment.sequence;
		// as received, before any trimming below - the sequence number the
		// send window update check of RFC 9293 section 3.10.7.4 refers to

	// First, handle the most common case for uni-directional data transfer
	// (known as header prediction - the segment must not change the window,
	// and must be the expected sequence, and contain no control flags).
	// Not after three duplicate acknowledgements: fast recovery is left, and
	// the congestion window deflated, in the standard processing below. An
	// acknowledgement taking this path would leave the endpoint in recovery,
	// where _Acknowledged() sends one segment per acknowledgement.

	if (fState == ESTABLISHED
		&& segment.AcknowledgeOnly()
		&& fReceiveNext == segment.sequence
		&& advertisedWindow > 0 && advertisedWindow == fSendWindow
		&& fSendNext == fSendMax
		&& fDuplicateAcknowledgeCount < 3) {
		_UpdateTimestamps(segment, segmentLength);

		if (segmentLength == 0) {
			// this is a pure acknowledge segment - we're on the sending end
			if (fSendUnacknowledged < segment.acknowledge
				&& fSendMax >= segment.acknowledge) {
				_ProcessECN(segment, buffer, true);
				_Acknowledged(segment);
				return DROP;
			}
		} else if (segment.acknowledge == fSendUnacknowledged
			&& fReceiveQueue.IsContiguous()
			&& fReceiveQueue.Free() >= segmentLength
			&& (fFlags & FLAG_NO_RECEIVE) == 0) {
			fSendWl1 = segment.sequence;
			fSendWl2 = segment.acknowledge;
			_ProcessECN(segment, buffer, true);
			if (_AddData(segment, buffer))
				_NotifyReader();

			return KEEP | ((segment.flags & TCP_FLAG_PUSH) != 0
				? IMMEDIATE_ACKNOWLEDGE : ACKNOWLEDGE);
		}
	}

	// The fast path was not applicable, so we continue with the standard
	// processing of the incoming segment

	ASSERT(fState != SYNCHRONIZE_SENT && fState != LISTEN);

	if (fState != CLOSED && fState != TIME_WAIT) {
		// Check sequence number
		if (!segment_in_sequence(segment, segmentLength, fReceiveNext,
				fReceiveWindow)) {
			TRACE("  Receive(): segment out of window, next: %" B_PRIu32
				" wnd: %" B_PRIu32, fReceiveNext.Number(), fReceiveWindow);
			if ((segment.flags & TCP_FLAG_RESET) != 0) {
				// TODO: this doesn't look right - review!
				return DROP;
			}

			const uint8 handshake = TCP_FLAG_SYNCHRONIZE | TCP_FLAG_ACKNOWLEDGE;
			if (fState == SYNCHRONIZE_RECEIVED
				&& (segment.flags & handshake) == handshake
				&& segment.sequence == fInitialReceiveSequence
				&& fSendUnacknowledged < segment.acknowledge
				&& fSendMax >= segment.acknowledge) {
				// The segment itself is unacceptable, but the acknowledgement
				// it carries completes our handshake, so process that before
				// discarding (RFC 9293 section 3.10.7.4 would discard it
				// unseen). This is what lets a simultaneous open converge:
				// the peer's SYN-ACK repeats a SYN we have already counted,
				// so it sits at RCV.NXT - 1 and never becomes acceptable --
				// without this, the only ACK ever offered to us is thrown
				// away here and both ends keep answering each other's
				// SYN-ACKs with SYN-ACKs. The acknowledgement that goes out
				// below is then sent from ESTABLISHED, and is the plain ACK
				// the out-of-window segment must be answered with anyway.
				// Only the peer's retransmitted SYN-ACK qualifies (SYN set,
				// sequence == IRS): a blind out-of-window segment must not
				// be able to establish with the ACK value alone.
				_MarkEstablished();
				_Acknowledged(segment);
			}

			return DROP | IMMEDIATE_ACKNOWLEDGE;
		}
	}

	if (fState == TIME_WAIT && (segment.flags & TCP_FLAG_FINISH) != 0
		&& (segment.flags & TCP_FLAG_RESET) == 0
		&& tcp_sequence(segment.sequence + buffer->size) < fReceiveNext) {
		// Retransmitted FIN: its sequence number has already been consumed,
		// so the duplicate trimming below would strip the flag unseen, and
		// the segment would be dropped without a word. But the peer
		// retransmits because it never received our acknowledgement, so
		// answer again, and restart the 2MSL timeout as RFC 9293
		// section 3.10.7.4 requires of TIME-WAIT. In every other state the
		// sequence check above already answers this segment out of window.
		_UpdateTimeWait();
		return DROP | IMMEDIATE_ACKNOWLEDGE;
	}

	if ((segment.flags & TCP_FLAG_RESET) != 0) {
		// Is this a valid reset?
		// We generally ignore resets in time wait state (see RFC 1337)
		if (fLastAcknowledgeSent <= segment.sequence
			&& tcp_sequence(segment.sequence) < (fLastAcknowledgeSent
				+ fReceiveWindow)
			&& fState != TIME_WAIT) {
			status_t error;
			if (fState == SYNCHRONIZE_RECEIVED)
				error = ECONNREFUSED;
			else if (fState == CLOSING || fState == WAIT_FOR_FINISH_ACKNOWLEDGE)
				error = ENOTCONN;
			else
				error = ECONNRESET;

			_HandleReset(error);
		}

		return DROP;
	}

	if (fState == FINISH_ACKNOWLEDGED
		&& segment.AcknowledgeOnly()
		&& (fReceiveMaxAdvertised - fReceiveNext).Number() == 0
		&& segmentLength == 0
		&& segment.acknowledge == fSendUnacknowledged) {
		// reset the connection - received another ack packet
		// while finish acknowledged and zero receive window
		return DROP | RESET;
	}

	if ((segment.flags & TCP_FLAG_SYNCHRONIZE) != 0
		|| (fState == SYNCHRONIZE_RECEIVED
			&& (fInitialReceiveSequence > segment.sequence
				|| ((segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0
					&& (fSendUnacknowledged > segment.acknowledge
						|| fSendMax < segment.acknowledge))))) {
		// reset the connection - either the initial SYN was faulty, or we
		// received a SYN within the data stream
		return DROP | RESET;
	}

	const bool validAcknowledge
		= (segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0
			&& segment.acknowledge >= fSendUnacknowledged
			&& fSendMax >= segment.acknowledge;
	// CE and CWR are receive-direction state and must be observed on every
	// sequence-accepted segment, even when a reordered acknowledgement is
	// stale. validAcknowledge only gates the ECE congestion reaction.
	_ProcessECN(segment, buffer, validAcknowledge);

	// TODO: Check this! Why do we advertize a window outside of what we should
	// buffer?
	fReceiveWindow = max_c(fReceiveQueue.Free(), fReceiveWindow);
		// the window must not shrink

	// trim buffer to be within the receive window
	int32 drop = (int32)(fReceiveNext - segment.sequence).Number();
	if (drop > 0) {
		if ((uint32)drop > buffer->size
			|| ((uint32)drop == buffer->size
				&& (segment.flags & TCP_FLAG_FINISH) == 0)) {
			// don't accidently remove a FIN we shouldn't remove
			segment.flags &= ~TCP_FLAG_FINISH;
			drop = buffer->size;
		}

		// remove duplicate data at the start
		TRACE("* remove %" B_PRId32 " bytes from the start", drop);
		gBufferModule->remove_header(buffer, drop);
		segment.sequence += drop;
	}

	if ((fFlags & FLAG_NO_READER) != 0 && buffer->size > 0
		&& (fState == FINISH_SENT || fState == FINISH_ACKNOWLEDGED)
		&& (segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0
		&& fSendMax >= segment.acknowledge) {
		// New data nobody will ever read: tell the peer by resetting the
		// connection (RFC 1122 section 4.2.2.13, RFC 2525 section 2.17).
		// The RST must carry the highest sequence sent, as in Close().
		TRACE("  Receive(): new data after close, resetting");
		fSendNext = fSendMax;
		_SendReset(true);
		_Close();
		return DROP;
	}

	int32 action = KEEP;

	// Immediately acknowledge out-of-order segments, as well as any
	// in-order segments following out-of-order segments, to trigger
	// fast-retransmit and fast-recovery at the sender.
	if (drop != 0 || (drop == 0 && !fReceiveQueue.IsContiguous()))
		action |= IMMEDIATE_ACKNOWLEDGE;

	drop = (int32)(segment.sequence + buffer->size
		- (fReceiveNext + fReceiveWindow)).Number();
	if (drop > 0) {
		// remove data exceeding our window
		if ((uint32)drop >= buffer->size) {
			// if we can accept data, or the segment is not what we'd expect,
			// drop the segment (an immediate acknowledge is always triggered)
			if (fReceiveWindow != 0 || segment.sequence != fReceiveNext)
				return DROP | IMMEDIATE_ACKNOWLEDGE;

			action |= IMMEDIATE_ACKNOWLEDGE;
		}

		if ((segment.flags & TCP_FLAG_FINISH) != 0) {
			// we need to remove the finish, too, as part of the data
			drop--;
		}

		segment.flags &= ~(TCP_FLAG_FINISH | TCP_FLAG_PUSH);
		TRACE("* remove %" B_PRId32 " bytes from the end", drop);
		gBufferModule->remove_trailer(buffer, drop);
	}

#ifdef TRACE_TCP
	if (advertisedWindow > fSendWindow) {
		TRACE("  Receive(): Window update %" B_PRIu32 " -> %" B_PRIu32,
			fSendWindow, advertisedWindow);
	}
#endif

	if (fSendWindow < fSendMaxSegmentSize
			&& (advertisedWindow >= fSendMaxSegmentSize
				|| advertisedWindow > (TCP_DEFAULT_MAX_SEGMENT_SIZE * 3))) {
		// Our current send window is less than a segment wide, and the new one
		// is larger, so trigger a send in case there's anything to be sent.
		action |= SEND_QUEUED;
	}

	// a duplicate acknowledgement must not change the window (RFC 5681)
	const bool windowChanged = advertisedWindow != fSendWindow;

	// Only accept the window update from a segment that is at least as new
	// as the one that last updated the window, and whose acknowledgement
	// is acceptable - reordered or retransmitted segments must not shrink
	// or reopen the window with stale information (RFC 9293, 3.10.7.4).
	if ((fSendWl1 < segmentSequence
			|| (fSendWl1 == segmentSequence && fSendWl2 <= segment.acknowledge))
		&& fSendUnacknowledged <= segment.acknowledge
		&& segment.acknowledge <= fSendMax) {
		fSendWindow = advertisedWindow;
		fSendWl1 = segmentSequence;
		fSendWl2 = segment.acknowledge;
		if (advertisedWindow > fSendMaxWindow)
			fSendMaxWindow = advertisedWindow;
	}

	// Then look at the acknowledgement for any updates

	if ((segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0) {
		// process acknowledged data
		if (fState == SYNCHRONIZE_RECEIVED)
			_MarkEstablished();

		if (fSendMax < segment.acknowledge)
			return DROP | IMMEDIATE_ACKNOWLEDGE;

		if (segment.acknowledge == fSendUnacknowledged) {
			if (buffer->size == 0 && !windowChanged
				&& (segment.flags & TCP_FLAG_FINISH) == 0 && fSendUnacknowledged != fSendMax) {
				TRACE("Receive(): duplicate ack!");
				if (fFRTOState != FRTO_NONE) {
					const bool sentNewData = fFRTOState == FRTO_SECOND_ACK;
					int32 frtoAction = _FRTOAcknowledgeAction(segment.acknowledge,
						true, false, false);
					if (frtoAction == FRTO_ACTION_CONVENTIONAL && sentNewData) {
						// RFC 5682 step 3a: leave the new-data probe behind and
						// restart conventional go-back-N recovery at SND.UNA.
						fSendNext = segment.acknowledge;
						_SendQueued();
					}
				}
				_DuplicateAcknowledge(segment);
			}
		} else if (segment.acknowledge < fSendUnacknowledged) {
			return DROP;
		} else {
			// this segment acknowledges in flight data

			bool sendFRTONewData = false;
			bool spuriousRTO = false;
			if (fFRTOState != FRTO_NONE) {
				const bool sentNewData = fFRTOState == FRTO_SECOND_ACK;
				uint32 flightSizeAfterAcknowledge
					= (fSendMax - segment.acknowledge).Number();
				int32 frtoAction = _FRTOAcknowledgeAction(segment.acknowledge,
					false, fSendWindow > flightSizeAfterAcknowledge,
					fSendQueue.Available(fSendMax) != 0);

				if (frtoAction == FRTO_ACTION_CONVENTIONAL && sentNewData) {
					// The probe phase is over. Rewind before _Acknowledged() so
					// its final queued send resumes go-back-N at the new SND.UNA.
					fSendNext = segment.acknowledge;
				}

				if (frtoAction == FRTO_ACTION_SEND_NEW) {
					// Skip the remaining retransmissions. The new-data probes
					// themselves are sent after the acknowledgment has been
					// processed, when the window and SND.UNA are current.
					fSendNext = fSendMax;
					sendFRTONewData = true;
				} else if (frtoAction == FRTO_ACTION_SPURIOUS) {
					if ((segment.flags & TCP_FLAG_CONGESTION_NOTIFICATION_ECHO)
							!= 0) {
						// The loss was spurious, but the network is signalling
						// congestion right now. _ProcessECN() already skipped
						// this echo: the retransmission pushed
						// fEcnReactionSequence ahead of SND.UNA. Restoring the
						// window here would leave that congestion unanswered --
						// the timeout backoff is kept instead, which is the one
						// response per window RFC 3168 6.1.2 asks for.
						fFlags &= ~FLAG_RTO_RECOVERY;
						fSendNext = fSendMax;
						spuriousRTO = true;
						TRACE("Receive(): spurious RTO with congestion echo, "
							"window stays reduced");
					} else {
						// The timeout was spurious. Follow the RFC 4015 response:
						// the window may cover what remains in flight after this
						// acknowledgment plus the burst a connection is allowed to
						// send into an unprobed network. RFC 5682 sets recover to
						// SND.UNA here so that a later loss can enter fast retransmit.
						uint32 bytesAcknowledged = segment.acknowledge
							- fSendUnacknowledged.Number();
						uint32 initialWindow
							= initial_congestion_window(fSendMaxSegmentSize);
						fCongestionWindow = flightSizeAfterAcknowledge
							+ min_c(bytesAcknowledged, initialWindow);
						fSlowStartThreshold = fFRTOPipePrevious;
						fRecover = segment.acknowledge - 1;
						fFlags &= ~FLAG_RTO_RECOVERY;
						fSendNext = fSendMax;
						// the timeout's congestion response is undone, so its
						// ECN bookkeeping is undone with it: echoes must again
						// be judged against the pre-timeout sequence, not the
						// stale post-retransmission one
						fEcnReactionSequence = fFRTOEcnReactionPrevious;
						// the CWR is restored with it: it is the signal for
						// the very reduction this revert undoes, so keeping it
						// would tell the peer we reduced when we did not, and
						// it would stop echoing marks nobody answered
						if (fFRTOEcnCwrPrevious)
							fFlags |= FLAG_ECN_CWR;
						else
							fFlags &= ~FLAG_ECN_CWR;
						spuriousRTO = true;
						TRACE("Receive(): spurious retransmission timeout detected");
					}
				}
			}

			if (fDuplicateAcknowledgeCount >= 3) {
				// deflate the window.
				if (segment.acknowledge > fRecover) {
					uint32 flightSize = (fSendMax - fSendUnacknowledged).Number();
					fCongestionWindow = min_c(fSlowStartThreshold,
						max_c(flightSize, fSendMaxSegmentSize) + fSendMaxSegmentSize);
					fFlags &= ~FLAG_RECOVERY;
				}
			}

			if (fSendMax == segment.acknowledge)
				TRACE("Receive(): all inflight data ack'd!");

			if (segment.acknowledge > fSendQueue.LastSequence()
					&& fState > ESTABLISHED) {
				TRACE("Receive(): FIN has been acknowledged!");

				switch (fState) {
					case FINISH_SENT:
						fState = FINISH_ACKNOWLEDGED;
						T(State(this));
						break;
					case CLOSING:
						fState = TIME_WAIT;
						T(State(this));
						_EnterTimeWait();
						return DROP;
					case WAIT_FOR_FINISH_ACKNOWLEDGE:
						_Close();
						break;

					default:
						break;
				}
			}

			if (fState != CLOSED) {
				tcp_sequence last = fLastAcknowledgeSent;
				_Acknowledged(segment, !spuriousRTO, !sendFRTONewData);
				if (sendFRTONewData)
					_SendFRTONewData();
				// we just sent an acknowledge, remove from action
				if (last < fLastAcknowledgeSent)
					action &= ~IMMEDIATE_ACKNOWLEDGE;
			}
		}
	}

	if (segment.flags & TCP_FLAG_URGENT) {
		if (fState == ESTABLISHED || fState == FINISH_SENT
			|| fState == FINISH_ACKNOWLEDGED) {
			// TODO: Handle urgent data:
			//  - RCV.UP <- max(RCV.UP, SEG.UP)
			//  - signal the user that urgent data is available (SIGURG)
		}
	}

	bool notify = false;

	// The buffer may be freed if its data is added to the queue, so cache
	// the size as we still need it later.
	const uint32 bufferSize = buffer->size;

	if ((bufferSize > 0 || (segment.flags & TCP_FLAG_FINISH) != 0)
		&& _ShouldReceive())
		notify = _AddData(segment, buffer);
	else {
		if ((fFlags & FLAG_NO_RECEIVE) != 0)
			fReceiveNext += buffer->size;

		action = (action & ~KEEP) | DROP;
	}

	if ((segment.flags & TCP_FLAG_FINISH) != 0) {
		segmentLength++;
		if (fState != CLOSED && fState != LISTEN && fState != SYNCHRONIZE_SENT) {
			TRACE("Receive(): peer is finishing connection!");
			fReceiveNext++;
			notify = true;

			// FIN implies PUSH
			fReceiveQueue.SetPushPointer();

			// we'll reply immediately to the FIN if we are not
			// transitioning to TIME WAIT so we immediatly ACK it.
			action |= IMMEDIATE_ACKNOWLEDGE;

			// other side is closing connection; change states
			switch (fState) {
				case ESTABLISHED:
				case SYNCHRONIZE_RECEIVED:
					fState = FINISH_RECEIVED;
					T(State(this));
					break;
				case FINISH_SENT:
					// simultaneous close
					fState = CLOSING;
					T(State(this));
					break;
				case FINISH_ACKNOWLEDGED:
					fState = TIME_WAIT;
					T(State(this));
					_EnterTimeWait();
					break;
				case TIME_WAIT:
					_UpdateTimeWait();
					break;

				default:
					break;
			}
		}
	}

	if (notify)
		_NotifyReader();

	if (bufferSize > 0 || (segment.flags & TCP_FLAG_SYNCHRONIZE) != 0)
		action |= ACKNOWLEDGE;

	_UpdateTimestamps(segment, segmentLength);

	TRACE("Receive() Action 0x%" B_PRIx32, action);

	return action;
}


/*!	Implements the TIME_WAIT reopen of RFC 6191 (as Linux does): a new SYN
	whose timestamp is not older than the last one received and that is
	beyond the old connection, by timestamp or sequence number, retires this
	endpoint, so that tcp_receive_data() can hand the SYN to the listener.
	The same goes for an endpoint that is CLOSED: when the other side closed
	the connection first, that side is the one in TIME_WAIT.
	Only an endpoint the user has closed can be retired, and only while its
	2MSL timer is still pending, as cancelling it hands us the reference
	Free() acquired for it, released by SegmentReceived() on return.
*/
bool
TCPEndpoint::_RetireForSynchronize(tcp_segment_header& segment)
{
	if ((segment.flags & (TCP_FLAG_SYNCHRONIZE | TCP_FLAG_ACKNOWLEDGE
			| TCP_FLAG_RESET)) != TCP_FLAG_SYNCHRONIZE
		|| (fFlags & FLAG_CLOSED) == 0)
		return false;

	int32 timestampDelta = 0;
	if ((fFlags & FLAG_OPTION_TIMESTAMP) != 0
		&& (segment.options & TCP_HAS_TIMESTAMPS) != 0)
		timestampDelta = (int32)(segment.timestamp_value - fReceivedTimestamp);

	if (timestampDelta < 0 || (timestampDelta == 0
			&& tcp_sequence(segment.sequence) <= fReceiveNext))
		return false;

	if (!gStackModule->cancel_timer(&fTimeWaitTimer))
		return false;

	fState = CLOSED;
	T(State(this));
	fFlags |= FLAG_DELETE_ON_CLOSE;
	return true;
}


int32
TCPEndpoint::SegmentReceived(tcp_segment_header& segment, net_buffer* buffer)
{
	MutexLocker locker(fLock);

	TRACE("SegmentReceived(): buffer %p (%" B_PRIu32 " bytes) address %s "
		"to %s flags %#" B_PRIx8 ", seq %" B_PRIu32 ", ack %" B_PRIu32
		", wnd %" B_PRIu32, buffer, buffer->size, PrintAddress(buffer->source),
		PrintAddress(buffer->destination), segment.flags, segment.sequence,
		segment.acknowledge,
		(uint32)segment.advertised_window << fSendWindowShift);
	T(Receive(this, segment,
		(uint32)segment.advertised_window << fSendWindowShift, buffer));
	int32 segmentAction = DROP;

	switch (fState) {
		case LISTEN:
			segmentAction = _ListenReceive(segment, buffer);
			break;

		case SYNCHRONIZE_SENT:
			segmentAction = _SynchronizeSentReceive(segment, buffer);
			break;

		case TIME_WAIT:
		case CLOSED:
			if (_RetireForSynchronize(segment)) {
				segmentAction = REDISPATCH;
				break;
			}
			// fall through

		case SYNCHRONIZE_RECEIVED:
		case ESTABLISHED:
		case FINISH_RECEIVED:
		case WAIT_FOR_FINISH_ACKNOWLEDGE:
		case FINISH_SENT:
		case FINISH_ACKNOWLEDGED:
		case CLOSING:
			segmentAction = _Receive(segment, buffer);
			break;
	}

	// process acknowledge action as asked for by the *Receive() method
	if (segmentAction & IMMEDIATE_ACKNOWLEDGE)
		_SendAcknowledge(true);
	else if (segmentAction & ACKNOWLEDGE)
		DelayedAcknowledge();

	if (segmentAction & SEND_QUEUED)
		_SendQueued();

	// handle RESET action separately to use actual connection
	// to generate the segment information; in SYNCHRONIZE_SENT, the reset
	// answers an unacceptable ACK, so it is left to tcp_receive_data()
	if ((segmentAction & RESET) != 0 && fState != SYNCHRONIZE_SENT
		&& _SendReset(true) == B_OK) {
		if ((fFlags & FLAG_WAS_ESTABLISHED) != 0 && fState != CLOSED
			&& fState != TIME_WAIT) {
			// the program must not take this for the end of the stream
			_HandleReset(ECONNRESET);
		} else
			fState = CLOSED;
		segmentAction &= ~RESET;
	}

	if ((fFlags & (FLAG_CLOSED | FLAG_DELETE_ON_CLOSE))
			== (FLAG_CLOSED | FLAG_DELETE_ON_CLOSE)) {
		// release the reference Free() acquired, but only once: more segments
		// can arrive before the endpoint is gone
		fFlags &= ~FLAG_CLOSED;

		locker.Unlock();
		if (gSocketModule->release_socket(socket))
			segmentAction |= DELETED_ENDPOINT;
	}

	return segmentAction;
}


/*!	Maps an ICMP or ICMPv6 destination unreachable error to the error a
	connection attempt that it ends reports, or returns B_OK for any other
	error. The mapping follows the one UDP uses.
*/
static status_t
unreachable_error_to_errno(net_error error)
{
	switch (error) {
		case B_NET_ERROR_UNREACH_NET:
		case B_NET_ERROR_UNREACH_NET_UNKNOWN:
		case B_NET_ERROR_UNREACH_NET_TOS:
			return ENETUNREACH;

		case B_NET_ERROR_UNREACH_HOST:
		case B_NET_ERROR_UNREACH_SOURCE_FAIL:
		case B_NET_ERROR_UNREACH_HOST_UNKNOWN:
		case B_NET_ERROR_UNREACH_ISOLATED:
		case B_NET_ERROR_UNREACH_HOST_TOS:
		case B_NET_ERROR_UNREACH_HOST_PRECEDENCE:
		case B_NET_ERROR_UNREACH_PRECEDENCE_CUTOFF:
		case B_NET_ERROR_UNREACH_BEYONDSCOPE:
			return EHOSTUNREACH;

		case B_NET_ERROR_UNREACH_PROTOCOL:
		case B_NET_ERROR_UNREACH_PORT:
		case B_NET_ERROR_UNREACH_NET_PROHIBITED:
		case B_NET_ERROR_UNREACH_HOST_PROHIBITED:
		case B_NET_ERROR_UNREACH_FILTER_PROHIBITED:
			return ECONNREFUSED;

		default:
			return B_OK;
	}
}


/*!	Handles an ICMP or ICMPv6 error about one of our segments. \a sequence
	is the sequence number of that segment, as quoted in the error message.
	Returns B_OK if the error has been dealt with.
*/
status_t
TCPEndpoint::ErrorReceived(net_error error, net_error_data* errorData,
	tcp_sequence sequence)
{
	MutexLocker locker(fLock);

	if (error == B_NET_ERROR_MESSAGE_SIZE && errorData != NULL) {
		// the MTU comes from the network, and may be smaller than our header
		uint32 newMaxSegmentSize = TCP_MIN_SEND_SEGMENT_SIZE;
		if (errorData->mtu > newMaxSegmentSize + sizeof(tcp_header))
			newMaxSegmentSize = errorData->mtu - sizeof(tcp_header);
		if (fSendMaxSegmentSize > newMaxSegmentSize) {
			fSendMaxSegmentSize = newMaxSegmentSize;
			gStackModule->set_timer(&fRetransmitTimer, 0);
		}
		return B_OK;
	}

	// A destination unreachable error ends a connection that is still being
	// established, so that connect() fails at once instead of waiting for
	// its timeout. This includes the soft errors (network or host
	// unreachable) that RFC 1122 4.2.3.9 says not to abort on, as Linux and
	// RFC 5461 4.1 do: for a connection attempt, they mean the peer cannot
	// be reached that way. Synchronized connections are left alone: they
	// do not give up on retransmissions, and RFC 5927 recommends against
	// letting ICMP errors reset them.
	status_t status = unreachable_error_to_errno(error);
	if (status == B_OK
		|| (fState != SYNCHRONIZE_SENT && fState != SYNCHRONIZE_RECEIVED))
		return B_ERROR;

	// RFC 5927 4.1: the error must be about a segment that is still
	// unacknowledged, here our SYN or SYN-ACK, or it may be forged.
	if (sequence < fSendUnacknowledged || sequence >= fSendMax)
		return B_ERROR;

	TRACE("ErrorReceived(): connection attempt failed: %s", strerror(status));
	_HandleReset(status);

	if ((fFlags & (FLAG_CLOSED | FLAG_DELETE_ON_CLOSE))
			== (FLAG_CLOSED | FLAG_DELETE_ON_CLOSE)) {
		// as in SegmentReceived(): release the reference Free() acquired,
		// our caller still holds one
		fFlags &= ~FLAG_CLOSED;

		locker.Unlock();
		gSocketModule->release_socket(socket);
	}

	return B_OK;
}


//	#pragma mark - send


tcp_segment_header
TCPEndpoint::_PrepareSendSegment()
{
	// we don't set FLAG_FINISH here, instead we do it
	// conditionally below depending if we are sending
	// the last bytes of the send queue.

	uint8 flags = 0;
	switch (fState) {
		case CLOSED:
			flags = TCP_FLAG_RESET | TCP_FLAG_ACKNOWLEDGE;
			break;

		case SYNCHRONIZE_SENT:
			flags = TCP_FLAG_SYNCHRONIZE;
			if ((fFlags & FLAG_ECN_ENABLED) != 0) {
				// request an ECN-capable connection (RFC 3168 6.1.1)
				flags |= TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
					| TCP_FLAG_CONGESTION_WINDOW_REDUCED;
			}
			break;

		case SYNCHRONIZE_RECEIVED:
			flags = TCP_FLAG_SYNCHRONIZE | TCP_FLAG_ACKNOWLEDGE;
			if ((fFlags & FLAG_ECN_NEGOTIATED) != 0)
				flags |= TCP_FLAG_CONGESTION_NOTIFICATION_ECHO;
			break;

		case ESTABLISHED:
		case FINISH_RECEIVED:
		case FINISH_ACKNOWLEDGED:
		case TIME_WAIT:
		case WAIT_FOR_FINISH_ACKNOWLEDGE:
		case FINISH_SENT:
		case CLOSING:
			flags = TCP_FLAG_ACKNOWLEDGE;

		default:
			break;
	}

	// echo congestion indications back to the sender until it acknowledges
	// the reduction with CWR -- but never on a SYN, where the bit is part of
	// the ECN negotiation instead of the echo
	if ((fFlags & FLAG_ECN_ECHO) != 0 && (flags & TCP_FLAG_SYNCHRONIZE) == 0)
		flags |= TCP_FLAG_CONGESTION_NOTIFICATION_ECHO;

	tcp_segment_header segment(flags);

	if ((fOptions & TCP_NOOPT) == 0) {
		if ((fFlags & FLAG_OPTION_TIMESTAMP) != 0) {
			segment.options |= TCP_HAS_TIMESTAMPS;
			segment.timestamp_reply = fReceivedTimestamp;
			segment.timestamp_value = tcp_now();
		}

		if ((segment.flags & TCP_FLAG_SYNCHRONIZE) != 0
				&& fSendNext == fInitialSendSequence) {
			// add connection establishment options
			segment.max_segment_size = fReceiveMaxSegmentSize;
			if (fFlags & FLAG_OPTION_WINDOW_SCALE) {
				segment.options |= TCP_HAS_WINDOW_SCALE;
				segment.window_shift = fReceiveWindowShift;
			}
			if ((fFlags & FLAG_OPTION_SACK_PERMITTED) != 0)
				segment.options |= TCP_SACK_PERMITTED;
		}

		if (!fReceiveQueue.IsContiguous()
				&& (fFlags & FLAG_OPTION_SACK_PERMITTED) != 0) {
			segment.options |= TCP_HAS_SACK;
			int maxSackCount = MAX_SACK_BLKS
				- (((fFlags & FLAG_OPTION_TIMESTAMP) != 0) ? 1 : 0);
			memset(segment.sacks, 0, sizeof(segment.sacks));
			segment.sackCount = fReceiveQueue.PopulateSackInfo(fReceiveNext,
				maxSackCount, segment.sacks);
		}
	}

	size_t availableBytes = fReceiveQueue.Free();
	// window size must remain same for duplicate acknowledgements
	if (!fReceiveQueue.IsContiguous())
		availableBytes = (fReceiveMaxAdvertised - fReceiveNext).Number();
	segment.SetAdvertisedWindow(availableBytes, fReceiveWindowShift);

	segment.acknowledge = fReceiveNext.Number();

	// Process urgent data
	if (fSendUrgentOffset > fSendNext) {
		segment.flags |= TCP_FLAG_URGENT;
		segment.urgent_offset = (fSendUrgentOffset - fSendNext).Number();
	} else {
		fSendUrgentOffset = fSendUnacknowledged.Number();
			// Keep urgent offset updated, so that it doesn't reach into our
			// send window on overlap
		segment.urgent_offset = 0;
	}

	return segment;
}


status_t
TCPEndpoint::_PrepareAndSend(tcp_segment_header& segment, net_buffer* buffer,
	bool isRetransmit)
{
	LocalAddress().CopyTo(buffer->source);
	PeerAddress().CopyTo(buffer->destination);

	uint32 size = buffer->size, segmentLength = size;
	segment.sequence = fSendNext.Number();

	TRACE("_PrepareAndSend(): buffer %p (%" B_PRIu32 " bytes) address %s to "
		"%s flags %#" B_PRIx8 ", seq %" B_PRIu32 ", ack %" B_PRIu32
		", rwnd %" B_PRIu16 ", cwnd %" B_PRIu32 ", ssthresh %" B_PRIu32
		", len %" B_PRIu32 ", first %" B_PRIu32 ", last %" B_PRIu32,
		buffer, buffer->size, PrintAddress(buffer->source),
		PrintAddress(buffer->destination), segment.flags, segment.sequence,
		segment.acknowledge, segment.advertised_window,
		fCongestionWindow, fSlowStartThreshold, segmentLength,
		fSendQueue.FirstSequence().Number(),
		fSendQueue.LastSequence().Number());
	T(Send(this, segment, buffer, fSendQueue.FirstSequence(),
		fSendQueue.LastSequence()));

	PROBE(buffer, sendWindow);

	bool sendCongestionWindowReduced = false;
	if ((fFlags & FLAG_ECN_NEGOTIATED) != 0 && buffer->size > 0
		&& !isRetransmit) {
		// RFC 3168: only data packets are marked ECT(0), and retransmissions
		// never are -- a forged congestion indication on a retransmission
		// would be an attack vector with no robustness benefit
		buffer->buffer_flags |= NET_BUFFER_MARK_ECT;
		if ((fFlags & FLAG_ECN_CWR) != 0) {
			// the first new data segment after the reduction carries CWR
			segment.flags |= TCP_FLAG_CONGESTION_WINDOW_REDUCED;
			sendCongestionWindowReduced = true;
		}
	}

	status_t status = add_tcp_header(AddressModule(), segment, buffer);
	if (status != B_OK) {
		gBufferModule->free(buffer);
		return status;
	}

	if (segment.flags & TCP_FLAG_SYNCHRONIZE) {
		segment.options &= ~TCP_HAS_WINDOW_SCALE;
		segment.max_segment_size = 0;
		size++;
	}

	if (segment.flags & TCP_FLAG_FINISH)
		size++;

	status = next->module->send_routed_data(next, fRoute, buffer);
	if (status < B_OK) {
		gBufferModule->free(buffer);
		return status;
	}

	if (sendCongestionWindowReduced)
		fFlags &= ~FLAG_ECN_CWR;

	fSendNext += size;
	if (fSendMax < fSendNext)
		fSendMax = fSendNext;

	fReceiveMaxAdvertised = fReceiveNext + segment.AdvertisedWindow(fReceiveWindowShift);

	if (segmentLength != 0 && fState == ESTABLISHED)
		--fSendMaxSegments;

	if (fSendTime == 0 && !isRetransmit
			&& (segmentLength != 0 || (segment.flags & TCP_FLAG_SYNCHRONIZE) != 0)) {
		fSendTime = tcp_now();
		fRoundTripStartSequence = segment.sequence;
	}

	if (segment.flags & TCP_FLAG_ACKNOWLEDGE) {
		fLastAcknowledgeSent = segment.acknowledge;
		gStackModule->cancel_timer(&fDelayedAcknowledgeTimer);
	}

	return B_OK;
}


inline bool
TCPEndpoint::_ShouldSendSegment(tcp_segment_header& segment, uint32 length,
	uint32 segmentMaxSize, uint32 flightSize)
{
	if (fState == ESTABLISHED && fSendMaxSegments == 0)
		return false;

	if (length > 0) {
		// Avoid the silly window syndrome - we only send a segment in case:
		// - we have a full segment to send, or
		// - we're at the end of our buffer queue, or
		// - the buffer is at least larger than half of the maximum send window,
		//   or
		// - we're retransmitting data
		if (length == segmentMaxSize
			|| tcp_sequence(fSendNext + length) == fSendQueue.LastSequence()
			|| (fSendMaxWindow > 0 && length >= fSendMaxWindow / 2))
			return true;
	}

	// check if we need to send a window update to the peer
	if (segment.advertised_window > 0) {
		// correct the window to take into account what already has been advertised
		uint32 window = segment.AdvertisedWindow(fReceiveWindowShift)
			- (fReceiveMaxAdvertised - fReceiveNext).Number();
		if (fReceiveNext == (fReceiveMaxAdvertised + 1))
			window = 0;

		// if the window opened by at least the maximum segment size, or half
		// the maximum buffer size, we send a window update (RFC 1122,
		// 4.2.3.3: min(RCV.BUFF/2, Eff.snd.MSS))
		if (window >= fReceiveMaxSegmentSize
			|| window >= (socket->receive.buffer_size >> 1))
			return true;
	}

	if ((segment.flags & (TCP_FLAG_SYNCHRONIZE | TCP_FLAG_FINISH
			| TCP_FLAG_RESET)) != 0)
		return true;

	// We do have urgent data pending
	if (fSendUrgentOffset > fSendNext)
		return true;

	// there is no reason to send a segment just now
	return false;
}


status_t
TCPEndpoint::_SendAcknowledge(bool force)
{
	if (fRoute == NULL || fState == LISTEN)
		return B_ERROR;

	if (fState == SYNCHRONIZE_RECEIVED && fSendNext != fInitialSendSequence) {
		// Once our SYN has consumed the ISS, answer anything this state would
		// acknowledge with a (re)transmission of the SYN-ACK at the ISS. For
		// a passive child that is every SYN-ACK after the first one _Spawn()
		// sends; in a simultaneous open our SYN already went out from
		// SYNCHRONIZE_SENT, so the first SYN-ACK comes through here too. The
		// plain acknowledgement RFC 9293 section 3.10.7.4 prescribes for an
		// unacceptable segment -- <SEQ=SND.NXT><ACK=RCV.NXT> -- is useless to
		// a peer still in SYN-SENT, which drops any segment carrying neither
		// SYN nor RST (section 3.10.7.3), so the strict exchange livelocks
		// until the peer gives up; Linux (tcp_check_req()) and FreeBSD
		// (syncache_respond()) retransmit the SYN-ACK for the same reason.
		// Sending a fresh segment from here would also be actively wrong:
		// _PrepareAndSend() stamps it with fSendNext -- ISS + 1 by now, which
		// the peer takes for our initial sequence number, putting it one byte
		// ahead of our stream -- and _PrepareSendSegment() only adds the MSS,
		// window-scale and SACK-permitted options at the initial send
		// sequence, so the reply silently withdraws what the handshake had
		// already negotiated. This catches every path that acknowledges in
		// this state: the peer's retransmitted SYN (out of window by
		// construction, a zero-length segment at RCV.NXT - 1), the other
		// out-of-window arms, the PAWS reject, and the delayed acknowledge
		// timer.
		if (fRetransmitInitialCount >= TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS) {
			// Out of budget: stop answering, and in particular stop pushing
			// the retransmit timer back, so that the already-armed timer can
			// fire and take the give-up arm in _Retransmit(). Answering here
			// regardless would let a peer that keeps provoking us at sub-RTO
			// intervals hold the half-open connection -- and its slot in the
			// listener's backlog -- open indefinitely.
			return B_OK;
		}

		status_t status = _RetransmitSynchronizeAcknowledge();
		if (status == B_OK) {
			// Push the retransmit timer back and charge the attempt to the
			// same budget the timer uses: the timer measures silence since
			// our last send, and this was a send. Without the push-back it
			// fires an instant later and puts a second identical copy on the
			// wire. In a simultaneous open this also charges the first
			// SYN-ACK, which leaves that end one retransmission fewer.
			fRetransmitInitialCount++;
			gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
			T(TimerSet(this, "retransmit", fRetransmitTimeout));
		}
		return status;
	}

	tcp_segment_header segment = _PrepareSendSegment();

	// Is there actually anything to do?
	if (!force && fState == ESTABLISHED
			&& fLastAcknowledgeSent == fReceiveNext
			&& fReceiveQueue.IsContiguous()
			&& !_ShouldSendSegment(segment, 0, 0, 0))
		return B_OK;

	net_buffer* buffer = gBufferModule->create(256);
	if (buffer == NULL)
		return B_NO_MEMORY;

	return _PrepareAndSend(segment, buffer, false);
}


/*!	Sends a RST with segment information related to the connection. */
status_t
TCPEndpoint::_SendReset(bool force)
{
	if (fRoute == NULL || fState == LISTEN)
		return B_ERROR;

	tcp_segment_header segment = _PrepareSendSegment();

	// Is there actually anything to do?
	if (!force && (fState != FINISH_ACKNOWLEDGED || (fFlags & FLAG_CLOSED) == 0))
		return B_OK;

	segment.flags |= TCP_FLAG_RESET;

	net_buffer* buffer = gBufferModule->create(256);
	if (buffer == NULL)
		return B_NO_MEMORY;

	return _PrepareAndSend(segment, buffer, false);
}


/*!	Retransmits the SYN-ACK of a connection still in SYNCHRONIZE_RECEIVED.

	Both the sequence number and the handshake options follow from fSendNext:
	_PrepareAndSend() stamps it as the segment's sequence, and
	_PrepareSendSegment() adds the MSS, SACK-permitted and window-scale options
	only when it sits at the initial send sequence. So rewinding it to the ISS
	is what makes this a retransmission of the original segment rather than a
	new one, and _PrepareAndSend() counts the SYN's sequence number forward
	again, leaving fSendNext at ISS + 1. (From _Retransmit() fSendNext was
	already rewound to SND.UNA, the ISS, before this is called.)

	_SendQueued() cannot do this: it refuses any state below ESTABLISHED, and
	with an empty send queue it would find nothing to send anyway.
*/
status_t
TCPEndpoint::_RetransmitSynchronizeAcknowledge()
{
	if (fRoute == NULL)
		return B_ERROR;

	ASSERT(fState == SYNCHRONIZE_RECEIVED);

	const tcp_sequence sendNext = fSendNext;
	fSendNext = fInitialSendSequence;
	tcp_segment_header segment = _PrepareSendSegment();

	net_buffer* buffer = gBufferModule->create(256);
	if (buffer == NULL) {
		fSendNext = sendNext;
		return B_NO_MEMORY;
	}

	// isRetransmit: this segment must not be timed. An acknowledgement of it
	// may have been provoked by the SYN-ACK that was already sent, which would
	// report a round trip shorter than the path has.
	status_t status = _PrepareAndSend(segment, buffer, true);
	if (status != B_OK) {
		// _PrepareAndSend() advances fSendNext only once the segment is away,
		// so on failure the rewind above is still in place. Put it back rather
		// than leaving the endpoint ready to reuse a consumed sequence number.
		fSendNext = sendNext;
	} else {
		// Karn's rule (RFC 6298 section 3): the acknowledgement that finally
		// arrives may answer either transmission, so the round trip must not
		// be sampled from the original send time either.
		fSendTime = 0;
	}

	return status;
}


/*!	Sends the up to two previously unsent segments RFC 5682 step 2b uses
	as probes after the first acknowledgment following an RTO.

	The normal congestion-window calculation in _SendQueued() charges the
	whole pre-timeout flight against the post-timeout window, which would
	leave no space for these probes. RFC 5682 explicitly allows them in this
	exact situation, so the congestion window is inflated only for the duration
	of the call and only by the probe length. The persistent congestion-control
	state is not changed.
*/
status_t
TCPEndpoint::_SendFRTONewData()
{
	if (fRoute == NULL || fState < ESTABLISHED)
		return B_ERROR;

	tcp_segment_header segment = _PrepareSendSegment();
	uint32 segmentMaxSize = fSendMaxSegmentSize
		- tcp_options_length(segment);
	uint32 flightSize = (fSendMax - fSendUnacknowledged).Number();
	uint32 receiverWindow = 0;
	if (fSendWindow > flightSize)
		receiverWindow = fSendWindow - flightSize;

	uint32 length = min_c(fSendQueue.Available(fSendMax),
		min_c(receiverWindow, 2 * segmentMaxSize));
	if (length == 0)
		return B_OK;

	uint32 congestionWindow = fCongestionWindow;
	fSendNext = fSendMax;
	fCongestionWindow = flightSize + length;
	status_t status = _SendQueued(true);
	fCongestionWindow = congestionWindow;
	return status;
}


/*!	Sends one or more TCP segments with the data waiting in the queue. */
/*!	Arms the retransmit timer unless some timer is already running that
	will eventually drive _SendQueued() again. Needed when a segment could not
	be sent at all: the data is then not counted as sent, nothing is in flight
	for it, and no retransmit timer may be running. Without a timer the send
	would never be retried and the connection would stall for good, see
	issue #1140.
*/
void
TCPEndpoint::_EnsureSendIsRetried()
{
	if (!gStackModule->is_timer_active(&fRetransmitTimer)
		&& !gStackModule->is_timer_active(&fPersistTimer)) {
		gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
		T(TimerSet(this, "retransmit", fRetransmitTimeout));
	}
}


status_t
TCPEndpoint::_SendQueued(bool force)
{
	if (fRoute == NULL || fState < ESTABLISHED)
		return B_ERROR;

	tcp_segment_header segment = _PrepareSendSegment();

	uint32 sendWindow = fSendWindow;
	if (fCongestionWindow > 0 && fCongestionWindow < sendWindow)
		sendWindow = fCongestionWindow;

	// fSendUnacknowledged
	//  |    fSendNext      fSendMax
	//  |        |              |
	//  v        v              v
	//  -----------------------------------
	//  | effective window           |
	//  -----------------------------------

	// Flight size represents the window of data which is currently in the
	// ether. We should never send data such as the flight size becomes larger
	// than the effective window. Note however that the effective window may be
	// reduced (by congestion for instance), so at some point in time flight
	// size may be larger than the currently calculated window.

	uint32 flightSize = (fSendMax - fSendUnacknowledged).Number();
	uint32 consumedWindow = (fSendNext - fSendUnacknowledged).Number();

	if (consumedWindow > sendWindow) {
		sendWindow = 0;
	} else
		sendWindow -= consumedWindow;

	uint32 length = min_c(fSendQueue.Available(fSendNext), sendWindow);
	if (!force && length == 0 && !state_needs_finish(fState)) {
		// try to get a window update
		if (sendWindow == 0 && !gStackModule->is_timer_active(&fPersistTimer))
			_StartPersistTimer();

		// Nothing to send.
		return B_OK;
	}

	bool shouldStartRetransmitTimer = fSendNext == fSendUnacknowledged;
	bool retransmit = fSendNext < fSendMax;

	if (fDuplicateAcknowledgeCount != 0) {
		// send at most 1 SMSS of data when under limited transmit, fast transmit/recovery
		length = min_c(length, fSendMaxSegmentSize);
	}

	do {
		uint32 segmentMaxSize = fSendMaxSegmentSize
			- tcp_options_length(segment);
		uint32 segmentLength = min_c(length, segmentMaxSize);

		if ((fSendNext + segmentLength) == fSendQueue.LastSequence()) {
			// The finish (or reset) marks the end of the stream and must be
			// attached even on forced sends: the persist timer fires with
			// force set, and would otherwise never deliver it at all.
			if (state_needs_finish(fState))
				segment.flags |= (fFlags & FLAG_USER_CLOSED) != 0 ? TCP_FLAG_RESET : TCP_FLAG_FINISH;
			if (!force && length > 0)
				segment.flags |= TCP_FLAG_PUSH;
		}

		// Determine if we should really send this segment
		if (!force && !retransmit && !_ShouldSendSegment(segment, segmentLength,
				segmentMaxSize, flightSize)) {
			if (fSendQueue.Available()
				&& !gStackModule->is_timer_active(&fPersistTimer)
				&& !gStackModule->is_timer_active(&fRetransmitTimer))
				_StartPersistTimer();
			break;
		}

		net_buffer *buffer = gBufferModule->create(256);
		if (buffer == NULL) {
			_EnsureSendIsRetried();
			return B_NO_MEMORY;
		}

		status_t status = B_OK;
		if (segmentLength > 0)
			status = fSendQueue.Get(buffer, fSendNext, segmentLength);
		if (status < B_OK) {
			gBufferModule->free(buffer);
			_EnsureSendIsRetried();
			return status;
		}

		sendWindow -= buffer->size;

		status = _PrepareAndSend(segment, buffer, retransmit);
		if (status != B_OK) {
			_EnsureSendIsRetried();
			return status;
		}

		if ((segment.flags & TCP_FLAG_RESET) != 0
			&& (fFlags & FLAG_USER_CLOSED) != 0) {
			// A reset needs no acknowledgement: once it is on the wire the
			// connection is over. Nothing may send the remaining data after
			// it, and the retransmit timer has nothing left to do -- after
			// an abort no state is kept, so the endpoint is released rather
			// than kept for 2MSL, and a reset that is lost is still answered
			// by the no-endpoint path when the peer sends again.
			fState = CLOSED;
			T(State(this));
			_CancelConnectionTimers();
			fFlags |= FLAG_DELETE_ON_CLOSE;
			return B_OK;
		}

		if (shouldStartRetransmitTimer) {
			TRACE("starting initial retransmit timer of: %" B_PRIdBIGTIME,
				fRetransmitTimeout);
			gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
			T(TimerSet(this, "retransmit", fRetransmitTimeout));
			shouldStartRetransmitTimer = false;
		}

		length -= segmentLength;
		segment.flags &= ~(TCP_FLAG_SYNCHRONIZE | TCP_FLAG_RESET
			| TCP_FLAG_FINISH | TCP_FLAG_CONGESTION_WINDOW_REDUCED);

		if (retransmit)
			break;

	} while (length > 0);

	return B_OK;
}


int
TCPEndpoint::_MaxSegmentSize(const sockaddr* address) const
{
	return next->module->get_mtu(next, address) - sizeof(tcp_header);
}


status_t
TCPEndpoint::_PrepareSendPath(const sockaddr* peer)
{
	if (fRoute == NULL) {
		fRoute = gDatalinkModule->get_route(Domain(), peer);
		if (fRoute == NULL)
			return ENETUNREACH;

		if ((fRoute->flags & RTF_LOCAL) != 0)
			fFlags |= FLAG_LOCAL;
	}

	// make sure connection does not already exist
	net_interface_address* sourceAddress
		= gDatalinkModule->select_source_address(fRoute, peer);
	const sockaddr* source = sourceAddress != NULL
		? sourceAddress->local : fRoute->interface_address->local;
	status_t status = fManager->SetConnection(this, *LocalAddress(), peer,
		source);
	if (sourceAddress != NULL)
		gDatalinkModule->put_interface_address(sourceAddress);
	if (status < B_OK)
		return status;

	fInitialSendSequence = system_time() >> 4;
	fSendNext = fInitialSendSequence;
	fSendUnacknowledged = fInitialSendSequence;
	fSendMax = fInitialSendSequence;
	fSendUrgentOffset = fInitialSendSequence;
	fRecover = fInitialSendSequence.Number();
	fEcnReactionSequence = fInitialSendSequence;

	// we are counting the SYN here
	fSendQueue.SetInitialSequence(fSendNext + 1);

	fReceiveMaxSegmentSize = _MaxSegmentSize(peer);

	int yes = 1;
	next->module->setsockopt(next, IPPROTO_IP, IP_DONTFRAG, &yes, sizeof(yes));

	// Compute the window shift we advertise to our peer - if it doesn't support
	// this option, this will be reset to 0 (when its SYN is received)
	fReceiveWindowShift = 0;
	while (fReceiveWindowShift < TCP_MAX_WINDOW_SHIFT
			&& (0xffffUL << fReceiveWindowShift) < socket->receive.buffer_size) {
		fReceiveWindowShift++;
	}

	// Increase to a default of 8 (window minimum 256 bytes, maximum 15 MB.)
	if (fReceiveWindowShift < 8 && !IsLocal())
		fReceiveWindowShift = 8;

	return B_OK;
}


void
TCPEndpoint::_Acknowledged(tcp_segment_header& segment,
	bool updateCongestionWindow, bool sendQueued)
{
	TRACE("_Acknowledged(): ack %" B_PRIu32 "; uack %" B_PRIu32 "; next %"
		B_PRIu32 "; max %" B_PRIu32, segment.acknowledge,
		fSendUnacknowledged.Number(), fSendNext.Number(), fSendMax.Number());

	ASSERT(fSendUnacknowledged <= segment.acknowledge);

	if (fSendUnacknowledged < segment.acknowledge) {
		const uint32 previousFlightSize
			= (fSendMax - fSendUnacknowledged).Number();
		fSendQueue.RemoveUntil(segment.acknowledge);

		uint32 bytesAcknowledged = segment.acknowledge - fSendUnacknowledged.Number();
		fPreviousHighestAcknowledge = fSendUnacknowledged;
		fSendUnacknowledged = segment.acknowledge;
		uint32 flightSize = (fSendMax - fSendUnacknowledged).Number();
		int32 expectedSamples = flightSize / (fSendMaxSegmentSize << 1);

		if (fPreviousHighestAcknowledge > fSendUnacknowledged) {
			// need to update the recover variable upon a sequence wraparound
			fRecover = segment.acknowledge - 1;
		}

		if ((fFlags & FLAG_RTO_RECOVERY) != 0
			&& fSendUnacknowledged > tcp_sequence(fRecover)) {
			// The acknowledgment covers the recovery point, so this RTO
			// recovery is complete. The explicit flag avoids using the stale
			// modular sequence comparison as a recovery test on long-lived
			// connections.
			fFlags &= ~FLAG_RTO_RECOVERY;
		}

		// the acknowledgment of the SYN/ACK MUST NOT increase the size of the congestion window
		if (fSendUnacknowledged != fInitialSendSequence) {
			if (updateCongestionWindow) {
				if (fCongestionWindow < fSlowStartThreshold)
					fCongestionWindow += min_c(bytesAcknowledged, fSendMaxSegmentSize);
				else {
					uint32 increment = fSendMaxSegmentSize * fSendMaxSegmentSize;

					if (increment < fCongestionWindow)
						increment = 1;
					else
						increment /= fCongestionWindow;

					fCongestionWindow += increment;
				}
			}

			fSendMaxSegments = UINT32_MAX;
		}

		if ((fFlags & FLAG_RECOVERY) != 0) {
			fSendNext = fSendUnacknowledged;
			_SendQueued();
			fCongestionWindow -= bytesAcknowledged;

			if (bytesAcknowledged > fSendMaxSegmentSize)
				fCongestionWindow += fSendMaxSegmentSize;

			fSendNext = fSendMax;
		} else
			fDuplicateAcknowledgeCount = 0;

		if (fSendNext < fSendUnacknowledged)
			fSendNext = fSendUnacknowledged;

		if (fFlags & FLAG_OPTION_TIMESTAMP) {
			_UpdateRoundTripTime(tcp_diff_timestamp(segment.timestamp_reply),
				expectedSamples > 0 ? expectedSamples : 1);
		} else if (fSendTime != 0 && fRoundTripStartSequence < segment.acknowledge) {
			_UpdateRoundTripTime(tcp_diff_timestamp(fSendTime), 1);
			fSendTime = 0;
		}

		if (fSendUnacknowledged == fSendMax) {
			TRACE("all acknowledged, cancelling retransmission timer.");
			gStackModule->cancel_timer(&fRetransmitTimer);
			T(TimerSet(this, "retransmit", -1));
			fFRTOState = FRTO_NONE;
		} else {
			TRACE("data acknowledged, resetting retransmission timer to: %"
				B_PRIdBIGTIME, fRetransmitTimeout);
			gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
			T(TimerSet(this, "retransmit", fRetransmitTimeout));
		}

		_UpdateSendBuffer(previousFlightSize);

		if (is_writable(fState)) {
			// notify threads waiting on the socket to become writable again
			fSendCondition.NotifyAll();
			gSocketModule->notify(socket, B_SELECT_WRITE, fSendQueue.Free());
		}
	}

	// if there is data left to be sent, send it now. Also send when a finish
	// is still pending: the FIN consumes the sequence number right behind the
	// queued data, so until it went out fSendMax cannot have advanced beyond
	// the end of the queue. Without this, losing the close-time send while a
	// retransmit timer was still running for data strands the connection: the
	// final data acknowledgement cancels that timer, and nothing ever sends
	// the FIN again.
	if (sendQueued && (fSendQueue.Used() > 0
			|| (state_needs_finish(fState)
				&& fSendMax <= fSendQueue.LastSequence())))
		_SendQueued();
}


/*!	Retransmits what the current state owes the peer, and re-arms the timer.

	Returns whether the caller has inherited a socket reference that it must
	release once fLock is dropped: a half-open connection that has run out of
	SYN-ACK retransmissions is given up on here, and the teardown that follows
	cannot be allowed to delete the endpoint from inside its own timer handler.
	See the give-up arm below and _RetransmitTimer().
*/
bool
TCPEndpoint::_Retransmit()
{
	TRACE("Retransmit()");

	bool firstSynAfterPolicy = false;

	if ((fFlags & FLAG_POLICY_PENDING) != 0) {
		if (fState != SYNCHRONIZE_SENT) {
			// a simultaneous open got here first: nothing to hold back
			fFlags &= ~FLAG_POLICY_PENDING;
		} else {
			switch (_CheckPolicy()) {
				case NET_POLICY_PENDING:
					// soon at first (most answers come at once), then less
					fPolicyRecheck = min_c(fPolicyRecheck * 2,
						TCP_POLICY_RECHECK_TIMEOUT);
					gStackModule->set_timer(&fRetransmitTimer, fPolicyRecheck);
					return false;

				case NET_POLICY_DENY:
					fFlags &= ~FLAG_POLICY_PENDING;
					// Refused: reported as a reset in this state would be,
					// holding the reference the give-up arm below explains.
					if (!gSocketModule->acquire_socket(socket))
						return false;
					_HandleReset(ECONNREFUSED);
					return true;

				default:
					// Allowed: the SYN goes out now, as a first one.
					fFlags &= ~FLAG_POLICY_PENDING;
					fRetransmitInitialCount = 0;
					firstSynAfterPolicy = true;
					break;
			}
		}
	}

	if (fState < ESTABLISHED && fRetransmitInitialCount < 4) {
		fRetransmitTimeout = TCP_SYN_RETRANSMIT_TIMEOUT;
		fCongestionWindow = fSendMaxSegmentSize;
	} else {
		// RFC 5682 step 1: do not start the detection algorithm when an
		// earlier RTO recovery is still underway. In terms of the NewReno
		// recover variable, that recovery lasts while recover is larger
		// than or equal to SND.UNA. A timeout while F-RTO itself is still
		// monitoring restarts the algorithm instead, as the RFC requires.
		bool alreadyInRTORecovery = fFRTOState == FRTO_NONE
			&& (fFlags & FLAG_RTO_RECOVERY) != 0;

		if ((fFlags & FLAG_RECOVERY) == 0 && fState >= ESTABLISHED
			&& !alreadyInRTORecovery) {
			// Monitor the acknowledgments that follow this retransmission.
			// The pre-timeout pipe state is kept for the spurious case,
			// but only when not already monitoring, or a restart would
			// overwrite it with the reduced values.
			if (fFRTOState == FRTO_NONE) {
				uint32 flightSize
					= (fSendMax - fSendUnacknowledged).Number();
				fFRTOPipePrevious = max_c(flightSize, fSlowStartThreshold);
				fFRTOEcnReactionPrevious = fEcnReactionSequence;
				fFRTOEcnCwrPrevious = (fFlags & FLAG_ECN_CWR) != 0;
			}
			fFRTOState = FRTO_FIRST_ACK;
		} else
			fFRTOState = FRTO_NONE;

		_ResetSlowStart();
		fEcnReactionSequence = fSendMax;
		fFlags |= FLAG_ECN_CWR;
			// as in fast retransmit: the timeout backoff answers whatever
			// congestion the peer is echoing, so it is owed the CWR that
			// ends the echo (RFC 3168 6.1.2)
		fDuplicateAcknowledgeCount = 0;
		// Do exponential back off of the retransmit timeout
		fRetransmitTimeout *= 2;
		if (fRetransmitTimeout > TCP_MAX_RETRANSMIT_TIMEOUT)
			fRetransmitTimeout = TCP_MAX_RETRANSMIT_TIMEOUT;
	}

	if ((fFlags & FLAG_USER_CLOSED) != 0 && state_needs_finish(fState)) {
		// A reset is pending. Do not send it again attached to
		// retransmitted data: if the peer already has that data and only
		// its acknowledgement was lost, the segment is outside its
		// receive window and the reset is ignored -- and with the state
		// then CLOSED, nothing is ever sent again. Send it fresh at the
		// end of the stream instead, the way Close() with a zero linger
		// time does, and end the endpoint right away: after an abort no
		// state is kept, so if this reset is lost, later segments are
		// still answered with one by the no-endpoint path.
		fSendNext = fSendMax;
		if (_SendReset(true) != B_OK) {
			gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
			return false;
		}

		fState = CLOSED;
		T(State(this));
		_CancelConnectionTimers();
		fFlags |= FLAG_DELETE_ON_CLOSE;

		if ((fFlags & FLAG_CLOSED) != 0) {
			// Free() already ran: it keeps the endpoint in the table
			// for 2MSL through this reference, where further segments
			// find a CLOSED endpoint that answers nothing. Hand the
			// reference back now instead. The release can delete the
			// endpoint, so take a reference for the timer hook first,
			// as in the give-up arm above.
			if (!gSocketModule->acquire_socket(socket))
				return false;
			fFlags &= ~FLAG_CLOSED;
			gSocketModule->release_socket(socket);
			return true;
		}
		return false;
	}

	fSendNext = fSendUnacknowledged;
	if (fState == SYNCHRONIZE_SENT) {
		if (!firstSynAfterPolicy)
			fFlags &= ~FLAG_ECN_ENABLED;
			// the only first transmission that passes through this path is
			// one a pending connection policy held back; it must keep
			// offering ECN. Everything else here is a retransmission: the
			// first SYN stayed unanswered, possibly because a middlebox
			// cannot cope with the ECN-setup flags -- the retry goes out
			// without
		if (_SendAcknowledge() == B_OK)
			fRetransmitInitialCount++;
		gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
	} else if (fState == SYNCHRONIZE_RECEIVED) {
		// The SYN-ACK. _SendQueued() below cannot retransmit it: it refuses
		// every state under ESTABLISHED, so sending this state there left the
		// timer firing into a function that declined to do anything.
		//
		// The attempt is counted whether or not it got out, unlike the
		// SYNCHRONIZE_SENT arm above, so that a send that keeps failing (no
		// route, no memory) still runs out of attempts. A passive child has
		// nobody waiting on it until it is accepted, so nothing else would
		// end it. An active open that got here by a simultaneous open is
		// also bounded by connect()'s timeout if connect() blocks, but not
		// if the socket is non-blocking.
		if (fRetransmitInitialCount >= TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS) {
			// Give up on the half-open connection. ECONNREFUSED is what a
			// reset arriving in this state reports, and this is the same
			// outcome by a slower route: the peer never completed the
			// handshake.
			//
			// For an unaccepted child, _Close() hands the parent's reference
			// back through set_aborted(), and in timer context that is the
			// only reference there is -- a segment reaching the same teardown
			// through SegmentReceived() is holding the one its endpoint
			// lookup took, which is why that path can abort an unaccepted
			// child inline and this one cannot. Taking a reference first
			// moves the delete out of the teardown, and _RetransmitTimer()
			// then releases it with fLock dropped, the way _TimeWaitTimer()
			// does. An active open has no parent, and the reference taken
			// here is simply dropped again.
			//
			// acquire_socket() checks for a zero count and then acquires, in
			// two steps, and fLock does not stop the listener's thread from
			// dropping the parent's reference in between (backlog trim,
			// listener going away). That window is not closed here;
			// EndpointManager::FindConnection() acquires the same way.
			if (!gSocketModule->acquire_socket(socket)) {
				// Already on its way out; there is nothing left to give up on.
				return false;
			}

			_HandleReset(ECONNREFUSED);
			return true;
		}

		fRetransmitInitialCount++;
		_RetransmitSynchronizeAcknowledge();
		gStackModule->set_timer(&fRetransmitTimer, fRetransmitTimeout);
	} else
		_SendQueued();

	if (fFRTOState == FRTO_FIRST_ACK)
		fFRTORetransmitEnd = fSendNext;

	if (fState >= ESTABLISHED)
		fFlags |= FLAG_RTO_RECOVERY;

	// Store the highest sequence number transmitted so far in recover.
	fRecover = fSendMax.Number() - 1;
	if ((fFlags & FLAG_RECOVERY) != 0)
		fFlags &= ~FLAG_RECOVERY;

	return false;
}


void
TCPEndpoint::_UpdateRoundTripTime(int32 roundTripTime, int32 expectedSamples)
{
	if (roundTripTime < 0)
		return;

	if (fSmoothedRoundTripTime <= 0) {
		fSmoothedRoundTripTime = roundTripTime;
		fRoundTripVariation = roundTripTime / 2;
		fRetransmitTimeout = (fSmoothedRoundTripTime + max_c(100, fRoundTripVariation * 4))
				* TCP_TIMESTAMP_FACTOR;
	} else {
		int32 delta = fSmoothedRoundTripTime - roundTripTime;
		if (delta < 0)
			delta = -delta;
		fRoundTripVariation += (delta - fRoundTripVariation) / (expectedSamples * 4);
		fSmoothedRoundTripTime += (roundTripTime - fSmoothedRoundTripTime) / (expectedSamples * 8);
		fRetransmitTimeout = (fSmoothedRoundTripTime + max_c(100, fRoundTripVariation * 4))
			* TCP_TIMESTAMP_FACTOR;
	}

	if (fRetransmitTimeout > TCP_MAX_RETRANSMIT_TIMEOUT)
		fRetransmitTimeout = TCP_MAX_RETRANSMIT_TIMEOUT;

	if (fRetransmitTimeout < TCP_MIN_RETRANSMIT_TIMEOUT)
		fRetransmitTimeout = TCP_MIN_RETRANSMIT_TIMEOUT;

	TRACE("  RTO is now %" B_PRIdBIGTIME " (after rtt %" B_PRId32 "ms)",
		fRetransmitTimeout, roundTripTime);
}


void
TCPEndpoint::_ResetSlowStart()
{
	fSlowStartThreshold = max_c((fSendMax - fSendUnacknowledged).Number() / 2,
		2 * fSendMaxSegmentSize);
	fCongestionWindow = fSendMaxSegmentSize;
}


/*!	What the connection policy says about the connection connect() starts.
*/
int
TCPEndpoint::_CheckPolicy()
{
	if (gPolicyModule == NULL || (fFlags & FLAG_LOCAL) != 0)
		return NET_POLICY_ALLOW;

	return gPolicyModule->check_outbound(socket, fPolicyTeam,
		*LocalAddress(), *PeerAddress(), 0);
}


//	#pragma mark - timer


/*static*/ void
TCPEndpoint::_RetransmitTimer(net_timer* timer, void* _endpoint)
{
	TCPEndpoint* endpoint = (TCPEndpoint*)_endpoint;
	T(TimerTriggered(endpoint, "retransmit"));

	MutexLocker locker(endpoint->fLock);
	if (!locker.IsLocked() || gStackModule->is_timer_active(timer)
		|| (endpoint->fFlags & FLAG_DELETING) != 0)
		return;

	if (!endpoint->_Retransmit())
		return;

	locker.Unlock();
		// Safe without the lock, and only safe this way: the reference
		// _Retransmit() took for us is the last one, so this release deletes
		// the endpoint -- fLock along with it -- and nothing may touch it
		// afterwards. wait_for_timer() in the destructor returns B_BAD_VALUE
		// rather than waiting when it is this timer's own thread asking, and
		// the timer thread does not read the timer back once the hook returns,
		// so the structure going away underneath it is not a problem either.

	gSocketModule->release_socket(endpoint->socket);
}


/*static*/ void
TCPEndpoint::_PersistTimer(net_timer* timer, void* _endpoint)
{
	TCPEndpoint* endpoint = (TCPEndpoint*)_endpoint;
	T(TimerTriggered(endpoint, "persist"));

	MutexLocker locker(endpoint->fLock);
	if (!locker.IsLocked())
		return;

	// the timer might not have been canceled early enough
	if (endpoint->State() == CLOSED
		|| (endpoint->fFlags & FLAG_DELETING) != 0)
		return;

	endpoint->_SendQueued(true);
}


/*static*/ void
TCPEndpoint::_DelayedAcknowledgeTimer(net_timer* timer, void* _endpoint)
{
	TCPEndpoint* endpoint = (TCPEndpoint*)_endpoint;
	T(TimerTriggered(endpoint, "delayed ack"));

	MutexLocker locker(endpoint->fLock);
	if (!locker.IsLocked())
		return;

	// the timer might not have been canceled early enough
	if (endpoint->State() == CLOSED
		|| (endpoint->fFlags & FLAG_DELETING) != 0)
		return;

	endpoint->_SendAcknowledge();
}


/*static*/ void
TCPEndpoint::_TimeWaitTimer(net_timer* timer, void* _endpoint)
{
	TCPEndpoint* endpoint = (TCPEndpoint*)_endpoint;
	T(TimerTriggered(endpoint, "time-wait"));

	MutexLocker locker(endpoint->fLock);
	if (!locker.IsLocked() || (endpoint->fFlags & FLAG_DELETING) != 0)
		return;

	if ((endpoint->fFlags & FLAG_CLOSED) == 0) {
		endpoint->fFlags |= FLAG_DELETE_ON_CLOSE;
		return;
	}

	endpoint->fFlags &= ~FLAG_CLOSED;
	locker.Unlock();

	gSocketModule->release_socket(endpoint->socket);
}


/*static*/ status_t
TCPEndpoint::_WaitForCondition(ConditionVariable& condition,
	MutexLocker& locker, bigtime_t timeout)
{
	ConditionVariableEntry entry;
	condition.Add(&entry);

	locker.Unlock();
	gStackModule->flush_local_delivery();
		// what we wait for may be the answer to what we just sent
	status_t result = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, timeout);
	locker.Lock();

	return result;
}


//	#pragma mark -


void
TCPEndpoint::Dump() const
{
	kprintf("TCP endpoint %p\n", this);
	kprintf("  socket: %p\n", socket);
	kprintf("  state: %s\n", name_for_state(fState));
	kprintf("  flags: 0x%" B_PRIx32 "\n", fFlags);
#if KDEBUG
	kprintf("  lock: { %p, holder: %" B_PRId32 " }\n", &fLock, fLock.holder);
#endif
	kprintf("  accept sem: %" B_PRId32 "\n", fAcceptSemaphore);
	kprintf("  options: 0x%" B_PRIx32 "\n", (uint32)fOptions);
	kprintf("  send\n");
	kprintf("    window shift: %" B_PRIu8 "\n", fSendWindowShift);
	kprintf("    unacknowledged: %" B_PRIu32 "\n",
		fSendUnacknowledged.Number());
	kprintf("    next: %" B_PRIu32 "\n", fSendNext.Number());
	kprintf("    max: %" B_PRIu32 "\n", fSendMax.Number());
	kprintf("    urgent offset: %" B_PRIu32 "\n", fSendUrgentOffset.Number());
	kprintf("    window: %" B_PRIu32 "\n", fSendWindow);
	kprintf("    max window: %" B_PRIu32 "\n", fSendMaxWindow);
	kprintf("    max segment size: %" B_PRIu32 "\n", fSendMaxSegmentSize);
	kprintf("    queue: %" B_PRIuSIZE " / %" B_PRIuSIZE "\n", fSendQueue.Used(),
		fSendQueue.Size());
#if DEBUG_TCP_BUFFER_QUEUE
	fSendQueue.Dump();
#endif
	kprintf("    last acknowledge sent: %" B_PRIu32 "\n",
		fLastAcknowledgeSent.Number());
	kprintf("    initial sequence: %" B_PRIu32 "\n",
		fInitialSendSequence.Number());
	kprintf("  receive\n");
	kprintf("    window shift: %" B_PRIu8 "\n", fReceiveWindowShift);
	kprintf("    next: %" B_PRIu32 "\n", fReceiveNext.Number());
	kprintf("    max advertised: %" B_PRIu32 "\n",
		fReceiveMaxAdvertised.Number());
	kprintf("    window: %" B_PRIu32 "\n", fReceiveWindow);
	kprintf("    max segment size: %" B_PRIu32 "\n", fReceiveMaxSegmentSize);
	kprintf("    queue: %" B_PRIuSIZE " / %" B_PRIuSIZE "\n",
		fReceiveQueue.Available(), fReceiveQueue.Size());
#if DEBUG_TCP_BUFFER_QUEUE
	fReceiveQueue.Dump();
#endif
	kprintf("    initial sequence: %" B_PRIu32 "\n",
		fInitialReceiveSequence.Number());
	kprintf("    duplicate acknowledge count: %" B_PRIu32 "\n",
		fDuplicateAcknowledgeCount);
	kprintf("  smoothed round trip time: %" B_PRId32 " (deviation %" B_PRId32 ")\n",
		fSmoothedRoundTripTime, fRoundTripVariation);
	kprintf("  retransmit timeout: %" B_PRId64 "\n", fRetransmitTimeout);
	kprintf("  congestion window: %" B_PRIu32 "\n", fCongestionWindow);
	kprintf("  slow start threshold: %" B_PRIu32 "\n", fSlowStartThreshold);
}

