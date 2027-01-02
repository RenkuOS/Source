/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_ARCH_X86_64_S3_CONTEXT_H
#define _KERNEL_ARCH_X86_64_S3_CONTEXT_H

#define S3_HDR_OFFSET		0x100
#define S3_TRAMPOLINE_PAGES	4

/* Offsets inside S3CpuContext (verified by s3_suspend_test). */
#define S3_CTX_RBX			0x00
#define S3_CTX_RBP			0x08
#define S3_CTX_R12			0x10
#define S3_CTX_R13			0x18
#define S3_CTX_R14			0x20
#define S3_CTX_R15			0x28
#define S3_CTX_RSP			0x30
#define S3_CTX_RIP			0x38
#define S3_CTX_RFLAGS		0x40
#define S3_CTX_CR0			0x48
#define S3_CTX_CR3			0x50
#define S3_CTX_CR4			0x58
#define S3_CTX_GDTR			0x60
#define S3_CTX_IDTR			0x6c
#define S3_CTX_TR			0x78
#define S3_CTX_GS_BASE		0x80

/* Offsets inside S3TrampolineHeader (verified by s3_suspend_test). */
#define S3_HDR_GDTR			0x00
#define S3_HDR_TEMP_PML4	0x08
#define S3_HDR_EFER_MASK	0x0c
#define S3_HDR_ENTRY_32		0x10
#define S3_HDR_ENTRY_64		0x14
#define S3_HDR_CONTEXT_PTR	0x18
#define S3_HDR_RESTORE_FN	0x20
#define S3_HDR_GDT			0x28

#ifndef _ASSEMBLER
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __HAIKU__
#include <SupportDefs.h>
#else
typedef int32_t int32;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;
#endif

struct S3DescriptorPtr {
	uint16	limit;
	uint64	base;
} __attribute__((packed));

struct S3CpuContext {
	uint64			rbx;
	uint64			rbp;
	uint64			r12;
	uint64			r13;
	uint64			r14;
	uint64			r15;
	uint64			rsp;
	uint64			rip;
	uint64			rflags;
	uint64			cr0;
	uint64			cr3;
	uint64			cr4;
	S3DescriptorPtr	gdtr;
	uint16			_pad0;
	S3DescriptorPtr	idtr;
	uint16			_pad1;
	uint16			tr;
	uint16			_pad2[3];
	uint64			gs_base;
};

struct S3TrampolineHeader {
	uint16	gdt_limit;
	uint32	gdt_base;
	uint16	_pad0;
	uint32	temp_pml4;
	uint32	efer_mask;
	uint32	entry_32;
	uint32	entry_64;
	uint64	context_ptr;
	uint64	restore_fn;
	uint64	gdt[4];
} __attribute__((packed));

static const uint64 kS3MinTrampolinePhys = 0x10000ULL;
static const uint64 kS3MaxTrampolinePhys = 0x90000ULL;
static const uint64 kS3TrampolineBytes = (uint64)S3_TRAMPOLINE_PAGES * 0x1000ULL;
static const uint64 kS3DefaultFallbackTrampolinePhys = 0x80000ULL;
static const uint32 kS3NoSafeTrampolinePhys = 0xffffffffU;
static const uint64 kS3EfiSmpTrampolineStart = 0x8000ULL;
static const uint64 kS3EfiSmpTrampolineEnd = 0xa000ULL;
static const uint64 kS3TssBusyBit = 0x0000020000000000ULL;

struct S3PhysRange {
	uint64	start;
	uint64	end;
};

static inline bool
s3_ranges_overlap(uint64 aStart, uint64 aEnd, uint64 bStart, uint64 bEnd)
{
	return aStart < bEnd && bStart < aEnd;
}

static inline bool
s3_is_valid_trampoline_phys(uint64 phys)
{
	if ((phys & 0xfffULL) != 0)
		return false;
	if (phys < kS3MinTrampolinePhys
		|| phys > kS3MaxTrampolinePhys - kS3TrampolineBytes) {
		return false;
	}
	if (s3_ranges_overlap(phys, phys + kS3TrampolineBytes,
			kS3EfiSmpTrampolineStart, kS3EfiSmpTrampolineEnd)) {
		return false;
	}
	return true;
}

static inline bool
s3_trampoline_candidate_valid(uint64 cand, const S3PhysRange* usable,
	size_t usableCount, const S3PhysRange* reserved, size_t reservedCount)
{
	if (!s3_is_valid_trampoline_phys(cand))
		return false;
	const uint64 candEnd = cand + kS3TrampolineBytes;

	bool inUsable = false;
	for (size_t i = 0; i < usableCount; i++) {
		if (usable[i].start <= usable[i].end
			&& usable[i].start <= cand && candEnd <= usable[i].end) {
			inUsable = true;
			break;
		}
	}
	if (!inUsable)
		return false;

	for (size_t i = 0; i < reservedCount; i++) {
		if (reserved[i].start < reserved[i].end
			&& s3_ranges_overlap(cand, candEnd, reserved[i].start,
				reserved[i].end)) {
			return false;
		}
	}

	return true;
}

static inline uint64
s3_select_low_trampoline_phys(const S3PhysRange* usable, size_t usableCount,
	const S3PhysRange* reserved, size_t reservedCount)
{
	if (usable == NULL || usableCount == 0)
		return 0;
	if (reservedCount > 0 && reserved == NULL)
		return 0;

	/* Pass 1: highest 64 KiB-aligned address in [0x20000, 0x80000]. */
	for (uint64 cand = 0x80000ULL; cand >= 0x20000ULL; cand -= 0x10000ULL) {
		if (s3_trampoline_candidate_valid(cand, usable, usableCount,
				reserved, reservedCount)) {
			return cand;
		}
	}

	/* Pass 2: highest 4 KiB-aligned address in [0x20000, 0x8c000]. */
	for (uint64 cand = 0x8c000ULL; cand >= 0x20000ULL; cand -= 0x1000ULL) {
		if (s3_trampoline_candidate_valid(cand, usable, usableCount,
				reserved, reservedCount)) {
			return cand;
		}
	}

	/* Pass 3: highest 4 KiB-aligned address in [0x10000, 0x1c000]. */
	for (uint64 cand = 0x1c000ULL; cand >= 0x10000ULL; cand -= 0x1000ULL) {
		if (s3_trampoline_candidate_valid(cand, usable, usableCount,
				reserved, reservedCount)) {
			return cand;
		}
	}

	return 0;
}

static inline void
s3_clear_tss_busy_bit(uint64* gdtEntry)
{
	if (gdtEntry != NULL)
		*gdtEntry &= ~kS3TssBusyBit;
}

static inline void
s3_set_tss_busy_bit(uint64* gdtEntry)
{
	if (gdtEntry != NULL)
		*gdtEntry |= kS3TssBusyBit;
}

/* 4-page layout: +0x0000 code/hdr, +0x1000 PML4, +0x2000 PDPT, +0x3000 PD. */
static inline bool
s3_build_temp_page_tables(uint64* pml4, uint64* pdpt, uint64* pd,
	const uint64* kernelPml4, uint64 trampolinePhys)
{
	if (pml4 == NULL || pdpt == NULL || pd == NULL || kernelPml4 == NULL)
		return false;
	if (!s3_is_valid_trampoline_phys(trampolinePhys))
		return false;

	memset(pml4, 0, 512 * sizeof(uint64));
	memset(pdpt, 0, 512 * sizeof(uint64));
	memset(pd, 0, 512 * sizeof(uint64));

	for (int i = 256; i < 512; i++)
		pml4[i] = kernelPml4[i];

	uint64 pdptPhys = trampolinePhys + 0x2000ULL;
	uint64 pdPhys = trampolinePhys + 0x3000ULL;
	pml4[0] = (pdptPhys & ~0xfffULL) | 0x3ULL;
	pdpt[0] = (pdPhys & ~0xfffULL) | 0x3ULL;
	pd[0] = 0x83ULL;
	return true;
}

static inline bool
s3_validate_flags(uint32 flags, uint32 validMask)
{
	return (flags & ~validMask) == 0;
}

static inline bool
s3_should_block_quirked_hardware(bool isQuirked, uint32 flags,
	uint32 bypassMask)
{
	return isQuirked && (flags & bypassMask) == 0;
}

static inline uint32
s3_timeout_ms_to_rtc_seconds(uint32 timeoutMs)
{
	if (timeoutMs == 0)
		return 0;
	return (uint32)(((uint64)timeoutMs + 999ULL) / 1000ULL);
}

#endif	/* !_ASSEMBLER */
#endif	/* _KERNEL_ARCH_X86_64_S3_CONTEXT_H */
