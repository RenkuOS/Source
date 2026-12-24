/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #18762: the Debugger ignored all debug information of programs
 * compiled with DWARF 5 (the default of newer compilers), so it showed no
 * source, no execution line and no variables for them.
 *
 * The test loads the debug information of the given programs (built with
 * -gdwarf-4 and -gdwarf-5, see the Jamfile) and checks that each of them
 * has compilation units, and that a function of the sample program is found.
 * It then does the same with copies of a DWARF 5 program whose line number
 * table has a directory count of 2^64 - 1 and no data for it: loading has to
 * come to an end, without the line number table.
 *
 * The address size is given as 8, and the copies are made from ELF64 files:
 * the test only works for 64-bit programs.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <File.h>
#include <os/kernel/elf.h>
#include <String.h>

#include "CompilationUnit.h"
#include "DebugInfoEntries.h"
#include "Dwarf.h"
#include "DwarfFile.h"


static bool
check_file(const char* path)
{
	DwarfFile* file = new DwarfFile;
	BReference<DwarfFile> fileReference(file, true);

	BString requiredExternalFile;
	status_t error = file->StartLoading(path, requiredExternalFile);
	// address size 8: 64-bit programs only
	if (error == B_OK)
		error = file->Load(8, false, BString());
	if (error == B_OK)
		error = file->FinishLoading(8, false);
	if (error != B_OK) {
		printf("FAIL: %s: loading the debug information: %s\n", path,
			strerror(error));
		return false;
	}

	int32 unitCount = file->CountCompilationUnits();
	bool foundFunction = false;
	for (int32 i = 0; i < unitCount; i++) {
		CompilationUnit* unit = file->CompilationUnitAt(i);
		DIECompileUnitBase* unitEntry = unit->UnitEntry();
		if (unitEntry == NULL)
			continue;
		const DebugInfoEntryList& children = unitEntry->OtherChildren();
		for (DebugInfoEntryList::ConstIterator it = children.GetIterator();
				DebugInfoEntry* entry = it.Next();) {
			if (entry->Tag() == DW_TAG_subprogram && entry->Name() != NULL
				&& strcmp(entry->Name(), "dwarf_sample_function") == 0) {
				foundFunction = true;
			}
		}
	}

	printf("%s: %" B_PRId32 " compilation unit(s), function %s\n", path,
		unitCount, foundFunction ? "found" : "not found");
	if (unitCount == 0 || !foundFunction) {
		printf("FAIL: %s: no usable debug information\n", path);
		return false;
	}
	return true;
}


/*!	Writes a copy of the program in which the first line number table, if it
	has version 5, has a directory count of 2^64 - 1 followed by zeros only,
	and with \a noFormat a directory format count of 0.
	Returns 1 when the copy was written, 0 when there is no such table, and
	-1 on error.
*/
static int
damage_line_table(const char* path, const char* copyPath, bool noFormat)
{
	BFile file(path, B_READ_ONLY);
	off_t size = 0;
	if (file.GetSize(&size) != B_OK || size < (off_t)sizeof(Elf64_Ehdr))
		return -1;
	uint8* data = (uint8*)malloc(size);
	if (data == NULL || file.ReadAt(0, data, size) != size)
		return -1;

	int result = 0;
	Elf64_Ehdr* header = (Elf64_Ehdr*)data;
	Elf64_Shdr* sections = (Elf64_Shdr*)(data + header->e_shoff);
	if (header->e_ident[EI_CLASS] != ELFCLASS64
		|| header->e_shstrndx >= header->e_shnum
		|| header->e_shoff + header->e_shnum * sizeof(Elf64_Shdr)
			> (uint64)size) {
		free(data);
		return -1;
	}
	const char* names = (char*)data + sections[header->e_shstrndx].sh_offset;
	for (int i = 0; i < header->e_shnum; i++) {
		if (strcmp(names + sections[i].sh_name, ".debug_line") != 0)
			continue;

		// 32-bit DWARF: the version is at offset 4, opcode_base at 17,
		// followed by opcode_base - 1 lengths and the directory format count
		uint8* table = data + sections[i].sh_offset;
		size_t tableSize = sections[i].sh_size;
		if (tableSize < 18 || table[4] != 5 || table[5] != 0)
			break;
		size_t formatCount = 18 + table[17] - 1;
		size_t dirCount = formatCount + 1;
		if (formatCount >= tableSize)
			break;
		if (noFormat)
			table[formatCount] = 0;
		else
			dirCount += 2 * table[formatCount];
		if (dirCount + 10 > tableSize)
			break;
		memset(table + dirCount, 0xff, 9);
		table[dirCount + 9] = 1;
		memset(table + dirCount + 10, 0, tableSize - dirCount - 10);

		BFile copy(copyPath, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		result = copy.Write(data, size) == size ? 1 : -1;
		break;
	}

	free(data);
	return result;
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <program built with -g> ...\n", argv[0]);
		return 2;
	}

	bool ok = true;
	int damaged = 0;
	for (int i = 1; i < argc; i++) {
		ok &= check_file(argv[i]);

		const char* copyPath = "/tmp/DwarfVersionTest.damaged";
		for (int noFormat = 0; noFormat < 2; noFormat++) {
			int result = damage_line_table(argv[i], copyPath, noFormat != 0);
			if (result > 0) {
				printf("directory count without data%s:\n",
					noFormat != 0 ? " and without format" : "");
				ok &= check_file(copyPath);
				damaged++;
			} else if (result < 0) {
				printf("FAIL: %s: could not make the damaged copy\n", argv[i]);
				ok = false;
			}
		}
		remove(copyPath);
	}
	if (damaged == 0) {
		printf("FAIL: no program with a DWARF 5 line number table\n");
		ok = false;
	}

	if (!ok)
		return 1;
	printf("PASS\n");
	return 0;
}
