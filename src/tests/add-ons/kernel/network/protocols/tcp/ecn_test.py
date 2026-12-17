#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run TCPEndpoint::_ProcessECN() from TCPEndpoint.cpp: a received CE mark
echoes back until CWR, an echoed ECE reduces the congestion window at most
once per window of data, a pending CWR blocks repeated reduction while no
new data can carry it, and ECE is ignored as a congestion signal when the
segment does not carry a valid acknowledgement."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'TCPEndpoint.cpp').read_text()
start = source.index('void\nTCPEndpoint::_ProcessECN(')
function = source[start:source.index('\n}\n', start) + 3]
function = function.replace('void\nTCPEndpoint::_ProcessECN(',
        'void\nrun(', 1)

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef int32_t int32;

#define TRACE(...) do {} while (false)
#define B_PRIu32 "u"

#define TCP_FLAG_CONGESTION_NOTIFICATION_ECHO 0x40
#define TCP_FLAG_CONGESTION_WINDOW_REDUCED 0x80
#define NET_BUFFER_CONGESTION_EXPERIENCED (1 << 2)

#define FLAG_RECOVERY 0x40
#define FLAG_ECN_NEGOTIATED 0x100000
#define FLAG_ECN_ECHO 0x200000
#define FLAG_ECN_CWR 0x400000

template<typename T>
static inline T max_c(T a, T b) { return a > b ? a : b; }

class tcp_sequence {
public:
	tcp_sequence() : fNumber(0) {}
	tcp_sequence(uint32 number) : fNumber(number) {}
	tcp_sequence operator-(const tcp_sequence& other) const {
		return tcp_sequence(fNumber - other.fNumber);
	}
	uint32 Number() const { return fNumber; }
private:
	uint32 fNumber;
};

static inline bool
operator<(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) < 0;
}

struct tcp_segment_header {
	uint8 flags = 0;
};

struct net_buffer {
	uint32 buffer_flags = 0;
};

struct Endpoint {
	uint32 fFlags = FLAG_ECN_NEGOTIATED;
	uint32 fCongestionWindow = 16000;
	uint32 fSlowStartThreshold = 65535;
	uint32 fSendMaxSegmentSize = 1000;
	tcp_sequence fSendUnacknowledged;
	tcp_sequence fSendMax;
	tcp_sequence fEcnReactionSequence;

''' + function + r'''
};
'''

main = r'''
int
main()
{
	tcp_segment_header segment;
	net_buffer buffer;
	Endpoint ep;
	ep.fSendUnacknowledged = tcp_sequence(1000);
	ep.fSendMax = tcp_sequence(20000);
	ep.fEcnReactionSequence = tcp_sequence(1000);

	// a CWR stops the echo and nothing else happens
	ep.fFlags |= FLAG_ECN_ECHO;
	segment.flags = TCP_FLAG_CONGESTION_WINDOW_REDUCED;
	ep.run(segment, &buffer, true);
	assert((ep.fFlags & FLAG_ECN_ECHO) == 0);
	assert(ep.fCongestionWindow == 16000);

	// a CE mark on received data arms the echo but does not reduce
	buffer.buffer_flags = NET_BUFFER_CONGESTION_EXPERIENCED;
	segment.flags = 0;
	ep.run(segment, &buffer, true);
	assert((ep.fFlags & FLAG_ECN_ECHO) != 0);
	assert(ep.fCongestionWindow == 16000);

	// an echoed ECE reduces the window once: flightSize is 19000,
	// ssthresh becomes 9500, cwnd follows down from 16000
	segment.flags = TCP_FLAG_CONGESTION_NOTIFICATION_ECHO;
	ep.fFlags &= ~FLAG_ECN_CWR;
	ep.run(segment, &buffer, true);
	assert(ep.fSlowStartThreshold == 9500);
	assert(ep.fCongestionWindow == 9500);
	assert((ep.fFlags & FLAG_ECN_CWR) != 0);
	assert(ep.fEcnReactionSequence.Number() == 20000);

	// further echoes within the same window do not reduce again
	uint32 before = ep.fCongestionWindow;
	ep.run(segment, &buffer, true);
	assert(ep.fCongestionWindow == before);

	// without a valid acknowledgement the echo is not a congestion signal
	ep.fSendUnacknowledged = tcp_sequence(20000);
	ep.fSendMax = tcp_sequence(22000);
	before = ep.fCongestionWindow;
	ep.run(segment, &buffer, false);
	assert(ep.fCongestionWindow == before);

	// loss recovery owns the current window's congestion response; ECE
	// must not clamp the inflated recovery window or halve it a second time
	ep.fFlags |= FLAG_RECOVERY;
	ep.run(segment, &buffer, true);
	assert(ep.fCongestionWindow == before);
	ep.fFlags &= ~FLAG_RECOVERY;

	// while CWR is still pending, reaching the end of the reaction window
	// must not let one mark collapse the window again on a one-way connection
	ep.run(segment, &buffer, true);
	assert(ep.fCongestionWindow == before);
	assert(ep.fSlowStartThreshold == 9500);

	// after the first new-data segment has carried CWR, a new echo reacts
	// again: flight is now 2000, so ssthresh bottoms out at 2 MSS
	ep.fFlags &= ~FLAG_ECN_CWR;
	ep.run(segment, &buffer, true);
	assert(ep.fSlowStartThreshold == 2000);
	assert(ep.fCongestionWindow == 2000);

	// the sequence guard uses modular sequence arithmetic rather than
	// depending on where zero or the ISN happen to lie
	Endpoint wrapped;
	wrapped.fSendUnacknowledged = tcp_sequence(0xfffff000);
	wrapped.fSendMax = tcp_sequence(0x1000);
	wrapped.fEcnReactionSequence = tcp_sequence(0xfffff000);
	wrapped.run(segment, &buffer, true);
	assert(wrapped.fSlowStartThreshold == 4096);
	assert(wrapped.fCongestionWindow == 4096);

	// without negotiation nothing happens at all
	Endpoint plain;
	plain.fFlags = 0;
	plain.fSendUnacknowledged = tcp_sequence(1000);
	plain.fSendMax = tcp_sequence(20000);
	plain.run(segment, &buffer, true);
	assert(plain.fCongestionWindow == 16000);

	// a small window is not increased by the reduction
	Endpoint small;
	small.fCongestionWindow = 4000;
	small.fSendUnacknowledged = tcp_sequence(1000);
	small.fSendMax = tcp_sequence(30000);
	small.fEcnReactionSequence = tcp_sequence(1000);
	small.run(segment, &buffer, true);
	assert(small.fCongestionWindow == 4000);
	assert(small.fSlowStartThreshold == 14500);

	printf("all ECN input-processing checks passed\n");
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
