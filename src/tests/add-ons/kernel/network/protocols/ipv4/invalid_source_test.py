#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run is_invalid_source_address() from ipv4.cpp against multicast,
limited/directed broadcast, and loopback source addresses."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/ipv4/ipv4.cpp').read_text()
start = source.index('static bool\nis_invalid_source_address(')
function = source[start:source.index('\n}\n', start) + 3]

fixture = r'''
#include <arpa/inet.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t in_addr_t;
typedef uint32_t uint32;

#define IFF_BROADCAST 0x2
#define IFT_LOOP 24
struct net_device {
	uint32 flags;
	uint32 type;
	uint32 index;
};

struct net_interface {
	net_device* device;
};

struct net_interface_address {
	sockaddr_in* destination;
	net_interface* interface;
};

struct net_buffer {
	net_interface_address* interface_address;
	uint32 index;
};

'''

main = r'''
static in_addr_t
address(const char* text)
{
	return inet_addr(text);
}

static sockaddr_in
socket_address(const char* text)
{
	sockaddr_in result = {};
	result.sin_addr.s_addr = address(text);
	return result;
}

int
main()
{
	net_device broadcastDevice = { IFF_BROADCAST, 0, 1 };
	net_device pointToPointDevice = { 0, 0, 2 };
	net_device loopDevice = { 0, IFT_LOOP, 3 };
	net_interface ethernet = { &broadcastDevice };
	net_interface pointToPoint = { &pointToPointDevice };
	net_interface loopback = { &loopDevice };
	sockaddr_in broadcastDestination = socket_address("10.255");
	sockaddr_in peerDestination = socket_address("10.2");
	sockaddr_in loopDestination = socket_address("127.1");
	net_interface_address ethernetAddress
		= { &broadcastDestination, &ethernet };
	net_interface_address peerAddress = { &peerDestination, &pointToPoint };
	net_interface_address loopbackAddress = { &loopDestination, &loopback };
	net_buffer buffer = {};

	// Multicast and limited broadcast sources are always invalid.
	assert(is_invalid_source_address(address("224.1"), &buffer));
	assert(is_invalid_source_address(address("239.255.255.255"), &buffer));
	assert(is_invalid_source_address(address("255.255.255.255"), &buffer));
	assert(!is_invalid_source_address(address("10.2"), &buffer));

	// The directed broadcast address of a broadcast-capable receiving
	// interface is invalid as a source, while a point-to-point peer is not.
	buffer.interface_address = &ethernetAddress;
	assert(is_invalid_source_address(address("10.255"), &buffer));
	assert(!is_invalid_source_address(address("10.2"), &buffer));
	buffer.interface_address = &peerAddress;
	assert(!is_invalid_source_address(address("10.2"), &buffer));

	// Loopback sources are valid only when they arrive on the loopback
	// interface.
	buffer.interface_address = NULL;
	assert(is_invalid_source_address(address("127.1"), &buffer));
	assert(is_invalid_source_address(address("127.255.255.255"), &buffer));
	buffer.interface_address = &loopbackAddress;
	buffer.index = broadcastDevice.index;
	assert(is_invalid_source_address(address("127.0.0.1"), &buffer));
	buffer.index = loopDevice.index;
	assert(!is_invalid_source_address(address("127.0.0.1"), &buffer));

	printf("all IPv4 invalid-source checks passed\n");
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
