/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BHttpRequest connects to the IPv6 address of a host first. When that
	fails, it must try the host's IPv4 address (#1594). "localhost" has both
	(::1 and 127.0.0.1 in the hosts file), so a server listening on only one
	of them shows whether the request falls back:
	- server on 127.0.0.1 only: ::1 refuses, the request must succeed over
	  IPv4. Before the fix it failed with "Connection refused".
	- server on ::1 only: the request succeeds at once, without a fallback.
	- no server: the request fails with "Connection refused".
	Pass -v to see the request's debug messages.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <DataIO.h>
#include <NetworkAddress.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolListener.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;


static bool sVerbose = false;


class Listener : public BUrlProtocolListener {
public:
	Listener()
		:
		fErrors(0)
	{
	}

	virtual void DebugMessage(BUrlRequest* caller,
		BUrlProtocolDebugMessage type, const char* text)
	{
		if (type == B_URL_PROTOCOL_DEBUG_ERROR)
			fErrors++;
		if (sVerbose)
			printf("    %s %s\n", type == B_URL_PROTOCOL_DEBUG_ERROR
				? "error:" : "debug:", text);
	}

	int fErrors;
};


static int
listen_on(int family, uint16 port)
{
	BNetworkAddress address(family, family == AF_INET ? "127.0.0.1" : "::1",
		port, B_NO_ADDRESS_RESOLUTION);
	int fd = socket(family, SOCK_STREAM, 0);
	if (fd < 0 || bind(fd, address, address.Length()) != 0
		|| listen(fd, 1) != 0) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}


static uint16
port_of(int fd)
{
	sockaddr_storage address;
	socklen_t length = sizeof(address);
	if (getsockname(fd, (sockaddr*)&address, &length) != 0)
		return 0;
	return BNetworkAddress(address).Port();
}


static int32
serve_one(void* data)
{
	int listener = (int)(addr_t)data;
	int client = accept(listener, NULL, NULL);
	if (client < 0)
		return errno;

	char request[4096];
	recv(client, request, sizeof(request), 0);

	const char* response = "HTTP/1.1 200 OK\r\n"
		"Content-Length: 2\r\n"
		"Connection: close\r\n"
		"\r\n"
		"ok";
	send(client, response, strlen(response), 0);
	close(client);
	return 0;
}


static status_t
fetch(uint16 port, int& errors)
{
	char url[64];
	snprintf(url, sizeof(url), "http://localhost:%d/", port);

	BMallocIO output;
	Listener listener;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output, &listener);
	if (request == NULL)
		return B_NO_MEMORY;
	request->SetTimeout(5000000);

	status_t status;
	wait_for_thread(request->Run(), &status);
	status = request->Status();
	if (status == B_OK && (output.BufferLength() != 2
			|| memcmp(output.Buffer(), "ok", 2) != 0))
		status = B_BAD_DATA;

	delete request;
	errors = listener.fErrors;
	return status;
}


// Runs one case: a server on family (0 for none) and a request to it.
static bool
test(const char* name, int family, status_t expected, int expectedErrors)
{
	// A port that is free on both loopback addresses.
	uint16 port = 0;
	for (int attempt = 0; attempt < 10 && port == 0; attempt++) {
		int v4 = listen_on(AF_INET, 0);
		port = v4 >= 0 ? port_of(v4) : 0;
		int v6 = port != 0 ? listen_on(AF_INET6, port) : -1;
		if (v6 < 0)
			port = 0;
		close(v4);
		close(v6);
	}
	if (port == 0) {
		printf("FAIL: %s: no free port\n", name);
		return false;
	}

	int server = -1;
	thread_id thread = -1;
	if (family != 0) {
		server = listen_on(family, port);
		if (server < 0) {
			printf("FAIL: %s: cannot listen: %s\n", name, strerror(errno));
			return false;
		}
		thread = spawn_thread(serve_one, "server", B_NORMAL_PRIORITY,
			(void*)(addr_t)server);
		resume_thread(thread);
	}

	int errors = 0;
	bigtime_t start = system_time();
	status_t status = fetch(port, errors);
	bigtime_t elapsed = system_time() - start;

	if (server >= 0) {
		// unblocks accept() if the request never connected
		close(server);
		status_t ignored;
		wait_for_thread(thread, &ignored);
	}

	bool ok = status == expected && errors == expectedErrors;
	printf("%s: %s: %s, %d connection error(s), %" B_PRIdBIGTIME " ms\n",
		ok ? "ok" : "FAIL", name, strerror(status), errors, elapsed / 1000);
	if (!ok) {
		printf("    expected %s, %d connection error(s)\n",
			strerror(expected), expectedErrors);
	}
	return ok;
}


int
main(int argc, char** argv)
{
	sVerbose = argc > 1 && strcmp(argv[1], "-v") == 0;

	// The test needs localhost to resolve to ::1 first, as BNetworkAddress
	// prefers IPv6.
	BNetworkAddress localhost("localhost", 80);
	if (localhost.InitCheck() != B_OK || localhost.Family() != AF_INET6) {
		printf("SKIP: localhost does not resolve to ::1 first (%s)\n",
			localhost.InitCheck() == B_OK
				? localhost.ToString().String()
				: strerror(localhost.InitCheck()));
		return 0;
	}

	bool ok = test("server on 127.0.0.1 only", AF_INET, B_OK, 1);
	ok &= test("server on ::1 only", AF_INET6, B_OK, 0);
	// Both addresses refuse: one error each.
	ok &= test("no server", 0, ECONNREFUSED, 2);

	return ok ? 0 : 1;
}
