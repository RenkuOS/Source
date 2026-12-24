/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a UDP multicast datagram is delivered only to the sockets
	it is addressed to: those that joined the group and are bound to the
	datagram's destination port, and to its group address or to no address.

		multicast_port_test [-6] [<interface>]
		multicast_port_test [-6] receive [<interface>]
		multicast_port_test [-6] send [<interface>]

	Without a mode it sends to itself, through the route to the group, which
	needs the system to loop multicast back on that interface; if no IPv6
	datagram comes back at all, the test is skipped. With "receive" on one
	machine and "send" on another one on the same link, the datagrams cross
	the link. The interface is the first one that is not a loopback
	interface if none is named.

	Six sockets join the group on the interface:

		A	any address, first port
		B	any address, second port
		C	any address, third port
		D	any address, third port
		E	the group's address, first port
		F	another group's address, first port

	The sender then sends datagrams to the group on the first and on the
	third port. A and E must receive every datagram sent to the first port
	once, and nothing else; C and D every datagram sent to the third port
	once, and nothing else; B and F must receive nothing.

	The receiver waits up to two minutes for the first datagram and stops
	four seconds after it. It exits with 0 if all of that held, with 1 if
	not.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/time.h>
#include <unistd.h>


#define SOCKET_COUNT	6
#define MAX_ROUNDS		64

static const char* kGroup4 = "239.255.11.43";
static const char* kOtherGroup4 = "239.255.11.44";
static const char* kGroup6 = "ff12::1143";
static const char* kOtherGroup6 = "ff12::1144";
static const unsigned short kPorts[3] = { 51143, 51144, 51145 };

struct member {
	const char*	name;
	int			port;
		/* index into kPorts */
	int			bind_to;
		/* 0: any address, 1: the group, 2: the other group */
	int			expects;
		/* whether it gets the datagrams sent to its port */
	int			fd;
	int			received[3];
	int			duplicates;
	char		seen[MAX_ROUNDS];
};

static struct member sMembers[SOCKET_COUNT] = {
	{ "A (any address, first port)", 0, 0, 1 },
	{ "B (any address, second port)", 1, 0, 0 },
	{ "C (any address, third port)", 2, 0, 1 },
	{ "D (any address, third port)", 2, 0, 1 },
	{ "E (group address, first port)", 0, 1, 1 },
	{ "F (other group's address, first port)", 0, 2, 0 }
};

static int sFamily = AF_INET;
static unsigned sIndex;
static char sInterface[IF_NAMESIZE];


static int
usage(void)
{
	fprintf(stderr, "usage: multicast_port_test [-6] [send|receive] "
		"[<interface>]\n");
	return 2;
}


static int
find_interface(const char* name)
{
	struct if_nameindex* list;
	struct if_nameindex* i;

	if (name != NULL) {
		sIndex = if_nametoindex(name);
		if (sIndex == 0) {
			fprintf(stderr, "no interface %s\n", name);
			return -1;
		}
		strlcpy(sInterface, name, sizeof(sInterface));
		return 0;
	}

	list = if_nameindex();
	for (i = list; i != NULL && i->if_index != 0; i++) {
		if (strstr(i->if_name, "loop") == NULL) {
			sIndex = i->if_index;
			strlcpy(sInterface, i->if_name, sizeof(sInterface));
			break;
		}
	}
	if (list != NULL)
		if_freenameindex(list);
	return sIndex != 0 ? 0 : -1;
}


/*!	Fills in the group's (or, with \a other, the other group's) address and
	the port of index \a port, or no port if that is negative.
*/
static socklen_t
group_address(struct sockaddr_storage* storage, int other, int port)
{
	memset(storage, 0, sizeof(*storage));

	if (sFamily == AF_INET) {
		struct sockaddr_in* address = (struct sockaddr_in*)storage;
		address->sin_len = sizeof(*address);
		address->sin_family = AF_INET;
		if (port >= 0)
			address->sin_port = htons(kPorts[port]);
		inet_pton(AF_INET, other ? kOtherGroup4 : kGroup4,
			&address->sin_addr);
		return sizeof(*address);
	} else {
		struct sockaddr_in6* address = (struct sockaddr_in6*)storage;
		address->sin6_len = sizeof(*address);
		address->sin6_family = AF_INET6;
		if (port >= 0)
			address->sin6_port = htons(kPorts[port]);
		inet_pton(AF_INET6, other ? kOtherGroup6 : kGroup6,
			&address->sin6_addr);
		address->sin6_scope_id = sIndex;
		return sizeof(*address);
	}
}


static int
open_member(struct member* member)
{
	struct sockaddr_storage address;
	struct group_req request;
	socklen_t length;
	int one = 1;

	int fd = socket(sFamily, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}

	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));

	length = group_address(&address, member->bind_to == 2, member->port);
	if (member->bind_to == 0) {
		if (sFamily == AF_INET) {
			((struct sockaddr_in*)&address)->sin_addr.s_addr = INADDR_ANY;
		} else {
			struct sockaddr_in6* address6 = (struct sockaddr_in6*)&address;
			memset(&address6->sin6_addr, 0, sizeof(address6->sin6_addr));
			address6->sin6_scope_id = 0;
		}
	}
	if (bind(fd, (struct sockaddr*)&address, length) != 0) {
		printf("%s: bind: %s\n", member->name, strerror(errno));
		close(fd);
		return -1;
	}

	memset(&request, 0, sizeof(request));
	request.gr_interface = sIndex;
	group_address(&request.gr_group, 0, -1);
	if (sFamily == AF_INET6)
		((struct sockaddr_in6*)&request.gr_group)->sin6_scope_id = 0;
	if (setsockopt(fd, sFamily == AF_INET ? IPPROTO_IP : IPPROTO_IPV6,
			MCAST_JOIN_GROUP, &request, sizeof(request)) != 0) {
		printf("%s: MCAST_JOIN_GROUP: %s\n", member->name, strerror(errno));
		close(fd);
		return -1;
	}

	member->fd = fd;
	return 0;
}


/*!	Opens the socket that sends to the group. With \a chooseInterface the
	datagrams leave through the interface whatever the routes say, which two
	machines on a link without a route to the group need. Without, they
	take the route to the group, normally the default route.
*/
static int
open_sender(int chooseInterface)
{
	int fd = socket(sFamily, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}

	if (sFamily == AF_INET) {
		struct ifreq request;
		struct in_addr address;
		struct sockaddr_in local;
		unsigned char ttl = 1;

		memset(&request, 0, sizeof(request));
		strlcpy(request.ifr_name, sInterface, sizeof(request.ifr_name));
		if (ioctl(fd, SIOCGIFADDR, &request, sizeof(request)) != 0) {
			perror("SIOCGIFADDR");
			close(fd);
			return -1;
		}
		address = ((struct sockaddr_in*)&request.ifr_addr)->sin_addr;

		/* send from the interface's address, whatever the routes say */
		memset(&local, 0, sizeof(local));
		local.sin_len = sizeof(local);
		local.sin_family = AF_INET;
		local.sin_addr = address;
		if (bind(fd, (struct sockaddr*)&local, sizeof(local)) != 0) {
			perror("bind");
			close(fd);
			return -1;
		}
		if (chooseInterface && setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF,
				&address, sizeof(address)) != 0) {
			perror("IP_MULTICAST_IF");
			close(fd);
			return -1;
		}
		setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
	} else {
		unsigned int index = sIndex;
		if (chooseInterface && setsockopt(fd, IPPROTO_IPV6,
				IPV6_MULTICAST_IF, &index, sizeof(index)) != 0) {
			perror("IPV6_MULTICAST_IF");
			close(fd);
			return -1;
		}
	}

	return fd;
}


/*!	Sends one datagram to the group on the first and one on the third port.
	Their text names the port and the round, so that the receiver can tell
	a copy from another datagram.
*/
static int
send_round(int fd, unsigned long run, int round)
{
	static const int kTargets[2] = { 0, 2 };
	int i;

	for (i = 0; i < 2; i++) {
		struct sockaddr_storage group;
		char message[64];
		socklen_t length = group_address(&group, 0, kTargets[i]);

		snprintf(message, sizeof(message), "multicast_port_test %lu %d %d",
			run, kTargets[i], round);
		if (sendto(fd, message, strlen(message), 0, (struct sockaddr*)&group,
				length) < 0) {
			printf("sendto port %u: %s\n", kPorts[kTargets[i]],
				strerror(errno));
			return -1;
		}
	}
	return 0;
}


static long
milliseconds(void)
{
	struct timeval now;
	gettimeofday(&now, NULL);
	return (long)(now.tv_sec % 100000) * 1000 + now.tv_usec / 1000;
}


/*!	Reads what the members have received for \a timeout milliseconds, from
	the first datagram on if \a firstTimeout is not zero: that is how long
	to wait for it. Returns the number of datagrams.
*/
static int
collect(long firstTimeout, long timeout)
{
	static unsigned long sRun;
	static int sHaveRun;
	struct pollfd pollers[SOCKET_COUNT];
	long end = milliseconds() + (firstTimeout != 0 ? firstTimeout : timeout);
	int waitingForFirst = firstTimeout != 0;
	int total = 0;
	int i;

	for (i = 0; i < SOCKET_COUNT; i++) {
		pollers[i].fd = sMembers[i].fd;
		pollers[i].events = POLLIN;
	}

	for (;;) {
		long left = end - milliseconds();
		if (left <= 0 || poll(pollers, SOCKET_COUNT, left) <= 0)
			break;

		for (i = 0; i < SOCKET_COUNT; i++) {
			struct member* member = &sMembers[i];
			char buffer[64];
			unsigned long run;
			int port, round;
			ssize_t length;

			if ((pollers[i].revents & POLLIN) == 0)
				continue;
			length = recv(member->fd, buffer, sizeof(buffer) - 1,
				MSG_DONTWAIT);
			if (length < 0)
				continue;
			buffer[length] = '\0';
			if (sscanf(buffer, "multicast_port_test %lu %d %d", &run, &port,
					&round) != 3 || port < 0 || port > 2) {
				continue;
			}

			/* only the datagrams of one run of the sender count */
			if (!sHaveRun) {
				sRun = run;
				sHaveRun = 1;
			} else if (run != sRun)
				continue;

			if (waitingForFirst) {
				waitingForFirst = 0;
				end = milliseconds() + timeout;
			}

			total++;
			member->received[port]++;
			if (port == member->port && round >= 0 && round < MAX_ROUNDS) {
				if (member->seen[round])
					member->duplicates++;
				member->seen[round] = 1;
			}
		}
	}

	return total;
}


static int
check(void)
{
	int failures = 0;
	int i, port;

	for (i = 0; i < SOCKET_COUNT; i++) {
		struct member* member = &sMembers[i];
		int foreign = 0;
		int own = member->received[member->port];
		int failed = 0;

		for (port = 0; port < 3; port++) {
			if (port != member->port)
				foreign += member->received[port];
		}

		if (foreign != 0)
			failed = 1;
		if (member->expects && (own == 0 || member->duplicates != 0))
			failed = 1;
		if (!member->expects && own != 0)
			failed = 1;

		printf("%s: socket %s (port %u): %d for its port (%s, %d more than "
			"once), %d for other ports\n", failed ? "FAIL" : "ok", member->name,
			kPorts[member->port], own,
			member->expects ? "expected some" : "expected none",
			member->duplicates, foreign);
		failures += failed;
	}

	return failures;
}


int
main(int argc, char** argv)
{
	enum { kSelf, kSend, kReceive } mode = kSelf;
	const char* interface = NULL;
	unsigned long run;
	int sender = -1;
	int failures;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-6") == 0)
			sFamily = AF_INET6;
		else if (strcmp(argv[i], "send") == 0)
			mode = kSend;
		else if (strcmp(argv[i], "receive") == 0)
			mode = kReceive;
		else if (argv[i][0] == '-')
			return usage();
		else
			interface = argv[i];
	}

	if (find_interface(interface) != 0) {
		printf("SKIP: no interface other than loopback\n");
		return 0;
	}
	printf("interface %u: %s, %s\n", sIndex, sInterface,
		sFamily == AF_INET ? "IPv4" : "IPv6");

	run = (unsigned long)getpid() * 1000 + milliseconds() % 1000;

	if (mode != kReceive) {
		sender = open_sender(mode == kSend);
		if (sender < 0)
			return 1;
	}

	if (mode == kSend) {
		for (i = 0; i < 10; i++) {
			if (send_round(sender, run, i) != 0)
				return 1;
			usleep(300000);
		}
		printf("sent 10 rounds to %s ports %u and %u\n",
			sFamily == AF_INET ? kGroup4 : kGroup6, kPorts[0], kPorts[2]);
		return 0;
	}

	for (i = 0; i < SOCKET_COUNT; i++) {
		if (open_member(&sMembers[i]) != 0) {
			printf("FAIL\n");
			return 1;
		}
	}

	if (mode == kSelf) {
		failures = 0;
		for (i = 0; i < 3; i++) {
			if (send_round(sender, run, i) != 0)
				failures++;
		}
		if (collect(0, 1000) == 0 && failures == 0 && sFamily == AF_INET6) {
			/* IPv4 multicast is looped back; for IPv6 that is not in yet */
			printf("SKIP: no datagram came back: IPv6 multicast is not "
				"looped back, use two machines\n");
			return 0;
		}
	} else {
		failures = 0;
		if (collect(120000, 4000) == 0) {
			printf("FAIL: no datagram arrived\n");
			failures++;
		}
	}

	failures += check();
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
