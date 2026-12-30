#!/usr/bin/env python3
# Copyright 2026, Alan Shearer, sakison@gmail.com.
# SPDX-License-Identifier: MIT
"""Run the send window and duplicate acknowledgement part of
TCPEndpoint::_Receive() from TCPEndpoint.cpp. An acknowledgement only
counts as a duplicate if it carries no data, no FIN, acknowledges nothing
new while data is outstanding, and leaves the advertised window unchanged
(RFC 5681, section 2). A pure window update is not a duplicate: counting
it would trigger fast retransmit and halve the congestion window for no
loss. The window must be compared before the endpoint takes on the new
one, or every acknowledgement looks unchanged."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'TCPEndpoint.cpp').read_text()
receive = source.index('\nTCPEndpoint::_Receive(')
start = source.index('\tif (fSendWindow < fSendMaxSegmentSize', receive)
end = source.index('\t\t} else if (segment.acknowledge < fSendUnacknowledged)',
    start)
part = source[start:end]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t uint8;
typedef uint32_t uint32;
typedef int32_t int32;

#define TRACE(...) do {} while (false)

#define TCP_FLAG_FINISH 0x01
#define TCP_FLAG_ACKNOWLEDGE 0x10
#define TCP_DEFAULT_MAX_SEGMENT_SIZE 536

enum {
	SEND_QUEUED = 0x0004,
	DROP = 0x0010,
	IMMEDIATE_ACKNOWLEDGE = 0x0040,
};

enum tcp_state {
	CLOSED,
	LISTEN,
	SYNCHRONIZE_SENT,
	SYNCHRONIZE_RECEIVED,
	ESTABLISHED,
};

class tcp_sequence {
public:
	tcp_sequence() : fNumber(0) {}
	tcp_sequence(uint32 number) : fNumber(number) {}
	uint32 Number() const { return fNumber; }
private:
	uint32 fNumber;
};

inline bool
operator==(tcp_sequence a, tcp_sequence b)
{
	return a.Number() == b.Number();
}

inline bool
operator!=(tcp_sequence a, tcp_sequence b)
{
	return a.Number() != b.Number();
}

inline bool
operator<(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) < 0;
}

struct tcp_segment_header {
	uint8 flags;
	tcp_sequence acknowledge;
};

struct net_buffer {
	uint32 size;
};

class TCPEndpoint {
public:
	int32 ReceivePart(tcp_segment_header& segment, net_buffer* buffer,
		uint32 advertisedWindow);
	void _MarkEstablished() { fState = ESTABLISHED; }
	void _DuplicateAcknowledge(tcp_segment_header&) { fDuplicates++; }

	tcp_state fState;
	uint32 fSendWindow;
	uint32 fSendMaxWindow;
	uint32 fSendMaxSegmentSize;
	tcp_sequence fSendUnacknowledged;
	tcp_sequence fSendMax;
	int fDuplicates;
};

int32
TCPEndpoint::ReceivePart(tcp_segment_header& segment, net_buffer* buffer,
	uint32 advertisedWindow)
{
	int32 action = 0;
'''

main = r'''
		}
	}
	return action;
}

static TCPEndpoint endpoint;
static tcp_segment_header segment;
static net_buffer buffer;

// 2000 bytes are in flight with a 20000 byte send window; the peer's
// segment acknowledges nothing new.
static void
reset()
{
	endpoint = TCPEndpoint();
	endpoint.fState = ESTABLISHED;
	endpoint.fSendWindow = 20000;
	endpoint.fSendMaxWindow = 20000;
	endpoint.fSendMaxSegmentSize = 1460;
	endpoint.fSendUnacknowledged = tcp_sequence(1000);
	endpoint.fSendMax = tcp_sequence(3000);
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	segment.acknowledge = tcp_sequence(1000);
	buffer.size = 0;
}

int
main()
{
	// Same window: a duplicate acknowledgement.
	reset();
	endpoint.ReceivePart(segment, &buffer, 20000);
	assert(endpoint.fDuplicates == 1);

	// A window update, larger or smaller: not a duplicate, and the endpoint
	// takes on the new window.
	reset();
	endpoint.ReceivePart(segment, &buffer, 40000);
	assert(endpoint.fDuplicates == 0);
	assert(endpoint.fSendWindow == 40000);
	assert(endpoint.fSendMaxWindow == 40000);

	reset();
	endpoint.ReceivePart(segment, &buffer, 10000);
	assert(endpoint.fDuplicates == 0);
	assert(endpoint.fSendWindow == 10000);

	// Data, a FIN, or nothing outstanding: not a duplicate.
	reset();
	buffer.size = 100;
	endpoint.ReceivePart(segment, &buffer, 20000);
	assert(endpoint.fDuplicates == 0);

	reset();
	segment.flags |= TCP_FLAG_FINISH;
	endpoint.ReceivePart(segment, &buffer, 20000);
	assert(endpoint.fDuplicates == 0);

	reset();
	endpoint.fSendMax = endpoint.fSendUnacknowledged;
	endpoint.ReceivePart(segment, &buffer, 20000);
	assert(endpoint.fDuplicates == 0);

	printf("all duplicate acknowledgement checks passed\n");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    test = Path(directory) / 'test.cpp'
    test.write_text(fixture + part + main)
    binary = Path(directory) / 'test'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
        '-Werror', '-fsanitize=address,undefined', '-o', str(binary),
        str(test)], check=True)
    subprocess.run([str(binary)], check=True)
