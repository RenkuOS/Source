/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef DWARF_SAMPLE_H
#define DWARF_SAMPLE_H


struct SamplePoint {
	int	x;
	int	y;
};


namespace DwarfSample {


class Accumulator {
public:
								Accumulator(int start);

			void				Add(int value);
			int					Total() const	{ return fTotal; }

private:
			int					fTotal;
			int					fCount;
};


int scale(int value, int factor);
int walk(const SamplePoint* points, int count, int limit);


// instantiated in both source files: the compilers put it into a section of
// its own, which gives the units more than one address range
template<typename Type>
Type
larger(Type a, Type b)
{
	return a < b ? b : a;
}


}	// namespace DwarfSample


extern int dwarf_sample_counter;

// NULL; walk() writes to it to stop the program
extern int* volatile dwarf_sample_stop;

void dwarf_sample_function(int value);


#endif	// DWARF_SAMPLE_H
