#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the SYN-cache segment classifier and retransmission schedule from
EndpointManager.cpp unchanged. The classifier checks the exact completing
ACK, recognizes a retransmitted SYN, answers in-window non-completing ACKs
with a reset, drops out-of-window probes, and bounds SYN-ACK
retransmissions."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'EndpointManager.cpp').read_text()

def extract(start_marker, end_marker):
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    return source[start:end]

interval = extract('static inline bigtime_t\nsyncache_retransmit_interval',
    '\n\n\nConnectionHashDefinition')
classifier = extract('static syncache_segment_result\nsyncache_classify_segment',
    '\n\n\n/*!\tClassifies a segment that reached')

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef int32_t int32;
typedef int64_t bigtime_t;

#define TCP_FLAG_FINISH 0x01
#define TCP_FLAG_SYNCHRONIZE 0x02
#define TCP_FLAG_RESET 0x04
#define TCP_FLAG_ACKNOWLEDGE 0x10
#define TCP_SYN_RETRANSMIT_TIMEOUT 1000000
#define TCP_MAX_RETRANSMIT_TIMEOUT 60000000
#define TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS 8

#define min_c(a, b) ((a) > (b) ? (b) : (a))

class tcp_sequence {
public:
	tcp_sequence() : fNumber(0) {}
	tcp_sequence(uint32 number) : fNumber(number) {}
	uint32 Number() const { return fNumber; }
private:
	uint32 fNumber;
};

inline bool operator==(tcp_sequence a, tcp_sequence b)
{
	return a.Number() == b.Number();
}

inline bool operator<(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) < 0;
}

inline bool operator>=(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) >= 0;
}

inline tcp_sequence operator+(tcp_sequence a, tcp_sequence b)
{
	return a.Number() + b.Number();
}

struct tcp_segment_header {
	uint32 sequence = 0;
	uint32 acknowledge = 0;
	uint8 flags = 0;
};

enum syncache_segment_result {
	SYNCACHE_SEGMENT_NONE,
	SYNCACHE_SEGMENT_COMPLETE,
	SYNCACHE_SEGMENT_RETRANSMIT,
	SYNCACHE_SEGMENT_DROP,
	SYNCACHE_SEGMENT_RESET
};

struct SyncacheEntry {
	uint32 fInitialReceiveSequence = 1000;
	uint32 fInitialSendSequence = 5000;
	uint32 fReceiveBufferSize = 4096;
	uint32 fRetransmitCount = 0;
	bool fCompleting = false;
};

''' + interval + r'''

''' + classifier + r'''
'''

main = r'''
static void
reset_entry(SyncacheEntry& entry, uint32 irs = 1000, uint32 iss = 5000)
{
	entry = SyncacheEntry();
	entry.fInitialReceiveSequence = irs;
	entry.fInitialSendSequence = iss;
}

int
main()
{
	// The retransmission schedule follows the endpoint's SYN-ACK budget:
	// five one-second retries, then 2, 4, 8 and 16 seconds.
	assert(syncache_retransmit_interval(0) == 1000000);
	assert(syncache_retransmit_interval(4) == 1000000);
	assert(syncache_retransmit_interval(5) == 2000000);
	assert(syncache_retransmit_interval(6) == 4000000);
	assert(syncache_retransmit_interval(7) == 8000000);
	assert(syncache_retransmit_interval(8) == 16000000);

	SyncacheEntry entry;
	tcp_segment_header segment;
	reset_entry(entry);

	// ACK of ISS + 1 at IRS + 1 completes the handshake.
	segment.sequence = 1001;
	segment.acknowledge = 5001;
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_COMPLETE);

	// Data or a FIN may accompany the completing ACK.
	segment.flags |= TCP_FLAG_FINISH;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_COMPLETE);

	// The wrong acknowledgement does not complete. In the receive window it
	// is reset; outside it is dropped.
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	segment.acknowledge = 5000;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_RESET);
	segment.sequence = 1001 + 4096;
	segment.acknowledge = 5001;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_DROP);

	// A retransmitted SYN asks for the SYN-ACK again, but only within budget.
	segment.sequence = 1000;
	segment.acknowledge = 0;
	segment.flags = TCP_FLAG_SYNCHRONIZE;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_RETRANSMIT);
	entry.fRetransmitCount = TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_DROP);
	entry.fRetransmitCount = 0;

	// A different SYN is not a retransmission and is dropped.
	segment.sequence = 999;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_DROP);

	// While one completion is being materialized, concurrent duplicates do
	// not spawn a second endpoint.
	entry.fCompleting = true;
	segment.sequence = 1001;
	segment.acknowledge = 5001;
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_DROP);
	entry.fCompleting = false;

	// Sequence comparisons wrap correctly: IRS + 1 is 0 here.
	reset_entry(entry, 0xffffffff, 0xffffff00);
	segment.sequence = 0;
	segment.acknowledge = 0xffffff01;
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_COMPLETE);

	printf("all SYN-cache classifier checks passed\n");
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
