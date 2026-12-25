#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run icmp_echo_request_is_for_us() from icmp.cpp against unicast, broadcast,
multicast, and foreign unicast echo requests delivered in link layer
broadcast frames."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/icmp/icmp.cpp').read_text()
start = source.index('static bool\nicmp_echo_request_is_for_us(')
function = source[start:source.index('\n}\n', start) + 3]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MSG_BCAST 0x0100
#define MSG_MCAST 0x0200

struct sockaddr {
	uint32_t address;
};

struct net_interface_address {
	sockaddr* local;
};

struct net_buffer {
	sockaddr* destination;
	net_interface_address* interface_address;
	uint32_t msg_flags;
};

struct net_address_module_info {
	bool (*equal_addresses)(const sockaddr* a, const sockaddr* b);
};

struct net_domain {
	net_address_module_info* address_module;
};

static bool
equal_addresses(const sockaddr* a, const sockaddr* b)
{
	return a->address == b->address;
}

'''

main = r'''
int
main()
{
	net_address_module_info addressModule = { equal_addresses };
	net_domain domain = { &addressModule };

	sockaddr ourAddress = { 0x0a00000a };
	sockaddr foreignAddress = { 0x0a0000a9 };
	sockaddr directedBroadcast = { 0x0a0000ff };
	sockaddr limitedBroadcast = { 0xffffffff };
	sockaddr multicastAddress = { 0xe0000001 };
	net_interface_address localInterfaceAddress = { &ourAddress };

	net_buffer buffer = {};
	buffer.interface_address = &localInterfaceAddress;

	// An echo request to one of our own unicast addresses is answered.
	buffer.destination = &ourAddress;
	assert(icmp_echo_request_is_for_us(&buffer, &domain));

	// A foreign unicast destination delivered in a link layer broadcast
	// frame has no interface address and is marked as broadcast.
	buffer.interface_address = NULL;
	buffer.destination = &foreignAddress;
	buffer.msg_flags = MSG_BCAST;
	assert(!icmp_echo_request_is_for_us(&buffer, &domain));
	buffer.msg_flags = 0;
	assert(!icmp_echo_request_is_for_us(&buffer, &domain));

	// Directed broadcast, limited broadcast, and multicast requests are
	// not answered.
	buffer.interface_address = &localInterfaceAddress;
	buffer.destination = &directedBroadcast;
	buffer.msg_flags = MSG_BCAST;
	assert(!icmp_echo_request_is_for_us(&buffer, &domain));
	buffer.destination = &limitedBroadcast;
	assert(!icmp_echo_request_is_for_us(&buffer, &domain));
	buffer.destination = &multicastAddress;
	buffer.msg_flags = MSG_MCAST;
	assert(!icmp_echo_request_is_for_us(&buffer, &domain));

	// A unicast destination that is not ours is not answered either.
	buffer.destination = &foreignAddress;
	buffer.msg_flags = 0;
	assert(!icmp_echo_request_is_for_us(&buffer, &domain));

	printf("all ICMP echo request reply checks passed\n");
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
