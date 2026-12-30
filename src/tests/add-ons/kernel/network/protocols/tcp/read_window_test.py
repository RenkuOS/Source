#!/usr/bin/env python3
# Copyright 2026, Alan Shearer, sakison@gmail.com.
# SPDX-License-Identifier: MIT
"""Run the window check of TCPEndpoint::ReadData() from TCPEndpoint.cpp.
After a read, an acknowledgement goes out when less than half the receive
queue is left of the advertised window. When the peer has sent up to or
past the advertised edge (data accepted beyond it, a window rounded down
to the window shift, or the FIN's sequence number), no window is left:
the remaining size must be 0, not a wrapped-around number close to 2^32,
which would suppress the acknowledgement."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'TCPEndpoint.cpp').read_text()
read_data = source.index('\nTCPEndpoint::ReadData(')
start = source.index('\t\tuint32 windowSizeRemaining', read_data)
end = source.index('\t\tif (windowSizeRemaining <=', start)
check = source[start:end]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t uint32;
typedef int32_t int32;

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
operator<(tcp_sequence a, tcp_sequence b)
{
	return (int32)(a.Number() - b.Number()) < 0;
}

inline tcp_sequence
operator+(tcp_sequence a, tcp_sequence b)
{
	return a.Number() + b.Number();
}

inline tcp_sequence
operator-(tcp_sequence a, tcp_sequence b)
{
	return a.Number() - b.Number();
}

static uint32
window_size_remaining(tcp_sequence fReceiveNext,
	tcp_sequence fReceiveMaxAdvertised)
{
'''

main = r'''
	return windowSizeRemaining;
}

int
main()
{
	// Part of the advertised window is left.
	assert(window_size_remaining(1000, 5000) == 4000);

	// All of it has been received.
	assert(window_size_remaining(5000, 5000) == 0);

	// The FIN took one sequence number past the edge.
	assert(window_size_remaining(5001, 5000) == 0);

	// The peer sent past the edge: still no window, not 2^32 - 100.
	assert(window_size_remaining(5100, 5000) == 0);

	// The same across the sequence number wrap.
	assert(window_size_remaining(0xfffffff0, 0x10) == 0x20);
	assert(window_size_remaining(0x20, 0xfffffff0) == 0);

	printf("all ReadData() window checks passed\n");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    test = Path(directory) / 'test.cpp'
    test.write_text(fixture + check + main)
    binary = Path(directory) / 'test'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
        '-Werror', '-fsanitize=address,undefined', '-o', str(binary),
        str(test)], check=True)
    subprocess.run([str(binary)], check=True)
