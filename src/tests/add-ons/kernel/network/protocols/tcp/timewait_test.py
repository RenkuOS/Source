#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the compressed TIME_WAIT segment classifier from EndpointManager.cpp
unchanged. The classifier preserves PAWS, ignores resets, acknowledges data
and retransmitted FINs, rejects SYNs that may not reopen, and applies the
RFC 6191 timestamp/sequence reopen test."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'EndpointManager.cpp').read_text()

start = source.index('static inline bool\ntimewait_sequence_after')
end = source.index('\n\n\n/*!\tMoves a closed endpoint', start)
classifier = source[start:end]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef int32_t int32;
typedef int64_t bigtime_t;

#define TCP_FLAG_FINISH 0x01
#define TCP_FLAG_SYNCHRONIZE 0x02
#define TCP_FLAG_RESET 0x04
#define TCP_FLAG_ACKNOWLEDGE 0x10
#define TCP_FLAG_URGENT 0x20
#define TCP_HAS_TIMESTAMPS 0x02

struct tcp_segment_header {
	uint32 sequence = 0;
	uint32 acknowledge = 0;
	uint8 flags = 0;
	uint32 timestamp_value = 0;
	uint32 options = 0;

	bool AcknowledgeOnly() const
	{
		return (flags & (TCP_FLAG_SYNCHRONIZE | TCP_FLAG_FINISH | TCP_FLAG_RESET
			| TCP_FLAG_URGENT | TCP_FLAG_ACKNOWLEDGE)) == TCP_FLAG_ACKNOWLEDGE;
	}
};

enum timewait_entry_flags {
	TIMEWAIT_OPTION_TIMESTAMP = 1 << 0,
	TIMEWAIT_OPTION_ECN_NEGOTIATED = 1 << 1,
	TIMEWAIT_OPTION_ECN_ECHO = 1 << 2,
};

struct TimeWaitEntry {
	uint32 fReceiveNext = 1001;
	uint32 fSendNext = 5001;
	uint32 fReceivedTimestamp = 100;
	uint8 fFlags = 0;
};

enum timewait_segment_result {
	TIMEWAIT_SEGMENT_NONE,
	TIMEWAIT_SEGMENT_DROP,
	TIMEWAIT_SEGMENT_ACKNOWLEDGE,
	TIMEWAIT_SEGMENT_PAWS_ACKNOWLEDGE,
	TIMEWAIT_SEGMENT_RESET,
	TIMEWAIT_SEGMENT_REOPEN
};

''' + classifier + r'''

static void
reset_entry(TimeWaitEntry& entry, uint32 receiveNext = 1001,
	uint32 sendNext = 5001)
{
	entry = TimeWaitEntry();
	entry.fReceiveNext = receiveNext;
	entry.fSendNext = sendNext;
}

int
main()
{
	TimeWaitEntry entry;
	tcp_segment_header segment;
	reset_entry(entry);

	// Pure acknowledgements are silent, including the final ACK's duplicate.
	segment.sequence = 1001;
	segment.acknowledge = 5001;
	segment.flags = TCP_FLAG_ACKNOWLEDGE;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_DROP);

	// An acknowledgement beyond everything sent is invalid and answered.
	segment.acknowledge = 5002;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_ACKNOWLEDGE);

	// Data or a retransmitted FIN must be acknowledged again.
	segment.acknowledge = 5001;
	assert(timewait_classify_segment(entry, segment, 24)
		== TIMEWAIT_SEGMENT_ACKNOWLEDGE);
	segment.flags |= TCP_FLAG_FINISH;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_ACKNOWLEDGE);

	// Resets are ignored in TIME_WAIT (RFC 1337).
	segment.flags = TCP_FLAG_RESET;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_DROP);

	// Without timestamps, only a SYN beyond the old incoming stream may
	// reopen. A SYN at or before RCV.NXT is reset instead.
	segment.acknowledge = 0;
	segment.flags = TCP_FLAG_SYNCHRONIZE;
	segment.sequence = 1002;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_REOPEN);
	segment.sequence = 1001;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_RESET);

	// With timestamps, an older timestamp is a PAWS failure and is answered;
	// a missing timestamp is silently dropped.
	entry.fFlags |= TIMEWAIT_OPTION_TIMESTAMP;
	segment.sequence = 1002;
	segment.timestamp_value = 99;
	segment.options = TCP_HAS_TIMESTAMPS;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_PAWS_ACKNOWLEDGE);
	segment.timestamp_value = 101;
	segment.options = 0;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_REOPEN);
	segment.sequence = 1001;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_DROP);
	segment.sequence = 1002;

	// A newer timestamp may reopen even at an otherwise old sequence number;
	// at the same timestamp the sequence test still applies.
	segment.options = TCP_HAS_TIMESTAMPS;
	segment.sequence = 1000;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_REOPEN);
	segment.timestamp_value = 100;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_RESET);

	// Sequence comparisons wrap correctly: RCV.NXT is zero here.
	reset_entry(entry, 0, 0xffffff00);
	segment.flags = TCP_FLAG_SYNCHRONIZE;
	segment.sequence = 1;
	segment.timestamp_value = 0;
	segment.options = 0;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_REOPEN);
	segment.sequence = 0xffffffff;
	assert(timewait_classify_segment(entry, segment, 0)
		== TIMEWAIT_SEGMENT_RESET);

	printf("all TIME_WAIT classifier checks passed\n");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    test = Path(directory) / 'test.cpp'
    test.write_text(fixture)
    binary = Path(directory) / 'test'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
        '-Werror', '-fsanitize=address,undefined', '-o', str(binary),
        str(test)], check=True)
    subprocess.run([str(binary)], check=True)
