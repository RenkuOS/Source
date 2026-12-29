/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The connection policy shipped with the system: it hands each decision
	to one program, the decider, and keeps its answers.

	A connection nobody has decided yet is asked about once, by a message on
	the decider's port; the protocol holds it back meanwhile (see
	net_policy.h), and asks again when it retries, by which time the answer
	may be in.

	Without a decider, everything is allowed. A decider that stops by
	NET_POLICY_DETACH leaves the same state. A decider that dies without
	detaching (its port is gone) leaves outbound connections allowed, so the
	computer keeps its network, and inbound ones refused, so services here
	are never opened by a crash. The answers it gave stay in force.
*/


#include <net_policy.h>

#include <new>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>

#include <KernelExport.h>
#include <condition_variable.h>
#include <generic_syscall.h>
#include <kernel.h>
#include <lock.h>
#include <port.h>
#include <team.h>
#include <util/AutoLock.h>
#include <util/DoublyLinkedList.h>
#include <util/OpenHashTable.h>

#include <net_buffer.h>
#include <net_socket.h>


//#define TRACE_POLICY
#ifdef TRACE_POLICY
#	define TRACE(x...) dprintf("net_policy: " x)
#else
#	define TRACE(x...) ;
#endif


#define MAX_ENTRIES			8192
#define MAX_VERDICTS		256
#define MAX_DNS_MESSAGE		4096
	// Asked about this long ago and not answered: the question is asked
	// again (the decider lost it, or it was replaced).
#define ASK_AGAIN_AFTER		(45 * 1000000LL)
	// A question that could not be sent (the decider's port was full) is
	// forgotten this soon if nobody tries again.
#define UNSENT_LIFETIME		(5 * 1000000LL)
	// With the table full, it is searched for answers that ran out at most
	// this often; otherwise the oldest entry makes room.
#define SWEEP_INTERVAL		(1000000LL)
	// With the decider gone, outbound flows are let through and remembered
	// this long, so that what comes back to them over UDP is let in too.
#define GONE_FLOW_LIFETIME	(120 * 1000000LL)


enum decider_state {
	DECIDER_NONE,		// never attached, or detached cleanly: allow all
	DECIDER_ATTACHED,
	DECIDER_GONE		// died attached: outbound allowed, inbound refused
};

enum entry_state {
	ENTRY_PENDING,
	ENTRY_ALLOW,
	ENTRY_DENY
};


struct EntryKey {
	uint8		direction;
	uint8		protocol;
	uint8		family;
	team_id		team;
	uint8		address[16];
	uint16		port;
};


struct Entry : DoublyLinkedListLinkImpl<Entry> {
	EntryKey	key;
	uint8		state;
	bigtime_t	expires;	// 0: until flushed (answers only)
	bigtime_t	asked;
	Entry*		hash_next;
};


struct EntryHashDefinition {
	typedef EntryKey KeyType;
	typedef Entry ValueType;

	size_t HashKey(const EntryKey& key) const
	{
		uint32 hash = key.direction | (key.protocol << 8) | (key.family << 16);
		hash ^= key.team * 31 + key.port;
		for (int i = 0; i < 16; i++)
			hash = hash * 33 + key.address[i];
		return hash;
	}

	size_t Hash(const Entry* value) const
	{
		return HashKey(value->key);
	}

	bool Compare(const EntryKey& key, const Entry* value) const
	{
		return memcmp(&key, &value->key, sizeof(EntryKey)) == 0;
	}

	Entry*& GetLink(Entry* value) const
	{
		return value->hash_next;
	}
};

typedef BOpenHashTable<EntryHashDefinition> EntryTable;
typedef DoublyLinkedList<Entry> EntryList;


static net_buffer_module_info* sBufferModule;

static mutex sLock = MUTEX_INITIALIZER("net policy");
static EntryTable* sEntries;
static uint32 sEntryCount;
static EntryList sPending;
	// questions not answered, oldest first
static EntryList sAnswered;
	// answers, the one given or renewed longest ago first
static bigtime_t sLastSweep;
static decider_state sState = DECIDER_NONE;
static port_id sPort = -1;
static team_id sDecider = -1;
static uint32 sSerial;
static ConditionVariable sVerdictCondition;
	// notified when answers come in, or stop being expected


// #pragma mark - addresses


/*!	Fills in the address part of \a key from \a address; false for anything
	but IPv4 and IPv6.
*/
static bool
set_address(EntryKey& key, const sockaddr* address)
{
	memset(key.address, 0, sizeof(key.address));
	if (address == NULL)
		return false;

	if (address->sa_family == AF_INET) {
		const sockaddr_in* in = (const sockaddr_in*)address;
		key.family = AF_INET;
		memcpy(key.address, &in->sin_addr, 4);
		return true;
	}
	if (address->sa_family == AF_INET6) {
		const sockaddr_in6* in6 = (const sockaddr_in6*)address;
		key.family = AF_INET6;
		memcpy(key.address, &in6->sin6_addr, 16);
		return true;
	}
	return false;
}


static uint16
get_port(const sockaddr* address)
{
	// the same offset for IPv4 and IPv6
	return ntohs(((const sockaddr_in*)address)->sin_port);
}


static bool
is_loopback(const sockaddr* address)
{
	if (address->sa_family == AF_INET) {
		return (ntohl(((const sockaddr_in*)address)->sin_addr.s_addr) >> 24)
			== IN_LOOPBACKNET;
	}
	if (address->sa_family == AF_INET6) {
		// ::1, or ::ffff:127.x.x.x (in6addr_loopback isn't in the kernel)
		const uint8* a = ((const sockaddr_in6*)address)->sin6_addr.s6_addr;
		static const uint8 kMapped[12]
			= {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
		if (memcmp(a, kMapped, 12) == 0)
			return a[12] == IN_LOOPBACKNET;
		for (int i = 0; i < 15; i++) {
			if (a[i] != 0)
				return false;
		}
		return a[15] == 1;
	}
	return false;
}


static void
copy_address(sockaddr_storage& to, const sockaddr* from)
{
	memset(&to, 0, sizeof(to));
	if (from != NULL)
		memcpy(&to, from, min_c(from->sa_len, sizeof(to)));
}


// #pragma mark - entries


static EntryList&
list_of(Entry* entry)
{
	return entry->state == ENTRY_PENDING ? sPending : sAnswered;
}


static void
remove_entry(Entry* entry)
{
	sEntries->RemoveUnchecked(entry);
	list_of(entry).Remove(entry);
	sEntryCount--;
	delete entry;
}


static void
remove_expired(EntryList& list, bigtime_t now)
{
	Entry* entry = list.Head();
	while (entry != NULL) {
		Entry* next = list.GetNext(entry);
		if (entry->expires != 0 && entry->expires <= now)
			remove_entry(entry);
		entry = next;
	}
}


enum {
	REMOVE_ALL,
	REMOVE_PENDING,		// questions not answered
	REMOVE_ANSWERED		// answers
};


static void
remove_entries(int which)
{
	Entry* entry;
	if (which != REMOVE_ANSWERED) {
		while ((entry = sPending.Head()) != NULL)
			remove_entry(entry);
	}
	if (which != REMOVE_PENDING) {
		while ((entry = sAnswered.Head()) != NULL)
			remove_entry(entry);
	}
}


/*!	Makes room for one more entry. With the table full, answers that ran out
	are forgotten first. Then the oldest question, which is asked again when
	the connection is tried again; then the oldest answer, which the decider
	is asked for again. A full table therefore never lets a connection
	through undecided.
*/
static bool
make_room(bigtime_t now)
{
	if (sEntryCount < MAX_ENTRIES)
		return true;

	if (now - sLastSweep >= SWEEP_INTERVAL) {
		sLastSweep = now;
		remove_expired(sPending, now);
		remove_expired(sAnswered, now);
		if (sEntryCount < MAX_ENTRIES)
			return true;
	}

	Entry* oldest = sPending.Head();
	if (oldest == NULL)
		oldest = sAnswered.Head();
	if (oldest == NULL)
		return false;

	TRACE("table full, forgetting an entry (state %d)\n", oldest->state);
	remove_entry(oldest);
	return true;
}


/*!	The entry for \a key that is still in force, or NULL. */
static Entry*
lookup(const EntryKey& key, bigtime_t now)
{
	Entry* entry = sEntries->Lookup(key);
	if (entry != NULL && entry->expires != 0 && entry->expires <= now) {
		remove_entry(entry);
		return NULL;
	}
	return entry;
}


/*!	Adds a question for \a key. It lasts UNSENT_LIFETIME until it is asked
	(see ask()).
*/
static Entry*
add_entry(const EntryKey& key, bigtime_t now)
{
	if (!make_room(now))
		return NULL;

	Entry* entry = new(std::nothrow) Entry;
	if (entry == NULL)
		return NULL;

	entry->key = key;
	entry->state = ENTRY_PENDING;
	entry->expires = now + UNSENT_LIFETIME;
	entry->asked = 0;
	sEntries->InsertUnchecked(entry);
	sPending.Add(entry);
	sEntryCount++;
	return entry;
}


/*!	Makes \a entry an answer (\a state) in force until \a expires. */
static void
set_answer(Entry* entry, uint8 state, bigtime_t expires)
{
	list_of(entry).Remove(entry);
	entry->state = state;
	entry->expires = expires;
	sAnswered.Add(entry);
}


// #pragma mark - the decider


/*!	Writes a message to the decider without waiting. Notices the decider's
	death (its port is gone). sLock must be held.
*/
static status_t
tell_decider(int32 code, const void* data, size_t size)
{
	if (sState != DECIDER_ATTACHED)
		return B_NO_INIT;

	status_t status = write_port_etc(sPort, code, data, size,
		B_RELATIVE_TIMEOUT, 0);
	if (status == B_BAD_PORT_ID) {
		dprintf("net_policy: the decider (team %" B_PRId32 ") is gone\n",
			sDecider);
		sState = DECIDER_GONE;
		sPort = -1;
		sDecider = -1;
		remove_entries(REMOVE_PENDING);
		sVerdictCondition.NotifyAll();
	}
	return status;
}


/*!	Asks about \a entry, unless it was asked about already. A question
	asked lasts ASK_AGAIN_AFTER; after that it is gone (see lookup()), and
	the next try asks again.
*/
static void
ask(Entry* entry, const sockaddr* local, const sockaddr* peer, bigtime_t now)
{
	if (entry->asked != 0)
		return;

	net_policy_question question;
	memset(&question, 0, sizeof(question));
	question.serial = ++sSerial;
	question.direction = entry->key.direction;
	question.protocol = entry->key.protocol;
	question.team = entry->key.team;
	copy_address(question.local, local);
	copy_address(question.peer, peer);

	if (tell_decider(NET_POLICY_QUESTION, &question, sizeof(question))
			== B_OK) {
		entry->asked = now;
		entry->expires = now + ASK_AGAIN_AFTER;
	}
		// on failure (a full port) it is asked again next time
}


/*!	The answer while the decider is gone, for a connection it never decided
	(\a entry is NULL or pending).
*/
static net_policy_result
gone(Entry* entry, const EntryKey& key, bigtime_t now)
{
	if (key.direction != NET_POLICY_OUTBOUND)
		return NET_POLICY_DENY;

	if (entry == NULL)
		entry = add_entry(key, now);
	if (entry != NULL)
		set_answer(entry, ENTRY_ALLOW, now + GONE_FLOW_LIFETIME);
	return NET_POLICY_ALLOW;
}


static net_policy_result
decide(const EntryKey& key, const sockaddr* local, const sockaddr* peer,
	bigtime_t timeout)
{
	bigtime_t now = system_time();
	const bigtime_t deadline = now + timeout;

	MutexLocker locker(sLock);

	if (sState == DECIDER_NONE)
		return NET_POLICY_ALLOW;

	Entry* entry = lookup(key, now);
	if (entry != NULL && entry->state != ENTRY_PENDING)
		return entry->state == ENTRY_ALLOW ? NET_POLICY_ALLOW : NET_POLICY_DENY;

	if (sState == DECIDER_GONE)
		return gone(entry, key, now);

	if (entry == NULL) {
		entry = add_entry(key, now);
		if (entry == NULL) {
			// out of memory: not known, as if the question went unanswered
			return NET_POLICY_PENDING;
		}
	}

	ask(entry, local, peer, now);

	// Wait for the answer, as long as the caller can.
	while (sState == DECIDER_ATTACHED && now < deadline) {
		sVerdictCondition.Wait(&sLock, B_ABSOLUTE_TIMEOUT, deadline);
		now = system_time();
		entry = lookup(key, now);
		if (entry != NULL && entry->state != ENTRY_PENDING) {
			return entry->state == ENTRY_ALLOW
				? NET_POLICY_ALLOW : NET_POLICY_DENY;
		}
	}

	if (sState == DECIDER_GONE)
		return gone(lookup(key, now), key, now);
	if (sState == DECIDER_NONE)
		return NET_POLICY_ALLOW;

	return NET_POLICY_PENDING;
}


/*!	Passes on a DNS answer \a buffer holds (the UDP payload). */
static void
pass_dns_answer(team_id team, net_buffer* buffer)
{
	if (sState != DECIDER_ATTACHED || buffer->size < 12
		|| buffer->size > MAX_DNS_MESSAGE) {
		return;
	}

	const size_t size = sizeof(net_policy_dns) + buffer->size;
	uint8* message = (uint8*)malloc(size);
	if (message == NULL)
		return;

	net_policy_dns* header = (net_policy_dns*)message;
	header->team = team;
	copy_address(header->server, buffer->source);
	if (sBufferModule->read(buffer, 0, message + sizeof(net_policy_dns),
			buffer->size) == B_OK) {
		MutexLocker locker(sLock);
		tell_decider(NET_POLICY_DNS_ANSWER, message, size);
	}
	free(message);
}


// #pragma mark - module API


static net_policy_result
policy_check_outbound(net_socket* socket, team_id team, const sockaddr* local,
	const sockaddr* peer, bigtime_t timeout)
{
	if (sState == DECIDER_NONE || peer == NULL || is_loopback(peer))
		return NET_POLICY_ALLOW;

	EntryKey key;
	memset(&key, 0, sizeof(key));
	key.direction = NET_POLICY_OUTBOUND;
	key.protocol = socket->protocol;
	key.team = team;
	if (!set_address(key, peer))
		return NET_POLICY_ALLOW;
	key.port = get_port(peer);

	return decide(key, local, peer, timeout);
}


static net_policy_result
policy_check_inbound(net_socket* socket, team_id owner, net_buffer* buffer)
{
	const sockaddr* peer = buffer->source;
	const sockaddr* local = buffer->destination;
	if (sState == DECIDER_NONE || peer == NULL || local == NULL
		|| is_loopback(peer)) {
		return NET_POLICY_ALLOW;
	}

	EntryKey key;
	memset(&key, 0, sizeof(key));
	key.protocol = socket->protocol;
	key.team = owner;
	if (!set_address(key, peer))
		return NET_POLICY_ALLOW;

	if (socket->protocol == IPPROTO_UDP) {
		// An answer to what the socket's program sent there: allowed when
		// sending was.
		key.direction = NET_POLICY_OUTBOUND;
		key.port = get_port(peer);
		{
			MutexLocker locker(sLock);
			Entry* entry = lookup(key, system_time());
			if (entry != NULL && entry->state == ENTRY_ALLOW) {
				locker.Unlock();
				if (key.port == 53)
					pass_dns_answer(owner, buffer);
				return NET_POLICY_ALLOW;
			}
		}
	}

	key.direction = NET_POLICY_INBOUND;
	key.port = get_port(local);
	return decide(key, local, peer, 0);
}


// #pragma mark - generic syscall


static bool
is_decider(void)
{
	return sState == DECIDER_ATTACHED && team_get_current_team_id() == sDecider;
}


static status_t
attach(void* buffer, size_t size)
{
	port_id port;
	if (size != sizeof(port) || !IS_USER_ADDRESS(buffer)
		|| user_memcpy(&port, buffer, sizeof(port)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	port_info info;
	if (get_port_info(port, &info) != B_OK)
		return B_BAD_PORT_ID;
	const team_id team = team_get_current_team_id();
	if (info.team != team)
		return B_NOT_ALLOWED;

	MutexLocker locker(sLock);
	if (sState == DECIDER_ATTACHED && sDecider != team
		&& get_port_info(sPort, &info) == B_OK) {
		return B_BUSY;
	}

	sPort = port;
	sDecider = team;
	sState = DECIDER_ATTACHED;
	remove_entries(REMOVE_ALL);
	dprintf("net_policy: team %" B_PRId32 " decides\n", team);
	return B_OK;
}


static status_t
set_verdicts(void* buffer, size_t size)
{
	if (size == 0 || size % sizeof(net_policy_verdict_info) != 0
		|| size / sizeof(net_policy_verdict_info) > MAX_VERDICTS
		|| !IS_USER_ADDRESS(buffer)) {
		return B_BAD_VALUE;
	}

	net_policy_verdict_info* verdicts = (net_policy_verdict_info*)malloc(size);
	if (verdicts == NULL)
		return B_NO_MEMORY;
	if (user_memcpy(verdicts, buffer, size) != B_OK) {
		free(verdicts);
		return B_BAD_ADDRESS;
	}

	const bigtime_t now = system_time();
	const size_t count = size / sizeof(net_policy_verdict_info);
	status_t status = B_OK;

	MutexLocker locker(sLock);
	if (!is_decider())
		status = B_NOT_ALLOWED;

	for (size_t i = 0; status == B_OK && i < count; i++) {
		const net_policy_verdict_info& verdict = verdicts[i];
		EntryKey key;
		memset(&key, 0, sizeof(key));
		key.direction = verdict.direction;
		key.protocol = verdict.protocol;
		key.team = verdict.team;
		if ((key.direction != NET_POLICY_OUTBOUND
				&& key.direction != NET_POLICY_INBOUND)
			|| (verdict.verdict != NET_POLICY_VERDICT_ALLOW
				&& verdict.verdict != NET_POLICY_VERDICT_DENY)
			|| !set_address(key, (const sockaddr*)&verdict.peer)) {
			status = B_BAD_VALUE;
			break;
		}
		key.port = get_port(key.direction == NET_POLICY_OUTBOUND
			? (const sockaddr*)&verdict.peer : (const sockaddr*)&verdict.local);

		Entry* entry = lookup(key, now);
		if (entry == NULL)
			entry = add_entry(key, now);
		if (entry == NULL) {
			status = B_NO_MEMORY;
			break;
		}
		set_answer(entry, verdict.verdict == NET_POLICY_VERDICT_ALLOW
				? ENTRY_ALLOW : ENTRY_DENY,
			verdict.seconds == 0 ? 0 : now + verdict.seconds * 1000000LL);
	}

	sVerdictCondition.NotifyAll();
	locker.Unlock();
	free(verdicts);
	return status;
}


static status_t
shutdown_connections(void* buffer, size_t size)
{
	net_policy_shutdown request;
	if (size != sizeof(request) || !IS_USER_ADDRESS(buffer)
		|| user_memcpy(&request, buffer, sizeof(request)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	{
		MutexLocker locker(sLock);
		if (!is_decider())
			return B_NOT_ALLOWED;
	}

	// The sockets are the stack's: it is loaded once a protocol asked us.
	net_socket_module_info* socketModule;
	if (get_module(NET_SOCKET_MODULE_NAME, (module_info**)&socketModule)
			!= B_OK) {
		return B_ERROR;
	}
	request.count = socketModule->shutdown_connections(request.team,
		(const sockaddr*)&request.peer);
	put_module(NET_SOCKET_MODULE_NAME);
	if (request.count < 0)
		return request.count;

	return user_memcpy(buffer, &request, sizeof(request));
}


static status_t
policy_syscall(const char* subsystem, uint32 function, void* buffer,
	size_t bufferSize)
{
	if (geteuid() != 0)
		return B_NOT_ALLOWED;

	switch (function) {
		case NET_POLICY_ATTACH:
			return attach(buffer, bufferSize);

		case NET_POLICY_DETACH:
		{
			MutexLocker locker(sLock);
			if (!is_decider())
				return B_NOT_ALLOWED;
			sState = DECIDER_NONE;
			sPort = -1;
			sDecider = -1;
			remove_entries(REMOVE_ALL);
			sVerdictCondition.NotifyAll();
			dprintf("net_policy: detached, everything is allowed\n");
			return B_OK;
		}

		case NET_POLICY_VERDICTS:
			return set_verdicts(buffer, bufferSize);

		case NET_POLICY_FLUSH:
		{
			MutexLocker locker(sLock);
			if (!is_decider())
				return B_NOT_ALLOWED;
			remove_entries(REMOVE_ANSWERED);
			return B_OK;
		}

		case NET_POLICY_SHUTDOWN:
			return shutdown_connections(buffer, bufferSize);
	}

	return B_BAD_VALUE;
}


// #pragma mark - module


static status_t
policy_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		{
			sVerdictCondition.Init(&sVerdictCondition, "net policy verdict");
			sEntries = new(std::nothrow) EntryTable;
			if (sEntries == NULL || sEntries->Init() != B_OK) {
				delete sEntries;
				return B_NO_MEMORY;
			}
			return register_generic_syscall(NET_POLICY_SYSCALLS,
				policy_syscall, 1, 0);
		}

		case B_MODULE_UNINIT:
			// not reached: the module is kept loaded (see below)
			unregister_generic_syscall(NET_POLICY_SYSCALLS, 1);
			remove_entries(REMOVE_ALL);
			delete sEntries;
			return B_OK;
	}

	return B_ERROR;
}


net_policy_module_info sPolicyModule = {
	{
		NET_POLICY_MODULE_NAME,
		// Never unloaded, as network/notifications: the protocols look it up
		// when they start, and the generic syscall must not race an unload.
		B_KEEP_LOADED,
		policy_std_ops
	},

	policy_check_outbound,
	policy_check_inbound
};

module_dependency module_dependencies[] = {
	{NET_BUFFER_MODULE_NAME, (module_info**)&sBufferModule},
	{}
};

module_info* modules[] = {
	(module_info*)&sPolicyModule,
	NULL
};
