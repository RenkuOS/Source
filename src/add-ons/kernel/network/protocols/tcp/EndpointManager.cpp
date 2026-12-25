/*
 * Copyright 2006-2009, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Hugo Santos, hugosantos@gmail.com
 */


#include "EndpointManager.h"

#include <netinet/tcp.h>
#include <new>
#include <unistd.h>

#include <KernelExport.h>

#include <NetUtilities.h>
#include <tracing.h>

#include "TCPEndpoint.h"


//#define TRACE_ENDPOINT_MANAGER
#ifdef TRACE_ENDPOINT_MANAGER
#	define TRACE(x) dprintf x
#else
#	define TRACE(x)
#endif

#if TCP_TRACING
#	define ENDPOINT_TRACING
#endif
#ifdef ENDPOINT_TRACING
namespace EndpointTracing {

class Bind : public AbstractTraceEntry {
public:
	Bind(TCPEndpoint* endpoint, ConstSocketAddress& address, bool ephemeral)
		:
		fEndpoint(endpoint),
		fEphemeral(ephemeral)
	{
		address.AsString(fAddress, sizeof(fAddress), true);
		Initialized();
	}

	Bind(TCPEndpoint* endpoint, SocketAddress& address, bool ephemeral)
		:
		fEndpoint(endpoint),
		fEphemeral(ephemeral)
	{
		address.AsString(fAddress, sizeof(fAddress), true);
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:e:%p bind%s address %s", fEndpoint,
			fEphemeral ? " ephemeral" : "", fAddress);
	}

protected:
	TCPEndpoint*	fEndpoint;
	char			fAddress[32];
	bool			fEphemeral;
};

class Connect : public AbstractTraceEntry {
public:
	Connect(TCPEndpoint* endpoint)
		:
		fEndpoint(endpoint)
	{
		endpoint->LocalAddress().AsString(fLocal, sizeof(fLocal), true);
		endpoint->PeerAddress().AsString(fPeer, sizeof(fPeer), true);
		Initialized();
	}

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:e:%p connect local %s, peer %s", fEndpoint, fLocal,
			fPeer);
	}

protected:
	TCPEndpoint*	fEndpoint;
	char			fLocal[32];
	char			fPeer[32];
};

class Unbind : public AbstractTraceEntry {
public:
	Unbind(TCPEndpoint* endpoint)
		:
		fEndpoint(endpoint)
	{
		//fStackTrace = capture_tracing_stack_trace(10, 0, false);

		endpoint->LocalAddress().AsString(fLocal, sizeof(fLocal), true);
		endpoint->PeerAddress().AsString(fPeer, sizeof(fPeer), true);
		Initialized();
	}

#if 0
	virtual void DumpStackTrace(TraceOutput& out)
	{
		out.PrintStackTrace(fStackTrace);
	}
#endif

	virtual void AddDump(TraceOutput& out)
	{
		out.Print("tcp:e:%p unbind, local %s, peer %s", fEndpoint, fLocal,
			fPeer);
	}

protected:
	TCPEndpoint*	fEndpoint;
	//tracing_stack_trace* fStackTrace;
	char			fLocal[32];
	char			fPeer[32];
};

}	// namespace EndpointTracing

#	define T(x)	new(std::nothrow) EndpointTracing::x
#else
#	define T(x)
#endif	// ENDPOINT_TRACING


static const uint16 kLastReservedPort = 1023;
static const uint16 kFirstEphemeralPort = 40000;
static const uint32 kMaxSyncacheEntries = 1 << 15;
static const bigtime_t kSyncacheScanInterval = 1000000;
static const bigtime_t kSyncacheLifetime = 35000000;
static const bigtime_t kTimeWaitScanInterval = 1000000;


static inline bigtime_t
syncache_retransmit_interval(uint32 retransmitCount)
{
	if (retransmitCount <= 4)
		return TCP_SYN_RETRANSMIT_TIMEOUT;

	uint32 shift = min_c(retransmitCount - 4, 6);
	return min_c(TCP_SYN_RETRANSMIT_TIMEOUT << shift,
		TCP_MAX_RETRANSMIT_TIMEOUT);
}


ConnectionHashDefinition::ConnectionHashDefinition(EndpointManager* manager)
	:
	fManager(manager)
{
}


size_t
ConnectionHashDefinition::HashKey(const KeyType& key) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		key.first).HashPair(key.second);
}


size_t
ConnectionHashDefinition::Hash(TCPEndpoint* endpoint) const
{
	return endpoint->LocalAddress().HashPair(*endpoint->PeerAddress());
}


bool
ConnectionHashDefinition::Compare(const KeyType& key,
	TCPEndpoint* endpoint) const
{
	return endpoint->LocalAddress().EqualTo(key.first, true)
		&& endpoint->PeerAddress().EqualTo(key.second, true);
}


TCPEndpoint*&
ConnectionHashDefinition::GetLink(TCPEndpoint* endpoint) const
{
	return endpoint->fConnectionHashLink;
}


//	#pragma mark -


SyncacheHashDefinition::SyncacheHashDefinition(EndpointManager* manager)
	:
	fManager(manager)
{
}


size_t
SyncacheHashDefinition::HashKey(const KeyType& key) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		key.first).HashPair(key.second);
}


size_t
SyncacheHashDefinition::Hash(SyncacheEntry* entry) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		entry->LocalAddress()).HashPair(entry->PeerAddress());
}


bool
SyncacheHashDefinition::Compare(const KeyType& key,
	SyncacheEntry* entry) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		entry->LocalAddress()).EqualTo(key.first, true)
		&& ConstSocketAddress(fManager->AddressModule(),
			entry->PeerAddress()).EqualTo(key.second, true);
}


SyncacheEntry*&
SyncacheHashDefinition::GetLink(SyncacheEntry* entry) const
{
	return entry->fHashLink;
}


//	#pragma mark -


TimeWaitHashDefinition::TimeWaitHashDefinition(EndpointManager* manager)
	:
	fManager(manager)
{
}


size_t
TimeWaitHashDefinition::HashKey(const KeyType& key) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		key.first).HashPair(key.second);
}


size_t
TimeWaitHashDefinition::Hash(TimeWaitEntry* entry) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		entry->LocalAddress()).HashPair(entry->PeerAddress());
}


bool
TimeWaitHashDefinition::Compare(const KeyType& key,
	TimeWaitEntry* entry) const
{
	return ConstSocketAddress(fManager->AddressModule(),
		entry->LocalAddress()).EqualTo(key.first, true)
		&& ConstSocketAddress(fManager->AddressModule(),
			entry->PeerAddress()).EqualTo(key.second, true);
}


TimeWaitEntry*&
TimeWaitHashDefinition::GetLink(TimeWaitEntry* entry) const
{
	return entry->fTupleHashLink;
}


//	#pragma mark -


size_t
TimeWaitPortHashDefinition::HashKey(uint16 port) const
{
	return port;
}


size_t
TimeWaitPortHashDefinition::Hash(TimeWaitEntry* entry) const
{
	return entry->fLocal.in.sin_port;
}


bool
TimeWaitPortHashDefinition::Compare(uint16 port, TimeWaitEntry* entry) const
{
	return entry->fLocal.in.sin_port == port;
}


bool
TimeWaitPortHashDefinition::CompareValues(TimeWaitEntry* first,
	TimeWaitEntry* second) const
{
	return first->fLocal.in.sin_port == second->fLocal.in.sin_port;
}


TimeWaitEntry*&
TimeWaitPortHashDefinition::GetLink(TimeWaitEntry* entry) const
{
	return entry->fPortHashLink;
}


//	#pragma mark -


size_t
EndpointHashDefinition::HashKey(uint16 port) const
{
	return port;
}


size_t
EndpointHashDefinition::Hash(TCPEndpoint* endpoint) const
{
	return endpoint->LocalAddress().Port();
}


bool
EndpointHashDefinition::Compare(uint16 port, TCPEndpoint* endpoint) const
{
	return endpoint->LocalAddress().Port() == port;
}


bool
EndpointHashDefinition::CompareValues(TCPEndpoint* first,
	TCPEndpoint* second) const
{
	return first->LocalAddress().Port() == second->LocalAddress().Port();
}


TCPEndpoint*&
EndpointHashDefinition::GetLink(TCPEndpoint* endpoint) const
{
	return endpoint->fEndpointHashLink;
}


//	#pragma mark -


EndpointManager::EndpointManager(net_domain* domain)
	:
	fDomain(domain),
	fConnectionHash(this),
	fSyncacheHash(this),
	fTimeWaitHash(this),
	fSyncacheCount(0),
	fTimeWaitCount(0),
	fLastPort(kFirstEphemeralPort)
{
	rw_lock_init(&fLock, "TCP endpoint manager");
	gStackModule->init_timer(&fSyncacheTimer, EndpointManager::_SyncacheTimer,
		this);
	gStackModule->init_timer(&fTimeWaitTimer, EndpointManager::_TimeWaitTimer,
		this);
}


EndpointManager::~EndpointManager()
{
	gStackModule->cancel_timer(&fSyncacheTimer);
	gStackModule->wait_for_timer(&fSyncacheTimer);
	gStackModule->cancel_timer(&fTimeWaitTimer);
	gStackModule->wait_for_timer(&fTimeWaitTimer);

	TimeWaitEntry* timeWaitEntry = fTimeWaitHash.Clear(true);
	while (timeWaitEntry != NULL) {
		TimeWaitEntry* next = timeWaitEntry->fTupleHashLink;
		delete timeWaitEntry;
		timeWaitEntry = next;
	}

	SyncacheEntry* entry = fSyncacheHash.Clear(true);
	while (entry != NULL) {
		SyncacheEntry* next = entry->fHashLink;
		delete entry;
		entry = next;
	}

	rw_lock_destroy(&fLock);
}


status_t
EndpointManager::Init()
{
	status_t status = fConnectionHash.Init();
	if (status == B_OK)
		status = fEndpointHash.Init();
	if (status == B_OK)
		status = fSyncacheHash.Init();
	if (status == B_OK)
		status = fTimeWaitHash.Init();
	if (status == B_OK)
		status = fTimeWaitPortHash.Init();

	return status;
}


//	#pragma mark - connections


/*!	Returns the endpoint matching the connection.
	You must hold the manager's lock when calling this method (either read or
	write).
*/
TCPEndpoint*
EndpointManager::_LookupConnection(const sockaddr* local, const sockaddr* peer)
{
	return fConnectionHash.Lookup(std::make_pair(local, peer));
}


status_t
EndpointManager::SetConnection(TCPEndpoint* endpoint, const sockaddr* _local,
	const sockaddr* peer, const sockaddr* interfaceLocal)
{
	TRACE(("EndpointManager::SetConnection(%p)\n", endpoint));

	WriteLocker _(fLock);

	SocketAddressStorage local(AddressModule());
	local.SetTo(_local);

	if (local.IsEmpty(false)) {
		uint16 port = local.Port();
		local.SetTo(interfaceLocal);
		local.SetPort(port);
	}

	// We want to create a connection for (local, peer), so check to make sure
	// that this pair is not already in use by an existing connection or a
	// compressed TIME_WAIT entry. An expired entry may have been waiting for
	// the once-a-second scan; reclaim it here rather than needlessly refusing
	// the connection.
	if (_LookupConnection(*local, peer) != NULL)
		return EADDRINUSE;
	if (TimeWaitEntry* timeWait = _LookupTimeWait(*local, peer)) {
		if (system_time() < timeWait->fExpires)
			return EADDRINUSE;
		_RemoveTimeWaitEntry(timeWait);
	}

	endpoint->LocalAddress().SetTo(*local);
	endpoint->PeerAddress().SetTo(peer);
	T(Connect(endpoint));

	// BOpenHashTable doesn't support inserting duplicate objects. Since
	// BOpenHashTable is a chained hash table where the items are required to
	// be intrusive linked list nodes, inserting the same object twice will
	// create a cycle in the linked list, which is not handled currently.
	//
	// We need to makes sure to remove any existing copy of this endpoint
	// object from the table in order to handle calling connect() on a closed
	// socket to connect to a different remote (address, port) than it was
	// originally used for.
	//
	// We use RemoveUnchecked here because we don't want the hash table to
	// resize itself after this removal when we are planning to just add
	// another.
	fConnectionHash.RemoveUnchecked(endpoint);

	fConnectionHash.Insert(endpoint);
	return B_OK;
}


status_t
EndpointManager::SetPassive(TCPEndpoint* endpoint)
{
	WriteLocker _(fLock);

	if (!endpoint->IsBound()) {
		// if the socket is unbound first bind it to ephemeral
		SocketAddressStorage local(AddressModule());
		local.SetToEmpty();

		status_t status = _BindToEphemeral(endpoint, *local);
		if (status < B_OK)
			return status;
	}

	SocketAddressStorage passive(AddressModule());
	passive.SetToEmpty();

	if (_LookupConnection(*endpoint->LocalAddress(), *passive))
		return EADDRINUSE;

	endpoint->PeerAddress().SetTo(*passive);
	fConnectionHash.Insert(endpoint);
	return B_OK;
}


TCPEndpoint*
EndpointManager::FindExactConnection(sockaddr* local, sockaddr* peer)
{
	ReadLocker _(fLock);

	TCPEndpoint* endpoint = _LookupConnection(local, peer);
	if (endpoint != NULL
		&& gSocketModule->acquire_socket(endpoint->socket)) {
		return endpoint;
	}

	return NULL;
}


TCPEndpoint*
EndpointManager::FindConnection(sockaddr* local, sockaddr* peer)
{
	ReadLocker _(fLock);

	TCPEndpoint *endpoint = _LookupConnection(local, peer);
	if (endpoint != NULL) {
		TRACE(("TCP: Received packet corresponds to explicit endpoint %p\n",
			endpoint));
		if (gSocketModule->acquire_socket(endpoint->socket))
			return endpoint;
	}

	// no explicit endpoint exists, check for wildcard endpoints

	SocketAddressStorage wildcard(AddressModule());
	wildcard.SetToEmpty();

	endpoint = _LookupConnection(local, *wildcard);
	if (endpoint != NULL) {
		TRACE(("TCP: Received packet corresponds to wildcard endpoint %p\n",
			endpoint));
		if (gSocketModule->acquire_socket(endpoint->socket))
			return endpoint;
	}

	SocketAddressStorage localWildcard(AddressModule());
	localWildcard.SetToEmpty();
	localWildcard.SetPort(AddressModule()->get_port(local));

	endpoint = _LookupConnection(*localWildcard, *wildcard);
	if (endpoint != NULL) {
		TRACE(("TCP: Received packet corresponds to local wildcard endpoint "
			"%p\n", endpoint));
		if (gSocketModule->acquire_socket(endpoint->socket))
			return endpoint;
	}

	// no matching endpoint exists
	TRACE(("TCP: no matching endpoint!\n"));

	return NULL;
}


//	#pragma mark - SYN cache


/*!	Returns the SYN-cache entry matching the connection.
	You must hold the manager's lock when calling this method (either read or
	write).
*/
SyncacheEntry*
EndpointManager::_LookupSyncache(const sockaddr* local, const sockaddr* peer)
{
	return fSyncacheHash.Lookup(std::make_pair(local, peer));
}


/*!	Removes and deletes \a entry. You must hold the manager's write lock. */
void
EndpointManager::_RemoveSyncacheEntry(SyncacheEntry* entry, bool whileIterating)
{
	// Remove() may resize the table, which invalidates iterators. Callers
	// walking the hash must go through RemoveUnchecked() instead; all other
	// removals shrink the table again after a flood.
	const bool removed = whileIterating
		? fSyncacheHash.RemoveUnchecked(entry)
		: fSyncacheHash.Remove(entry);
	if (!removed)
		panic("SYN-cache entry %p not in hash!", entry);

	if (entry->fListener->fSyncacheCount > 0)
		entry->fListener->fSyncacheCount--;
	fSyncacheCount--;
	delete entry;
}


/*!	Stores the negotiated parameters of a SYN in a compressed entry. SYN
	retransmissions may deliberately drop the ECN-setup flags, so this is used
	both for the first SYN and to refresh a matching retransmission. ECN uses
	header flags rather than a TCP option and is therefore independent of
	TCP_NOOPT.
*/
static void
syncache_update_request(SyncacheEntry& entry, tcp_segment_header& segment,
	bool optionsEnabled)
{
	entry.fPeerTimestamp = segment.timestamp_value;
	entry.fPeerMaxSegmentSize = segment.max_segment_size;
	entry.fAdvertisedWindow = segment.advertised_window;
	entry.fPeerWindowShift = segment.window_shift;

	entry.fFlags &= (uint8)~(SYNCACHE_OPTION_WINDOW_SCALE
		| SYNCACHE_OPTION_TIMESTAMP | SYNCACHE_OPTION_SACK_PERMITTED
		| SYNCACHE_OPTION_ECN | SYNCACHE_OPTIONS_ENABLED);

	if (optionsEnabled) {
		entry.fFlags |= SYNCACHE_OPTIONS_ENABLED;
		if ((segment.options & TCP_HAS_WINDOW_SCALE) != 0)
			entry.fFlags |= SYNCACHE_OPTION_WINDOW_SCALE;
		if ((segment.options & TCP_HAS_TIMESTAMPS) != 0)
			entry.fFlags |= SYNCACHE_OPTION_TIMESTAMP;
		if ((segment.options & TCP_SACK_PERMITTED) != 0)
			entry.fFlags |= SYNCACHE_OPTION_SACK_PERMITTED;
	}

	if ((segment.flags & (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
			| TCP_FLAG_CONGESTION_WINDOW_REDUCED))
			== (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
				| TCP_FLAG_CONGESTION_WINDOW_REDUCED)) {
		entry.fFlags |= SYNCACHE_OPTION_ECN;
	}
}


/*!	Inserts a compressed half-open connection and copies it into \a inserted
	for the stateless SYN-ACK the caller sends after dropping the manager lock.

	If another input thread won the race to insert the same tuple, \a duplicate
	is set when that entry describes the same SYN and the answer may be
	retransmitted. The entry itself always stays owned by the table.
*/
status_t
EndpointManager::InsertSyncache(TCPEndpoint* listener,
	tcp_segment_header& segment, net_buffer* buffer,
	uint32 receiveMaxSegmentSize, uint8 receiveWindowShift,
	uint32 receiveBufferSize, bool optionsEnabled, SyncacheEntry& inserted,
	bool& duplicate)
{
	duplicate = false;

	SyncacheEntry* entry = new(std::nothrow) SyncacheEntry;
	if (entry == NULL)
		return B_NO_MEMORY;

	memset(entry, 0, sizeof(SyncacheEntry));
	AddressModule()->set_to(&entry->fLocal.address, buffer->destination);
	AddressModule()->set_to(&entry->fPeer.address, buffer->source);
	entry->fListener = listener;
	entry->fInitialReceiveSequence = segment.sequence;
	entry->fInitialSendSequence = system_time() >> 4;
	entry->fReceiveMaxSegmentSize = receiveMaxSegmentSize;
	entry->fReceiveBufferSize = receiveBufferSize;
	entry->fReceiveWindowShift = receiveWindowShift;
	entry->fCreated = system_time();
	entry->fLastTransmit = entry->fCreated;
	syncache_update_request(*entry, segment, optionsEnabled);

	// Count the children before taking the manager lock. Backlog trimming can
	// free a child while the parent socket lock is held, and that teardown needs
	// the manager lock; holding the manager lock while counting here would invert
	// that order. The listener endpoint lock the caller holds serializes the count
	// with other completions on the same listener, so it cannot grow before
	// insertion.
	const uint32 children
		= (uint32)gSocketModule->count_children(listener->socket);

	WriteLocker locker(fLock);

	SyncacheEntry* existing = _LookupSyncache(buffer->destination,
		buffer->source);
	if (existing != NULL) {
		const bigtime_t now = system_time();
		if (existing->fInitialReceiveSequence == segment.sequence
			&& !existing->fCompleting
			&& existing->fRetransmitCount < TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS
			&& now >= existing->fLastTransmit
				+ syncache_retransmit_interval(existing->fRetransmitCount)) {
			syncache_update_request(*existing, segment, optionsEnabled);
			existing->fRetransmitCount++;
			existing->fLastTransmit = now;
			inserted = *existing;
			duplicate = true;
		}

		locker.Unlock();
		delete entry;
		return B_BUSY;
	}

	if (fSyncacheCount >= kMaxSyncacheEntries) {
		locker.Unlock();
		delete entry;
		return ENOBUFS;
	}

	const uint32 backlogLimit
		= tcp_pending_backlog_limit(listener->fListenBacklog);
	if ((uint32)listener->fSyncacheCount + children >= backlogLimit) {
		locker.Unlock();
		delete entry;
		return ENOBUFS;
	}

	status_t status = fSyncacheHash.Insert(entry);
	if (status != B_OK) {
		locker.Unlock();
		delete entry;
		return status;
	}

	listener->fSyncacheCount++;
	if (fSyncacheCount++ == 0)
		gStackModule->set_timer(&fSyncacheTimer, kSyncacheScanInterval);
	inserted = *entry;
	return B_OK;
}


/*!	Classifies a segment belonging to a compressed half-open connection.
	This is deliberately independent of the endpoint manager's locking and
	hash-table machinery so the RFC 9293 sequence/flag matrix can be tested
	unchanged on the host.
*/
static syncache_segment_result
syncache_classify_segment(const SyncacheEntry& entry,
	const tcp_segment_header& segment)
{
	const tcp_sequence receiveNext = entry.fInitialReceiveSequence + 1;
	const tcp_sequence sequence(segment.sequence);
	const bool validSequence = sequence >= receiveNext
		&& sequence < receiveNext + entry.fReceiveBufferSize;

	if ((segment.flags & TCP_FLAG_RESET) != 0)
		return SYNCACHE_SEGMENT_DROP;

	if (entry.fCompleting)
		return SYNCACHE_SEGMENT_DROP;

	if ((segment.flags & TCP_FLAG_SYNCHRONIZE) != 0
		&& (segment.flags & TCP_FLAG_ACKNOWLEDGE) == 0
		&& tcp_sequence(segment.sequence) == entry.fInitialReceiveSequence) {
		if (entry.fRetransmitCount >= TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS)
			return SYNCACHE_SEGMENT_DROP;
		return SYNCACHE_SEGMENT_RETRANSMIT;
	}

	if ((segment.flags & (TCP_FLAG_SYNCHRONIZE | TCP_FLAG_RESET
			| TCP_FLAG_ACKNOWLEDGE)) == TCP_FLAG_ACKNOWLEDGE
		&& validSequence
		&& tcp_sequence(segment.acknowledge)
			== entry.fInitialSendSequence + 1) {
		return SYNCACHE_SEGMENT_COMPLETE;
	}

	if ((segment.flags & TCP_FLAG_ACKNOWLEDGE) != 0)
		return validSequence ? SYNCACHE_SEGMENT_RESET : SYNCACHE_SEGMENT_DROP;

	return SYNCACHE_SEGMENT_DROP;
}


/*!	Classifies a segment that reached a listener but may belong to a compressed
	half-open connection. State-changing results copy the entry for use after
	the manager lock has been dropped. A completing entry is marked, not removed,
	so that a failure to materialize it does not lose the half-open state;
	FinishSyncacheCompletion() completes either outcome.
*/
syncache_segment_result
EndpointManager::ProcessSyncacheSegment(tcp_segment_header& segment,
	net_buffer* buffer, SyncacheEntry& copy)
{
	// Most listener segments do not belong to the cache, and most cache
	// segments that do not complete, retransmit, or remove an entry are
	// read-only. Avoid serializing those behind writers for the whole domain;
	// state-changing cases are classified again after taking the write lock.
	{
		ReadLocker locker(fLock);
		if (fSyncacheCount == 0)
			return SYNCACHE_SEGMENT_NONE;

		SyncacheEntry* entry = _LookupSyncache(buffer->destination,
			buffer->source);
		if (entry == NULL)
			return SYNCACHE_SEGMENT_NONE;

		const syncache_segment_result result
			= syncache_classify_segment(*entry, segment);
		if (result != SYNCACHE_SEGMENT_COMPLETE
			&& result != SYNCACHE_SEGMENT_RETRANSMIT) {
			if (result != SYNCACHE_SEGMENT_DROP
				|| (segment.flags & TCP_FLAG_RESET) == 0) {
				return result;
			}

			const tcp_sequence receiveNext
				= entry->fInitialReceiveSequence + 1;
			const tcp_sequence sequence(segment.sequence);
			const bool validSequence = sequence >= receiveNext
				&& sequence < receiveNext + entry->fReceiveBufferSize;
			if (!validSequence)
				return result;
		}
	}

	WriteLocker locker(fLock);

	SyncacheEntry* entry = _LookupSyncache(buffer->destination, buffer->source);
	if (entry == NULL)
		return SYNCACHE_SEGMENT_NONE;

	const syncache_segment_result result = syncache_classify_segment(*entry,
		segment);
	const tcp_sequence receiveNext = entry->fInitialReceiveSequence + 1;
	const tcp_sequence sequence(segment.sequence);
	const bool validSequence = sequence >= receiveNext
		&& sequence < receiveNext + entry->fReceiveBufferSize;

	switch (result) {
		case SYNCACHE_SEGMENT_COMPLETE:
			entry->fCompleting = true;
			copy = *entry;
			break;

		case SYNCACHE_SEGMENT_RETRANSMIT: {
			const bigtime_t now = system_time();
			if (now < entry->fLastTransmit
					+ syncache_retransmit_interval(entry->fRetransmitCount)) {
				return SYNCACHE_SEGMENT_DROP;
			}

			syncache_update_request(*entry, segment,
				(entry->fListener->fOptions & TCP_NOOPT) == 0);
			entry->fRetransmitCount++;
			entry->fLastTransmit = now;
			copy = *entry;
			break;
		}

		case SYNCACHE_SEGMENT_DROP:
			if ((segment.flags & TCP_FLAG_RESET) != 0 && validSequence)
				_RemoveSyncacheEntry(entry, false);
			break;

		default:
			break;
	}

	return result;
}


void
EndpointManager::FinishSyncacheCompletion(const SyncacheEntry& completion,
	bool materialized)
{
	WriteLocker locker(fLock);

	SyncacheEntry* entry = _LookupSyncache(completion.LocalAddress(),
		completion.PeerAddress());
	if (entry == NULL)
		return;

	if (materialized)
		_RemoveSyncacheEntry(entry, false);
	else
		entry->fCompleting = false;
}


void
EndpointManager::_RemoveSyncacheEntries(TCPEndpoint* listener, uint32 keep)
{
	SyncacheTable::Iterator iterator = fSyncacheHash.GetIterator();
	while (iterator.HasNext() && listener->fSyncacheCount > keep) {
		SyncacheEntry* entry = iterator.Next();
		if (entry->fListener != listener)
			continue;

		_RemoveSyncacheEntry(entry, true);
	}
}


void
EndpointManager::RemoveSyncacheEntries(TCPEndpoint* listener, uint32 keep)
{
	WriteLocker locker(fLock);
	_RemoveSyncacheEntries(listener, keep);
}


uint32
EndpointManager::CountSyncacheEntries(TCPEndpoint* listener)
{
	ReadLocker locker(fLock);
	return listener->fSyncacheCount;
}


/*!	Sends the SYN-ACK described by a compressed entry without instantiating
	an endpoint. The shape mirrors the first segment _Spawn() used to emit:
	the negotiated connection-establishment options are reproduced exactly,
	while sequence-number accounting is left to the endpoint materialized when
	the handshake completes.
*/
status_t
EndpointManager::SendSyncacheAcknowledge(const SyncacheEntry& entry)
{
	net_buffer* reply = gBufferModule->create(512);
	if (reply == NULL)
		return B_NO_MEMORY;

	AddressModule()->set_to(reply->source, entry.LocalAddress());
	AddressModule()->set_to(reply->destination, entry.PeerAddress());

	uint8 flags = TCP_FLAG_SYNCHRONIZE | TCP_FLAG_ACKNOWLEDGE;
	if ((entry.fFlags & SYNCACHE_OPTION_ECN) != 0)
		flags |= TCP_FLAG_CONGESTION_NOTIFICATION_ECHO;

	tcp_segment_header segment(flags);
	segment.sequence = entry.fInitialSendSequence;
	segment.acknowledge = entry.fInitialReceiveSequence + 1;
	segment.urgent_offset = 0;

	if ((entry.fFlags & SYNCACHE_OPTIONS_ENABLED) != 0) {
		segment.max_segment_size = entry.fReceiveMaxSegmentSize;
		if ((entry.fFlags & SYNCACHE_OPTION_TIMESTAMP) != 0) {
			segment.options |= TCP_HAS_TIMESTAMPS;
			segment.timestamp_reply = entry.fPeerTimestamp;
			segment.timestamp_value = system_time() / TCP_TIMESTAMP_FACTOR;
		}
		if ((entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) != 0) {
			segment.options |= TCP_HAS_WINDOW_SCALE;
			segment.window_shift = entry.fReceiveWindowShift;
		}
		if ((entry.fFlags & SYNCACHE_OPTION_SACK_PERMITTED) != 0)
			segment.options |= TCP_SACK_PERMITTED;
	}

	const uint8 advertisedShift
		= (entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) != 0
			? entry.fReceiveWindowShift : 0;
	segment.SetAdvertisedWindow(entry.fReceiveBufferSize, advertisedShift);

	status_t status = add_tcp_header(AddressModule(), segment, reply);
	if (status == B_OK)
		status = Domain()->module->send_data(NULL, reply);

	if (status != B_OK)
		gBufferModule->free(reply);

	return status;
}


/*!	Scans the SYN cache once a second. Retransmissions are copied under the
	write lock and sent only after it has been dropped: a local answer can
	re-enter TCP, and the endpoint manager lock must never be part of that
	recursion. Entries have an absolute lifetime as well as a retransmission
	budget, so a flood large enough to starve the fixed-size transmit batch
	cannot keep them alive indefinitely.
*/
void
EndpointManager::_ScanSyncache()
{
	{
		ReadLocker locker(fLock);
		if (fSyncacheCount == 0)
			return;
	}

	size_t transmitCount = 0;
	bool rearm;

	{
		const bigtime_t now = system_time();
		WriteLocker locker(fLock);
		SyncacheTable::Iterator iterator = fSyncacheHash.GetIterator();
		while (iterator.HasNext()) {
			SyncacheEntry* entry = iterator.Next();

			if (now >= entry->fCreated + kSyncacheLifetime) {
				_RemoveSyncacheEntry(entry, true);
				continue;
			}

			if (entry->fRetransmitCount >= TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS) {
				if (now >= entry->fLastTransmit
						+ syncache_retransmit_interval(entry->fRetransmitCount)) {
					_RemoveSyncacheEntry(entry, true);
				}
				continue;
			}

			if (entry->fCompleting
				|| transmitCount >= kSyncacheTransmitBatch
				|| now < entry->fLastTransmit
					+ syncache_retransmit_interval(entry->fRetransmitCount)) {
				continue;
			}

			entry->fRetransmitCount++;
			entry->fLastTransmit = now;
			fSyncacheTransmitBatch[transmitCount++] = *entry;
		}

		rearm = fSyncacheCount != 0;
	}

	for (size_t i = 0; i < transmitCount; i++)
		SendSyncacheAcknowledge(fSyncacheTransmitBatch[i]);

	if (rearm)
		gStackModule->set_timer(&fSyncacheTimer, kSyncacheScanInterval);
}


/*static*/ void
EndpointManager::_SyncacheTimer(net_timer* timer, void* data)
{
	EndpointManager* manager = (EndpointManager*)data;
	manager->_ScanSyncache();
}


//	#pragma mark - TIME_WAIT entries


/*!	Returns the compressed TIME_WAIT entry matching the connection.
	You must hold the manager's lock when calling this method (either read or
	write).
*/
TimeWaitEntry*
EndpointManager::_LookupTimeWait(const sockaddr* local, const sockaddr* peer)
{
	return fTimeWaitHash.Lookup(std::make_pair(local, peer));
}


/*!	Removes and deletes \a entry. You must hold the manager's write lock. */
void
EndpointManager::_RemoveTimeWaitEntry(TimeWaitEntry* entry)
{
	if (!fTimeWaitHash.RemoveUnchecked(entry))
		panic("TIME_WAIT entry %p not in hash!", entry);
	if (!fTimeWaitPortHash.Remove(entry))
		panic("TIME_WAIT entry %p not in port hash!", entry);

	fTimeWaitCount--;
	delete entry;
}


static inline bool
timewait_sequence_after(uint32 first, uint32 second)
{
	return (int32)(first - second) > 0;
}


/*!	Whether a new SYN may replace the old connection according to the
	RFC 6191 test already used by full TIME_WAIT endpoints: a strictly newer
	timestamp is enough; at the same timestamp, or without timestamps, the
	sequence number must be beyond the old incoming stream.
*/
static bool
timewait_reopen_allowed(const TimeWaitEntry& entry,
	const tcp_segment_header& segment)
{
	int32 timestampDelta = 0;
	if ((entry.fFlags & TIMEWAIT_OPTION_TIMESTAMP) != 0
		&& (segment.options & TCP_HAS_TIMESTAMPS) != 0) {
		timestampDelta
			= (int32)(segment.timestamp_value - entry.fReceivedTimestamp);
	}

	if (timestampDelta < 0)
		return false;
	if (timestampDelta == 0
		&& !timewait_sequence_after(segment.sequence, entry.fReceiveNext)) {
		return false;
	}

	return true;
}


/*!	Classifies a segment belonging to a compressed TIME_WAIT connection.
	This is independent of kernel locking and hash-table machinery so the
	RFC 6191/PAWS decision matrix can be tested unchanged on the host.
*/
static timewait_segment_result
timewait_classify_segment(const TimeWaitEntry& entry,
	const tcp_segment_header& segment, size_t segmentSize)
{
	// RFC 6191 retirement happens before the full endpoint's PAWS check: a
	// timestamp-capable old connection does not force the new SYN to carry
	// timestamps when its sequence number alone is beyond the old stream.
	if ((segment.flags & (TCP_FLAG_SYNCHRONIZE | TCP_FLAG_ACKNOWLEDGE
			| TCP_FLAG_RESET)) == TCP_FLAG_SYNCHRONIZE
		&& timewait_reopen_allowed(entry, segment)) {
		return TIMEWAIT_SEGMENT_REOPEN;
	}

	if ((entry.fFlags & TIMEWAIT_OPTION_TIMESTAMP) != 0
		&& (segment.flags & TCP_FLAG_RESET) == 0) {
		if ((segment.options & TCP_HAS_TIMESTAMPS) == 0)
			return TIMEWAIT_SEGMENT_DROP;

		const int32 timestampDelta
			= (int32)(entry.fReceivedTimestamp - segment.timestamp_value);
		if (timestampDelta > 0)
			return TIMEWAIT_SEGMENT_PAWS_ACKNOWLEDGE;
	}

	// RFC 1337: TIME_WAIT deliberately does not believe resets.
	if ((segment.flags & TCP_FLAG_RESET) != 0)
		return TIMEWAIT_SEGMENT_DROP;

	// A SYN that may not reopen is inside the old connection's sequence
	// space as far as its former endpoint is concerned, and was answered
	// with a reset by the full-endpoint implementation.
	if ((segment.flags & TCP_FLAG_SYNCHRONIZE) != 0)
		return TIMEWAIT_SEGMENT_RESET;

	if (segment.AcknowledgeOnly() && segmentSize == 0) {
		// Pure acknowledgements need no answer. One beyond everything the
		// old connection sent is invalid, though, and is answered like the
		// full endpoint answered it.
		if (timewait_sequence_after(segment.acknowledge, entry.fSendNext))
			return TIMEWAIT_SEGMENT_ACKNOWLEDGE;
		return TIMEWAIT_SEGMENT_DROP;
	}

	return TIMEWAIT_SEGMENT_ACKNOWLEDGE;
}


/*!	Moves a closed endpoint's TIME_WAIT state into the compressed hash.
	The endpoint lock serializes the state copied here. On success the
	endpoint is removed from both endpoint lookup tables immediately; its
	object is only kept until the references already in flight drain, while
	the much smaller entry preserves the tuple for 2MSL. Allocation failure
	is deliberately not fatal: the caller keeps the legacy full-endpoint
	TIME_WAIT representation in that case.
*/
bool
EndpointManager::CompressTimeWait(TCPEndpoint* endpoint, bigtime_t expires,
	bool useTimestamps, bool ecnNegotiated, bool ecnEcho)
{
	TimeWaitEntry* entry = new(std::nothrow) TimeWaitEntry;
	if (entry == NULL)
		return false;

	memset(entry, 0, sizeof(TimeWaitEntry));
	AddressModule()->set_to(&entry->fLocal.address,
		*endpoint->LocalAddress());
	AddressModule()->set_to(&entry->fPeer.address,
		*endpoint->PeerAddress());
	entry->fReceiveNext = endpoint->fReceiveNext.Number();
	entry->fSendNext = endpoint->fSendNext.Number();
	entry->fReceivedTimestamp = endpoint->fReceivedTimestamp;
	size_t availableBytes = endpoint->fReceiveQueue.Free();
	if (!endpoint->fReceiveQueue.IsContiguous()) {
		availableBytes = (endpoint->fReceiveMaxAdvertised
			- endpoint->fReceiveNext).Number();
	}
	entry->fAdvertisedWindow = min_c((uint32)TCP_MAX_WINDOW,
		(uint32)(availableBytes >> endpoint->fReceiveWindowShift));
	entry->fExpires = expires;

	if (useTimestamps)
		entry->fFlags |= TIMEWAIT_OPTION_TIMESTAMP;
	if (ecnNegotiated)
		entry->fFlags |= TIMEWAIT_OPTION_ECN_NEGOTIATED;
	if (ecnEcho)
		entry->fFlags |= TIMEWAIT_OPTION_ECN_ECHO;
	if (endpoint->IsLocal())
		entry->fFlags |= TIMEWAIT_OPTION_LOCAL;

	WriteLocker locker(fLock);

	if (_LookupTimeWait(entry->LocalAddress(), entry->PeerAddress()) != NULL) {
		locker.Unlock();
		delete entry;
		return false;
	}

	status_t status = fTimeWaitHash.Insert(entry);
	if (status != B_OK) {
		locker.Unlock();
		delete entry;
		return false;
	}
	fTimeWaitPortHash.Insert(entry);

	if (!fConnectionHash.Remove(endpoint))
		panic("TIME_WAIT endpoint %p not in connection hash!", endpoint);
	if (!fEndpointHash.Remove(endpoint))
		panic("TIME_WAIT endpoint %p not in endpoint hash!", endpoint);

	endpoint->fTimeWaitCompressed = true;
	if (fTimeWaitCount++ == 0)
		gStackModule->set_timer(&fTimeWaitTimer, kTimeWaitScanInterval);
	return true;
}


/*!	Processes a segment whose exact tuple is owned by a compressed TIME_WAIT
	entry. State changes are atomic with lookup; the entry copied into \a copy
	is only a response template and may be used after the manager lock has
	been dropped.
*/
timewait_segment_result
EndpointManager::ProcessTimeWaitSegment(tcp_segment_header& segment,
	net_buffer* buffer, TimeWaitEntry& copy)
{
	WriteLocker locker(fLock);

	TimeWaitEntry* entry = _LookupTimeWait(buffer->destination,
		buffer->source);
	if (entry == NULL)
		return TIMEWAIT_SEGMENT_NONE;

	if (system_time() >= entry->fExpires) {
		// The scan only runs once a second. An entry whose deadline has passed
		// must not resurrect the connection merely because it is still queued
		// for that scan.
		_RemoveTimeWaitEntry(entry);
		return TIMEWAIT_SEGMENT_NONE;
	}

	const timewait_segment_result result
		= timewait_classify_segment(*entry, segment, buffer->size);

	switch (result) {
		case TIMEWAIT_SEGMENT_REOPEN:
			_RemoveTimeWaitEntry(entry);
			break;

		case TIMEWAIT_SEGMENT_PAWS_ACKNOWLEDGE:
			// PAWS rejects the segment before TCP processing. It is answered,
			// but must not update the entry: in particular, replaying an old FIN
			// must not restart 2MSL, which it does when the FIN is processed.
			copy = *entry;
			break;

		case TIMEWAIT_SEGMENT_ACKNOWLEDGE: {
			if ((entry->fFlags & TIMEWAIT_OPTION_ECN_NEGOTIATED) != 0) {
				if ((segment.flags & TCP_FLAG_CONGESTION_WINDOW_REDUCED) != 0)
					entry->fFlags &= ~TIMEWAIT_OPTION_ECN_ECHO;
				if ((buffer->buffer_flags & NET_BUFFER_CONGESTION_EXPERIENCED) != 0)
					entry->fFlags |= TIMEWAIT_OPTION_ECN_ECHO;
			}

			uint32 segmentEnd = segment.sequence + buffer->size;
			if ((segment.flags & TCP_FLAG_FINISH) != 0)
				segmentEnd++;

			if ((entry->fFlags & TIMEWAIT_OPTION_TIMESTAMP) != 0
				&& (segment.options & TCP_HAS_TIMESTAMPS) != 0
				&& !timewait_sequence_after(segment.sequence, entry->fReceiveNext)
				&& timewait_sequence_after(segmentEnd, entry->fReceiveNext)
				&& timewait_sequence_after(segment.timestamp_value,
					entry->fReceivedTimestamp)) {
				entry->fReceivedTimestamp = segment.timestamp_value;
			}

			// A retransmission of the peer's FIN ends at the sequence the old
			// connection had already acknowledged. It proves the peer is still
			// waiting for the final acknowledgement, so TIME_WAIT starts over.
			if ((segment.flags & TCP_FLAG_FINISH) != 0
				&& segmentEnd == entry->fReceiveNext) {
				entry->fExpires = system_time()
					+ (TCP_MAX_SEGMENT_LIFETIME << 1);
			}

			copy = *entry;
			break;
		}

		case TIMEWAIT_SEGMENT_RESET:
			// Keep protecting the tuple while answering with the reset shape
			// the endpoint would have used. Assassinating TIME_WAIT with an
			// old SYN is precisely what the compressed entry must not make
			// easier than it was with a full endpoint.
			copy = *entry;
			break;

		default:
			break;
	}

	return result;
}


/*!	Sends the stateless acknowledgement of a compressed TIME_WAIT entry.
	The window the endpoint last advertised is preserved rather than opening
	new receive space. When timestamps were negotiated the recent timestamp is
	echoed so PAWS keeps rejecting old duplicates at the peer as well.
*/
status_t
EndpointManager::SendTimeWaitAcknowledge(const TimeWaitEntry& entry,
	bool reset)
{
	net_buffer* reply = gBufferModule->create(256);
	if (reply == NULL)
		return B_NO_MEMORY;

	AddressModule()->set_to(reply->source, entry.LocalAddress());
	AddressModule()->set_to(reply->destination, entry.PeerAddress());

	uint8 flags = TCP_FLAG_ACKNOWLEDGE;
	if (reset)
		flags |= TCP_FLAG_RESET;
	if ((entry.fFlags & TIMEWAIT_OPTION_ECN_ECHO) != 0)
		flags |= TCP_FLAG_CONGESTION_NOTIFICATION_ECHO;

	tcp_segment_header segment(flags);
	segment.sequence = entry.fSendNext;
	segment.acknowledge = entry.fReceiveNext;
	segment.advertised_window = entry.fAdvertisedWindow;
	segment.urgent_offset = 0;

	if ((entry.fFlags & TIMEWAIT_OPTION_TIMESTAMP) != 0) {
		segment.options |= TCP_HAS_TIMESTAMPS;
		segment.timestamp_value = system_time() / TCP_TIMESTAMP_FACTOR;
		segment.timestamp_reply = entry.fReceivedTimestamp;
	}

	status_t status = add_tcp_header(AddressModule(), segment, reply);
	if (status == B_OK)
		status = Domain()->module->send_data(NULL, reply);

	if (status != B_OK)
		gBufferModule->free(reply);

	return status;
}


bool
EndpointManager::HasTimeWait(const sockaddr* local, const sockaddr* peer)
{
	ReadLocker locker(fLock);
	TimeWaitEntry* entry = _LookupTimeWait(local, peer);
	return entry != NULL && system_time() < entry->fExpires;
}


/*!	Expires compressed TIME_WAIT entries. Scanning once a second avoids one
	kernel timer per closing connection; lookup remains constant-time through
	the tuple hash, which is what keeps a large TIME_WAIT population cheap.
*/
void
EndpointManager::_ScanTimeWait()
{
	{
		ReadLocker locker(fLock);
		if (fTimeWaitCount == 0)
			return;
	}

	bool rearm;

	{
		const bigtime_t now = system_time();
		WriteLocker locker(fLock);
		TimeWaitTable::Iterator iterator = fTimeWaitHash.GetIterator();
		while (iterator.HasNext()) {
			TimeWaitEntry* entry = iterator.Next();
			if (now >= entry->fExpires)
				_RemoveTimeWaitEntry(entry);
		}

		rearm = fTimeWaitCount != 0;
	}

	if (rearm)
		gStackModule->set_timer(&fTimeWaitTimer, kTimeWaitScanInterval);
}


/*static*/ void
EndpointManager::_TimeWaitTimer(net_timer* timer, void* data)
{
	EndpointManager* manager = (EndpointManager*)data;
	manager->_ScanTimeWait();
}


//	#pragma mark - endpoints


status_t
EndpointManager::Bind(TCPEndpoint* endpoint, const sockaddr* address)
{
	// check the family
	if (!AddressModule()->is_same_family(address))
		return EAFNOSUPPORT;

	WriteLocker locker(fLock);

	if (AddressModule()->get_port(address) == 0)
		return _BindToEphemeral(endpoint, address);

	return _BindToAddress(locker, endpoint, address);
}


status_t
EndpointManager::BindChild(TCPEndpoint* endpoint, const sockaddr* address)
{
	WriteLocker _(fLock);
	return _Bind(endpoint, address);
}


/*! You must have fLock write locked when calling this method. */
status_t
EndpointManager::_BindToAddress(WriteLocker& locker, TCPEndpoint* endpoint,
	const sockaddr* _address)
{
	ConstSocketAddress address(AddressModule(), _address);
	uint16 port = address.Port();

	TRACE(("EndpointManager::BindToAddress(%p)\n", endpoint));
	T(Bind(endpoint, address, false));

	// TODO: this check follows very typical UNIX semantics
	// and generally should be improved.
	if (ntohs(port) <= kLastReservedPort && geteuid() != 0)
		return B_PERMISSION_DENIED;

	bool retrying = false;
	int32 retry = 0;
	do {
		EndpointTable::ValueIterator portUsers = fEndpointHash.Lookup(port);
		retry = false;

		while (portUsers.HasNext()) {
			TCPEndpoint* user = portUsers.Next();

			if (user->LocalAddress().IsEmpty(false)
				|| address.EqualTo(*user->LocalAddress(), false)) {
				// Check if this belongs to a local connection

				// Note, while we hold our lock, the endpoint cannot go away,
				// it can only change its state - IsLocal() is safe to be used
				// without having the endpoint locked.
				tcp_state userState = user->State();
				if (user->IsLocal()
					&& (userState > ESTABLISHED || userState == CLOSED)) {
					// This is a closing local connection - wait until it's
					// gone away for real
					locker.Unlock();
					snooze(10000);
					locker.Lock();
						// TODO: make this better
					if (!retrying) {
						retrying = true;
						retry = 5;
					}
					break;
				}

				if ((endpoint->socket->options & SO_REUSEADDR) == 0)
					return EADDRINUSE;

				if (userState != TIME_WAIT && userState != CLOSED)
					return EADDRINUSE;
			}
		}

		if (!retry) {
			TimeWaitPortTable::ValueIterator timeWaitUsers
				= fTimeWaitPortHash.Lookup(port);
			while (timeWaitUsers.HasNext()) {
				TimeWaitEntry* user = timeWaitUsers.Next();
				if (!ConstSocketAddress(AddressModule(),
						user->LocalAddress()).IsEmpty(false)
					&& !address.EqualTo(user->LocalAddress(), false)) {
					continue;
				}

				// Local closing endpoints were always allowed to disappear from
				// bind's point of view (the full endpoint manager waited briefly for
				// that, then fell through). Compression has already removed the
				// endpoint, so that legacy local-bind compatibility applies at once.
				// Other compressed TIME_WAIT endpoints remain reusable only with
				// SO_REUSEADDR, as they were in the full-endpoint hash.
				if ((user->fFlags & TIMEWAIT_OPTION_LOCAL) == 0
					&& (endpoint->socket->options & SO_REUSEADDR) == 0) {
					return EADDRINUSE;
				}
			}
		}
	} while (retry-- > 0);

	return _Bind(endpoint, *address);
}


/*! You must have fLock write locked when calling this method. */
status_t
EndpointManager::_BindToEphemeral(TCPEndpoint* endpoint,
	const sockaddr* address)
{
	TRACE(("EndpointManager::BindToEphemeral(%p)\n", endpoint));

	uint32 max = fLastPort + 65536;

	for (int32 i = 1; i < 5; i++) {
		// try to retrieve a more or less random port
		uint32 step = i == 4 ? 1 : (system_time() & 0x1f) + 1;
		uint32 counter = fLastPort + step;

		while (counter < max) {
			uint16 port = counter & 0xffff;
			if (port <= kLastReservedPort)
				port += kLastReservedPort;

			fLastPort = port;
			port = htons(port);

			if (!fEndpointHash.Lookup(port).HasNext()
				&& !fTimeWaitPortHash.Lookup(port).HasNext()) {
				// found a port
				SocketAddressStorage newAddress(AddressModule());
				newAddress.SetTo(address);
				newAddress.SetPort(port);

				TRACE(("   EndpointManager::BindToEphemeral(%p) -> %s\n",
					endpoint, AddressString(Domain(), *newAddress,
					true).Data()));
				T(Bind(endpoint, newAddress, true));

				return _Bind(endpoint, *newAddress);
			}

			counter += step;
		}
	}

	// could not find a port!
	return EADDRINUSE;
}


status_t
EndpointManager::_Bind(TCPEndpoint* endpoint, const sockaddr* address)
{
	// Thus far we have checked if the Bind() is allowed

	status_t status = endpoint->next->module->bind(endpoint->next, address);
	if (status < B_OK)
		return status;

	fEndpointHash.Insert(endpoint);

	return B_OK;
}


status_t
EndpointManager::Unbind(TCPEndpoint* endpoint)
{
	TRACE(("EndpointManager::Unbind(%p)\n", endpoint));
	T(Unbind(endpoint));

	WriteLocker _(fLock);

	if (endpoint == NULL || !endpoint->IsBound()) {
		TRACE(("  endpoint is unbound.\n"));
		return B_BAD_VALUE;
	}

	if (endpoint->fTimeWaitCompressed) {
		// Compression already took the endpoint out of both hashes. The compact
		// TIME_WAIT entry, not the endpoint object, now owns the tuple and the
		// port's bind exclusion.
		(*endpoint->LocalAddress())->sa_len = 0;
		return B_OK;
	}

	if (!fEndpointHash.Remove(endpoint))
		panic("bound endpoint %p not in hash!", endpoint);

	fConnectionHash.Remove(endpoint);
	_RemoveSyncacheEntries(endpoint, 0);

	(*endpoint->LocalAddress())->sa_len = 0;

	return B_OK;
}


status_t
EndpointManager::ReplyWithReset(tcp_segment_header& segment, net_buffer* buffer)
{
	TRACE(("TCP: Sending RST...\n"));

	net_buffer* reply = gBufferModule->create(512);
	if (reply == NULL)
		return B_NO_MEMORY;

	AddressModule()->set_to(reply->source, buffer->destination);
	AddressModule()->set_to(reply->destination, buffer->source);

	tcp_segment_header outSegment(TCP_FLAG_RESET);
	outSegment.sequence = 0;
	outSegment.acknowledge = 0;
	outSegment.advertised_window = 0;
	outSegment.urgent_offset = 0;

	if ((segment.flags & TCP_FLAG_ACKNOWLEDGE) == 0) {
		outSegment.flags |= TCP_FLAG_ACKNOWLEDGE;
		outSegment.acknowledge = segment.sequence + buffer->size;
		// TODO: Confirm:
		if ((segment.flags & (TCP_FLAG_SYNCHRONIZE | TCP_FLAG_FINISH)) != 0)
			outSegment.acknowledge++;
	} else
		outSegment.sequence = segment.acknowledge;

	status_t status = add_tcp_header(AddressModule(), outSegment, reply);
	if (status == B_OK)
		status = Domain()->module->send_data(NULL, reply);

	if (status != B_OK)
		gBufferModule->free(reply);

	return status;
}


void
EndpointManager::Dump() const
{
	kprintf("-------- TCP Domain %p ---------\n", this);
	kprintf("%10s %21s %21s %8s %8s %12s\n", "address", "local", "peer",
		"recv-q", "send-q", "state");

	ConnectionTable::Iterator iterator = fConnectionHash.GetIterator();

	while (iterator.HasNext()) {
		TCPEndpoint *endpoint = iterator.Next();

		char localBuf[64], peerBuf[64];
		endpoint->LocalAddress().AsString(localBuf, sizeof(localBuf), true);
		endpoint->PeerAddress().AsString(peerBuf, sizeof(peerBuf), true);

		kprintf("%p %21s %21s %8lu %8lu %12s\n", endpoint, localBuf, peerBuf,
			endpoint->fReceiveQueue.Available(), endpoint->fSendQueue.Used(),
			name_for_state(endpoint->State()));
	}

	TimeWaitTable::Iterator timeWaitIterator = fTimeWaitHash.GetIterator();
	while (timeWaitIterator.HasNext()) {
		TimeWaitEntry* entry = timeWaitIterator.Next();

		char localBuf[64], peerBuf[64];
		ConstSocketAddress(AddressModule(), entry->LocalAddress()).AsString(
			localBuf, sizeof(localBuf), true);
		ConstSocketAddress(AddressModule(), entry->PeerAddress()).AsString(
			peerBuf, sizeof(peerBuf), true);

		kprintf("%p %21s %21s %8s %8s %12s\n", entry, localBuf, peerBuf,
			"-", "-", "time-wait");
	}
}

