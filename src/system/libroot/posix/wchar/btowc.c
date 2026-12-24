/*
** Copyright 2011, Oliver Tappe, zooey@hirschkaefer.de. All rights reserved.
** Distributed under the terms of the MIT License.
*/

#include <pthread.h>

#include <wchar_private.h>


wint_t
__btowc(int c)
{
	static mbstate_t internalMbState;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	char character = (char)c;
	wchar_t wc;
	int byteCount;

	if (c == EOF)
		return WEOF;

	if (c == '\0')
		return L'\0';

	pthread_mutex_lock(&lock);
	byteCount = __mbrtowc(&wc, &character, 1, &internalMbState);
	pthread_mutex_unlock(&lock);

	if (byteCount != 1)
		return WEOF;

	return wc;
}


B_DEFINE_WEAK_ALIAS(__btowc, btowc);
