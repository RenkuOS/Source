/*
 * Copyright 2026, atomozero <bernardi.andrea@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Temperature of Intel processors from their digital thermal sensor, as
	described in the Intel 64 and IA-32 Architectures Software Developer's
	Manual, Volume 3, section 15.8 ("Platform Specific Power Management
	Support") and Volume 4 (IA32_THERM_STATUS, IA32_PACKAGE_THERM_STATUS,
	MSR_TEMPERATURE_TARGET).

	The device reads like the other thermal drivers (acpi_thermal,
	pch_thermal): "Current Temperature" is the package temperature, or the
	hottest core's where the processor has no package sensor, "Critical
	Temperature" is TjMax, and a line per core follows.
*/


#include <Drivers.h>
#include <KernelExport.h>

#include <stdio.h>
#include <string.h>

#include <arch_cpu.h>
#include <cpu.h>
#include <kernel.h>
#include <smp.h>


#define ERROR(x...)	dprintf("intel_cpu_thermal: " x)

#define IA32_MSR_THERM_STATUS			0x19c
#define IA32_MSR_PACKAGE_THERM_STATUS	0x1b1
#define MSR_TEMPERATURE_TARGET			0x1a2

#define THERM_STATUS_READING_VALID		(1U << 31)
#define THERM_STATUS_READOUT(x)			(((x) >> 16) & 0x7f)
#define TEMPERATURE_TARGET_TJMAX(x)		(((x) >> 16) & 0xff)
// how far below TjMax the processor starts to throttle: the readouts count
// down from TjMax itself, so the offset does not enter the temperature
#define TEMPERATURE_TARGET_TCC_OFFSET(x)	(((x) >> 24) & 0x3f)

// a TjMax that is not reported, as Linux coretemp assumes
#define DEFAULT_TJMAX					100

#define MAX_CPUS						64


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = {
	"power/intel_cpu_thermal/0",
	NULL
};

static uint32 sTjMax;
static bool sHasPackageSensor;


struct core_readings {
	int32	count;
	int32	celsius[MAX_CPUS];	// -1 where the reading is not valid
};


/*!	Whether the SDM (volume 4, revision 093) lists MSR_TEMPERATURE_TARGET for
	\a model, in the processor's own table or one its section says it
	supports. It is not an architectural MSR, and reading it where it is
	missing faults: the first Atoms (0x1c, 0x26, 0x27, 0x35, 0x36), Core 2 and
	older do not have it, and neither do the models the SDM does not cover yet.
*/
static bool
has_temperature_target(uint8 model)
{
	switch (model) {
		// Nehalem, Westmere (table 2-15)
		case 0x1a: case 0x1e: case 0x1f: case 0x2e:
		case 0x25: case 0x2c: case 0x2f:
		// Sandy Bridge, Ivy Bridge, Haswell, Broadwell (table 2-20)
		case 0x2a: case 0x2d: case 0x3a: case 0x3e:
		case 0x3c: case 0x3f: case 0x45: case 0x46:
		case 0x3d: case 0x47: case 0x4f: case 0x56:
		// Skylake and later (section 2.17, table 2-20)
		case 0x4e: case 0x5e: case 0x55: case 0x8e: case 0x9e:
		case 0x66: case 0xa5: case 0xa6: case 0x7e: case 0x6a: case 0x6c:
		case 0x8c: case 0x8d: case 0x97: case 0x9a:
		case 0xb7: case 0xba: case 0xbf:
		case 0x8f: case 0xcf: case 0xad: case 0xae: case 0xaf:
		case 0xaa: case 0xbd:
		// Silvermont, Airmont, Goldmont (Plus), Tremont (table 2-6)
		case 0x37: case 0x4a: case 0x4c: case 0x4d: case 0x5a: case 0x5d:
		case 0x5c: case 0x5f: case 0x7a:
		case 0x86: case 0x96: case 0x9c:
		// Xeon Phi (table 2-61)
		case 0x57: case 0x85:
			return true;
	}

	return false;
}


static bool
is_supported_cpu()
{
	cpu_ent* cpu = get_cpu_struct();
	if (cpu->arch.vendor != VENDOR_INTEL || cpu->arch.family != 6)
		return false;

	// A hypervisor reports the host's model, but may not let a guest read
	// the thermal MSRs; the kernel has no read that survives the fault.
	if (x86_check_feature(IA32_FEATURE_EXT_HYPERVISOR, FEATURE_EXT))
		return false;

	uint8 model = cpu->arch.model + (cpu->arch.extended_model << 4);
	if (!has_temperature_target(model))
		return false;

	return x86_check_feature(IA32_FEATURE_DTS, FEATURE_6_EAX);
}


static void
read_core(void* _readings, int cpu)
{
	core_readings* readings = (core_readings*)_readings;
	if (cpu >= MAX_CPUS)
		return;

	uint64 status = x86_read_msr(IA32_MSR_THERM_STATUS);
	if ((status & THERM_STATUS_READING_VALID) == 0)
		readings->celsius[cpu] = -1;
	else
		readings->celsius[cpu] = sTjMax - THERM_STATUS_READOUT(status);
}


/*!	Prints the temperatures into \a buffer, returns the length. */
static size_t
format_temperatures(char* buffer, size_t size)
{
	core_readings readings;
	readings.count = min_c(smp_get_num_cpus(), MAX_CPUS);
	for (int32 i = 0; i < readings.count; i++)
		readings.celsius[i] = -1;
	call_all_cpus_sync(read_core, &readings);

	int32 hottest = -1;
	for (int32 i = 0; i < readings.count; i++)
		hottest = max_c(hottest, readings.celsius[i]);

	int32 current = hottest;
	if (sHasPackageSensor) {
		uint64 status = x86_read_msr(IA32_MSR_PACKAGE_THERM_STATUS);
		current = sTjMax - THERM_STATUS_READOUT(status);
	}

	size_t length = 0;
	length += snprintf(buffer + length, size - length,
		"  Critical Temperature: %" B_PRIu32 ".0 C\n", sTjMax);
	if (current >= 0) {
		length += snprintf(buffer + length, size - length,
			"  Current Temperature: %" B_PRId32 ".0 C\n", current);
	}
	for (int32 i = 0; i < readings.count && length < size; i++) {
		if (readings.celsius[i] < 0)
			continue;
		length += snprintf(buffer + length, size - length,
			"  CPU %" B_PRId32 ": %" B_PRId32 " C\n", i, readings.celsius[i]);
	}
	return min_c(length, size - 1);
}


//	#pragma mark - device hooks


static status_t
intel_cpu_thermal_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}


static status_t
intel_cpu_thermal_close(void* cookie)
{
	return B_OK;
}


static status_t
intel_cpu_thermal_free(void* cookie)
{
	return B_OK;
}


static status_t
intel_cpu_thermal_read(void* cookie, off_t position, void* buffer,
	size_t* numBytes)
{
	if (position != 0) {
		*numBytes = 0;
		return B_OK;
	}

	char text[1024];
	size_t length = format_temperatures(text, sizeof(text));
	length = min_c(*numBytes, length + 1);
	if (!IS_USER_ADDRESS(buffer) || user_memcpy(buffer, text, length) != B_OK)
		return B_BAD_ADDRESS;

	*numBytes = length;
	return B_OK;
}


static status_t
intel_cpu_thermal_write(void* cookie, off_t position, const void* buffer,
	size_t* numBytes)
{
	*numBytes = 0;
	return B_NOT_ALLOWED;
}


static status_t
intel_cpu_thermal_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver hooks


status_t
init_hardware()
{
	return is_supported_cpu() ? B_OK : B_ERROR;
}


status_t
init_driver()
{
	if (!is_supported_cpu())
		return B_ERROR;

	uint64 target = x86_read_msr(MSR_TEMPERATURE_TARGET);
	sTjMax = TEMPERATURE_TARGET_TJMAX(target);
	if (sTjMax == 0) {
		ERROR("TjMax not reported, assuming %d C\n", DEFAULT_TJMAX);
		sTjMax = DEFAULT_TJMAX;
	}
	sHasPackageSensor = x86_check_feature(IA32_FEATURE_PTM, FEATURE_6_EAX);

	dprintf("intel_cpu_thermal: TjMax %" B_PRIu32 " C, TCC offset %" B_PRIu32
		" C, %s sensor\n", sTjMax, (uint32)TEMPERATURE_TARGET_TCC_OFFSET(target),
		sHasPackageSensor ? "package" : "per core");
	return B_OK;
}


void
uninit_driver()
{
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	static device_hooks hooks = {
		intel_cpu_thermal_open,
		intel_cpu_thermal_close,
		intel_cpu_thermal_free,
		intel_cpu_thermal_control,
		intel_cpu_thermal_read,
		intel_cpu_thermal_write,
	};

	return &hooks;
}
