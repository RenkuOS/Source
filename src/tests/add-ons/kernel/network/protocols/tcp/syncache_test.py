#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the SYN-cache segment classifier, SYN retransmission refresh, and
retransmission schedule from EndpointManager.cpp unchanged. The classifier
checks completing ACKs whose sequence is inside the receive window, including
a data segment after a lost or reordered first segment, recognizes a
retransmitted SYN, answers in-window non-completing ACKs with a reset, drops
out-of-window probes, and bounds SYN-ACK retransmissions. The refresh test
checks that ECN is independent of TCP options and that retransmitted SYNs
replace the cached negotiation flags."""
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

updater = extract('static void\nsyncache_update_request',
    '\n\n\n/*!\tInserts a compressed half-open connection')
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
#define TCP_FLAG_CONGESTION_NOTIFICATION_ECHO 0x40
#define TCP_FLAG_CONGESTION_WINDOW_REDUCED 0x80
#define TCP_SYN_RETRANSMIT_TIMEOUT 1000000
#define TCP_MAX_RETRANSMIT_TIMEOUT 60000000
#define TCP_MAX_SYN_ACKNOWLEDGE_RETRANSMITS 8

#define TCP_HAS_WINDOW_SCALE (1 << 0)
#define TCP_HAS_TIMESTAMPS (1 << 1)
#define TCP_SACK_PERMITTED (1 << 2)

#define SYNCACHE_OPTION_WINDOW_SCALE (1 << 0)
#define SYNCACHE_OPTION_TIMESTAMP (1 << 1)
#define SYNCACHE_OPTION_SACK_PERMITTED (1 << 2)
#define SYNCACHE_OPTION_ECN (1 << 3)
#define SYNCACHE_OPTIONS_ENABLED (1 << 4)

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
	uint32 timestamp_value = 0;
	uint32 max_segment_size = 0;
	uint32 advertised_window = 0;
	uint32 window_shift = 0;
	uint32 options = 0;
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
	uint32 fPeerTimestamp = 0;
	uint32 fPeerMaxSegmentSize = 0;
	uint32 fAdvertisedWindow = 0;
	uint32 fPeerWindowShift = 0;
	uint8 fFlags = 0;
	uint32 fRetransmitCount = 0;
	bool fCompleting = false;
};

''' + interval + r'''

''' + updater + r'''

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

	// Request retransmissions refresh the cached negotiation. ECN is a
	// header-flag negotiation and remains independent of TCP_NOOPT; a
	// retransmitted SYN without the ECN setup bits clears it again.
	segment = tcp_segment_header();
	segment.timestamp_value = 1234;
	segment.max_segment_size = 1448;
	segment.advertised_window = 8192;
	segment.window_shift = 3;
	segment.options = TCP_HAS_WINDOW_SCALE | TCP_HAS_TIMESTAMPS
		| TCP_SACK_PERMITTED;
	segment.flags = TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED;
	syncache_update_request(entry, segment, false);
	assert((entry.fFlags & SYNCACHE_OPTIONS_ENABLED) == 0);
	assert((entry.fFlags & SYNCACHE_OPTION_ECN) != 0);
	syncache_update_request(entry, segment, true);
	assert((entry.fFlags & SYNCACHE_OPTIONS_ENABLED) != 0);
	assert((entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) != 0);
	assert((entry.fFlags & SYNCACHE_OPTION_TIMESTAMP) != 0);
	assert((entry.fFlags & SYNCACHE_OPTION_SACK_PERMITTED) != 0);
	assert((entry.fFlags & SYNCACHE_OPTION_ECN) != 0);
	assert(entry.fPeerTimestamp == 1234);
	assert(entry.fPeerMaxSegmentSize == 1448);
	assert(entry.fAdvertisedWindow == 8192);
	assert(entry.fPeerWindowShift == 3);
	segment.flags = 0;
	segment.options = 0;
	syncache_update_request(entry, segment, true);
	assert((entry.fFlags & SYNCACHE_OPTIONS_ENABLED) != 0);
	assert((entry.fFlags & SYNCACHE_OPTION_WINDOW_SCALE) == 0);
	assert((entry.fFlags & SYNCACHE_OPTION_TIMESTAMP) == 0);
	assert((entry.fFlags & SYNCACHE_OPTION_SACK_PERMITTED) == 0);
	assert((entry.fFlags & SYNCACHE_OPTION_ECN) == 0);

	reset_entry(entry);

	// ACK of ISS + 1 at IRS + 1 completes the handshake.
	segment.sequence = 1001;
	segment.acknowledge = 5001;
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_COMPLETE);

	// Data or a FIN may accompany the completing ACK. If the pure ACK and
	// the first data segment were lost or reordered, a later in-window data
	// segment still completes the handshake; the endpoint queues the hole.
	segment.sequence = 1001 + 1448;
	assert(syncache_classify_segment(entry, segment)
		== SYNCACHE_SEGMENT_COMPLETE);
	segment.sequence = 1001;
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
