/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ByteOrder.h>
#include <KernelExport.h>

#include "FirmwareHeaders.h"

#include "smu_8_0_d.h"


namespace gfx8 {


static inline uint64
round_up(uint64 value, uint64 alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}


void
Log(const char* format, ...)
{
	char line[512];

	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line) - 1, format, args);
	va_end(args);

	size_t length = strlen(line);
	if (length == 0 || line[length - 1] != '\n') {
		line[length++] = '\n';
		line[length] = '\0';
	}

	dprintf("radeon_hd: gfx8: %s", line);
}


//	#pragma mark - Gpu


Gpu::Gpu(volatile uint32* registers, uint8* frameBuffer, uint64 vramStart,
	uint64 regionOffset, uint64 regionSize)
	:
	fRegs(registers),
	fFrameBuffer(frameBuffer),
	fVramStart(vramStart),
	fLimit(regionOffset + regionSize),
	fNextFree(regionOffset)
{
}


uint32
Gpu::Read(uint32 reg) const
{
	return fRegs[reg];
}


void
Gpu::Write(uint32 reg, uint32 value)
{
	fRegs[reg] = value;
}


void
Gpu::Modify(uint32 reg, uint32 mask, uint32 value)
{
	fRegs[reg] = (fRegs[reg] & ~mask) | (value & mask);
}


uint32
Gpu::ReadSmc(uint32 reg)
{
	// as Linux's cz_smc_rreg() (vi.c)
	Write(mmMP0PUB_IND_INDEX, reg);
	return Read(mmMP0PUB_IND_DATA);
}


void
Gpu::WriteSmc(uint32 reg, uint32 value)
{
	Write(mmMP0PUB_IND_INDEX, reg);
	Write(mmMP0PUB_IND_DATA, value);
}


status_t
Gpu::Wait(uint32 reg, uint32 mask, uint32 value, bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	while (true) {
		if ((Read(reg) & mask) == value)
			return B_OK;
		if (system_time() > end)
			break;
		snooze(10);
	}

	// one last look, in case we were descheduled past the end
	return (Read(reg) & mask) == value ? B_OK : B_TIMED_OUT;
}


status_t
Gpu::Allocate(size_t size, GpuMemory& memory, size_t alignment)
{
	if (alignment < 4096)
		alignment = 4096;
	uint64 rounded = round_up(size, 4096);
	uint64 offset = round_up(fNextFree, alignment);
	if (size == 0 || offset + rounded > fLimit) {
		Log("allocate: %" B_PRIuSIZE " bytes do not fit (next free %#"
			B_PRIx64 ", limit %#" B_PRIx64 ")", size, fNextFree, fLimit);
		return B_NO_MEMORY;
	}

	memory.cpu = fFrameBuffer + offset;
	memory.gpu = fVramStart + offset;
	memory.size = rounded;
	memset(memory.cpu, 0, rounded);
	fNextFree = offset + rounded;
	return B_OK;
}


// The largest firmware file we read; Stoney's are below 300 KB.
static const off_t kMaxFirmwareSize = 1024 * 1024;


static status_t
read_file(const char* path, uint8*& data, size_t& size)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return errno;

	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size <= 0
		|| st.st_size > kMaxFirmwareSize) {
		close(fd);
		return B_BAD_DATA;
	}

	size = st.st_size;
	data = (uint8*)malloc(size);
	if (data == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}

	ssize_t bytesRead = read(fd, data, size);
	close(fd);
	if (bytesRead != (ssize_t)size) {
		free(data);
		data = NULL;
		return bytesRead < 0 ? errno : B_IO_ERROR;
	}
	return B_OK;
}


static bool
has_jump_table(const char* name)
{
	// The CP firmware has a gfx_firmware_header_v1_0; RLC, SDMA and the
	// rest have other headers.
	static const char* kSuffixes[] = {
		"_ce.bin", "_pfp.bin", "_me.bin", "_mec.bin", "_mec2.bin"
	};
	size_t length = strlen(name);
	for (size_t i = 0; i < B_COUNT_OF(kSuffixes); i++) {
		size_t suffixLength = strlen(kSuffixes[i]);
		if (length >= suffixLength
			&& strcmp(name + length - suffixLength, kSuffixes[i]) == 0) {
			return true;
		}
	}
	return false;
}


status_t
Gpu::LoadFirmware(const char* name, Firmware& fw)
{
	memset(&fw, 0, sizeof(fw));
	fw.name = name;

	// The kernel's open() and read() (exported by kernel_lib_posix.o) go
	// through the kernel team's I/O context, so they work from any thread,
	// here the ioctl caller's. find_directory() would give the same paths.
	static const char* const kDirectories[] = {
		"/boot/system/non-packaged/data/firmware/amdgpu",
		"/boot/home/config/non-packaged/data/firmware/amdgpu",
		"/boot/system/data/firmware/amdgpu"
	};

	char path[B_PATH_NAME_LENGTH];
	status_t status = B_ENTRY_NOT_FOUND;
	for (size_t i = 0; i < B_COUNT_OF(kDirectories); i++) {
		if (snprintf(path, sizeof(path), "%s/%s", kDirectories[i], name)
				>= (int)sizeof(path)) {
			continue;
		}
		status = read_file(path, fw.data, fw.size);
		if (status == B_OK)
			break;
	}
	if (status != B_OK) {
		Log("firmware: %s not found in the amdgpu firmware directories: %s",
			name, strerror(status));
		return status;
	}

	if (fw.size < sizeof(common_firmware_header)) {
		Log("firmware: %s: too small (%" B_PRIuSIZE " bytes)", path, fw.size);
		FreeFirmware(fw);
		return B_BAD_DATA;
	}

	const common_firmware_header* header
		= (const common_firmware_header*)fw.data;
	uint32 headerSize = B_LENDIAN_TO_HOST_INT32(header->header_size_bytes);
	fw.ucodeVersion = B_LENDIAN_TO_HOST_INT32(header->ucode_version);
	fw.ucodeOffset = B_LENDIAN_TO_HOST_INT32(header->ucode_array_offset_bytes);
	fw.ucodeSize = B_LENDIAN_TO_HOST_INT32(header->ucode_size_bytes);
	fw.headerMajor = B_LENDIAN_TO_HOST_INT16(header->header_version_major);
	fw.headerMinor = B_LENDIAN_TO_HOST_INT16(header->header_version_minor);

	if (headerSize > fw.size || fw.ucodeOffset > fw.size
		|| fw.ucodeSize > fw.size - fw.ucodeOffset) {
		Log("firmware: %s: bad header (header %" B_PRIu32 ", ucode %"
			B_PRIu32 " bytes at %" B_PRIu32 ", file %" B_PRIuSIZE ")", path,
			headerSize, fw.ucodeSize, fw.ucodeOffset, fw.size);
		FreeFirmware(fw);
		return B_BAD_DATA;
	}

	if (fw.headerMajor >= 1
		&& headerSize >= sizeof(firmware_header_feature)) {
		fw.featureVersion = B_LENDIAN_TO_HOST_INT32(
			((const firmware_header_feature*)fw.data)->ucode_feature_version);
	}

	if (has_jump_table(name) && fw.headerMajor == 1
		&& headerSize >= sizeof(gfx_firmware_header_v1_0)) {
		const gfx_firmware_header_v1_0* gfxHeader
			= (const gfx_firmware_header_v1_0*)fw.data;
		fw.jtOffset = B_LENDIAN_TO_HOST_INT32(gfxHeader->jt_offset);
		fw.jtSize = B_LENDIAN_TO_HOST_INT32(gfxHeader->jt_size);
		if (((uint64)fw.jtOffset + fw.jtSize) * 4 > fw.ucodeSize) {
			Log("firmware: %s: jump table (%" B_PRIu32 " dwords at %" B_PRIu32
				") is outside the ucode", path, fw.jtSize, fw.jtOffset);
			FreeFirmware(fw);
			return B_BAD_DATA;
		}
	}

	Log("firmware: %s: %" B_PRIuSIZE " bytes, header v%" B_PRIu32 ".%"
		B_PRIu32 ", ucode version %#" B_PRIx32 ", feature %" B_PRIu32 ", %"
		B_PRIu32 " bytes at %" B_PRIu32 ", jump table %" B_PRIu32
		" dwords at %" B_PRIu32, path, fw.size, fw.headerMajor,
		fw.headerMinor, fw.ucodeVersion, fw.featureVersion, fw.ucodeSize,
		fw.ucodeOffset, fw.jtSize, fw.jtOffset);
	return B_OK;
}


/*static*/ void
Gpu::FreeFirmware(Firmware& fw)
{
	free(fw.data);
	fw.data = NULL;
	fw.size = 0;
}


}	// namespace gfx8
