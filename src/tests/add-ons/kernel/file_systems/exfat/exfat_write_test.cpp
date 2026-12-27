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
#include <time.h>
#include <unistd.h>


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
	int fd = open("moving", O_CREAT | O_WRONLY, 0644);
	pthread_t thread;
	sStop = false;
	pthread_create(&thread, NULL, keep_renaming, NULL);
	int failed = 0;
	time_t end = time(NULL) + 5;
	for (int i = 0; time(NULL) < end; i++) {
		if (pwrite(fd, "data", 4, i * 4) != 4 || fsync(fd) != 0)
			failed++;
	}
	sStop = true;
	pthread_join(thread, NULL);
	close(fd);
	printf("  %d writes failed\n", failed);
	check(failed == 0, "write to a file while it is renamed");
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
	test_removed_folder();
	free(expected);

	printf("%s\n", sFailed ? "SOME TESTS FAILED" : "ALL TESTS PASSED");
	return sFailed ? 1 : 0;
}
