/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests of the exFAT write support that a shell script cannot do.
	Usage: exfat_write_test <directory on an exFAT volume>
*/

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>


static const size_t kFileSize = 1000000;

static bool sFailed = false;
static volatile bool sStop;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "OK" : "FAIL", what);
	fflush(stdout);
	if (!ok)
		sFailed = true;
}


static bool
create_file(const char* path)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0)
		return false;
	bool ok = write(fd, path, strlen(path)) == (ssize_t)strlen(path);
	return close(fd) == 0 && ok;
}


static bool
exists(const char* path)
{
	struct stat st;
	return stat(path, &st) == 0;
}


// The names take 16 entries each, so that the folder has to grow with
// clusters of up to 128 KiB.
static void
long_name(char* path, const char* directory, int index)
{
	sprintf(path, "%s/%0200d", directory, index);
}


static void
test_move_up()
{
	const int kCount = 300;
	char from[256];
	char to[256];
	bool ok = mkdir("up", 0755) == 0 && mkdir("up/sub", 0755) == 0;
	for (int i = 0; ok && i < kCount; i++) {
		long_name(from, "up/sub", i);
		long_name(to, "up", i);
		ok = create_file(from) && rename(from, to) == 0 && exists(to);
	}
	check(ok, "move files up into a folder that has to grow");

	// the next growth must not drop what is there
	for (int i = kCount; ok && i < 2 * kCount; i++) {
		long_name(to, "up", i);
		ok = create_file(to);
	}
	int count = 0;
	DIR* directory = opendir("up");
	if (directory != NULL) {
		while (struct dirent* entry = readdir(directory)) {
			if (strlen(entry->d_name) == 200)
				count++;
		}
		closedir(directory);
	}
	check(ok && count == 2 * kCount, "all of them are still there");
}


// Compares a file with what it should contain, read from the disk.
static bool
same_on_disk(const char* path, const char* expected)
{
	char* data = (char*)malloc(kFileSize);
	int fd = open(path, O_RDONLY | O_NOCACHE);
	bool same = data != NULL && fd >= 0
		&& read(fd, data, kFileSize) == (ssize_t)kFileSize
		&& memcmp(data, expected, kFileSize) == 0;
	close(fd);
	free(data);
	return same;
}


static void
test_mapping(char* expected)
{
	// leave something else than zeros in the free clusters
	memset(expected, 0xaa, kFileSize);
	int fd = open("old", O_CREAT | O_RDWR, 0644);
	bool ok = write(fd, expected, kFileSize) == (ssize_t)kFileSize
		&& fsync(fd) == 0;
	close(fd);
	unlink("old");

	memset(expected, 0, kFileSize);
	fd = open("mapped", O_CREAT | O_RDWR, 0644);
	ok = ok && ftruncate(fd, kFileSize) == 0;
	char* map = (char*)mmap(NULL, kFileSize, PROT_READ | PROT_WRITE,
		MAP_SHARED, fd, 0);
	if (!ok || map == MAP_FAILED) {
		check(false, "map a file");
		return;
	}
	memset(expected + 500000, 'a', 1000);
	memset(map + 500000, 'a', 1000);
	ok = fsync(fd) == 0;

	// a write past mapped data that is not on the disk yet
	memset(expected + 700000, 'b', 100);
	memset(map + 700000, 'b', 100);
	memset(expected + 900001, 'c', 5000);
	ok = ok && pwrite(fd, expected + 900001, 5000, 900001) == 5000
		&& memcmp(map, expected, kFileSize) == 0;
	check(ok, "write to a mapped file");
	ok = fsync(fd) == 0;
	munmap(map, kFileSize);
	close(fd);
	check(ok && same_on_disk("mapped", expected),
		"what was written through a mapping is on the disk");
}


static void
test_times()
{
	struct timespec times[2];
	memset(times, 0, sizeof(times));
	times[0].tv_sec = times[1].tv_sec = 1577934246;
	int fd = open("times", O_CREAT | O_RDWR, 0644);
	bool ok = write(fd, "data", 4) == 4 && futimens(fd, times) == 0
		&& close(fd) == 0;
	struct stat st;
	check(ok && stat("times", &st) == 0 && st.st_mtime == times[1].tv_sec,
		"the time that is set before the close stays");
}


static void
test_removed_folder()
{
	bool ok = create_file("outside") && mkdir("removed", 0755) == 0
		&& chdir("removed") == 0 && rmdir("../removed") == 0;
	bool refused = open("file", O_CREAT | O_WRONLY, 0644) < 0
		&& mkdir("folder", 0755) != 0 && rename("../outside", "inside") != 0;
	check(ok && refused, "nothing is created in a removed folder");
	check(exists("../outside"), "a file is not moved into a removed folder");
	// the current folder has no parent anymore
}


static void*
move_x(void*)
{
	while (!sStop) {
		rename("tree/x", "tree/y/x");
		rename("tree/y/x", "tree/x");
	}
	return NULL;
}


static void*
move_y(void*)
{
	while (!sStop) {
		rename("tree/y", "tree/x/y");
		rename("tree/x/y", "tree/y");
	}
	return NULL;
}


static void*
move_file(void*)
{
	while (!sStop) {
		rename("tree/x/file", "tree/y/file");
		rename("tree/y/file", "tree/x/file");
	}
	return NULL;
}


static void
test_renames()
{
	bool ok = mkdir("tree", 0755) == 0 && mkdir("tree/x", 0755) == 0
		&& mkdir("tree/y", 0755) == 0 && create_file("tree/x/file");
	pthread_t threads[3];
	sStop = false;
	pthread_create(&threads[0], NULL, move_x, NULL);
	pthread_create(&threads[1], NULL, move_y, NULL);
	pthread_create(&threads[2], NULL, move_file, NULL);
	sleep(10);
	sStop = true;
	for (int i = 0; i < 3; i++)
		pthread_join(threads[i], NULL);
	// each folder can be in the other one, but not both
	bool x = exists("tree/x");
	bool y = exists("tree/y");
	ok = ok && (x || y) && (x || exists("tree/y/x"))
		&& (y || exists("tree/x/y"));
	check(ok, "renames at the same time");
}


static void*
keep_writing(void*)
{
	int fd = open("busy", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	time_t end = time(NULL) + 30;
	while (!sStop && time(NULL) < end)
		pwrite(fd, "data", 4, 0);
	close(fd);
	return NULL;
}


static void
test_sync()
{
	pthread_t thread;
	sStop = false;
	pthread_create(&thread, NULL, keep_writing, NULL);
	sleep(1);
	time_t start = time(NULL);
	sync();
	time_t took = time(NULL) - start;
	sStop = true;
	pthread_join(thread, NULL);
	printf("  sync took %d s\n", (int)took);
	check(took < 20, "sync returns while a program keeps writing");
}


// Without the file cache, the buffers of the program go to the file system.
static void
test_uncached(char* expected)
{
	for (size_t i = 0; i < kFileSize; i++)
		expected[i] = (char)(i * 7 + i / 512);
	int fd = open("uncached", O_CREAT | O_RDWR | O_NOCACHE, 0644);
	bool ok = true;
	for (size_t at = 0; at < kFileSize;) {
		size_t bytes = at % 3 == 0 ? 1001 : 70003;
		if (bytes > kFileSize - at)
			bytes = kFileSize - at;
		ok = ok && pwrite(fd, expected + at, bytes, at) == (ssize_t)bytes;
		at += bytes;
	}
	char* data = (char*)malloc(kFileSize);
	for (size_t at = 0; ok && at < kFileSize; at += 70001) {
		size_t bytes = kFileSize - at < 5003 ? kFileSize - at : 5003;
		ok = pread(fd, data, bytes, at) == (ssize_t)bytes
			&& memcmp(data, expected + at, bytes) == 0;
	}
	check(ok, "read and write without the file cache");

	// past the valid length
	ok = ftruncate(fd, 2 * kFileSize) == 0
		&& pread(fd, data, kFileSize, kFileSize + 1)
			== (ssize_t)kFileSize - 1;
	for (size_t i = 0; ok && i < kFileSize - 1; i++)
		ok = data[i] == 0;
	check(ok, "read zeros without the file cache");
	free(data);

	void* bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(pread(fd, bad, 100, 1) < 0 && pread(fd, bad, 100, kFileSize + 1) < 0
			&& pwrite(fd, bad, 100, 1) < 0,
		"a bad buffer is refused");
	close(fd);

	// a failed write must not leave a hole
	fd = open("append", O_CREAT | O_WRONLY | O_APPEND, 0644);
	struct stat st;
	ok = write(fd, "one", 3) == 3 && write(fd, bad, 100) < 0
		&& write(fd, "two", 3) == 3 && fstat(fd, &st) == 0;
	check(ok && st.st_size == 6, "append after a failed write");
	close(fd);
}


static void*
keep_renaming(void*)
{
	while (!sStop) {
		rename("moving", "moved");
		rename("moved", "moving");
	}
	return NULL;
}


static void
test_write_while_renaming()
{
	int fd = open("moving", O_CREAT | O_RDWR, 0644);
	pthread_t thread;
	sStop = false;
	pthread_create(&thread, NULL, keep_renaming, NULL);
	int failed = 0;
	time_t end = time(NULL) + 5;
	for (int i = 0; time(NULL) < end; i++) {
		if (pwrite(fd, "data", 4, i * 4) != 4 || fsync(fd) != 0)
			failed++;
	}
	printf("  %d writes failed\n", failed);
	check(failed == 0, "write to a file while it is renamed");

	// without fsync(), so that the data is only in the file cache
	const int kPages = 1000;
	int page[1024];
	int written = 0;
	int lost = 0;
	bool ok = true;
	end = time(NULL) + 10;
	while (ok && time(NULL) < end) {
		ok = ftruncate(fd, 0) == 0;
		for (int i = 0; ok && i < kPages; i++) {
			for (int k = 0; k < 1024; k++)
				page[k] = written + i + 1;
			ok = pwrite(fd, page, sizeof(page), (off_t)i * sizeof(page))
				== (ssize_t)sizeof(page);
		}
		for (int i = 0; ok && i < kPages; i++) {
			ok = pread(fd, page, sizeof(page), (off_t)i * sizeof(page))
				== (ssize_t)sizeof(page);
			if (page[0] != written + i + 1 || page[1023] != written + i + 1)
				lost++;
		}
		written += kPages;
	}
	sStop = true;
	pthread_join(thread, NULL);
	close(fd);
	printf("  %d of %d writes lost\n", lost, written);
	check(ok && lost == 0,
		"nothing is lost if a file is renamed while it grows");
}


static void
test_names()
{
	struct stat st;
	errno = 0;
	bool ok = stat("*.jpg", &st) != 0 && errno == ENOENT;
	errno = 0;
	ok = ok && stat("a:b", &st) != 0 && errno == ENOENT;
	check(ok, "a name that is not allowed is not found");
	errno = 0;
	check(open("a:b", O_CREAT | O_WRONLY, 0644) < 0 && errno == EINVAL,
		"a name that is not allowed cannot be created");
}


// Reads the rest of a folder; false if that fails.
static bool
read_rest(DIR* directory, int* count)
{
	errno = 0;
	for (*count = 0; *count < 100000; (*count)++) {
		if (readdir(directory) == NULL)
			return errno == 0;
	}
	return false;
}


static void
test_list_while_changing()
{
	int count;
	bool ok = mkdir("list", 0755) == 0 && create_file("list/first");
	DIR* directory = opendir("list");
	ok = ok && directory != NULL && read_rest(directory, &count);
	for (int i = 0; ok && i < 10; i++) {
		char path[64];
		sprintf(path, "list/another file with a longer name %d", i);
		ok = create_file(path) && read_rest(directory, &count);
	}
	check(ok, "read on at the end of a folder after a file is created");
	closedir(directory);

	// give all files a longer name while they are listed
	ok = mkdir("rename", 0755) == 0;
	char from[300];
	char to[300];
	for (int i = 0; ok && i < 50; i++) {
		sprintf(from, "rename/%d", i);
		ok = create_file(from);
	}
	directory = opendir("rename");
	errno = 0;
	count = 0;
	while (struct dirent* entry = readdir(directory)) {
		if (strlen(entry->d_name) < 4 && entry->d_name[0] != '.') {
			sprintf(from, "rename/%s", entry->d_name);
			sprintf(to, "rename/a much longer name for the file %s",
				entry->d_name);
			ok = rename(from, to) == 0 && ok;
		}
		if (++count > 100000)
			break;
		errno = 0;
	}
	int error = errno;
	closedir(directory);
	printf("  %d entries, %s\n", count, strerror(error));
	check(ok && error == 0 && count <= 100000,
		"rename the files of a folder while it is listed");
}


static void
test_deleted_file(char* expected)
{
	bool ok = mkdir("gone", 0755) == 0;
	int fd = open("gone/file", O_CREAT | O_RDWR, 0644);
	ok = ok && fd >= 0 && write(fd, "data", 4) == 4
		&& unlink("gone/file") == 0 && rmdir("gone") == 0;
	memset(expected, 'x', kFileSize);
	ok = ok && pwrite(fd, expected, kFileSize, 0) == (ssize_t)kFileSize
		&& ftruncate(fd, 300000) == 0 && ftruncate(fd, 600000) == 0;
	memset(expected + 300000, 0, 300000);
	char* data = (char*)malloc(kFileSize);
	ok = ok && pread(fd, data, kFileSize, 0) == 600000
		&& memcmp(data, expected, 600000) == 0;
	free(data);
	close(fd);
	check(ok, "write to a deleted file after its folder is gone");
}


static bigtime_t sLongest;

static void*
keep_stating(void* path)
{
	while (!sStop) {
		bigtime_t start = system_time();
		exists((const char*)path);
		sLongest = max_c(sLongest, system_time() - start);
		usleep(1000);
	}
	return NULL;
}


static void
test_large_gap()
{
	struct statvfs info;
	statvfs(".", &info);
	off_t gap = min_c((off_t)info.f_bavail * info.f_frsize / 2,
		(off_t)150000000) + 1;
	int fd = open("gap", O_CREAT | O_RDWR, 0644);
	pthread_t thread;
	sStop = false;
	sLongest = 0;
	pthread_create(&thread, NULL, keep_stating, (void*)"gap");
	bigtime_t start = system_time();
	bool ok = write(fd, "x", 1) == 1 && ftruncate(fd, gap + 1) == 0
		&& pwrite(fd, "y", 1, gap) == 1;
	bigtime_t took = system_time() - start;
	sStop = true;
	pthread_join(thread, NULL);
	printf("  gap of %d MB: %d ms, longest stat %d ms\n",
		(int)(gap / 1000000), (int)(took / 1000), (int)(sLongest / 1000));
	check(ok && (took < 200000 || sLongest < took / 2),
		"stat does not wait until a gap is zeroed");
	close(fd);
	unlink("gap");
}


static void*
touch_pages(void* map)
{
	// against the direction of the write, and at different times
	volatile char* pages = (volatile char*)map;
	usleep(rand() % 3000);
	for (int at = (int)(kFileSize - 1); at > 0; at -= 4096)
		pages[at];
	return NULL;
}


// The buffer is a mapping of the file itself. If this goes wrong, it hangs.
static void
test_uncached_from_mapping(char* expected)
{
	memset(expected, 'm', kFileSize);
	char* data = (char*)malloc(kFileSize);
	bool ok = true;
	int rounds = 0;
	for (time_t end = time(NULL) + 5; ok && time(NULL) < end; rounds++) {
		int fd = open("self", O_CREAT | O_RDWR | O_NOCACHE, 0644);
		ok = write(fd, expected, kFileSize) == (ssize_t)kFileSize;
		char* map = (char*)mmap(NULL, kFileSize, PROT_READ | PROT_WRITE,
			MAP_SHARED, fd, 0);
		if (map == MAP_FAILED) {
			ok = false;
			break;
		}
		pthread_t thread;
		pthread_create(&thread, NULL, touch_pages, map);
		ok = ok && pwrite(fd, map, kFileSize, kFileSize + 1)
			== (ssize_t)kFileSize;
		pthread_join(thread, NULL);
		ok = ok && pread(fd, data, kFileSize, kFileSize + 1)
				== (ssize_t)kFileSize
			&& memcmp(data, expected, kFileSize) == 0;
		munmap(map, kFileSize);
		close(fd);
		unlink("self");
	}
	free(data);
	printf("  %d rounds\n", rounds);
	check(ok, "write a mapping of a file to the file, without the cache");
}


static void*
keep_growing(void* name)
{
	int fd = open((const char*)name, O_WRONLY | O_APPEND);
	while (!sStop) {
		if (write(fd, "data", 4) == 4)
			fsync(fd);
	}
	close(fd);
	return NULL;
}


static void
test_lookup_while_writing()
{
	// Another case each time, so that the lookup is not answered from the
	// entry cache of the kernel. The entry is larger than a block.
	char name[201];
	memset(name, 'a', 200);
	name[200] = '\0';
	create_file(name);
	char path[201];
	strcpy(path, name);
	pthread_t thread;
	sStop = false;
	pthread_create(&thread, NULL, keep_growing, name);
	int failed = 0;
	time_t end = time(NULL) + 5;
	while (time(NULL) < end) {
		for (int i = 0; i < 200; i++)
			path[i] = rand() % 2 == 0 ? 'a' : 'A';
		if (!exists(path))
			failed++;
	}
	sStop = true;
	pthread_join(thread, NULL);
	printf("  %d lookups failed\n", failed);
	check(failed == 0, "look up a file while it is written");
}


int
main(int argc, char** argv)
{
	char* expected = (char*)malloc(kFileSize);
	if (argc != 2 || expected == NULL || chdir(argv[1]) != 0
		|| mkdir("exfat_write_test", 0755) != 0
		|| chdir("exfat_write_test") != 0) {
		fprintf(stderr, "usage: %s <directory on an exFAT volume>\n"
			"It must not have a folder exfat_write_test yet.\n", argv[0]);
		return 2;
	}

	test_move_up();
	test_mapping(expected);
	test_times();
	test_sync();
	test_renames();
	test_uncached(expected);
	test_write_while_renaming();
	test_lookup_while_writing();
	test_names();
	test_list_while_changing();
	test_deleted_file(expected);
	test_large_gap();
	test_uncached_from_mapping(expected);
	test_removed_folder();
	free(expected);

	printf("%s\n", sFailed ? "SOME TESTS FAILED" : "ALL TESTS PASSED");
	return sFailed ? 1 : 0;
}
