/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT license.
 */


#include <string.h>


/* ARM EABI run-time helpers, emitted by some compilers instead of memcpy() */

void
__aeabi_memcpy(void* dest, const void* source, size_t count)
{
	memcpy(dest, source, count);
}


void
__aeabi_memcpy4(void* dest, const void* source, size_t count)
{
	memcpy(dest, source, count);
}


void
__aeabi_memcpy8(void* dest, const void* source, size_t count)
{
	memcpy(dest, source, count);
}
