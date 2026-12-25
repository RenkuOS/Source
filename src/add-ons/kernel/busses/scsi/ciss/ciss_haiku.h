/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef CISS_HAIKU_H
#define CISS_HAIKU_H


/*!	What FreeBSD's cissreg.h needs and RenkuOS does not provide. cissreg.h is
	kept unchanged; its register macros read and write through
	sc->ciss_regs_btag and sc->ciss_regs_bhandle, which here are unused and
	the mapped register window.
*/

#include <stdint.h>
#include <sys/types.h>

#ifndef __packed
#	define __packed __attribute__((packed))
#endif

#define bus_space_read_4(tag, handle, offset) \
	(*(volatile uint32 *)((handle) + (offset)))
#define bus_space_write_4(tag, handle, offset, value) \
	(*(volatile uint32 *)((handle) + (offset)) = (value))

// cissreg.h puts its register definitions under _KERNEL.
#ifndef _KERNEL
#	define _KERNEL
#	define CISS_HAIKU_DEFINED_KERNEL
#endif
// cissreg.h is C: struct ciss_notify has a field named "class".
#define class notify_class
#include "cissreg.h"
#undef class
#ifdef CISS_HAIKU_DEFINED_KERNEL
#	undef _KERNEL
#	undef CISS_HAIKU_DEFINED_KERNEL
#endif


#endif	// CISS_HAIKU_H
