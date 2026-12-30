/*
 * Copyright 2012 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Paweł Dziepak, pdziepak@quarnos.org
 */


#include "RPCCallback.h"

#include <string.h>

#include "RPCCallbackRequest.h"
#include "RPCServer.h"


using namespace RPC;


Callback::Callback(Server* server)
	:
	fServer(server)
{
}


status_t
Callback::EnqueueRequest(CallbackRequest* request, Connection* connection)
{
	ASSERT(request != NULL);
	ASSERT(connection != NULL);
	return fServer->PrivateData()->ProcessCallback(request, connection);
}


// Returns whether address is the host of the server this callback belongs
// to. Only the network address is compared, the port may differ.
bool
Callback::IsFromServer(const PeerAddress& address)
{
	const PeerAddress& server = fServer->ID();
	if (server.Family() != address.Family())
		return false;

	size_t size = server.InAddrSize();
	if (size == 0 || size != address.InAddrSize())
		return false;

	return memcmp(server.InAddr(), address.InAddr(), size) == 0;
}

