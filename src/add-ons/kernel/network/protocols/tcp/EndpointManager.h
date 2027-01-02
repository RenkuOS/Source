/*
 * Copyright 2006-2009, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Hugo Santos, hugosantos@gmail.com
 */
#ifndef ENDPOINT_MANAGER_H
#define ENDPOINT_MANAGER_H


#include "tcp.h"

#include <AddressUtilities.h>

#include <lock.h>
#include <util/AutoLock.h>
#include <util/DoublyLinkedList.h>
#include <util/MultiHashTable.h>
#include <util/OpenHashTable.h>

#include <utility>

#include <netinet/in.h>


struct net_address_module_info;
struct net_domain;
class EndpointManager;
class TCPEndpoint;


union SyncacheAddress {
	sockaddr		address;
	sockaddr_in		in;
	sockaddr_in6	in6;
};


enum syncache_entry_flags {
	SYNCACHE_OPTION_WINDOW_SCALE	= 1 << 0,
	SYNCACHE_OPTION_TIMESTAMP		= 1 << 1,
	SYNCACHE_OPTION_SACK_PERMITTED	= 1 << 2,
	SYNCACHE_OPTION_ECN				= 1 << 3,
	SYNCACHE_OPTIONS_ENABLED		= 1 << 4,
};


struct SyncacheEntry {
	SyncacheEntry*	fHashLink;
	SyncacheAddress	fLocal;
	SyncacheAddress	fPeer;
	TCPEndpoint*	fListener;

	uint32			fInitialReceiveSequence;
	uint32			fInitialSendSequence;
	uint32			fPeerTimestamp;
	uint32			fPeerMaxSegmentSize;
	uint32			fReceiveMaxSegmentSize;
	uint32			fReceiveBufferSize;
	uint16			fAdvertisedWindow;
	uint8			fPeerWindowShift;
	uint8			fReceiveWindowShift;
	uint8			fFlags;
	bool			fCompleting;

	bigtime_t		fCreated;
	bigtime_t		fLastTransmit;
	uint32			fRetransmitCount;

	const sockaddr*	LocalAddress() const { return &fLocal.address; }
	const sockaddr*	PeerAddress() const { return &fPeer.address; }
};


enum syncache_segment_result {
	SYNCACHE_SEGMENT_NONE,
	SYNCACHE_SEGMENT_COMPLETE,
	SYNCACHE_SEGMENT_RETRANSMIT,
	SYNCACHE_SEGMENT_DROP,
	SYNCACHE_SEGMENT_RESET
};


struct ConnectionHashDefinition {
public:
	typedef std::pair<const sockaddr*, const sockaddr*> KeyType;
	typedef TCPEndpoint ValueType;

							ConnectionHashDefinition(EndpointManager* manager);
							ConnectionHashDefinition(
									const ConnectionHashDefinition& definition)
								: fManager(definition.fManager)
							{
							}

			size_t			HashKey(const KeyType& key) const;
			size_t			Hash(TCPEndpoint* endpoint) const;
			bool			Compare(const KeyType& key,
								TCPEndpoint* endpoint) const;
			TCPEndpoint*& GetLink(TCPEndpoint* endpoint) const;

private:
	EndpointManager*		fManager;
};


class EndpointHashDefinition {
public:
	typedef uint16 KeyType;
	typedef TCPEndpoint ValueType;

			size_t			HashKey(uint16 port) const;
			size_t			Hash(TCPEndpoint* endpoint) const;
			bool			Compare(uint16 port, TCPEndpoint* endpoint) const;
			bool			CompareValues(TCPEndpoint* first,
								TCPEndpoint* second) const;
			TCPEndpoint*&	GetLink(TCPEndpoint* endpoint) const;
};


struct SyncacheHashDefinition {
public:
	typedef std::pair<const sockaddr*, const sockaddr*> KeyType;
	typedef SyncacheEntry ValueType;

							SyncacheHashDefinition(EndpointManager* manager);
							SyncacheHashDefinition(
									const SyncacheHashDefinition& definition)
								: fManager(definition.fManager)
							{
							}

			size_t			HashKey(const KeyType& key) const;
			size_t			Hash(SyncacheEntry* entry) const;
			bool			Compare(const KeyType& key,
								SyncacheEntry* entry) const;
			SyncacheEntry*& GetLink(SyncacheEntry* entry) const;

private:
	EndpointManager*		fManager;
};


class EndpointManager : public DoublyLinkedListLinkImpl<EndpointManager> {
public:
							EndpointManager(net_domain* domain);
							~EndpointManager();

			status_t		Init();

			TCPEndpoint*	FindConnection(sockaddr* local, sockaddr* peer);

			status_t		SetConnection(TCPEndpoint* endpoint,
								const sockaddr* local, const sockaddr* peer,
								const sockaddr* interfaceLocal);
			status_t		SetPassive(TCPEndpoint* endpoint);

			status_t		Bind(TCPEndpoint* endpoint,
								const sockaddr* address);
			status_t		BindChild(TCPEndpoint* endpoint,
								const sockaddr* address);
			status_t		Unbind(TCPEndpoint* endpoint);

			status_t		ReplyWithReset(tcp_segment_header& segment,
								net_buffer* buffer);

			status_t		InsertSyncache(TCPEndpoint* listener,
								tcp_segment_header& segment, net_buffer* buffer,
								uint32 receiveMaxSegmentSize,
								uint8 receiveWindowShift, uint32 receiveBufferSize,
								bool optionsEnabled, SyncacheEntry& inserted,
								bool& duplicate);
			syncache_segment_result ProcessSyncacheSegment(
								tcp_segment_header& segment, net_buffer* buffer,
								SyncacheEntry& entry);
			void			FinishSyncacheCompletion(const SyncacheEntry& entry,
								bool materialized);
			void			RemoveSyncacheEntries(TCPEndpoint* listener,
								uint32 keep = 0);
			uint32			CountSyncacheEntries(TCPEndpoint* listener);
			status_t		SendSyncacheAcknowledge(const SyncacheEntry& entry);

			net_domain*		Domain() const { return fDomain; }
			net_address_module_info* AddressModule() const
								{ return Domain()->address_module; }

			void			Dump() const;

private:
			TCPEndpoint*	_LookupConnection(const sockaddr* local,
								const sockaddr* peer);
			SyncacheEntry*	_LookupSyncache(const sockaddr* local,
								const sockaddr* peer);
			void			_RemoveSyncacheEntry(SyncacheEntry* entry);
			void			_RemoveSyncacheEntries(TCPEndpoint* listener,
								uint32 keep);
			void			_ScanSyncache();
			status_t		_Bind(TCPEndpoint* endpoint,
								const sockaddr* address);
			status_t		_BindToAddress(WriteLocker& locker,
								TCPEndpoint* endpoint, const sockaddr* address);
			bool			_IsPortReusable(uint16 port, bool localOnly);
			status_t		_BindToEphemeral(TCPEndpoint* endpoint,
								const sockaddr* address);
			status_t		_BindToFoundPort(TCPEndpoint* endpoint,
								const sockaddr* address, uint16 port);

	static	void			_SyncacheTimer(net_timer* timer, void* data);

	typedef BOpenHashTable<ConnectionHashDefinition> ConnectionTable;
	typedef MultiHashTable<EndpointHashDefinition> EndpointTable;
	typedef BOpenHashTable<SyncacheHashDefinition> SyncacheTable;

	rw_lock					fLock;
	net_domain*				fDomain;
	ConnectionTable			fConnectionHash;
	EndpointTable			fEndpointHash;
	SyncacheTable			fSyncacheHash;
	net_timer				fSyncacheTimer;

	enum {
		kSyncacheTransmitBatch = 16
	};

	SyncacheEntry			fSyncacheTransmitBatch[kSyncacheTransmitBatch];
	uint32					fSyncacheCount;
	uint16					fLastPort;
};

#endif	// ENDPOINT_MANAGER_H
