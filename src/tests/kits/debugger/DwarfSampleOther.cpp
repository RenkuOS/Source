/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Sample program for DwarfVersionTest, second source file (see
 * DwarfSampleMain.cpp). Being the second compilation unit, its names and
 * addresses are not at the start of the string offset and address tables
 * when those are used. The sample needs no headers but its own, so that it
 * can be built by any compiler at hand.
 */


#include "DwarfSample.h"


namespace DwarfSample {


Accumulator::Accumulator(int start)
	:
	fTotal(start),
	fCount(0)
{
}


void
Accumulator::Add(int value)
{
	fTotal += value;
	fCount++;
}


int
scale(int value, int factor)
{
	int result = value * factor;
	if (result > 1000)
		result = larger(result / 2, 1000);
	return result + 0x55;
}


int
walk(const SamplePoint* points, int count, int limit)
{
	int visited = 0;
	long total = 0;
	for (int i = 0; i < count; i++) {
		const SamplePoint* point = &points[i];
		int weight = larger(point->x, point->y);
		total += weight;
		visited++;
		if (weight == limit)
			*dwarf_sample_stop = weight;
		dwarf_sample_function(point->x);
	}

	return (int)total + visited;
}


}	// namespace DwarfSample
