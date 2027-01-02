/*
 * Copyright 2006-2009, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Hugo Santos, hugosantos@gmail.com
 */


#include "EndpointManager.h"

#include <netinet/in.h>
#include <new>
#include <string.h>
#include <unistd.h>

#include <KernelExport.h>

#include <NetUtilities.h>
#include <tracing.h>
#include <util/Random.h>

#include "tcp.h"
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
static const int32 kMaxBindRetries = 64;

// Looking for a free port, take one of closed local connections after this many
static const uint32 kMaxBusyPorts = 512;

// Try this many random ports before looking at all of them in order
static const uint32 kMaxRandomPorts = 32;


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
	fHasSequenceKey(false),
	fNextRecentPort(0)
{
	memset(fRecentPorts, 0, sizeof(fRecentPorts));
	memset(fRecentPortMap, 0, sizeof(fRecentPortMap));
	rw_lock_init(&fLock, "TCP endpoint manager");
}


EndpointManager::~EndpointManager()
{
	rw_lock_destroy(&fLock);
}


status_t
EndpointManager::Init()
{
	status_t status = fConnectionHash.Init();
	if (status == B_OK)
		status = fEndpointHash.Init();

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


/*!	Returns the sequence number a connection between the two addresses starts
	with (RFC 6528). It advances with the time, so that segments of an earlier
	connection between them aren't mistaken for new ones, from an offset that
	differs for each pair of addresses and cannot be guessed.
*/
uint32
EndpointManager::InitialSendSequence(const sockaddr* local,
	const sockaddr* peer)
{
	uint64 words[5] = {};
	size_t count;
	if (fDomain->family == AF_INET6) {
		const sockaddr_in6* local6 = (const sockaddr_in6*)local;
		const sockaddr_in6* peer6 = (const sockaddr_in6*)peer;
		memcpy(&words[1], &local6->sin6_addr, sizeof(in6_addr));
		memcpy(&words[3], &peer6->sin6_addr, sizeof(in6_addr));
		count = 5;
	} else {
		words[1] = ((uint64)((const sockaddr_in*)local)->sin_addr.s_addr << 32)
			| ((const sockaddr_in*)peer)->sin_addr.s_addr;
		count = 2;
	}
	words[0] = ((uint64)AddressModule()->get_port(local) << 16)
		| AddressModule()->get_port(peer);

	WriteLocker locker(fLock);
	if (!fHasSequenceKey) {
		// Not in the constructor: the kernel has little entropy that early
		fSequenceKey.k0 = secure_get_random<uint64>();
		fSequenceKey.k1 = secure_get_random<uint64>();
		fHasSequenceKey = true;
	}
	locker.Unlock();

	return (uint32)sip_hash(fSequenceKey, words, count)
		+ (uint32)(system_time() >> 2);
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
	if (!endpoint->IsBound()) {
		// if the socket is unbound first bind it to ephemeral
		SocketAddressStorage local(AddressModule());
		local.SetToEmpty();

		status_t status = Bind(endpoint, *local);
		if (status < B_OK)
			return status;
	}

	WriteLocker locker(fLock);

	SocketAddressStorage passive(AddressModule());
	passive.SetToEmpty();

	if (_LookupConnection(*endpoint->LocalAddress(), *passive))
		return EADDRINUSE;

	// It may still be in the table from a connect() that failed, see
	// SetConnection()
	fConnectionHash.RemoveUnchecked(endpoint);

	endpoint->PeerAddress().SetTo(*passive);
	fConnectionHash.Insert(endpoint);

	locker.Unlock();
	if (_IsPortShared(endpoint, true)) {
		locker.Lock();
		fConnectionHash.Remove(endpoint);
		return EADDRINUSE;
	}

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


/*!	Returns the endpoint that listens on any address.
	You must hold the manager's lock when calling this method (either read or
	write).
*/
TCPEndpoint*
EndpointManager::_LookupListener(uint16 port)
{
	SocketAddressStorage local(AddressModule());
	local.SetToEmpty();
	local.SetPort(port);

	SocketAddressStorage passive(AddressModule());
	passive.SetToEmpty();

	return _LookupConnection(*local, *passive);
}


/*!	Returns the IPv6 endpoint that also accepts IPv4 connections to \a port. */
TCPEndpoint*
EndpointManager::FindDualStackListener(uint16 port)
{
	ReadLocker _(fLock);

	TCPEndpoint* endpoint = _LookupListener(port);
	if (endpoint != NULL && endpoint->IsDualStack()
		&& gSocketModule->acquire_socket(endpoint->socket))
		return endpoint;

	return NULL;
}


//	#pragma mark - endpoints


status_t
EndpointManager::Bind(TCPEndpoint* endpoint, const sockaddr* address)
{
	// check the family
	if (!AddressModule()->is_same_family(address))
		return EAFNOSUPPORT;

	const bool ephemeral = AddressModule()->get_port(address) == 0;

	for (int32 i = 0; i < kMaxBindRetries; i++) {
		WriteLocker locker(fLock);

		status_t status = ephemeral ? _BindToEphemeral(endpoint, address)
			: _BindToAddress(locker, endpoint, address);
		if (status != B_OK)
			return status;

		// The managers of both families are never locked at the same time. As
		// the endpoint can be found here before we look at the other family,
		// at least one of two endpoints competing for the port notices.
		locker.Unlock();
		if (!_IsPortShared(endpoint, false))
			return B_OK;

		Unbind(endpoint);
		if (!ephemeral)
			break;
	}

	return EADDRINUSE;
}


/*!	Returns whether an endpoint of the other family is in the way of the
	\a endpoint, which is bound to a port here. This concerns IPv6 endpoints
	bound to any address that use IPv4 as well, and IPv4 endpoints.
	If \a listening is true, only another listening endpoint is in the way,
	as for endpoints of the same family.
*/
bool
EndpointManager::_IsPortShared(TCPEndpoint* endpoint, bool listening)
{
	const bool isIPv6 = Domain()->family == AF_INET6;
	if (isIPv6 && (!endpoint->IsDualStack()
			|| !endpoint->LocalAddress().IsEmpty(false)))
		return false;

	EndpointManager* other = endpoint_manager_for(isIPv6 ? AF_INET : AF_INET6);
	if (other == NULL)
		return false;

	const uint16 port = endpoint->LocalAddress().Port();
	ReadLocker _(other->fLock);

	if (listening) {
		TCPEndpoint* listener = other->_LookupListener(port);
		return listener != NULL && (isIPv6 || listener->IsDualStack());
	}

	EndpointTable::ValueIterator users = other->fEndpointHash.Lookup(port);
	while (users.HasNext()) {
		TCPEndpoint* user = users.Next();
		if (!user->LocalAddress().IsEmpty(false)
			|| (!isIPv6 && !user->IsDualStack()))
			continue;

		// the same rules as in _BindToAddress()
		if ((endpoint->socket->options & SO_REUSEADDR) == 0)
			return true;
		const tcp_state state = user->State();
		if (state == LISTEN || (state != TIME_WAIT && state != CLOSED
				&& (user->socket->options & SO_REUSEADDR) == 0))
			return true;
	}

	return false;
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


/*!	Whether the port was among the last ones that were picked at random. The
	peer may still have the connection that used it, even if we don't, and would
	refuse another one from the same port.
*/
bool
EndpointManager::_IsRecentPort(uint16 port) const
{
	return (fRecentPortMap[port / 32] & (1UL << (port % 32))) != 0;
}


void
EndpointManager::_AddRecentPort(uint16 port)
{
	// forget the oldest one (0 is none, and never picked)
	const uint16 oldest = fRecentPorts[fNextRecentPort];
	fRecentPortMap[oldest / 32] &= ~(1UL << (oldest % 32));

	fRecentPorts[fNextRecentPort] = port;
	fRecentPortMap[port / 32] |= 1UL << (port % 32);
	fNextRecentPort = (fNextRecentPort + 1) % kRecentPortCount;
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

	// The port must not be predictable (RFC 6056)
	const uint32 portCount = 65536 - kFirstEphemeralPort;
	for (uint32 i = 0; i < kMaxRandomPorts; i++) {
		uint16 port = htons(kFirstEphemeralPort
			+ secure_get_random<uint32>() % portCount);
		if (!fEndpointHash.Lookup(port).HasNext()
			&& !_IsRecentPort(ntohs(port))) {
			_AddRecentPort(ntohs(port));
			return _BindToFoundPort(endpoint, address, port);
		}
	}

	// Most of them are in use: look at every port, from a random one on
	const uint32 first = kFirstEphemeralPort
		+ secure_get_random<uint32>() % portCount;
	uint32 busyPorts = 0;
	uint16 lastResort = 0;

	for (uint32 i = 0; i < 65536; i++) {
		uint16 port = (first + i) & 0xffff;
		if (port <= kLastReservedPort)
			continue;

		port = htons(port);

		if (!fEndpointHash.Lookup(port).HasNext()
			|| (++busyPorts > kMaxBusyPorts && _IsPortReusable(port, true)))
			return _BindToFoundPort(endpoint, address, port);

		if (lastResort == 0 && _IsPortReusable(port, false))
			lastResort = port;
	}

	if (lastResort != 0)
		return _BindToFoundPort(endpoint, address, lastResort);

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

