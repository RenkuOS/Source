/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Sample program for DwarfVersionTest, first of two source files. The Jamfile
 * builds it four times: with DWARF 4 and DWARF 5, without and with
 * optimization.
 *
 * With an argument the program crashes in DwarfSample::walk(), so that it
 * can be looked at in the Debugger: the function is in the second compilation
 * unit, and with optimization its parameters and variables are described by
 * location lists.
 */


#include "DwarfSample.h"


int dwarf_sample_counter;
int* volatile dwarf_sample_stop;

#ifdef __SIZEOF_INT128__
// a 128 bit constant: its value needs DW_FORM_data16 in DWARF 5
static const unsigned __int128 kSampleWideConstant
	= ((unsigned __int128)0x0123456789abcdefULL << 64) | 0xfedcba9876543210ULL;
#endif


void
dwarf_sample_function(int value)
{
	dwarf_sample_counter += value;
}


int
main(int argc, char** argv)
{
	SamplePoint points[4];
	for (int i = 0; i < 4; i++) {
		points[i].x = DwarfSample::scale(i + 1, argc);
		points[i].y = DwarfSample::larger(points[i].x, 3);
	}

	DwarfSample::Accumulator accumulator(argc);
	for (int i = 0; i < 4; i++) {
		int sum = points[i].x + points[i].y;
		accumulator.Add(DwarfSample::larger<long>(sum, i));
	}

#ifdef __SIZEOF_INT128__
	accumulator.Add((int)(kSampleWideConstant >> 124));
#endif

	dwarf_sample_function(accumulator.Total());

	// With one argument the points are 0x57, 0x59, 0x5b and 0x5d, and walk()
	// stops at the second one.
	int limit = argc > 1 ? 0x59 : -1;
	return DwarfSample::walk(points, 4, limit) == 0 ? 1 : 0;
}
