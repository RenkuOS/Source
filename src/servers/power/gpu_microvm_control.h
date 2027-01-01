/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _GPU_MICROVM_CONTROL_H
#define _GPU_MICROVM_CONTROL_H


#include <OS.h>


struct GpuMicrovmHandle {
	team_id		pid;
	bigtime_t	start_time;
	bool		s3_suspended;

	GpuMicrovmHandle()
		:
		pid(-1),
		start_time(0),
		s3_suspended(false)
	{
	}
};


bool	power_suspend_gpu_microvm_s3(GpuMicrovmHandle* _handle);
bool	power_pause_gpu_microvm(GpuMicrovmHandle* _handle);
void	power_resume_gpu_microvm(const GpuMicrovmHandle* handle);


#endif	// _GPU_MICROVM_CONTROL_H
