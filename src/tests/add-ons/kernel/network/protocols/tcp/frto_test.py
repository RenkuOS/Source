#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run TCPEndpoint::_FRTOAcknowledgeAction() from TCPEndpoint.cpp through
the RFC 5682 decision matrix: duplicate acknowledgments always exit into
conventional recovery, a first acknowledgment covering everything
transmitted is ambiguous, a partial advance leads to new transmissions,
and an advancing second acknowledgment declares the timeout spurious."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'TCPEndpoint.cpp').read_text()
start = source.index('int32\nTCPEndpoint::_FRTOAcknowledgeAction(')
function = source[start:source.index('\n}\n', start) + 3]
function = function.replace('int32\nTCPEndpoint::_FRTOAcknowledgeAction(',
        'int32\naction(', 1)

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t uint8;
typedef uint32_t uint32;
typedef int32_t int32;

template<typename T>
static inline T min_c(T a, T b) { return a < b ? a : b; }

enum {
	FRTO_NONE = 0,
	FRTO_FIRST_ACK,
	FRTO_SECOND_ACK
};

enum {
	FRTO_ACTION_NONE = 0,
	FRTO_ACTION_CONVENTIONAL,
	FRTO_ACTION_SEND_NEW,
	FRTO_ACTION_SPURIOUS
};

class tcp_sequence {
public:
	tcp_sequence() : fNumber(0) {}
	tcp_sequence(uint32 number) : fNumber(number) {}
	uint32 Number() const { return fNumber; }
	bool operator>=(const tcp_sequence& other) const {
		return (int32)(fNumber - other.fNumber) >= 0;
	}
	bool operator<(const tcp_sequence& other) const {
		return (int32)(fNumber - other.fNumber) < 0;
	}
private:
	uint32 fNumber;
};

struct Endpoint {
	uint8 fFRTOState = FRTO_NONE;
	uint32 fCongestionWindow = 1000;
	uint32 fSendMaxSegmentSize = 1000;
	tcp_sequence fSendMax;
	tcp_sequence fFRTORetransmitEnd;

''' + function + r'''
};
'''

main = r'''
int
main()
{
	Endpoint endpoint;

	// inactive state never produces an action
	assert(endpoint.action(tcp_sequence(100), false, true, true)
		== FRTO_ACTION_NONE);

	// first acknowledgment not covering the retransmission exits
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	endpoint.fSendMax = tcp_sequence(10000);
	endpoint.fFRTORetransmitEnd = tcp_sequence(6000);
	assert(endpoint.action(tcp_sequence(5999), false, true, true)
		== FRTO_ACTION_CONVENTIONAL);
	assert(endpoint.fFRTOState == FRTO_NONE);

	// a wrapped acknowledgment after the retransmission end is not
	// misclassified as not covering it
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	endpoint.fFRTORetransmitEnd = tcp_sequence(0xffffff00);
	endpoint.fSendMax = tcp_sequence(10000);
	assert(endpoint.action(tcp_sequence(100), false, true, true)
		== FRTO_ACTION_SEND_NEW);
	assert(endpoint.fFRTOState == FRTO_SECOND_ACK);

	// first duplicate acknowledgment exits into conventional recovery
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	endpoint.fSendMax = tcp_sequence(10000);
	endpoint.fFRTORetransmitEnd = tcp_sequence(5000);
	assert(endpoint.action(tcp_sequence(5000), true, true, true)
		== FRTO_ACTION_CONVENTIONAL);
	assert(endpoint.fFRTOState == FRTO_NONE);

	// first acknowledgment covering everything transmitted is ambiguous
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	endpoint.fFRTORetransmitEnd = tcp_sequence(5000);
	assert(endpoint.action(tcp_sequence(10000), false, true, true)
		== FRTO_ACTION_CONVENTIONAL);
	assert(endpoint.action(tcp_sequence(10000), false, true, true)
		== FRTO_ACTION_NONE);
	assert(endpoint.fFRTOState == FRTO_NONE);

	// first partial advance with open window and new data: send new
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	assert(endpoint.action(tcp_sequence(6000), false, true, true)
		== FRTO_ACTION_SEND_NEW);
	assert(endpoint.fFRTOState == FRTO_SECOND_ACK);

	// partial advance without new data or window: conventional
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	assert(endpoint.action(tcp_sequence(6000), false, true, false)
		== FRTO_ACTION_CONVENTIONAL);
	endpoint.fFRTOState = FRTO_FIRST_ACK;
	assert(endpoint.action(tcp_sequence(6000), false, false, true)
		== FRTO_ACTION_CONVENTIONAL);

	// advancing second acknowledgment declares the timeout spurious
	endpoint.fFRTOState = FRTO_SECOND_ACK;
	assert(endpoint.action(tcp_sequence(7000), false, true, true)
		== FRTO_ACTION_SPURIOUS);
	assert(endpoint.fFRTOState == FRTO_NONE);

	// duplicate second acknowledgment caps the window at 3 MSS
	endpoint.fFRTOState = FRTO_SECOND_ACK;
	endpoint.fCongestionWindow = 10000;
	assert(endpoint.action(tcp_sequence(6000), true, true, true)
		== FRTO_ACTION_CONVENTIONAL);
	assert(endpoint.fCongestionWindow == 3000);
	assert(endpoint.fFRTOState == FRTO_NONE);

	// a smaller window is kept as is
	endpoint.fFRTOState = FRTO_SECOND_ACK;
	endpoint.fCongestionWindow = 2000;
	endpoint.action(tcp_sequence(6000), true, true, true);
	assert(endpoint.fCongestionWindow == 2000);

	printf("all F-RTO decision checks passed\n");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    test = Path(directory) / 'test.cpp'
    test.write_text(fixture + main)
    binary = Path(directory) / 'test'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
        '-Werror', '-fsanitize=address,undefined', '-o', str(binary),
        str(test)], check=True)
    subprocess.run([str(binary)], check=True)
