/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	A BHttpRequest whose first-tried address is IPv6 and never answers at
	all (as opposed to actively refusing the connection, covered by
	http_address_fallback_test) must still fall back to IPv4 and succeed
	soon after _Connect()'s kFallbackConnectTimeout (5 s), rather than hang
	for the request's full timeout. When IPv4 goes first it is not bounded.

	"localhost" always resolves to the real loopback addresses, so a
	non-routable address (RFC 5737's 192.0.2.1, or RFC 3849's 2001:db8::1)
	can't be reached that way. Instead this seeds BNetworkAddressResolver's
	cache directly (its #define private public trick is already used by
	NetworkAddressResolverCacheTest) under a throwaway ".invalid" host name
	(RFC 2606): one entry for a real loopback address, actually served
	below, one for the non-routable address, and the family-unaware entry
	_ResolveHostName() looks up first, holding both. This is exactly how
	BHttpRequest's own resolution reaches them, with no DNS or hosts file
	involved, and no risk of ever hitting the real network.

	Whether the non-routable address is even tried first depends on
	_ResolveHostName():
	- AF_INET6 (::1 answers): never. An IPv6 loopback destination is always
	  preferred, so the request connects to ::1 directly.
	- AF_INET (127.0.0.1 answers): only on a machine with a global IPv6
	  source address for 2001:db8::1; without one, IPv4 goes first.
	The elapsed time tells these apart: a request that succeeds almost at
	once never waited on the address that doesn't answer, and is reported
	as "skip" rather than "ok". One that succeeds but takes longer than the
	bound allows fails, since the request's own timeout is long enough to
	succeed even without the bound.
*/


#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define private public
#include <NetworkAddressResolver.h>
#undef private

#include <Autolock.h>
#include <DataIO.h>
#include <HttpResult.h>
#include <NetworkAddress.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;


// Well past _Connect()'s 5 s kFallbackConnectTimeout: if that bound does
// not hold, the first attempt runs into this instead, and the fallback
// still succeeds, only too late (see kMaxFallbackTime).
static const bigtime_t kTimeout = 20000000;

// Succeeding sooner than this means the address that never answers was
// never waited on, so the fallback path was not exercised.
static const bigtime_t kMinFallbackTime = 2000000;

// Succeeding later than this means the first attempt was not cut short
// at kFallbackConnectTimeout.
static const bigtime_t kMaxFallbackTime = 10000000;


static int32
serve_once(void* data)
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


/*!	Seeds the resolver cache so that resolving \a host for \a port and
	\a family returns \a literalAddress, without any real DNS lookup:
	\a literalAddress is always a plain numeric address of that family, so
	this never fails. Mirrors the cache insertion that
	BNetworkAddressResolver::Resolve() itself does on a cache miss.
*/
static void
fake_resolve(int family, const char* host, uint16 port,
	const char* literalAddress)
{
	BString service;
	service << port;

	BNetworkAddressResolver* resolver = new BNetworkAddressResolver(family,
		literalAddress, port, B_NO_ADDRESS_RESOLUTION);
	BNetworkAddressResolver::CacheEntry* entry
		= new BNetworkAddressResolver::CacheEntry(family, host,
			service.String(), 0, resolver);

	BAutolock locker(&BNetworkAddressResolver::sCacheLock);
	BNetworkAddressResolver::sCacheMap.AddItem(entry,
		BNetworkAddressResolver::sCacheMap.CountItems());
}


/*!	Seeds the family-unaware (AF_UNSPEC) cache entry for \a host and
	\a port, the one _ResolveHostName() looks up first, with both
	\a firstAddress and \a secondAddress, as a real lookup of a host with
	both families would return. Both are needed: _ResolveHostName() only
	resolves (and falls back to) a family GetNextAddress() finds in this
	entry.

	getaddrinfo() resolves only one numeric address at a time, so this
	resolves each on its own and appends the second addrinfo list to the
	first. freeaddrinfo() frees every node of a list on its own, following
	ai_next, so the first resolver then owns both.
*/
static void
fake_resolve_any(const char* host, uint16 port, const char* firstAddress,
	const char* secondAddress)
{
	BString service;
	service << port;

	BNetworkAddressResolver* resolver = new BNetworkAddressResolver(
		firstAddress, port, B_NO_ADDRESS_RESOLUTION);
	BNetworkAddressResolver second(secondAddress, port,
		B_NO_ADDRESS_RESOLUTION);

	addrinfo* last = resolver->fInfo;
	while (last->ai_next != NULL)
		last = last->ai_next;
	last->ai_next = second.fInfo;
	second.fInfo = NULL;

	BNetworkAddressResolver::CacheEntry* entry
		= new BNetworkAddressResolver::CacheEntry(AF_UNSPEC, host,
			service.String(), 0, resolver);

	BAutolock locker(&BNetworkAddressResolver::sCacheLock);
	BNetworkAddressResolver::sCacheMap.AddItem(entry,
		BNetworkAddressResolver::sCacheMap.CountItems());
}


/*!	Binds a real loopback listener for \a answeringFamily and serves one
	request on it, while the other family resolves to a non-routable
	address that never answers. Returns 0 on success, 1 on failure.
*/
static int
test_hang(int answeringFamily)
{
	const char* name = answeringFamily == AF_INET ? "IPv4" : "IPv6";
	const char* host = answeringFamily == AF_INET
		? "hang-test-v4.invalid" : "hang-test-v6.invalid";

	BNetworkAddress address;
	address.SetToLoopback(answeringFamily);
	int listener = socket(answeringFamily, SOCK_STREAM, 0);
	socklen_t length = address.Length();
	if (listener < 0 || bind(listener, address, length) != 0
		|| listen(listener, 1) != 0
		|| getsockname(listener, address, &length) != 0) {
		printf("FAIL: %s listener: %s\n", name, strerror(errno));
		return 1;
	}

	thread_id server = spawn_thread(serve_once, "server", B_NORMAL_PRIORITY,
		(void*)(addr_t)listener);
	resume_thread(server);

	uint16 port = address.Port();
	if (answeringFamily == AF_INET) {
		fake_resolve(AF_INET, host, port, "127.0.0.1");
		fake_resolve(AF_INET6, host, port, "2001:db8::1");
		fake_resolve_any(host, port, "127.0.0.1", "2001:db8::1");
	} else {
		fake_resolve(AF_INET6, host, port, "::1");
		fake_resolve(AF_INET, host, port, "192.0.2.1");
		fake_resolve_any(host, port, "::1", "192.0.2.1");
	}

	char url[64];
	snprintf(url, sizeof(url), "http://%s:%d/", host, port);

	BMallocIO output;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output);
	if (request == NULL) {
		printf("FAIL: no request for %s\n", url);
		close(listener);
		return 1;
	}
	request->SetTimeout(kTimeout);

	bigtime_t start = system_time();
	thread_id thread = request->Run();
	status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
		2 * kTimeout, NULL);
	bigtime_t elapsed = system_time() - start;
	close(listener);

	if (status == B_TIMED_OUT) {
		printf("FAIL: %s: request still running after %" B_PRIdBIGTIME
			" ms\n", name, elapsed / 1000);
		delete request;
		return 1;
	}

	const BHttpResult* result
		= dynamic_cast<const BHttpResult*>(&request->Result());
	if (request->Status() != B_OK || result == NULL
		|| result->StatusCode() != 200 || output.BufferLength() != 2) {
		printf("FAIL: %s: request ended with %s, status code %d\n", name,
			strerror(request->Status()),
			result != NULL ? result->StatusCode() : -1);
		delete request;
		return 1;
	}

	delete request;

	if (elapsed < kMinFallbackTime) {
		printf("skip: %s: reached the server in %" B_PRIdBIGTIME
			" ms, without ever waiting on the address that never answers\n",
			name, elapsed / 1000);
		return 0;
	}
	if (elapsed > kMaxFallbackTime) {
		printf("FAIL: %s: reached the server only after %" B_PRIdBIGTIME
			" ms, the first address was not given up on in time\n", name,
			elapsed / 1000);
		return 1;
	}

	printf("ok: %s: reached despite a first address that never answers, "
		"in %" B_PRIdBIGTIME " ms\n", name, elapsed / 1000);
	return 0;
}


int
main()
{
	int result = test_hang(AF_INET);

	BNetworkAddress ipv6(AF_INET6, "localhost", (uint16)0);
	if (ipv6.InitCheck() == B_OK) {
		int ipv6Result = test_hang(AF_INET6);
		if (ipv6Result > result)
			result = ipv6Result;
	} else
		printf("skip: localhost has no IPv6 address here\n");

	return result;
}
