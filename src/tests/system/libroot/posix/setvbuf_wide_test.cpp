/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Wide output after setvbuf() must not get lost (#13544): a wide stream
	that is unbuffered, or has a buffer of only a few bytes, must write
	everything, whether setvbuf() came before or after the first output.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>


static int
check(int mode, size_t size, int setFirst, const char* name, int closeIt)
{
	char path[] = "/tmp/setvbuf_wide_test.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0)
		return 1;
	close(fd);

	static char userBuffer[BUFSIZ];
	FILE* file = fopen(path, "w");
	if (setFirst)
		setvbuf(file, size < BUFSIZ ? userBuffer : NULL, mode, size);
	fwprintf(file, L"hello\n");
	if (!setFirst)
		setvbuf(file, size < BUFSIZ ? userBuffer : NULL, mode, size);
	fwprintf(file, L"goodbye\n");
	if (closeIt)
		fclose(file);
	else
		fflush(file);

	char buffer[64] = {0};
	FILE* in = fopen(path, "r");
	size_t length = fread(buffer, 1, sizeof(buffer) - 1, in);
	fclose(in);
	unlink(path);
	if (!closeIt)
		fclose(file);

	int ok = length == 14 && strcmp(buffer, "hello\ngoodbye\n") == 0;
	printf("%s %s the first output, %s: %s\n", name,
		setFirst ? "before" : "after", closeIt ? "fclose" : "fflush",
		ok ? "all written" : "output lost");
	return ok ? 0 : 1;
}


int
main()
{
	int failures = 0;
	for (int setFirst = 0; setFirst < 2; setFirst++) {
		failures += check(_IONBF, 0, setFirst, "_IONBF", 1);
		failures += check(_IONBF, 0, setFirst, "_IONBF", 0);
		failures += check(_IOFBF, 4, setFirst, "_IOFBF 4 bytes", 1);
		failures += check(_IOLBF, BUFSIZ, setFirst, "_IOLBF", 1);
		failures += check(_IOFBF, BUFSIZ, setFirst, "_IOFBF", 1);
	}

	if (failures != 0) {
		printf("FAIL: %d\n", failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
