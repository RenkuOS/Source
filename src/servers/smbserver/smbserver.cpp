/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * smbserver: native userspace SMB2/3 file server for RenkuOS.
 *
 * Design notes: single process, one thread per client connection --
 * the platform's threads are first-class and cheap, and at the scale
 * folder sharing operates (a handful of clients) a thread per
 * connection is simpler and more robust than event machinery. There
 * is no fork anywhere, deliberately: this program exists because the
 * fork-per-connection model of samba's smbd is incompatible with the
 * platform's pthread semantics (see the sharing series design notes).
 */

#include "Connection.h"

#include <stdio.h>

#include <vector>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <ShareRegistry.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <new>


static const uint16 kSmbPort = 445;

// bound on simultaneous client connections. Folder sharing serves a
// handful of machines; 64 is far beyond real use and bounds the
// memory and descriptors unauthenticated clients can pin down
// (each connection holds at most a frame-sized allocation).
static const int32 kMaxConnections = 64;

int32 gActiveConnections = 0;


int
main(int argc, char** argv)
{
	bool foreground = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--foreground") == 0 || strcmp(argv[i], "-f") == 0)
			foreground = true;
	}
	(void)foreground;
		// the server never daemonizes itself; service management decides
		// how it is launched, like every other server on the system

	int listener = socket(AF_INET, SOCK_STREAM, 0);
	if (listener < 0) {
		fprintf(stderr, "smbserver: socket: %s\n", strerror(errno));
		return 1;
	}
	int one = 1;
	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = INADDR_ANY;
	address.sin_port = htons(kSmbPort);

	if (bind(listener, (struct sockaddr*)&address, sizeof(address)) != 0) {
		fprintf(stderr, "smbserver: bind port %u: %s\n", kSmbPort, strerror(errno));
		return 1;
	}
	if (listen(listener, 8) != 0) {
		fprintf(stderr, "smbserver: listen: %s\n", strerror(errno));
		return 1;
	}

	BPrivate::BShareRegistry registry;
	if (registry.InitCheck() != B_OK) {
		fprintf(stderr, "smbserver: share registry unavailable\n");
		return 1;
	}

	std::vector<BPrivate::BShareInfo> shares;
	if (registry.ListShares(shares) == B_OK) {
		printf("smbserver: listening on port %u, %zu share%s registered\n",
			kSmbPort, shares.size(), shares.size() == 1 ? "" : "s");
		for (size_t i = 0; i < shares.size(); i++) {
			printf("  share \"%s\" -> %s%s\n", shares[i].name.String(),
				shares[i].path.String(),
				shares[i].guestAccess ? "" : " (no guest access -- unreachable"
					" until authentication lands)");
		}
	} else {
		printf("smbserver: listening on port %u\n", kSmbPort);
	}
	fflush(stdout);

	// a client that vanishes mid-answer must not kill the server:
	// SIGPIPE is ignored process-wide and sends carry MSG_NOSIGNAL
	signal(SIGPIPE, SIG_IGN);

	for (;;) {
		int client = accept(listener, NULL, NULL);
		if (client < 0) {
			// accept errors are almost always transient (running out
			// of descriptors while clients churn, interrupts); the
			// server must outlive them rather than exit for everyone.
			// EBADF means the listener itself is gone -- nothing left
			// to serve on.
			if (errno == EBADF)
				break;
			snooze(100000);
			continue;
		}

		// reserve the slot before the thread exists: counting only in
		// the thread itself would let a burst of simultaneous clients
		// all pass the check before any of them started
		if (atomic_add(&gActiveConnections, 1) >= kMaxConnections) {
			atomic_add(&gActiveConnections, -1);
			close(client);
			snooze(100000);
			continue;
		}

		int noDelay = 1;
		setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));

		Connection* connection = new(std::nothrow) Connection(client, &registry);
		if (connection == NULL) {
			atomic_add(&gActiveConnections, -1);
			close(client);
			continue;
		}
		thread_id thread = spawn_thread(Connection::_ThreadEntry, "smb client",
			B_NORMAL_PRIORITY, connection);
		if (thread < 0 || resume_thread(thread) != B_OK) {
			atomic_add(&gActiveConnections, -1);
			delete connection;
			continue;
		}
	}
	close(listener);
	return 0;
}
