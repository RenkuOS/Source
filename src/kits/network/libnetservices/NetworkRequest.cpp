/*
 * Copyright 2010-2014 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Christophe Huriaux, c.huriaux@gmail.com
 *		Niels Sascha Reedijk, niels.reedijk@gmail.com
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 */


#include <NetworkRequest.h>

#include <netinet/in.h>
#include <netinet6/in6.h>
#include <string.h>

#include <AbstractSocket.h>
#include <DatagramSocket.h>
#include <NetworkAddressResolver.h>

using namespace BPrivate::Network;


BNetworkRequest::BNetworkRequest(const BUrl& url, BDataIO* output,
	BUrlProtocolListener* listener, BUrlContext* context,
	const char* threadName, const char* protocolName)
	:
	BUrlRequest(url, output, listener, context, threadName, protocolName),
	fSocket(NULL),
	fTimeout(B_INFINITE_TIMEOUT)
{
}


status_t
BNetworkRequest::Stop()
{
	status_t threadStatus = BUrlRequest::Stop();

	if (threadStatus != B_OK)
		return threadStatus;

	send_signal(fThreadId, SIGUSR1); // unblock blocking syscalls.
	wait_for_thread(fThreadId, &threadStatus);
	return threadStatus;
}


void
BNetworkRequest::SetTimeout(bigtime_t timeout)
{
	// Usually called before Run(), when there is no socket yet: keep it
	// for the socket _MakeRequest() connects.
	fTimeout = timeout;
	if (fSocket != NULL)
		fSocket->SetTimeout(timeout);
}


// IN6_IS_ADDR_LOOPBACK() needs in6addr_loopback from libnetwork, which not all
// users of this static library link against.
static const in6_addr kIPv6Loopback = IN6ADDR_LOOPBACK_INIT;


/*!	Returns whether the stack would use a global IPv6 source address to
	reach \a destination. Without one (only link-local or unique-local
	addresses configured, as on networks that announce a ULA prefix but have
	no IPv6 uplink), a global IPv6 destination is most likely unreachable.
	Connecting a datagram socket only selects a route and a source address,
	it does not send anything.
	Costs one socket per request to a host that has both address families.
*/
static bool
has_global_ipv6_source(const BNetworkAddress& destination)
{
	BDatagramSocket socket;
	if (socket.Connect(destination) != B_OK
		|| socket.Local().Family() != AF_INET6) {
		return false;
	}

	const sockaddr_in6& source = (const sockaddr_in6&)socket.Local().SockAddr();
	return (source.sin6_addr.s6_addr[0] & 0xe0) == 0x20;
		// 2000::/3, global unicast addresses
}


/*!	Resolves \a host to fRemoteAddr, and to fFallbackAddr if \a host has
	addresses of both families.

	\a host is looked up once for any family, and the families that one
	(cached) result contains decide which addresses get resolved: only a
	family that is known to be there is then resolved on its own, which
	gives the BNetworkAddress that also carries the host name (HostName(),
	used for TLS). Resolving a family the host doesn't have would fail,
	and a failed lookup is not cached, so it would query DNS again on
	every request.

	Of the two, IPv6 goes first if it is a loopback address (always
	reachable, and has_global_ipv6_source()'s "global source" check does
	not apply to it) or if the stack would reach it from a global IPv6
	source address (RFC 6724, rule 2); otherwise IPv4 goes first and IPv6
	is the fallback.
*/
bool
BNetworkRequest::_ResolveHostName(BString host, uint16_t port)
{
	_EmitDebug(B_URL_PROTOCOL_DEBUG_TEXT, "Resolving %s",
		fUrl.UrlString().String());

	fRemoteAddr.Unset();
	fFallbackAddr.Unset();

	BReference<const BNetworkAddressResolver> resolver
		= BNetworkAddressResolver::Resolve(host.String(), port);
	if (!resolver.IsSet() || resolver->InitCheck() != B_OK)
		return false;

	// GetNextAddress() only walks the result that was already looked up
	BNetworkAddress ipv6;
	BNetworkAddress ipv4;
	BNetworkAddress unused;
	uint32 cookie = 0;
	bool hasIpv6 = resolver->GetNextAddress(AF_INET6, &cookie, unused) == B_OK
		&& ipv6.SetTo(AF_INET6, host.String(), port) == B_OK;
	cookie = 0;
	bool hasIpv4 = resolver->GetNextAddress(AF_INET, &cookie, unused) == B_OK
		&& ipv4.SetTo(AF_INET, host.String(), port) == B_OK;

	if (!hasIpv4 && !hasIpv6)
		return false;
	if (!hasIpv4)
		fRemoteAddr = ipv6;
	else if (!hasIpv6)
		fRemoteAddr = ipv4;
	else if (memcmp(&((const sockaddr_in6&)ipv6.SockAddr()).sin6_addr,
				&kIPv6Loopback, sizeof(in6_addr)) == 0
			|| has_global_ipv6_source(ipv6)) {
		fRemoteAddr = ipv6;
		fFallbackAddr = ipv4;
	} else {
		fRemoteAddr = ipv4;
		fFallbackAddr = ipv6;
	}
	if (fRemoteAddr.InitCheck() != B_OK)
		return false;

	//! ProtocolHook:HostnameResolved
	if (fListener != NULL)
		fListener->HostnameResolved(this, fRemoteAddr.ToString().String());

	_EmitDebug(B_URL_PROTOCOL_DEBUG_TEXT, "Hostname resolved to: %s",
		fRemoteAddr.ToString().String());

	return true;
}


static void
empty(int)
{
}


void
BNetworkRequest::_ProtocolSetup()
{
	// Setup an (empty) signal handler so we can be stopped by a signal,
	// without the whole process being killed.
	// TODO make connect() properly unlock when close() is called on the
	// socket, and remove this.
	struct sigaction action;
	action.sa_handler = empty;
	action.sa_mask = 0;
	action.sa_flags = 0;
	sigaction(SIGUSR1, &action, NULL);
}


status_t
BNetworkRequest::_GetLine(BString& destString)
{
	// Find a complete line in inputBuffer
	uint32 characterIndex = 0;

	while ((characterIndex < fInputBuffer.Size())
		&& ((fInputBuffer.Data())[characterIndex] != '\n'))
		characterIndex++;

	if (characterIndex == fInputBuffer.Size())
		return B_ERROR;

	char* temporaryBuffer = new(std::nothrow) char[characterIndex + 1];
	if (temporaryBuffer == NULL)
		return B_NO_MEMORY;

	fInputBuffer.RemoveData(temporaryBuffer, characterIndex + 1);

	// Strip end-of-line character(s)
	if (characterIndex != 0 && temporaryBuffer[characterIndex - 1] == '\r')
		destString.SetTo(temporaryBuffer, characterIndex - 1);
	else
		destString.SetTo(temporaryBuffer, characterIndex);

	delete[] temporaryBuffer;
	return B_OK;
}


