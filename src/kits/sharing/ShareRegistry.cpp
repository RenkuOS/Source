/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include <ShareRegistry.h>

#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Path.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


using namespace BPrivate;


// The on-disk format is compatible with Samba's usershare files
// (as written by "net usershare" and consumed by smbd):
//
//	#VERSION 2
//	path=/boot/home/shared
//	comment=Some comment
//	usershare_acl=Everyone:F
//	guest_ok=y
//	sharename=myshare
//
// RenkuOS writes the Everyone pseudo-SID entries exactly like GNOME
// Files does: Everyone:F for read-write shares, Everyone:R for
// read-only ones. Unknown keys are ignored when reading, and files
// with a more specific ACL fall back to the conservative read-only,
// no-guest interpretation.


static const char* kForbiddenNames[] = {
	"global",
	"homes",
	"printers",
};


static status_t
errno_to_status(int error)
{
	return error != 0 ? error : B_ERROR;
}


static bool
has_control_characters(const BString& string)
{
	int32 length = string.Length();
	for (int32 i = 0; i < length; i++) {
		if ((unsigned char)string[i] < 0x20 || string[i] == 0x7f)
			return true;
	}
	return false;
}


bool
BShareRegistry::IsValidShareName(const char* name, BString* error)
{
	BString message;

	if (name == NULL || name[0] == '\0')
		message = "Share name must not be empty.";
	else if ((int32)strlen(name) > 80)
		message = "Share name is too long (maximum 80 characters).";
	else if (strchr(name, '/') != NULL || strcmp(name, ".") == 0
		|| strcmp(name, "..") == 0) {
		message = "Share name must not contain '/'.";
	} else if (isspace((unsigned char)name[0])
		|| isspace((unsigned char)name[strlen(name) - 1])) {
		message = "Share name must not start or end with whitespace.";
	} else if (has_control_characters(name)) {
		message = "Share name must not contain control characters.";
	} else {
		for (size_t i = 0; i < sizeof(kForbiddenNames) / sizeof(kForbiddenNames[0]);
				i++) {
			if (strcasecmp(name, kForbiddenNames[i]) == 0) {
				message.SetToFormat("\"%s\" is a reserved share name.", name);
				break;
			}
		}
	}

	if (message.IsEmpty())
		return true;
	if (error != NULL)
		*error = message;
	return false;
}


status_t
BShareRegistry::ValidateShare(const BShareInfo& info, BString* error)
{
	BString message;
	if (!IsValidShareName(info.name.String(), &message)) {
		// message already set
	} else if (info.path.IsEmpty() || info.path[0] != '/') {
		message = "The share path must be an absolute path.";
	} else if (has_control_characters(info.path)
		|| has_control_characters(info.comment)) {
		message = "Path and comment must not contain control characters.";
	} else {
		struct stat st;
		if (stat(info.path.String(), &st) != 0)
			message.SetToFormat("The folder \"%s\" does not exist.",
				info.path.String());
		else if (!S_ISDIR(st.st_mode))
			message.SetToFormat("\"%s\" is not a folder.", info.path.String());
	}

	if (message.IsEmpty())
		return B_OK;
	if (error != NULL)
		*error = message;
	return B_BAD_VALUE;
}


BShareRegistry::BShareRegistry()
	:
	fInitCheck(B_NO_INIT)
{
	BPath path;
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path, true);
	if (status == B_OK) {
		fDirectory = path.Path();
		fDirectory << "/sharing/usershares";
		fInitCheck = B_OK;
	} else
		fInitCheck = status;
}


BShareRegistry::BShareRegistry(const char* usershareDir)
	:
	fDirectory(usershareDir),
	fInitCheck(usershareDir != NULL ? B_OK : B_BAD_VALUE)
{
}


status_t
BShareRegistry::InitCheck() const
{
	return fInitCheck;
}


status_t
BShareRegistry::_EnsureDirectory() const
{
	if (fInitCheck != B_OK)
		return fInitCheck;

	BDirectory dir;
	status_t status = dir.SetTo(fDirectory.String());
	if (status == B_OK)
		return B_OK;

	return create_directory(fDirectory.String(), 0755);
}


status_t
BShareRegistry::_ReadShareFile(const char* fileName, BShareInfo& info) const
{
	BString fullPath;
	fullPath.SetToFormat("%s/%s", fDirectory.String(), fileName);

	BFile file(fullPath.String(), B_READ_ONLY);
	status_t status = file.InitCheck();
	if (status != B_OK)
		return status;

	off_t size = 0;
	if (file.GetSize(&size) != B_OK || size <= 0 || size > 16 * 1024)
		return B_BAD_DATA;

	char* buffer = new(std::nothrow) char[size + 1];
	if (buffer == NULL)
		return B_NO_MEMORY;
	ssize_t readBytes = file.Read(buffer, size);
	if (readBytes < 0) {
		delete[] buffer;
		return errno_to_status(errno);
	}
	buffer[readBytes] = '\0';

	BString path;
	BString comment;
	BString shareName;
	BString acl;
	bool guestAccess = false;
	bool sawGuestKey = false;

	char* save = NULL;
	for (char* line = strtok_r(buffer, "\n", &save); line != NULL;
			line = strtok_r(NULL, "\n", &save)) {
		if (line[0] == '#' || line[0] == ';' || line[0] == '\0')
			continue;
		char* equals = strchr(line, '=');
		if (equals == NULL)
			continue;
		*equals = '\0';
		const char* key = line;
		char* value = equals + 1;
		// strip trailing carriage return/whitespace from the value
		size_t valueLength = strlen(value);
		while (valueLength > 0
			&& (value[valueLength - 1] == '\r' || value[valueLength - 1] == ' ')) {
			value[--valueLength] = '\0';
		}

		if (strcmp(key, "path") == 0)
			path = value;
		else if (strcmp(key, "comment") == 0)
			comment = value;
		else if (strcmp(key, "sharename") == 0)
			shareName = value;
		else if (strcmp(key, "usershare_acl") == 0)
			acl = value;
		else if (strcmp(key, "guest_ok") == 0) {
			guestAccess = value[0] == 'y' || value[0] == 'Y' || value[0] == '1';
			sawGuestKey = true;
		}
	}
	delete[] buffer;

	if (path.IsEmpty())
		return B_BAD_DATA;

	// ACL interpretation: the ACL is a comma-separated list of
	// principal:permission entries. Only the entry for the world
	// (Everyone or the S-1-1-0 world SID) decides what unauthenticated
	// clients may do; the permission letter is taken from that entry
	// itself -- a write grant to some other principal must never
	// leak onto Everyone. 'F' means read-write, 'R' read-only, 'D'
	// deny. If the world entry is missing or denies access, guests
	// are refused no matter what guest_ok says: with nothing granted
	// to the world, a guest would only ever see errors.
	char everyonePermission = '\0';
	char* aclCopy = strdup(acl.String());
	if (aclCopy != NULL) {
		char* entrySave = NULL;
		for (char* token = strtok_r(aclCopy, ",", &entrySave); token != NULL;
				token = strtok_r(NULL, ",", &entrySave)) {
			char* colon = strrchr(token, ':');
			if (colon == NULL || colon[1] == '\0')
				continue;
			*colon = '\0';
			if (strcasecmp(token, "Everyone") == 0
				|| strcasecmp(token, "S-1-1-0") == 0) {
				everyonePermission = toupper((unsigned char)colon[1]);
				break;
			}
		}
		free(aclCopy);
	}

	bool worldAllowed = everyonePermission == 'F' || everyonePermission == 'R';

	info.path = path;
	info.comment = comment;
	info.name = shareName.IsEmpty() ? fileName : shareName.String();
	info.writeAccess = everyonePermission == 'F';
	info.guestAccess = sawGuestKey && guestAccess && worldAllowed;
	return B_OK;
}


status_t
BShareRegistry::ListShares(std::vector<BShareInfo>& shares) const
{
	if (fInitCheck != B_OK)
		return fInitCheck;

	BDirectory dir(fDirectory.String());
	status_t status = dir.InitCheck();
	if (status == B_ENTRY_NOT_FOUND)
		return B_OK; // no shares yet is not an error
	if (status != B_OK)
		return status;

	BEntry entry;
	while (dir.GetNextEntry(&entry) == B_OK) {
		if (!entry.IsFile())
			continue;
		char name[B_FILE_NAME_LENGTH];
		if (entry.GetName(name) != B_OK || strncmp(name, ".tmp-", 5) == 0)
			continue;
		BShareInfo info;
		if (_ReadShareFile(name, info) == B_OK)
			shares.push_back(info);
	}
	return B_OK;
}


status_t
BShareRegistry::GetShare(const char* name, BShareInfo& info) const
{
	if (!IsValidShareName(name))
		return B_BAD_VALUE;
	if (fInitCheck != B_OK)
		return fInitCheck;

	// files are stored lowercased; scan for a case-insensitive match
	BDirectory dir(fDirectory.String());
	if (dir.InitCheck() != B_OK)
		return B_ENTRY_NOT_FOUND;

	BEntry entry;
	while (dir.GetNextEntry(&entry) == B_OK) {
		char fileName[B_FILE_NAME_LENGTH];
		if (entry.GetName(fileName) != B_OK || strncmp(fileName, ".tmp-", 5) == 0)
			continue;
		BShareInfo candidate;
		if (_ReadShareFile(fileName, candidate) != B_OK)
			continue;
		if (candidate.name.ICompare(name) == 0) {
			info = candidate;
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


status_t
BShareRegistry::WriteShare(const BShareInfo& info)
{
	status_t status = ValidateShare(info);
	if (status != B_OK)
		return status;
	status = _EnsureDirectory();
	if (status != B_OK)
		return status;

	BString content;
	content << "#VERSION 2\n";
	content << "path=" << info.path << "\n";
	content << "comment=" << info.comment << "\n";
	content << "usershare_acl=Everyone:" << (info.writeAccess ? "F" : "R") << "\n";
	content << "guest_ok=" << (info.guestAccess ? "y" : "n") << "\n";
	content << "sharename=" << info.name << "\n";

	// the file name is the lowercased share name, matching what
	// "net usershare" does, so look-ups are case-insensitive
	BString fileName(info.name);
	fileName.ToLower();
	BString targetPath;
	targetPath.SetToFormat("%s/%s", fDirectory.String(), fileName.String());
	BString tempPath;
	tempPath.SetToFormat("%s/.tmp-%s.%ld", fDirectory.String(), fileName.String(),
		(long)find_thread(NULL));

	int fd = open(tempPath.String(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return errno_to_status(errno);
	ssize_t written = write(fd, content.String(), content.Length());
	int writeError = errno;
	int syncResult = fsync(fd);
	int syncError = errno;
	close(fd);
	if (written != content.Length()) {
		unlink(tempPath.String());
		return errno_to_status(writeError);
	}
	if (syncResult != 0) {
		// without a successful fsync the rename below could publish a
		// share definition that never reaches the disk
		unlink(tempPath.String());
		return errno_to_status(syncError);
	}
	if (rename(tempPath.String(), targetPath.String()) != 0) {
		status = errno_to_status(errno);
		unlink(tempPath.String());
		return status;
	}
	return B_OK;
}


status_t
BShareRegistry::RemoveShare(const char* name)
{
	if (!IsValidShareName(name))
		return B_BAD_VALUE;
	if (fInitCheck != B_OK)
		return fInitCheck;

	// scan for the file that actually declares this share name rather
	// than reconstructing a file name: files written by other programs
	// (or older versions) do not necessarily follow our naming scheme,
	// and unlinking a reconstructed name could delete the wrong share
	BDirectory dir(fDirectory.String());
	if (dir.InitCheck() != B_OK)
		return B_ENTRY_NOT_FOUND;

	BEntry entry;
	while (dir.GetNextEntry(&entry) == B_OK) {
		char fileName[B_FILE_NAME_LENGTH];
		if (entry.GetName(fileName) != B_OK || strncmp(fileName, ".tmp-", 5) == 0)
			continue;
		BShareInfo candidate;
		if (_ReadShareFile(fileName, candidate) != B_OK)
			continue;
		if (candidate.name.ICompare(name) == 0) {
			BString fullPath;
			fullPath.SetToFormat("%s/%s", fDirectory.String(), fileName);
			if (unlink(fullPath.String()) != 0)
				return errno_to_status(errno);
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}
