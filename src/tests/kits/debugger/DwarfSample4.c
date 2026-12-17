/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Sample program for DwarfVersionTest, built with DWARF 4 (see DwarfSample5.c).
 */


int dwarf_sample_counter;


void
dwarf_sample_function(int value)
{
	dwarf_sample_counter += value;
}


int
main()
{
	dwarf_sample_function(1);
	return 0;
}
