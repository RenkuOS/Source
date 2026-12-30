/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that BKey clears its secret before freeing it, and that the
	BPasswordKey copy constructor copies the key.

	free() is replaced here to look at the buffer the key frees: libbe's
	calls to it come to this one first.
*/


#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include <Key.h>


typedef void (*free_function)(void*);

static free_function sRealFree = NULL;
static const void* sWatched = NULL;
static size_t sWatchedLength = 0;
static bool sWatchedFreed = false;
static bool sWatchedCleared = false;
static bool sFailed = false;


extern "C" void
free(void* pointer)
{
	if (pointer != NULL && pointer == sWatched) {
		sWatchedFreed = true;
		sWatchedCleared = true;
		for (size_t i = 0; i < sWatchedLength; i++) {
			if (((const char*)pointer)[i] != 0)
				sWatchedCleared = false;
		}
		sWatched = NULL;
	}

	// before main() sets sRealFree, the little that is freed leaks
	if (sRealFree != NULL)
		sRealFree(pointer);
}


static void
watch(const BKey& key)
{
	sWatched = key.Data();
	sWatchedLength = key.DataLength();
	sWatchedFreed = false;
	sWatchedCleared = false;
}


static void
check(bool condition, const char* what)
{
	printf("%s: %s\n", condition ? "ok" : "FAILED", what);
	if (!condition)
		sFailed = true;
}


int
main()
{
	sRealFree = (free_function)dlsym(RTLD_NEXT, "free");
	if (sRealFree == NULL) {
		printf("FAILED: no free() to forward to\n");
		return 1;
	}

	const char* secret = "correct horse battery staple";

	{
		BPasswordKey key(secret, B_KEY_PURPOSE_GENERIC, "test");
		watch(key);
		key.SetPassword("another password");
		check(sWatchedFreed, "SetPassword() frees the old secret");
		check(sWatchedCleared, "SetPassword() clears the old secret first");

		watch(key);
	}
	check(sWatchedFreed, "~BKey() frees the secret");
	check(sWatchedCleared, "~BKey() clears the secret first");

	BPasswordKey original(secret, B_KEY_PURPOSE_WEB, "identifier",
		"secondary");
	BPasswordKey copy(original);
	check(copy.Password() != NULL && strcmp(copy.Password(), secret) == 0,
		"BPasswordKey copy has the password");
	check(copy.Purpose() == B_KEY_PURPOSE_WEB
		&& strcmp(copy.Identifier(), "identifier") == 0
		&& strcmp(copy.SecondaryIdentifier(), "secondary") == 0,
		"BPasswordKey copy has the purpose and identifiers");
	check(copy == original, "BPasswordKey copy equals the original");

	printf("%s\n", sFailed ? "FAILED" : "PASSED");
	return sFailed ? 1 : 0;
}
