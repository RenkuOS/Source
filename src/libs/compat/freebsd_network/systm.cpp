/*
 * Copyright 2012, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2018, Haiku, Inc.
 * All rights reserved. Distributed under the terms of the MIT License.
 */

#include <kernel.h>
#include <thread.h>

extern "C" {
#include <compat/sys/systm.h>
#include <compat/sys/kernel.h>
}


int
_pause(const char* waitMessage, int timeout)
{
	KASSERT(timeout != 0, ("pause: timeout required"));
	return snooze(TICKS_2_USEC(timeout));
}


void
critical_enter(void)
{
	thread_pin_to_current_cpu(thread_get_current_thread());
}


void
critical_exit(void)
{
	thread_unpin_from_current_cpu(thread_get_current_thread());
}


void
freeenv(char *env)
{
}


char *
getenv(const char *name)
{
	return NULL;
}


char *
kern_getenv(const char *name)
{
	return NULL;
}



/*!	Copies from a user buffer whose address came from the caller of an ioctl.
	user_memcpy() only refuses ranges that cross into the kernel, so a request
	could otherwise make the driver read from or write to kernel memory of its
	choosing. Callers holding a kernel buffer must use memcpy() instead.
*/
int
copyin(const void* userAddress, void* kernelAddress, size_t length)
{
	if (length == 0)
		return 0;
	if (!is_user_address_range(userAddress, length))
		return EFAULT;
	if (user_memcpy(kernelAddress, userAddress, length) != B_OK)
		return EFAULT;
	return 0;
}


int
copyout(const void* kernelAddress, void* userAddress, size_t length)
{
	if (length == 0)
		return 0;
	if (!is_user_address_range(userAddress, length))
		return EFAULT;
	if (user_memcpy(userAddress, kernelAddress, length) != B_OK)
		return EFAULT;
	return 0;
}
