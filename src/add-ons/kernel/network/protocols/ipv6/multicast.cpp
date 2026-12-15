/*
 * Copyright 2010, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Atis Elsts, the.kfx@gmail.com
 */

#include "ipv6_address.h"
#include "multicast.h"

#include <net_buffer.h>

#include <netinet6/in6.h>

#include <new>


using std::nothrow;


// #pragma mark -


template<typename Addressing>
MulticastGroupInterface<Addressing>::MulticastGroupInterface(Filter *parent,
	const AddressType &address, net_interface *interface,
	typename Addressing::InterfaceRelease *interfaceRelease)
	:
	fParent(parent),
	fMulticastAddress(address),
	fInterface(interface),
	fInterfaceRelease(interfaceRelease),
	fFilterMode(kInclude),
	fJoined(false),
	fLink(NULL),
	fMulticastGroupsLink(NULL)
{
}


/*!	The group owns the reference to its interface it was constructed with,
	and the InterfaceRelease that gives it up.
*/
template<typename Addressing>
MulticastGroupInterface<Addressing>::~MulticastGroupInterface()
{
	Clear();
	Addressing::ReleaseInterface(fInterface, fInterfaceRelease);
}


template<typename Addressing> status_t
MulticastGroupInterface<Addressing>::Add()
{
	if (fFilterMode == kInclude && !fAddresses.IsEmpty())
		return EINVAL;

	fFilterMode = kExclude;
	return B_OK;
}


template<typename Addressing> status_t
MulticastGroupInterface<Addressing>::Drop()
{
	Clear();
	return B_OK;
}


template<typename Addressing> status_t
MulticastGroupInterface<Addressing>::BlockSource(
	const AddressType &sourceAddress)
{
	if (fFilterMode != kExclude)
		return EINVAL;

	if (!fAddresses.Has(sourceAddress)
		&& fAddresses.Count() >= kMaxMulticastSourcesPerGroup) {
		return ENOBUFS;
	}

	return fAddresses.Add(sourceAddress);
}


template<typename Addressing> status_t
MulticastGroupInterface<Addressing>::UnblockSource(
	const AddressType &sourceAddress)
{
	if (fFilterMode != kExclude)
		return EINVAL;

	if (!fAddresses.Has(sourceAddress))
		return EADDRNOTAVAIL;

	fAddresses.Remove(sourceAddress);
	return B_OK;
}


template<typename Addressing> status_t
MulticastGroupInterface<Addressing>::AddSSM(const AddressType &sourceAddress)
{
	if (fFilterMode == kExclude)
		return EINVAL;

	if (!fAddresses.Has(sourceAddress)
		&& fAddresses.Count() >= kMaxMulticastSourcesPerGroup) {
		return ENOBUFS;
	}

	return fAddresses.Add(sourceAddress);
}


template<typename Addressing> status_t
MulticastGroupInterface<Addressing>::DropSSM(const AddressType &sourceAddress)
{
	if (fFilterMode == kExclude)
		return EINVAL;

	if (!fAddresses.Has(sourceAddress))
		return EADDRNOTAVAIL;

	fAddresses.Remove(sourceAddress);
		// if this was the last source, the group is now empty, and will be
		// left when the caller returns the state
	return B_OK;
}


template<typename Addressing> bool
MulticastGroupInterface<Addressing>::IsEmpty() const
{
	return fFilterMode == kInclude && fAddresses.IsEmpty();
}


template<typename Addressing> void
MulticastGroupInterface<Addressing>::Clear()
{
	fFilterMode = kInclude;
	fAddresses.Clear();

	// Leave the group whenever it was joined, even if it is empty already,
	// so that the global multicast state never keeps a pointer to us.
	if (fJoined) {
		fJoined = false;
		Addressing::LeaveGroup(this);
	}
}


template<typename Addressing> bool
MulticastGroupInterface<Addressing>::FilterAccepts(net_buffer *buffer) const
{
	bool has = fAddresses.Has(Addressing::AddressFromSockAddr(
		buffer->source));

	return (has && fFilterMode == kInclude)
		|| (!has && fFilterMode == kExclude);
}


template<typename Addressing>
MulticastFilter<Addressing>::MulticastFilter(ProtocolType *socket)
	: fParent(socket), fStates()
{
}


template<typename Addressing>
MulticastFilter<Addressing>::~MulticastFilter()
{
	ASSERT(fStates.IsEmpty());
}


template<typename Addressing> status_t
MulticastFilter<Addressing>::GetState(const AddressType &groupAddress,
	net_interface *interface, GroupInterface* &state, bool create)
{
	state = fStates.Lookup(std::make_pair(&groupAddress, interface->index));

	if (state == NULL && create) {
		if ((int32)fStates.CountElements() >= kMaxMulticastGroupsPerSocket)
			return ENOBUFS;

		// the group keeps its own reference to the interface; what gives
		// it up is allocated first, so that releasing it cannot fail
		typename Addressing::InterfaceRelease *release
			= new (nothrow) typename Addressing::InterfaceRelease;
		if (release == NULL)
			return B_NO_MEMORY;

		net_interface *groupInterface
			= Addressing::AcquireInterface(interface, release);
		if (groupInterface == NULL)
			return B_DEVICE_NOT_FOUND;

		state = new (nothrow) GroupInterface(this, groupAddress,
			groupInterface, release);
		if (state == NULL) {
			Addressing::ReleaseInterface(groupInterface, release);
			return B_NO_MEMORY;
		}

		status_t status = fStates.Insert(state);
		if (status < B_OK) {
			delete state;
			return status;
		}

		status = Addressing::JoinGroup(state);
		if (status < B_OK) {
			fStates.Remove(state);
			delete state;
			return status;
		}
		state->SetJoined();

	} else if (create)
		return EADDRINUSE;

	return B_OK;
}


/*!	Returns the group this filter joined on the interface with the given
	index, without looking the interface up: it works while the interface
	is going down or after it was removed, as the group still holds a
	reference to it.
*/
template<typename Addressing>
typename MulticastFilter<Addressing>::GroupInterface *
MulticastFilter<Addressing>::FindState(const AddressType &groupAddress,
	uint32 interfaceIndex)
{
	return fStates.Lookup(std::make_pair(&groupAddress, interfaceIndex));
}


template<typename Addressing> void
MulticastFilter<Addressing>::ReturnState(GroupInterface *state)
{
	if (state->IsEmpty())
		_ReturnState(state);
}


template<typename Addressing> void
MulticastFilter<Addressing>::_ReturnState(GroupInterface *state)
{
	fStates.Remove(state);
	delete state;
}


template<typename Addressing> void
MulticastFilter<Addressing>::ClearStates()
{
	while (true) {
		typename States::Iterator iterator = fStates.GetIterator();
		if (!iterator.HasNext())
			return;

		GroupInterface *state = iterator.Next();
		state->Clear();
		_ReturnState(state);
	}
}


// IPv6 explicit template instantiation
template class MulticastFilter<IPv6Multicast>;
template class MulticastGroupInterface<IPv6Multicast>;
