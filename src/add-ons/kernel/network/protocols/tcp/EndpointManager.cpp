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


static inline bigtime_t
syncache_retransmit_interval(uint32 retransmitCount)
{
	if (retransmitCount <= 4)
		return TCP_SYN_RETRANSMIT_TIMEOUT;

	uint32 shift = min_c(retransmitCount - 4, 6);
	return min_c(TCP_SYN_RETRANSMIT_TIMEOUT << shift,
		TCP_MAX_RETRANSMIT_TIMEOUT);
}

// Looking for a free port, take one of closed local connections after this many
static const uint32 kMaxBusyPorts = 512;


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
	fSyncacheCount(0),
	fLastPort(kFirstEphemeralPort)
{
	rw_lock_init(&fLock, "TCP endpoint manager");
	gStackModule->init_timer(&fSyncacheTimer, EndpointManager::_SyncacheTimer,
		this);
}


EndpointManager::~EndpointManager()
{
	gStackModule->cancel_timer(&fSyncacheTimer);
	gStackModule->wait_for_timer(&fSyncacheTimer);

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
	// that this pair is not already in use by an existing connection. (The
	// endpoint itself has it when it retries a connect() that failed.)
	TCPEndpoint* other = _LookupConnection(*local, peer);
	if (other != NULL && other != endpoint) {
		// A closed connection within this computer has no more segments under
		// way, and can be replaced (as Linux does with net.ipv4.tcp_tw_reuse).
		// It is out of reach then, and is deleted by its 2MSL timer as before.
		if (!endpoint->IsLocal() || !other->IsReusable())
			return EADDRINUSE;

		fConnectionHash.RemoveUnchecked(other);
	}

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
	// This has to be done before changing the addresses: the table looks for
	// the endpoint by them.
	//
	// We use RemoveUnchecked here because we don't want the hash table to
	// resize itself after this removal when we are planning to just add
	// another.
	fConnectionHash.RemoveUnchecked(endpoint);

	endpoint->LocalAddress().SetTo(*local);
	endpoint->PeerAddress().SetTo(peer);
	T(Connect(endpoint));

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

	// It may still be in the table from a connect() that failed, see
	// SetConnection()
	fConnectionHash.RemoveUnchecked(endpoint);

	endpoint->PeerAddress().SetTo(*passive);
	fConnectionHash.Insert(endpoint);
	return B_OK;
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
EndpointManager::_RemoveSyncacheEntry(SyncacheEntry* entry)
{
	if (!fSyncacheHash.RemoveUnchecked(entry))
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
				_RemoveSyncacheEntry(entry);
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
		_RemoveSyncacheEntry(entry);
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

		_RemoveSyncacheEntry(entry);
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
				_RemoveSyncacheEntry(entry);
				continue;
			}

			if (entry->fRetransmitCount >= TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS) {
				if (now >= entry->fLastTransmit
						+ syncache_retransmit_interval(entry->fRetransmitCount)) {
					_RemoveSyncacheEntry(entry);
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

				// A listener always holds the address. A connection that is
				// open or closing gives it up only if its socket has
				// SO_REUSEADDR as well, as on Linux: a server that sets it
				// can bind its port again after a client's connection, or
				// while one is still going, but nobody can take the port of
				// a socket that didn't ask for this.
				if (userState == LISTEN)
					return EADDRINUSE;
				if (userState != TIME_WAIT && userState != CLOSED
					&& (user->socket->options & SO_REUSEADDR) == 0) {
					return EADDRINUSE;
				}
			}
		}
	} while (retry-- > 0);

	return _Bind(endpoint, *address);
}


/*!	Returns whether the port is only used by closed connections, and, if
	\a localOnly is set, only by those within this computer.
	You must have fLock write locked when calling this method.
*/
bool
EndpointManager::_IsPortReusable(uint16 port, bool localOnly)
{
	EndpointTable::ValueIterator portUsers = fEndpointHash.Lookup(port);
	while (portUsers.HasNext()) {
		TCPEndpoint* user = portUsers.Next();
		if (!user->IsReusable() || (localOnly && !user->IsLocal()))
			return false;
	}

	return true;
}


/*!	Binds the endpoint to a port nobody uses. If those are hard to find, it
	takes one that is only used by connections that have been closed: these keep
	their port for minutes, and would use up all of them if many connections are
	made in that time.
	SetConnection() can replace a closed connection within this computer, but
	not one to another: connecting to the same address again would fail. Such a
	port is only taken if there is no other.
	You must have fLock write locked when calling this method.
*/
status_t
EndpointManager::_BindToEphemeral(TCPEndpoint* endpoint,
	const sockaddr* address)
{
	TRACE(("EndpointManager::BindToEphemeral(%p)\n", endpoint));

	uint32 max = fLastPort + 65536;
	uint32 busyPorts = 0;
	uint16 lastResort = 0;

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
				|| (++busyPorts > kMaxBusyPorts && _IsPortReusable(port, true)))
				return _BindToFoundPort(endpoint, address, port);

			// the last round looks at every port
			if (i == 4 && lastResort == 0 && _IsPortReusable(port, false))
				lastResort = port;

			counter += step;
		}
	}

	if (lastResort != 0) {
		fLastPort = ntohs(lastResort);
		return _BindToFoundPort(endpoint, address, lastResort);
	}

	// could not find a port!
	return EADDRINUSE;
}


/*! You must have fLock write locked when calling this method. */
status_t
EndpointManager::_BindToFoundPort(TCPEndpoint* endpoint,
	const sockaddr* address, uint16 port)
{
	SocketAddressStorage newAddress(AddressModule());
	newAddress.SetTo(address);
	newAddress.SetPort(port);

	TRACE(("   EndpointManager::BindToEphemeral(%p) -> %s\n", endpoint,
		AddressString(Domain(), *newAddress, true).Data()));
	T(Bind(endpoint, newAddress, true));

	return _Bind(endpoint, *newAddress);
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
}

