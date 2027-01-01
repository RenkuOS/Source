/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Looks up symbols of this program in its own file, as the Debugger does for
	the images of a core file that doesn't contain symbols.
	The symbol table section names its string section by index. ElfFile's list
	of sections was in another order than the file's, so it found the wrong
	section, and CreateSymbolLookup() failed for files like this one.

	Run without arguments. Exit status 0, if all tests passed.
*/


#include <stdio.h>
#include <string.h>

#include <AutoDeleter.h>
#include <image.h>

#include "ElfFile.h"
#include "ElfSymbolLookup.h"
#include "SymbolInfo.h"


static int sFailures;


static void
check(bool condition, const char* what)
{
	printf("  %s: %s\n", what, condition ? "ok" : "FAILED");
	if (!condition)
		sFailures++;
}


// Two functions, so that the test doesn't need to know where the program has
// been loaded.

extern "C" __attribute__((noinline)) int
elf_file_test_first(int value)
{
	return value * 3 + 1;
}


extern "C" __attribute__((noinline)) int
elf_file_test_second(int value)
{
	return elf_file_test_first(value) / 2;
}


int
main(int argc, char** argv)
{
	ElfFile file;
	status_t error = file.Init(argv[0]);
	check(error == B_OK, "load the file");
	if (error != B_OK)
		return 1;

	ElfSection* names = file.FindSection(".shstrtab");
	check(names != NULL && names->Type() == SHT_STRTAB,
		"find the section with the names of the sections");

	ElfSection* symbols = file.FindSection(SHT_SYMTAB);
	ElfSection* strings = symbols != NULL
		? file.SectionAt(symbols->LinkIndex()) : NULL;
	check(strings != NULL && strcmp(strings->Name(), ".strtab") == 0,
		"the symbol table is linked to its strings");

	ElfSymbolLookup* lookup = NULL;
	error = file.CreateSymbolLookup(0, lookup);
	check(error == B_OK, "create the symbol lookup");
	if (error != B_OK) {
		printf("%d check%s FAILED.\n", sFailures, sFailures == 1 ? "" : "s");
		return 1;
	}
	ObjectDeleter<ElfSymbolLookup> lookupDeleter(lookup);

	SymbolInfo first;
	SymbolInfo second;
	check(lookup->GetSymbolInfo("elf_file_test_first", B_SYMBOL_TYPE_TEXT,
			first) == B_OK
		&& lookup->GetSymbolInfo("elf_file_test_second", B_SYMBOL_TYPE_TEXT,
			second) == B_OK, "find two functions by name");
	check(second.Address() - first.Address()
			== (target_addr_t)&elf_file_test_second
				- (target_addr_t)&elf_file_test_first,
		"they are where they should be");

	SymbolInfo info;
	check(lookup->GetSymbolInfo("elf_file_test_none", B_SYMBOL_TYPE_TEXT, info)
		!= B_OK, "don't find one that doesn't exist");

	if (sFailures > 0) {
		printf("%d check%s FAILED.\n", sFailures, sFailures == 1 ? "" : "s");
		return 1;
	}

	printf("All tests passed.\n");
	return 0;
}
