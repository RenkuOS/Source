/*
 * Copyright 2012 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Paweł Dziepak, pdziepak@quarnos.org
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <netdb.h>

#include <AutoDeleter.h>
#include <OS.h>
#include <SupportDefs.h>

#include "Definitions.h"


port_id		gRequestPort;
port_id		gReplyPort;


status_t
Serialize(char** _reply, uint32* _totalSize, const struct addrinfo* ai)
{
	uint32 addrsSize = ai == NULL ? 0 : sizeof(addrinfo);
	uint32 namesSize = 0;
	uint32 socksSize = 0;

	const struct addrinfo* current = ai;
	while (current != NULL) {
		if (current->ai_canonname != NULL)
			namesSize += strlen(current->ai_canonname) + 1;
		if (current->ai_addr != NULL) {
			if (current->ai_family == AF_INET)
				socksSize += sizeof(sockaddr_in);
			else
				socksSize += sizeof(sockaddr_in6);
		}
		if (current->ai_next != NULL)
			addrsSize += sizeof(addrinfo);
		current = current->ai_next;
	}

	uint32 totalSize = addrsSize + namesSize + socksSize;
	char* reply = reinterpret_cast<char*>(malloc(totalSize));
	if (reply == NULL)
		return B_NO_MEMORY;

	uint32 addrPos = 0;
	uint32 namePos = addrsSize;
	uint32 sockPos = addrsSize + namesSize;

	struct addrinfo temp;

	current = ai;
	while (current != NULL) {
		memcpy(&temp, current, sizeof(addrinfo));

		if (current->ai_canonname != NULL) {
			strcpy(reply + namePos, current->ai_canonname);
			uint32 nSize = strlen(current->ai_canonname) + 1;
			temp.ai_canonname = reinterpret_cast<char*>(namePos);
			namePos += nSize;
		}
		if (current->ai_addr != NULL) {
			if (current->ai_family == AF_INET) {
				memcpy(reply + sockPos, current->ai_addr, sizeof(sockaddr_in));
				temp.ai_addr = reinterpret_cast<sockaddr*>(sockPos);
				sockPos += sizeof(sockaddr_in);
			} else {
				memcpy(reply + sockPos, current->ai_addr, sizeof(sockaddr_in6));
				temp.ai_addr = reinterpret_cast<sockaddr*>(sockPos);
				sockPos += sizeof(sockaddr_in6);
			}
		}

		addrinfo* next = current->ai_next;
		if (next != NULL)
			temp.ai_next = reinterpret_cast<addrinfo*>(addrPos) + 1;
		else
			temp.ai_next = NULL;

		memcpy(reply + addrPos, &temp, sizeof(addrinfo));
		addrPos += sizeof(addrinfo);

		current = next;
	}

	*_reply = reply;
	*_totalSize = totalSize;
	return B_OK;
}


static status_t
ReplyError(status_t error)
{
	return write_port(gReplyPort, MsgError, &error, sizeof(error));
}


status_t
GetAddrInfo(char* buffer, ssize_t size)
{
	// The request port can be written to by any process, so the message
	// layout must be validated before parsing: it has to consist of two
	// NUL-terminated strings followed by exactly one addrinfo hints struct.
	if (size < (ssize_t)(2 + sizeof(struct addrinfo)))
		return ReplyError(B_BAD_VALUE);

	const char* nodeEnd = (const char*)memchr(buffer, '\0', size);
	if (nodeEnd == NULL)
		return ReplyError(B_BAD_VALUE);

	const char* node = buffer[0] == '\0' ? NULL : buffer;
	uint32 nodeSize = (uint32)(nodeEnd - buffer) + 1;

	ssize_t remaining = size - nodeSize;
	if (remaining < (ssize_t)(1 + sizeof(struct addrinfo)))
		return ReplyError(B_BAD_VALUE);

	const char* serviceStart = buffer + nodeSize;
	const char* serviceEnd = (const char*)memchr(serviceStart, '\0',
		remaining);
	if (serviceEnd == NULL)
		return ReplyError(B_BAD_VALUE);

	const char* service = serviceStart[0] == '\0' ? NULL : serviceStart;
	uint32 serviceSize = (uint32)(serviceEnd - serviceStart) + 1;

	if ((ssize_t)(nodeSize + serviceSize + sizeof(struct addrinfo)) != size)
		return ReplyError(B_BAD_VALUE);

	// copy the hints out of the message buffer, as their alignment within
	// the message is not guaranteed
	struct addrinfo hints;
	memcpy(&hints, buffer + nodeSize + serviceSize, sizeof(hints));

	struct addrinfo* ai;
	status_t result = getaddrinfo(node, service, &hints, &ai);
	if (result != B_OK)
		return write_port(gReplyPort, MsgError, &result, sizeof(result));

	uint32 totalSize;
	char* reply;
	result = Serialize(&reply, &totalSize, ai);
	freeaddrinfo(ai);
	if (result != B_OK)
		return write_port(gReplyPort, MsgError, &result, sizeof(result));
	result = write_port(gReplyPort, MsgReply, reply, totalSize);
	free(reply);
	return result;
}


status_t
MainLoop()
{
	do {
		ssize_t size = port_buffer_size(gRequestPort);
		if (size < B_OK)
			return 0;

		void* buffer = malloc(size);
		if (buffer == NULL)
			return B_NO_MEMORY;
		MemoryDeleter _(buffer);

		int32 code;
		size = read_port(gRequestPort, &code, buffer, size);
		if (size < B_OK)
			return 0;

		status_t result;
		switch (code) {
			case MsgGetAddrInfo:
				result = GetAddrInfo(reinterpret_cast<char*>(buffer), size);
				break;

			default:
				result = B_BAD_VALUE;
				write_port(gReplyPort, MsgError, &result, sizeof(result));
				result = B_OK;
		}

		if (result != B_OK)
			return 0;
	} while (true);
}


int
main(int argc, char** argv)
{
	gRequestPort = find_port(kPortNameReq);
	if (gRequestPort < B_OK) {
		fprintf(stderr, "%s\n", strerror(gRequestPort));
		return gRequestPort;
	}

	gReplyPort = find_port(kPortNameRpl);
	if (gReplyPort < B_OK) {
		fprintf(stderr, "%s\n", strerror(gReplyPort));
		return gReplyPort;
	}

	return MainLoop();
}

