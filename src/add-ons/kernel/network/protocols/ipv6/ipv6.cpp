/*
 * Copyright 2006-2011, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Atis Elsts, the.kfx@gmail.com
 */


#include "ipv6_address.h"
#include "ipv6_utils.h"
#include "multicast.h"

#include <net_datalink.h>
#include <net_datalink_protocol.h>
#include <net_device.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <net_protocol.h>
#include <net_stack.h>
#include <NetBufferUtilities.h>
#include <ProtocolUtilities.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <StackOrHeapArray.h>
#include <util/atomic.h>
#include <util/AutoLock.h>
#include <util/list.h>
#include <util/Vector.h>
#include <util/DoublyLinkedList.h>
#include <util/MultiHashTable.h>

#include <netinet6/in6.h>
#include <netinet/ip6.h>
#include <netinet/icmp6.h>
#include <new>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <utility>


//#define TRACE_IPV6
#ifdef TRACE_IPV6
	#define TRACE(format, args...) \
		dprintf("IPv6 [%" B_PRIdBIGTIME "] " format "\n", system_time(), ##args)
	#define TRACE_SK(protocol, format, args...) \
		dprintf("IPv6 [%" B_PRIdBIGTIME "] %p " format "\n", system_time(), \
			protocol, ##args)
	#define TRACE_ONLY(x) x
#else
	#define TRACE(args...)
	#define TRACE_SK(args...)
	#define TRACE_ONLY(x)
#endif


#define MAX_HASH_FRAGMENTS 		64
	// slots in the fragment packet's hash
#define FRAGMENT_TIMEOUT		60000000LL
	// discard fragment after 60 seconds [RFC 2460]
#define MAX_FRAGMENT_PACKETS	512
	// packets being reassembled at the same time
#define MAX_FRAGMENT_MEMORY		(4 * 1024 * 1024)
	// new fragments are dropped while this many bytes are queued
#define FRAGMENT_OVERHEAD		256
	// estimated memory used by a fragment besides its data
#define MAX_FRAGMENTS_PER_PACKET	64
	// fragments kept for one reassembly context


struct IPv6Header {
	struct ip6_hdr header;

	uint8 ProtocolVersion() const { return header.ip6_vfc & IPV6_VERSION_MASK; }
	uint8 ServiceType() const { return ntohl(header.ip6_flow) >> 20;}
	uint16 PayloadLength() const { return ntohs(header.ip6_plen); }
	const in6_addr& Dst() const { return header.ip6_dst; }
	const in6_addr& Src() const { return header.ip6_src; }
	uint8 NextHeader() const { return header.ip6_nxt; }
	uint16 GetHeaderOffset(net_buffer* buffer, uint32 headerCode = ~0u) const;
};


typedef DoublyLinkedList<struct net_buffer,
	DoublyLinkedListCLink<struct net_buffer> > FragmentList;


// TODO: make common fragmentation interface for both address families
struct ipv6_packet_key {
	in6_addr	source;
	in6_addr	destination;
	// We use uint32 here due to the hash function
	uint32		id;
	uint32		protocol;
};


class FragmentPacket {
public:
								FragmentPacket(const ipv6_packet_key& key);
								~FragmentPacket();

			status_t			AddFragment(uint16 start, uint16 end,
									net_buffer* buffer, bool lastFragment);
			status_t			Reassemble(net_buffer* to);

			bool				IsComplete() const
									{ return fReceivedLastFragment
										&& fBytesLeft == 0; }

			const ipv6_packet_key& Key() const { return fKey; }
			net_timer&			Timer() { return fTimer; }
			FragmentPacket*&	HashTableLink() { return fNext; }
			bigtime_t			LastFragmentTime() const
									{ return fLastFragmentTime; }
			bool				HasOverlap() const { return fOverlap; }

	static	void				StaleTimer(struct net_timer* timer, void* data);
	static	void				DeleteRemoved(FragmentPacket* packet);

private:
			FragmentPacket*		fNext;
			struct ipv6_packet_key fKey;
			uint32				fIndex;
			bool				fReceivedLastFragment;
			bool				fOverlap;
			uint16				fLastFragmentEnd;
			int32				fBytesLeft;
			int32				fMemory;
			FragmentList		fFragments;
			uint32				fFragmentCount;
			bigtime_t			fLastFragmentTime;
			net_timer			fTimer;
};


struct FragmentHashDefinition {
	typedef ipv6_packet_key KeyType;
	typedef FragmentPacket ValueType;

	size_t HashKey(const KeyType& key) const
	{
		return jenkins_hashword((const uint32*)&key,
			sizeof(ipv6_packet_key) / sizeof(uint32), 0);
	}

	size_t Hash(ValueType* value) const
	{
		return HashKey(value->Key());
	}

	bool Compare(const KeyType& key, ValueType* value) const
	{
		const ipv6_packet_key& packetKey = value->Key();

		return packetKey.id == key.id
			&& packetKey.source == key.source
			&& packetKey.destination == key.destination
			&& packetKey.protocol == key.protocol;
	}

	ValueType*& GetLink(ValueType* value) const
	{
		return value->HashTableLink();
	}
};


typedef BOpenHashTable<FragmentHashDefinition, false, true> FragmentTable;


class RawSocket
	: public DoublyLinkedListLinkImpl<RawSocket>, public DatagramSocket<> {
public:
							RawSocket(net_socket* socket);

			void			Close();
};


typedef DoublyLinkedList<RawSocket> RawSocketList;

typedef MulticastGroupInterface<IPv6Multicast> IPv6GroupInterface;
typedef MulticastFilter<IPv6Multicast> IPv6MulticastFilter;

struct MulticastStateHash {
	typedef std::pair<const in6_addr*, uint32> KeyType;
	typedef IPv6GroupInterface ValueType;

	size_t HashKey(const KeyType &key) const;
	size_t Hash(ValueType* value) const
		{ return HashKey(std::make_pair(&value->Address(),
			value->Interface()->index)); }
	bool Compare(const KeyType &key, ValueType* value) const
		{ return value->Interface()->index == key.second
			&& value->Address() == *key.first; }
	bool CompareValues(ValueType* value1, ValueType* value2) const
		{ return value1->Interface()->index == value2->Interface()->index
			&& value1->Address() == value2->Address(); }
	ValueType*& GetLink(ValueType* value) const { return value->MulticastGroupsHashLink(); }
};


struct ipv6_protocol : net_protocol {
	ipv6_protocol()
		:
		raw(NULL),
		v6_only(true),
		ipv4(NULL),
		multicast_filter(this)
	{
	}

	~ipv6_protocol();

	RawSocket	*raw;
	bool		v6_only;
	net_protocol* ipv4;
		// for IPv4 on this socket, see get_ipv4_protocol()
	uint8		service_type;
	uint8		time_to_live;
	uint8		multicast_time_to_live;
	uint8		receive_hoplimit;
	uint8		receive_pktinfo;
	bool		multicast_loopback;
	uint32		multicast_interface;
		// for IPV6_MULTICAST_IF, the index of the interface, or 0 if not set

	IPv6MulticastFilter multicast_filter;
};


static const int kDefaultTTL = IPV6_DEFHLIM;
static const int kDefaultMulticastTTL = 1;
static const bool kDefaultMulticastLoopback = true;


extern net_protocol_module_info gIPv6Module;
	// we need this in ipv6_std_ops() for registering the AF_INET6 domain

net_stack_module_info* gStackModule;
net_buffer_module_info* gBufferModule;

static struct net_domain* sDomain;
static net_datalink_module_info* sDatalinkModule;
static net_socket_module_info* sSocketModule;
static RawSocketList sRawSockets;
static mutex sRawSocketsLock;
static mutex sFragmentLock;
static FragmentTable sFragmentHash;
static int32 sFragmentMemory;
	// bytes held by all fragment packets, see MAX_FRAGMENT_MEMORY
static int32 sFragmentID;
static mutex sMulticastGroupsLock;

typedef MultiHashTable<MulticastStateHash> MulticastState;
static MulticastState* sMulticastState;

static IPv6Multicast::InterfaceRelease* sPendingInterfaceReleases;


/*!	Locks sMulticastGroupsLock, and releases the interface references that
	multicast groups gave up while it was held once it is unlocked again.
	Releasing the last reference destroys the interface, which unregisters
	its device handlers and so takes the device's receive lock, while
	deliver_multicast() takes sMulticastGroupsLock with that lock held.
	Use it wherever a group can be deleted.
*/
class MulticastGroupsLocker {
public:
	MulticastGroupsLocker()
	{
		mutex_lock(&sMulticastGroupsLock);
	}

	~MulticastGroupsLocker()
	{
		IPv6Multicast::InterfaceRelease* release = sPendingInterfaceReleases;
		sPendingInterfaceReleases = NULL;
		mutex_unlock(&sMulticastGroupsLock);

		while (release != NULL) {
			IPv6Multicast::InterfaceRelease* next = release->next;
			sDatalinkModule->put_interface(release->interface);
			delete release;
			release = next;
		}
	}
};

static net_protocol_module_info* sReceivingProtocol[256];
static mutex sReceivingProtocolLock;


static const int32 kMaxExtensionHeaders = 16;


uint16
IPv6Header::GetHeaderOffset(net_buffer* buffer, uint32 headerCode) const
{
	uint16 offset = sizeof(struct ip6_hdr);
	uint8 next = header.ip6_nxt;

	// these are the extension headers that might be supported one day
	// (what follows ESP is encrypted, so the walk stops there)
	for (int32 count = 0; next != headerCode
		&& (next == IPPROTO_HOPOPTS
			|| next == IPPROTO_ROUTING
			|| next == IPPROTO_FRAGMENT
			|| next == IPPROTO_AH
			|| next == IPPROTO_DSTOPTS); count++) {
		struct ip6_ext extensionHeader;
		if (count >= kMaxExtensionHeaders
			|| gBufferModule->read(buffer, offset, &extensionHeader,
				sizeof(ip6_ext)) != B_OK) {
			// Too many or truncated headers: nothing to deliver.
			next = IPPROTO_NONE;
			break;
		}

		// The length is in 8 byte units not counting the first 8 bytes,
		// except for AH (4 byte units, not counting the first 8 bytes); the
		// fragment header always has 8 bytes. A length of zero is valid.
		uint32 length;
		if (next == IPPROTO_FRAGMENT)
			length = sizeof(struct ip6_frag);
		else if (next == IPPROTO_AH)
			length = (extensionHeader.ip6e_len + 2) * 4;
		else
			length = (extensionHeader.ip6e_len + 1) * 8;

		if (offset + length > buffer->size) {
			next = IPPROTO_NONE;
			break;
		}

		next = extensionHeader.ip6e_nxt;
		offset += length;
	}

	// were we looking for a specific header?
	if (headerCode != ~0u) {
		if (next == headerCode) {
			// found the specific header
			return offset;
		}
		// return 0 if fragement header is not present
		return 0;
	}

	// the general transport layer header case
	buffer->protocol = next;
	return offset;
}


RawSocket::RawSocket(net_socket* socket)
	:
	DatagramSocket<>("ipv6 raw socket", socket)
{
}


/*!	Wakes the readers still blocked in the socket, which is going away: they
	see EBADF. The socket itself is deleted with the protocol, once nobody
	can be using it anymore.
*/
void
RawSocket::Close()
{
	AutoLocker _(fLock);
	fSocket->error = EBADF;
	WakeAll();
}


//	#pragma mark -


FragmentPacket::FragmentPacket(const ipv6_packet_key &key)
	:
	fKey(key),
	fIndex(0),
	fReceivedLastFragment(false),
	fOverlap(false),
	fLastFragmentEnd(0),
	fBytesLeft(IPV6_MAXPACKET),
	fMemory(0),
	fFragmentCount(0),
	fLastFragmentTime(system_time())
{
	gStackModule->init_timer(&fTimer, FragmentPacket::StaleTimer, this);
}


FragmentPacket::~FragmentPacket()
{
	// cancel the kill timer
	gStackModule->set_timer(&fTimer, -1);

	// delete all fragments
	net_buffer* buffer;
	while ((buffer = fFragments.RemoveHead()) != NULL) {
		gBufferModule->free(buffer);
	}

	atomic_add(&sFragmentMemory, -fMemory);
}


status_t
FragmentPacket::AddFragment(uint16 start, uint16 end, net_buffer* buffer,
	bool lastFragment)
{
	// The timer is started once when the packet is created; it is not
	// restarted here, so that a trickle of fragments cannot keep a packet
	// alive forever.

	if (start >= end) {
		// Invalid fragment; consume it rather than leaking the buffer.
		gBufferModule->free(buffer);
		return B_OK;
	}

	// No data may lie beyond the end of the last fragment, and there can
	// only be one last fragment
	if (fReceivedLastFragment) {
		if (end > fLastFragmentEnd
			|| (lastFragment && end != fLastFragmentEnd))
			return B_BAD_DATA;
	} else if (lastFragment && !fFragments.IsEmpty()
		&& fFragments.Last()->fragment.end > end) {
		return B_BAD_DATA;
	}

	// Search for a position in the list to insert the fragment

	FragmentList::ReverseIterator iterator = fFragments.GetReverseIterator();
	net_buffer* previous = NULL;
	net_buffer* next = NULL;
	while ((previous = iterator.Next()) != NULL) {
		if (previous->fragment.start <= start) {
			// The new fragment can be inserted after this one
			break;
		}

		next = previous;
	}

	// See if we already have the fragment's data

	if (previous != NULL && previous->fragment.start <= start
		&& previous->fragment.end >= end) {
		// we do, so we can just drop this fragment
		gBufferModule->free(buffer);
		return B_OK;
	}

	// RFC 5722: overlapping fragments must not be reassembled. Unlike
	// IPv4, where trimming overlapping data is allowed, the entire IPv6
	// datagram is discarded once any overlapping fragment arrives; the
	// caller destroys this packet when HasOverlap() is set. Fragments
	// already covered completely are exact retransmissions and were
	// dropped above before this check.
	if ((previous != NULL && previous->fragment.end > start)
		|| (next != NULL && end > next->fragment.start)) {
		TRACE("    overlapping fragment, dropping datagram");
		fOverlap = true;
		gBufferModule->free(buffer);
		return B_OK;
	}

	if (fFragmentCount >= MAX_FRAGMENTS_PER_PACKET) {
		gBufferModule->free(buffer);
		return B_OK;
	}

	// Limit the memory all incomplete packets may use together
	int32 memory = (int32)buffer->size + FRAGMENT_OVERHEAD;
	if (atomic_add(&sFragmentMemory, memory) + memory > MAX_FRAGMENT_MEMORY) {
		atomic_add(&sFragmentMemory, -memory);
		gBufferModule->free(buffer);
		return B_OK;
	}
	fMemory += memory;
	fFragmentCount++;
	fLastFragmentTime = system_time();

	fIndex = buffer->index;
		// adopt the buffer's device index

	TRACE("    previous: %p, next: %p", previous, next);

	// Now try if we can already merge the fragments together

	// We will always keep the last buffer received, so that we can still
	// report an error (in which case we're not responsible for freeing it)

	if (previous != NULL && previous->fragment.end == start) {
		fFragments.Remove(previous);

		buffer->fragment.start = previous->fragment.start;
		buffer->fragment.end = end;

		status_t status = gBufferModule->merge(buffer, previous, false);
		TRACE("    merge previous: %s", strerror(status));
		if (status != B_OK) {
			fFragments.InsertBefore(next, previous);
			return status;
		}

		fFragments.InsertBefore(next, buffer);

		// cut down existing hole
		fBytesLeft -= end - start;

		if (lastFragment && !fReceivedLastFragment) {
			fReceivedLastFragment = true;
			fLastFragmentEnd = end;
			fBytesLeft -= IPV6_MAXPACKET - end;
		}

		TRACE("    hole length: %d", (int)fBytesLeft);

		return B_OK;
	} else if (next != NULL && next->fragment.start == end) {
		net_buffer* afterNext = (net_buffer*)next->link.next;
		fFragments.Remove(next);

		buffer->fragment.start = start;
		buffer->fragment.end = next->fragment.end;

		status_t status = gBufferModule->merge(buffer, next, true);
		TRACE("    merge next: %s", strerror(status));
		if (status != B_OK) {
			// Insert "next" at its previous position
			fFragments.InsertBefore(afterNext, next);
			return status;
		}

		fFragments.InsertBefore(afterNext, buffer);

		// cut down existing hole
		fBytesLeft -= end - start;

		if (lastFragment && !fReceivedLastFragment) {
			fReceivedLastFragment = true;
			fLastFragmentEnd = end;
			fBytesLeft -= IPV6_MAXPACKET - end;
		}

		TRACE("    hole length: %d", (int)fBytesLeft);

		return B_OK;
	}

	// We couldn't merge the fragments, so we need to add it as is

	TRACE("    new fragment: %p, bytes %d-%d", buffer, start, end);

	buffer->fragment.start = start;
	buffer->fragment.end = end;
	fFragments.InsertBefore(next, buffer);

	// update length of the hole, if any
	fBytesLeft -= end - start;

	if (lastFragment && !fReceivedLastFragment) {
		fReceivedLastFragment = true;
		fLastFragmentEnd = end;
		fBytesLeft -= IPV6_MAXPACKET - end;
	}

	TRACE("    hole length: %d", (int)fBytesLeft);

	return B_OK;
}


/*!	Reassembles the fragments to the specified buffer \a to.
	This buffer must have been added via AddFragment() before.
*/
status_t
FragmentPacket::Reassemble(net_buffer* to)
{
	if (!IsComplete())
		return B_ERROR;

	net_buffer* buffer = NULL;

	net_buffer* fragment;
	while ((fragment = fFragments.RemoveHead()) != NULL) {
		if (buffer != NULL) {
			status_t status;
			if (to == fragment) {
				status = gBufferModule->merge(fragment, buffer, false);
				buffer = fragment;
			} else
				status = gBufferModule->merge(buffer, fragment, true);
			if (status != B_OK)
				return status;
		} else
			buffer = fragment;
	}

	if (buffer != to)
		panic("ipv6 packet reassembly did not work correctly.");

	to->index = fIndex;
		// reset the buffer's device index

	return B_OK;
}


/*static*/ void
FragmentPacket::StaleTimer(struct net_timer* timer, void* data)
{
	FragmentPacket* packet = (FragmentPacket*)data;
	TRACE("Assembling FragmentPacket %p timed out!", packet);

	MutexLocker locker(&sFragmentLock);
	sFragmentHash.Remove(packet);
	locker.Unlock();

	if (!packet->fFragments.IsEmpty()) {
		// Send error: fragment reassembly time exceeded
		sDomain->module->error_reply(NULL, packet->fFragments.First(),
			B_NET_ERROR_REASSEMBLY_TIME_EXCEEDED, NULL);
	}

	delete packet;
}


/*!	Deletes a \a packet that the caller removed from sFragmentHash, holding
	sFragmentLock. If the packet's timer hook already runs, it waits for that
	lock, and it deletes the packet itself.
*/
/*static*/ void
FragmentPacket::DeleteRemoved(FragmentPacket* packet)
{
	gStackModule->cancel_timer(&packet->fTimer);
	if (gStackModule->is_timer_running(&packet->fTimer))
		return;

	delete packet;
}


//	#pragma mark -


size_t
MulticastStateHash::HashKey(const KeyType &key) const
{
	size_t result = 0;
	result = jenkins_hashword((const uint32*)key.first,
		sizeof(in6_addr) / sizeof(uint32), result);
	result = jenkins_hashword(&key.second, 1, result);
	return result;
}


//	#pragma mark -


static inline void
dump_ipv6_header(IPv6Header &header)
{
#ifdef TRACE_IPV6
	char addrbuf[INET6_ADDRSTRLEN];
	dprintf("  version: %d\n", header.ProtocolVersion() >> 4);
	dprintf("  service_type: %d\n", header.ServiceType());
	dprintf("  payload_length: %d\n", header.PayloadLength());
	dprintf("  next_header: %d\n", header.NextHeader());
	dprintf("  hop_limit: %d\n", header.header.ip6_hops);
	dprintf("  source: %s\n", ip6_sprintf(&header.header.ip6_src, addrbuf));
	dprintf("  destination: %s\n",
		ip6_sprintf(&header.header.ip6_dst, addrbuf));
#endif
}


static void
evict_oldest_fragment_packet()
{
	FragmentTable::Iterator iterator = sFragmentHash.GetIterator();
	FragmentPacket* oldest = NULL;
	FragmentPacket* packet;
	while ((packet = iterator.Next()) != NULL) {
		if (oldest == NULL
			|| packet->LastFragmentTime() < oldest->LastFragmentTime()) {
			oldest = packet;
		}
	}

	if (oldest == NULL)
		return;

	sFragmentHash.Remove(oldest);
	FragmentPacket::DeleteRemoved(oldest);
}


/*!	Attempts to re-assemble fragmented packets.
	\return B_OK if everything went well; if it could reassemble the packet,
		\a _buffer will point to its buffer, otherwise, it will be \c NULL.
	\return various error codes if something went wrong (mostly B_NO_MEMORY)
*/
static status_t
reassemble_fragments(const IPv6Header &header, net_buffer** _buffer,
	uint16 offset)
{
	net_buffer* buffer = *_buffer;
	status_t status;

	ip6_frag fragmentHeader;
	status = gBufferModule->read(buffer, offset, &fragmentHeader,
		sizeof(ip6_frag));

	if (status != B_OK)
		return status;

	// The fragment data is the payload that follows the fragment header;
	// the payload length covers the extension headers in front of it as
	// well, so those have to be subtracted to get the data length.
	uint32 payloadLength = header.PayloadLength();
	uint32 headersBeforeData = (uint32)offset - sizeof(ip6_hdr)
		+ sizeof(ip6_frag);
	if (offset < sizeof(ip6_hdr) || payloadLength < headersBeforeData)
		return B_BAD_DATA;

	// Computed in 32 bits: in 16 bits, start + length wraps for an offset
	// near the end of the 64 KiB range. Checked before a packet is created,
	// as a new packet only gets its timeout with its first fragment.
	uint32 start = ntohs(fragmentHeader.ip6f_offlg & IP6F_OFF_MASK);
	uint32 dataLength = payloadLength - headersBeforeData;
	uint32 end = start + dataLength;
	bool lastFragment = (fragmentHeader.ip6f_offlg & IP6F_MORE_FRAG) == 0;

	if (start >= end || end > IPV6_MAXPACKET)
		return B_BAD_DATA;

	// RFC 8200 section 4.5: the data of every non-final fragment must be
	// a multiple of 8 bytes long.
	if (!lastFragment && (dataLength & 7) != 0)
		return B_BAD_DATA;

	struct ipv6_packet_key key;
	memcpy(&key.source, &header.Src(), sizeof(in6_addr));
	memcpy(&key.destination, &header.Dst(), sizeof(in6_addr));
	key.id = fragmentHeader.ip6f_ident;
	key.protocol = fragmentHeader.ip6f_nxt;

	// TODO: Make locking finer grained.
	MutexLocker locker(&sFragmentLock);

	FragmentPacket* packet = sFragmentHash.Lookup(key);
	if (packet == NULL) {
		if (sFragmentHash.CountElements() >= MAX_FRAGMENT_PACKETS)
			evict_oldest_fragment_packet();

		// New fragment packet
		packet = new (std::nothrow) FragmentPacket(key);
		if (packet == NULL)
			return B_NO_MEMORY;

		// add packet to hash
		status = sFragmentHash.Insert(packet);
		if (status != B_OK) {
			delete packet;
			return status;
		}

		// the packet is discarded if it is not complete in time
		gStackModule->set_timer(&packet->Timer(), FRAGMENT_TIMEOUT);
	}

	TRACE("   Received IPv6 %sfragment of size %d, offset %d.",
		lastFragment ? "last ": "", (int)(end - start), (int)start);

	// Remove the IPv6 and fragment headers unless this is the first
	// fragment; only the fragment data is reassembled.
	if (start != 0)
		gBufferModule->remove_header(buffer, offset + sizeof(ip6_frag));

	status = packet->AddFragment((uint16)start, (uint16)end, buffer,
		lastFragment);
	if (status != B_OK)
		return status;

	// RFC 5722: once an overlapping fragment arrives, the whole datagram
	// is discarded.
	if (packet->HasOverlap()) {
		sFragmentHash.Remove(packet);
		FragmentPacket::DeleteRemoved(packet);
		*_buffer = NULL;
		return B_OK;
	}

	if (packet->IsComplete()) {
		sFragmentHash.Remove(packet);
			// no matter if reassembling succeeds, we won't need this packet
			// anymore

		status = packet->Reassemble(buffer);
		FragmentPacket::DeleteRemoved(packet);

		// _buffer does not change
		return status;
	}

	// This indicates that the packet is not yet complete
	*_buffer = NULL;
	return B_OK;
}


/*!	Fragments the incoming buffer and send all fragments via the specified
	\a route.
*/
static status_t
send_fragments(ipv6_protocol* protocol, struct net_route* route,
	net_buffer* buffer, uint32 mtu)
{
	TRACE_SK(protocol, "SendFragments(%" B_PRIu32 " bytes, mtu %" B_PRIu32 ")",
		buffer->size, mtu);

	NetBufferHeaderReader<IPv6Header> originalHeader(buffer);
	if (originalHeader.Status() != B_OK)
		return originalHeader.Status();

	// TODO: currently FragHeader goes always as the last one, but in theory
	// ext. headers like AuthHeader and DestOptions should go after it.
	uint16 headersLength = originalHeader->GetHeaderOffset(buffer);
	uint16 extensionHeadersLength = headersLength
		- sizeof(ip6_hdr) + sizeof(ip6_frag);
	uint32 bytesLeft = buffer->size - headersLength;
	uint32 fragmentOffset = 0;
	status_t status = B_OK;

	// Reject before allocating anything: the fragment offset granularity
	// requires the MTU to fit at least one 8-byte fragment besides the header.
	if (mtu < (uint32)headersLength + sizeof(ip6_frag) + 8)
		return EMSGSIZE;

	// The headers go in front of every fragment; each fragment gets its own
	// copy, as the fragments may still be queued when the next one is made.
	BStackOrHeapArray<uint8, 128> headers(headersLength);
	if (!headers.IsValid())
		return B_NO_MEMORY;
	status = gBufferModule->read(buffer, 0, headers, headersLength);
	if (status != B_OK)
		return status;

	ip6_frag fragmentHeader;
	fragmentHeader.ip6f_nxt = originalHeader->NextHeader();
	fragmentHeader.ip6f_reserved = 0;
	// one identification for all fragments of the packet [RFC 8200 4.5]
	fragmentHeader.ip6f_ident = htonl(atomic_add(&sFragmentID, 1));

	ip6_hdr* header = (ip6_hdr*)(uint8*)headers;
	header->ip6_nxt = IPPROTO_FRAGMENT;

	status = gBufferModule->remove_header(buffer, headersLength);
	if (status != B_OK)
		return status;

	// Adapt MTU to be a multiple of 8 (fragment offsets can only be specified
	// this way)
	mtu -= headersLength + sizeof(ip6_frag);
	mtu &= ~7;
	TRACE("  adjusted MTU to %" B_PRIu32 " bytesLeft %" B_PRIu32, mtu,
		bytesLeft);

	while (bytesLeft > 0) {
		uint32 fragmentLength = min_c(bytesLeft, mtu);
		bytesLeft -= fragmentLength;
		bool lastFragment = bytesLeft == 0;

		header->ip6_plen = htons(fragmentLength + extensionHeadersLength);
		fragmentHeader.ip6f_offlg = htons(fragmentOffset) & IP6F_OFF_MASK;
		if (!lastFragment)
			fragmentHeader.ip6f_offlg |= IP6F_MORE_FRAG;

		TRACE("  send fragment of %" B_PRIu32 " bytes (%" B_PRIu32
			" bytes left)", fragmentLength, bytesLeft);

		// The last fragment is what is left of the buffer.
		net_buffer* fragmentBuffer = buffer;
		if (!lastFragment)
			fragmentBuffer = gBufferModule->split(buffer, fragmentLength);
		if (fragmentBuffer == NULL) {
			status = B_NO_MEMORY;
			break;
		}

		status = gBufferModule->prepend(fragmentBuffer, &fragmentHeader,
			sizeof(ip6_frag));
		if (status == B_OK) {
			status = gBufferModule->prepend(fragmentBuffer, headers,
				headersLength);
		}
		if (status == B_OK)
			status = sDatalinkModule->send_routed_data(route, fragmentBuffer);

		if (lastFragment) {
			// we don't own the last buffer, so we don't have to free it
			break;
		}

		if (status != B_OK) {
			gBufferModule->free(fragmentBuffer);
			break;
		}

		fragmentOffset += fragmentLength;
	}

	return status;
}


static bool
deliver_multicast(net_protocol_module_info* module, net_buffer* buffer,
	bool deliverToRaw)
{
	TRACE("deliver_multicast(%p [%" B_PRIu32 " bytes])", buffer, buffer->size);
	if (module->deliver_data == NULL)
		return false;

	sockaddr_in6* multicastAddr = (sockaddr_in6*)buffer->destination;

	uint32 index = buffer->index;
	if (buffer->interface_address != NULL)
		index = buffer->interface_address->interface->index;

	net_socket* socketToRelease = NULL;
	Vector<net_socket*> socketsToRelease;

	MutexLocker locker(sMulticastGroupsLock);

	MulticastState::ValueIterator it = sMulticastState->Lookup(std::make_pair(
		&multicastAddr->sin6_addr, index));

	size_t count = 0;

	while (it.HasNext()) {
		IPv6GroupInterface* state = it.Next();

		ipv6_protocol* ipProtocol = state->Parent()->Socket();
		// There is no socket for Neighbor Discovery Protocol
		if (ipProtocol->socket == NULL)
			continue;
		if (deliverToRaw && (ipProtocol->raw == NULL
				|| ipProtocol->socket->protocol != buffer->protocol))
			continue;

		if (state->FilterAccepts(buffer)) {
			net_protocol* protocol = ipProtocol;
			net_socket* socket = ipProtocol->socket;
			int32 releaseIndex = -1;

			if (socketToRelease != NULL) {
				releaseIndex = socketsToRelease.Count();
				if (socketsToRelease.Add((net_socket*)NULL) != B_OK)
					continue;
			}

			// make sure the socket isn't being destroyed
			if (!sSocketModule->acquire_socket(socket)) {
				protocol = NULL;
				socket = NULL;
			}

			if (protocol != NULL && protocol->module != module) {
				// as multicast filters are installed with an IPv6 protocol
				// reference, we need to go and find the appropriate instance
				// related to the 'receiving protocol' with module 'module'.
				protocol = socket->first_protocol;

				while (protocol != NULL && protocol->module != module)
					protocol = protocol->next;
			}

			if (protocol != NULL) {
				module->deliver_data(protocol, buffer);
				count++;
			}

			if (socket != NULL) {
				if (socketToRelease == NULL)
					socketToRelease = socket;
				else
					socketsToRelease[releaseIndex] = socket;
			}
		}
	}

	// We must release sockets without the multicast lock held.
	locker.Unlock();

	if (socketToRelease != NULL)
		sSocketModule->release_socket(socketToRelease);
	for (int32 i = 0; i < socketsToRelease.Count(); i++) {
		if (socketsToRelease[i] != NULL)
			sSocketModule->release_socket(socketsToRelease[i]);
	}

	return count > 0;
}


static void
raw_receive_data(net_buffer* buffer)
{
	MutexLocker locker(sRawSocketsLock);

	if (sRawSockets.IsEmpty())
		return;

	TRACE("RawReceiveData(%i)", buffer->protocol);

	if ((buffer->msg_flags & MSG_MCAST) != 0) {
		deliver_multicast(&gIPv6Module, buffer, true);
	} else {
		RawSocketList::Iterator iterator = sRawSockets.GetIterator();

		while (iterator.HasNext()) {
			RawSocket* raw = iterator.Next();

			if (raw->Socket()->protocol == buffer->protocol)
				raw->EnqueueClone(buffer);
		}
	}
}


static inline sockaddr*
fill_sockaddr_in6(sockaddr_in6* target, const in6_addr &address)
{
	target->sin6_family = AF_INET6;
	target->sin6_len = sizeof(sockaddr_in6);
	target->sin6_port = 0;
	target->sin6_flowinfo = 0;
	memcpy(target->sin6_addr.s6_addr, address.s6_addr, sizeof(in6_addr));
	target->sin6_scope_id = 0;
	return (sockaddr*)target;
}


static bool
is_invalid_source_address(const in6_addr& source, const in6_addr& destination,
	net_buffer* buffer, bool wasLocallyDelivered)
{
	// A multicast source is never valid (RFC 4291 2.7), and any reply or
	// ICMP error would go to a multicast address.
	if (IN6_IS_ADDR_MULTICAST(&source))
		return true;

	if (IN6_IS_ADDR_LOOPBACK(&source)) {
		const sockaddr_dl* sourceLink = (const sockaddr_dl*)buffer->source;
		if (!wasLocallyDelivered
			&& (buffer->source == NULL || sourceLink->sdl_family != AF_LINK
				|| sourceLink->sdl_type != IFT_LOOP
				|| sourceLink->sdl_index != buffer->index))
			return true;
	}

	// The unspecified address may only be used as a source while a node
	// bootstraps (RFC 4291 2.5.2); all such traffic, like duplicate address
	// detection (RFC 4862), targets multicast destinations.
	if (IN6_IS_ADDR_UNSPECIFIED(&source)
		&& !IN6_IS_ADDR_MULTICAST(&destination))
		return true;

	return false;
}


status_t
IPv6Multicast::JoinGroup(IPv6GroupInterface* state)
{
	ASSERT_LOCKED_MUTEX(&sMulticastGroupsLock);

	sockaddr_in6 groupAddr;
	status_t status = sDatalinkModule->join_multicast(state->Interface(),
		sDomain, fill_sockaddr_in6(&groupAddr, state->Address()));
	if (status != B_OK)
		return status;

	sMulticastState->Insert(state);
	return B_OK;
}


status_t
IPv6Multicast::LeaveGroup(IPv6GroupInterface* state)
{
	ASSERT_LOCKED_MUTEX(&sMulticastGroupsLock);

	sMulticastState->Remove(state);

	sockaddr_in6 groupAddr;
	return sDatalinkModule->leave_multicast(state->Interface(), sDomain,
		fill_sockaddr_in6(&groupAddr, state->Address()));
}


net_interface*
IPv6Multicast::AcquireInterface(net_interface* interface,
	InterfaceRelease* release)
{
	ASSERT_LOCKED_MUTEX(&sMulticastGroupsLock);

	net_interface* acquired = sDatalinkModule->get_interface(sDomain,
		interface->index);
	if (acquired != interface) {
		// the interface is going away, or the index has been reused
		if (acquired != NULL)
			ReleaseInterface(acquired, release);
		else
			delete release;
		return NULL;
	}

	return acquired;
}


/*!	Gives up an interface reference. It is released, and \a release freed,
	when the MulticastGroupsLocker that holds sMulticastGroupsLock unlocks.
*/
void
IPv6Multicast::ReleaseInterface(net_interface* interface,
	InterfaceRelease* release)
{
	ASSERT_LOCKED_MUTEX(&sMulticastGroupsLock);

	release->interface = interface;
	release->next = sPendingInterfaceReleases;
	sPendingInterfaceReleases = release;
}


static net_protocol_module_info*
receiving_protocol(uint8 protocol)
{
	net_protocol_module_info* module = sReceivingProtocol[protocol];
	if (module != NULL)
		return module;

	MutexLocker locker(sReceivingProtocolLock);

	module = sReceivingProtocol[protocol];
	if (module != NULL)
		return module;

	if (gStackModule->get_domain_receiving_protocol(sDomain, protocol,
			&module) == B_OK)
		sReceivingProtocol[protocol] = module;

	return module;
}


static status_t
ipv6_delta_group(IPv6GroupInterface* group, int option,
	net_interface* interface, const in6_addr* sourceAddr)
{
	switch (option) {
		case IPV6_JOIN_GROUP:
			return group->Add();
		case IPV6_LEAVE_GROUP:
			return group->Drop();
	}

	return B_ERROR;
}


static status_t
ipv6_delta_membership(ipv6_protocol* protocol, int option,
	net_interface* interface, const in6_addr* groupAddr,
	const in6_addr* sourceAddr)
{
	MulticastGroupsLocker _;

	IPv6MulticastFilter &filter = protocol->multicast_filter;
	IPv6GroupInterface* state = NULL;
	status_t status = B_OK;

	switch (option) {
		// TODO: support more options
		case IPV6_JOIN_GROUP:
			status = filter.GetState(*groupAddr, interface, state, true);
			break;

		case IPV6_LEAVE_GROUP:
			filter.GetState(*groupAddr, interface, state, false);
			if (state == NULL)
				return EADDRNOTAVAIL;
			break;
	}

	if (status != B_OK)
		return status;

	status = ipv6_delta_group(state, option, interface, sourceAddr);
	filter.ReturnState(state);
	return status;
}


/*!	Leaves the group \a protocol joined on the interface with the given
	index, using the interface the group holds. It works when that index no
	longer gives an interface: while it goes down (ndp_remove_local() leaves
	the solicited-node groups then) or after it was removed.
*/
static status_t
ipv6_leave_group(ipv6_protocol* protocol, uint32 interfaceIndex,
	const in6_addr* groupAddr)
{
	MulticastGroupsLocker _;

	IPv6MulticastFilter &filter = protocol->multicast_filter;
	IPv6GroupInterface* state = filter.FindState(*groupAddr, interfaceIndex);
	if (state == NULL)
		return B_DEVICE_NOT_FOUND;

	status_t status = ipv6_delta_group(state, IPV6_LEAVE_GROUP,
		state->Interface(), NULL);
	filter.ReturnState(state);
	return status;
}


static net_interface*
get_multicast_interface(const in6_addr* groupAddr)
{
	// an interface index of 0 means the default multicast interface, which
	// is the interface of the route to the group address
	sockaddr_in6 group;
	net_route* route = sDatalinkModule->get_route(sDomain,
		fill_sockaddr_in6(&group, *groupAddr));
	if (route == NULL)
		return NULL;

	net_interface* interface = NULL;
	if (route->interface_address != NULL
		&& route->interface_address->interface != NULL) {
		interface = sDatalinkModule->get_interface(sDomain,
			route->interface_address->interface->index);
	}

	sDatalinkModule->put_route(sDomain, route);
	return interface;
}


static status_t
ipv6_delta_membership(ipv6_protocol* protocol, int option,
	uint32 interfaceIndex, in6_addr* groupAddr, in6_addr* sourceAddr)
{
	net_interface* interface;

	if (interfaceIndex == 0)
		interface = get_multicast_interface(groupAddr);
	else
		interface = sDatalinkModule->get_interface(sDomain, interfaceIndex);

	if (interface == NULL) {
		// get_interface() refuses an interface that is going down, so a
		// group joined on it could never be left, and its reference would
		// keep the interface from being freed
		if (option == IPV6_LEAVE_GROUP && interfaceIndex != 0)
			return ipv6_leave_group(protocol, interfaceIndex, groupAddr);
		return B_DEVICE_NOT_FOUND;
	}

	status_t status = ipv6_delta_membership(protocol, option, interface,
		groupAddr, sourceAddr);
	sDatalinkModule->put_interface(interface);
	return status;
}


static int
generic_to_ipv6(int option)
{
	switch (option) {
		case MCAST_JOIN_GROUP:
			return IPV6_JOIN_GROUP;
		case MCAST_LEAVE_GROUP:
			return IPV6_LEAVE_GROUP;
	}

	return -1;
}


static status_t
ipv6_generic_delta_membership(ipv6_protocol* protocol, int option,
	uint32 index, const sockaddr_storage* groupAddr)
{
	if (groupAddr->ss_family != AF_INET6)
		return B_BAD_VALUE;

	int mapped = generic_to_ipv6(option);
	if (mapped < 0)
		return B_NOT_SUPPORTED;

	in6_addr group = ((const sockaddr_in6*)groupAddr)->sin6_addr;
	return ipv6_delta_membership(protocol, mapped, index, &group, NULL);
}


static status_t
get_int_option(void* target, size_t length, int value)
{
	if (length != sizeof(int))
		return B_BAD_VALUE;

	return user_memcpy(target, &value, sizeof(int));
}


template<typename Type> static status_t
set_int_option(Type &target, const void* _value, size_t length)
{
	int value;

	if (length != sizeof(int))
		return B_BAD_VALUE;

	if (user_memcpy(&value, _value, sizeof(int)) != B_OK)
		return B_BAD_ADDRESS;

	target = value;
	return B_OK;
}


//	#pragma mark -


/*!	Returns the IPv4 protocol that does the work when IPv4 is used on the IPv6
	socket: for buffers and addresses of the family AF_INET. The stack
	translates the mapped addresses (::ffff:a.b.c.d) the program uses.
	It is created when it is needed first, and lives as long as \a protocol.
	Returns NULL if the socket is restricted to IPv6.
*/
static net_protocol*
get_ipv4_protocol(ipv6_protocol* protocol)
{
	if (protocol->v6_only)
		return NULL;

	net_protocol* ipv4 = atomic_pointer_get(&protocol->ipv4);
	if (ipv4 != NULL)
		return ipv4;

	net_domain* domain = gStackModule->get_domain(AF_INET);
	net_protocol_module_info* module;
	if (domain == NULL || get_module(domain->module->info.name,
			(module_info**)&module) != B_OK)
		return NULL;

	ipv4 = module->init_protocol(protocol->socket);
	if (ipv4 != NULL) {
		ipv4->module = module;
		ipv4->socket = protocol->socket;
		ipv4->next = NULL;

		net_protocol* other = atomic_pointer_test_and_set(&protocol->ipv4,
			ipv4, (net_protocol*)NULL);
		if (other == NULL)
			return ipv4;

		// another thread was faster
		module->uninit_protocol(ipv4);
		ipv4 = other;
	}

	put_module(module->info.name);
	return ipv4;
}


net_protocol*
ipv6_init_protocol(net_socket* socket)
{
	ipv6_protocol* protocol = new (std::nothrow) ipv6_protocol();
	if (protocol == NULL)
		return NULL;

	protocol->raw = NULL;
	protocol->service_type = 0;
	protocol->time_to_live = kDefaultTTL;
	protocol->multicast_time_to_live = kDefaultMulticastTTL;
	protocol->receive_hoplimit = 0;
	protocol->receive_pktinfo = 0;
	protocol->multicast_loopback = kDefaultMulticastLoopback;
	protocol->multicast_interface = 0;
	return protocol;
}


status_t
ipv6_uninit_protocol(net_protocol* _protocol)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;

	delete protocol;
	return B_OK;
}


/*!	Since open() is only called on the top level protocol, when we get here
	it means we are on a SOCK_RAW socket.
*/
status_t
ipv6_open(net_protocol* _protocol)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;

	RawSocket* raw = new (std::nothrow) RawSocket(protocol->socket);
	if (raw == NULL)
		return B_NO_MEMORY;

	status_t status = raw->InitCheck();
	if (status != B_OK) {
		delete raw;
		return status;
	}

	TRACE_SK(protocol, "Open()");

	protocol->raw = raw;

	MutexLocker locker(sRawSocketsLock);
	sRawSockets.Add(raw);
	return B_OK;
}


ipv6_protocol::~ipv6_protocol()
{
	if (ipv4 != NULL) {
		net_protocol_module_info* module = ipv4->module;
		module->uninit_protocol(ipv4);
		put_module(module->info.name);
	}

	delete raw;

	MulticastGroupsLocker _;
	multicast_filter.ClearStates();
}


status_t
ipv6_close(net_protocol* _protocol)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	RawSocket* raw = protocol->raw;
	if (raw == NULL)
		return B_ERROR;

	TRACE_SK(protocol, "Close()");

	MutexLocker locker(sRawSocketsLock);
	sRawSockets.Remove(raw);
	locker.Unlock();

	// A reader may still be blocked in the socket: wake it, and leave the
	// socket to the protocol's destructor.
	raw->Close();

	return B_OK;
}


status_t
ipv6_free(net_protocol* _protocol)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	if (protocol->ipv4 != NULL)
		protocol->ipv4->module->free(protocol->ipv4);

	// Leave the socket's multicast groups now. The protocols above this one
	// are uninitialized first, and deliver_multicast() would reach them
	// through a group that is still registered.
	MulticastGroupsLocker _;
	protocol->multicast_filter.ClearStates();

	return B_OK;
}


status_t
ipv6_connect(net_protocol* _protocol, const struct sockaddr* address)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	RawSocket* raw = protocol->raw;
	if (raw == NULL)
		return B_ERROR;
	if (address->sa_len != sizeof(struct sockaddr_in6))
		return B_BAD_VALUE;
	if (address->sa_family != AF_INET6)
		return EAFNOSUPPORT;

	memcpy(&protocol->socket->peer, address, sizeof(struct sockaddr_in6));
	sSocketModule->set_connected(protocol->socket);

	return B_OK;
}


status_t
ipv6_accept(net_protocol* protocol, struct net_socket** _acceptedSocket)
{
	return EOPNOTSUPP;
}


status_t
ipv6_control(net_protocol* _protocol, int level, int option, void* value,
	size_t* _length)
{
	if ((level & LEVEL_MASK) != IPPROTO_IPV6)
		return sDatalinkModule->control(sDomain, option, value, _length);

	return B_BAD_VALUE;
}


status_t
ipv6_getsockopt(net_protocol* _protocol, int level, int option, void* value,
	int* _length)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;

	if (level == IPPROTO_IP) {
		net_protocol* ipv4 = get_ipv4_protocol(protocol);
		if (ipv4 != NULL) {
			return ipv4->module->getsockopt(ipv4, level, option, value,
				_length);
		}
	}

	if (level == IPPROTO_IPV6) {
		// TODO: support more of these options

		if (option == IPV6_MULTICAST_IF) {
			return get_int_option(value, *_length,
				protocol->multicast_interface);
		}
		if (option == IPV6_MULTICAST_HOPS) {
			return get_int_option(value, *_length,
				protocol->multicast_time_to_live);
		}
		if (option == IPV6_MULTICAST_LOOP) {
			return get_int_option(value, *_length,
				protocol->multicast_loopback ? 1 : 0);
		}
		if (option == IPV6_UNICAST_HOPS)
			return get_int_option(value, *_length, protocol->time_to_live);
		if (option == IPV6_V6ONLY)
			return get_int_option(value, *_length, protocol->v6_only);
		if (option == IPV6_RECVPKTINFO)
			return get_int_option(value, *_length, protocol->receive_pktinfo);
		if (option == IPV6_RECVHOPLIMIT)
			return get_int_option(value, *_length, protocol->receive_hoplimit);
		if (option == IPV6_JOIN_GROUP
			|| option == IPV6_LEAVE_GROUP
			|| option == MCAST_JOIN_GROUP
			|| option == MCAST_LEAVE_GROUP
			|| option == MCAST_BLOCK_SOURCE
			|| option == MCAST_UNBLOCK_SOURCE
			|| option == MCAST_JOIN_SOURCE_GROUP
			|| option == MCAST_LEAVE_SOURCE_GROUP)
			// RFC 3678, Section 4.1: these options are invalid with
			// getsockopt()
			return EOPNOTSUPP;

		dprintf("IPv6::getsockopt(): get unknown option: %d\n", option);
		return ENOPROTOOPT;
	}

	return sSocketModule->get_option(protocol->socket, level, option, value,
		_length);
}


status_t
ipv6_setsockopt(net_protocol* _protocol, int level, int option,
	const void* value, int length)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;

	if (level == IPPROTO_IP) {
		net_protocol* ipv4 = get_ipv4_protocol(protocol);
		if (ipv4 != NULL) {
			return ipv4->module->setsockopt(ipv4, level, option, value,
				length);
		}
	}

	if (level == IPPROTO_IPV6) {
		// TODO: support more of these options

		if (option == IPV6_MULTICAST_IF) {
			// RFC 3493, section 5.2: the index of the interface, or 0 to
			// remove the previous setting
			uint32 index;
			status_t status = set_int_option(index, value, length);
			if (status != B_OK)
				return status;

			if (index != 0) {
				net_interface* interface
					= sDatalinkModule->get_interface(sDomain, index);
				if (interface == NULL)
					return EADDRNOTAVAIL;
				sDatalinkModule->put_interface(interface);
			}

			// the send path reads it without a lock
			protocol->multicast_interface = index;
			return B_OK;
		}
		if (option == IPV6_MULTICAST_HOPS) {
			return set_int_option(protocol->multicast_time_to_live,
				value, length);
		}
		if (option == IPV6_MULTICAST_LOOP) {
			// RFC 3493, section 5.2: 1 (the default) or 0
			int loop;
			status_t status = set_int_option(loop, value, length);
			if (status != B_OK)
				return status;
			if (loop != 0 && loop != 1)
				return B_BAD_VALUE;
			protocol->multicast_loopback = loop != 0;
			return B_OK;
		}
		if (option == IPV6_UNICAST_HOPS)
			return set_int_option(protocol->time_to_live, value, length);
		if (option == IPV6_V6ONLY) {
			int v6Only;
			status_t status = set_int_option(v6Only, value, length);
			if (status != B_OK || (v6Only != 0) == protocol->v6_only)
				return status;

			// RFC 3493, section 5.3: restricts the socket to IPv6 or not.
			// Binding depends on it, so it cannot be changed afterwards.
			// TODO: support IPv4 on other types of sockets, too
			if ((protocol->socket->type != SOCK_STREAM
					&& protocol->socket->protocol != IPPROTO_UDP)
				|| protocol->socket->address.ss_len != 0)
				return B_BAD_VALUE;

			protocol->v6_only = v6Only != 0;
			return B_OK;
		}
		if (option == IPV6_RECVPKTINFO)
			return set_int_option(protocol->receive_pktinfo, value, length);
		if (option == IPV6_RECVHOPLIMIT)
			return set_int_option(protocol->receive_hoplimit, value, length);
		if (option == IPV6_JOIN_GROUP || option == IPV6_LEAVE_GROUP) {
			ipv6_mreq mreq;
			if (length != sizeof(ipv6_mreq))
				return B_BAD_VALUE;
			if (user_memcpy(&mreq, value, sizeof(ipv6_mreq)) != B_OK)
				return B_BAD_ADDRESS;

			return ipv6_delta_membership(protocol, option,
				mreq.ipv6mr_interface, &mreq.ipv6mr_multiaddr, NULL);
		}
		if (option == MCAST_JOIN_GROUP || option == MCAST_LEAVE_GROUP) {
			bool isDgramOrRaw = protocol->socket->type == SOCK_DGRAM
				|| protocol->socket->type == SOCK_RAW;
			if (!isDgramOrRaw)
				return B_NOT_SUPPORTED;
			group_req greq;
			if (length != sizeof(group_req))
				return B_BAD_VALUE;
			if (user_memcpy(&greq, value, sizeof(group_req)) != B_OK)
				return B_BAD_ADDRESS;

			return ipv6_generic_delta_membership(protocol, option,
				greq.gr_interface, &greq.gr_group);
		}
		if (option == MCAST_BLOCK_SOURCE || option == MCAST_UNBLOCK_SOURCE
			|| option == MCAST_JOIN_SOURCE_GROUP
			|| option == MCAST_LEAVE_SOURCE_GROUP) {
			// the IPv6 multicast filter does not implement source-specific
			// operations yet
			return B_NOT_SUPPORTED;
		}

		dprintf("IPv6::setsockopt(): set unknown option: %d\n", option);
		return ENOPROTOOPT;
	}

	return sSocketModule->set_option(protocol->socket, level, option,
		value, length);
}


status_t
ipv6_bind(net_protocol* protocol, const sockaddr* _address)
{
	if (_address->sa_family == AF_INET) {
		net_protocol* ipv4 = get_ipv4_protocol((ipv6_protocol*)protocol);
		if (ipv4 != NULL)
			return ipv4->module->bind(ipv4, _address);
	}
	if (_address->sa_family != AF_INET6)
		return EAFNOSUPPORT;

	const sockaddr_in6* address = (const sockaddr_in6*)_address;

	// only INADDR_ANY and addresses of local interfaces are accepted:
	if (IN6_IS_ADDR_UNSPECIFIED(&address->sin6_addr)
		|| IN6_IS_ADDR_MULTICAST(&address->sin6_addr)
		|| sDatalinkModule->is_local_address(sDomain, _address, NULL, NULL)) {
		memcpy(&protocol->socket->address, address, sizeof(sockaddr_in6));
		protocol->socket->address.ss_len = sizeof(sockaddr_in6);
			// explicitly set length, as our callers can't be trusted to
			// always provide the correct length!
		return B_OK;
	}

	// the address is not one of this host's
	return EADDRNOTAVAIL;
}


status_t
ipv6_unbind(net_protocol* protocol, struct sockaddr* address)
{
	// nothing to do here
	return B_OK;
}


status_t
ipv6_listen(net_protocol* protocol, int count)
{
	return EOPNOTSUPP;
}


status_t
ipv6_shutdown(net_protocol* protocol, int direction)
{
	return EOPNOTSUPP;
}


status_t ipv6_receive_data(net_buffer* buffer);


static uint8
ip6_select_hoplimit(net_protocol* _protocol, net_buffer* buffer)
{
	// TODO: the precedence should be as follows:
	// 1. Hoplimit value specified via ioctl.
	// 2. (If the outgoing interface is detected) the current
	//     hop limit of the interface specified by router advertisement.
	// 3. The system default hoplimit.

	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	const bool isMulticast = buffer->msg_flags & MSG_MCAST;

	if (protocol) {
		return isMulticast ? protocol->multicast_time_to_live
			: protocol->time_to_live;
	}
	return isMulticast ? kDefaultMulticastTTL : kDefaultTTL;
}


status_t
ipv6_send_routed_data(net_protocol* _protocol, struct net_route* route,
	net_buffer* buffer)
{
	if (route == NULL)
		return B_BAD_VALUE;

	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	if (protocol != NULL && buffer->destination->sa_family == AF_INET) {
		net_protocol* ipv4 = get_ipv4_protocol(protocol);
		if (ipv4 == NULL)
			return ENETUNREACH;
		return ipv4->module->send_routed_data(ipv4, route, buffer);
	}

	net_interface* interface = route->interface_address->interface;
	uint8 protocolNumber;
	if (protocol != NULL && protocol->socket != NULL)
		protocolNumber = protocol->socket->protocol;
	else
		protocolNumber = buffer->protocol;

	TRACE_SK(protocol, "SendRoutedData(%p, %p [%" B_PRIu32 " bytes])", route,
		buffer, buffer->size);

	sockaddr_in6& source = *(sockaddr_in6*)buffer->source;
	sockaddr_in6& destination = *(sockaddr_in6*)buffer->destination;

	buffer->msg_flags &= ~(MSG_BCAST | MSG_MCAST);

	if (IN6_IS_ADDR_UNSPECIFIED(&destination.sin6_addr))
		return EDESTADDRREQ;

	if (IN6_IS_ADDR_MULTICAST(&destination.sin6_addr))
		buffer->msg_flags |= MSG_MCAST;

	// The payload length is 16 bit; the header is not part of it, so with
	// the header a packet can be larger than 0xffff (on loopback).
	if (buffer->size > 0xffff)
		return EMSGSIZE;
	uint16 dataLength = buffer->size;

	// Add IPv6 header

	NetBufferPrepend<ip6_hdr> header(buffer);
	if (header.Status() != B_OK)
		return header.Status();

	uint32 flowinfo = 0;
		// TODO: fill in the flow id from somewhere
	if (protocol) {
		// fill in traffic class
		flowinfo |= htonl(protocol->service_type << 20);
	}
	// set lower 28 bits
	header->ip6_flow = htonl(flowinfo) & IPV6_FLOWINFO_MASK;
	// set upper 4 bits
	header->ip6_vfc |= IPV6_VERSION;
	header->ip6_plen = htons(dataLength);
	header->ip6_nxt = protocolNumber;
	header->ip6_hlim = ip6_select_hoplimit(protocol, buffer);
	memcpy(&header->ip6_src, &source.sin6_addr, sizeof(in6_addr));
	memcpy(&header->ip6_dst, &destination.sin6_addr, sizeof(in6_addr));

	header.Sync();

	// write the checksum for ICMPv6 sockets
	if (protocolNumber == IPPROTO_ICMPV6
		&& dataLength >= sizeof(struct icmp6_hdr)) {
		NetBufferField<uint16, sizeof(ip6_hdr)
			+ offsetof(icmp6_hdr, icmp6_cksum)>
			icmpChecksum(buffer);
		// first make sure the existing checksum is zero
		*icmpChecksum = 0;
		icmpChecksum.Sync();

		uint16 checksum = gBufferModule->checksum(buffer, sizeof(ip6_hdr),
			buffer->size - sizeof(ip6_hdr), false);
		checksum = ipv6_checksum(&header->ip6_src,
			&header->ip6_dst, dataLength, protocolNumber,
			checksum);
		*icmpChecksum = checksum;
	}

	if ((buffer->msg_flags & MSG_MCAST) != 0 && protocol != NULL
		&& protocol->multicast_loopback
		&& (interface->flags & IFF_LOOPBACK) == 0
		&& route->interface_address->local != NULL) {
		// IPV6_MULTICAST_LOOP: deliver a copy to the members of the group on
		// the outgoing interface on this host, as if it had been received
		// there. On a loopback interface, the packet itself comes back.
		net_buffer* loopbackBuffer = gBufferModule->duplicate(buffer);
		if (loopbackBuffer == NULL)
			return B_NO_MEMORY;

		status_t status = B_ERROR;
		net_interface_address* address = sDatalinkModule->get_interface_address(
			route->interface_address->local);
		if (address != NULL) {
			sDatalinkModule->put_interface_address(
				loopbackBuffer->interface_address);
			loopbackBuffer->interface_address = address;
				// the buffer takes over ownership of the address
			status = ipv6_receive_data(loopbackBuffer);
		}

		if (status != B_OK)
			gBufferModule->free(loopbackBuffer);
	}

	char addrbuf[INET6_ADDRSTRLEN];
	ip6_sprintf(&destination.sin6_addr, addrbuf);
	TRACE_SK(protocol, "  SendRoutedData(): destination: %s", addrbuf);

	uint32 mtu = route->mtu ? route->mtu : interface->device->mtu;
	if (buffer->size > mtu) {
		// we need to fragment the packet
		return send_fragments(protocol, route, buffer, mtu);
	}

	return sDatalinkModule->send_routed_data(route, buffer);
}


status_t
ipv6_send_data(net_protocol* _protocol, net_buffer* buffer)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;

	TRACE_SK(protocol, "SendData(%p [%" B_PRIu32 " bytes])", buffer,
		buffer->size);

	// the datalink module sends multicast datagrams out of the interface
	// IPV6_MULTICAST_IF chose, see ipv6_get_multicast_interface_address()
	return sDatalinkModule->send_data(protocol, sDomain, buffer);
}


/*!	Returns a reference to the first IPv6 address of \a interface that is
	link-local if \a linkLocal is true, or not link-local otherwise. With
	\a anyScope, the first IPv6 address of any scope is returned.
*/
static net_interface_address*
get_interface_address_for_scope(net_interface* interface, bool linkLocal,
	bool anyScope)
{
	net_interface_address* address = NULL;
	while (sDatalinkModule->get_next_interface_address(interface, &address)) {
		const sockaddr_in6* local = (const sockaddr_in6*)address->local;
		if (local == NULL || local->sin6_family != AF_INET6
			|| IN6_IS_ADDR_UNSPECIFIED(&local->sin6_addr))
			continue;

		if (anyScope || IN6_IS_ADDR_LINKLOCAL(&local->sin6_addr) == linkLocal)
			return address;
				// the reference goes to the caller
	}

	return NULL;
}


status_t
ipv6_get_multicast_interface_address(net_protocol* _protocol,
	const struct sockaddr* _destination, net_interface_address** _address)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	const sockaddr_in6* destination = (const sockaddr_in6*)_destination;
	*_address = NULL;

	if (destination == NULL || destination->sin6_family != AF_INET6
		|| !IN6_IS_ADDR_MULTICAST(&destination->sin6_addr))
		return B_OK;

	// setsockopt() only ever changes the index as a whole, so it can be
	// read without a lock
	uint32 index = protocol->multicast_interface;
	if (index == 0)
		return B_OK;

	net_interface* interface = sDatalinkModule->get_interface(sDomain, index);
	if (interface == NULL)
		return EADDRNOTAVAIL;

	// Send from an address of the group's scope (RFC 6724, section 5,
	// rule 2): a link-local one for an interface- or link-local group, and
	// preferably another one for any other group.
	net_interface_address* address = NULL;
	if ((interface->flags & IFF_UP) != 0) {
		bool linkLocal = IN6_IS_ADDR_MC_NODELOCAL(&destination->sin6_addr)
			|| IN6_IS_ADDR_MC_LINKLOCAL(&destination->sin6_addr);
		address = get_interface_address_for_scope(interface, linkLocal, false);
		if (address == NULL)
			address = get_interface_address_for_scope(interface, false, true);
	}
	sDatalinkModule->put_interface(interface);

	if (address == NULL)
		return EADDRNOTAVAIL;

	*_address = address;
	return B_OK;
}


ssize_t
ipv6_send_avail(net_protocol* protocol)
{
	return B_ERROR;
}


status_t
ipv6_read_data(net_protocol* _protocol, size_t numBytes, uint32 flags,
	net_buffer** _buffer)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	RawSocket* raw = protocol->raw;
	if (raw == NULL)
		return B_ERROR;

	TRACE_SK(protocol, "ReadData(%" B_PRIuSIZE ", 0x%" B_PRIu32 ")", numBytes,
		flags);

	return raw->Dequeue(flags, _buffer);
}


ssize_t
ipv6_read_avail(net_protocol* _protocol)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	RawSocket* raw = protocol->raw;
	if (raw == NULL)
		return B_ERROR;

	return raw->AvailableData();
}


struct net_domain*
ipv6_get_domain(net_protocol* protocol)
{
	return sDomain;
}


size_t
ipv6_get_mtu(net_protocol* protocol, const struct sockaddr* address)
{
	if (protocol != NULL && address->sa_family == AF_INET) {
		net_protocol* ipv4 = get_ipv4_protocol((ipv6_protocol*)protocol);
		return ipv4 != NULL ? ipv4->module->get_mtu(ipv4, address) : 0;
	}

	net_route* route = sDatalinkModule->get_route(sDomain, address);
	if (route == NULL)
		return 0;

	size_t mtu;
	if (route->mtu != 0)
		mtu = route->mtu;
	else
		mtu = route->interface_address->interface->device->mtu;

	sDatalinkModule->put_route(sDomain, route);
	// TODO: what about extension headers?
	// this function probably shoud be changed in calling places, not here
	return mtu - sizeof(ip6_hdr);
}


status_t
ipv6_receive_data(net_buffer* buffer)
{
	TRACE("ReceiveData(%p [%" B_PRIu32 " bytes])", buffer, buffer->size);

	bool wasLocallyDelivered = buffer->interface_address != NULL;

	NetBufferHeaderReader<IPv6Header> bufferHeader(buffer);
	if (bufferHeader.Status() != B_OK)
		return bufferHeader.Status();

	IPv6Header &header = bufferHeader.Data();
	// dump_ipv6_header(header);

	if (header.ProtocolVersion() != IPV6_VERSION)
		return B_BAD_TYPE;

	uint32 packetLength = header.PayloadLength() + sizeof(ip6_hdr);
	if (packetLength > buffer->size)
		return B_BAD_DATA;

	// lower layers notion of Broadcast or Multicast have no relevance to us
	buffer->msg_flags &= ~(MSG_BCAST | MSG_MCAST);

	sockaddr_in6 destination;
	fill_sockaddr_in6(&destination, header.Dst());

	if (IN6_IS_ADDR_MULTICAST(&destination.sin6_addr)) {
		buffer->msg_flags |= MSG_MCAST;
	} else {
		uint32 matchedAddressType = 0;

		// test if the packet is really for us
		if (!sDatalinkModule->is_local_address(sDomain, (sockaddr*)&destination,
				&buffer->interface_address, &matchedAddressType)
			&& !sDatalinkModule->is_local_link_address(sDomain, true,
				buffer->destination, &buffer->interface_address)) {

			char srcbuf[INET6_ADDRSTRLEN];
			char dstbuf[INET6_ADDRSTRLEN];
			ip6_sprintf(&header.Src(), srcbuf);
			ip6_sprintf(&header.Dst(), dstbuf);
			TRACE("  ipv6_receive_data(): packet was not for us %s -> %s",
				srcbuf, dstbuf);

			// TODO: Send ICMPv6 error: Host unreachable
			return B_ERROR;
		}

		// copy over special address types (MSG_BCAST or MSG_MCAST):
		buffer->msg_flags |= matchedAddressType;
	}

	if (is_invalid_source_address(header.Src(), header.Dst(), buffer,
			wasLocallyDelivered)) {
		char srcbuf[INET6_ADDRSTRLEN];
		ip6_sprintf(&header.Src(), srcbuf);
		TRACE("  ipv6_receive_data(): invalid source address %s", srcbuf);
		return B_BAD_DATA;
	}

	// set net_buffer's source/destination address
	fill_sockaddr_in6((struct sockaddr_in6*)buffer->source, header.Src());
	memcpy(buffer->destination, &destination, sizeof(sockaddr_in6));

	// get the transport protocol and transport header offset
	uint16 transportHeaderOffset = header.GetHeaderOffset(buffer);
	uint8 protocol = buffer->protocol;

	// remove any trailing/padding data
	status_t status = gBufferModule->trim(buffer, packetLength);
	if (status != B_OK)
		return status;

	// check for fragmentation
	uint16 fragmentHeaderOffset
		= header.GetHeaderOffset(buffer, IPPROTO_FRAGMENT);

	if (fragmentHeaderOffset != 0) {
		// this is a fragment
		TRACE("  ipv6_receive_data(): Found a Fragment!");
		status = reassemble_fragments(header, &buffer, fragmentHeaderOffset);
		TRACE("  ipv6_receive_data():  -> %s", strerror(status));
		if (status != B_OK)
			return status;

		if (buffer == NULL) {
			// buffer was put into fragment packet
			TRACE("  ipv6_receive_data(): Not yet assembled.");
			return B_OK;
		}
	}

	// tell the buffer to preserve removed ipv6 header - may need it later
	gBufferModule->store_header(buffer);

	// remove ipv6 headers for now
	gBufferModule->remove_header(buffer, transportHeaderOffset);

	// deliver the data to raw sockets
	raw_receive_data(buffer);

	net_protocol_module_info* module = receiving_protocol(protocol);
	if (module == NULL) {
		// no handler for this packet
		return EAFNOSUPPORT;
	}

	if ((buffer->msg_flags & MSG_MCAST) != 0) {
		// Unfortunately historical reasons dictate that the IP multicast
		// model be a little different from the unicast one. We deliver
		// this frame directly to all sockets registered with interest
		// for this multicast group.
		deliver_multicast(module, buffer, false);
		if (protocol != IPPROTO_ICMPV6) {
			// ICMPv6 will still be passed to receive_data below,
			// as it might be a neighbor solicitation; otherwise,
			// we are done.
			gBufferModule->free(buffer);
			return B_OK;
		}
	}

	return module->receive_data(buffer);
}


status_t
ipv6_deliver_data(net_protocol* _protocol, net_buffer* buffer)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;

	if (protocol->raw == NULL)
		return B_ERROR;

	return protocol->raw->EnqueueClone(buffer);
}


status_t
ipv6_error_received(net_error error, net_error_data* errorData, net_buffer* buffer)
{
	TRACE("  ipv6_error_received(error %d, buffer %p [%" B_PRIu32 " bytes])",
		(int)error, buffer, buffer->size);

	NetBufferHeaderReader<IPv6Header> bufferHeader(buffer);
	if (bufferHeader.Status() != B_OK)
		return bufferHeader.Status();

	IPv6Header& header = bufferHeader.Data();
	TRACE_ONLY(dump_ipv6_header(header));

	// We do not check the packet length, as we usually only get a part of it
	if (header.ProtocolVersion() != IPV6_VERSION)
		return B_BAD_DATA;

	// Restore addresses of the original buffer

	// lower layers notion of broadcast or multicast have no relevance to us
	// TODO: they actually have when deciding whether to send an ICMP error
	buffer->msg_flags &= ~(MSG_BCAST | MSG_MCAST);

	fill_sockaddr_in6((struct sockaddr_in6*)buffer->source, header.Src());
	fill_sockaddr_in6((struct sockaddr_in6*)buffer->destination,
		header.Dst());

	// test if the packet is really from us
	if (!sDatalinkModule->is_local_address(sDomain, buffer->source, NULL,
			NULL)) {
		TRACE("  ipv6_error_received(): packet was not for us");
		return B_ERROR;
	}

	if (error == B_NET_ERROR_MESSAGE_SIZE) {
		if (errorData != NULL)
			errorData->mtu -= sizeof(IPv6Header);
	} else if (error == B_NET_ERROR_REDIRECT_HOST) {
		// TODO: Update the routing table!
	}

	buffer->protocol = header.NextHeader();

	bufferHeader.Remove(sizeof(IPv6Header));

	net_protocol_module_info* protocol = receiving_protocol(buffer->protocol);
	if (protocol == NULL)
		return B_ERROR;

	// propagate error
	return protocol->error_received(error, errorData, buffer);
}


status_t
ipv6_error_reply(net_protocol* protocol, net_buffer* cause, net_error error,
	net_error_data* errorData)
{
	// Directly obtain the ICMPV6 protocol module
	net_protocol_module_info* icmpv6 = receiving_protocol(IPPROTO_ICMPV6);
	if (icmpv6 == NULL)
		return B_ERROR;

	return icmpv6->error_reply(protocol, cause, error, errorData);
}


ssize_t
ipv6_process_ancillary_data_no_container(net_protocol* _protocol,
	net_buffer* buffer, void* msgControl, size_t msgControlLen)
{
	ipv6_protocol* protocol = (ipv6_protocol*)_protocol;
	ssize_t bytesWritten = 0;

	const bool isIPv4 = buffer->destination->sa_family == AF_INET;
	if (isIPv4) {
		net_protocol* ipv4 = get_ipv4_protocol(protocol);
		if (ipv4 == NULL)
			return 0;

		bytesWritten = ipv4->module->process_ancillary_data_no_container(ipv4,
			buffer, msgControl, msgControlLen);
		if (bytesWritten < 0)
			return bytesWritten;
		msgControlLen -= bytesWritten;
	}

	if (protocol->receive_hoplimit != 0 && !isIPv4) {
		TRACE("receive_hoplimit");

		if (msgControlLen < CMSG_SPACE(sizeof(int)))
			return B_NO_MEMORY;

		// use some default value (64 at the moment) when the real one fails
		int hopLimit = IPV6_DEFHLIM;

		if (gBufferModule->stored_header_length(buffer)
				>= (int)sizeof(ip6_hdr)) {
			IPv6Header header;
			if (gBufferModule->restore_header(buffer, 0,
					&header, sizeof(ip6_hdr)) == B_OK
				&& header.ProtocolVersion() == IPV6_VERSION) {
				// header is OK, take hoplimit from it
				hopLimit = header.header.ip6_hlim;
			}
		}

		cmsghdr* messageHeader = (cmsghdr*)((char*)msgControl + bytesWritten);
		messageHeader->cmsg_len = CMSG_LEN(sizeof(int));
		messageHeader->cmsg_level = IPPROTO_IPV6;
		messageHeader->cmsg_type = IPV6_HOPLIMIT;

		memcpy(CMSG_DATA(messageHeader), &hopLimit, sizeof(int));

		bytesWritten += CMSG_SPACE(sizeof(int));
		msgControlLen -= CMSG_SPACE(sizeof(int));
	}

	if (protocol->receive_pktinfo != 0) {
		TRACE("receive_pktinfo");

		if (msgControlLen < CMSG_SPACE(sizeof(struct in6_pktinfo)))
			return B_NO_MEMORY;

		cmsghdr* messageHeader = (cmsghdr*)((char*)msgControl + bytesWritten);
		messageHeader->cmsg_len = CMSG_LEN(sizeof(struct in6_pktinfo));
		messageHeader->cmsg_level = IPPROTO_IPV6;
		messageHeader->cmsg_type = IPV6_PKTINFO;

		struct in6_pktinfo pi;
		if (isIPv4) {
			// a mapped address (::ffff:a.b.c.d)
			memset(&pi.ipi6_addr, 0, 10);
			memset((uint8*)&pi.ipi6_addr + 10, 0xff, 2);
			memcpy((uint8*)&pi.ipi6_addr + 12,
				&((struct sockaddr_in*)buffer->destination)->sin_addr,
				sizeof(struct in_addr));
		} else {
			memcpy(&pi.ipi6_addr,
				&((struct sockaddr_in6*)buffer->destination)->sin6_addr,
				sizeof(struct in6_addr));
		}
		if (buffer->interface_address != NULL
			&& buffer->interface_address->interface != NULL)
			pi.ipi6_ifindex = buffer->interface_address->interface->index;
		else
			pi.ipi6_ifindex = 0;
		memcpy(CMSG_DATA(messageHeader), &pi, sizeof(struct in6_pktinfo));

		bytesWritten += CMSG_SPACE(sizeof(struct in6_pktinfo));
		msgControlLen -= CMSG_SPACE(sizeof(struct in6_pktinfo));
	}

	return bytesWritten;
}


//	#pragma mark -


status_t
init_ipv6()
{
	mutex_init(&sRawSocketsLock, "raw sockets");
	mutex_init(&sFragmentLock, "IPv4 Fragments");
	mutex_init(&sMulticastGroupsLock, "IPv6 multicast groups");
	mutex_init(&sReceivingProtocolLock, "IPv6 receiving protocols");

	status_t status;

	sMulticastState = new MulticastState();
	if (sMulticastState == NULL) {
		status = B_NO_MEMORY;
		goto err1;
	}

	status = sMulticastState->Init();
	if (status != B_OK)
		goto err2;

	new (&sFragmentHash) FragmentTable();
	status = sFragmentHash.Init(256);
	if (status != B_OK)
		goto err3;

	new (&sRawSockets) RawSocketList;
		// static initializers do not work in the kernel,
		// so we have to do it here, manually
		// TODO: for modules, this shouldn't be required

	status = gStackModule->register_domain_protocols(AF_INET6, SOCK_RAW, 0,
		NET_IPV6_MODULE_NAME, NULL);
	if (status != B_OK)
		goto err3;

	status = gStackModule->register_domain(AF_INET6, "internet6", &gIPv6Module,
		&gIPv6AddressModule, &sDomain);
	if (status != B_OK)
		goto err3;

	TRACE("init_ipv6: OK");
	return B_OK;

err3:
	sFragmentHash.~FragmentTable();
err2:
	delete sMulticastState;
err1:
	mutex_destroy(&sReceivingProtocolLock);
	mutex_destroy(&sMulticastGroupsLock);
	mutex_destroy(&sFragmentLock);
	mutex_destroy(&sRawSocketsLock);
	TRACE("init_ipv6: error %s", strerror(status));
	return status;
}


status_t
uninit_ipv6()
{
	mutex_lock(&sReceivingProtocolLock);

	// put all the domain receiving protocols we gathered so far
	for (uint32 i = 0; i < 256; i++) {
		if (sReceivingProtocol[i] != NULL)
			gStackModule->put_domain_receiving_protocol(sDomain, i);
	}

	sFragmentHash.~FragmentTable();
	delete sMulticastState;

	gStackModule->unregister_domain(sDomain);
	mutex_unlock(&sReceivingProtocolLock);

	mutex_destroy(&sMulticastGroupsLock);
	mutex_destroy(&sFragmentLock);
	mutex_destroy(&sRawSocketsLock);
	mutex_destroy(&sReceivingProtocolLock);

	return B_OK;
}


static status_t
ipv6_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init_ipv6();
		case B_MODULE_UNINIT:
			return uninit_ipv6();
		default:
			return B_ERROR;
	}
}


net_protocol_module_info gIPv6Module = {
	{
		NET_IPV6_MODULE_NAME,
		0,
		ipv6_std_ops
	},
	NET_PROTOCOL_ATOMIC_MESSAGES,

	ipv6_init_protocol,
	ipv6_uninit_protocol,
	ipv6_open,
	ipv6_close,
	ipv6_free,
	ipv6_connect,
	ipv6_accept,
	ipv6_control,
	ipv6_getsockopt,
	ipv6_setsockopt,
	ipv6_bind,
	ipv6_unbind,
	ipv6_listen,
	ipv6_shutdown,
	ipv6_send_data,
	ipv6_send_routed_data,
	ipv6_send_avail,
	ipv6_read_data,
	ipv6_read_avail,
	ipv6_get_domain,
	ipv6_get_mtu,
	ipv6_receive_data,
	ipv6_deliver_data,
	ipv6_error_received,
	ipv6_error_reply,
	NULL,		// add_ancillary_data()
	NULL,		// process_ancillary_data()
	ipv6_process_ancillary_data_no_container,
	NULL,		// send_data_no_buffer()
	NULL,		// read_data_no_buffer()
	ipv6_get_multicast_interface_address
};

module_dependency module_dependencies[] = {
	{NET_STACK_MODULE_NAME, (module_info**)&gStackModule},
	{NET_BUFFER_MODULE_NAME, (module_info**)&gBufferModule},
	{NET_DATALINK_MODULE_NAME, (module_info**)&sDatalinkModule},
	{NET_SOCKET_MODULE_NAME, (module_info**)&sSocketModule},
	{}
};

module_info* modules[] = {
	(module_info*)&gIPv6Module,
	NULL
};
