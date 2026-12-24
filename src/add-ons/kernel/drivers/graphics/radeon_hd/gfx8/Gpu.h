/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef GFX8_GPU_H
#define GFX8_GPU_H


// The kernel side of the 3D engine bring-up of AMD GFX8 APUs (Stoney Ridge,
// 1002:98e4), moved from the userland test tool gfx8test
// (src/tests/add-ons/accelerants/radeon_hd/gfx8). radeon_hd keeps driving
// the display; this uses its register and frame buffer mappings, and takes
// GPU memory from a region of the carve-out that only the engine uses.


#include <OS.h>
#include <SupportDefs.h>


namespace gfx8 {


// Memory the GPU can reach: a piece of the frame buffer BAR (the APU's
// "VRAM", a carve-out of system RAM), from the engine's region.
struct GpuMemory {
	void*		cpu;		// the kernel's view of it (write-combined)
	uint64		gpu;		// its address in the GPU's memory controller (MC)
	size_t		size;
};


// A firmware image read from disk, with its amdgpu common header parsed.
struct Firmware {
	const char*	name;		// e.g. "stoney_pfp.bin"
	uint8*		data;		// the whole file (malloc'ed)
	size_t		size;
	// from struct common_firmware_header
	uint32		ucodeVersion;
	uint32		ucodeOffset;	// ucode_array_offset_bytes
	uint32		ucodeSize;		// ucode_size_bytes
	uint32		headerMajor;
	uint32		headerMinor;
	uint32		featureVersion;	// ucode_feature_version, 0 if none
	// for gfx firmware (struct gfx_firmware_header_v1_0): jump table
	uint32		jtOffset;	// in dwords, 0 if none
	uint32		jtSize;		// in dwords
};


class Gpu {
public:
	// The engine's region is [regionOffset, regionOffset + regionSize) of
	// the carve-out, which starts at frameBuffer for the CPU and at
	// vramStart for the GPU.
								Gpu(volatile uint32* registers,
									uint8* frameBuffer, uint64 vramStart,
									uint64 regionOffset, uint64 regionSize);

	// Registers, by dword offset as in AMD's register headers (mmFOO).
			uint32				Read(uint32 reg) const;
			void				Write(uint32 reg, uint32 value);
			void				Modify(uint32 reg, uint32 mask, uint32 value);
				// reg = (reg & ~mask) | (value & mask)

	// The SMU's indirect registers (through mmMP0PUB_IND_INDEX/DATA, the
	// "SMC" index/data pair Linux uses for VI APUs).
			uint32				ReadSmc(uint32 reg);
			void				WriteSmc(uint32 reg, uint32 value);

	// Polls until (Read(reg) & mask) == value, or the timeout (in
	// microseconds) passes. Returns B_OK or B_TIMED_OUT.
			status_t			Wait(uint32 reg, uint32 mask, uint32 value,
									bigtime_t timeout = 1000000);

	// Takes `size` bytes (rounded up to 4 KB, aligned to `alignment`) from
	// the engine's region, zeroed. Never freed: the GPU and the SMU keep
	// these addresses for the rest of the boot.
			status_t			Allocate(size_t size, GpuMemory& memory,
									size_t alignment = 4096);

	// Reads amdgpu/<name> from the firmware directories (non-packaged
	// first) and parses its common header.
			status_t			LoadFirmware(const char* name, Firmware& fw);
	static	void				FreeFirmware(Firmware& fw);

	// MC address of the start of "VRAM", from mmMC_VM_FB_LOCATION.
			uint64				VramStart() const { return fVramStart; }

private:
			volatile uint32*	fRegs;
			uint8*				fFrameBuffer;
			uint64				fVramStart;
			uint64				fLimit;			// Allocate() stays below
			uint64				fNextFree;		// offset into the carve-out
};


// Logs a step's result to the syslog, e.g.
// Log("smu: TOC loaded, %u entries", count). Lines start with
// "radeon_hd: gfx8: ".
void Log(const char* format, ...) __attribute__((format(printf, 1, 2)));


}	// namespace gfx8


#endif	// GFX8_GPU_H
