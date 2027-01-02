/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef MPS_HAIKU_H
#define MPS_HAIKU_H


/*!	Includes FreeBSD's MPI 2.0 headers, which are kept unchanged. Without
	__FreeBSD__, mpi2_type.h makes U32 an unsigned long, which is 64 bits
	on x86_64: the basic types are defined here instead, and the structure
	sizes the driver relies on are checked below.
*/

#include <stddef.h>
#include <stdint.h>


#define MPI_TYPE_H

typedef int8_t		S8;
typedef uint8_t		U8;
typedef int16_t		S16;
typedef uint16_t	U16;
typedef int32_t		S32;
typedef uint32_t	U32;

typedef struct _S64 {
	U32	Low;
	S32	High;
} S64;

typedef struct _U64 {
	U32	Low;
	U32	High;
} U64;

#include "mpi/mpi2_type.h"
#include "mpi/mpi2.h"
#include "mpi/mpi2_ioc.h"
#include "mpi/mpi2_cnfg.h"
#include "mpi/mpi2_init.h"
#include "mpi/mpi2_raid.h"
#include "mpi/mpi2_sas.h"


// gcc 2.95 has no static_assert.
#define MPS_CHECK(name, condition) \
	typedef char mps_check_##name[(condition) ? 1 : -1]

MPS_CHECK(u32, sizeof(U32) == 4);
MPS_CHECK(u64, sizeof(U64) == 8);
MPS_CHECK(sge_simple64, sizeof(MPI2_SGE_SIMPLE64) == 12);
MPS_CHECK(sge_chain64, sizeof(MPI2_SGE_CHAIN64) == 12);
MPS_CHECK(reply_descriptor, sizeof(MPI2_REPLY_DESCRIPTORS_UNION) == 8);
MPS_CHECK(request_descriptor, sizeof(MPI2_REQUEST_DESCRIPTOR_UNION) == 8);
MPS_CHECK(ioc_facts_reply, sizeof(MPI2_IOC_FACTS_REPLY) == 64);
MPS_CHECK(scsi_io_sgl, offsetof(MPI2_SCSI_IO_REQUEST, SGL) == 96);
MPS_CHECK(event_data, offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData)
	== 0x1c);


#endif	// MPS_HAIKU_H
