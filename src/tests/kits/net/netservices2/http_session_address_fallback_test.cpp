/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	BHttpSession connects to the IPv6 address of a host first. When the host
	cannot be reached there, it must try the IPv4 address, and must not wait
	long for the first one. "localhost" has both addresses (::1 and 127.0.0.1
	in the hosts file), so what listens on each of them decides the case.

	An address that never answers is a listening socket with a full backlog:
	the TCP stack drops further SYNs, so a connect hangs as it does on a
	network that announces IPv6 without routing it.

	The case with the unanswered TLS handshake needs a libbnetapi.so that ends
	such a handshake (3cddafac8a).

	Every case has a time limit, as an unfixed session can hang forever.
	Pass a case number to run only that one.
*/


#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <vector>

#include <HttpRequest.h>
#include <HttpResult.h>
#include <HttpSession.h>
#include <NetServicesDefs.h>
#include <NetworkAddress.h>
#include <OS.h>
#include <Url.h>

using namespace BPrivate::Network;


static const bigtime_t kSecond = 1000000;
static const bigtime_t kCaseLimit = 20 * kSecond;

enum ServerMode {
	kNone,			// nothing listens: the connect is refused
	kHttp,			// answers "ok"
	kGarbage,		// answers with something that is neither HTTP nor TLS
	kSilent,		// accepts and reads, never answers
	kUnanswered,	// the connect hangs
};

// What a request ended with: B_OK, B_CANCELED or the error code
struct Outcome {
	status_t	status;
	bigtime_t	elapsed;
};


static int
listen_on(int family, uint16 port, int backlog)
{
	BNetworkAddress address(family, family == AF_INET ? "127.0.0.1" : "::1", port,
		B_NO_ADDRESS_RESOLUTION);
	int fd = socket(family, SOCK_STREAM, 0);
	if (fd >= 0 && bind(fd, address, address.Length()) == 0 && listen(fd, backlog) == 0)
		return fd;
	close(fd);
	return -1;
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


//! A port that is free on both loopback addresses.
static uint16
free_port()
{
	for (int attempt = 0; attempt < 10; attempt++) {
		int v4 = listen_on(AF_INET, 0, 1);
		uint16 port = port_of(v4);
		int v6 = listen_on(AF_INET6, port, 1);
		close(v4);
		close(v6);
		if (port != 0 && v6 >= 0)
			return port;
	}
	printf("FAIL: no free port\n");
	exit(2);
}


/*!	One address of localhost. The sockets and the thread are left to the end of
	the program, as the thread may be blocked in them.
*/
class Server {
public:
	Server(int family, uint16 port, ServerMode mode)
		:
		fMode(mode)
	{
		if (mode == kNone)
			return;

		fListener = listen_on(family, port, mode == kUnanswered ? 1 : 5);
		if (fListener < 0) {
			printf("FAIL: cannot listen: %s\n", strerror(errno));
			exit(2);
		}
		if (mode == kUnanswered)
			_FillBacklog(family, port);
		else
			resume_thread(spawn_thread(_Serve, "server", B_NORMAL_PRIORITY, this));
	}

	int32 Connections() { return atomic_get(&fConnections); }

private:
	void _FillBacklog(int family, uint16 port)
	{
		BNetworkAddress address(family, family == AF_INET ? "127.0.0.1" : "::1", port,
			B_NO_ADDRESS_RESOLUTION);
		for (int i = 0; i < 20; i++) {
			int fd = socket(family, SOCK_STREAM, 0);
			fcntl(fd, F_SETFL, O_NONBLOCK);
			connect(fd, address, address.Length());
			struct pollfd entry = {fd, POLLOUT, 0};
			if (poll(&entry, 1, 500) == 0)
				return;
		}
		printf("FAIL: the backlog does not fill up\n");
		exit(2);
	}

	static int32 _Serve(void* data)
	{
		Server* self = (Server*)data;
		while (true) {
			int client = accept(self->fListener, NULL, NULL);
			if (client < 0)
				return errno;
			atomic_add(&self->fConnections, 1);

			char request[4096];
			recv(client, request, sizeof(request), 0);
			if (self->fMode == kSilent)
				continue;

			const char* response = self->fMode == kGarbage ? "this is not a TLS server\r\n"
				: "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
			send(client, response, strlen(response), 0);
			close(client);
		}
	}

private:
	ServerMode	fMode;
	int			fListener = -1;
	int32		fConnections = 0;
};


//! Whether a connect to ::1 works at all.
static bool
ipv6_loopback_works()
{
	uint16 port = free_port();
	new Server(AF_INET6, port, kHttp);
	BNetworkAddress address(AF_INET6, "::1", port, B_NO_ADDRESS_RESOLUTION);
	int fd = socket(AF_INET6, SOCK_STREAM, 0);
	struct timeval timeout = {2, 0};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	bool works = connect(fd, address, address.Length()) == 0;
	close(fd);
	return works;
}


struct Fetch {
	BHttpSession*	session;
	BHttpResult		result;
	bigtime_t		start;
	Outcome			outcome;
	thread_id		thread;
};


static int32
wait_for_result(void* data)
{
	Fetch* fetch = (Fetch*)data;
	try {
		auto& body = fetch->result.Body();
		fetch->outcome.status = body.text && *body.text == "ok" ? B_OK : B_BAD_DATA;
	} catch (const BNetworkRequestError& error) {
		fetch->outcome.status = error.Type() == BNetworkRequestError::Canceled
			? B_CANCELED : error.ErrorCode();
	} catch (...) {
		fetch->outcome.status = B_ERROR;
	}
	fetch->outcome.elapsed = system_time() - fetch->start;
	return 0;
}


static Fetch*
start_fetch(BHttpSession* session, const char* scheme, const char* host, uint16 port,
	bigtime_t timeout)
{
	BString url;
	url.SetToFormat("%s://%s:%u/", scheme, host, port);
	BHttpRequest request(BUrl(url.String(), true));
	request.SetTimeout(timeout);

	bigtime_t start = system_time();
	Fetch* fetch = new Fetch{session, session->Execute(std::move(request)), start, {}, -1};
	fetch->thread = spawn_thread(wait_for_result, "fetch", B_NORMAL_PRIORITY, fetch);
	resume_thread(fetch->thread);
	return fetch;
}


/*!	Checks what the request ends with, and that it takes from min to max seconds.
	If expected is B_ERROR, any error is right.
*/
static bool
check(const char* name, Fetch* fetch, status_t expected, double min, double max)
{
	if (wait_for_thread_etc(fetch->thread, B_ABSOLUTE_TIMEOUT, fetch->start + kCaseLimit, NULL)
			!= B_OK) {
		printf("FAIL: %s: still running after %d s\n", name, (int)(kCaseLimit / kSecond));
		return false;
	}

	double seconds = fetch->outcome.elapsed / 1e6;
	status_t status = fetch->outcome.status;
	bool ok = (status == expected || (expected == B_ERROR && status != B_OK)) && seconds >= min && seconds <= max;
	printf("%s: %s: %s after %.2f s\n", ok ? "ok" : "FAIL", name,
		strerror(status), seconds);
	if (!ok)
		printf("    expected %s after %.1f to %.1f s\n", strerror(expected), min, max);
	return ok;
}


struct Case {
	const char*	name;
	const char*	scheme;
	const char*	host;
	ServerMode	v6;
	ServerMode	v4;
	bigtime_t	timeout;
	status_t	expected;
	double		min;
	double		max;
	int32		v4Connections;
};

static const Case kCases[] = {
	{"server on 127.0.0.1 only", "http", "localhost", kNone, kHttp, B_INFINITE_TIMEOUT,
		B_OK, 0, 2, 1},
	{"server on ::1 only", "http", "localhost", kHttp, kNone, B_INFINITE_TIMEOUT,
		B_OK, 0, 2, 0},
	{"no server", "http", "localhost", kNone, kNone, B_INFINITE_TIMEOUT,
		ECONNREFUSED, 0, 2, 0},
	{"::1 never answers", "http", "localhost", kUnanswered, kHttp, B_INFINITE_TIMEOUT,
		B_OK, 4.5, 7, 1},
	{"::1 never answers, 2 s timeout", "http", "localhost", kUnanswered, kHttp, 2 * kSecond,
		B_OK, 1.5, 4, 1},
	{"no address answers, 2 s timeout", "http", "localhost", kUnanswered, kUnanswered,
		2 * kSecond, B_TIMED_OUT, 3.5, 6, 0},
	// More than the limit for a first address: that one is only for hosts with another address
	{"single address never answers, 8 s timeout", "http", "127.0.0.1", kNone, kUnanswered,
		8 * kSecond, B_TIMED_OUT, 7.5, 10, 0},
	// The TCP connection is up in these two, so 127.0.0.1 must not be tried
	{"TLS handshake fails", "https", "localhost", kGarbage, kHttp, B_INFINITE_TIMEOUT,
		B_ERROR, 0, 2, 0},
	{"TLS handshake never answered, 7 s timeout", "https", "localhost", kSilent, kHttp,
		7 * kSecond, B_TIMED_OUT, 6.5, 9, 0},
};


static bool
run(const Case& test)
{
	uint16 port = free_port();
	Server* v6 = new Server(AF_INET6, port, test.v6);
	Server* v4 = new Server(AF_INET, port, test.v4);
	(void)v6;

	// Not deleted: that would wait for a session that hangs
	Fetch* fetch = start_fetch(new BHttpSession, test.scheme, test.host, port, test.timeout);
	bool ok = check(test.name, fetch, test.expected, test.min, test.max);

	if (v4->Connections() != test.v4Connections) {
		printf("FAIL: %s: %d connection(s) to 127.0.0.1, expected %d\n", test.name,
			(int)v4->Connections(), (int)test.v4Connections);
		ok = false;
	}
	return ok;
}


/*!	A request cancelled during the connect to the first address must end as
	cancelled with that connect, without trying the second address.
*/
static bool
test_cancel()
{
	uint16 port = free_port();
	new Server(AF_INET6, port, kUnanswered);
	Server* v4 = new Server(AF_INET, port, kHttp);

	BHttpSession* session = new BHttpSession;
	Fetch* fetch = start_fetch(session, "http", "localhost", port, B_INFINITE_TIMEOUT);
	snooze(kSecond);
	session->Cancel(fetch->result);
	bool ok = check("cancelled while connecting", fetch, B_CANCELED, 0, 7);
	if (v4->Connections() != 0) {
		printf("FAIL: the cancelled request connected to 127.0.0.1\n");
		ok = false;
	}
	return ok;
}


/*!	Deleting the session must cancel its requests, and only wait for the connect
	that is in progress, not for one after the other.
*/
static int32
delete_session(void* data)
{
	delete (BHttpSession*)data;
	return 0;
}


static bool
test_quit()
{
	uint16 port = free_port();
	new Server(AF_INET6, port, kUnanswered);
	new Server(AF_INET, port, kUnanswered);

	BHttpSession* session = new BHttpSession;
	Fetch* first = start_fetch(session, "http", "localhost", port, B_INFINITE_TIMEOUT);
	Fetch* second = start_fetch(session, "http", "localhost", port, B_INFINITE_TIMEOUT);
	snooze(kSecond);
	resume_thread(spawn_thread(delete_session, "delete session", B_NORMAL_PRIORITY, session));
	bool ok = check("session deleted while connecting", first, B_CANCELED, 0, 7);
	return check("second request of that session", second, B_CANCELED, 0, 7) && ok;
}


int
main(int argc, char** argv)
{
	BNetworkAddress localhost("localhost", 80);
	if (localhost.InitCheck() != B_OK || localhost.Family() != AF_INET6) {
		printf("SKIP: localhost does not resolve to ::1 first\n");
		return 0;
	}
	if (!ipv6_loopback_works()) {
		printf("SKIP: cannot connect to ::1\n");
		fflush(stdout);
		_exit(0);
	}

	const int count = B_COUNT_OF(kCases);
	int only = argc > 1 ? atoi(argv[1]) : 0;
	bool ok = true;
	for (int i = 0; i < count; i++) {
		if (only == 0 || only == i + 1)
			ok &= run(kCases[i]);
	}
	if (only == 0 || only == count + 1)
		ok &= test_cancel();
	if (only == 0 || only == count + 2)
		ok &= test_quit();

	// Not exit(): static destructors would run under threads that still wait
	fflush(stdout);
	_exit(ok ? 0 : 1);
}
