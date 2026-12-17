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
 */


#include <stdio.h>
#include <string.h>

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


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <program built with -g> ...\n", argv[0]);
		return 2;
	}

	bool ok = true;
	for (int i = 1; i < argc; i++)
		ok &= check_file(argv[i]);

	if (!ok)
		return 1;
	printf("PASS\n");
	return 0;
}
