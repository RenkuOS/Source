/*
 * Copyright 2026, Alan Shearer, <sakison@gmail.com>.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	The runtime_loader follows a symlink to a library itself, to find out where
	the library is. This loads a library through a relative link that fits into
	a path together with the directory of the link, and through one that is too
	long for that. The second one must not be found, but must not crash either.
*/


#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <image.h>


static const char* const kLibrary = "libbsd.so";
static const char* const kLink = "liblong_link_test.so";
static const size_t kNameLength = 240;

static const int kNotLoaded = 3;


static bool
find_library(char* path, size_t size)
{
	if (dlopen(kLibrary, RTLD_LAZY) == NULL)
		return false;

	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		const char* leaf = strrchr(info.name, '/');
		if (leaf != NULL && strcmp(leaf + 1, kLibrary) == 0)
			return strlcpy(path, info.name, size) < size;
	}
	return false;
}


/*!	Starts this program again, which then loads the link. Returns its exit
	status, or 1000 plus the signal that killed it.
*/
static int
load_link(const char* program, const char* directory)
{
	pid_t child = fork();
	if (child < 0)
		return -1;
	if (child == 0) {
		// the usual directories, too, since the program needs its libraries
		const char* paths = getenv("LIBRARY_PATH");
		char value[4 * PATH_MAX];
		snprintf(value, sizeof(value), "%s:%s", directory,
			paths != NULL ? paths : "%A/lib:/boot/system/lib");
		setenv("LIBRARY_PATH", value, 1);
		execl(program, program, "load", (char*)NULL);
		_exit(127);
	}

	int status;
	if (waitpid(child, &status, 0) != child)
		return -1;
	if (WIFSIGNALED(status))
		return 1000 + WTERMSIG(status);
	return WEXITSTATUS(status);
}


static bool
test_link(const char* program, const char* directory, const char* library,
	size_t length, int expected)
{
	// up to the root directory, and from there to the library
	char tail[PATH_MAX] = "";
	for (const char* c = directory; *c != '\0'; c++) {
		if (*c == '/')
			strlcat(tail, "../", sizeof(tail));
	}
	strlcat(tail, library + 1, sizeof(tail));

	// "./" in front makes it as long as needed
	char target[PATH_MAX] = "";
	while (strlen(target) + strlen(tail) < length)
		strlcat(target, "./", sizeof(target));
	strlcat(target, tail, sizeof(target));

	char link[PATH_MAX];
	snprintf(link, sizeof(link), "%s/%s", directory, kLink);
	unlink(link);
	if (symlink(target, link) != 0) {
		perror("symlink");
		return false;
	}

	int result = load_link(program, directory);
	unlink(link);

	printf("directory of %d bytes, link of %d bytes: ", (int)strlen(directory),
		(int)strlen(target));
	if (result >= 1000)
		printf("killed by signal %d", result - 1000);
	else if (result == 0)
		printf("loaded");
	else if (result == kNotLoaded)
		printf("not loaded");
	else
		printf("exit status %d", result);
	printf(result == expected ? ", ok\n" : ", WRONG\n");
	return result == expected;
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "load") == 0) {
		// a crash must end the program instead of waiting for the debugger
		disable_debugger(1);
		return dlopen(kLink, RTLD_LAZY) != NULL ? 0 : kNotLoaded;
	}

	char program[PATH_MAX];
	char library[PATH_MAX];
	if (realpath(argv[0], program) == NULL
		|| !find_library(library, sizeof(library))) {
		fprintf(stderr, "could not find the program or %s\n", kLibrary);
		return 1;
	}

	// two directories with long names
	char base[PATH_MAX];
	char resolved[PATH_MAX];
	strlcpy(base, "/tmp/long_link_test_XXXXXX", sizeof(base));
	if (mkdtemp(base) == NULL || realpath(base, resolved) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	char name[kNameLength + 1];
	memset(name, 'd', kNameLength);
	name[kNameLength] = '\0';
	char middle[PATH_MAX];
	char directory[PATH_MAX];
	snprintf(middle, sizeof(middle), "%s/%s", resolved, name);
	snprintf(directory, sizeof(directory), "%s/%s", middle, name);
	bool ok = mkdir(middle, 0755) == 0 && mkdir(directory, 0755) == 0;
	if (!ok)
		perror("mkdir");

	if (ok) {
		ok = test_link(program, directory, library, 300, 0);
		ok = test_link(program, directory, library, 1000, kNotLoaded) && ok;
	}

	rmdir(directory);
	rmdir(middle);
	rmdir(resolved);

	printf(ok ? "PASS\n" : "FAIL\n");
	return ok ? 0 : 1;
}
