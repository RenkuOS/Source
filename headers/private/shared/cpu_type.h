/*
 * Copyright 2004-2013, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2013, Paweł Dziepak, pdziepak@quarnos.org.
 * Distributed under the terms of the MIT License.
 */

/* Taken from the Pulse application, and extended.
 * It's used by Pulse, AboutHaiku, and sysinfo.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <OS.h>


#ifdef __cplusplus
extern "C" {
#endif

static const char* get_cpu_vendor_string(enum cpu_vendor cpuVendor);
static const char* get_cpu_model_string(enum cpu_platform platform,
	enum cpu_vendor cpuVendor, uint32 cpuModel);
void get_cpu_type(char *vendorBuffer, size_t vendorSize,
		char *modelBuffer, size_t modelSize);
int32 get_rounded_cpu_speed(void);

#ifdef __cplusplus
}
#endif


#if defined(__i386__) || defined(__x86_64__)
/*!	Tries to parse an Intel CPU ID string to match our usual naming scheme.
	Note, this function is not thread safe, and must only be called once
	at a time.
*/
static const char*
parse_intel(const char* name)
{
	static char buffer[49];

	// ignore initial spaces
	int index = 0;
	for (; name[index] != '\0'; index++) {
		if (name[index] != ' ')
			break;
	}


	// parse model
	int outIndex = 0;
	for (; name[index] != '\0'; index++) {
		// ignore vendor
		if (strncmp(&name[index], "Intel", 5) == 0) {
			for (; name[index] != '\0'; index++) {
				if (name[index] == ' ') {
					index++;
					break;
				}
			}
		}
		if (!strncmp(&name[index], "(R)", 3)) {
			outIndex += strlcpy(&buffer[outIndex], "®",
				sizeof(buffer) - outIndex);
			index += 2;
		} else if (!strncmp(&name[index], "(TM)", 4)) {
			outIndex += strlcpy(&buffer[outIndex], "™",
				sizeof(buffer) - outIndex);
			index += 3;
		} else if (!strncmp(&name[index], " CPU", 4)) {
			// Cut out the "CPU" string
			index += 3;
		} else if (!strncmp(&name[index], " processor", 10)) {
			// Cut out the "processor" string
			index += 9;
		} else if (!strncmp(&name[index], "  ", 2)) {
			// Skip duplicate spaces
			while (name[index + 2] == ' ')
				index++;
		} else if (!strncmp(&name[index], " @", 2)) {
			// Cut off the remainder
			break;
		} else
			buffer[outIndex++] = name[index];
	}

	// Older Intel CPUs add the clock speed into the Brand String
	if (outIndex >= 3 && (!memcmp(&buffer[outIndex - 3], "MHz", 3)
			|| !memcmp(&buffer[outIndex - 3], "GHz", 3))) {
		outIndex -= 3;
		// remove the numeric value ("900")
		while (outIndex > 0
			&& ((buffer[outIndex - 1] >= '0' && buffer[outIndex - 1] <= '9')
				|| buffer[outIndex - 1] == '.')) {
			outIndex--;
		}
	}

	// cut off trailing spaces
	while (outIndex > 0 && buffer[outIndex - 1] == ' ')
		outIndex--;

	buffer[outIndex] = '\0';
	return buffer;
}


static bool
amd_is_word_char(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')
		|| (c >= 'a' && c <= 'z');
}


//!	Returns the length of a "<digits>-core" or "<digits> core" phrase (with an
//!	optional plural "s") at index, or 0 if there is none. The phrase must be a
//!	whole word, so the "6-Core" in "16-Core" is not a match.
static int
amd_core_count_length(const char* name, int index)
{
	int end = index;
	if (index > 0 && amd_is_word_char(name[index - 1]))
		return 0;
	if (name[end] < '0' || name[end] > '9')
		return 0;

	while (name[end] >= '0' && name[end] <= '9')
		end++;
	if (name[end] != '-' && name[end] != ' ')
		return 0;
	end++;
	if (strncasecmp(&name[end], "core", 4) != 0)
		return 0;
	end += 4;
	if ((name[end] == 's' || name[end] == 'S')
		&& !amd_is_word_char(name[end + 1])) {
		end++;
	}
	if (amd_is_word_char(name[end]))
		return 0;

	return end - index;
}


//!	Returns the length of a noise word or phrase at index, or 0 if there is
//!	none. Only whole words match, so e.g. "APU" inside another word is kept.
static int
amd_noise_word_length(const char* name, int index)
{
	static const char* const kWords[] = {
		"Eight-core", "Six-core", "Quad-core", "Dual-core", "Triple-core",
		"Dual core", "Processor", "APU", "AMD", "Intel", "Integrated",
		"CyrixInstead", "Advanced Micro Devices", "Comb", "DualCore",
		"Technology", "Mobile"
	};

	if (index > 0 && amd_is_word_char(name[index - 1]))
		return 0;

	for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); i++) {
		size_t length = strlen(kWords[i]);
		if (strncasecmp(&name[index], kWords[i], length) == 0
			&& !amd_is_word_char(name[index + length])) {
			return length;
		}
	}
	return 0;
}


//!	Appends a UTF-8 string unless it does not fit completely; buffer always
//!	keeps room for the terminating NUL.
static void
amd_append_string(char* buffer, size_t bufferSize, int* outIndex,
	const char* text)
{
	size_t length = strlen(text);
	if ((size_t)*outIndex + length >= bufferSize)
		return;

	memcpy(buffer + *outIndex, text, length);
	*outIndex += length;
}


static void
amd_append_char(char* buffer, size_t bufferSize, int* outIndex, char c)
{
	if ((size_t)*outIndex + 1 < bufferSize)
		buffer[(*outIndex)++] = c;
}


static const char*
parse_amd(const char* name)
{
	static char buffer[49];

	// ignore initial spaces
	int index = 0;
	for (; name[index] != '\0'; index++) {
		if (name[index] != ' ')
			break;
	}

	// Keep an initial "mobile"
	int outIndex = 0;
	bool spaceWritten = false;
	if (!strncasecmp(&name[index], "Mobile ", 7)) {
		amd_append_string(buffer, sizeof(buffer), &outIndex, "Mobile ");
		spaceWritten = true;
		index += 7;
	}

	// parse model
	for (; name[index] != '\0'; index++) {
		if (!strncasecmp(&name[index], "(r)", 3)) {
			amd_append_string(buffer, sizeof(buffer), &outIndex, "®");
			index += 2;
		} else if (!strncasecmp(&name[index], "(tm)", 4)) {
			amd_append_string(buffer, sizeof(buffer), &outIndex, "™");
			index += 3;
		} else if ((index == 0 || !amd_is_word_char(name[index - 1]))
			&& (!strncmp(&name[index], "with ", 5)
				|| !strncmp(&name[index], "/w", 2)
				|| !strncasecmp(&name[index], "w/", 2))) {
			// Cut off the graphics suffix ("with Radeon ...", "w/ Radeon ...")
			break;
		} else {
			int length = amd_core_count_length(name, index);
			if (length == 0)
				length = amd_noise_word_length(name, index);
			if (length > 0) {
				// Remove the word; the loop increment skips its last char.
				index += length - 1;
				continue;
			}

			if (name[index] == '-') {
				// A hyphen separates words, like a space.
				if (!spaceWritten)
					amd_append_char(buffer, sizeof(buffer), &outIndex, ' ');
				spaceWritten = true;
			} else if (name[index] == ' ') {
				if (!spaceWritten) {
					amd_append_char(buffer, sizeof(buffer), &outIndex, ' ');
					spaceWritten = true;
				}
			} else {
				spaceWritten = false;
				amd_append_char(buffer, sizeof(buffer), &outIndex, name[index]);
			}
		}
	}

	// cut off trailing spaces
	while (outIndex > 1 && buffer[outIndex - 1] == ' ')
		outIndex--;

	buffer[outIndex] = '\0';

	// skip new initial spaces
	for (outIndex = 0; buffer[outIndex] != '\0'; outIndex++) {
		if (buffer[outIndex] != ' ')
			break;
	}
	return buffer + outIndex;
}
#endif


static const char*
get_cpu_vendor_string(enum cpu_vendor cpuVendor)
{
	// Should match vendors in OS.h
	static const char* vendorStrings[] = {
		NULL, "AMD", "Cyrix", "IDT", "Intel", "National Semiconductor", "Rise",
		"Transmeta", "VIA", "IBM", "Motorola", "NEC", "Hygon", "Sun",
		"Fujitsu", "SiFive", "Arm", "Apple", "Qualcomm", "Broadcom", "Cavium",
		"DEC", "HiSilicon", "Infineon", "Freescale", "NVIDIA", "Applied Micro",
		"Marvell", "Ampere", "Microsoft"
	};

	if ((size_t)cpuVendor >= sizeof(vendorStrings) / sizeof(const char*))
		return NULL;
	return vendorStrings[cpuVendor];
}


#if defined(__i386__) || defined(__x86_64__)
/*! Parameter 'name' needs to point to an allocated array of 49 characters. */
void
get_cpuid_model_string(char *name)
{
	/* References:
	 *
	 * http://grafi.ii.pw.edu.pl/gbm/x86/cpuid.html
	 * http://www.sandpile.org/ia32/cpuid.htm
	 * http://www.amd.com/us-en/assets/content_type/
	 *	white_papers_and_tech_docs/TN13.pdf (Duron erratum)
	 */

	cpuid_info baseInfo;
	cpuid_info cpuInfo;
	int32 maxStandardFunction, maxExtendedFunction = 0;

	memset(name, 0, 49 * sizeof(char));

	if (get_cpuid(&baseInfo, 0, 0) != B_OK) {
		/* This CPU doesn't support cpuid. */
		return;
	}

	maxStandardFunction = baseInfo.eax_0.max_eax;
	if (maxStandardFunction >= 500) {
		maxStandardFunction = 0;
			/* Old Pentium sample chips have the CPU signature here. */
	}

	/* Extended cpuid */

	get_cpuid(&cpuInfo, 0x80000000, 0);
		/* hardcoded to CPU 0 */

	/* Extended cpuid is only supported if max_eax is greater than the */
	/* service id. */
	if (cpuInfo.eax_0.max_eax > 0x80000000)
		maxExtendedFunction = cpuInfo.eax_0.max_eax & 0xff;

	if (maxExtendedFunction >= 4) {
		int32 i;

		for (i = 0; i < 3; i++) {
			cpuid_info nameInfo;
			get_cpuid(&nameInfo, 0x80000002 + i, 0);

			memcpy(name, &nameInfo.regs.eax, 4);
			memcpy(name + 4, &nameInfo.regs.ebx, 4);
			memcpy(name + 8, &nameInfo.regs.ecx, 4);
			memcpy(name + 12, &nameInfo.regs.edx, 4);
			name += 16;
		}
	}
}


static uint8
get_intel_brand_id(void)
{
	cpuid_info info;
	if (get_cpuid(&info, 1, 0) != B_OK)
		return 0;
	return info.regs.ebx & 0xff;
}


//! Manually construct a Brand String based on Brand ID for the few older CPUs
//! that do not return a Brand String
static const char*
get_intel_brand_id_string(uint8 brandId, uint32 signature)
{
	switch (brandId) {
		case 0x01:
			return "Celeron";
		case 0x02:
			return "Pentium III";
		case 0x04:
			return "Pentium III";
		case 0x03:
			return signature == 0x06B1 ? "Celeron" : "Pentium III Xeon";
		case 0x06:
			return "Mobile Pentium III-M";
		case 0x07:
			return "Mobile Celeron";
		default:
			return NULL;
	}
}
#endif	/* __i386__ || __x86_64__ */


/*!	Names the core from its MIDR_EL1 value (the arm64 cpuModel); unlisted
	parts are shown in hex. Not thread safe, like parse_intel().
*/
static const char*
get_arm64_model_string(enum cpu_vendor cpuVendor, uint32 midr)
{
	// Part numbers as in Linux' arch/arm64/include/asm/cputype.h
	static const struct {
		uint8		implementer;
		uint16		part;
		const char*	name;
	} kParts[] = {
		// 32 bit cores; their MIDR has the same layout
		{ 0x41, 0xc07, "Cortex-A7" },
		{ 0x41, 0xc08, "Cortex-A8" },
		{ 0x41, 0xc09, "Cortex-A9" },
		{ 0x41, 0xc0f, "Cortex-A15" },
		{ 0x41, 0xc0e, "Cortex-A17" },
		{ 0x41, 0xd03, "Cortex-A53" },
		{ 0x41, 0xd04, "Cortex-A35" },
		{ 0x41, 0xd05, "Cortex-A55" },
		{ 0x41, 0xd07, "Cortex-A57" },
		{ 0x41, 0xd08, "Cortex-A72" },
		{ 0x41, 0xd09, "Cortex-A73" },
		{ 0x41, 0xd0a, "Cortex-A75" },
		{ 0x41, 0xd0b, "Cortex-A76" },
		{ 0x41, 0xd0c, "Neoverse-N1" },
		{ 0x41, 0xd0d, "Cortex-A77" },
		{ 0x41, 0xd40, "Neoverse-V1" },
		{ 0x41, 0xd41, "Cortex-A78" },
		{ 0x41, 0xd44, "Cortex-X1" },
		{ 0x41, 0xd46, "Cortex-A510" },
		{ 0x41, 0xd47, "Cortex-A710" },
		{ 0x41, 0xd48, "Cortex-X2" },
		{ 0x41, 0xd49, "Neoverse-N2" },
		{ 0x41, 0xd4f, "Neoverse-V2" },
		{ 0x51, 0x001, "Oryon" },
		{ 0x51, 0x800, "Kryo 2XX Gold" },
		{ 0x51, 0x801, "Kryo 2XX Silver" },
		{ 0x51, 0x802, "Kryo 3XX Gold" },
		{ 0x51, 0x803, "Kryo 3XX Silver" },
		{ 0x51, 0x804, "Kryo 4XX Gold" },
		{ 0x51, 0x805, "Kryo 4XX Silver" },
		{ 0x51, 0xc00, "Falkor" },
		{ 0x61, 0x022, "M1 Icestorm" },
		{ 0x61, 0x023, "M1 Firestorm" },
		{ 0x61, 0x024, "M1 Pro Icestorm" },
		{ 0x61, 0x025, "M1 Pro Firestorm" },
		{ 0x61, 0x028, "M1 Max Icestorm" },
		{ 0x61, 0x029, "M1 Max Firestorm" },
		{ 0x61, 0x032, "M2 Blizzard" },
		{ 0x61, 0x033, "M2 Avalanche" },
		{ 0x61, 0x034, "M2 Pro Blizzard" },
		{ 0x61, 0x035, "M2 Pro Avalanche" },
		{ 0x61, 0x038, "M2 Max Blizzard" },
		{ 0x61, 0x039, "M2 Max Avalanche" },
	};
	static char buffer[32];

	unsigned implementer = (midr >> 24) & 0xff;
	unsigned part = (midr >> 4) & 0xfff;
	size_t i;
	for (i = 0; i < sizeof(kParts) / sizeof(kParts[0]); i++) {
		if (kParts[i].implementer == implementer && kParts[i].part == part)
			return kParts[i].name;
	}

	// The vendor string already names a known implementer.
	if (get_cpu_vendor_string(cpuVendor) != NULL)
		snprintf(buffer, sizeof(buffer), "part 0x%03x", part);
	else {
		snprintf(buffer, sizeof(buffer), "Implementer 0x%02x part 0x%03x",
			implementer, part);
	}
	return buffer;
}


/*!	Returns the instruction set level, e.g. "ARMv8.4-A", from the package's
	isa_level, or NULL if the platform has none. Not thread safe.
*/
static inline const char*
get_cpu_isa_string(enum cpu_platform platform, uint32 isaLevel)
{
	static char buffer[16];

	if (platform != B_CPU_ARM_64 || isaLevel == 0)
		return NULL;
	snprintf(buffer, sizeof(buffer), "ARMv%u.%u-A",
		(unsigned)((isaLevel >> 8) & 0xff), (unsigned)(isaLevel & 0xff));
	return buffer;
}


static const char*
get_cpu_model_string(enum cpu_platform platform, enum cpu_vendor cpuVendor,
	uint32 cpuModel)
{
#if defined(__i386__) || defined(__x86_64__)
	char cpuidName[49];
#endif

	(void)cpuVendor;
	(void)cpuModel;

	if (platform == B_CPU_ARM_64 || platform == B_CPU_ARM)
		return get_arm64_model_string(cpuVendor, cpuModel);

	if (platform == B_CPU_RISC_V) {
		// the model is the low 32 bits of marchid
		if (cpuVendor == B_CPU_VENDOR_SIFIVE) {
			switch (cpuModel) {
				case 7:
					return "U74";
			}
		}
		return NULL;
	}

#if defined(__i386__) || defined(__x86_64__)
	if (platform != B_CPU_x86 && platform != B_CPU_x86_64)
		return NULL;

	// XXX: This *really* isn't accurate. There is differing math
	// based on the CPU vendor.. Don't use these numbers anywhere
	// except "fast and dumb" identification of processor names.
	//
	// see cpuidtool.c to decode cpuid signatures (sysinfo) into a
	// value for this function.
	//
	// sysinfo has code in it which obtains the proper fam/mod/step ids

	uint16 family = ((cpuModel >> 8) & 0xf) | ((cpuModel >> 16) & 0xff0);
	uint16 model = ((cpuModel >> 4) & 0xf) | ((cpuModel >> 12) & 0xf0);
	uint8 stepping = cpuModel & 0xf;

	if (cpuVendor == B_CPU_VENDOR_AMD) {
		if (family == 5) {
			if (model <= 3)
				return "K5";
			if (model <= 7)
				return "K6";
			if (model == 8)
				return "K6-2";
			if (model == 9 || model == 0xd)
				return "K6-III";
			if (model == 0xa)
				return "Geode LX";
		} else if (family == 6) {
			if (model == 3)
				return "Duron";
			if (model <= 4)
				return "Athlon";
		}
		get_cpuid_model_string(cpuidName);
		return parse_amd(cpuidName);
	}

	if (cpuVendor == B_CPU_VENDOR_CYRIX) {
		if (family == 5 && model == 4)
			return "GXm";
		if (family == 6)
			return "6x86MX";
		return NULL;
	}

	if (cpuVendor == B_CPU_VENDOR_INTEL) {
		const char* brandIdName;

		// We want to use the CPUID Brand String when the CPU returns one
		// this should be Pentium 4 and later CPUs
		get_cpuid_model_string(cpuidName);
		if (cpuidName[0] != '\0')
			return parse_intel(cpuidName);

		// Some CPUs do not return a Brand String, but do return a Brand ID
		// we can use that Brand ID to determine the CPU
		brandIdName = get_intel_brand_id_string(get_intel_brand_id(), cpuModel);
		if (brandIdName != NULL)
			return parse_intel(brandIdName);

		// Even older CPUs do not return a Brand ID or a Brand String, so we
		// need to look at Model and Family
		if (family == 5) {
			if (model == 1 || model == 2)
				return "Pentium";
			if (model == 3 || model == 9)
				return "Pentium OD";
			if (model == 4 || model == 8)
				return "Pentium MMX";
		} else if (family == 6) {
			if (model == 1)
				return "Pentium Pro";
			if (model == 3 || model == 5)
				return "Pentium II";
			if (model == 6)
				return "Celeron";
			if (model == 7 || model == 8 || model == 0xa || model == 0xb)
				return "Pentium III";
			if (model == 9 || model == 0xd)
				return "Pentium M";
		}
		return NULL;
	}

	if (cpuVendor == B_CPU_VENDOR_NATIONAL_SEMICONDUCTOR) {
		if (family == 5) {
			if (model == 4)
				return "Geode GX1";
			if (model == 5)
				return "Geode GX2";
			return NULL;
		}
	}

	if (cpuVendor == B_CPU_VENDOR_RISE) {
		if (family == 5)
			return "mP6";
		return NULL;
	}

	if (cpuVendor == B_CPU_VENDOR_TRANSMETA) {
		if (family == 5 && model == 4)
			return "Crusoe";
		if (family == 0xf && (model == 2 || model == 3))
			return "Efficeon";
		return NULL;
	}

	if (cpuVendor == B_CPU_VENDOR_VIA) {
		if (family == 5) {
			if (model == 4)
				return "WinChip C6";
			if (model == 8)
				return "WinChip 2";
			if (model == 9)
				return "WinChip 3";
			return NULL;
		} else if (family == 6) {
			if (model == 6)
				return "C3 Samuel";
			if (model == 7) {
				if (stepping < 8)
					return "C3 Eden/Samuel 2";
				return "C3 Ezra";
			}
			if (model == 8)
				return "C3 Ezra-T";
			if (model == 9) {
				if (stepping < 8)
					return "C3 Nehemiah";
				return "C3 Ezra-N";
			}
			if (model == 0xa || model == 0xd)
				return "C7";
			if (model == 0xf)
				return "Nano";
			return NULL;
		}
	}

#endif

	return NULL;
}


void
get_cpu_type(char *vendorBuffer, size_t vendorSize, char *modelBuffer,
	size_t modelSize)
{
	const char *vendor, *model;

	uint32 topologyNodeCount = 0;
	cpu_topology_node_info* topology = NULL;
	get_cpu_topology_info(NULL, &topologyNodeCount);
	if (topologyNodeCount != 0)
		topology = (cpu_topology_node_info*)calloc(topologyNodeCount, sizeof(cpu_topology_node_info));
	get_cpu_topology_info(topology, &topologyNodeCount);

	enum cpu_platform platform = B_CPU_UNKNOWN;
	enum cpu_vendor cpuVendor = B_CPU_VENDOR_UNKNOWN;
	uint32 cpuModel = 0;
	for (uint32 i = 0; i < topologyNodeCount; i++) {
		switch (topology[i].type) {
			case B_TOPOLOGY_ROOT:
				platform = topology[i].data.root.platform;
				break;

			case B_TOPOLOGY_PACKAGE:
				cpuVendor = topology[i].data.package.vendor;
				break;

			case B_TOPOLOGY_CORE:
				cpuModel = topology[i].data.core.model;
				break;

			default:
				break;
		}
	}
	free(topology);

	vendor = get_cpu_vendor_string(cpuVendor);
	if (vendor == NULL)
		vendor = "Unknown";

	model = get_cpu_model_string(platform, cpuVendor, cpuModel);
	if (model == NULL)
		model = "Unknown";

	strlcpy(vendorBuffer, vendor, vendorSize);
	strlcpy(modelBuffer, model, modelSize);
}


int32
get_rounded_cpu_speed(void)
{
	uint32 topologyNodeCount = 0;
	cpu_topology_node_info* topology = NULL;
	get_cpu_topology_info(NULL, &topologyNodeCount);
	if (topologyNodeCount != 0)
		topology = (cpu_topology_node_info*)calloc(topologyNodeCount, sizeof(cpu_topology_node_info));
	get_cpu_topology_info(topology, &topologyNodeCount);

	uint64 cpuFrequency = 0;
	for (uint32 i = 0; i < topologyNodeCount; i++) {
		if (topology[i].type == B_TOPOLOGY_CORE) {
				cpuFrequency = topology[i].data.core.default_frequency;
				break;
		}
	}
	free(topology);

	int target, frac, delta;
	int freqs[] = { 100, 50, 25, 75, 33, 67, 20, 40, 60, 80, 10, 30, 70, 90 };
	uint x;

	target = cpuFrequency / 1000000;
	frac = target % 100;
	delta = -frac;

	for (x = 0; x < sizeof(freqs) / sizeof(freqs[0]); x++) {
		int ndelta = freqs[x] - frac;
		if (abs(ndelta) < abs(delta))
			delta = ndelta;
	}
	return target + delta;
}

