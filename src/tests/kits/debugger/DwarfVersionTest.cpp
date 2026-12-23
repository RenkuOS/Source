/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #18762: the Debugger ignored all debug information of programs
 * compiled with DWARF 5 (the default of newer compilers), so it showed no
 * source, no execution line and no variables for them.
 *
 * The test loads the debug information of programs and describes what it
 * finds: the compilation units with their names and address ranges, the
 * functions, blocks and inlined functions with their addresses, and for
 * every parameter and variable the addresses at which it has a location.
 *
 *	DebuggerDwarfVersionTest <DWARF 4 program> <DWARF 5 program> ...
 *		Each pair is the same sources built by the same compiler with the
 *		same options but for the DWARF version (see the Jamfile). The
 *		generated code is the same then, so both descriptions have to be
 *		equal, and the one of the DWARF 4 program comes from code that has
 *		been in use for long. The entries of the location lists are not
 *		compared, as compilers describe more with DWARF 5 (GCC 13 adds the
 *		value a parameter had at the function's entry); each list has to
 *		have an entry for some address of its function.
 *		Then a copy of each program is made unreadable (an attribute form
 *		that doesn't exist, in an abbreviation used after the first
 *		entries of the first unit). A DWARF 5 unit that can't be read
 *		must leave the file loaded without compilation units, as before
 *		DWARF 5 units were accepted, so that the Debugger can still use
 *		the symbols; for a DWARF 4 file loading fails as it always did.
 *		Neither may crash.
 *	DebuggerDwarfVersionTest --dump <program>
 *		Prints the description with the entries of the location lists and
 *		the offset of each entry in its unit, to be compared with other
 *		tools' view of the file.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <File.h>
#include <ObjectList.h>
#include <String.h>

// _GetLocationExpression() is what finds the entry of a location list
#define private public
#include "DwarfFile.h"
#undef private

#include "CompilationUnit.h"
#include "DebugInfoEntries.h"
#include "Dwarf.h"
#include "DwarfUtils.h"
#include "ElfFile.h"
#include "TargetAddressRangeList.h"


struct Line {
	BString	text;		// what has to be equal for both DWARF versions
	BString	detail;		// the entries of a location list
	off_t	offset;		// of the entry in its unit

	Line(const BString& text, const BString& detail, off_t offset)
		:
		text(text),
		detail(detail),
		offset(offset)
	{
	}
};

typedef BObjectList<Line, true> LineList;


static const char*
leaf_name(const char* path)
{
	if (path == NULL)
		return "(null)";
	const char* slash = strrchr(path, '/');
	return slash != NULL ? slash + 1 : path;
}


static bool
add_line(LineList& lines, const BString& text, const BString& detail,
	off_t offset)
{
	return lines.AddItem(new Line(text, detail, offset));
}


/*!	Appends the addresses of an entry: its range list, if it has one, its
	low and high PC otherwise. Returns the ranges, if there are any (the
	caller owns the reference).
*/
static TargetAddressRangeList*
append_addresses(DwarfFile* file, CompilationUnit* unit, target_addr_t lowPC,
	target_addr_t highPC, off_t rangesOffset, BString& line)
{
	TargetAddressRangeList* ranges = NULL;
	if (rangesOffset >= 0) {
		ranges = file->ResolveRangeList(unit, rangesOffset);
		if (ranges == NULL) {
			line << " ranges: UNRESOLVED";
			return NULL;
		}
	} else if (highPC > lowPC) {
		ranges = new TargetAddressRangeList(
			TargetAddressRange(lowPC, highPC - lowPC));
	} else
		return NULL;

	line << (rangesOffset >= 0 ? " ranges:" : " pc:");
	for (int32 i = 0; i < ranges->CountRanges(); i++) {
		TargetAddressRange range = ranges->RangeAt(i);
		BString buffer;
		buffer.SetToFormat(" [%#" B_PRIx64 ", %#" B_PRIx64 ")", range.Start(),
			range.End());
		line << buffer;
	}
	return ranges;
}


/*!	Appends where a parameter or variable has a location: "expression", or
	for a location list the runs of addresses of the function with an entry,
	with the length of the entry's expression.
*/
static void
append_location(DwarfFile* file, CompilationUnit* unit,
	LocationDescription* location, TargetAddressRangeList* functionRanges,
	BString& line, BString& detail, int32& _listCount,
	int32& _unresolvedCount)
{
	if (location == NULL || !location->IsValid()) {
		line << " no location";
		return;
	}
	if (location->IsExpression()) {
		line << " expression";
		return;
	}
	if (!location->IsLocationList()) {
		line << " unknown location";
		return;
	}

	line << " list:";
	_listCount++;

	bool foundAny = false;
	for (int32 i = 0; i < functionRanges->CountRanges(); i++) {
		TargetAddressRange range = functionRanges->RangeAt(i);
		target_addr_t runStart = 0;
		off_t runLength = -1;
		for (target_addr_t address = range.Start(); address <= range.End();
				address++) {
			const void* expression;
			off_t length = -1;
			if (address == range.End()
				|| file->_GetLocationExpression(unit, location, address,
					expression, length) != B_OK) {
				length = -1;
			}

			if (length == runLength)
				continue;
			if (runLength >= 0) {
				BString buffer;
				buffer.SetToFormat(" [%#" B_PRIx64 ", %#" B_PRIx64 "):%"
					B_PRIdOFF, runStart, address, runLength);
				detail << buffer;
				foundAny = true;
			}
			runStart = address;
			runLength = length;
		}
	}

	if (!foundAny) {
		detail << " NOT FOUND";
		_unresolvedCount++;
	}
}


static TargetAddressRangeList*
function_ranges(DwarfFile* file, CompilationUnit* unit, DebugInfoEntry* entry)
{
	// the function the entry belongs to
	while (entry != NULL && entry->Tag() != DW_TAG_subprogram)
		entry = entry->Parent();
	DIESubprogram* function = dynamic_cast<DIESubprogram*>(entry);
	if (function == NULL)
		return NULL;

	BString ignored;
	return append_addresses(file, unit, function->LowPC(), function->HighPC(),
		function->AddressRangesOffset(), ignored);
}


struct Description {
	LineList	lines;
	int32		unitCount;
	int32		functionCount;
	int32		rangeListCount;
	int32		locationListCount;
	int32		unresolvedCount;
	bool		sampleFunctionFound;

	Description()
		:
		lines(100),
		unitCount(0),
		functionCount(0),
		rangeListCount(0),
		locationListCount(0),
		unresolvedCount(0),
		sampleFunctionFound(false)
	{
	}
};


static bool
describe_file(const char* path, Description& description)
{
	DwarfFile* file = new DwarfFile;
	BReference<DwarfFile> fileReference(file, true);

	BString requiredExternalFile;
	status_t error = file->StartLoading(path, requiredExternalFile);
	if (error == B_OK)
		error = file->Load(sizeof(void*), false, BString());
	if (error == B_OK)
		error = file->FinishLoading(sizeof(void*), false);
	if (error != B_OK) {
		printf("FAIL: %s: loading the debug information: %s\n", path,
			strerror(error));
		return false;
	}

	LineList& lines = description.lines;
	description.unitCount = file->CountCompilationUnits();
	for (int32 i = 0; i < description.unitCount; i++) {
		CompilationUnit* unit = file->CompilationUnitAt(i);
		DIECompileUnitBase* unitEntry = unit->UnitEntry();
		if (unitEntry == NULL) {
			printf("FAIL: %s: unit %" B_PRId32 " has no entry\n", path, i);
			return false;
		}

		BString line;
		line.SetToFormat("unit %" B_PRId32 ": %s", i,
			leaf_name(unitEntry->Name()));
		BReference<TargetAddressRangeList> unitRanges(
			append_addresses(file, unit, unitEntry->LowPC(),
				unitEntry->HighPC(), unitEntry->AddressRangesOffset(), line),
			true);
		if (unitEntry->AddressRangesOffset() >= 0) {
			description.rangeListCount++;
			if (unitRanges.Get() == NULL)
				description.unresolvedCount++;
		}
		add_line(lines, line, BString(), unit->HeaderOffset());

		// all entries of the unit, in the order of the file
		int entryCount = unit->CountEntries();
		for (int k = 0; k < entryCount; k++) {
			DebugInfoEntry* entry;
			off_t offset;
			unit->GetEntryAt(k, entry, offset);

			target_addr_t lowPC = 0;
			target_addr_t highPC = 0;
			off_t rangesOffset = -1;
			const char* kind = NULL;
			bool isVariable = false;

			switch (entry->Tag()) {
				case DW_TAG_subprogram:
				{
					DIESubprogram* function
						= dynamic_cast<DIESubprogram*>(entry);
					lowPC = function->LowPC();
					highPC = function->HighPC();
					rangesOffset = function->AddressRangesOffset();
					kind = "function";
					break;
				}
				case DW_TAG_lexical_block:
				{
					DIELexicalBlock* block
						= dynamic_cast<DIELexicalBlock*>(entry);
					lowPC = block->LowPC();
					highPC = block->HighPC();
					rangesOffset = block->AddressRangesOffset();
					kind = "block";
					break;
				}
				case DW_TAG_formal_parameter:
					kind = "parameter";
					isVariable = true;
					break;
				case DW_TAG_variable:
					kind = "variable";
					isVariable = true;
					break;
				default:
					continue;
			}

			BString name;
			DwarfUtils::GetFullDIEName(entry, name);
			line.SetToFormat("  %s %s", kind, name.String());
			BString detail;

			if (isVariable) {
				// only the ones in a function with code
				BReference<TargetAddressRangeList> functionRanges(
					function_ranges(file, unit, entry), true);
				if (functionRanges.Get() == NULL)
					continue;
				append_location(file, unit, entry->GetLocationDescription(),
					functionRanges.Get(), line, detail,
					description.locationListCount,
					description.unresolvedCount);
			} else {
				BReference<TargetAddressRangeList> ranges(
					append_addresses(file, unit, lowPC, highPC, rangesOffset,
						line), true);
				if (rangesOffset >= 0) {
					description.rangeListCount++;
					if (ranges.Get() == NULL)
						description.unresolvedCount++;
				}
				if (ranges.Get() == NULL) {
					// a declaration or an abstract instance
					continue;
				}
				if (entry->Tag() == DW_TAG_subprogram) {
					description.functionCount++;
					if (name.StartsWith("dwarf_sample_function("))
						description.sampleFunctionFound = true;
				}
			}
			add_line(lines, line, detail, offset);
		}
	}

	return true;
}


static void
print_summary(const char* path, const Description& description)
{
	printf("%s: %" B_PRId32 " compilation unit(s), %" B_PRId32
		" function(s) with code, %" B_PRId32 " range list(s), %" B_PRId32
		" location list(s), %" B_PRId32 " of the lists not resolved\n", path,
		description.unitCount, description.functionCount,
		description.rangeListCount, description.locationListCount,
		description.unresolvedCount);
}


static bool
check_description(const char* path, const Description& description)
{
	print_summary(path, description);

	bool ok = true;
	if (description.unitCount < 2) {
		printf("FAIL: %s: fewer than the two compilation units of the "
			"sample\n", path);
		ok = false;
	}
	if (!description.sampleFunctionFound) {
		printf("FAIL: %s: dwarf_sample_function() not found\n", path);
		ok = false;
	}
	if (description.unresolvedCount != 0) {
		printf("FAIL: %s: range or location lists that don't resolve\n",
			path);
		ok = false;
	}
	return ok;
}


static bool
compare_files(const char* path4, const char* path5)
{
	Description description4;
	Description description5;
	if (!describe_file(path4, description4)
		|| !describe_file(path5, description5)) {
		return false;
	}

	bool ok = check_description(path4, description4);
	ok &= check_description(path5, description5);

	int32 count4 = description4.lines.CountItems();
	int32 count5 = description5.lines.CountItems();
	int32 differences = 0;
	for (int32 i = 0; i < count4 || i < count5; i++) {
		const char* line4 = i < count4
			? description4.lines.ItemAt(i)->text.String() : "(nothing)";
		const char* line5 = i < count5
			? description5.lines.ItemAt(i)->text.String() : "(nothing)";
		if (strcmp(line4, line5) == 0)
			continue;
		if (differences++ < 10) {
			printf("FAIL: line %" B_PRId32 " differs:\n  DWARF 4: %s\n"
				"  DWARF 5: %s\n", i + 1, line4, line5);
		}
	}

	if (differences != 0) {
		printf("FAIL: %s and %s: %" B_PRId32 " of %" B_PRId32
			" lines differ\n", path4, path5, differences,
			count4 > count5 ? count4 : count5);
		return false;
	}

	if (ok) {
		printf("ok: %s and %s: %" B_PRId32 " equal lines\n", path4, path5,
			count4);
	}
	return ok;
}


static uint64
read_uleb128(const uint8*& data, const uint8* end)
{
	uint64 result = 0;
	int shift = 0;
	while (data < end) {
		uint8 byte = *data++;
		if (shift < 64)
			result |= uint64(byte & 0x7f) << shift;
		shift += 7;
		if ((byte & 0x80) == 0)
			break;
	}
	return result;
}


/*!	In the first abbreviation table of .debug_abbrev replaces the form of the
	first attribute of the DW_TAG_base_type abbreviations by one that doesn't
	exist. Base types are children of the unit entry, so reading the first
	unit fails after some of its entries have been read.
*/
static bool
break_abbreviations(const char* path, uint8* file, size_t size)
{
	// where the section is in the file
	uint64 sectionOffset;
	uint64 sectionSize;
	{
		ElfFile elfFile;
		if (elfFile.Init(path) != B_OK)
			return false;
		ElfSection* section = elfFile.FindSection(".debug_abbrev");
		if (section == NULL)
			return false;
		sectionOffset = section->Offset();
		sectionSize = section->Size();
	}
	if (sectionOffset > size || sectionSize > size - sectionOffset)
		return false;

	const uint8* data = file + sectionOffset;
	const uint8* end = data + sectionSize;
	int32 changed = 0;
	while (data < end) {
		uint64 code = read_uleb128(data, end);
		if (code == 0)
			break;
				// end of the first table
		uint64 tag = read_uleb128(data, end);
		data++;
			// has children
		bool first = true;
		while (data < end) {
			uint64 name = read_uleb128(data, end);
			uint8* formByte = (uint8*)data;
			uint64 form = read_uleb128(data, end);
			if (name == 0 && form == 0)
				break;
			if (form == DW_FORM_implicit_const)
				read_uleb128(data, end);
			if (first && tag == DW_TAG_base_type && form < 0x80) {
				*formByte = 0x7e;
				changed++;
			}
			first = false;
		}
	}
	return changed > 0;
}


/*!	Loads a copy of the program that has an unreadable first unit.
*/
static bool
check_unreadable(const char* path, bool dwarf5)
{
	BFile file(path, B_READ_ONLY);
	off_t size = 0;
	if (file.InitCheck() != B_OK || file.GetSize(&size) != B_OK) {
		printf("FAIL: %s: can't be read\n", path);
		return false;
	}

	uint8* buffer = (uint8*)malloc(size);
	if (buffer == NULL || file.ReadAt(0, buffer, size) != size
		|| !break_abbreviations(path, buffer, size)) {
		printf("FAIL: %s: no abbreviation of a base type to change\n", path);
		free(buffer);
		return false;
	}

	BString brokenPath;
	brokenPath.SetToFormat("/tmp/DwarfVersionTest-%" B_PRId32 "-unreadable",
		(int32)getpid());
	BFile brokenFile(brokenPath.String(),
		B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	bool written = brokenFile.InitCheck() == B_OK
		&& brokenFile.WriteAt(0, buffer, size) == size;
	free(buffer);
	brokenFile.Unset();
	if (!written) {
		printf("FAIL: %s: can't be written\n", brokenPath.String());
		return false;
	}

	status_t error;
	int32 unitCount = -1;
	{
		DwarfFile* dwarfFile = new DwarfFile;
		BReference<DwarfFile> fileReference(dwarfFile, true);

		BString requiredExternalFile;
		error = dwarfFile->StartLoading(brokenPath.String(),
			requiredExternalFile);
		if (error == B_OK)
			error = dwarfFile->Load(sizeof(void*), false, BString());
		if (error == B_OK)
			error = dwarfFile->FinishLoading(sizeof(void*), false);
		if (error == B_OK)
			unitCount = dwarfFile->CountCompilationUnits();
	}
		// the file is gone here: it has to cope with what it had read
	unlink(brokenPath.String());

	if (dwarf5) {
		if (error != B_OK || unitCount != 0) {
			printf("FAIL: %s with an unreadable unit: %s, %" B_PRId32
				" compilation unit(s); expected to load without units\n",
				path, strerror(error), unitCount);
			return false;
		}
		printf("ok: %s with an unreadable unit: loaded without compilation "
			"units\n", path);
	} else {
		if (error == B_OK) {
			printf("FAIL: %s with an unreadable unit: loaded, %" B_PRId32
				" compilation unit(s); expected an error\n", path,
				unitCount);
			return false;
		}
		printf("ok: %s with an unreadable unit: %s\n", path,
			strerror(error));
	}
	return true;
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--dump") == 0) {
		Description description;
		if (!describe_file(argv[2], description))
			return 1;
		for (int32 i = 0; i < description.lines.CountItems(); i++) {
			Line* line = description.lines.ItemAt(i);
			printf("%#" B_PRIxOFF " %s%s\n", line->offset,
				line->text.String(), line->detail.String());
		}
		print_summary(argv[2], description);
		return 0;
	}

	if (argc < 3 || argc % 2 != 1) {
		fprintf(stderr, "usage: %s <DWARF 4 program> <DWARF 5 program> ...\n"
			"       %s --dump <program>\n", argv[0], argv[0]);
		return 2;
	}

	bool ok = true;
	for (int i = 1; i + 1 < argc; i += 2) {
		ok &= compare_files(argv[i], argv[i + 1]);
		ok &= check_unreadable(argv[i], false);
		ok &= check_unreadable(argv[i + 1], true);
	}

	if (!ok)
		return 1;
	printf("PASS\n");
	return 0;
}
