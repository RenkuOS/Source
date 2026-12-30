/*
 * Copyright 2026, R5 Operating System Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_ARCH_X86_ACPI_PROCESSOR_H
#define _KERNEL_ARCH_X86_ACPI_PROCESSOR_H


#include <OS.h>


// The capability bits of the Intel "Processor Vendor-Specific ACPI"
// interface, with the names Linux uses in include/acpi/proc_cap_intel.h.
#define ACPI_PROC_CAP_P_FFH				0x0001
#define ACPI_PROC_CAP_C_C1_HALT			0x0002
#define ACPI_PROC_CAP_T_FFH				0x0004
#define ACPI_PROC_CAP_SMP_C1PT			0x0008
#define ACPI_PROC_CAP_SMP_C2C3			0x0010
#define ACPI_PROC_CAP_SMP_P_SWCOORD		0x0020
#define ACPI_PROC_CAP_SMP_C_SWCOORD		0x0040
#define ACPI_PROC_CAP_SMP_T_SWCOORD		0x0080
#define ACPI_PROC_CAP_C_C1_FFH			0x0100
#define ACPI_PROC_CAP_C_C2C3_FFH		0x0200
#define ACPI_PROC_CAP_SMP_P_HWCOORD		0x0800
	// Linux: "collaborative processor performance control"; FreeBSD
	// (ACPI_CAP_INTR_CPPC): the OS handles the CPPC/HWP notifications.
	// It is the same bit.
#define ACPI_PROC_CAP_COLLAB_PROC_PERF	0x1000


enum {
	X86_ACPI_PROCESSOR_NOT_RUN = 0,
	X86_ACPI_PROCESSOR_NO_ACPI,
	X86_ACPI_PROCESSOR_OSC,
		// every processor accepted the _OSC
	X86_ACPI_PROCESSOR_PDC,
		// an _OSC failed, so every processor got _PDC, and took it
	X86_ACPI_PROCESSOR_NOT_TOLD,
		// a CPU's processor took neither _OSC nor _PDC, or no processor
		// was found
	X86_ACPI_PROCESSOR_NO_METHODS,
		// no processor has an _OSC or a _PDC method, so the firmware has
		// nothing to be told (for example coreboot)
};


#ifdef __cplusplus
extern "C" {
#endif

void x86_acpi_processor_handshake(void);
int32 x86_acpi_processor_result(uint32* capabilities);

#ifdef __cplusplus
}
#endif


#endif	// _KERNEL_ARCH_X86_ACPI_PROCESSOR_H
