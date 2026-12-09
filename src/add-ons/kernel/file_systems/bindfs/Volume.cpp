/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefer.de>
 * Distributed under the terms of the MIT License.
 */


#include "Volume.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <new>

#include <driver_settings.h>
#include <KernelExport.h>
#include <vfs.h>

#include <AutoDeleter.h>
#include <AutoDeleterDrivers.h>

#include "DebugSupport.h"
#include "kernel_interface.h"
#include "Node.h"


// #pragma mark - Volume


Volume::Volume(fs_volume* fsVolume)
	:
	fFSVolume(fsVolume),
	fSourceFSVolume(NULL),
	fSourceVnode(NULL),
	fRootNode(NULL),
	fInclude(NULL),
	fExclude(NULL)
{
}


Volume::~Volume()
{
	if (fSourceVnode != NULL)
		vfs_put_vnode(fSourceVnode);

	free(fInclude);
	free(fExclude);
}


status_t
Volume::Mount(const char* parameterString)
{
	const char* source = NULL;
	const char* include = NULL;
	const char* exclude = NULL;
	DriverSettingsUnloader parametersHandle(
		parse_driver_settings_string(parameterString));
	if (parametersHandle.IsSet()) {
		source = get_driver_parameter(
			parametersHandle.Get(), "source", NULL, NULL);
		include = get_driver_parameter(
			parametersHandle.Get(), "include", NULL, NULL);
		exclude = get_driver_parameter(
			parametersHandle.Get(), "exclude", NULL, NULL);
	}
	if (source == NULL || source[0] == '\0') {
		ERROR("need source folder ('source' parameter)!\n");
		RETURN_ERROR(B_BAD_VALUE);
	}

	status_t error = _SetFilter(include, exclude);
	if (error != B_OK)
		RETURN_ERROR(error);

	error = vfs_get_vnode_from_path(source, true, &fSourceVnode);
	if (error != B_OK)
		RETURN_ERROR(error);
	if (fSourceVnode == NULL)
		RETURN_ERROR(B_ENTRY_NOT_FOUND);
	fs_vnode* sourceFSNode = vfs_fsnode_for_vnode(fSourceVnode);
	fSourceFSVolume = volume_for_vnode(sourceFSNode);

	struct stat st;
	if ((stat(source, &st)) != 0)
		RETURN_ERROR(B_ERROR);

	strlcpy(fName, "bindfs:", sizeof(fName));
	strlcpy(fName, source, sizeof(fName));

	// create the root node
	fRootNode = new(std::nothrow) Node(st.st_ino, st.st_mode);
	if (fRootNode == NULL)
		RETURN_ERROR(B_NO_MEMORY);

	_InitVnodeOpsFrom(sourceFSNode);

	// publish the root node
	error = publish_vnode(fFSVolume, fRootNode->ID(), fRootNode, &fVnodeOps,
		fRootNode->Mode() & S_IFMT, 0);
	if (error != B_OK) {
		delete fRootNode;
		fRootNode = NULL;
		return error;
	}

	return B_OK;
}


void
Volume::Unmount()
{
	put_vnode(fFSVolume, fRootNode->ID());
}


/*!	Returns whether \a name is visible through this bind mount.

	The filter only applies to entries directly below the mount root. Once an
	entry is allowed, its entire subtree is visible. "." and ".." are always
	kept so that directory traversal continues to work.
*/
bool
Volume::IsAllowed(const char* name) const
{
	if (name == NULL)
		return true;

	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return true;

	if (fInclude != NULL && !_MatchesAny(fInclude, name))
		return false;
	if (fExclude != NULL && _MatchesAny(fExclude, name))
		return false;

	return true;
}


status_t
Volume::_SetFilter(const char* include, const char* exclude)
{
	if (include != NULL && include[0] != '\0') {
		fInclude = strdup(include);
		if (fInclude == NULL)
			return B_NO_MEMORY;
	}

	if (exclude != NULL && exclude[0] != '\0') {
		fExclude = strdup(exclude);
		if (fExclude == NULL)
			return B_NO_MEMORY;
	}

	return B_OK;
}


/*!	Matches \a name against a comma-separated list of patterns. */
bool
Volume::_MatchesAny(const char* patterns, const char* name)
{
	while (patterns != NULL) {
		const char* end = strchr(patterns, ',');
		size_t length = end != NULL ? (size_t)(end - patterns)
			: strlen(patterns);

		// Trim whitespace around the pattern, so "null, zero" works.
		while (length > 0 && isspace((unsigned char)*patterns)) {
			patterns++;
			length--;
		}
		while (length > 0
				&& isspace((unsigned char)patterns[length - 1])) {
			length--;
		}

		// A pattern longer than a file name cannot match anything.
		if (length > 0 && length <= B_FILE_NAME_LENGTH) {
			char pattern[B_FILE_NAME_LENGTH + 1];
			memcpy(pattern, patterns, length);
			pattern[length] = '\0';
			if (_MatchPattern(pattern, name))
				return true;
		}

		if (end == NULL)
			break;
		patterns = end + 1;
	}

	return false;
}


/*!	Simple case-sensitive glob matching, supporting '*' and '?'. */
bool
Volume::_MatchPattern(const char* pattern, const char* name)
{
	const char* star = NULL;
	const char* starName = NULL;

	while (*name != '\0') {
		if (*pattern == '?' || *pattern == *name) {
			pattern++;
			name++;
		} else if (*pattern == '*') {
			star = pattern++;
			starName = name;
		} else if (star != NULL) {
			pattern = star + 1;
			name = ++starName;
		} else
			return false;
	}

	while (*pattern == '*')
		pattern++;

	return *pattern == '\0';
}


status_t
Volume::_InitVnodeOpsFrom(fs_vnode* sourceNode)
{
	// vnode ops
	int opsCount = sizeof(fVnodeOps) / sizeof(void*);
	for (int i = 0; i < opsCount; ++i) {
		if (((void**)sourceNode->ops)[i] == NULL)
			((void**)&fVnodeOps)[i] = NULL;
		else
			((void**)&fVnodeOps)[i] = ((void**)&gBindFSVnodeOps)[i];
	}

	return B_OK;
}
