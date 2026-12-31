/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef NET_POLICY_H
#define NET_POLICY_H


/*!	Connection policy: lets one module decide which new connections the
	protocols open or accept.

	The protocols ask before a connection begins, never per packet of a
	connection already allowed:
	- TCP, going out: before the SYN of connect() is sent;
	- TCP, coming in: when a SYN reaches a listening socket;
	- UDP, going out: for each datagram (the module keeps the answer);
	- UDP, coming in: for each datagram delivered to a socket.

	A caller that can wait says how long; the others never wait.
	NET_POLICY_PENDING means that the answer is not known yet: the protocol
	holds back as if the packet had been lost (a SYN is retried, a datagram
	dropped) and asks again on the next try.
	Without a policy module everything is allowed, as before.

	The part below the kernel-only section is shared with userland: the
	module shipped with the system (network/policy) hands the decisions to
	one program, the decider, through the generic syscall NET_POLICY_SYSCALLS.
*/


#include <OS.h>

#include <sys/socket.h>


#define NET_POLICY_SYSCALLS			"network/policy"

// The version of this interface. The haiku package provides it as the
// resolvable net_policy (src/data/package_infos/generic/haiku), so that a
// firewall's package can require it; change both together.
#define NET_POLICY_VERSION			2

// generic syscall functions
#define NET_POLICY_ATTACH			1	// port_id: become the decider
#define NET_POLICY_DETACH			2	// no argument: stop deciding cleanly
#define NET_POLICY_VERDICTS			3	// net_policy_verdict_info[]
#define NET_POLICY_FLUSH			4	// no argument: forget every verdict
#define NET_POLICY_SHUTDOWN			5	// net_policy_shutdown (version 2)

// message codes written to the decider's port
#define NET_POLICY_QUESTION			'npQu'	// net_policy_question
#define NET_POLICY_DNS_ANSWER		'npDn'	// net_policy_dns, then the message

// net_policy_question::direction, net_policy_verdict_info::direction
#define NET_POLICY_OUTBOUND			1
#define NET_POLICY_INBOUND			2

// net_policy_verdict_info::verdict
#define NET_POLICY_VERDICT_ALLOW	1
#define NET_POLICY_VERDICT_DENY		2


/*!	A connection the decider is asked about. For an outbound one, \a peer is
	where it goes; for an inbound one, where it comes from, and \a local the
	listening address. \a team is the program: the caller of connect() or
	send() going out, the owner of the receiving socket coming in.
*/
typedef struct net_policy_question {
	uint32					serial;
	uint8					direction;
	uint8					protocol;	// IPPROTO_TCP or IPPROTO_UDP
	uint16					_reserved;
	team_id					team;
	struct sockaddr_storage	local;
	struct sockaddr_storage	peer;
} net_policy_question;

/*!	The decider's answer, kept for \a seconds (0: until NET_POLICY_FLUSH).
	Going out, it applies to \a team reaching \a peer's address and port;
	coming in, to \a peer's address reaching \a team on \a local's port
	(the other parts of \a local and the port of \a peer are ignored).
*/
typedef struct net_policy_verdict_info {
	uint8					direction;
	uint8					protocol;
	uint8					verdict;
	uint8					_reserved;
	team_id					team;
	uint32					seconds;
	struct sockaddr_storage	local;
	struct sockaddr_storage	peer;
} net_policy_verdict_info;

/*!	Cuts established connections that the decider now denies: shuts down
	(SHUT_RDWR) the connected TCP and UDP sockets of \a team (-1: of every
	team) whose peer matches \a peer. An empty address in \a peer matches
	any address, port 0 any port. Returns how many in \a count.
	Connections waiting for accept() are cut too, and a connection still
	being made is given up. It's an orderly shutdown: what is already
	queued to send still goes out. \a team is the team the decider was
	asked about: the one that called connect(), or for an accepted
	connection the team of the listening socket. This holds for UDP too,
	although UDP asks the decider about the team that sends, which can
	differ from the one that connected. A connection that failed or is
	over isn't counted.
*/
typedef struct net_policy_shutdown {
	team_id					team;
	int32					count;		// out
	struct sockaddr_storage	peer;
} net_policy_shutdown;

/*!	A DNS answer a program received over UDP, for naming the addresses it
	connects to next. The DNS message follows this header in the port
	message.
*/
typedef struct net_policy_dns {
	team_id					team;
	struct sockaddr_storage	server;
} net_policy_dns;


#ifdef _KERNEL_MODE

#include <module.h>

struct net_buffer;
struct net_socket;


#define NET_POLICY_MODULE_NAME		"network/policy/v1"

typedef enum net_policy_result {
	NET_POLICY_ALLOW = 0,
	NET_POLICY_DENY,
	NET_POLICY_PENDING
} net_policy_result;

struct net_policy_module_info {
	module_info	info;

	/*!	A new connection or datagram from \a team on \a socket, from
		\a local to \a peer. Waits up to \a timeout for an answer not
		known yet (0: doesn't wait); no lock may be held then.
	*/
	net_policy_result	(*check_outbound)(struct net_socket* socket,
							team_id team, const struct sockaddr* local,
							const struct sockaddr* peer, bigtime_t timeout);

	/*!	A SYN or datagram from \a buffer's source to \a socket. Never
		blocks; may be called with protocol locks held. For UDP, \a buffer
		starts at the payload.
	*/
	net_policy_result	(*check_inbound)(struct net_socket* socket,
							team_id owner, struct net_buffer* buffer);
};

#endif	// _KERNEL_MODE


#endif	// NET_POLICY_H
