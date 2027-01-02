/*
 * Copyright 2006-2021, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Oliver Tappe, zooey@hirschkaefer.de
 *		Hugo Santos, hugosantos@gmail.com
 */


#include <net_buffer.h>
#include <net_datalink.h>
#include <net_policy.h>
#include <net_protocol.h>
#include <net_stack.h>

#include <lock.h>
#include <util/AutoLock.h>
#include <util/DoublyLinkedList.h>
#include <util/OpenHashTable.h>
#include <util/Random.h>

#include <AutoDeleter.h>
#include <KernelExport.h>
#include <team.h>

#include <NetBufferUtilities.h>
#include <NetUtilities.h>
#include <ProtocolUtilities.h>

#include <algorithm>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <new>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <utility>


// NOTE the locking protocol dictates that we must hold UdpDomainSupport's
//      lock before holding a child UdpEndpoint's lock. This restriction
//      is dictated by the receive path as blind access to the endpoint
//      hash is required when holding the DomainSupport's lock.


//#define TRACE_UDP
#ifdef TRACE_UDP
#	define TRACE_BLOCK(x) dump_block x
// do not remove the space before ', ##args' if you want this
// to compile with gcc 2.95
#	define TRACE_EP(format, args...)	dprintf("UDP [%" B_PRIu64 ",%" \
		B_PRIu32 "] %p " format "\n", system_time(), \
		find_thread(NULL), this , ##args)
#	define TRACE_EPM(format, args...)	dprintf("UDP [%" B_PRIu64 ",%" \
		B_PRIu32 "] " format "\n", system_time() , \
		find_thread(NULL) , ##args)
#	define TRACE_DOMAIN(format, args...)	dprintf("UDP [%" B_PRIu64 ",%" \
		B_PRIu32 "] (%d) " format "\n", system_time(), \
		find_thread(NULL), Domain()->family , ##args)
#else
#	define TRACE_BLOCK(x)
#	define TRACE_EP(args...)	do { } while (0)
#	define TRACE_EPM(args...)	do { } while (0)
#	define TRACE_DOMAIN(args...)	do { } while (0)
#endif


struct udp_header {
	uint16 source_port;
	uint16 destination_port;
	uint16 udp_length;
	uint16 udp_checksum;
} _PACKED;


typedef NetBufferField<uint16, offsetof(udp_header, udp_checksum)>
	UDPChecksumField;

class UdpDomainSupport;

static const int kMaxBindRetries = 64;

// constants for the fFlags field
enum {
	FLAG_NO_RECEIVE				= 0x01,
	FLAG_NO_SEND				= 0x02,
	FLAG_DUAL_STACK				= 0x04,
		// an IPv6 socket that can use IPv4, too (no IPV6_V6ONLY)
	FLAG_BOUND_TO_IPV4			= 0x08,
		// the program bound such a socket to an IPv4 address
};


class UdpEndpoint : public net_protocol, public DatagramSocket<> {
public:
								UdpEndpoint(net_socket* socket);
								~UdpEndpoint();

			status_t			Bind(const sockaddr* newAddr);
			status_t			Unbind(sockaddr* newAddr);
			status_t			Connect(const sockaddr* newAddr);
			status_t			Shutdown(int direction);

			status_t			Open();
			status_t			Close();
			status_t			Free();

			status_t			SendRoutedData(net_buffer* buffer,
									net_route* route);
			status_t			SendData(net_buffer* buffer);
			ssize_t				SendAvailable();

			ssize_t				BytesAvailable();
			status_t			FetchData(size_t numBytes, uint32 flags,
									net_buffer** _buffer);

			status_t			StoreData(net_buffer* buffer);
			status_t			DeliverData(net_buffer* buffer);

			// only the domain support will change/check the Active flag so
			// we don't really need to protect it with the socket lock.
			bool				IsActive() const { return fActive; }
			void				SetActive(bool newValue) { fActive = newValue; }

			bool				IsDualStack() const
									{ return (fFlags & FLAG_DUAL_STACK) != 0; }

			UdpEndpoint*&		HashTableLink() { return fLink; }

			void				Dump() const;

private:
			net_domain*			_DomainOf(const sockaddr* address) const;
			bool				_SetFamily(int family);
			status_t			_SwitchFamily(int family);
			status_t			_Bind(const sockaddr* address);

private:
			mutex				fBindLock;
									// serializes the changes of the address
									// and the family; acquired before the
									// lock of the domain support
			UdpDomainSupport*	fManager;
			UdpDomainSupport*	fDomains[2];
									// the managers the socket can use: its
									// own, and IPv4 for an IPv6 socket
			bool				fActive;
									// an active UdpEndpoint is part of the
									// endpoint hash (and it is bound and
									// optionally connected)

			UdpEndpoint*		fLink;
			uint32				fFlags;
};


class UdpDomainSupport;

struct UdpHashDefinition {
	typedef net_address_module_info ParentType;
	typedef std::pair<const sockaddr *, const sockaddr *> KeyType;
	typedef UdpEndpoint ValueType;

	UdpHashDefinition(net_address_module_info *_module)
		: module(_module) {}
	UdpHashDefinition(const UdpHashDefinition& definition)
		: module(definition.module) {}

	size_t HashKey(const KeyType &key) const
	{
		return _Mix(module->hash_address_pair(key.first, key.second));
	}

	size_t Hash(UdpEndpoint *endpoint) const
	{
		return _Mix(endpoint->LocalAddress().HashPair(
			*endpoint->PeerAddress()));
	}

	static size_t _Mix(size_t hash)
	{
		// move the bits into the relevant range (as defined by kNumHashBuckets)
		return (hash & 0x000007FF) ^ (hash & 0x003FF800) >> 11
			^ (hash & 0xFFC00000UL) >> 22;
	}

	bool Compare(const KeyType &key, UdpEndpoint *endpoint) const
	{
		return endpoint->LocalAddress().EqualTo(key.first, true)
			&& endpoint->PeerAddress().EqualTo(key.second, true);
	}

	UdpEndpoint *&GetLink(UdpEndpoint *endpoint) const
	{
		return endpoint->HashTableLink();
	}

	net_address_module_info *module;
};


class UdpDomainSupport : public DoublyLinkedListLinkImpl<UdpDomainSupport> {
public:
	UdpDomainSupport(net_domain *domain);
	~UdpDomainSupport();

	status_t Init();

	net_domain *Domain() const { return fDomain; }

	void Ref() { fEndpointCount++; }
	bool Put() { fEndpointCount--; return fEndpointCount == 0; }

	status_t DemuxIncomingBuffer(net_buffer* buffer);
	status_t DemuxDualStack(net_buffer* buffer);
	status_t DeliverError(status_t error, net_buffer* buffer);

	status_t BindEndpoint(UdpEndpoint *endpoint, const sockaddr *address);
	status_t ConnectEndpoint(UdpEndpoint *endpoint, const sockaddr *address);
	status_t UnbindEndpoint(UdpEndpoint *endpoint);
	bool IsPortShared(UdpEndpoint *endpoint);

	void DumpEndpoints() const;

private:
	status_t _BindEndpoint(UdpEndpoint *endpoint, const sockaddr *address);
	status_t _Bind(UdpEndpoint *endpoint, const sockaddr *address);
	status_t _BindToEphemeral(UdpEndpoint *endpoint, const sockaddr *address);
	status_t _FinishBind(UdpEndpoint *endpoint, const sockaddr *address);

	UdpEndpoint *_FindActiveEndpoint(const sockaddr *ourAddress,
		const sockaddr *peerAddress, uint32 index = 0);
	status_t _DemuxBroadcast(net_buffer *buffer);
	status_t _DemuxUnicast(net_buffer *buffer);
	status_t _Deliver(UdpEndpoint *endpoint, net_buffer *buffer);

	uint16 _GetNextEphemeral();
	UdpEndpoint *_EndpointWithPort(uint16 port) const;

	net_address_module_info *AddressModule() const
		{ return fDomain->address_module; }

	typedef BOpenHashTable<UdpHashDefinition, false> EndpointTable;

	mutex			fLock;
	net_domain		*fDomain;
	EndpointTable	fActiveEndpoints;
	uint32			fEndpointCount;

	static const uint16		kFirst = 49152;
	static const uint16		kLast = 65535;
	static const uint32		kNumHashBuckets = 0x800;
							// if you change this, adjust the shifting in
							// Hash() accordingly!
};


typedef DoublyLinkedList<UdpDomainSupport> UdpDomainList;


class UdpEndpointManager {
public:
								UdpEndpointManager();
								~UdpEndpointManager();

			status_t			InitCheck() const;

			status_t			ReceiveData(net_buffer* buffer);
			status_t			ReceiveError(status_t error,
									net_buffer* buffer);
			status_t			Deframe(net_buffer* buffer);

			UdpDomainSupport*	OpenEndpoint(net_domain* domain);
			status_t			FreeEndpoint(UdpDomainSupport* domain);
			UdpDomainSupport*	GetSupport(int family);

	static	int					DumpEndpoints(int argc, char *argv[]);

private:
	inline	net_domain*			_GetDomain(net_buffer* buffer);
			UdpDomainSupport*	_GetDomainSupport(net_domain* domain,
									bool create);
			UdpDomainSupport*	_GetDomainSupport(net_buffer* buffer);

			mutex				fLock;
			status_t			fStatus;
			UdpDomainList		fDomains;
};


static UdpEndpointManager *sUdpEndpointManager;

net_buffer_module_info *gBufferModule;
net_datalink_module_info *gDatalinkModule;
net_stack_module_info *gStackModule;
net_socket_module_info *gSocketModule;
static net_policy_module_info *sPolicyModule;
	// NULL without a connection policy
#define UDP_POLICY_WAIT		2000000		// 2 secs
	// how long a sending program waits for the policy's answer


// #pragma mark -


UdpDomainSupport::UdpDomainSupport(net_domain *domain)
	:
	fDomain(domain),
	fActiveEndpoints(domain->address_module),
	fEndpointCount(0)
{
	mutex_init(&fLock, "udp domain");
}


UdpDomainSupport::~UdpDomainSupport()
{
	mutex_destroy(&fLock);
}


status_t
UdpDomainSupport::Init()
{
	return fActiveEndpoints.Init(kNumHashBuckets);
}


status_t
UdpDomainSupport::DemuxIncomingBuffer(net_buffer *buffer)
{
	// NOTE: multicast is delivered directly to the endpoint
	MutexLocker _(fLock);

	if ((buffer->msg_flags & MSG_BCAST) != 0)
		return _DemuxBroadcast(buffer);
	if ((buffer->msg_flags & MSG_MCAST) != 0)
		return B_ERROR;

	return _DemuxUnicast(buffer);
}


/*!	Delivers an IPv4 buffer to the IPv6 endpoints that use IPv4 as well, and are
	bound to any address.
*/
status_t
UdpDomainSupport::DemuxDualStack(net_buffer* buffer)
{
	if ((buffer->msg_flags & MSG_MCAST) != 0)
		return B_ERROR;

	// for IPv4 and IPv6 the port is at the same offset
	SocketAddressStorage local(AddressModule());
	local.SetToEmpty();
	local.SetPort(((sockaddr_in*)buffer->destination)->sin_port);

	MutexLocker _(fLock);

	if ((buffer->msg_flags & MSG_BCAST) == 0) {
		UdpEndpoint* endpoint = _FindActiveEndpoint(*local, NULL,
			buffer->index);
		if (endpoint == NULL || !endpoint->IsDualStack())
			return B_NAME_NOT_FOUND;
		return _Deliver(endpoint, buffer);
	}

	EndpointTable::Iterator iterator = fActiveEndpoints.GetIterator();
	while (UdpEndpoint* endpoint = iterator.Next()) {
		if (endpoint->IsDualStack()
			&& endpoint->LocalAddress().EqualTo(*local, true)
			&& endpoint->PeerAddress().IsEmpty(true)
			&& (endpoint->socket->bound_to_device == 0
				|| endpoint->socket->bound_to_device == buffer->index)) {
			endpoint->StoreData(buffer);
		}
	}
	return B_OK;
}


status_t
UdpDomainSupport::DeliverError(status_t error, net_buffer* buffer)
{
	if ((buffer->msg_flags & (MSG_BCAST | MSG_MCAST)) != 0)
		return B_ERROR;

	MutexLocker _(fLock);

	// Forward the error to the socket
	UdpEndpoint* endpoint = _FindActiveEndpoint(buffer->source,
		buffer->destination);
	if (endpoint != NULL) {
		gSocketModule->notify(endpoint->Socket(), B_SELECT_ERROR, error);
		endpoint->NotifyOne();
	}

	gBufferModule->free(buffer);
	return B_OK;
}


status_t
UdpDomainSupport::BindEndpoint(UdpEndpoint *endpoint,
	const sockaddr *address)
{
	if (!AddressModule()->is_same_family(address))
		return EAFNOSUPPORT;

	MutexLocker _(fLock);

	if (endpoint->IsActive())
		return EINVAL;

	return _BindEndpoint(endpoint, address);
}


status_t
UdpDomainSupport::ConnectEndpoint(UdpEndpoint *endpoint,
	const sockaddr *address)
{
	MutexLocker _(fLock);

	if (endpoint->IsActive()) {
		fActiveEndpoints.Remove(endpoint);
		endpoint->SetActive(false);
	}

	if (address->sa_family == AF_UNSPEC) {
		// [Stevens-UNP1, p226]: specifying AF_UNSPEC requests a "disconnect",
		// so we reset the peer address:
		endpoint->PeerAddress().SetToEmpty();
		(*endpoint->PeerAddress())->sa_family = AF_UNSPEC;
	} else {
		if (!AddressModule()->is_same_family(address))
			return EAFNOSUPPORT;

		// consider destination address INADDR_ANY as INADDR_LOOPBACK
		sockaddr_storage _address;
		if (AddressModule()->is_empty_address(address, false)) {
			AddressModule()->get_loopback_address((sockaddr *)&_address);
			// for IPv4 and IPv6 the port is at the same offset
			((sockaddr_in&)_address).sin_port
				= ((sockaddr_in *)address)->sin_port;
			address = (sockaddr *)&_address;
		}

		status_t status = endpoint->PeerAddress().SetTo(address);
		if (status < B_OK)
			return status;
		struct net_route *routeToDestination
			= gDatalinkModule->get_route(fDomain, address);
		if (routeToDestination) {
			// stay bound to current local port, if any.
			uint16 port = endpoint->LocalAddress().Port();
			net_interface_address* sourceAddress
				= gDatalinkModule->select_source_address(routeToDestination,
					address);
			const sockaddr* source = sourceAddress != NULL
				? sourceAddress->local
				: routeToDestination->interface_address->local;
			status = endpoint->LocalAddress().SetTo(source);
			endpoint->LocalAddress().SetPort(port);
			if (sourceAddress != NULL)
				gDatalinkModule->put_interface_address(sourceAddress);
			gDatalinkModule->put_route(fDomain, routeToDestination);
			if (status < B_OK)
				return status;
		}
	}

	// we need to activate no matter whether or not we have just disconnected,
	// as calling connect() always triggers an implicit bind():
	status_t status = _BindEndpoint(endpoint, *endpoint->LocalAddress());
	if (status == B_OK)
		gSocketModule->set_connected(endpoint->Socket());
	return status;
}


status_t
UdpDomainSupport::UnbindEndpoint(UdpEndpoint *endpoint)
{
	MutexLocker _(fLock);

	if (endpoint->IsActive())
		fActiveEndpoints.Remove(endpoint);

	endpoint->SetActive(false);

	return B_OK;
}


/*!	Returns whether an endpoint of this domain is in the way of the \a endpoint
	of the other family, which is already bound: one of the two is an IPv6
	endpoint for any address that uses IPv4 as well.
*/
bool
UdpDomainSupport::IsPortShared(UdpEndpoint *endpoint)
{
	const int options = endpoint->Socket()->options;

	MutexLocker _(fLock);

	EndpointTable::Iterator iterator = fActiveEndpoints.GetIterator();
	while (UdpEndpoint* other = iterator.Next()) {
		if (other->LocalAddress().Port() != endpoint->LocalAddress().Port())
			continue;
		if (fDomain->family == AF_INET6 && (!other->IsDualStack()
				|| !other->LocalAddress().IsEmpty(false)))
			continue;

		// The same rules as in _Bind(): both need SO_REUSEADDR or
		// SO_REUSEPORT, but not necessarily the same one of them.
		const int otherOptions = other->Socket()->options;
		if ((options & (SO_REUSEADDR | SO_REUSEPORT)) == 0
			|| (otherOptions & (SO_REUSEADDR | SO_REUSEPORT)) == 0)
			return true;

		// If both are bound to any address, both need SO_REUSEPORT, unless the
		// other endpoint is connected to another peer. The peers cannot be the
		// same here: that of an endpoint in the IPv6 domain is an IPv6 address
		// (connecting to a mapped address moves the endpoint to the IPv4
		// domain, where _Bind() compares the peers).
		const bool otherConnected = !other->PeerAddress().IsEmpty(true);
		if (other->LocalAddress().IsEmpty(false)
			&& endpoint->LocalAddress().IsEmpty(false)
			&& !otherConnected
			&& ((options & SO_REUSEPORT) == 0
				|| (otherOptions & SO_REUSEPORT) == 0))
			return true;
	}

	return false;
}


void
UdpDomainSupport::DumpEndpoints() const
{
	kprintf("-------- UDP Domain %p ---------\n", this);
	kprintf("%10s %20s %20s %8s\n", "address", "local", "peer", "recv-q");

	EndpointTable::Iterator it = fActiveEndpoints.GetIterator();

	while (UdpEndpoint* endpoint = it.Next()) {
		endpoint->Dump();
	}
}


status_t
UdpDomainSupport::_BindEndpoint(UdpEndpoint *endpoint,
	const sockaddr *address)
{
	if (AddressModule()->get_port(address) == 0)
		return _BindToEphemeral(endpoint, address);

	return _Bind(endpoint, address);
}


status_t
UdpDomainSupport::_Bind(UdpEndpoint *endpoint, const sockaddr *address)
{
	// ports below 1024 are for root, as for TCP (airos-works/haiku#130)
	uint16 port = ntohs(AddressModule()->get_port(address));
	if (port != 0 && port < 1024 && geteuid() != 0)
		return B_PERMISSION_DENIED;

	int socketOptions = endpoint->Socket()->options;

	EndpointTable::Iterator it = fActiveEndpoints.GetIterator();

	// Iterate over all active UDP-endpoints and check if the requested bind
	// is allowed (see figure 22.24 in [Stevens - TCP2, p735]):
	TRACE_DOMAIN("CheckBindRequest() for %s...", AddressString(fDomain,
		address, true).Data());

	while (it.HasNext()) {
		UdpEndpoint *otherEndpoint = it.Next();

		TRACE_DOMAIN("  ...checking endpoint %p (port=%u)...", otherEndpoint,
			ntohs(otherEndpoint->LocalAddress().Port()));

		if (otherEndpoint->LocalAddress().EqualPorts(address)) {
			// check for broadcast address (apply to IPv4 only)
			if ((fDomain->address_module->flags & NET_ADDRESS_MODULE_FLAG_BROADCAST_ADDRESS) != 0
				&& ((const sockaddr_in *)address)->sin_addr.s_addr == htonl(INADDR_BROADCAST)) {
					return EADDRNOTAVAIL;
			}

			// port is already bound, SO_REUSEADDR or SO_REUSEPORT is required:
			if ((otherEndpoint->Socket()->options
					& (SO_REUSEADDR | SO_REUSEPORT)) == 0
				|| (socketOptions & (SO_REUSEADDR | SO_REUSEPORT)) == 0)
				return EADDRINUSE;

			// if both addresses are the same, SO_REUSEPORT is required --
			// unless the other endpoint is connected, and we are not
			// connected to the same peer: an incoming datagram goes to the
			// endpoint that matches its source first, so the other endpoint
			// keeps getting all of its peer's datagrams. This is how a server
			// hands a connected socket to a client and binds a fresh one for
			// the next (iperf3 does this for parallel streams). Two endpoints
			// connected to the same peer from the same address would take
			// each other's datagrams, so that still needs SO_REUSEPORT.
			const bool otherConnected
				= !otherEndpoint->PeerAddress().IsEmpty(true);
			const bool samePeer = otherConnected
				&& otherEndpoint->PeerAddress().EqualTo(
					*endpoint->PeerAddress(), true);
			if (otherEndpoint->LocalAddress().EqualTo(address, false)
				&& (!otherConnected || samePeer)
				&& ((otherEndpoint->Socket()->options & SO_REUSEPORT) == 0
					|| (socketOptions & SO_REUSEPORT) == 0))
				return EADDRINUSE;
		}
	}

	return _FinishBind(endpoint, address);
}


status_t
UdpDomainSupport::_BindToEphemeral(UdpEndpoint *endpoint,
	const sockaddr *address)
{
	SocketAddressStorage newAddress(AddressModule());
	status_t status = newAddress.SetTo(address);
	if (status < B_OK)
		return status;

	uint16 allocedPort = _GetNextEphemeral();
	if (allocedPort == 0)
		return ENOBUFS;

	newAddress.SetPort(htons(allocedPort));

	return _FinishBind(endpoint, *newAddress);
}


status_t
UdpDomainSupport::_FinishBind(UdpEndpoint *endpoint, const sockaddr *address)
{
	status_t status = endpoint->next->module->bind(endpoint->next, address);
	if (status < B_OK)
		return status;

	fActiveEndpoints.Insert(endpoint);
	endpoint->SetActive(true);

	return B_OK;
}


UdpEndpoint *
UdpDomainSupport::_FindActiveEndpoint(const sockaddr *ourAddress,
	const sockaddr *peerAddress, uint32 index)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	TRACE_DOMAIN("finding Endpoint for %s <- %s",
		AddressString(fDomain, ourAddress, true).Data(),
		AddressString(fDomain, peerAddress, true).Data());

	UdpEndpoint* endpoint = fActiveEndpoints.Lookup(
		std::make_pair(ourAddress, peerAddress));

	// Make sure the bound_to_device constraint is fulfilled
	while (endpoint != NULL && endpoint->socket->bound_to_device != 0
		&& index != 0 && endpoint->socket->bound_to_device != index) {
		endpoint = endpoint->HashTableLink();
		if (endpoint != NULL
			&& (!endpoint->LocalAddress().EqualTo(ourAddress, true)
				|| !endpoint->PeerAddress().EqualTo(peerAddress, true)))
			return NULL;
	}

	return endpoint;
}


status_t
UdpDomainSupport::_DemuxBroadcast(net_buffer* buffer)
{
	sockaddr* peerAddr = buffer->source;
	sockaddr* broadcastAddr = buffer->destination;
	uint16 incomingPort = AddressModule()->get_port(broadcastAddr);

	sockaddr* mask = NULL;
	if (buffer->interface_address != NULL)
		mask = (sockaddr*)buffer->interface_address->mask;

	TRACE_DOMAIN("_DemuxBroadcast(%p): mask %p\n", buffer, mask);

	EndpointTable::Iterator iterator = fActiveEndpoints.GetIterator();

	while (UdpEndpoint* endpoint = iterator.Next()) {
		TRACE_DOMAIN("  _DemuxBroadcast(): checking endpoint %s...",
			AddressString(fDomain, *endpoint->LocalAddress(), true).Data());

		if (endpoint->socket->bound_to_device != 0
			&& buffer->index != endpoint->socket->bound_to_device)
			continue;

		if (endpoint->LocalAddress().Port() != incomingPort) {
			// ports don't match, so we do not dispatch to this endpoint...
			continue;
		}

		if (!endpoint->PeerAddress().IsEmpty(true)) {
			// endpoint is connected to a specific destination, we check if
			// this datagram is from there:
			if (!endpoint->PeerAddress().EqualTo(peerAddr, true)) {
				// no, datagram is from another peer, so we do not dispatch to
				// this endpoint...
				continue;
			}
		}

		if (endpoint->LocalAddress().MatchMasked(broadcastAddr, mask)
			|| mask == NULL || endpoint->LocalAddress().IsEmpty(false)) {
			// address matches, dispatch to this endpoint:
			endpoint->StoreData(buffer);
		}
	}

	return B_OK;
}


status_t
UdpDomainSupport::_DemuxUnicast(net_buffer* buffer)
{
	TRACE_DOMAIN("_DemuxUnicast(%p)", buffer);

	const sockaddr* localAddress = buffer->destination;
	const sockaddr* peerAddress = buffer->source;

	// look for full (most special) match:
	UdpEndpoint* endpoint = _FindActiveEndpoint(localAddress, peerAddress,
		buffer->index);
	if (endpoint == NULL) {
		// look for endpoint matching local address & port:
		endpoint = _FindActiveEndpoint(localAddress, NULL, buffer->index);
		if (endpoint == NULL) {
			// look for endpoint matching peer address & port and local port:
			SocketAddressStorage local(AddressModule());
			local.SetToEmpty();
			local.SetPort(AddressModule()->get_port(localAddress));
			endpoint = _FindActiveEndpoint(*local, peerAddress, buffer->index);
			if (endpoint == NULL) {
				// last chance: look for endpoint matching local port only:
				endpoint = _FindActiveEndpoint(*local, NULL, buffer->index);
			}
		}
	}

	if (endpoint == NULL) {
		TRACE_DOMAIN("_DemuxUnicast(%p) - no matching endpoint found!", buffer);
		return B_NAME_NOT_FOUND;
	}

	return _Deliver(endpoint, buffer);
}


status_t
UdpDomainSupport::_Deliver(UdpEndpoint* endpoint, net_buffer* buffer)
{
	if (sPolicyModule != NULL) {
		net_socket* socket = endpoint->Socket();
		if (sPolicyModule->check_inbound(socket,
				gSocketModule->get_owner(socket), buffer) != NET_POLICY_ALLOW) {
			// refused, or not decided yet: dropped (the sender tries again)
			gBufferModule->free(buffer);
			return B_OK;
		}
	}

	// A unicast datagram has a single recipient: hand the buffer itself to
	// the socket instead of a clone. Enqueue() only takes it on success.
	if (endpoint->Enqueue(buffer) != B_OK)
		gBufferModule->free(buffer);

	return B_OK;
}


uint16
UdpDomainSupport::_GetNextEphemeral()
{
	// The port must not be predictable (RFC 6056): whoever knows it can forge
	// the reply to a DNS query, for instance. If the random one is in use, try
	// another, and only look at them in order once that failed many times.
	const uint32 count = kLast - kFirst + 1;
	for (int i = 0; i < 32; i++) {
		uint16 port = kFirst + secure_get_random<uint32>() % count;
		if (_EndpointWithPort(htons(port)) == NULL)
			return port;
	}

	uint16 curr = kFirst + secure_get_random<uint32>() % count;

	// TODO: a free list could be used to avoid the impact of these two
	//        nested loops most of the time... let's see how bad this really is
	for (uint32 i = 0; i < count;
			i++, curr = (curr < kLast) ? (curr + 1) : kFirst) {
		TRACE_DOMAIN("  _GetNextEphemeral(): trying port %hu...", curr);

		if (_EndpointWithPort(htons(curr)) == NULL) {
			TRACE_DOMAIN("  _GetNextEphemeral(): ...using port %hu", curr);
			return curr;
		}
	}

	return 0;
}


UdpEndpoint *
UdpDomainSupport::_EndpointWithPort(uint16 port) const
{
	EndpointTable::Iterator it = fActiveEndpoints.GetIterator();

	while (it.HasNext()) {
		UdpEndpoint *endpoint = it.Next();
		if (endpoint->LocalAddress().Port() == port)
			return endpoint;
	}

	return NULL;
}


// #pragma mark -


UdpEndpointManager::UdpEndpointManager()
{
	mutex_init(&fLock, "UDP endpoints");
	fStatus = B_OK;
}


UdpEndpointManager::~UdpEndpointManager()
{
	mutex_destroy(&fLock);
}


status_t
UdpEndpointManager::InitCheck() const
{
	return fStatus;
}


int
UdpEndpointManager::DumpEndpoints(int argc, char *argv[])
{
	UdpDomainList::Iterator it = sUdpEndpointManager->fDomains.GetIterator();

	kprintf("===== UDP domain manager %p =====\n", sUdpEndpointManager);

	while (it.HasNext())
		it.Next()->DumpEndpoints();

	return 0;
}


// #pragma mark - inbound


struct DomainSupportDelete
{
	inline void operator()(UdpDomainSupport* object)
	{
		if (object != NULL)
			sUdpEndpointManager->FreeEndpoint(object);
	}
};


struct DomainSupportDeleter
	: BPrivate::AutoDeleter<UdpDomainSupport, DomainSupportDelete>
{
	DomainSupportDeleter(UdpDomainSupport* object)
		: BPrivate::AutoDeleter<UdpDomainSupport, DomainSupportDelete>(object)
	{}
};


status_t
UdpEndpointManager::ReceiveData(net_buffer *buffer)
{
	TRACE_EPM("ReceiveData(%p [%" B_PRIu32 " bytes])", buffer, buffer->size);

	UdpDomainSupport* domainSupport = _GetDomainSupport(buffer);
	if (domainSupport == NULL) {
		// we don't instantiate domain supports in the receiving path, as
		// we are only interested in delivering data to existing sockets.
		return B_ERROR;
	}
	DomainSupportDeleter deleter(domainSupport);

	status_t status = Deframe(buffer);
	if (status != B_OK) {
		return status;
	}

	// On success, a unicast buffer belongs to the socket queue and may
	// already have been read and freed, so decide this before the demux.
	const bool broadcast = (buffer->msg_flags & MSG_BCAST) != 0;

	status = domainSupport->DemuxIncomingBuffer(buffer);
	if (domainSupport->Domain()->family == AF_INET
		&& (status != B_OK || broadcast)) {
		// IPv6 sockets may receive it, too
		DomainSupportDeleter ipv6Support(GetSupport(AF_INET6));
		if (ipv6Support.IsSet()
			&& ipv6Support->DemuxDualStack(buffer) == B_OK)
			status = B_OK;
	}
	if (status != B_OK) {
		TRACE_EPM("  ReceiveData(): no endpoint.");
		// Send port unreachable error
		domainSupport->Domain()->module->error_reply(NULL, buffer,
			B_NET_ERROR_UNREACH_PORT, NULL);
		return B_ERROR;
	}

	// Broadcast delivery cloned the buffer for each socket.
	if (broadcast)
		gBufferModule->free(buffer);
	return B_OK;
}


status_t
UdpEndpointManager::ReceiveError(status_t error, net_buffer* buffer)
{
	TRACE_EPM("ReceiveError(code %" B_PRIx32 " %p [%" B_PRIu32 " bytes])",
		error, buffer, buffer->size);

	// We only really need the port information
	if (buffer->size < 4)
		return B_BAD_VALUE;

	UdpDomainSupport* domainSupport = _GetDomainSupport(buffer);
	if (domainSupport == NULL) {
		// we don't instantiate domain supports in the receiving path, as
		// we are only interested in delivering data to existing sockets.
		return B_ERROR;
	}
	DomainSupportDeleter deleter(domainSupport);

	// Deframe the buffer manually, as we usually only get 8 bytes from the
	// original packet
	udp_header header;
	if (gBufferModule->read(buffer, 0, &header,
			std::min((size_t)buffer->size, sizeof(udp_header))) != B_OK) {
		return B_BAD_VALUE;
	}

	// The interface address may be NULL here (for example for errors
	// caused by broadcast or multicast packets), so use the domain we
	// already found the domain support for.
	net_domain* domain = domainSupport->Domain();
	if (domain == NULL)
		return B_ERROR;
	net_address_module_info* addressModule = domain->address_module;

	SocketAddress source(addressModule, buffer->source);
	SocketAddress destination(addressModule, buffer->destination);

	source.SetPort(header.source_port);
	destination.SetPort(header.destination_port);

	error = domainSupport->DeliverError(error, buffer);
	return error;
}


status_t
UdpEndpointManager::Deframe(net_buffer* buffer)
{
	TRACE_EPM("Deframe(%p [%" B_PRIu32 " bytes])", buffer, buffer->size);

	NetBufferHeaderReader<udp_header> bufferHeader(buffer);
	if (bufferHeader.Status() != B_OK)
		return bufferHeader.Status();

	udp_header& header = bufferHeader.Data();

	net_domain* domain = _GetDomain(buffer);
	if (domain == NULL) {
		TRACE_EPM("  Deframe(): UDP packed dropped as there was no domain "
			"specified (interface address %p).", buffer->interface_address);
		return B_BAD_VALUE;
	}
	net_address_module_info* addressModule = domain->address_module;

	SocketAddress source(addressModule, buffer->source);
	SocketAddress destination(addressModule, buffer->destination);

	source.SetPort(header.source_port);
	destination.SetPort(header.destination_port);

	TRACE_EPM("  Deframe(): data from %s to %s", source.AsString(true).Data(),
		destination.AsString(true).Data());

	uint16 udpLength = ntohs(header.udp_length);
	if (udpLength < sizeof(udp_header) || udpLength > buffer->size) {
		TRACE_EPM("  Deframe(): bad length %hu (buffer size %"
			B_PRIu32 ").", udpLength, buffer->size);
		return B_MISMATCHED_VALUES;
	}

	if (buffer->size > udpLength)
		gBufferModule->trim(buffer, udpLength);

	if (header.udp_checksum == 0 && domain->family == AF_INET6) {
		// RFC 8200 section 8.1: unlike IPv4, UDP checksums are not optional
		// in IPv6; packets with a zero checksum must be discarded.
		TRACE_EPM("  Deframe(): dropping zero-checksum IPv6 UDP packet.");
		return B_BAD_DATA;
	}

	if (header.udp_checksum != 0 && (buffer->buffer_flags & NET_BUFFER_L4_CHECKSUM_VALID) == 0) {
		// check UDP-checksum (simulating a so-called "pseudo-header"):
		uint16 sum = Checksum::PseudoHeader(addressModule, gBufferModule,
			buffer, IPPROTO_UDP);
		if (sum != 0) {
			TRACE_EPM("  Deframe(): bad checksum 0x%hx.", sum);
			return B_BAD_VALUE;
		}
	}

	// remove UDP-header from buffer before passing it on
	return gBufferModule->remove_header(buffer, sizeof(udp_header));
}


UdpDomainSupport *
UdpEndpointManager::OpenEndpoint(net_domain *domain)
{
	MutexLocker _(fLock);

	return _GetDomainSupport(domain, true);
}


status_t
UdpEndpointManager::FreeEndpoint(UdpDomainSupport *domain)
{
	MutexLocker _(fLock);

	if (domain->Put()) {
		fDomains.Remove(domain);
		delete domain;
	}

	return B_OK;
}


/*!	Returns the domain support for the \a family with a reference to be released
	with FreeEndpoint(), or NULL if there is none.
*/
UdpDomainSupport *
UdpEndpointManager::GetSupport(int family)
{
	MutexLocker _(fLock);

	return _GetDomainSupport(gStackModule->get_domain(family), false);
}


// #pragma mark -


inline net_domain*
UdpEndpointManager::_GetDomain(net_buffer* buffer)
{
	if (buffer->interface_address != NULL)
		return buffer->interface_address->domain;

	return gStackModule->get_domain(buffer->destination->sa_family);
}


UdpDomainSupport*
UdpEndpointManager::_GetDomainSupport(net_domain* domain, bool create)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	if (domain == NULL)
		return NULL;

	// TODO convert this into a Hashtable or install per-domain
	//      receiver handlers that forward the requests to the
	//      appropriate DemuxIncomingBuffer(). For instance, while
	//      being constructed UdpDomainSupport could call
	//      register_domain_receiving_protocol() with the right
	//      family.
	UdpDomainList::Iterator iterator = fDomains.GetIterator();
	while (UdpDomainSupport* domainSupport = iterator.Next()) {
		if (domainSupport->Domain() == domain) {
			domainSupport->Ref();
			return domainSupport;
		}
	}

	if (!create)
		return NULL;

	UdpDomainSupport* domainSupport
		= new (std::nothrow) UdpDomainSupport(domain);
	if (domainSupport == NULL || domainSupport->Init() < B_OK) {
		delete domainSupport;
		return NULL;
	}

	fDomains.Add(domainSupport);
	domainSupport->Ref();
	return domainSupport;
}


/*!	Retrieves the UdpDomainSupport object responsible for this buffer, if the
	domain can be determined. This is only successful if the domain support is
	already existing, ie. there must already be an endpoint for the domain.
*/
UdpDomainSupport*
UdpEndpointManager::_GetDomainSupport(net_buffer* buffer)
{
	MutexLocker _(fLock);

	return _GetDomainSupport(_GetDomain(buffer), false);
}


// #pragma mark -


UdpEndpoint::UdpEndpoint(net_socket *socket)
	:
	DatagramSocket<>("udp endpoint", socket),
	fManager(NULL),
	fActive(false),
	fFlags(0)
{
	mutex_init(&fBindLock, "udp bind");
	fDomains[0] = fDomains[1] = NULL;
}


UdpEndpoint::~UdpEndpoint()
{
	mutex_destroy(&fBindLock);
}


/*!	Returns the domain for the \a address, which is not the domain of the
	endpoint if an IPv6 socket uses IPv4 without being bound to it.
*/
net_domain*
UdpEndpoint::_DomainOf(const sockaddr* address) const
{
	if (address->sa_family == AF_INET && IsDualStack())
		return gStackModule->get_domain(AF_INET);
	return Domain();
}


/*!	Lets the endpoint use the domain of the given \a family. The endpoint must
	not be active, and fBindLock must be held.
*/
bool
UdpEndpoint::_SetFamily(int family)
{
	for (int i = 0; i < 2; i++) {
		if (fDomains[i] != NULL && fDomains[i]->Domain()->family == family) {
			fManager = fDomains[i];
			fDomain = fManager->Domain();
			return true;
		}
	}
	return false;
}


/*!	Like _SetFamily(), but keeps the port the endpoint is bound to. */
status_t
UdpEndpoint::_SwitchFamily(int family)
{
	if (Domain()->family == family)
		return B_OK;

	// An address the program asked for cannot be used with the other family.
	// (One that was filled in by a previous connect() doesn't matter.)
	if ((fFlags & FLAG_BOUND_TO_IPV4) != 0
		|| (!LocalAddress().IsEmpty(false) && PeerAddress().IsEmpty(true)))
		return EADDRNOTAVAIL;

	const uint16 port = LocalAddress().Port();
	fManager->UnbindEndpoint(this);
	if (!_SetFamily(family))
		return EAFNOSUPPORT;

	PeerAddress().SetToEmpty();
	SocketAddressStorage address(AddressModule());
	address.SetToEmpty();
	address.SetPort(port);
	return _Bind(*address);
}


status_t
UdpEndpoint::_Bind(const sockaddr *address)
{
	const bool ephemeral = AddressModule()->get_port(address) == 0;
	status_t status = B_OK;

	for (int i = 0; i < kMaxBindRetries; i++) {
		status = fManager->BindEndpoint(this, address);
		if (status != B_OK)
			break;

		// An IPv6 endpoint that uses IPv4 as well also needs the IPv4 port.
		// The domains are never locked at the same time. As the endpoint can
		// be found in its own domain before we look at the other, at least
		// one of two endpoints competing for the port notices.
		UdpDomainSupport* other = NULL;
		if (Domain()->family == AF_INET)
			other = sUdpEndpointManager->GetSupport(AF_INET6);
		else if (IsDualStack() && LocalAddress().IsEmpty(false))
			other = sUdpEndpointManager->GetSupport(AF_INET);

		bool shared = false;
		if (other != NULL) {
			shared = other->IsPortShared(this);
			sUdpEndpointManager->FreeEndpoint(other);
		}
		if (!shared)
			return B_OK;

		fManager->UnbindEndpoint(this);
		status = EADDRINUSE;
		if (!ephemeral)
			break;
	}

	// not bound anymore, in case this was called to switch the family
	fSocket->address.ss_len = 0;
	return status;
}


// #pragma mark - activation


status_t
UdpEndpoint::Bind(const sockaddr *address)
{
	TRACE_EP("Bind(%s)", AddressString(Domain(), address, true).Data());
	MutexLocker _(fBindLock);

	if (IsActive())
		return EINVAL;

	if (fSocket->family == AF_INET6) {
		// IPV6_V6ONLY cannot be changed anymore once the socket is bound
		int v6Only = 1;
		int length = sizeof(v6Only);
		next->module->getsockopt(next, IPPROTO_IPV6, IPV6_V6ONLY, &v6Only,
			&length);
		fFlags &= ~(FLAG_DUAL_STACK | FLAG_BOUND_TO_IPV4);
		if (v6Only == 0) {
			fFlags |= FLAG_DUAL_STACK;
			if (address->sa_family == AF_INET)
				fFlags |= FLAG_BOUND_TO_IPV4;
		}
		if (!_SetFamily(address->sa_family))
			return EAFNOSUPPORT;
	}

	return _Bind(address);
}


status_t
UdpEndpoint::Unbind(sockaddr *address)
{
	TRACE_EP("Unbind()");
	MutexLocker _(fBindLock);
	return fManager->UnbindEndpoint(this);
}


status_t
UdpEndpoint::Connect(const sockaddr *address)
{
	TRACE_EP("Connect(%s)", AddressString(Domain(), address, true).Data());
	MutexLocker _(fBindLock);

	if (IsDualStack() && address->sa_family != AF_UNSPEC) {
		status_t status = _SwitchFamily(address->sa_family);
		if (status != B_OK)
			return status;
	}

	status_t status = fManager->ConnectEndpoint(this, address);
	if (status != B_OK || address->sa_family != AF_UNSPEC
		|| !IsDualStack() || Domain()->family != AF_INET
		|| (fFlags & FLAG_BOUND_TO_IPV4) != 0)
		return status;

	// disconnected: both families can be used again
	const uint16 port = LocalAddress().Port();
	fManager->UnbindEndpoint(this);
	_SetFamily(AF_INET6);

	SocketAddressStorage any(AddressModule());
	any.SetToEmpty();
	any.SetPort(port);
	return _Bind(*any);
}


status_t
UdpEndpoint::Shutdown(int direction)
{
	TRACE_EP("Shutdown()");
	AutoLocker _(fLock);

	if (!IsActive())
		return ENOTCONN;

	if (direction == SHUT_RD || direction == SHUT_RDWR)
		fFlags |= FLAG_NO_RECEIVE;
	if (direction == SHUT_WR || direction == SHUT_RDWR)
		fFlags |= FLAG_NO_SEND;
	return B_OK;
}


status_t
UdpEndpoint::Open()
{
	TRACE_EP("Open()");

	AutoLocker _(fLock);

	status_t status = ProtocolSocket::Open();
	if (status < B_OK)
		return status;

	fManager = sUdpEndpointManager->OpenEndpoint(Domain());
	if (fManager == NULL)
		return EAFNOSUPPORT;

	fDomains[0] = fManager;
	if (fSocket->family == AF_INET6) {
		// may stay NULL without IPv4
		fDomains[1] = sUdpEndpointManager->OpenEndpoint(
			gStackModule->get_domain(AF_INET));
	}

	return B_OK;
}


status_t
UdpEndpoint::Close()
{
	TRACE_EP("Close()");
	MutexLocker _(fLock);
	fSocket->error = EBADF;
	WakeAll();
	return B_OK;
}


status_t
UdpEndpoint::Free()
{
	TRACE_EP("Free()");
	MutexLocker _(fBindLock);
	fManager->UnbindEndpoint(this);

	for (int i = 0; i < 2; i++) {
		if (fDomains[i] != NULL)
			sUdpEndpointManager->FreeEndpoint(fDomains[i]);
	}
	return B_OK;
}


// #pragma mark - outbound


status_t
UdpEndpoint::SendRoutedData(net_buffer *buffer, net_route *route)
{
	TRACE_EP("SendRoutedData(%p [%" B_PRIu32 " bytes], %p)", buffer,
		buffer->size, route);

	if (buffer->size > (0xffff - sizeof(udp_header)))
		return EMSGSIZE;
	if ((fFlags & FLAG_NO_SEND) != 0)
		return EPIPE;
	status_t status = fSocket->error;
	fSocket->error = 0;
	if (status != B_OK)
		return status;

	if (sPolicyModule != NULL) {
		// A program sending waits a little for the answer: one the decider
		// knows at once then costs no lost datagram (a DNS query lost would
		// cost seconds until the resolver asks again).
		switch (sPolicyModule->check_outbound(fSocket,
				team_get_current_team_id(), buffer->source,
				buffer->destination,
				gStackModule->is_syscall() ? UDP_POLICY_WAIT : 0)) {
			case NET_POLICY_ALLOW:
				break;
			case NET_POLICY_DENY:
				return B_NOT_ALLOWED;
			case NET_POLICY_PENDING:
				// not decided yet: dropped as if lost on the way, and
				// asked about again when the program sends again
				gBufferModule->free(buffer);
				return B_OK;
		}
	}

	buffer->protocol = IPPROTO_UDP;

	// add and fill UDP-specific header:
	NetBufferPrepend<udp_header> header(buffer);
	if (header.Status() < B_OK)
		return header.Status();

	net_address_module_info* addressModule
		= _DomainOf(buffer->destination)->address_module;
	header->source_port = addressModule->get_port(buffer->source);
	header->destination_port = addressModule->get_port(buffer->destination);
	header->udp_length = htons(buffer->size);
		// the udp-header is already included in the buffer-size
	header->udp_checksum = 0;

	header.Sync();

	uint16 calculatedChecksum = Checksum::PseudoHeader(addressModule,
		gBufferModule, buffer, IPPROTO_UDP);
	if (calculatedChecksum == 0)
		calculatedChecksum = 0xffff;

	*UDPChecksumField(buffer) = calculatedChecksum;
	buffer->buffer_flags |= NET_BUFFER_L4_CHECKSUM_VALID;

	return next->module->send_routed_data(next, route, buffer);
}


status_t
UdpEndpoint::SendData(net_buffer *buffer)
{
	TRACE_EP("SendData(%p [%" B_PRIu32 " bytes])", buffer, buffer->size);

	if ((fFlags & FLAG_NO_SEND) != 0)
		return EPIPE;
	status_t status = fSocket->error;
	fSocket->error = 0;
	if (status != B_OK)
		return status;

	net_domain* domain = Domain();
	if (buffer->destination->sa_family != domain->family
		&& fSocket->family == AF_INET6) {
		if (!IsDualStack())
			return EAFNOSUPPORT;

		// Only a socket that isn't bound to an address can use both families
		if (domain->family != AF_INET6)
			return ENETUNREACH;
		if (!domain->address_module->is_empty_address(buffer->source, false))
			return EADDRNOTAVAIL;

		domain = _DomainOf(buffer->destination);
		const uint16 port = AddressModule()->get_port(buffer->source);
		domain->address_module->set_to_empty_address(buffer->source);
		domain->address_module->set_port(buffer->source, port);
	}
	net_address_module_info* addressModule = domain->address_module;

	// As in Connect(), consider destination address INADDR_ANY as
	// INADDR_LOOPBACK (Linux does the same).
	const uint16 port = addressModule->get_port(buffer->destination);
	if (port != 0
		&& addressModule->is_empty_address(buffer->destination, false)) {
		addressModule->get_loopback_address(buffer->destination);
		addressModule->set_port(buffer->destination, port);
	}

	return gDatalinkModule->send_data(this, domain, buffer);
}


ssize_t
UdpEndpoint::SendAvailable()
{
	ssize_t bytes = fSocket->send.buffer_size;
	if ((fFlags & FLAG_NO_SEND) != 0)
		bytes = EPIPE;
	return bytes;
}


// #pragma mark - inbound


ssize_t
UdpEndpoint::BytesAvailable()
{
	ssize_t bytes = AvailableData();
	if ((fFlags & FLAG_NO_RECEIVE) != 0)
		bytes = ESHUTDOWN;
	TRACE_EP("BytesAvailable(): %ld", bytes);
	return bytes;
}


status_t
UdpEndpoint::FetchData(size_t numBytes, uint32 flags, net_buffer **_buffer)
{
	TRACE_EP("FetchData(%" B_PRIuSIZE ", 0x%" B_PRIx32 ")", numBytes, flags);
	if ((fFlags & FLAG_NO_RECEIVE) != 0) {
		*_buffer = NULL;
		return B_OK;
	}

	status_t status = Dequeue(flags, _buffer);
	TRACE_EP("  FetchData(): returned from fifo status: %s", strerror(status));
	if (status != B_OK)
		return status;

	TRACE_EP("  FetchData(): returns buffer with %" B_PRIu32 " bytes",
		(*_buffer)->size);
	return B_OK;
}


status_t
UdpEndpoint::StoreData(net_buffer *buffer)
{
	TRACE_EP("StoreData(%p [%" B_PRIu32 " bytes])", buffer, buffer->size);

	return EnqueueClone(buffer);
}


status_t
UdpEndpoint::DeliverData(net_buffer *_buffer)
{
	TRACE_EP("DeliverData(%p [%" B_PRIu32 " bytes])", _buffer, _buffer->size);

	// The network layer hands a multicast datagram to every socket that
	// joined its group on the interface, as it knows nothing of ports. The
	// datagram is for this socket only if it is bound to the port the
	// datagram was sent to, and either to the group's address or to none.
	{
		NetBufferHeaderReader<udp_header> bufferHeader(_buffer);
		if (bufferHeader.Status() != B_OK)
			return bufferHeader.Status();

		if (!IsActive()
			|| LocalAddress().Port() != bufferHeader.Data().destination_port
			|| (!LocalAddress().IsEmpty(false)
				&& (_buffer->destination->sa_family != Domain()->family
					|| !LocalAddress().EqualTo(_buffer->destination,
						false)))) {
			return B_OK;
		}
	}

	net_buffer *buffer = gBufferModule->clone(_buffer, false);
	if (buffer == NULL)
		return B_NO_MEMORY;

	status_t status = sUdpEndpointManager->Deframe(buffer);
	if (status < B_OK) {
		gBufferModule->free(buffer);
		return status;
	}

	return Enqueue(buffer);
}


void
UdpEndpoint::Dump() const
{
	char local[64];
	LocalAddress().AsString(local, sizeof(local), true);
	char peer[64];
	PeerAddress().AsString(peer, sizeof(peer), true);

	kprintf("%p %20s %20s %8lu\n", this, local, peer, fCurrentBytes);
}


// #pragma mark - protocol interface

static const size_t kDefaultReceiveBufferSize = 128 * 1024;


net_protocol *
udp_init_protocol(net_socket *socket)
{
	socket->protocol = IPPROTO_UDP;
	// The generic 64 KB default holds a single large datagram: anything that
	// arrives before the reader picked it up is dropped. Linux defaults to
	// about 208 KB for the same reason.
	if (socket->receive.buffer_size < kDefaultReceiveBufferSize)
		socket->receive.buffer_size = kDefaultReceiveBufferSize;

	UdpEndpoint *endpoint = new (std::nothrow) UdpEndpoint(socket);
	if (endpoint == NULL || endpoint->InitCheck() < B_OK) {
		delete endpoint;
		return NULL;
	}

	return endpoint;
}


status_t
udp_uninit_protocol(net_protocol *protocol)
{
	delete (UdpEndpoint *)protocol;
	return B_OK;
}


status_t
udp_open(net_protocol *protocol)
{
	return ((UdpEndpoint *)protocol)->Open();
}


status_t
udp_close(net_protocol *protocol)
{
	return ((UdpEndpoint *)protocol)->Close();
}


status_t
udp_free(net_protocol *protocol)
{
	status_t status = ((UdpEndpoint *)protocol)->Free();

	// Let the network layer drop what it keeps for the socket, such as its
	// multicast groups: the protocols are uninitialized from the top, so
	// this endpoint is gone before the layer below is.
	protocol->next->module->free(protocol->next);

	return status;
}


status_t
udp_connect(net_protocol *protocol, const struct sockaddr *address)
{
	return ((UdpEndpoint *)protocol)->Connect(address);
}


status_t
udp_accept(net_protocol *protocol, struct net_socket **_acceptedSocket)
{
	return B_NOT_SUPPORTED;
}


status_t
udp_control(net_protocol *protocol, int level, int option, void *value,
	size_t *_length)
{
	return protocol->next->module->control(protocol->next, level, option,
		value, _length);
}


status_t
udp_getsockopt(net_protocol *protocol, int level, int option, void *value,
	int *length)
{
	return protocol->next->module->getsockopt(protocol->next, level, option,
		value, length);
}


status_t
udp_setsockopt(net_protocol *protocol, int level, int option,
	const void *value, int length)
{
	return protocol->next->module->setsockopt(protocol->next, level, option,
		value, length);
}


status_t
udp_bind(net_protocol *protocol, const struct sockaddr *address)
{
	return ((UdpEndpoint *)protocol)->Bind(address);
}


status_t
udp_unbind(net_protocol *protocol, struct sockaddr *address)
{
	return ((UdpEndpoint *)protocol)->Unbind(address);
}


status_t
udp_listen(net_protocol *protocol, int count)
{
	return B_NOT_SUPPORTED;
}


status_t
udp_shutdown(net_protocol *protocol, int direction)
{
	return ((UdpEndpoint *)protocol)->Shutdown(direction);
}


status_t
udp_send_routed_data(net_protocol *protocol, struct net_route *route,
	net_buffer *buffer)
{
	return ((UdpEndpoint *)protocol)->SendRoutedData(buffer, route);
}


status_t
udp_send_data(net_protocol *protocol, net_buffer *buffer)
{
	return ((UdpEndpoint *)protocol)->SendData(buffer);
}


ssize_t
udp_send_avail(net_protocol *protocol)
{
	return ((UdpEndpoint *)protocol)->SendAvailable();
}


status_t
udp_read_data(net_protocol *protocol, size_t numBytes, uint32 flags,
	net_buffer **_buffer)
{
	return ((UdpEndpoint *)protocol)->FetchData(numBytes, flags, _buffer);
}


ssize_t
udp_read_avail(net_protocol *protocol)
{
	return ((UdpEndpoint *)protocol)->BytesAvailable();
}


struct net_domain *
udp_get_domain(net_protocol *protocol)
{
	return protocol->next->module->get_domain(protocol->next);
}


size_t
udp_get_mtu(net_protocol *protocol, const struct sockaddr *address)
{
	return protocol->next->module->get_mtu(protocol->next, address);
}


status_t
udp_receive_data(net_buffer *buffer)
{
	return sUdpEndpointManager->ReceiveData(buffer);
}


status_t
udp_deliver_data(net_protocol *protocol, net_buffer *buffer)
{
	return ((UdpEndpoint *)protocol)->DeliverData(buffer);
}


status_t
udp_error_received(net_error error, net_error_data* errorData, net_buffer* buffer)
{
	status_t notifyError = B_OK;

	switch (error) {
		case B_NET_ERROR_UNREACH_NET:
			notifyError = ENETUNREACH;
			break;
		case B_NET_ERROR_UNREACH_HOST:
		case B_NET_ERROR_UNREACH_SOURCE_FAIL:
		case B_NET_ERROR_UNREACH_NET_UNKNOWN:
		case B_NET_ERROR_UNREACH_HOST_UNKNOWN:
		case B_NET_ERROR_UNREACH_ISOLATED:
		case B_NET_ERROR_UNREACH_NET_TOS:
		case B_NET_ERROR_UNREACH_HOST_TOS:
		case B_NET_ERROR_UNREACH_HOST_PRECEDENCE:
		case B_NET_ERROR_UNREACH_PRECEDENCE_CUTOFF:
		case B_NET_ERROR_TRANSIT_TIME_EXCEEDED:
			notifyError = EHOSTUNREACH;
			break;
		case B_NET_ERROR_UNREACH_PROTOCOL:
		case B_NET_ERROR_UNREACH_PORT:
		case B_NET_ERROR_UNREACH_NET_PROHIBITED:
		case B_NET_ERROR_UNREACH_HOST_PROHIBITED:
		case B_NET_ERROR_UNREACH_FILTER_PROHIBITED:
			notifyError = ECONNREFUSED;
			break;
		case B_NET_ERROR_MESSAGE_SIZE:
			notifyError = EMSGSIZE;
			break;
		case B_NET_ERROR_PARAMETER_PROBLEM:
		case B_NET_ERROR_UNREACH_BEYONDSCOPE:
			notifyError = ENOPROTOOPT;
			break;

		case B_NET_ERROR_QUENCH:
		default:
			// ignore them
			gBufferModule->free(buffer);
			return B_OK;
	}

	ASSERT(notifyError != B_OK);

	return sUdpEndpointManager->ReceiveError(notifyError, buffer);
}


status_t
udp_error_reply(net_protocol *protocol, net_buffer *cause, net_error error,
	net_error_data *errorData)
{
	return B_ERROR;
}


ssize_t
udp_process_ancillary_data_no_container(net_protocol *protocol,
	net_buffer* buffer, void *data, size_t dataSize)
{
	return protocol->next->module->process_ancillary_data_no_container(
		protocol->next, buffer, data, dataSize);
}


//	#pragma mark - module interface


static status_t
init_udp()
{
	status_t status;
	TRACE_EPM("init_udp()");

	sUdpEndpointManager = new (std::nothrow) UdpEndpointManager;
	if (sUdpEndpointManager == NULL)
		return B_NO_MEMORY;

	status = sUdpEndpointManager->InitCheck();
	if (status != B_OK)
		goto err1;

	status = gStackModule->register_domain_protocols(AF_INET, SOCK_DGRAM,
		IPPROTO_IP,
		"network/protocols/udp/v1",
		"network/protocols/ipv4/v1",
		NULL);
	if (status < B_OK)
		goto err1;
	status = gStackModule->register_domain_protocols(AF_INET6, SOCK_DGRAM,
		IPPROTO_IP,
		"network/protocols/udp/v1",
		"network/protocols/ipv6/v1",
		NULL);
	if (status < B_OK)
		goto err1;

	status = gStackModule->register_domain_protocols(AF_INET, SOCK_DGRAM,
		IPPROTO_UDP,
		"network/protocols/udp/v1",
		"network/protocols/ipv4/v1",
		NULL);
	if (status < B_OK)
		goto err1;
	status = gStackModule->register_domain_protocols(AF_INET6, SOCK_DGRAM,
		IPPROTO_UDP,
		"network/protocols/udp/v1",
		"network/protocols/ipv6/v1",
		NULL);
	if (status < B_OK)
		goto err1;

	status = gStackModule->register_domain_receiving_protocol(AF_INET,
		IPPROTO_UDP, "network/protocols/udp/v1");
	if (status < B_OK)
		goto err1;
	status = gStackModule->register_domain_receiving_protocol(AF_INET6,
		IPPROTO_UDP, "network/protocols/udp/v1");
	if (status < B_OK)
		goto err1;

	if (get_module(NET_POLICY_MODULE_NAME, (module_info**)&sPolicyModule)
			!= B_OK) {
		sPolicyModule = NULL;
	}

	add_debugger_command("udp_endpoints", UdpEndpointManager::DumpEndpoints,
		"lists all open UDP endpoints");

	return B_OK;

err1:
	// TODO: shouldn't unregister the protocols here?
	delete sUdpEndpointManager;

	TRACE_EPM("init_udp() fails with %" B_PRIx32 " (%s)", status,
		strerror(status));
	return status;
}


static status_t
uninit_udp()
{
	TRACE_EPM("uninit_udp()");
	remove_debugger_command("udp_endpoints",
		UdpEndpointManager::DumpEndpoints);
	if (sPolicyModule != NULL)
		put_module(NET_POLICY_MODULE_NAME);
	delete sUdpEndpointManager;
	return B_OK;
}


static status_t
udp_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init_udp();

		case B_MODULE_UNINIT:
			return uninit_udp();

		default:
			return B_ERROR;
	}
}


net_protocol_module_info sUDPModule = {
	{
		"network/protocols/udp/v1",
		0,
		udp_std_ops
	},
	NET_PROTOCOL_ATOMIC_MESSAGES,

	udp_init_protocol,
	udp_uninit_protocol,
	udp_open,
	udp_close,
	udp_free,
	udp_connect,
	udp_accept,
	udp_control,
	udp_getsockopt,
	udp_setsockopt,
	udp_bind,
	udp_unbind,
	udp_listen,
	udp_shutdown,
	udp_send_data,
	udp_send_routed_data,
	udp_send_avail,
	udp_read_data,
	udp_read_avail,
	udp_get_domain,
	udp_get_mtu,
	udp_receive_data,
	udp_deliver_data,
	udp_error_received,
	udp_error_reply,
	NULL,		// add_ancillary_data()
	NULL,		// process_ancillary_data()
	udp_process_ancillary_data_no_container,
	NULL,		// send_data_no_buffer()
	NULL		// read_data_no_buffer()
};

module_dependency module_dependencies[] = {
	{NET_STACK_MODULE_NAME, (module_info **)&gStackModule},
	{NET_BUFFER_MODULE_NAME, (module_info **)&gBufferModule},
	{NET_DATALINK_MODULE_NAME, (module_info **)&gDatalinkModule},
	{NET_SOCKET_MODULE_NAME, (module_info **)&gSocketModule},
	{}
};

module_info *modules[] = {
	(module_info *)&sUDPModule,
	NULL
};
