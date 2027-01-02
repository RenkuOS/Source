/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */
#ifndef FILE_SYSTEM_BRIDGE_H
#define FILE_SYSTEM_BRIDGE_H


#include <String.h>

#include <string>

#include <dirent.h>
#include <sys/stat.h>


// FileSystemBridge isolates everything that touches the host file
// system behind one small interface: path resolution constrained to a
// share root, dirent-to-SMB attribute mapping, and the text encoding
// conversions the wire format needs. Nothing in here knows about SMB;
// nothing in the protocol code touches the file system directly.
class FileSystemBridge {
public:
								FileSystemBridge(const char* rootPath);

			const BString&		RootPath() const { return fRootPath; }

			// Resolves a share-relative, forward-slash path to an
			// absolute host path. Fails with B_ENTRY_NOT_FOUND when the
			// result would escape the share root (through ".." segments
			// or symlink tricks), B_BAD_VALUE for malformed input.
			status_t			ResolvePath(const char* relative,
									BString& absolute) const;

			// Case-insensitive NT-style wildcard match ("*", "?").
	static	bool				NameMatchesPattern(const char* name,
									const BString& pattern);

	static	uint64				UnixToNtTime(time_t seconds);

	static	uint32				AttributesFor(const struct stat& st,
									const char* name);

			// UTF-16LE (as on the wire) to UTF-8. Returns false on
			// malformed input, including unpaired surrogates.
	static	bool				Utf16ToUtf8(const uint8* data, size_t bytes,
									BString& out);

			// UTF-8 to UTF-16LE as raw bytes (no terminator). Uses
			// std::string because the output is binary: every ASCII
			// character carries a NUL high byte, and byte-counting
			// string classes are the wrong tool for that.
	static	void				Utf8ToUtf16(const char* utf8, std::string& out);
			// byte length helper without materialising the string
	static	size_t				Utf8ToUtf16Length(const char* utf8);

private:
			BString				fRootPath;
};


#endif // FILE_SYSTEM_BRIDGE_H
