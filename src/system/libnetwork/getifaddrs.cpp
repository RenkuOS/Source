/*
 * Copyright 2015, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include <algorithm>
#include <new>

#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>

#include <AutoDeleter.h>

#include <ifaddrs.h>


static sockaddr*
copy_address(const sockaddr& address)
{
	if (address.sa_family == AF_UNSPEC)
		return NULL;

	sockaddr_storage* copy = new (std::nothrow) sockaddr_storage;
	if (copy == NULL)
		return NULL;

	size_t length = std::min(sizeof(sockaddr_storage), (size_t)address.sa_len);
	switch (address.sa_family) {
		case AF_INET:
			length = sizeof(sockaddr_in);
			break;
		case AF_INET6:
			length = sizeof(sockaddr_in6);
			break;
	}
	memcpy(copy, &address, length);
	copy->ss_len = length;
	return (sockaddr*)copy;
}


/*!	Allocates an entry for interface \a name with \a flags, and puts it at
	the head of the list in \a previous.
*/
static struct ifaddrs*
_add_ifaddrs(const char* name, uint32 flags, struct ifaddrs** previous)
{
	struct ifaddrs* current = new(std::nothrow) ifaddrs();
	if (current == NULL) {
		errno = B_NO_MEMORY;
		return NULL;
	}

	current->ifa_next = *previous;
	*previous = current;

	current->ifa_name = strdup(name);
	current->ifa_flags = flags;
	current->ifa_addr = NULL;
	current->ifa_netmask = NULL;
	current->ifa_dstaddr = NULL;
	current->ifa_data = NULL;
	return current;
}


static int
_getifaddrs(int domain, struct ifaddrs** previous)
{
	FileDescriptorCloser socket (::socket(domain, SOCK_DGRAM, 0));
	if (!socket.IsSet())
		return -1;

	// Each domain counts its own interfaces: AF_LINK lists every device the
	// stack has, and a device that was removed stays until its last user
	// lets go of it, while AF_INET lists only configured interfaces. An
	// entry is the name and the address, padded to an ifreq. One that came
	// between the count and the list costs another round.
	const size_t entrySize = std::max(sizeof(ifreq),
		IF_NAMESIZE + sizeof(sockaddr_storage));
	ArrayDeleter<char> buffer;
	ifconf config;
	for (int32 attempt = 0;; attempt++) {
		config.ifc_len = sizeof(config.ifc_value);
		if (ioctl(socket.Get(), SIOCGIFCOUNT, &config, sizeof(struct ifconf))
				< 0) {
			return -1;
		}
		if (config.ifc_value <= 0)
			return 0;

		size_t length = (config.ifc_value + attempt) * entrySize;
		buffer.SetTo(new(std::nothrow) char[length]);
		if (!buffer.IsSet()) {
			errno = B_NO_MEMORY;
			return -1;
		}

		config.ifc_buf = buffer.Get();
		config.ifc_len = length;
		if (ioctl(socket.Get(), SIOCGIFCONF, &config, sizeof(struct ifconf))
				== 0) {
			break;
		}
		if (errno != ENOBUFS || attempt == 3)
			return -1;
	}

	ifreq* interfaces = (ifreq*)buffer.Get();
	ifreq* end = (ifreq*)(buffer.Get() + config.ifc_len);

	while (interfaces < end) {
		const char* name = interfaces[0].ifr_name;

		ifreq request;
		strlcpy(request.ifr_name, name, IF_NAMESIZE);
		uint32 flags = 0;
		if (ioctl(socket.Get(), SIOCGIFFLAGS, &request, sizeof(struct ifreq))
				== 0)
			flags = request.ifr_flags;

		// SIOCGIFCONF only reports the first address of each interface, but
		// getifaddrs() has to list them all, like on other platforms. The
		// interface keeps the addresses of all families in one list, so
		// skip the others.
		bool found = false;
		strlcpy(request.ifr_name, name, IF_NAMESIZE);
		if (domain != AF_LINK
			&& ioctl(socket.Get(), B_SOCKET_COUNT_ALIASES, &request,
				sizeof(struct ifreq)) == 0) {
			// Walk backwards, so that the list keeps the address order
			for (int32 index = request.ifr_count - 1; index >= 0; index--) {
				ifaliasreq alias;
				memset(&alias, 0, sizeof(alias));
				strlcpy(alias.ifra_name, name, IF_NAMESIZE);
				alias.ifra_index = index;
				if (ioctl(socket.Get(), B_SOCKET_GET_ALIAS, &alias,
						sizeof(struct ifaliasreq)) != 0
					|| alias.ifra_addr.ss_family != domain) {
					// Wrong family, or removed since it was counted
					continue;
				}

				struct ifaddrs* current = _add_ifaddrs(name, flags, previous);
				if (current == NULL)
					return -1;

				current->ifa_addr = copy_address((sockaddr&)alias.ifra_addr);
				current->ifa_netmask
					= copy_address((sockaddr&)alias.ifra_mask);
				current->ifa_dstaddr
					= copy_address((sockaddr&)alias.ifra_destination);
				found = true;
			}
		}

		if (!found) {
			// The link address, or no address of this family: keep the
			// single entry SIOCGIFCONF gave for the interface
			struct ifaddrs* current = _add_ifaddrs(name, flags, previous);
			if (current == NULL)
				return -1;

			current->ifa_addr = copy_address(interfaces[0].ifr_addr);

			strlcpy(request.ifr_name, name, IF_NAMESIZE);
			if (ioctl(socket.Get(), SIOCGIFNETMASK, &request,
					sizeof(struct ifreq)) == 0) {
				current->ifa_netmask = copy_address(request.ifr_mask);
			}
			if (ioctl(socket.Get(), SIOCGIFDSTADDR, &request,
					sizeof(struct ifreq)) == 0) {
				current->ifa_dstaddr = copy_address(request.ifr_dstaddr);
			}
		}

		// Move on to next interface
		interfaces = (ifreq*)((uint8_t*)interfaces
			+ _SIZEOF_ADDR_IFREQ(interfaces[0]));
	}

	return 0;
}


/*! Returns a chained list of all interfaces. */
int
getifaddrs(struct ifaddrs** _ifaddrs)
{
	if (_ifaddrs == NULL) {
		errno = B_BAD_VALUE;
		return -1;
	}

	struct ifaddrs* previous = NULL;
	int serrno = errno;
	const int domains[] = { AF_INET, AF_INET6, AF_LINK };
	for (size_t i = 0; i < sizeof(domains) / sizeof(domains[0]); i++) {
		if (_getifaddrs(domains[i], &previous) < 0 && errno != B_UNSUPPORTED) {
			freeifaddrs(previous);
			return -1;
		}
	}
	errno = serrno;

	*_ifaddrs = previous;
	return 0;
}


void
freeifaddrs(struct ifaddrs* ifa)
{
	while (ifa != NULL) {
		free((void*)ifa->ifa_name);
		delete (sockaddr_storage*)ifa->ifa_addr;
		delete (sockaddr_storage*)ifa->ifa_netmask;
		delete (sockaddr_storage*)ifa->ifa_dstaddr;

		struct ifaddrs* next = ifa->ifa_next;
		delete ifa;
		ifa = next;
	}
}

