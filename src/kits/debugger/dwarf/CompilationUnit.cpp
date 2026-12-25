/*
 * Copyright 2009, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2013, Rene Gollent, rene@gollent.com.
 * Distributed under the terms of the MIT License.
 */


#include "CompilationUnit.h"

#include <string.h>

#include <new>

#include "DebugInfoEntries.h"
#include "TargetAddressRangeList.h"


struct CompilationUnit::File {
	BString		fileName;
	const char*	dirName;
	int32		canonicalIndex;


	File(const char* fileName, const char* dirName)
		:
		fileName(fileName),
		dirName(dirName),
		canonicalIndex(-1)
	{
	}
};


CompilationUnit::CompilationUnit(off_t headerOffset, off_t contentOffset,
	off_t totalSize, off_t abbreviationOffset, uint8 addressSize,
	bool isBigEndian, bool isDwarf64)
	:
	BaseUnit(headerOffset, contentOffset, totalSize, abbreviationOffset,
		addressSize, isBigEndian, isDwarf64),
	fUnitEntry(NULL),
	fAddressRanges(NULL),
	fDirectories(10),
	fFiles(10),
	fLineNumberProgram(addressSize, isBigEndian),
	fFirstFileNumber(1)
{
}


CompilationUnit::~CompilationUnit()
{
	SetAddressRanges(NULL);
}


void
CompilationUnit::SetUnitEntry(DIECompileUnitBase* entry)
{
	fUnitEntry = entry;
}


void
CompilationUnit::SetAddressRanges(TargetAddressRangeList* ranges)
{
	if (fAddressRanges != NULL)
		fAddressRanges->ReleaseReference();

	fAddressRanges = ranges;

	if (fAddressRanges != NULL)
		fAddressRanges->AcquireReference();
}


target_addr_t
CompilationUnit::AddressRangeBase() const
{
	return fUnitEntry != NULL ? fUnitEntry->LowPC() : 0;
}


bool
CompilationUnit::AddDirectory(const char* directory)
{
	BString* directoryString = new(std::nothrow) BString(directory);
	if (directoryString == NULL || directoryString->Length() == 0
		|| !fDirectories.AddItem(directoryString)) {
		delete directoryString;
		return false;
	}

	return true;
}


int32
CompilationUnit::CountDirectories() const
{
	return fDirectories.CountItems();
}


const char*
CompilationUnit::DirectoryAt(int32 index) const
{
	BString* directory = fDirectories.ItemAt(index);
	return directory != NULL ? directory->String() : NULL;
}


bool
CompilationUnit::AddFile(const char* fileName, int32 dirIndex)
{
	File* file = new(std::nothrow) File(fileName, DirectoryAt(dirIndex));
	if (file == NULL || file->fileName.Length() == 0 || !fFiles.AddItem(file)) {
		delete file;
		return false;
	}

	// The first entry for the same path: a DWARF 5 table lists the unit's
	// own source file as file 0 and may list it again, and GCC 13 lists it
	// twice in older tables too when it is given with its directory: once
	// with the directory in the name and once without.
	int32 count = fFiles.CountItems();
	file->canonicalIndex = count - 1;
	for (int32 i = 0; i < count - 1; i++) {
		if (_IsSameFile(fFiles.ItemAt(i), file)) {
			file->canonicalIndex = i;
			break;
		}
	}

	return true;
}


int32
CompilationUnit::CountFiles() const
{
	return fFiles.CountItems();
}


const char*
CompilationUnit::FileAt(int32 index, const char** _directory) const
{
	if (File* file = fFiles.ItemAt(index)) {
		if (_directory != NULL)
			*_directory = file->dirName;
		return file->fileName.String();
	}

	return NULL;
}


const char*
CompilationUnit::FileForNumber(int64 number, const char** _directory) const
{
	if (number < fFirstFileNumber
		|| number - fFirstFileNumber >= fFiles.CountItems()) {
		return NULL;
	}

	return FileAt(number - fFirstFileNumber, _directory);
}


int32
CompilationUnit::CanonicalFileNumber(int32 number) const
{
	if (File* file = fFiles.ItemAt(number - fFirstFileNumber))
		return file->canonicalIndex + fFirstFileNumber;

	return number;
}


/*static*/ bool
CompilationUnit::_IsSameFile(const File* a, const File* b)
{
	bool aAbsolute = a->fileName[0] == '/' || a->dirName == NULL;
	bool bAbsolute = b->fileName[0] == '/' || b->dirName == NULL;
	if (aAbsolute == bAbsolute) {
		// the directories count only for relative names
		return a->fileName == b->fileName
			&& (aAbsolute || strcmp(a->dirName, b->dirName) == 0);
	}

	// one name includes the directory: compare the paths
	const File* relative = aAbsolute ? b : a;
	const File* absolute = aAbsolute ? a : b;
	BString path;
	path << relative->dirName << '/' << relative->fileName;
	return path == absolute->fileName;
}


dwarf_unit_kind
CompilationUnit::Kind() const
{
	return dwarf_unit_kind_compilation;
}
