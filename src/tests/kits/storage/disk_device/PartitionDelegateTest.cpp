/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the partition delegates that BDiskDevice::PrepareModifications()
	creates: that they don't leak their partition handles and disk system
	add-ons, and that Uninitialize() works on a device and on a partition
	that was not prepared.

	The device is a file registered as a virtual disk device. Nothing is
	written to it: every change stays in the shadow partitions and is
	cancelled.

	The program replaces the global operator new and delete to count the
	objects that are alive, in the libraries and add-ons it loads, too.
*/


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <DiskDevice.h>
#include <DiskDeviceRoster.h>
#include <DiskSystem.h>
#include <File.h>
#include <FindDirectory.h>
#include <Partition.h>
#include <Path.h>


static int32 sLiveObjects = 0;


void*
operator new(size_t size)
{
	void* pointer = malloc(size);
	if (pointer == NULL)
		throw std::bad_alloc();
	atomic_add(&sLiveObjects, 1);
	return pointer;
}


void*
operator new(size_t size, const std::nothrow_t&) throw()
{
	void* pointer = malloc(size);
	if (pointer != NULL)
		atomic_add(&sLiveObjects, 1);
	return pointer;
}


void*
operator new[](size_t size)
{
	return operator new(size);
}


void*
operator new[](size_t size, const std::nothrow_t& nothrow) throw()
{
	return operator new(size, nothrow);
}


void
operator delete(void* pointer) throw()
{
	if (pointer != NULL)
		atomic_add(&sLiveObjects, -1);
	free(pointer);
}


void
operator delete(void* pointer, size_t) throw()
{
	operator delete(pointer);
}


void
operator delete[](void* pointer) throw()
{
	operator delete(pointer);
}


void
operator delete[](void* pointer, size_t) throw()
{
	operator delete(pointer);
}


static const off_t kImageSize = 16 * 1024 * 1024;
static const int32 kCycles = 100;
static const char* kFileSystem = "Be File System";

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("  %s: %s\n", what, condition ? "ok" : "FAILED");
	if (!condition)
		sFailures++;
}


/*!	Prepares the device, initializes it with BFS (in the shadow only), and
	cancels. When \a uninitialize is true, it is uninitialized again before
	cancelling.
*/
static status_t
prepare_and_cancel(partition_id id, bool initialize, bool uninitialize)
{
	BDiskDeviceRoster roster;
	BDiskDevice device;
	status_t error = roster.GetDeviceWithID(id, &device);
	if (error != B_OK)
		return error;

	error = device.PrepareModifications();
	if (error != B_OK)
		return error;

	if (initialize)
		error = device.Initialize(kFileSystem, "test", NULL);
	if (error == B_OK && uninitialize)
		error = device.Uninitialize();

	status_t cancelError = device.CancelModifications();
	return error != B_OK ? error : cancelError;
}


static void
test_no_leak(partition_id id, const char* name, bool initialize)
{
	printf("%s, %" B_PRId32 " times\n", name, kCycles);

	// let everything that is only allocated once be allocated
	status_t error = B_OK;
	for (int32 i = 0; i < 5 && error == B_OK; i++)
		error = prepare_and_cancel(id, initialize, false);

	int32 liveBefore = sLiveObjects;
	for (int32 i = 0; i < kCycles && error == B_OK; i++)
		error = prepare_and_cancel(id, initialize, false);
	int32 leaked = sLiveObjects - liveBefore;

	printf("  result: %s, objects leaked: %" B_PRId32 "\n", strerror(error),
		leaked);
	check(error == B_OK, "every cycle succeeded");
	check(leaked == 0, "no objects leaked");
}


static bool
should_run(int argc, const char* const* argv, const char* name)
{
	if (argc < 2)
		return true;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], name) == 0)
			return true;
	}
	return false;
}


/*!	Arguments, if any, are the names of the tests to run: leak,
	uninitialize-device, uninitialize-unprepared.
*/
int
main(int argc, const char* const* argv)
{
	// a test can crash, so show what ran before
	setvbuf(stdout, NULL, _IOLBF, 0);

	BPath path;
	if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &path) != B_OK
		|| path.Append("partition-delegate-test.image") != B_OK) {
		printf("no temporary directory\n");
		return 1;
	}

	BFile file(path.Path(), B_CREATE_FILE | B_ERASE_FILE | B_READ_WRITE);
	if (file.InitCheck() != B_OK || file.SetSize(kImageSize) != B_OK) {
		printf("can't create %s\n", path.Path());
		return 1;
	}
	file.Unset();

	BDiskDeviceRoster roster;
	partition_id id = roster.RegisterFileDevice(path.Path());
	if (id < 0) {
		printf("can't register %s: %s\n", path.Path(), strerror(id));
		return 1;
	}

	if (should_run(argc, argv, "leak")) {
		test_no_leak(id, "prepare and cancel", false);
		test_no_leak(id, "prepare, initialize and cancel", true);
	}

	if (should_run(argc, argv, "uninitialize-device")) {
		printf("uninitialize the device\n");
		check(prepare_and_cancel(id, true, true) == B_OK, "succeeded");
	}

	if (should_run(argc, argv, "uninitialize-unprepared")) {
		printf("uninitialize a partition that was not prepared\n");
		BDiskDevice device;
		status_t error = roster.GetDeviceWithID(id, &device);
		if (error == B_OK)
			error = device.Uninitialize();
		check(error == B_NO_INIT, "B_NO_INIT");
	}

	roster.UnregisterFileDevice(id);
	BEntry(path.Path()).Remove();

	if (sFailures != 0) {
		printf("%d CHECK(S) FAILED\n", sFailures);
		return 1;
	}
	printf("ALL CHECKS PASSED\n");
	return 0;
}
