#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run RFC 5681 congestion-control decision paths extracted unchanged from
TCPEndpoint.cpp: handshake acknowledgements must not grow cwnd, handshake
loss starts at one segment, fast recovery follows the NewReno ACK heuristic
and does not also use slow-start/congestion-avoidance growth, repeated RTOs
hold ssthresh, timeouts record the highest transmitted sequence in recover,
path-MTU reductions scale cwnd, and idle senders restart at IW."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'TCPEndpoint.cpp').read_text()


def extract_function(signature, rename):
    start = source.index(signature)
    function = source[start:source.index('\n}\n', start) + 3]
    return function.replace(signature, rename, 1)


acknowledged = extract_function('void\nTCPEndpoint::_Acknowledged(',
        'void\n_Acknowledged(')
duplicate = extract_function(
        'void\nTCPEndpoint::_DuplicateAcknowledge(',
        'void\n_DuplicateAcknowledge(')
initial_window = extract_function(
        'uint32\nTCPEndpoint::_InitialCongestionWindow() const',
        'uint32\n_InitialCongestionWindow() const')
idle_restart = extract_function(
        'void\nTCPEndpoint::_ReduceCongestionWindowAfterIdle()',
        'void\n_ReduceCongestionWindowAfterIdle()')

prepare_receive = source.index('\nTCPEndpoint::_PrepareReceivePath(')
initial_select_start = source.index(
        '\tfCongestionWindow = fRetransmitInitialCount != 0', prepare_receive)
initial_select_end = source.index('\tfSendMaxSegments =', initial_select_start)
initial_select_part = source[initial_select_start:initial_select_end]


retransmit = source.index('\nTCPEndpoint::_Retransmit()')
timeout_recover_start = source.index(
        '\tfRecover = fSendMax.Number() - 1;', retransmit)
timeout_recover_end = source.index('\n\treturn false;', timeout_recover_start)
timeout_recover_part = source[timeout_recover_start:timeout_recover_end]
rto_start = source.index(
        '\tif (fState < ESTABLISHED && fRetransmitInitialCount < 4)', retransmit)
rto_end = source.index('\tfSendNext = fSendUnacknowledged;', rto_start)
rto_part = source[rto_start:rto_end]

error_received = source.index('\nTCPEndpoint::ErrorReceived(')
scale_start = source.index('\t\t\tconst uint32 oldMaxSegmentSize', error_received)
scale_end = source.index('\n\t\t\tgStackModule->set_timer', scale_start)
scale_part = source[scale_start:scale_end]

class_prefix = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t uint8;
typedef uint32_t uint32;
typedef uint64_t uint64;
typedef int32_t int32;
typedef int64_t bigtime_t;
typedef int32_t status_t;

#define TRACE(...) do {} while (false)
#define ASSERT(x) assert(x)
#define T(...)

#define TCP_TIMESTAMP_FACTOR 1000
#define TCP_SYN_RETRANSMIT_TIMEOUT 1000000
#define TCP_MAX_RETRANSMIT_TIMEOUT 4000000
#define B_SELECT_WRITE 1

template<typename T>
static inline T min_c(T a, T b) { return a < b ? a : b; }

template<typename T>
static inline T max_c(T a, T b) { return a > b ? a : b; }

enum tcp_state {
	CLOSED,
	LISTEN,
	SYNCHRONIZE_SENT,
	SYNCHRONIZE_RECEIVED,
	ESTABLISHED,
	FINISH_RECEIVED,
	WAIT_FOR_FINISH_ACKNOWLEDGE,
	FINISH_SENT,
	FINISH_ACKNOWLEDGED,
	CLOSING,
	TIME_WAIT
};

enum {
	FLAG_OPTION_TIMESTAMP = 0x02,
	FLAG_RECOVERY = 0x40,
	FLAG_SYN_ACKNOWLEDGED = 0x400000,
	FLAG_TIMEOUT_RETRANSMIT = 0x800000,
};

class tcp_sequence {
public:
	tcp_sequence() : fNumber(0) {}
	tcp_sequence(uint32 number) : fNumber(number) {}
	uint32 Number() const { return fNumber; }
	tcp_sequence& operator=(tcp_sequence sequence) {
		fNumber = sequence.fNumber;
		return *this;
	}
private:
	uint32 fNumber;
};

inline bool operator>(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) > 0;
}

inline bool operator>=(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) >= 0;
}

inline bool operator==(tcp_sequence a, tcp_sequence b)
{
	return a.Number() == b.Number();
}

inline bool operator<(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) < 0;
}

inline bool operator<=(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) <= 0;
}

inline tcp_sequence operator-(tcp_sequence a, tcp_sequence b)
{
	return a.Number() - b.Number();
}

struct tcp_segment_header {
	uint32 acknowledge;
	uint32 timestamp_reply;
};

struct net_timer {};
struct net_socket {};

struct ConditionVariable {
	void NotifyAll() {}
};

class BufferQueue {
public:
	void RemoveUntil(tcp_sequence) {}
	uint32 Available(tcp_sequence) const { return availableBytes; }
	uint32 Used() const { return 0; }
	uint32 Free() const { return 65536; }
	uint32 availableBytes = 0;
};

struct StackModule {
	void cancel_timer(net_timer*) {}
	void set_timer(net_timer*, bigtime_t) {}
};

struct SocketModule {
	void notify(net_socket*, int, uint32) {}
};

static StackModule stackModule;
static SocketModule socketModule;
static StackModule* gStackModule = &stackModule;
static SocketModule* gSocketModule = &socketModule;

static uint32 testNow;

static uint32
tcp_diff_timestamp(uint32 base)
{
	return testNow - base;
}

static bool
is_writable(tcp_state state)
{
	return state == ESTABLISHED || state == FINISH_RECEIVED;
}

class TCPEndpoint {
public:
	TCPEndpoint()
		:
		fSendUnacknowledged(0),
		fSendNext(0),
		fSendMax(0),
		fSendWindow(65535),
		fSendMaxSegmentSize(1000),
		fSendMaxSegments(0),
		fInitialSendSequence(0),
		fEcnReactionSequence(0),
		fPreviousHighestAcknowledge(0),
		fDuplicateAcknowledgeCount(0),
		fPreviousFlightSize(0),
		fRecover(0),
		fSendTime(0),
		fLastDataSendTime(0),
		fRoundTripStartSequence(0),
		fTimeoutRetransmitEnd(0),
		fRetransmitTimeout(1000000),
		fRetransmitInitialCount(4),
		fCongestionWindow(0),
		fSlowStartThreshold(0),
		fState(FINISH_SENT),
		fFlags(FLAG_SYN_ACKNOWLEDGED),
		socket(NULL),
		fSendQueuedCalls(0),
		fResetSlowStartCalls(0)
	{
	}

	status_t _SendQueued(bool force = false)
	{
		(void)force;
		fSendQueuedCalls++;
		return 0;
	}

	void _UpdateRoundTripTime(int32, int32) {}
	void _UpdateSendBuffer(uint32) {}

	void _ResetSlowStart()
	{
		fResetSlowStartCalls++;
		fSlowStartThreshold = 4321;
		fCongestionWindow = fSendMaxSegmentSize;
	}

	void ResetRtoPart()
	{
		fState = ESTABLISHED;
		fRetransmitInitialCount = 4;
		fRetransmitTimeout = 1000000;
	}

	uint32 InitialWindowPart()
	{
@@INITIAL_SELECT_PART@@		return fCongestionWindow;
	}

	void TimeoutRecoverPart()
	{
@@TIMEOUT_RECOVER_PART@@	}

"""

class_tail = r"""
	tcp_sequence fSendUnacknowledged;
	tcp_sequence fSendNext;
	tcp_sequence fSendMax;
	uint32 fSendWindow;
	uint32 fSendMaxSegmentSize;
	uint32 fSendMaxSegments;
	BufferQueue fSendQueue;
	tcp_sequence fInitialSendSequence;
	tcp_sequence fEcnReactionSequence;
	tcp_sequence fPreviousHighestAcknowledge;
	uint32 fDuplicateAcknowledgeCount;
	uint32 fPreviousFlightSize;
	uint32 fRecover;
	uint32 fSendTime;
	uint32 fLastDataSendTime;
	tcp_sequence fRoundTripStartSequence;
	tcp_sequence fTimeoutRetransmitEnd;
	bigtime_t fRetransmitTimeout;
	uint32 fRetransmitInitialCount;
	uint32 fCongestionWindow;
	uint32 fSlowStartThreshold;
	tcp_state fState;
	uint32 fFlags;
	ConditionVariable fSendCondition;
	net_timer fRetransmitTimer;
	net_socket* socket;
	int fSendQueuedCalls;
	int fResetSlowStartCalls;
};

"""

class_prefix = class_prefix.replace('@@INITIAL_SELECT_PART@@', initial_select_part)
class_prefix = class_prefix.replace('@@TIMEOUT_RECOVER_PART@@', timeout_recover_part)
fixture = class_prefix + acknowledged + '\n' + duplicate + '\n' + initial_window + '\n' + idle_restart
fixture += '\n\tvoid RetransmitWindowPart()\n\t{\n' + rto_part + '\t}\n'
fixture += '\n\tuint32 ScaleCongestionWindow(uint32 newMaxSegmentSize)\n\t{\n'
fixture += scale_part + '\n\t\treturn fCongestionWindow;\n\t}\n' + class_tail

main = r"""
static void
reset_acknowledged(TCPEndpoint& endpoint)
{
	endpoint = TCPEndpoint();
	endpoint.fSendMaxSegmentSize = 1000;
	endpoint.fSendUnacknowledged = tcp_sequence(1000);
	endpoint.fSendNext = tcp_sequence(1000);
	endpoint.fSendMax = tcp_sequence(3000);
	endpoint.fInitialSendSequence = tcp_sequence(1000);
	endpoint.fRetransmitInitialCount = 0;
	endpoint.fCongestionWindow = 3000;
	endpoint.fSlowStartThreshold = 10000;
	endpoint.fFlags = FLAG_SYN_ACKNOWLEDGED;
}

int
main()
{
	// The handshake acknowledgement consumes the SYN but must not grow cwnd.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fFlags = 0;
		endpoint.fSendMax = tcp_sequence(1001);

		tcp_segment_header segment = {1001, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fCongestionWindow == 3000);
		assert((endpoint.fFlags & FLAG_SYN_ACKNOWLEDGED) != 0);
	}

	// A passive handshake completed only after SYN-ACK retransmission is
	// clamped to the one-segment initial window before data ACKs can grow it.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fFlags = 0;
		endpoint.fSendMax = tcp_sequence(1001);
		endpoint.fRetransmitInitialCount = 1;
		endpoint.fCongestionWindow = 4000;

		tcp_segment_header segment = {1001, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fCongestionWindow == 1000);
		assert((endpoint.fFlags & FLAG_SYN_ACKNOWLEDGED) != 0);
	}

	// A data acknowledgement in slow start grows by min(N, SMSS).
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		tcp_segment_header segment = {2000, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fCongestionWindow == 4000);
	}

	// Congestion avoidance uses SMSS*SMSS/cwnd for new data acknowledgements.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fCongestionWindow = 10000;
		endpoint.fSlowStartThreshold = 10000;
		tcp_segment_header segment = {2000, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fCongestionWindow == 10100);
	}

	// A partial ACK in fast recovery retransmits/deflates but does not also
	// receive a congestion-avoidance increment.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fFlags |= FLAG_RECOVERY;
		endpoint.fSendMax = tcp_sequence(10000);
		endpoint.fRecover = 9999;
		endpoint.fCongestionWindow = 8000;
		endpoint.fSlowStartThreshold = 4000;

		tcp_segment_header segment = {2000, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fSendQueuedCalls >= 1);
		assert(endpoint.fCongestionWindow == 8000);
		assert((endpoint.fFlags & FLAG_RECOVERY) != 0);
	}

	// A partial ACK larger than the artificially inflated window cannot
	// underflow it; the SMSS add-back leaves a one-segment window.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fFlags |= FLAG_RECOVERY;
		endpoint.fSendMax = tcp_sequence(10000);
		endpoint.fRecover = 9999;
		endpoint.fCongestionWindow = 2000;
		endpoint.fSlowStartThreshold = 4000;

		tcp_segment_header segment = {5000, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fCongestionWindow == 1000);
		assert((endpoint.fFlags & FLAG_RECOVERY) != 0);
	}

	// The recovery-completion ACK deflates exactly to ssthresh without
	// growing the window again on the same ACK.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fFlags |= FLAG_RECOVERY;
		endpoint.fSendMax = tcp_sequence(10000);
		endpoint.fRecover = 9999;
		endpoint.fCongestionWindow = 8000;
		endpoint.fSlowStartThreshold = 4000;
		endpoint.fDuplicateAcknowledgeCount = 8;

		tcp_segment_header segment = {10000, 0};
		endpoint._Acknowledged(segment);
		assert(endpoint.fCongestionWindow == 4000);
		assert(endpoint.fSendMaxSegments == UINT32_MAX);
		assert((endpoint.fFlags & FLAG_RECOVERY) == 0);
		assert(endpoint.fDuplicateAcknowledgeCount == 0);
	}

	// The ACK heuristic permits fast retransmit below recover when the
	// latest cumulative acknowledgement advanced by at most four segments.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fDuplicateAcknowledgeCount = 2;
		endpoint.fPreviousFlightSize = 9000;
		endpoint.fSendUnacknowledged = tcp_sequence(6000);
		endpoint.fSendMax = tcp_sequence(15000);
		endpoint.fPreviousHighestAcknowledge = tcp_sequence(5000);
		endpoint.fRecover = 14999;
		endpoint.fCongestionWindow = 12000;

		tcp_segment_header segment = {6000, 0};
		endpoint._DuplicateAcknowledge(segment);
		assert((endpoint.fFlags & FLAG_RECOVERY) != 0);
		assert(endpoint.fRecover == tcp_sequence(14999));
		assert(endpoint.fSlowStartThreshold == 4500);
		assert(endpoint.fCongestionWindow == 7500);
		assert(endpoint.fSendNext == tcp_sequence(6000));
	}

	// A large jump in the cumulative acknowledgement makes the same
	// duplicate ACKs consistent with unnecessary timeout retransmissions,
	// so the heuristic does not enter another fast retransmit.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fDuplicateAcknowledgeCount = 2;
		endpoint.fPreviousFlightSize = 9000;
		endpoint.fSendUnacknowledged = tcp_sequence(6000);
		endpoint.fSendMax = tcp_sequence(15000);
		endpoint.fSendNext = tcp_sequence(15000);
		endpoint.fPreviousHighestAcknowledge = tcp_sequence(1000);
		endpoint.fRecover = 14999;
		endpoint.fCongestionWindow = 12000;
		endpoint.fSlowStartThreshold = 11000;

		tcp_segment_header segment = {6000, 0};
		endpoint._DuplicateAcknowledge(segment);
		assert((endpoint.fFlags & FLAG_RECOVERY) == 0);
		assert(endpoint.fCongestionWindow == 12000);
		assert(endpoint.fSlowStartThreshold == 11000);
		assert(endpoint.fSendNext == tcp_sequence(15000));
		assert(endpoint.fSendQueuedCalls == 0);
	}

	// A timeout records the highest sequence transmitted so far in recover,
	// independent of how far the single timeout retransmission advanced.
	{
		TCPEndpoint endpoint;
		endpoint.fSendMax = tcp_sequence(10000);
		endpoint.fSendNext = tcp_sequence(2000);
		endpoint.fRecover = 0;
		endpoint.fFlags |= FLAG_RECOVERY;
		endpoint.TimeoutRecoverPart();
		assert(endpoint.fRecover == tcp_sequence(9999));
		assert((endpoint.fFlags & FLAG_RECOVERY) == 0);
	}

	// Acknowledging the end of a timeout retransmission ends that loss
	// episode; until then the marker survives partial acknowledgements.
	{
		TCPEndpoint endpoint;
		reset_acknowledged(endpoint);
		endpoint.fFlags |= FLAG_TIMEOUT_RETRANSMIT;
		endpoint.fTimeoutRetransmitEnd = tcp_sequence(2000);

		tcp_segment_header segment = {1500, 0};
		endpoint._Acknowledged(segment);
		assert((endpoint.fFlags & FLAG_TIMEOUT_RETRANSMIT) != 0);

		endpoint.fSendMax = tcp_sequence(3000);
		segment.acknowledge = 2000;
		endpoint._Acknowledged(segment);
		assert((endpoint.fFlags & FLAG_TIMEOUT_RETRANSMIT) == 0);
	}

	// First RTO halves ssthresh; a repeated RTO for the same loss episode
	// holds ssthresh while still reducing cwnd to one segment.
	{
		TCPEndpoint endpoint;
		endpoint.ResetRtoPart();
		endpoint.fFlags &= ~FLAG_TIMEOUT_RETRANSMIT;
		endpoint.fCongestionWindow = 9000;
		endpoint.fSlowStartThreshold = 8000;
		endpoint.RetransmitWindowPart();
		assert(endpoint.fResetSlowStartCalls == 1);
		assert(endpoint.fCongestionWindow == 1000);
		assert(endpoint.fSlowStartThreshold == 4321);

		endpoint.ResetRtoPart();
		endpoint.fFlags |= FLAG_TIMEOUT_RETRANSMIT;
		endpoint.fCongestionWindow = 9000;
		endpoint.fSlowStartThreshold = 8000;
		endpoint.fResetSlowStartCalls = 0;
		endpoint.RetransmitWindowPart();
		assert(endpoint.fResetSlowStartCalls == 0);
		assert(endpoint.fCongestionWindow == 1000);
		assert(endpoint.fSlowStartThreshold == 8000);
	}

	// Handshake loss restricts the initial congestion window to one
	// segment; without retransmission the RFC 3390-sized window remains.
	{
		TCPEndpoint endpoint;
		endpoint.fSendMaxSegmentSize = 1500;
		endpoint.fRetransmitInitialCount = 0;
		assert(endpoint.InitialWindowPart() == 4500);

		endpoint.fCongestionWindow = 0;
		endpoint.fRetransmitInitialCount = 1;
		assert(endpoint.InitialWindowPart() == 1500);
	}

	// Path-MTU reduction scales cwnd by the MSS ratio, but never increases a
	// window already below one new segment.
	{
		TCPEndpoint endpoint;
		endpoint.fSendMaxSegmentSize = 1500;
		endpoint.fCongestionWindow = 9000;
		assert(endpoint.ScaleCongestionWindow(500) == 3000);

		endpoint.fSendMaxSegmentSize = 1500;
		endpoint.fCongestionWindow = 400;
		assert(endpoint.ScaleCongestionWindow(500) == 400);
	}

	// Idle restart: exactly one RTO is not enough, exceeding it reduces cwnd
	// to IW, and an already smaller window is unchanged.
	{
		TCPEndpoint endpoint;
		endpoint.fSendMaxSegmentSize = 1000;
		endpoint.fCongestionWindow = 10000;
		endpoint.fLastDataSendTime = 100;
		endpoint.fRetransmitTimeout = 1000000;

		testNow = 1100;
		endpoint._ReduceCongestionWindowAfterIdle();
		assert(endpoint.fCongestionWindow == 10000);

		testNow = 1101;
		endpoint._ReduceCongestionWindowAfterIdle();
		assert(endpoint.fCongestionWindow == 4000);

		endpoint.fCongestionWindow = 2000;
		endpoint._ReduceCongestionWindowAfterIdle();
		assert(endpoint.fCongestionWindow == 2000);
	}

	printf("all RFC 5681 congestion-control checks passed\n");
	return 0;
}
"""

program = fixture + main

with tempfile.TemporaryDirectory() as directory:
    test = Path(directory) / 'test.cpp'
    test.write_text(program)
    binary = Path(directory) / 'test'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
        '-Werror', '-fsanitize=address,undefined', '-o', str(binary),
        str(test)], check=True)
    subprocess.run([str(binary)], check=True)
