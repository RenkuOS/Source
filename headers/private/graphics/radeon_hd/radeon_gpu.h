/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef RADEON_GPU_H
#define RADEON_GPU_H


// The render node of radeon_hd: /dev/gpu/radeon_hd/<n>. Each open file
// descriptor is one client; everything it allocates is freed when it is
// closed, which Haiku also does when the owning team dies.
//
// So far (milestone 1b) it manages the GPU memory above the display's
// part of the carve-out and brings up the gfx engine, through debug ioctls.
//
// Clients must open the node with O_CLOEXEC: a descriptor inherited by a
// spawned or forked team keeps the client (and its allocations) alive until
// that team exits too, and only the opening team may use it.
// Use the four-argument ioctl(fd, op, &data, sizeof(data)): the length must
// match the structure exactly, and the three-argument form passes 0.


#include <Drivers.h>


#define RADEON_GPU_DEVICE_DIRECTORY	"/dev/gpu/radeon_hd"

// The first part of the carve-out ("VRAM") stays with the display and
// gfx8test; the kernel allocator owns the rest.
#define RADEON_GPU_RESERVED_BYTES	(32 * 1024 * 1024)

// The last part of the carve-out belongs to the kernel's gfx engine (its
// firmware images, the SMU's table of contents and scratch, the clear state
// buffer, the ring). Once the engine is up, the SMU, the RLC and the CP
// keep these addresses for the rest of the boot, so this part is never
// managed by the allocator, nor reused.
#define RADEON_GPU_ENGINE_RESERVED_BYTES	(2 * 1024 * 1024)

#define RADEON_GPU_IOCTL_VERSION	1


// The RADEON_GPU_DEBUG_* ioctls are for tests (gpunodetest). They exist only
// in a driver built with RADEON_GPU_DEBUG_IOCTLS defined (set the jam
// variable of that name, e.g. "RADEON_GPU_DEBUG_IOCTLS = 1 ;" in
// UserBuildConfig); otherwise they return B_NOT_SUPPORTED.

enum {
	RADEON_GPU_GET_INFO = B_DEVICE_OP_CODES_END + 0x1000,
	RADEON_GPU_DEBUG_ALLOC,
	RADEON_GPU_DEBUG_FREE,
	RADEON_GPU_DEBUG_STATS,
	RADEON_GPU_DEBUG_GFX_TEST,
	RADEON_GPU_DEBUG_IRQ_TEST,
	RADEON_GPU_DEBUG_VM_TEST,
	// milestone 4a: buffer objects and the client's own GPU address space
	RADEON_GPU_BO_CREATE,
	RADEON_GPU_BO_FREE,
	RADEON_GPU_BO_MAP_CPU,
	RADEON_GPU_VA_MAP,
	RADEON_GPU_VA_UNMAP,
	RADEON_GPU_DEBUG_COPY_TEST,
	// milestone 4b: command submission
	RADEON_GPU_CS_SUBMIT,
	RADEON_GPU_WAIT,
	// device information
	RADEON_GPU_QUERY_INFO,
	// the GPU's clock counter, for timestamps
	RADEON_GPU_TIMESTAMP,
};


// RADEON_GPU_GET_INFO
struct radeon_gpu_info {
	uint32	version;			// out: RADEON_GPU_IOCTL_VERSION
	uint32	pci_device_id;		// out
	uint64	vram_size;			// out: whole carve-out, bytes
	uint64	vram_gpu_base;		// out: MC address of the carve-out
	uint64	managed_offset;		// out: start of the kernel-managed part
	uint64	managed_size;		// out
	// the part of a client's GPU address space it may map buffer
	// objects into (RADEON_GPU_VA_MAP), [va_start, va_end)
	uint64	va_start;			// out
	uint64	va_end;				// out
	uint32	vmids_free;			// out: address spaces still available
	uint32	_reserved;
};


// RADEON_GPU_DEBUG_ALLOC: page-granular; size and alignment are rounded up
// to 4 KB, alignment must be a power of two up to 16 MB (0 means 4 KB).
struct radeon_gpu_debug_alloc {
	uint64	size;				// in
	uint64	alignment;			// in
	uint32	handle;				// out: per client, never 0
	uint32	_reserved;
	uint64	offset;				// out: from the start of the carve-out
	uint64	gpu_address;		// out: MC address
};


// RADEON_GPU_DEBUG_FREE
struct radeon_gpu_debug_free {
	uint32	handle;				// in
};


// RADEON_GPU_DEBUG_STATS: free_bytes, largest_free and allocations count
// the memory of VRAM BOs that were freed (RADEON_GPU_BO_FREE) but whose
// client's work has not finished yet as still in use, until the kernel
// releases it.
struct radeon_gpu_debug_stats {
	uint64	managed_size;		// out: bytes the allocator manages
	uint64	free_bytes;			// out
	uint64	largest_free;		// out: largest free run, bytes
	uint32	allocations;		// out: live allocations, all clients
	uint32	client_allocations;	// out: live allocations of this client
	uint32	clients;			// out: open render-node descriptors
	uint32	_reserved;
};


// RADEON_GPU_DEBUG_GFX_TEST: brings up the gfx engine on the first call
// (firmware through the SMU, unless it is loaded already; RLC; CP gfx ring
// 0), then runs a ring test (scratch register) and a fence test (EOP write
// to memory, polled). Later calls only re-run the two tests (after
// restarting the RLC and the CP on the engine's memory if another program,
// such as gfx8test, took them over). The engine stays up for the rest of
// the boot, also when the last client closes; its memory is the
// RADEON_GPU_ENGINE_RESERVED_BYTES region, not the allocator's. After a
// failed SMU load, ring or fence test, every later call fails with
// B_DEV_NOT_READY until the next boot. The ioctl returns `status`.
#define RADEON_GPU_GFX_TEST_FIRMWARE	0x01
#define RADEON_GPU_GFX_TEST_START		0x02
#define RADEON_GPU_GFX_TEST_RING		0x04
#define RADEON_GPU_GFX_TEST_FENCE		0x08

struct radeon_gpu_debug_gfx_test {
	uint32	flags;				// in: 0
	uint32	result_steps;		// out: RADEON_GPU_GFX_TEST_* that passed
	uint64	fence_us;			// out: fence test's EOP latency
	int32	status;				// out
	uint32	_reserved;
};


// RADEON_GPU_DEBUG_IRQ_TEST: brings the gfx engine up as
// RADEON_GPU_DEBUG_GFX_TEST does if it isn't running, then submits `count`
// EOP fences on gfx ring 0 one at a time and waits for each by interrupt
// (1 s each; at the first timeout it stops and reports B_TIMED_OUT). Fails
// with B_DEV_NOT_READY if the interrupt handler ring (IH) isn't running,
// which leaves the engine's fences polled. The IH statistics are
// cumulative since the IH started. The ioctl returns `status`.
#define RADEON_GPU_IRQ_TEST_MAX_COUNT	100000

struct radeon_gpu_debug_irq_test {
	uint32	count;				// in: fences to submit and wait for one by
								// one (0 = only report the statistics), at
								// most RADEON_GPU_IRQ_TEST_MAX_COUNT
	uint32	completed;			// out
	uint64	latency_min_us;		// out: submit to wake
	uint64	latency_avg_us;		// out
	uint64	latency_max_us;		// out
	uint64	interrupts;			// out: interrupts the IH handler took
	uint64	ih_entries;			// out: IH ring entries processed
	uint64	ih_overflows;		// out: IH ring overflows
	uint64	eop_interrupts;		// out: gfx ring EOP entries
	uint64	vm_faults;			// out: VM fault entries
	uint64	unknown_sources;	// out: entries from other sources
	int32	status;				// out
	uint32	msi;				// out: 1 if MSI is used
};



// RADEON_GPU_DEBUG_VM_TEST: brings the gfx engine up as
// RADEON_GPU_DEBUG_IRQ_TEST does, then tests GPU virtual memory in VM
// context 1 (VMID 1) on a test address space made once per boot from the
// engine's region: an IB at VA 0x300000 writes to a VRAM page (VA 0x100000)
// and a system page (VA 0x200000), which the CPU checks; a second IB
// writes to the unmapped VA 0x900000, which must raise a VM fault (read
// and cleared by the IH handler, for VMID 1 and page 0x900) that the dummy
// page absorbs without stalling the CP. FAULT_CLEARED: after the IH's
// clear the fault registers read 0, and a third IB's fault (VA 0xa00000) is
// recorded afresh. VMID 1 points back at an empty page directory
// afterwards. Fails with B_DEV_NOT_READY if the IH or the GMC isn't
// running; if an IB's fence times out, the engine is dead until the next
// boot. The ioctl returns `status` (B_ERROR if any step failed).
#define RADEON_GPU_VM_TEST_GMC_INIT			0x01
#define RADEON_GPU_VM_TEST_VRAM_WRITE		0x02
#define RADEON_GPU_VM_TEST_SYSTEM_WRITE		0x04
#define RADEON_GPU_VM_TEST_FAULT_RAISED		0x08
#define RADEON_GPU_VM_TEST_NO_STALL			0x10
#define RADEON_GPU_VM_TEST_FAULT_CLEARED	0x20

struct radeon_gpu_debug_vm_test {
	uint32	flags;				// in: 0
	uint32	result;				// out: RADEON_GPU_VM_TEST_* that passed
	uint64	fault_va;			// out: the fault's address (page aligned)
	uint32	fault_vmid;			// out
	uint32	fault_status;		// out: VM_CONTEXT1_PROTECTION_FAULT_STATUS
	uint64	vm_faults;			// out: the IH's VM fault count after it
	uint64	latency_us;			// out: mapped IB, submit to fence wake
	int32	status;				// out
	uint32	_reserved;
};


// --- Buffer objects (milestone 4a) ----------------------------------------
//
// A buffer object (BO) is GPU memory owned by one client, named by a handle
// that is only valid on that file descriptor (handles of BOs and of debug
// allocations come from one counter and are never 0). It lives in the
// carve-out ("VRAM", RADEON_GPU_DOMAIN_VRAM, from the same allocator as the
// debug allocations) or in system memory pages locked for the GPU
// ("GTT", RADEON_GPU_DOMAIN_GTT, not contiguous, mapped cached and snooped).
// Closing the descriptor (or the team dying) frees every BO, unmaps it from
// the GPU and from the team, and releases the client's address space.
//
// Each client has its own GPU address space (a VMID with its own page
// tables), made on its first RADEON_GPU_VA_MAP; there are 14 (VMIDs 2-15;
// VMID 1 stays with RADEON_GPU_DEBUG_VM_TEST), and VA_MAP fails with
// B_BUSY while all are taken.

#define RADEON_GPU_DOMAIN_VRAM		0x1
#define RADEON_GPU_DOMAIN_GTT		0x2

// The largest VRAM BO: 64 MB.
#define RADEON_GPU_BO_MAX_SIZE		(64 * 1024 * 1024)

// The most GTT memory (locked system pages) one client may have; BO_CREATE
// fails with B_NO_MEMORY beyond it. Freed BOs count until their memory is
// released (see RADEON_GPU_BO_FREE).
#define RADEON_GPU_GTT_MAX_BYTES	(256 * 1024 * 1024)

// The largest GTT BO: all of a client's GTT. Kernels before
// radeon_gpu_device_info::max_gtt_bo_size refuse GTT BOs over
// RADEON_GPU_BO_MAX_SIZE too (and report max_gtt_bo_size 0).
#define RADEON_GPU_GTT_BO_MAX_SIZE	RADEON_GPU_GTT_MAX_BYTES

// RADEON_GPU_BO_CREATE: size is rounded up to 4 KB; alignment as for
// RADEON_GPU_DEBUG_ALLOC (only applies to VRAM; GTT is page aligned). The
// contents are zeroed. If the memory is short while BOs the client freed
// are still waiting for its work, it first waits for that work (up to the
// hang timeout) and tries again.
struct radeon_gpu_bo_create {
	uint64	size;				// in
	uint64	alignment;			// in
	uint32	domain;				// in: one RADEON_GPU_DOMAIN_*
	uint32	flags;				// in: 0
	uint32	handle;				// out
	uint32	_reserved;
	uint64	allocated_size;		// out: size after rounding
};

// RADEON_GPU_BO_FREE: returns at once. The handle is invalid from then on,
// the BO's VA mappings are gone (CS_SUBMIT and the copy test no longer
// count them as mapped) and its RADEON_GPU_BO_MAP_CPU area is deleted. Its
// PTEs and memory stay until the client's work submitted before the call
// has finished, so that the GPU can still use it; then the kernel clears
// the PTEs and releases the memory (also if the work hung and the engine
// was stopped). Its VA ranges can be mapped again once released (VA_MAP
// waits for that). B_NO_MEMORY, leaving the BO as it was, only if the
// kernel cannot record it.
struct radeon_gpu_bo_free {
	uint32	handle;				// in
};

// RADEON_GPU_BO_MAP_CPU: maps the whole BO into the calling team, read and
// write, and returns the area; a second call returns the same area. VRAM
// BOs are mapped write-combining through the frame buffer BAR, GTT BOs
// cached. The area belongs to the driver: the client must not delete,
// resize or clone it, and it disappears with the BO.
struct radeon_gpu_bo_map_cpu {
	uint32	handle;				// in
	int32	area;				// out
	uint64	address;			// out: where it is mapped in the team
	uint64	size;				// out
};

// RADEON_GPU_VA_MAP: maps [offset, offset + size) of the BO at `va` in the
// client's GPU address space. va, offset and size must be 4 KB aligned,
// size non-zero, the range inside the BO and inside [va_start, va_end) of
// radeon_gpu_info, and not overlap an existing mapping (B_BAD_VALUE /
// B_BUSY for an overlap). A BO may be mapped several times. The TLB is
// invalidated before the ioctl returns. A range that overlaps one still
// waiting to be released after VA_UNMAP or BO_FREE is mapped once that has
// happened: the call waits for the client's work submitted before the
// unmap (up to the hang timeout; B_BUSY if it still hasn't finished).
#define RADEON_GPU_VA_READ			0x1
#define RADEON_GPU_VA_WRITE			0x2
#define RADEON_GPU_VA_EXECUTE		0x4
struct radeon_gpu_va_map {
	uint32	handle;				// in
	uint32	flags;				// in: RADEON_GPU_VA_*, at least READ
	uint64	va;					// in
	uint64	offset;				// in: into the BO
	uint64	size;				// in
};

// RADEON_GPU_VA_UNMAP: removes the mapping that starts at `va` with exactly
// `size` (B_ENTRY_NOT_FOUND otherwise) and returns at once: CS_SUBMIT and
// the copy test no longer count it as mapped. Its PTEs stay until the
// client's work submitted before the call has finished; then they are
// cleared (later accesses fault into the dummy page) and the range can be
// mapped again (VA_MAP waits for that).
struct radeon_gpu_va_unmap {
	uint64	va;					// in
	uint64	size;				// in
};

// RADEON_GPU_DEBUG_COPY_TEST: the kernel runs one IB in the client's
// address space (its VMID) that copies `size` bytes from GPU VA `src` to
// GPU VA `dst` with CP DMA (DMA_DATA), and waits for its fence by interrupt
// (1 s). Proves that a client's mappings work until command submission
// (milestone 4b) exists. size: 4 KB aligned, at most 1 MB; both ranges must
// be mapped (src readable, dst writeable), else B_BAD_ADDRESS without
// touching the GPU. Brings the engine up as RADEON_GPU_DEBUG_GFX_TEST does.
// A fence timeout makes the engine dead. The ioctl returns `status`.
struct radeon_gpu_debug_copy_test {
	uint64	src;				// in: GPU VA
	uint64	dst;				// in: GPU VA
	uint64	size;				// in
	uint64	latency_us;			// out: submit to fence wake
	uint32	vmid;				// out: the client's VMID
	int32	status;				// out
};

// --- Command submission (milestone 4b) ------------------------------------
//
// A client runs its own indirect buffers (IBs) on gfx ring 0, in its own
// address space: the kernel writes the INDIRECT_BUFFER packets with the
// client's VMID, so an IB can only reach what the client mapped. The GPU's
// command processor refuses privileged register writes and instructions
// from an IB in a client VMID; one makes the client guilty (as a hang
// does).
//
// Sequence numbers are device-wide and 64-bit, never 0, increasing in
// submission order; any client may wait for any of them.
//
// No memory is freed while the GPU may still use it. BO_FREE and VA_UNMAP
// return at once, and the kernel keeps the PTEs and the memory until the
// client's work submitted before them has finished. Closing the
// descriptor first waits for all of the client's work (up to the hang
// timeout).
//
// Hangs: a submission not finished after RADEON_GPU_HANG_TIMEOUT_US is a
// hang, noticed by RADEON_GPU_WAIT, RADEON_GPU_CS_SUBMIT or a close. The
// kernel tries to kill the guilty client's shader waves; if the GPU still
// doesn't finish, the engine is stopped for the rest of the boot (every
// waiter wakes; CS_SUBMIT fails with B_DEV_NOT_READY). The client whose
// work hung or faulted is guilty: its CS_SUBMIT fails with B_NOT_ALLOWED
// from then on; other clients see RADEON_GPU_CLIENT_RESET if the engine
// stopped.

#define RADEON_GPU_HANG_TIMEOUT_US	(5 * 1000 * 1000)
#define RADEON_GPU_CS_MAX_IBS		4
#define RADEON_GPU_CS_MAX_IB_DWORDS	0xfffff

struct radeon_gpu_cs_ib {
	uint64	va;					// in: GPU VA, 4-byte aligned, inside the
								// client's mappings with
								// RADEON_GPU_VA_EXECUTE (else B_BAD_ADDRESS)
	uint32	dwords;				// in: 1..RADEON_GPU_CS_MAX_IB_DWORDS
	uint32	flags;				// in: 0
};

// RADEON_GPU_CS_SUBMIT: runs the IBs in order on gfx ring 0 in the client's
// address space (B_NO_INIT before its first RADEON_GPU_VA_MAP). Returns once
// the work is on the ring; `sequence` is signalled when all IBs have
// finished and their writes are visible to the CPU. If VA ranges unmapped
// or freed (VA_UNMAP, BO_FREE) are still waiting for earlier work, it
// first waits for that work (up to the hang timeout; B_BUSY, retry, if it
// still hasn't finished), since the new work must not reach them.
// Optional user fence: after the IBs the GPU writes the 64-bit sequence at
// `fence_offset` in the BO `fence_handle`, VRAM or GTT. The write goes
// through the client's own address space: some VA_MAP of that BO with
// RADEON_GPU_VA_WRITE must cover [fence_offset,
// fence_offset + 8) (B_BAD_VALUE otherwise; any such mapping will do, they
// all reach the same memory). A kernel IB in the client's VMID writes it
// (end-of-pipe, after the caches are flushed), then the ring writes the
// kernel's fence, so a signalled sequence implies the user fence was
// written. B_DEV_NOT_READY once the engine is stopped (checked first),
// B_NOT_ALLOWED once the client is guilty, B_BUSY if the ring stayed full
// for the hang timeout while the GPU was still making progress (retry).
struct radeon_gpu_cs_submit {
	uint64	ibs;				// in: user pointer to
								// radeon_gpu_cs_ib[ib_count]
	uint32	ib_count;			// in: 1..RADEON_GPU_CS_MAX_IBS
	uint32	flags;				// in: 0
	uint32	fence_handle;		// in: BO for the user fence, 0: none
	uint32	fence_offset;		// in: 8-aligned, inside a writeable
								// mapping of the BO
	uint64	_reserved[2];		// in: 0
	uint64	sequence;			// out
};

// RADEON_GPU_WAIT: waits until `sequence` (any client's) has signalled or
// the timeout passes; returns B_OK either way, with `busy` set if it
// hasn't signalled. Sequence 0 only reports. B_BAD_VALUE for a sequence not
// yet issued. Waiting is where hangs are noticed: a wait may end early
// with the engine stopped (`client_state` says so, `busy` 0: a stopped
// engine has signalled everything).
#define RADEON_GPU_WAIT_ABSOLUTE	0x1		// timeout is a system_time()

#define RADEON_GPU_CLIENT_GUILTY	0x1		// its work hung or faulted
#define RADEON_GPU_CLIENT_RESET		0x2		// the engine stopped (or was
											// reset) since this descriptor
											// was opened
struct radeon_gpu_wait {
	uint64	sequence;			// in
	int64	timeout;			// in: microseconds (or an absolute
								// system_time()), 0 = poll
	uint32	flags;				// in: RADEON_GPU_WAIT_*
	uint32	busy;				// out: 1 if not signalled
	uint64	signalled;			// out: last signalled sequence
	uint64	submitted;			// out: last issued sequence (device-wide)
	uint32	client_state;		// out: RADEON_GPU_CLIENT_*
	uint32	_reserved;
};

// --- Device information ----------------------------------------------------
//
// RADEON_GPU_QUERY_INFO: what Mesa's ac_query_gpu_info() reads from Linux's
// amdgpu (AMDGPU_INFO_DEV_INFO, AMDGPU_INFO_FW_VERSION and the register
// reads of libdrm's amdgpu_query_gpu_info_init()), as this kernel set the
// GPU up. Brings the gfx engine up as RADEON_GPU_VA_MAP does if it isn't
// running (B_DEV_NOT_READY if it cannot). The register values are those
// the kernel programmed or read when it last started the engine, not read
// again for the call. A field the kernel does not know is 0.

struct radeon_gpu_fw_version {
	uint32	version;			// the file header's ucode_version
	uint32	feature;			// its ucode_feature_version
};

struct radeon_gpu_device_info {
	uint32	version;			// out: RADEON_GPU_IOCTL_VERSION
	uint32	pci_device_id;		// out
	uint32	pci_revision;		// out: PCI config space revision
	uint32	pci_domain;			// out
	uint32	pci_bus;			// out
	uint32	pci_device;			// out
	uint32	pci_function;		// out
	uint32	chip_rev;			// out: internal revision (A0 = 0); 0, not
								// read (see the driver)
	uint32	chip_external_rev;	// out: Stoney: chip_rev + 0x61
	uint32	_reserved0;

	// Memory, bytes. VRAM is what BOs come from (radeon_gpu_info::
	// managed_size); all of it is CPU visible.
	uint64	vram_size;			// out
	uint64	vram_visible_size;	// out
	uint64	gtt_size;			// out: per client, RADEON_GPU_GTT_MAX_BYTES
	uint64	max_bo_size;		// out: RADEON_GPU_BO_MAX_SIZE (VRAM; see
								// max_gtt_bo_size for GTT)
	uint64	va_start;			// out: as radeon_gpu_info
	uint64	va_end;				// out
	uint32	va_alignment;		// out: bytes (4096)
	uint32	gpu_counter_freq;	// out: kHz, of the counter RADEON_GPU_TIMESTAMP
								// reads and the CP's timestamps count
								// (Stoney: 100000; 0 from kernels without
								// RADEON_GPU_TIMESTAMP)
	uint64	max_engine_clock;	// out: kHz, 0 (not known)
	uint64	max_memory_clock;	// out: kHz, 0 (not known)

	// Shader engines, arrays, CUs and render backends, as Linux's
	// gfx_v8_0_get_cu_info() and gfx_v8_0_setup_rb() count them.
	uint32	num_shader_engines;	// out
	uint32	num_shader_arrays_per_engine;	// out
	uint32	max_cu_per_sh;		// out
	uint32	cu_active_number;	// out
	uint32	cu_ao_mask;			// out: always-on CUs, as Linux
	uint32	cu_bitmap[4][4];	// out: [SE][SH] active CUs
	uint32	num_rb_pipes;		// out: render backends the chip has
	uint32	enabled_rb_pipes_mask;	// out
	uint32	backend_disable[4];	// out: CC_RB_BACKEND_DISABLE per SE
	uint32	num_hw_gfx_contexts;	// out: CP_MAX_CONTEXT + 1
	uint32	ce_ram_size;		// out: bytes

	// Registers as programmed (read back after the kernel set them).
	uint32	gb_addr_config;		// out: GB_ADDR_CONFIG
	uint32	mc_arb_ramcfg;		// out: MC_ARB_RAMCFG
	uint32	gb_tile_mode[32];	// out: GB_TILE_MODE0-31
	uint32	gb_macrotile_mode[16];	// out: GB_MACROTILE_MODE0-15
	uint32	pa_sc_raster_config[4];	// out: per SE
	uint32	pa_sc_raster_config_1[4];	// out: per SE

	// The firmware the kernel loaded (through the SMU), from the headers of
	// the amdgpu firmware files it put in place.
	struct radeon_gpu_fw_version	me;		// out
	struct radeon_gpu_fw_version	pfp;	// out
	struct radeon_gpu_fw_version	ce;		// out
	struct radeon_gpu_fw_version	rlc;	// out
	struct radeon_gpu_fw_version	mec;	// out
	struct radeon_gpu_fw_version	sdma;	// out: SDMA0
	uint32	smc_version;		// out: the SMU firmware header's Version
								// word (bits 23:0: major.minor.patch)
	uint64	max_gtt_bo_size;	// out: RADEON_GPU_GTT_BO_MAX_SIZE; 0 from
								// kernels that cap GTT BOs at max_bo_size
};

// --- Timestamps --------------------------------------------------------------
//
// RADEON_GPU_TIMESTAMP: reads the GPU's 64-bit clock counter (Linux's
// AMDGPU_INFO_TIMESTAMP: RLC_GPU_CLOCK_COUNT, captured), the counter the
// CP's timestamp writes (EVENT_WRITE_EOP, RELEASE_MEM, COPY_DATA from
// TIMESTAMP) and the shaders' s_memrealtime also count, at
// radeon_gpu_device_info::gpu_counter_freq. system_time() is read just
// before and just after the capture, with interrupts off, so the counter
// was captured within [system_time_before, system_time_after] (for
// calibrated timestamps). Brings the gfx engine up as RADEON_GPU_QUERY_INFO
// does if it isn't running; B_DEV_NOT_READY if it cannot, or once the
// engine is stopped. A kernel without this ioctl returns
// B_DEV_INVALID_IOCTL (the ioctl version stays 1: clients find it by
// calling it).
struct radeon_gpu_timestamp {
	uint32	flags;				// in: 0
	uint32	_reserved;
	uint64	gpu_counter;		// out
	int64	system_time_before;	// out
	int64	system_time_after;	// out
};

#endif	// RADEON_GPU_H
