/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BSecureSocket::Connect() against a server that accepts the connection
	and never answers the TLS ClientHello must give up when the timeout runs
	out, with B_TIMED_OUT. Before the fix the handshake was retried every
	time the socket timed out, so it never ended.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <NetworkAddress.h>
#include <OS.h>
#include <SecureSocket.h>


static const bigtime_t kTimeout = 2000000;


static int32
silent_server(void* data)
{
	int listener = (int)(addr_t)data;
	int client = accept(listener, NULL, NULL);
	if (client < 0)
		return errno;

	// read the ClientHello, answer nothing, keep the connection open
	char buffer[4096];
	recv(client, buffer, sizeof(buffer), 0);
	snooze(60000000);
	close(client);
	return 0;
}


static uint16 sPort;
static status_t sResult;


static int32
connect_thread(void*)
{
	BSecureSocket socket;
	sResult = socket.Connect(BNetworkAddress("127.0.0.1", sPort), kTimeout);
	return 0;
}


int
main()
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (listener < 0 || bind(listener, (sockaddr*)&address, length) != 0
		|| listen(listener, 1) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		perror("listener");
		return 2;
	}
	sPort = ntohs(address.sin_port);

	resume_thread(spawn_thread(silent_server, "silent server",
		B_NORMAL_PRIORITY, (void*)(addr_t)listener));

	bigtime_t start = system_time();
	thread_id thread = spawn_thread(connect_thread, "connect",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(thread);

	if (wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 10 * kTimeout, NULL)
			!= B_OK) {
		printf("FAIL: handshake still running after %" B_PRIdBIGTIME
			" s with a %" B_PRIdBIGTIME " s timeout\n",
			(system_time() - start) / 1000000, kTimeout / 1000000);
		return 1;
	}

	bigtime_t elapsed = system_time() - start;
	if (sResult != B_TIMED_OUT || elapsed < kTimeout) {
		printf("FAIL: Connect() returned %s after %" B_PRIdBIGTIME
			" ms, expected %s after %" B_PRIdBIGTIME " ms\n",
			strerror(sResult), elapsed / 1000, strerror(B_TIMED_OUT),
			kTimeout / 1000);
		return 1;
	}

	printf("ok: handshake timed out after %" B_PRIdBIGTIME " ms\n",
		elapsed / 1000);
	return 0;
}
