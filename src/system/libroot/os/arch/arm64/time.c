/* 
 * Copyright 2006, Ingo Weinhold <bonefish@cs.tu-berlin.de>.
 * Distributed under the terms of the MIT License.
 */

#include <OS.h>

#include <arch_cpu.h>
#include <arm64_system_time.h>
#include <libroot_private.h>
#include <real_time_data.h>


void
__arch_init_time(struct real_time_data *data, bool setDefaults)
{
	// A copy, so system_time() needn't follow a pointer into the commpage.
	__arm64_system_time_conversion = data->arch_data.system_time_conversion;
}


bigtime_t
__arch_get_system_time_offset(struct real_time_data *data)
{
	return data->arch_data.system_time_offset;
}
