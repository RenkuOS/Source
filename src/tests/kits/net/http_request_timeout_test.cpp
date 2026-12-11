/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A timeout set on a BHttpRequest before Run() must apply: a server that
	sends the headers and part of the body and then goes quiet without
	closing ends the request with B_TIMED_OUT. Before the fix the timeout
	was dropped (there was no socket yet to set it on) and the request
	waited forever.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <DataIO.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;


static const bigtime_t kTimeout = 2000000;


static int32
quiet_server(void* data)
{
	int listener = (int)(addr_t)data;
	int client = accept(listener, NULL, NULL);
	if (client < 0)
		return errno;

	char request[4096];
	recv(client, request, sizeof(request), 0);

	const char* response = "HTTP/1.1 200 OK\r\n"
		"Content-Type: application/octet-stream\r\n"
		"Content-Length: 1000\r\n"
		"\r\n"
		"only part of the body";
	send(client, response, strlen(response), 0);

	// go quiet, but keep the connection open
	snooze(30000000);
	close(client);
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

	thread_id server = spawn_thread(quiet_server, "quiet server",
		B_NORMAL_PRIORITY, (void*)(addr_t)listener);
	resume_thread(server);

	char url[64];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/file",
		ntohs(address.sin_port));

	BMallocIO output;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output);
	if (request == NULL) {
		printf("FAIL: no request for %s\n", url);
		return 1;
	}
	request->SetTimeout(kTimeout);

	bigtime_t start = system_time();
	thread_id thread = request->Run();

	// give it the timeout and some slack
	status_t status;
	while ((status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
			100000, NULL)) == B_TIMED_OUT
		&& system_time() - start < 5 * kTimeout) {
	}

	if (status == B_TIMED_OUT) {
		printf("FAIL: request still running %" B_PRIdBIGTIME " s after a %"
			B_PRIdBIGTIME " s timeout\n", (system_time() - start) / 1000000,
			kTimeout / 1000000);
		// the request thread is blocked in recv(); exiting takes it down
		return 1;
	}

	bigtime_t elapsed = system_time() - start;
	status_t result = request->Status();
	if (result != B_TIMED_OUT) {
		printf("FAIL: request ended with %s, expected %s\n",
			strerror(result), strerror(B_TIMED_OUT));
		return 1;
	}
	if (elapsed < kTimeout) {
		printf("FAIL: request timed out after %" B_PRIdBIGTIME
			" ms, sooner than the %" B_PRIdBIGTIME " ms timeout\n",
			elapsed / 1000, kTimeout / 1000);
		return 1;
	}

	printf("ok: request timed out after %" B_PRIdBIGTIME " ms (%s)\n",
		elapsed / 1000, strerror(result));
	return 0;
}
