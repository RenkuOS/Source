#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run process_options() from tcp.cpp: a received TCP window-scale
value greater than 14 must be clamped to 14 as required by RFC 7323."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[7])
source = (root / 'src/add-ons/kernel/network/protocols/tcp/tcp.cpp').read_text()
start = source.index('static void\nprocess_options(')
function = source[start:source.index('\n}\n', start) + 3]

fixture = r'''
#include <arpa/inet.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

typedef int32_t status_t;
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef int32_t int32;

#define B_OK 0
#define _PACKED __attribute__((packed))
#define min_c(a,b) ((a)>(b)?(b):(a))

static void dprintf(const char*, ...) {}

struct tcp_header {
	uint32	data[5];
};

static const int kMaxOptionSize = 60 - sizeof(tcp_header);

struct net_buffer {
	uint8	data[60];
};

struct net_buffer_module_info {
	status_t (*direct_access)(net_buffer*, uint32, size_t, void**);
	status_t (*read)(net_buffer*, uint32, void*, size_t);
};

static status_t direct_access(net_buffer* buffer, uint32 offset, size_t size,
	void** data)
{
	(void)size;
	*data = buffer->data + offset;
	return B_OK;
}

static status_t read_buffer(net_buffer* buffer, uint32 offset, void* data,
	size_t size)
{
	memcpy(data, buffer->data + offset, size);
	return B_OK;
}

static net_buffer_module_info bufferModule = { direct_access, read_buffer };
static net_buffer_module_info* gBufferModule = &bufferModule;

struct tcp_sack {
	uint32 left_edge;
	uint32 right_edge;
} _PACKED;

struct tcp_option {
	uint8	kind;
	uint8	length;
	union {
		uint8		window_shift;
		uint16		max_segment_size;
		struct {
			uint32	value;
			uint32	reply;
		}			timestamp;
		tcp_sack	sack[0];
	};
} _PACKED;

enum tcp_option_kind {
	TCP_OPTION_END				= 0,
	TCP_OPTION_NOP				= 1,
	TCP_OPTION_MAX_SEGMENT_SIZE	= 2,
	TCP_OPTION_WINDOW_SHIFT		= 3,
	TCP_OPTION_SACK_PERMITTED	= 4,
	TCP_OPTION_SACK				= 5,
	TCP_OPTION_TIMESTAMP		= 8,
};

#define TCP_MAX_WINDOW_SHIFT	14

enum {
	TCP_HAS_WINDOW_SCALE	= 1 << 0,
	TCP_HAS_TIMESTAMPS		= 1 << 1,
	TCP_SACK_PERMITTED		= 1 << 2,
	TCP_HAS_SACK			= 1 << 3,
};

#define MAX_SACK_BLKS 4

struct tcp_segment_header {
	tcp_segment_header(uint8 _flags)
		:
		window_shift(0),
		options(0)
	{}

	uint32	sequence;
	uint32	acknowledge;
	uint16	advertised_window;
	uint16	urgent_offset;
	uint8	flags;
	uint8	window_shift;
	uint16	max_segment_size;
	uint32	timestamp_value;
	uint32	timestamp_reply;
	tcp_sack	sacks[MAX_SACK_BLKS];
	int			sackCount;
	uint32	options;
};
'''

main = r'''
static void
check_shift(uint8 received, uint8 expected)
{
	net_buffer buffer = {};
	tcp_segment_header segment(0);
	uint8* options = buffer.data + sizeof(tcp_header);
	options[0] = TCP_OPTION_WINDOW_SHIFT;
	options[1] = 3;
	options[2] = received;
	options[3] = TCP_OPTION_END;

	process_options(segment, &buffer, 4);
	assert((segment.options & TCP_HAS_WINDOW_SCALE) != 0);
	assert(segment.window_shift == expected);
}

int
main()
{
	check_shift(7, 7);
	check_shift(14, 14);
	check_shift(15, 14);
	check_shift(255, 14);

	printf("all process_options window-scale checks passed\n");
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
