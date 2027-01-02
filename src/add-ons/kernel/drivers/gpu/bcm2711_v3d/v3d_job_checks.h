/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef V3D_JOB_CHECKS_H
#define V3D_JOB_CHECKS_H


/*!	Checks of submit requests before they are queued, as plain functions on
	the request structures. Header only, so that the host test
	(src/tests/add-ons/kernel/drivers/bcm2711_v3d) runs the same code.

	A job that can never complete (an empty render list, say) would hold
	the queue until the hang timeout and then cost a reset of the core, so
	such requests are refused here.
*/


#include <graphics/v3d/v3d_drm.h>


static const uint32 kV3dMaxJobBuffers = 4096;
static const uint32 kV3dMaxOverflowBytes = 64u << 20;
	// binner overflow memory a control list job may get in all


/*!	A control list job: an optional binner list, then a render list. */
static inline status_t
v3d_check_cl(const drm_v3d_submit_cl& request)
{
	if ((request.flags & ~(uint32)(DRM_V3D_SUBMIT_CL_FLUSH_CACHE
			| DRM_V3D_SUBMIT_EXTENSION)) != 0
		|| request.bo_handle_count > kV3dMaxJobBuffers
		|| request.pad != 0) {
		return B_BAD_VALUE;
	}
	// a binner list is either absent or runs forward
	if (request.bcl_end < request.bcl_start)
		return B_BAD_VALUE;
	// the render list is what signals the end of the job
	if (request.rcl_end <= request.rcl_start)
		return B_BAD_VALUE;
	return B_OK;
}


/*!	A TFU job: only the flags are checked. The image fields are the
	hardware's to interpret; addresses outside the job's buffers are not
	refused (see the isolation note in v3d_haiku.h).
*/
static inline status_t
v3d_check_tfu(const drm_v3d_submit_tfu& request)
{
	if ((request.flags & ~(uint32)DRM_V3D_SUBMIT_EXTENSION) != 0)
		return B_BAD_VALUE;
	return B_OK;
}


static inline status_t
v3d_check_csd(const drm_v3d_submit_csd& request)
{
	if ((request.flags & ~(uint32)DRM_V3D_SUBMIT_EXTENSION) != 0
		|| request.bo_handle_count > kV3dMaxJobBuffers
		|| request.pad != 0) {
		return B_BAD_VALUE;
	}
	return B_OK;
}


/*!	Whether a compute job dispatches anything: the workgroup counts are in
	the upper 16 bits of the first three configuration words, and the
	hardware would take a count of 0 as 65536.
*/
static inline bool
v3d_csd_has_work(const drm_v3d_submit_csd& request)
{
	return (request.cfg[0] >> 16) != 0 && (request.cfg[1] >> 16) != 0
		&& (request.cfg[2] >> 16) != 0;
}


/*!	Whether a control list job that has \a allocated bytes of binner
	overflow memory may get \a more.
*/
static inline bool
v3d_overflow_fits(size_t allocated, size_t more)
{
	return more <= kV3dMaxOverflowBytes
		&& allocated <= kV3dMaxOverflowBytes - more;
}


#endif	// V3D_JOB_CHECKS_H
