/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "FileSystemBridge.h"

#include <string>

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


FileSystemBridge::FileSystemBridge(const char* rootPath)
	:
	fRootPath(rootPath)
{
	// strip trailing slashes so prefix checks stay simple
	while (fRootPath.Length() > 1 && fRootPath[fRootPath.Length() - 1] == '/')
		fRootPath.Truncate(fRootPath.Length() - 1);

	// canonicalise the root itself: containment is checked string-wise
	// against this prefix, but ResolvePath produces realpath output --
	// if the share path passes through a symlink, nothing inside it
	// would ever match the unresolved spelling
	char canonical[PATH_MAX];
	if (realpath(fRootPath.String(), canonical) != NULL)
		fRootPath = canonical;
}


status_t
FileSystemBridge::ResolvePath(const char* relative, BString& absolute) const
{
	if (relative == NULL)
		return B_BAD_VALUE;

	// normalise separators and drop leading slashes; the input is
	// share-relative by contract
	BString cleaned(relative);
	cleaned.ReplaceAll('\\', '/');
	while (cleaned.Length() > 0 && cleaned[0] == '/')
		cleaned.Remove(0, 1);

	BString candidate(fRootPath);
	if (cleaned.Length() > 0) {
		candidate << '/';
		candidate << cleaned;
	}

	// A literal ".." segment can never be legitimate input: the share
	// root is the ceiling, so any use of it is either an escape attempt
	// or confusion. Reject rather than normalise -- silently collapsing
	// "a/../b" to "b" has a long history of security bugs.
	BString scan(cleaned);
	int32 offset = 0;
	while (offset <= scan.Length()) {
		int32 slash = scan.FindFirst('/', offset);
		BString segment;
		if (slash < 0)
			scan.CopyInto(segment, offset, scan.Length() - offset);
		else
			scan.CopyInto(segment, offset, slash - offset);
		if (segment == "..")
			return B_ENTRY_NOT_FOUND;
		if (slash < 0)
			break;
		offset = slash + 1;
	}

	// Symlink resolution has to happen against the final path, which is
	// what realpath gives us for existing entries. Non-existent leafs
	// (relevant once writing lands) still get the string-level ".." test
	// above, and their parents are resolved here as far as possible.
	char resolved[PATH_MAX];
	if (realpath(candidate.String(), resolved) == NULL) {
		// the leaf may simply not exist -- resolve the parent instead and
		// re-append the final component, which cannot contain slashes
		int32 lastSlash = candidate.FindLast('/');
		if (lastSlash < 0)
			return B_ENTRY_NOT_FOUND;
		BString parent;
		candidate.CopyInto(parent, 0, lastSlash);
		BString leaf(candidate.String() + lastSlash + 1);
		if (leaf.FindFirst('/') >= 0 || leaf.Length() == 0)
			return B_ENTRY_NOT_FOUND;
		char parentResolved[PATH_MAX];
		if (realpath(parent.String(), parentResolved) == NULL)
			return B_ENTRY_NOT_FOUND;
		BString rebuilt(parentResolved);
		rebuilt << '/' << leaf;
		if (rebuilt.Length() + 1 > (int32)sizeof(resolved))
			return B_NAME_TOO_LONG;
		strlcpy(resolved, rebuilt.String(), sizeof(resolved));
	}

	// containment: the resolved path must be the root itself or live
	// strictly underneath it. The root "/" is the one special case:
	// every absolute path is underneath it by definition, and the
	// boundary character check would be meaningless.
	BString rootCheck(fRootPath);
	size_t rootLen = strlen(rootCheck.String());
	if (rootLen == 1 && rootCheck[0] == '/') {
		if (resolved[0] != '/')
			return B_ENTRY_NOT_FOUND;
	} else if (strncmp(resolved, rootCheck.String(), rootLen) != 0
		|| (strlen(resolved) > rootLen && resolved[rootLen] != '/')) {
		return B_ENTRY_NOT_FOUND;
	}

	absolute = resolved;
	return B_OK;
}


bool
FileSystemBridge::NameMatchesPattern(const char* name, const BString& pattern)
{
	// iterative matcher with star backtracking, case-insensitive per NT
	// semantics. The DOS wildcard characters ('<', '>', '"') are treated
	// as themselves: they have not been produced by a client in decades.
	const char* n = name;
	const char* p = pattern.String();
	const char* starP = NULL;
	const char* starN = NULL;

	while (*n != '\0') {
		if (*p == '*') {
			starP = p;
			starN = n;
			p++;
		} else if (*p == '?'
			|| tolower((unsigned char)*p) == tolower((unsigned char)*n)) {
			p++;
			n++;
		} else if (starP != NULL) {
			p = starP + 1;
			starN++;
			n = starN;
		} else {
			return false;
		}
	}
	while (*p == '*')
		p++;
	return *p == '\0';
}


uint64
FileSystemBridge::UnixToNtTime(time_t seconds)
{
	return ((uint64)seconds + 11644473600ULL) * 10000000ULL;
}


uint32
FileSystemBridge::AttributesFor(const struct stat& st, const char* name)
{
	uint32 attributes = 0x00000080; // FILE_ATTRIBUTE_NORMAL
	if (S_ISDIR(st.st_mode))
		attributes = 0x00000010; // FILE_ATTRIBUTE_DIRECTORY
	else
		attributes |= 0x00000020; // FILE_ATTRIBUTE_ARCHIVE
	if (name != NULL && name[0] == '.')
		attributes |= 0x00000002; // FILE_ATTRIBUTE_HIDDEN
	if ((st.st_mode & S_IWUSR) == 0)
		attributes |= 0x00000001; // FILE_ATTRIBUTE_READONLY
	return attributes;
}


bool
FileSystemBridge::Utf16ToUtf8(const uint8* data, size_t bytes, BString& out)
{
	out.Truncate(0);
	if ((bytes & 1) != 0)
		return false;

	for (size_t i = 0; i + 2 <= bytes; i += 2) {
		uint16 unit = (uint16)data[i] | ((uint16)data[i + 1] << 8);
		if (unit >= 0xd800 && unit <= 0xdbff) {
			if (i + 4 > bytes)
				return false;
			uint16 low = (uint16)data[i + 2] | ((uint16)data[i + 3] << 8);
			if (low < 0xdc00 || low > 0xdfff)
				return false;
			uint32 cp = 0x10000 + (((uint32)unit - 0xd800) << 10)
				+ ((uint32)low - 0xdc00);
			char buf[5];
			int len = 0;
			if (cp < 0x80) {
				buf[len++] = (char)cp;
			} else if (cp < 0x800) {
				buf[len++] = (char)(0xc0 | (cp >> 6));
				buf[len++] = (char)(0x80 | (cp & 0x3f));
			} else if (cp < 0x10000) {
				buf[len++] = (char)(0xe0 | (cp >> 12));
				buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3f));
				buf[len++] = (char)(0x80 | (cp & 0x3f));
			} else {
				buf[len++] = (char)(0xf0 | (cp >> 18));
				buf[len++] = (char)(0x80 | ((cp >> 12) & 0x3f));
				buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3f));
				buf[len++] = (char)(0x80 | (cp & 0x3f));
			}
			buf[len] = '\0';
			out << buf;
			i += 2;
			continue;
		}
		if (unit >= 0xdc00 && unit <= 0xdfff)
			return false; // unpaired low surrogate
		if (unit < 0x80) {
			char c = (char)unit;
			out << c;
		} else if (unit < 0x800) {
			char buf[3] = { (char)(0xc0 | (unit >> 6)),
				(char)(0x80 | (unit & 0x3f)), '\0' };
			out << buf;
		} else {
			char buf[4] = { (char)(0xe0 | (unit >> 12)),
				(char)(0x80 | ((unit >> 6) & 0x3f)),
				(char)(0x80 | (unit & 0x3f)), '\0' };
			out << buf;
		}
	}
	return true;
}


void
FileSystemBridge::Utf8ToUtf16(const char* utf8, std::string& out)
{
	out.clear();
	for (const uint8* c = (const uint8*)utf8; *c != 0;) {
		// continuation bytes are validated before they are read: a
		// truncated sequence at the end of the string must not pull
		// bytes past the terminator into the conversion
		uint32 cp;
		int len;
		if (*c < 0x80) {
			cp = *c;
			len = 1;
		} else if ((*c & 0xe0) == 0xc0 && c[1] != 0) {
			cp = ((uint32)(*c & 0x1f) << 6) | (uint32)(c[1] & 0x3f);
			len = 2;
		} else if ((*c & 0xf0) == 0xe0 && c[1] != 0 && c[2] != 0) {
			cp = ((uint32)(*c & 0x0f) << 12) | ((uint32)(c[1] & 0x3f) << 6)
				| (uint32)(c[2] & 0x3f);
			len = 3;
		} else if ((*c & 0xf8) == 0xf0 && c[1] != 0 && c[2] != 0 && c[3] != 0) {
			cp = ((uint32)(*c & 0x07) << 18) | ((uint32)(c[1] & 0x3f) << 12)
				| ((uint32)(c[2] & 0x3f) << 6) | (uint32)(c[3] & 0x3f);
			len = 4;
		} else {
			cp = *c;
			len = 1; // malformed input passes through byte-wise
		}
		if (cp > 0xffff) {
			cp -= 0x10000;
			uint16 high = (uint16)(0xd800 + (cp >> 10));
			uint16 low = (uint16)(0xdc00 + (cp & 0x3ff));
			out += (char)(high & 0xff);
			out += (char)(high >> 8);
			out += (char)(low & 0xff);
			out += (char)(low >> 8);
		} else {
			out += (char)(cp & 0xff);
			out += (char)((cp >> 8) & 0xff);
		}
		c += len;
	}
}


size_t
FileSystemBridge::Utf8ToUtf16Length(const char* utf8)
{
	std::string scratch;
	Utf8ToUtf16(utf8, scratch);
	return scratch.size();
}
