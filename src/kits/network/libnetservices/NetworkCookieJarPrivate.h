/*
 * Copyright 2010 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _B_NETWORK_COOKIE_JAR_PRIVATE_H_
#define _B_NETWORK_COOKIE_JAR_PRIVATE_H_


#include <ctype.h>
#include <string.h>

#include <HashMap.h>
#include <HashString.h>

using BPrivate::Network::BNetworkCookie;
using BPrivate::Network::BNetworkCookieJar;
using BPrivate::Network::BNetworkCookieList;


// Whether a URL host is an IP address. RFC 6265 section 5.1.3 matches an IP
// address only exactly, never as a subdomain. An IPv6 host keeps its
// brackets in BUrl::Host(). For IPv4 this follows the "ends in a number"
// rule of the WHATWG URL standard: a host whose last label is a number
// (decimal, or hexadecimal with 0x) is taken as an IPv4 address, as browsers
// do.
static inline bool
cookie_host_is_ip_address(const char* host)
{
	if (host[0] == '[')
		return true;

	size_t length = strlen(host);
	if (length > 0 && host[length - 1] == '.')
		length--;

	size_t start = length;
	while (start > 0 && host[start - 1] != '.')
		start--;

	if (start == length)
		return false;

	const char* label = host + start;
	size_t labelLength = length - start;
	bool hex = labelLength >= 2 && label[0] == '0'
		&& (label[1] == 'x' || label[1] == 'X');
	for (size_t i = hex ? 2 : 0; i < labelLength; i++) {
		if (hex ? !isxdigit((unsigned char)label[i])
				: !isdigit((unsigned char)label[i]))
			return false;
	}
	return true;
}


typedef BPrivate::SynchronizedHashMap<HashString, BNetworkCookieList*>
	BNetworkCookieHashMap;

struct BNetworkCookieJar::PrivateHashMap : public BNetworkCookieHashMap {
};

struct BNetworkCookieJar::PrivateIterator {
								PrivateIterator(
									BNetworkCookieHashMap::Iterator it)
									:
									fCookieMapIterator(it)
								{
								}

	HashString					fKey;
	BNetworkCookieHashMap::Iterator
								fCookieMapIterator;
};

#endif // _B_NETWORK_COOKIE_JAR_PRIVATE_H_
