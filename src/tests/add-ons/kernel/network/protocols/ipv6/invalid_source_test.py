#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run is_invalid_source_address() from ipv6.cpp against multicast,
unspecified, and loopback source addresses."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/ipv6/ipv6.cpp').read_text()
start = source.index('static bool\nis_invalid_source_address(')
function = source[start:source.index('\n}\n', start) + 3]

fixture = r'''
#include <arpa/inet.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t uint32;
typedef uint8_t uint8;
typedef uint16_t uint16;

#define IFF_BROADCAST 0x2
#define IFT_LOOP 24
#define AF_LINK 4

struct sockaddr_dl {
	uint8_t sdl_len;
	uint8_t sdl_family;
	uint16_t sdl_e_type;
	uint32_t sdl_index;
	uint8_t sdl_type;
	uint8_t sdl_nlen;
	uint8_t sdl_alen;
	uint8_t sdl_slen;
	uint8_t sdl_data[46];
};

struct net_device {
	uint32 flags;
	uint32 type;
	uint32 index;
};

struct net_interface {
	net_device* device;
};

struct net_interface_address {
	sockaddr* destination;
	net_interface* interface;
};

struct net_buffer {
	sockaddr* source;
	net_interface_address* interface_address;
	uint32 index;
};

'''

main = r'''
static in6_addr
address(const char* text)
{
	in6_addr result;
	assert(inet_pton(AF_INET6, text, &result) == 1);
	return result;
}

int
main()
{
	net_device ethernetDevice = { IFF_BROADCAST, 0, 1 };
	net_device loopDevice = { 0, IFT_LOOP, 3 };
	net_buffer buffer = {};

	const in6_addr unicastDestination = address("2001:db8::1");
	const in6_addr multicastDestination = address("ff02::1");
	const in6_addr multicastSource = address("ff02::2");
	const in6_addr unspecifiedSource = address("::");
	const in6_addr loopbackSource = address("::1");
	const in6_addr globalSource = address("2001:db8::2");
	const in6_addr linkLocalSource = address("fe80::1");

	// Multicast sources are always invalid (RFC 4291 2.7).
	assert(is_invalid_source_address(multicastSource, unicastDestination,
		&buffer, false));
	assert(is_invalid_source_address(multicastSource, multicastDestination,
		&buffer, false));
	assert(is_invalid_source_address(multicastSource, unicastDestination,
		&buffer, true));
	assert(!is_invalid_source_address(globalSource, unicastDestination,
		&buffer, false));
	assert(!is_invalid_source_address(linkLocalSource, unicastDestination,
		&buffer, false));

	// The unspecified source is valid only towards multicast destinations,
	// as used by duplicate address detection and similar bootstrap traffic.
	assert(is_invalid_source_address(unspecifiedSource, unicastDestination,
		&buffer, false));
	assert(is_invalid_source_address(unspecifiedSource, unicastDestination,
		&buffer, true));
	assert(!is_invalid_source_address(unspecifiedSource, multicastDestination,
		&buffer, false));

	// Loopback sources are valid only when locally delivered or received
	// through the loopback device.
	sockaddr_dl ethernetLink = {};
	ethernetLink.sdl_family = AF_LINK;
	ethernetLink.sdl_index = ethernetDevice.index;
	sockaddr_dl loopLink = {};
	loopLink.sdl_family = AF_LINK;
	loopLink.sdl_type = IFT_LOOP;
	loopLink.sdl_index = loopDevice.index;

	buffer.source = NULL;
	buffer.index = ethernetDevice.index;
	assert(is_invalid_source_address(loopbackSource, unicastDestination,
		&buffer, false));
	buffer.source = (sockaddr*)&ethernetLink;
	assert(is_invalid_source_address(loopbackSource, unicastDestination,
		&buffer, false));
	buffer.source = (sockaddr*)&loopLink;
	assert(is_invalid_source_address(loopbackSource, unicastDestination,
		&buffer, false));
	buffer.index = loopDevice.index;
	assert(!is_invalid_source_address(loopbackSource, unicastDestination,
		&buffer, false));
	buffer.source = NULL;
	buffer.index = ethernetDevice.index;
	assert(!is_invalid_source_address(loopbackSource, unicastDestination,
		&buffer, true));

	printf("all IPv6 invalid-source checks passed\n");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    test = Path(directory) / 'test.cpp'
    test.write_text(fixture + function + main)
    binary = Path(directory) / 'test'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
        '-Werror', '-fsanitize=address,undefined', '-o', str(binary),
        str(test)], check=True)
    subprocess.run([str(binary)], check=True)
