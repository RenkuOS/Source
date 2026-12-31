/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Follows a redirect to a response whose status line arrives in two pieces.
	The status of the redirect was still set after the first piece, so the
	data of the response was dropped, and the request ended with B_OK.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <DataIO.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;


static int32
server(void* data)
{
	int listener = (int)(addr_t)data;
	char request[4096];

	int client = accept(listener, NULL, NULL);
	if (client < 0)
		return errno;
	recv(client, request, sizeof(request), 0);
	const char* redirect = "HTTP/1.1 302 Found\r\n"
		"Location: /file\r\n"
		"Content-Length: 0\r\n\r\n";
	send(client, redirect, strlen(redirect), 0);
	close(client);

	client = accept(listener, NULL, NULL);
	if (client < 0)
		return errno;
	recv(client, request, sizeof(request), 0);
	send(client, "HTTP/1.1 2", 10, 0);
	snooze(300000);
	const char* rest = "00 OK\r\nContent-Length: 4\r\n\r\ndata";
	send(client, rest, strlen(rest), 0);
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
		|| listen(listener, 2) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		perror("listener");
		return 2;
	}
	resume_thread(spawn_thread(server, "server", B_NORMAL_PRIORITY,
		(void*)(addr_t)listener));

	char url[64];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/", ntohs(address.sin_port));

	BMallocIO output;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output);
	if (request == NULL) {
		printf("FAIL: no request for %s\n", url);
		return 1;
	}
	request->SetTimeout(5000000);
	wait_for_thread(request->Run(), NULL);

	bool ok = request->Status() == B_OK && output.BufferLength() == 4
		&& memcmp(output.Buffer(), "data", 4) == 0;
	printf("%s: %s, %" B_PRIuSIZE " bytes\n", ok ? "ok" : "FAIL",
		strerror(request->Status()), output.BufferLength());
	return ok ? 0 : 1;
}
