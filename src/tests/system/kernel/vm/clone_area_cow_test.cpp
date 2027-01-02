/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a clone of an area shows what is written through the area (and
	the other way around), also when the write has to copy the page first,
	because it belongs to a lower cache. That is the case for
	- a private file mapping,
	- an area that was made writable after fork().
	One test writes while the clone's page is wired for reading.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const int kPages = 4;

static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("  %s: %s\n", what, ok ? "ok" : "FAILED");
	if (!ok)
		sFailures++;
}


static volatile char*
map_private_file()
{
	char path[64];
	snprintf(path, sizeof(path), "/tmp/clone_area_cow_test_%d", getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return NULL;
	unlink(path);

	char page[B_PAGE_SIZE];
	memset(page, 'f', sizeof(page));
	for (int i = 0; i < kPages; i++) {
		if (write(fd, page, sizeof(page)) != (ssize_t)sizeof(page)) {
			close(fd);
			return NULL;
		}
	}

	void* address = mmap(NULL, kPages * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE, fd, 0);
	close(fd);
	return address == MAP_FAILED ? NULL : (volatile char*)address;
}


static volatile char*
clone(volatile char* address, area_id& _area)
{
	void* cloneAddress;
	_area = clone_area("clone", &cloneAddress, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, area_for((void*)address));
	return _area < 0 ? NULL : (volatile char*)cloneAddress;
}


static bool
all_pages_are(volatile char* address, char value)
{
	for (int i = 0; i < kPages; i++) {
		if (address[i * B_PAGE_SIZE] != value)
			return false;
	}
	return true;
}


static void
fill(volatile char* address, char value)
{
	for (int i = 0; i < kPages; i++)
		address[i * B_PAGE_SIZE] = value;
}


static void
test_private_file()
{
	printf("private file mapping:\n");

	for (int writeClone = 0; writeClone < 2; writeClone++) {
		volatile char* original = map_private_file();
		area_id area = -1;
		volatile char* copy = original != NULL ? clone(original, area) : NULL;
		if (copy == NULL) {
			check(false, "set up");
			return;
		}

		// map the pages of the file in both areas
		check(all_pages_are(original, 'f') && all_pages_are(copy, 'f'),
			"both show the file");

		fill(writeClone ? copy : original, 'w');
		check(all_pages_are(original, 'w') && all_pages_are(copy, 'w'),
			writeClone ? "both show what was written to the clone"
				: "both show what was written to the area");

		delete_area(area);
		munmap((void*)original, kPages * B_PAGE_SIZE);
	}
}


/*!	fork() leaves the cache of a read-only area shared with the child's. The
	first write after the area was made writable copies the page.
*/
static void
test_fork()
{
	printf("area made writable after fork():\n");

	void* address;
	area_id original = create_area("original", &address, B_ANY_ADDRESS,
		kPages * B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (original < 0) {
		check(false, "create_area()");
		return;
	}
	volatile char* pages = (volatile char*)address;
	fill(pages, 'a');
	set_area_protection(original, B_READ_AREA);

	int childMayCheck[2];
	if (pipe(childMayCheck) != 0) {
		check(false, "pipe()");
		return;
	}

	pid_t child = fork();
	if (child == 0) {
		char byte;
		close(childMayCheck[1]);
		read(childMayCheck[0], &byte, 1);
		_exit(all_pages_are(pages, 'a') ? 0 : 1);
	}
	close(childMayCheck[0]);

	set_area_protection(original, B_READ_AREA | B_WRITE_AREA);
	area_id area;
	volatile char* copy = clone(pages, area);
	if (copy != NULL) {
		check(all_pages_are(pages, 'a') && all_pages_are(copy, 'a'),
			"both show the same");
		fill(pages, 'w');
		check(all_pages_are(pages, 'w') && all_pages_are(copy, 'w'),
			"both show what was written");
	} else
		check(false, "clone_area()");

	// When the child is gone, the cache both had in common is merged into the
	// area's. The kernel used to panic then, if the clone still had one of the
	// old pages mapped.
	close(childMayCheck[1]);
	int status = -1;
	waitpid(child, &status, 0);
	check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"the child doesn't see it");
	if (copy != NULL) {
		check(all_pages_are(pages, 'w') && all_pages_are(copy, 'w'),
			"both still show it without the child");
		delete_area(area);
	}
	delete_area(original);
}


struct Writer {
	volatile char*	address;
	bool volatile	quit;
	int32			started;
	int32			finished;
};


static status_t
write_file(void* data)
{
	// writing to a raw device or an uncached file wires the pages for reading
	Writer* writer = (Writer*)data;
	char path[64];
	snprintf(path, sizeof(path), "/tmp/clone_area_cow_out_%d", getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_NOCACHE, 0600);
	if (fd < 0)
		return errno;
	unlink(path);

	const ssize_t size = kPages * B_PAGE_SIZE;
	status_t status = B_OK;
	while (status == B_OK && !writer->quit) {
		atomic_add(&writer->started, 1);
		ssize_t written = pwrite(fd, (void*)writer->address, size, 0);
		if (written != size)
			status = written < 0 ? errno : B_IO_ERROR;
		atomic_add(&writer->finished, 1);
	}
	close(fd);
	return status;
}


static void
test_wired()
{
	printf("clone in use by a file system:\n");

	bool ok = true;
	bool written = true;
	int inUse = 0;
	for (int i = 0; i < 200 && ok && written; i++) {
		volatile char* original = map_private_file();
		area_id area = -1;
		volatile char* copy = original != NULL ? clone(original, area) : NULL;
		if (copy == NULL) {
			check(false, "set up");
			return;
		}

		all_pages_are(original, 'f');
		all_pages_are(copy, 'f');

		Writer writer = { copy, false, 0, 0 };
		thread_id thread = spawn_thread(&write_file, "writer",
			B_NORMAL_PRIORITY, &writer);
		resume_thread(thread);
		snooze(i * 10);
		// the same write() to the file goes on before and after the first page
		// is changed
		int32 finished = atomic_get(&writer.finished);
		bool writing = atomic_get(&writer.started) > finished;
		original[0] = 'w';
		if (writing && atomic_get(&writer.finished) == finished)
			inUse++;
		fill(original, 'w');
		ok = all_pages_are(original, 'w') && all_pages_are(copy, 'w');
		writer.quit = true;
		status_t result;
		wait_for_thread(thread, &result);
		written = result == B_OK;

		delete_area(area);
		munmap((void*)original, kPages * B_PAGE_SIZE);
	}
	check(ok, "both show what was written");
	check(written, "the file system could write");
	printf("  in use when written to: %d of 200 times\n", inUse);
	check(inUse > 0, "in use at least once");
}


int
main()
{
	test_private_file();
	test_fork();
	test_wired();

	printf(sFailures == 0 ? "All tests passed.\n" : "%d checks FAILED.\n",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
