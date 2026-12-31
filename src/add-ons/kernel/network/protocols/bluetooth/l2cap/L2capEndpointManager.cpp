/*
 * Copyright 2024, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#include "L2capEndpointManager.h"

#include <AutoDeleter.h>

#include <string.h>

L2capEndpointManager gL2capEndpointManager;


L2capEndpointManager::L2capEndpointManager()
	:
	fNextChannelID(L2CAP_FIRST_CID)
{
	rw_lock_init(&fBoundEndpointsLock, "l2cap bound endpoints");
	rw_lock_init(&fChannelEndpointsLock, "l2cap channel endpoints");
}


L2capEndpointManager::~L2capEndpointManager()
{
	rw_lock_destroy(&fBoundEndpointsLock);
	rw_lock_destroy(&fChannelEndpointsLock);
}


status_t
L2capEndpointManager::Bind(L2capEndpoint* endpoint, const sockaddr_l2cap& address)
{
	// TODO: Support binding to specific addresses?
	const bdaddr_t anyAddr = BDADDR_ANY;
	if (memcmp(&address.l2cap_bdaddr, &anyAddr, sizeof(bdaddr_t)) != 0)
		return EINVAL;

	// PSM values must be odd.
	if ((address.l2cap_psm & 1) == 0)
		return EINVAL;

	WriteLocker _(fBoundEndpointsLock);

	if (fBoundEndpoints.Find(address.l2cap_psm) != NULL)
		return EADDRINUSE;

	memcpy(*endpoint->LocalAddress(), &address, sizeof(struct sockaddr_l2cap));
	fBoundEndpoints.Insert(endpoint);
	gSocketModule->acquire_socket(endpoint->socket);

	return B_OK;
}


status_t
L2capEndpointManager::Unbind(L2capEndpoint* endpoint)
{
	WriteLocker _(fBoundEndpointsLock);

	fBoundEndpoints.Remove(endpoint);
	(*endpoint->LocalAddress())->sa_len = 0;
	gSocketModule->release_socket(endpoint->socket);

	return B_OK;
}


L2capEndpoint*
L2capEndpointManager::GetForPSM(uint16 psm)
{
	ReadLocker _(fBoundEndpointsLock);
	L2capEndpoint* endpoint = fBoundEndpoints.Find(psm);
	if (endpoint != NULL)
		gSocketModule->acquire_socket(endpoint->socket);
	return endpoint;
}


status_t
L2capEndpointManager::BindToChannel(L2capEndpoint* endpoint)
{
	WriteLocker _(fChannelEndpointsLock);

	for (uint16 i = 0; i < (L2CAP_LAST_CID - L2CAP_FIRST_CID); i++) {
		const uint16 cid = fNextChannelID;
		fNextChannelID++;
		if (fNextChannelID < L2CAP_FIRST_CID)
			fNextChannelID = L2CAP_FIRST_CID;

		if (fChannelEndpoints.Find(cid) != NULL)
			continue;

		endpoint->fChannelID = cid;
		fChannelEndpoints.Insert(endpoint);
		gSocketModule->acquire_socket(endpoint->socket);
		return B_OK;
	}

	return EADDRINUSE;
}


status_t
L2capEndpointManager::UnbindFromChannel(L2capEndpoint* endpoint)
{
	WriteLocker _(fChannelEndpointsLock);

	fChannelEndpoints.Remove(endpoint);
	endpoint->fChannelID = 0;
	gSocketModule->release_socket(endpoint->socket);

	return B_OK;
}


L2capEndpoint*
L2capEndpointManager::GetForChannel(uint16 cid)
{
	ReadLocker _(fChannelEndpointsLock);
	L2capEndpoint* endpoint = fChannelEndpoints.Find(cid);
	if (endpoint != NULL)
		gSocketModule->acquire_socket(endpoint->socket);
	return endpoint;
}


/*!	Looks the link up and binds \a endpoint to its fixed channel \a cid in
	one step. An HciConnection carries no reference count: one looked up before
	taking fChannelEndpointsLock could be deleted, with the endpoint never
	told, before the endpoint is registered here.

	The locks nest as fChannelEndpointsLock first, then the connection list
	lock (inside ConnectionByDestination); the teardown takes them one after
	the other, never together. It marks the connection closed under the list
	lock before it notifies Disconnected(): a lookup here that still finds the
	connection open therefore precedes that notification, which then waits on
	fChannelEndpointsLock until the endpoint is registered — either this bind
	fails, or LinkLost() reaches the endpoint.
*/
status_t
L2capEndpointManager::BindToFixedChannel(L2capEndpoint* endpoint,
	const bdaddr_t& address, hci_id hid, uint16 cid)
{
	WriteLocker _(fChannelEndpointsLock);

	HciConnection* connection
		= btCoreData->ConnectionByDestination(address, hid);
	if (connection == NULL || connection->status != HCI_CONN_OPEN)
		return ENOTCONN;

	auto iter = fFixedEndpoints.GetIterator();
	while (iter.HasNext()) {
		L2capEndpoint* candidate = iter.Next();
		if (candidate->ChannelID() == cid
			&& candidate->fConnection == connection)
			return EADDRINUSE;
	}

	endpoint->fConnection = connection;
	endpoint->fChannelID = cid;
	fFixedEndpoints.Add(endpoint);
	gSocketModule->acquire_socket(endpoint->socket);
	return B_OK;
}


status_t
L2capEndpointManager::UnbindFromFixedChannel(L2capEndpoint* endpoint)
{
	WriteLocker _(fChannelEndpointsLock);

	fFixedEndpoints.Remove(endpoint);
	endpoint->fChannelID = 0;
	gSocketModule->release_socket(endpoint->socket);

	return B_OK;
}


L2capEndpoint*
L2capEndpointManager::GetForFixedChannel(HciConnection* connection, uint16 cid)
{
	ReadLocker _(fChannelEndpointsLock);

	auto iter = fFixedEndpoints.GetIterator();
	while (iter.HasNext()) {
		L2capEndpoint* endpoint = iter.Next();
		if (endpoint->ChannelID() == cid
			&& endpoint->fConnection == connection) {
			gSocketModule->acquire_socket(endpoint->socket);
			return endpoint;
		}
	}

	return NULL;
}


void
L2capEndpointManager::Disconnected(HciConnection* connection)
{
	// One at a time and outside the lock: closing a channel takes the
	// endpoint lock and then unbinds it, which needs this lock again.
	while (true) {
		L2capEndpoint* endpoint = NULL;
		{
			ReadLocker _(fChannelEndpointsLock);
			auto iter = fChannelEndpoints.GetIterator();
			while (iter.HasNext()) {
				L2capEndpoint* candidate = iter.Next();
				if (candidate->fConnection == connection) {
					endpoint = candidate;
					gSocketModule->acquire_socket(endpoint->socket);
					break;
				}
			}
			if (endpoint == NULL) {
				auto fixedIter = fFixedEndpoints.GetIterator();
				while (fixedIter.HasNext()) {
					L2capEndpoint* candidate = fixedIter.Next();
					if (candidate->fConnection == connection) {
						endpoint = candidate;
						gSocketModule->acquire_socket(endpoint->socket);
						break;
					}
				}
			}
		}
		if (endpoint == NULL)
			break;

		endpoint->LinkLost();
		gSocketModule->release_socket(endpoint->socket);
	}
}
