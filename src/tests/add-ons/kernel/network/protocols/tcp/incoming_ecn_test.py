#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the incoming-connection ECN negotiation from TCPEndpoint::_Spawn()
in TCPEndpoint.cpp: with the ecn setting on, a SYN carrying ECE|CWR
negotiates ECN; with the setting off the same SYN does not, so a server
behind an ECN-breaking network opts out in both directions; and the
negotiation bits are cleared from the segment either way."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/'
        'TCPEndpoint.cpp').read_text()

# the exact negotiation block, from the setting check through the clearing
start = source.index('\tif ((fFlags & FLAG_ECN_ENABLED) != 0\n'
        '\t\t&& (segment.flags & (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO')
end = source.index('// these bits negotiate ECN on a SYN', start)
block = source[start:end]
# capture the comment and the clearing lines too (they precede it)
clear_end = source.index('\n', end) + 1
comment_and_clear = source[end:clear_end]
block = block + comment_and_clear

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;

#define TCP_FLAG_CONGESTION_NOTIFICATION_ECHO 0x40
#define TCP_FLAG_CONGESTION_WINDOW_REDUCED 0x80

// the real values from the branch: ECN flags moved up to avoid the
// collision with main's FLAG_RTO_RECOVERY (0x10000) / FLAG_NO_READER
#define FLAG_ECN_ENABLED 0x80000
#define FLAG_ECN_NEGOTIATED 0x100000

struct tcp_segment_header {
	uint8 flags;
	uint32 _pad;
};

static uint32 fFlags;
static tcp_segment_header segment;

static void
negotiate()
{
'''

runner = r'''
}

int
main()
{
	// case 1: setting on, peer requests ECN -> negotiated
	fFlags = FLAG_ECN_ENABLED;
	segment.flags = TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED;
	negotiate();
	assert((fFlags & FLAG_ECN_NEGOTIATED) != 0);
	assert((segment.flags & (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED)) == 0);

	// case 2: setting OFF, peer requests ECN -> NOT negotiated.
	// this is the case the review asked about: ecn=false must apply
	// to incoming connections, or a server behind an ECN-breaking
	// network cannot opt out of what its peers request
	fFlags = 0;
	segment.flags = TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED;
	negotiate();
	assert((fFlags & FLAG_ECN_NEGOTIATED) == 0);
	assert((segment.flags & (TCP_FLAG_CONGESTION_NOTIFICATION_ECHO
		| TCP_FLAG_CONGESTION_WINDOW_REDUCED)) == 0);

	// case 3: setting on, peer does not request ECN -> not negotiated
	fFlags = FLAG_ECN_ENABLED;
	segment.flags = 0;
	negotiate();
	assert((fFlags & FLAG_ECN_NEGOTIATED) == 0);

	// case 4: setting on, only ECE without CWR -> not negotiated
	// (RFC 3168 6.1.1 requires both bits in the SYN)
	fFlags = FLAG_ECN_ENABLED;
	segment.flags = TCP_FLAG_CONGESTION_NOTIFICATION_ECHO;
	negotiate();
	assert((fFlags & FLAG_ECN_NEGOTIATED) == 0);

	puts("INCOMING-ECN-TESTS-OK");
	return 0;
}
'''

body = fixture + block + runner
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 'test.cpp'
    src.write_text(body)
    binary = Path(tmp) / 'test'
    compile_result = subprocess.run(
        [os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Werror',
            '-fsanitize=address,undefined', '-o', str(binary), str(src)],
        capture_output=True, text=True)
    if compile_result.returncode != 0:
        print('COMPILE FAILED')
        print(compile_result.stderr[:3000])
        raise SystemExit(1)
    run_result = subprocess.run([str(binary)], capture_output=True, text=True)
    print(run_result.stdout.strip() or run_result.stderr.strip())
    if run_result.returncode != 0:
        raise SystemExit(1)
