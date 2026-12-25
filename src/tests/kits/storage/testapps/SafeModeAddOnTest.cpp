/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests which add-on folders AddOnMonitorHandler and BTranslatorRoster use
	when the safe mode options are set.

	The program defines its own _kern_get_safemode_option(), which takes the
	place of libroot's for the libraries it loads. Like the kernel, it copies
	the value with strlcpy() and stores the value's length in *_bufferSize.
	It also records the buffer size each call was given.
*/


#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <Directory.h>
#include <driver_settings.h>
#include <FindDirectory.h>
#include <Path.h>
#include <TranslatorRoster.h>

#include <AddOnMonitorHandler.h>
#include <safemode_defs.h>


static const char* sSafeMode = NULL;
static const char* sDisableUserAddOns = NULL;
static size_t sLargestBufferSize = 0;
static size_t sSmallestBufferSize = 0;
static int sFailures = 0;


extern "C" status_t
_kern_get_safemode_option(const char* parameter, char* buffer,
	size_t* _bufferSize)
{
	const char* value = NULL;
	if (strcmp(parameter, B_SAFEMODE_SAFE_MODE) == 0)
		value = sSafeMode;
	else if (strcmp(parameter, B_SAFEMODE_DISABLE_USER_ADD_ONS) == 0)
		value = sDisableUserAddOns;

	if (sLargestBufferSize == 0 || *_bufferSize > sLargestBufferSize)
		sLargestBufferSize = *_bufferSize;
	if (sSmallestBufferSize == 0 || *_bufferSize < sSmallestBufferSize)
		sSmallestBufferSize = *_bufferSize;

	if (value == NULL)
		return B_NAME_NOT_FOUND;

	*_bufferSize = strlcpy(buffer, value, *_bufferSize);
	return B_OK;
}


class DirectoryRecorder : public AddOnMonitorHandler {
public:
	DirectoryRecorder()
		:
		fCount(0)
	{
	}

	virtual status_t AddDirectory(const node_ref* nodeRef, bool sync)
	{
		if (fCount < 4)
			fDirectories[fCount++] = *nodeRef;
		return B_OK;
	}

	bool Has(directory_which which) const
	{
		BPath path;
		node_ref nodeRef;
		if (find_directory(which, &path) != B_OK
			|| BDirectory(path.Path()).GetNodeRef(&nodeRef) != B_OK) {
			return false;
		}

		for (int32 i = 0; i < fCount; i++) {
			if (fDirectories[i] == nodeRef)
				return true;
		}
		return false;
	}

	int32 Count() const	{ return fCount; }

private:
	node_ref	fDirectories[4];
	int32		fCount;
};


static void
set_options(const char* safeMode, const char* disableUserAddOns)
{
	sSafeMode = safeMode;
	sDisableUserAddOns = disableUserAddOns;
	sLargestBufferSize = 0;
	sSmallestBufferSize = 0;
}


static void
check(bool condition, const char* what)
{
	printf("    %s: %s\n", what, condition ? "ok" : "FAILED");
	if (!condition)
		sFailures++;
}


static void
check_buffer_sizes()
{
	printf("    buffer sizes passed: %zu..%zu\n", sSmallestBufferSize,
		sLargestBufferSize);
	check(sSmallestBufferSize == sLargestBufferSize,
		"every call got the whole buffer");
}


static void
test_add_on_monitor(const char* safeMode, const char* disableUserAddOns,
	bool userFolders, bool systemNonPackaged)
{
	printf("AddOnMonitorHandler, safemode \"%s\", disable_user_addons "
		"\"%s\"\n", safeMode, disableUserAddOns);
	set_options(safeMode, disableUserAddOns);

	DirectoryRecorder recorder;
	recorder.AddAddOnDirectories();

	// B_USER_ADDONS_DIRECTORY only exists when a package in the home folder
	// has add-ons; B_USER_NONPACKAGED_ADDONS_DIRECTORY always does.
	check(recorder.Has(B_USER_NONPACKAGED_ADDONS_DIRECTORY) == userFolders,
		userFolders ? "user add-ons used" : "user add-ons not used");
	check(recorder.Has(B_SYSTEM_NONPACKAGED_ADDONS_DIRECTORY)
			== systemNonPackaged,
		systemNonPackaged ? "system non-packaged add-ons used"
			: "system non-packaged add-ons not used");
	check(recorder.Has(B_SYSTEM_ADDONS_DIRECTORY), "system add-ons used");
	check_buffer_sizes();
}


static void
test_translator_roster(const char* safeMode, const char* disableUserAddOns)
{
	printf("BTranslatorRoster, safemode \"%s\", disable_user_addons \"%s\"\n",
		safeMode, disableUserAddOns);
	set_options(safeMode, disableUserAddOns);

	BTranslatorRoster* roster = new BTranslatorRoster;
	roster->AddTranslators(NULL);

	translator_id* translators = NULL;
	int32 count = 0;
	roster->GetAllTranslators(&translators, &count);
	delete[] translators;
	delete roster;

	printf("    %" B_PRId32 " translators\n", count);
	check(count > 0, "the system translators are loaded");
	check_buffer_sizes();
}


int
main()
{
	// make sure that the non-packaged add-on folders exist, so that the test
	// can tell which of them are used
	const directory_which folders[] = {
		B_USER_NONPACKAGED_ADDONS_DIRECTORY,
		B_SYSTEM_NONPACKAGED_ADDONS_DIRECTORY,
	};
	for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
		BPath path;
		if (find_directory(folders[i], &path, true) == B_OK)
			mkdir(path.Path(), 0755);
	}

	// The two options are read one after the other, so the value of the
	// first must not limit the second.
	test_add_on_monitor("false", "false", true, true);
	test_add_on_monitor("false", "true", false, true);
	test_add_on_monitor("true", "true", false, false);
	test_add_on_monitor("true", "a value longer than the 32 byte buffer",
		false, false);

	test_translator_roster("off", "true");
	test_translator_roster("true", "false");

	if (sFailures != 0) {
		printf("%d CHECK(S) FAILED\n", sFailures);
		return 1;
	}
	printf("ALL CHECKS PASSED\n");
	return 0;
}
