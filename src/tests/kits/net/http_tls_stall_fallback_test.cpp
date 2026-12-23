/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	An https BHttpRequest to a server that accepts the connection and never
	answers the TLS handshake must time out once, with B_TIMED_OUT. The host
	could be reached, so trying its address of the other family (where
	nothing listens here) would only add a second timeout, or as here end
	with "Connection refused".

	Needs BSecureSocket to end a stalled handshake with B_TIMED_OUT
	(RenkuOS/Source#1820). Without that the request never ends, and the
	test fails after 10 times the timeout.
*/


#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <DataIO.h>
#include <NetworkAddress.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;


static const bigtime_t kTimeout = 2000000;

static BNetworkAddress sAddress;
static status_t sResult;


static int32
silent_server(void* data)
{
	int listener = (int)(addr_t)data;
	while (true) {
		// read the ClientHello, answer nothing, keep the connection open
		int client = accept(listener, NULL, NULL);
		if (client < 0)
			return errno;
		char buffer[4096];
		recv(client, buffer, sizeof(buffer), 0);
	}
}


static int32
request_thread(void*)
{
	char url[64];
	snprintf(url, sizeof(url), "https://localhost:%u/file", sAddress.Port());
	BMallocIO output;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output);
	if (request == NULL) {
		sResult = B_NO_MEMORY;
		return 0;
	}
	request->SetTimeout(kTimeout);
	thread_id thread = request->Run();
	wait_for_thread(thread, NULL);
	sResult = request->Status();
	delete request;
	return 0;
}


int
main()
{
	// Listen only where "localhost" resolves first, as BHttpRequest connects.
	sAddress.SetTo("localhost", (uint16)0);
	int listener = socket(sAddress.Family(), SOCK_STREAM, 0);
	socklen_t length = sAddress.Length();
	if (sAddress.InitCheck() != B_OK || listener < 0
		|| bind(listener, sAddress, length) != 0 || listen(listener, 5) != 0
		|| getsockname(listener, (sockaddr*)&sAddress.SockAddr(), &length)
			!= 0) {
		perror("listener");
		return 2;
	}
	printf("listening on %s\n", sAddress.ToString().String());

	resume_thread(spawn_thread(silent_server, "silent server",
		B_NORMAL_PRIORITY, (void*)(addr_t)listener));

	bigtime_t start = system_time();
	thread_id thread = spawn_thread(request_thread, "request",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(thread);

	if (wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 10 * kTimeout, NULL)
			!= B_OK) {
		printf("FAIL: still running after %" B_PRIdBIGTIME " s with a %"
			B_PRIdBIGTIME " s timeout\n", (system_time() - start) / 1000000,
			kTimeout / 1000000);
		return 1;
	}

	bigtime_t elapsed = system_time() - start;
	if (sResult != B_TIMED_OUT || elapsed < kTimeout
		|| elapsed >= 2 * kTimeout) {
		printf("FAIL: %s after %" B_PRIdBIGTIME " ms, expected %s after %"
			B_PRIdBIGTIME " ms\n", strerror(sResult), elapsed / 1000,
			strerror(B_TIMED_OUT), kTimeout / 1000);
		return 1;
	}

	printf("ok: timed out once, after %" B_PRIdBIGTIME " ms\n",
		elapsed / 1000);
	return 0;
}
