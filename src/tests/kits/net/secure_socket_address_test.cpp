/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A server reached by its IP address must have a certificate for that
	address. BSecureSocket looked for it among the DNS names, and refused a
	valid certificate.
*/


#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <NetworkAddress.h>
#include <OS.h>
#include <SecureSocket.h>

#include "TestCertificate.h"


static const char* kTrustPath = "/tmp/secure_socket_address_test.pem";

static int sListener = -1;
static bool sNameSent;


static int32
server(void* context)
{
	int client = accept(sListener, NULL, NULL);
	if (client < 0)
		return errno;

	SSL* ssl = SSL_new((SSL_CTX*)context);
	SSL_set_fd(ssl, client);
	SSL_accept(ssl);
	sNameSent = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name) != NULL;
	SSL_free(ssl);
	close(client);
	return 0;
}


static uint16
listen_on(sockaddr* address, socklen_t length)
{
	close(sListener);
	sListener = socket(address->sa_family, SOCK_STREAM, 0);
	if (sListener < 0 || bind(sListener, address, length) != 0
		|| listen(sListener, 5) != 0
		|| getsockname(sListener, address, &length) != 0) {
		perror("listener");
		exit(2);
	}

	timeval timeout = {10, 0};
	setsockopt(sListener, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

	return address->sa_family == AF_INET
		? ntohs(((sockaddr_in*)address)->sin_port)
		: ntohs(((sockaddr_in6*)address)->sin6_port);
}


static bool
test(const char* host, uint16 port, const char* names, SSL_CTX* context,
	bool expected)
{
	thread_id thread = spawn_thread(server, "server", B_NORMAL_PRIORITY,
		context);
	resume_thread(thread);

	BSecureSocket socket;
	status_t status = socket.Connect(BNetworkAddress(host, port,
		B_UNCONFIGURED_ADDRESS_FAMILIES), 5000000);
	socket.Disconnect();
	wait_for_thread(thread, NULL);

	bool ok = (status == B_OK) == expected && !sNameSent;
	printf("%s: %s, certificate for %s: %s%s\n", ok ? "ok" : "FAIL", host,
		names, strerror(status), sNameSent ? ", sent as the server name" : "");
	return ok;
}


int
main()
{
	unlink(kTrustPath);

	// The certificates must all be there before the first connection
	SSL_CTX* right = create_test_server_context("IP:127.0.0.1", kTrustPath);
	SSL_CTX* wrong = create_test_server_context("IP:127.0.0.2", kTrustPath);
	SSL_CTX* right6 = create_test_server_context("IP:::1", kTrustPath);

	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	uint16 port = listen_on((sockaddr*)&address, sizeof(address));
	bool ok = test("127.0.0.1", port, "127.0.0.1", right, true);
	ok = test("127.0.0.1", port, "127.0.0.2", wrong, false) && ok;

	sockaddr_in6 address6;
	memset(&address6, 0, sizeof(address6));
	address6.sin6_family = AF_INET6;
	address6.sin6_addr = in6addr_loopback;
	port = listen_on((sockaddr*)&address6, sizeof(address6));
	ok = test("[::1]", port, "::1", right6, true) && ok;
	ok = test("::1%1", port, "::1", right6, true) && ok;
	unlink(kTrustPath);
	return ok ? 0 : 1;
}
