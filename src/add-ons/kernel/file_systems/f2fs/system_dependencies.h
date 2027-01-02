/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYSTEM_DEPENDENCIES_H
#define _SYSTEM_DEPENDENCIES_H


#ifdef FS_SHELL

// This needs to be included before the fs_shell wrapper
#include <stddef.h>

#include "fssh_api_wrapper.h"
#include "fssh_auto_deleter.h"
#include "fssh_kernel_priv.h"

#ifndef B_COUNT_OF
#	define B_COUNT_OF(a)	(sizeof(a) / sizeof(a[0]))
#endif

#else	// !FS_SHELL

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <new>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <AutoDeleter.h>
#include <ByteOrder.h>
#include <Drivers.h>
#include <fs_cache.h>
#include <fs_info.h>
#include <fs_interface.h>
#include <fs_volume.h>
#include <io_requests.h>
#include <KernelExport.h>
#include <NodeMonitor.h>
#include <real_time_clock.h>
#include <SupportDefs.h>
#include <TypeConstants.h>

#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <util/convertutf.h>

#include "IORequest.h"

#endif	// !FS_SHELL


#endif	// _SYSTEM_DEPENDENCIES_H
