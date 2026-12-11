/*
 * Copyright 2015 Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */


#include <ProxySecureSocket.h>

#include <stdio.h>
#include <string.h>


BProxySecureSocket::BProxySecureSocket(const BNetworkAddress& proxy)
	:
	BSecureSocket(),
	fProxyAddress(proxy)
{
}


BProxySecureSocket::BProxySecureSocket(const BNetworkAddress& proxy, const BNetworkAddress& peer,
	bigtime_t timeout)
	:
	BSecureSocket(),
	fProxyAddress(proxy)
{
	Connect(peer, timeout);
}


BProxySecureSocket::BProxySecureSocket(const BProxySecureSocket& other)
	:
	BSecureSocket(other),
	fProxyAddress(other.fProxyAddress)
{
}


BProxySecureSocket::~BProxySecureSocket()
{
}


status_t
BProxySecureSocket::Connect(const BNetworkAddress& peer, bigtime_t timeout)
{
	status_t status = InitCheck();
	if (status != B_OK)
		return status;

	status = BSocket::Connect(fProxyAddress, timeout);
	if (status != B_OK)
		return status;

	// A peer given as an address has no host name; use the address then.
	// IPv6 addresses need brackets in front of the port.
	BString host = peer.HostName();
	if (host.IsEmpty())
		host = peer.ToString(false);
	if (host.FindFirst(':') >= 0 && host[0] != '[')
		host.Prepend("[").Append("]");

	BString connectRequest;
	connectRequest.SetToFormat("CONNECT %s:%d HTTP/1.0\r\n\r\n",
		host.String(), peer.Port());
	for (size_t offset = 0; offset < static_cast<size_t>(connectRequest.Length());) {
		ssize_t written = BSocket::Write(connectRequest.String() + offset,
			connectRequest.Length() - offset);
		if (written <= 0)
			return written == 0 ? B_ERROR : written;
		offset += written;
	}

	// Read the complete CONNECT response header. A single read is not
	// guaranteed to contain the full header, and the header must remain bounded
	// so a hostile or broken proxy cannot make this loop consume unbounded
	// memory or time.
	char buffer[4097];
	size_t length = 0;
	char* headerEnd = NULL;
	while (length < sizeof(buffer) - 1) {
		ssize_t bytesRead = BSocket::Read(buffer + length, sizeof(buffer) - 1 - length);
		if (bytesRead <= 0)
			return bytesRead == 0 ? B_ERROR : bytesRead;

		length += bytesRead;
		buffer[length] = '\0';
		headerEnd = strstr(buffer, "\r\n\r\n");
		if (headerEnd != NULL)
			break;
	}

	if (headerEnd == NULL)
		return B_BAD_DATA;

	char* lineEnd = strstr(buffer, "\r\n");
	if (lineEnd == NULL || lineEnd > headerEnd)
		return B_BAD_DATA;

	// Validate: HTTP/<digit(s)>.<digit(s)> SP <three digit status>
	if (lineEnd - buffer < 10 || strncmp(buffer, "HTTP/", 5) != 0)
		return B_BAD_DATA;

	char* cursor = buffer + 5;
	if (*cursor < '0' || *cursor > '9')
		return B_BAD_DATA;
	while (cursor < lineEnd && *cursor >= '0' && *cursor <= '9')
		cursor++;
	if (cursor >= lineEnd || *cursor != '.')
		return B_BAD_DATA;
	cursor++;
	if (cursor >= lineEnd || *cursor < '0' || *cursor > '9')
		return B_BAD_DATA;
	while (cursor < lineEnd && *cursor >= '0' && *cursor <= '9')
		cursor++;

	if (lineEnd - cursor < 4 || *cursor != ' '
		|| cursor[1] < '0' || cursor[1] > '9'
		|| cursor[2] < '0' || cursor[2] > '9'
		|| cursor[3] < '0' || cursor[3] > '9'
		|| (lineEnd - cursor > 4 && cursor[4] != ' ')) {
		return B_BAD_DATA;
	}

	int httpStatus = (cursor[1] - '0') * 100 + (cursor[2] - '0') * 10
		+ cursor[3] - '0';
	if (httpStatus < 200 || httpStatus > 299)
		return B_BAD_VALUE;

	return _SetupConnect(peer.HostName().String());
}


