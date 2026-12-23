/*
 * Copyright 2026, R5 Operating System Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	The ACPI processor handshake: tell the firmware, through the processor
	_OSC (or _PDC when that fails), what the OS handles itself. The order and
	the bits follow Linux:

	- acpi_early_processor_osc() (drivers/acpi/acpi_processor.c) evaluates
	  the _OSC of every processor that is present. If one of them fails,
	  every processor gets _PDC instead (acpi_early_processor_set_pdc(),
	  drivers/acpi/processor_pdc.c), on Intel and Centaur only
	  (arch_has_acpi_pdc()).
	- The capability word is arch_acpi_set_proc_cap_bits()
	  (arch/x86/include/asm/acpi.h), including "collaborative processor
	  performance control" (bit 12) when the CPU has HWP. FreeBSD sets the
	  same bit when the CPU has HWP notifications (sys/dev/acpica/acpi_cpu.c,
	  commit 67f2a563bfca, FreeBSD PR 253288): without it, the SMM code of
	  some firmware keeps handling those notifications itself and hangs once
	  the OS enables HWP.

	It runs once, from arch_cpu_init_post_modules(), so before the cpufreq
	module may enable HWP and before the cpuidle module reads _CST. The _OSC
	and _PDC methods may load the processor SSDTs (_CST, _PSS), so this also
	comes before anything reads those.
*/


#include <arch/x86/arch_acpi_processor.h>

#include <stdlib.h>
#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>

#include <arch/x86/arch_cpu.h>
#include <arch/x86/arch_smp.h>
#include <cpu.h>
#include <smp.h>

// ACPICA's MADT types, as ioapic.cpp uses them
#include "acpi.h"


// _OSC capabilities DWORD 1 (include/linux/acpi.h)
static const uint32 kOSCQueryEnable = 0x00000001;
static const uint32 kOSCRequestError = 0x00000002;
static const uint32 kOSCInvalidUUIDError = 0x00000004;
static const uint32 kOSCInvalidRevisionError = 0x00000008;
static const uint32 kOSCCapabilitiesMaskError = 0x00000010;
static const uint32 kOSCErrorMask = kOSCRequestError | kOSCInvalidUUIDError
	| kOSCInvalidRevisionError | kOSCCapabilitiesMaskError;

static const uint32 kOSCRevision = 1;
static const uint32 kPDCRevision = 1;

// 4077A616-290C-47BE-9EBD-D87058713953, the Intel processor capabilities
static const uint8 kProcessorUUID[16] = {
	0x16, 0xa6, 0x77, 0x40, 0x0c, 0x29, 0xbe, 0x47,
	0x9e, 0xbd, 0xd8, 0x70, 0x58, 0x71, 0x39, 0x53
};

// Processor objects and processor devices (ACPI0007) together
static const int32 kMaxProcessors = SMP_MAX_CPUS * 2;

struct processor {
	acpi_handle	handle;
	int32		cpu;
	char		name[64];
};

static int32 sResult = X86_ACPI_PROCESSOR_NOT_RUN;
static uint32 sCapabilities;


/*!	Evaluates _OSC with \a count capability words. On B_OK, \a returned
	holds the words the firmware returned.
*/
static status_t
evaluate_osc(acpi_module_info* acpi, acpi_handle handle, const uint8* uuid,
	const uint32* capabilities, uint32 count, uint32* returned)
{
	acpi_object_type arguments[4];
	arguments[0].object_type = ACPI_TYPE_BUFFER;
	arguments[0].buffer.length = 16;
	arguments[0].buffer.buffer = (void*)uuid;
	arguments[1].object_type = ACPI_TYPE_INTEGER;
	arguments[1].integer.integer = kOSCRevision;
	arguments[2].object_type = ACPI_TYPE_INTEGER;
	arguments[2].integer.integer = count;
	arguments[3].object_type = ACPI_TYPE_BUFFER;
	arguments[3].buffer.length = count * sizeof(uint32);
	arguments[3].buffer.buffer = (void*)capabilities;

	acpi_objects list;
	list.count = 4;
	list.pointer = arguments;

	acpi_data output;
	output.pointer = NULL;
	output.length = ACPI_ALLOCATE_BUFFER;
	if (acpi->evaluate_method(handle, "_OSC", &list, &output) != B_OK)
		return B_ENTRY_NOT_FOUND;
	if (output.pointer == NULL)
		return B_BAD_DATA;

	acpi_object_type* object = (acpi_object_type*)output.pointer;
	status_t status = B_OK;
	if (object->object_type != ACPI_TYPE_BUFFER
		|| object->buffer.length != count * sizeof(uint32)) {
		// "Invalid _OSC return buffer" in acpi_eval_osc()
		status = B_BAD_DATA;
	} else
		memcpy(returned, object->buffer.buffer, count * sizeof(uint32));

	free(output.pointer);
	return status;
}


/*!	acpi_osc_error_check() in Linux: whether the answer counts as a
	failure.
*/
static bool
osc_failed(const uint32* capabilities, const uint32* returned)
{
	uint32 errors = returned[0] & kOSCErrorMask;
	if ((capabilities[0] & kOSCQueryEnable) != 0)
		errors &= ~kOSCCapabilitiesMaskError;
	if (errors == 0)
		return false;

	// Only a query fails on the error bits, except an unknown UUID
	return (capabilities[0] & kOSCQueryEnable) != 0
		|| (errors & kOSCInvalidUUIDError) != 0;
}


/*!	arch_acpi_set_proc_cap_bits() in Linux */
static uint32
processor_capabilities()
{
	uint32 capabilities = ACPI_PROC_CAP_SMP_C2C3 | ACPI_PROC_CAP_SMP_C1PT
		| ACPI_PROC_CAP_C_C1_HALT | ACPI_PROC_CAP_C_C1_FFH
		| ACPI_PROC_CAP_C_C2C3_FFH;

	// coordination with the firmware's _TSD
	capabilities |= ACPI_PROC_CAP_SMP_T_SWCOORD;

	if (x86_check_feature(IA32_FEATURE_EXT_EST, FEATURE_EXT)) {
		capabilities |= ACPI_PROC_CAP_SMP_C1PT | ACPI_PROC_CAP_C_C1_HALT
			| ACPI_PROC_CAP_SMP_P_SWCOORD | ACPI_PROC_CAP_SMP_P_HWCOORD
			| ACPI_PROC_CAP_P_FFH;
	}

	if (x86_check_feature(IA32_FEATURE_ACPI, FEATURE_COMMON))
		capabilities |= ACPI_PROC_CAP_T_FFH;

	if (x86_check_feature(IA32_FEATURE_HWP, FEATURE_6_EAX))
		capabilities |= ACPI_PROC_CAP_COLLAB_PROC_PERF;

	if (!x86_check_feature(IA32_FEATURE_EXT_MONITOR, FEATURE_EXT)) {
		capabilities &= ~(ACPI_PROC_CAP_C_C1_FFH
			| ACPI_PROC_CAP_C_C2C3_FFH);
	}

	return capabilities;
}


/*!	map_lapic_id() and map_x2apic_id() of drivers/acpi/processor_core.c in
	Linux, over the subtables from \a start to \a end: the APIC ID of the
	enabled entry for this ACPI processor id, or -1. A local x2APIC entry
	counts only for a processor device, as in Linux.
*/
static int64
map_apic_id(const uint8* start, const uint8* end, int64 acpiID,
	bool isDevice)
{
	const uint8* entry = start;
	while (entry + sizeof(acpi_subtable_header) <= end) {
		const acpi_subtable_header* header
			= (const acpi_subtable_header*)entry;
		if (header->Length < sizeof(acpi_subtable_header)
			|| entry + header->Length > end) {
			break;
		}

		if (header->Type == ACPI_MADT_TYPE_LOCAL_APIC
			&& header->Length >= sizeof(acpi_madt_local_apic)) {
			const acpi_madt_local_apic* lapic
				= (const acpi_madt_local_apic*)entry;
			if ((lapic->LapicFlags & ACPI_MADT_ENABLED) != 0
				&& lapic->ProcessorId == acpiID) {
				return lapic->Id;
			}
		} else if (header->Type == ACPI_MADT_TYPE_LOCAL_X2APIC
			&& header->Length >= sizeof(acpi_madt_local_x2apic)) {
			const acpi_madt_local_x2apic* x2apic
				= (const acpi_madt_local_x2apic*)entry;
			if ((x2apic->LapicFlags & ACPI_MADT_ENABLED) != 0 && isDevice
				&& x2apic->Uid == acpiID) {
				return x2apic->LocalApicId;
			}
		}
		entry += header->Length;
	}
	return -1;
}


/*!	acpi_get_cpuid() of drivers/acpi/processor_core.c in Linux: the CPU of
	this processor, or -1 when it is not present. The ACPI processor id (a
	Processor object's id, or a processor device's _UID) gives the APIC ID,
	from the processor's own _MAT first, then from the MADT.
*/
static int32
processor_cpu(acpi_module_info* acpi, acpi_handle handle, bool isDevice)
{
	acpi_data buffer;
	buffer.pointer = NULL;
	buffer.length = ACPI_ALLOCATE_BUFFER;
	if (acpi->evaluate_method(handle, isDevice ? "_UID" : NULL, NULL,
			&buffer) != B_OK || buffer.pointer == NULL) {
		return -1;
	}

	acpi_object_type* object = (acpi_object_type*)buffer.pointer;
	int64 id = -1;
	if (!isDevice && object->object_type == ACPI_TYPE_PROCESSOR)
		id = object->processor.cpu_id;
	else if (isDevice && object->object_type == ACPI_TYPE_INTEGER)
		id = object->integer.integer;
	free(buffer.pointer);
	if (id < 0)
		return -1;

	// map_mat_entry()
	int64 apicID = -1;
	buffer.pointer = NULL;
	buffer.length = ACPI_ALLOCATE_BUFFER;
	if (acpi->evaluate_method(handle, "_MAT", NULL, &buffer) == B_OK
		&& buffer.pointer != NULL) {
		object = (acpi_object_type*)buffer.pointer;
		if (object->object_type == ACPI_TYPE_BUFFER
			&& object->buffer.buffer != NULL) {
			const uint8* start = (const uint8*)object->buffer.buffer;
			apicID = map_apic_id(start, start + object->buffer.length, id,
				isDevice);
		}
	}
	free(buffer.pointer);

	// map_madt_entry()
	if (apicID < 0) {
		acpi_table_madt* madt = NULL;
		if (acpi->get_table(ACPI_SIG_MADT, 0, (void**)&madt) == B_OK
			&& madt != NULL) {
			const uint8* start = (const uint8*)madt + sizeof(acpi_table_madt);
			apicID = map_apic_id(start,
				(const uint8*)madt + madt->Header.Length, id, isDevice);
		}
	}
	if (apicID < 0) {
		// acpi_map_cpuid(): one CPU without _MAT and MADT is the processor
		// with ACPI id 0
		return smp_get_num_cpus() == 1 && id == 0 ? 0 : -1;
	}

	for (int32 i = 0; i < smp_get_num_cpus(); i++) {
		if (x86_get_cpu_apic_id(i) == (uint32)apicID)
			return i;
	}
	return -1;
}


struct walk_context {
	acpi_module_info*	acpi;
	processor*			processors;
	int32				count;
};


/*!	Keeps only the processors that are present, as Linux does, so stub
	entries (firmware that declares a Processor object for every possible
	CPU) do not use up the room before the real ones.
*/
static void
add_processor(walk_context& context, acpi_handle handle, bool isDevice)
{
	if (context.count >= kMaxProcessors)
		return;
	int32 cpu = processor_cpu(context.acpi, handle, isDevice);
	if (cpu < 0)
		return;

	processor& entry = context.processors[context.count++];
	entry.handle = handle;
	entry.cpu = cpu;
	if (context.acpi->get_name(handle, ACPI_FULL_PATHNAME, entry.name,
			sizeof(entry.name)) != B_OK) {
		strlcpy(entry.name, "?", sizeof(entry.name));
	}
}


static acpi_status
collect_processor_object(acpi_handle object, uint32 level, void* _context,
	void** _returnValue)
{
	add_processor(*(walk_context*)_context, object, false);
	return AE_OK;
}


static int32
collect_processors(acpi_module_info* acpi, processor* processors)
{
	walk_context context = { acpi, processors, 0 };

	acpi_handle root;
	if (acpi->get_handle(NULL, "\\", &root) == B_OK) {
		acpi->walk_namespace(root, ACPI_TYPE_PROCESSOR, UINT32_MAX,
			&collect_processor_object, NULL, &context, NULL);
	}

	for (uint32 index = 0; context.count < kMaxProcessors; index++) {
		char path[256];
		acpi_handle handle;
		if (acpi->get_device("ACPI0007", index, path, sizeof(path)) != B_OK)
			break;
		if (acpi->get_handle(NULL, path, &handle) == B_OK)
			add_processor(context, handle, true);
	}
	return context.count;
}


static status_t
evaluate_pdc(acpi_module_info* acpi, acpi_handle handle, uint32 capabilities)
{
	uint32 buffer[3] = { kPDCRevision, 1, capabilities };

	acpi_object_type argument;
	argument.object_type = ACPI_TYPE_BUFFER;
	argument.buffer.length = sizeof(buffer);
	argument.buffer.buffer = buffer;

	acpi_objects list;
	list.count = 1;
	list.pointer = &argument;

	return acpi->evaluate_method(handle, "_PDC", &list, NULL);
}


/*!	\a result when every CPU's processor took the capabilities, otherwise
	X86_ACPI_PROCESSOR_NOT_TOLD, with one line that names the first CPU left.
*/
static void
finish_result(int32 result, const bool* told, int32 cpuCount)
{
	for (int32 i = 0; i < cpuCount; i++) {
		if (!told[i]) {
			dprintf("ACPI processor: _OSC and _PDC: cpu %" B_PRId32 " was "
				"not told\n", i);
			result = X86_ACPI_PROCESSOR_NOT_TOLD;
			break;
		}
	}
	atomic_set(&sResult, result);
}


static void
negotiate_processors(acpi_module_info* acpi, uint32 capabilities)
{
	processor* processors
		= (processor*)calloc(kMaxProcessors, sizeof(processor));
	if (processors == NULL) {
		dprintf("ACPI processor: no memory\n");
		atomic_set(&sResult, X86_ACPI_PROCESSOR_NOT_TOLD);
		return;
	}

	int32 count = collect_processors(acpi, processors);
	if (count == 0) {
		dprintf("ACPI processor: no processor present\n");
		atomic_set(&sResult, X86_ACPI_PROCESSOR_NOT_TOLD);
		free(processors);
		return;
	}

	// Firmware with no _OSC or _PDC on any processor cannot wait for the
	// capabilities, so it cannot be left handling HWP in SMM either.
	bool hasMethod = false;
	for (int32 i = 0; i < count && !hasMethod; i++) {
		acpi_handle method;
		hasMethod = acpi->get_handle(processors[i].handle, "_OSC", &method)
				== B_OK
			|| acpi->get_handle(processors[i].handle, "_PDC", &method)
				== B_OK;
	}
	if (!hasMethod) {
		dprintf("ACPI processor: no processor has _OSC or _PDC, nothing to "
			"tell\n");
		atomic_set(&sResult, X86_ACPI_PROCESSOR_NO_METHODS);
		free(processors);
		return;
	}

	// Which CPUs the firmware was told about
	int32 cpuCount = smp_get_num_cpus();
	bool told[SMP_MAX_CPUS] = {};

	// acpi_early_processor_osc(): stops at the first one that fails
	bool oscWorked = true;
	for (int32 i = 0; i < count; i++) {
		uint32 sent[2] = { 0, capabilities };
		uint32 returned[2] = {};
		status_t status = evaluate_osc(acpi, processors[i].handle,
			kProcessorUUID, sent, 2, returned);
		if (status == B_OK && osc_failed(sent, returned))
			status = B_ERROR;

		if (status != B_OK) {
			dprintf("ACPI processor: %s (cpu %" B_PRId32 "): _OSC sent "
				"0x%08" B_PRIx32 ", failed (%s, status 0x%08" B_PRIx32
				")\n", processors[i].name, processors[i].cpu, capabilities,
				strerror(status), returned[0]);
			oscWorked = false;
			break;
		}

		// Only reported, like Linux, which does not check bit 12 either.
		const char* handover = "";
		if ((capabilities & ACPI_PROC_CAP_COLLAB_PROC_PERF) != 0) {
			handover = (returned[1] & ACPI_PROC_CAP_COLLAB_PROC_PERF) != 0
				? ", bit 12 accepted" : ", bit 12 not accepted";
		}
		dprintf("ACPI processor: %s (cpu %" B_PRId32 "): _OSC sent 0x%08"
			B_PRIx32 ", returned 0x%08" B_PRIx32 "/0x%08" B_PRIx32 "%s\n",
			processors[i].name, processors[i].cpu, capabilities, returned[0],
			returned[1], handover);
		told[processors[i].cpu] = true;
	}

	if (oscWorked) {
		finish_result(X86_ACPI_PROCESSOR_OSC, told, cpuCount);
		free(processors);
		return;
	}

	memset(told, 0, sizeof(told));

	// acpi_early_processor_set_pdc(), only on Intel and Centaur
	// (arch_has_acpi_pdc())
	uint8 vendor = gCPU[0].arch.vendor;
	if (vendor == VENDOR_INTEL || vendor == VENDOR_CENTAUR) {
		for (int32 i = 0; i < count; i++) {
			status_t status = evaluate_pdc(acpi, processors[i].handle,
				capabilities);
			dprintf("ACPI processor: %s (cpu %" B_PRId32 "): _PDC sent 0x%08"
				B_PRIx32 ", %s\n", processors[i].name, processors[i].cpu,
				capabilities, status == B_OK ? "evaluated" : "not evaluated");
			if (status == B_OK)
				told[processors[i].cpu] = true;
		}
	}
	finish_result(X86_ACPI_PROCESSOR_PDC, told, cpuCount);
	free(processors);
}


/*!	Runs the handshake once; later calls do nothing. Called from
	arch_cpu_init_post_modules(), before the cpufreq and cpuidle modules are
	loaded.
*/
void
x86_acpi_processor_handshake(void)
{
	if (atomic_get(&sResult) != X86_ACPI_PROCESSOR_NOT_RUN)
		return;

	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK) {
		atomic_set(&sResult, X86_ACPI_PROCESSOR_NO_ACPI);
		return;
	}

	sCapabilities = processor_capabilities();
	negotiate_processors(acpi, sCapabilities);
	if (atomic_get(&sResult) == X86_ACPI_PROCESSOR_NOT_RUN)
		atomic_set(&sResult, X86_ACPI_PROCESSOR_NO_ACPI);

	put_module(B_ACPI_MODULE_NAME);
}


/*!	How the handshake went (X86_ACPI_PROCESSOR_*), and the capability word
	it sent. Only X86_ACPI_PROCESSOR_OSC and X86_ACPI_PROCESSOR_PDC mean
	that the firmware was told about every CPU.
*/
int32
x86_acpi_processor_result(uint32* capabilities)
{
	if (capabilities != NULL)
		*capabilities = sCapabilities;
	return atomic_get(&sResult);
}
