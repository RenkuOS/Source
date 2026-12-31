/*
 * Copyright 2009, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef POSIX_ERROR_MAPPER_H
#define POSIX_ERROR_MAPPER_H

#include <dlfcn.h>
#include <errno.h>

#include <Errors.h>


// Calls the function before the constructors of the program. Priorities up to
// 100 are reserved for the system.
#if __GNUC__ >= 4
#	pragma GCC diagnostic ignored "-Wprio-ctor-dtor"
#	define CALL_EARLY(function)										\
static void function() __attribute__((constructor(100)));
#else
	// GCC 2 has no priorities for functions, but the linker sorts the sections.
#	define CALL_EARLY(function)										\
static void function();												\
static void (*sCall_##function)()									\
	__attribute__((section(".ctors.65435"), unused)) = function;
#endif

// Look up the real function early, not when the wrapper is first called: the
// runtime loader holds its lock while it runs the constructors, so dlsym()
// would block in a thread that was started by one of them. The constructor may
// be waiting for that thread, or for a mutex it holds.
// The lookup in get_real_*() is a fallback for calls that are even earlier. The
// static variable must not be initialized with dlsym(): the compiler would
// guard that with a lock, which can deadlock with the one of the runtime
// loader.
#define REAL_FUNCTION(returnValue, function, parameters)			\
typedef returnValue (*function##_type)parameters;					\
static function##_type volatile sCached_##function;					\
static inline function##_type										\
get_real_##function()												\
{																	\
	function##_type real = sCached_##function;						\
	if (real == NULL) {												\
		real = (function##_type)dlsym(RTLD_DEFAULT, #function);		\
		sCached_##function = real;									\
	}																\
	return real;													\
}																	\
CALL_EARLY(init_real_##function)									\
static void															\
init_real_##function()												\
{																	\
	get_real_##function();											\
}

#define HIDDEN_FUNCTION(function)	asm volatile(".hidden " #function)

#define WRAPPER_FUNCTION(returnValue, function, parameters, body)	\
REAL_FUNCTION(returnValue, function, parameters)					\
returnValue function parameters										\
{																	\
	HIDDEN_FUNCTION(function);										\
	function##_type sReal_##function = get_real_##function();		\
	body															\
}

#endif	// POSIX_ERROR_MAPPER_H
