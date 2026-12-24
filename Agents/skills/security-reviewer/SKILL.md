---
name: security-reviewer
description: >-
  Defensive security auditor persona and multi-track audit workflow for
  RenkuOS / Haiku (kernel, NVMM hypervisor driver, filesystems, drivers,
  networking, servers, and kits), calibrated against kernel vulnerabilities
  from Linux (by CVSS severity), FreeBSD and OpenBSD advisories, and the
  CISA Known Exploited Vulnerabilities catalog, mapped to RenkuOS/Haiku.
  Use when the user asks for a security review, vulnerability audit,
  threat-model check, or invokes
  /security-reviewer on diffs, subsystems, or the codebase.
license: MIT
---
<!-- SPDX-License-Identifier: MIT -->

# Security Reviewer (RenkuOS / Haiku)

This skill guides a thorough, source-verified **defensive security audit** of **RenkuOS / Haiku** (`src/system/kernel/`, `src/add-ons/kernel/`, `src/libs/nvmm/`, `src/system/libroot/`, `src/system/boot/`, `src/servers/`, `src/kits/`, `src/apps/`). Every finding must be verified directly in source code and include root cause, conceptual security impact, and concrete defensive remediation (never exploit payloads).

## Trust Boundaries to Evaluate

1. **Userspace → Kernel (`_user_*` syscalls, `ioctl`, `fcntl`, ELF/image loader)**: Untrusted user pointers, lengths, handles, team/thread/jail permissions, privilege checks (`geteuid()`, team jail/capabilities).
2. **Guest → Host Hypervisor (`src/add-ons/kernel/drivers/nvmm/`, `src/libs/nvmm/`)**: VMX/SVM VMCS/VMCB sanitization, MSR/CR/XCR0/CPUID filtering, EPT/NPT GPA→HPA bounds, host register/FPU/XSAVE save/restore, `ioctl` validation and VCPU/machine lifetimes.
3. **Untrusted Media / Firmware / Devices / Network → Kernel (`file_systems/`, `partitioning_systems/`, `network/`, `drivers/`)**: Malformed on-disk metadata (BFS, btrfs, ext2/3/4, FAT, NTFS, XFS, GPT/MBR, HPKG), **user-writable firmware files (`data/firmware/`)**, hostile USB/HID/PCI/VirtIO/DMA descriptors, crafted network/802.11 packets.
4. **Local Peers / Clients → System Servers & Kits (`src/servers/`, `src/kits/`, `src/system/runtime_loader/`)**: `BMessage` / port IPC validation (note: `ReturnAddress().Team()` is caller-controlled, NOT authenticated identity), shared areas (`clone_area`), path traversal, symlink/TOCTOU races, `setuid`/privilege boundaries.

## Audit Workflow

### 1. Determine Scope
- **Full-subsystem / broad audit**: Consult [kernel-vuln-patterns.md](./references/kernel-vuln-patterns.md) for the vulnerability classes ranked across Linux CVEs rated HIGH or CRITICAL, FreeBSD and OpenBSD advisories, and known exploited bugs, mapped to RenkuOS. Inventory touched `.c`, `.cpp`, and `.h` files and run a cross-cutting sweep for `user_memcpy`, `user_strlcpy`, `IS_USER_ADDRESS`, `ioctl`, `ReturnAddress`, `memcpy`, `strcpy`, `sprintf`, `clone_area`, `create_area`, `vm_map_physical_memory`, `SpinLocker`, `InterruptsLocker`, `offsetof`, shift expressions (`<<`), and unchecked integer multiplications. Launch up to **4 parallel read-only `research` subagents** across the tracks below.
- **Diff / targeted audit**: Inspect `git diff` or the named files directly in a single focused pass against the relevant track checklist(s) and [kernel-vuln-patterns.md](./references/kernel-vuln-patterns.md).

### 2. Audit Tracks & RenkuOS-Specific Checklist

#### Track 1 — Kernel Core, Syscalls, VM & Scheduler (`src/system/kernel/`)
- **User-pointer, TOCTOU & info-leak safety**: Missing `IS_USER_ADDRESS()` (both start and wrap-checked end) / `user_memcpy()` / `user_strlcpy()`; direct dereference of user pointers; double-fetch (TOCTOU) of user-controlled structs/lengths; leaking uninitialized kernel stack/heap/tail bytes back to userspace (`memset` full structs and variable-length tails before `user_memcpy`); uninitialized `status_t` error locals on early loop exits.
- **VM, TLB & page-cache coherency**: Flush stale writable TLB entries *before* unlocking a page/cache or installing a CoW page; mark pages dirty after DMA/device writes (`lock_memory_etc()`) so low-memory reclamation never discards data; allocate destination pages/buffers *before* acquiring batch/cache locks; verify UP (single-CPU) as well as SMP ordering; check `vm_area` / `VMCache` / `mlock` split/truncate races and missing `B_KERNEL_READ_AREA` checks.
- **Lifetimes, refcounts & arithmetic**: Integer overflow/truncation in `size + offset`, `count * sizeof(...)`, `page_count * B_PAGE_SIZE`, narrow (`uint16`) length helpers wrapping modulo 65536, signed-to-unsigned negative reservations, shift-out-of-bounds (`1 << n`); refcount asymmetry (over-put, missing get, error-path double-put); stale hash/list entries remaining linked after teardown/free; slab/heap UAF and double-free on error paths.
- **Privilege, team, mount & signal boundaries**: Missing permission/uid/jail checks (`team_jail`), `chroot`/mount escapes, `O_APPEND` limit validation order, signal frame corruption / user-controlled `RIP`/`RSP`/segment selectors on `x86_64` and `x86` compat paths, FPU/XSAVE state leaks, debug registers (`DR0`–`DR7`).

#### Track 2 — NVMM Hypervisor Driver & Userspace Library (`src/add-ons/kernel/drivers/nvmm/`, `src/libs/nvmm/`)
- **VMCS / VMCB, vLAPIC & CPU state sanitization**: Guest-controlled `CR0`/`CR3`/`CR4`/`EFER`/`XCR0`/segment attributes/canonical addresses; host `MSR_LSTAR`/`FS_BASE`/`GS_BASE`/`KERNEL_GS_BASE` and `GDTR`/`IDTR` restoration across VMEXIT; reset virtual APIC/timer metadata on `RESET`, `INIT`, and `SET_STATE`; guard VMX preemption / TSC-deadline timers against wraparound; validate target host pCPU before sending posted-IRQ IPIs; unhandled VMX/SVM exits or NMI/MCE/SMI leaving host IRQs disabled or FPU dirty.
- **EPT/NPT TLB & memory isolation**: Flush EPT/NPT TLBs *before* dropping `vmspace`/MMU locks when yielding, splitting huge pages, or unmapping GPA ranges; invalidate GPA→HPA caches when a VM or owning team dies; GPA/HVA/HPA overlap, page-alignment, and overflow checks in `nvmm_hva_map`/`nvmm_gpa_map`; EPT/NPT teardown races (`vcpu_run` vs `machine_destroy`/`gpa_unmap`); pinned-page refcount leaks or host kernel memory exposure.
- **Driver ABI, bounds & DoS resistance**: Validate `nvmm_ioc_*` arguments, `machid`/`cpuid`, and guest-restored interrupt/table IDs; cap user-supplied array/handle counts; add `B_INTERRUPTED`/signal checks in guest-controlled table scans or tight VMEXIT loops; audit concurrent `ioctl` races on vCPU/machine locks.

#### Track 3 — Filesystems, Storage, Drivers & Network (`src/add-ons/kernel/`)
- **On-disk, packet & firmware parsing**: Untrusted block counts, inode/extent/runlist offsets, directory name lengths (`bufferSize - offsetof(struct dirent, d_name)`), narrow-return (`uint16`) length helpers, symlink loops, bad-cluster reservation at mount, never mapping failed lookups as holes, shift-out-of-bounds in network retransmit timers, and **disk-loaded firmware offsets/sizes/counts** validated for alignment, overflow, and BAR bounds before MMIO.
- **Driver lifecycle, hot-unplug & DMA safety**: Prevent publish-before-init races (never expose `/dev` nodes, IRQs, or netdevs before init finishes); reject `read`/`write`/`ioctl` under `dev->lock` after disconnect/hot-unplug; never call full `remove()`/`detach()` from a partial `probe()` error path; hold hardware back in reset on partial bring-up failure; quarantine timed-out DMA/IPC buffers until reset; clear IRQ status bits *before* unmasking interrupts; clear entire GPU/IOMMU mapping on partial unmap; cap user-sized handle arrays and spliced buffer refcounts.
- **Concurrency, crypto & compat traps**: Non-recursive Haiku mutex self-deadlocks on error unwind; 1-CPU & hardirq spinlock deadlocks (`spin_lock()`/`spin_lock_bh()` must disable IRQs); no blocking `malloc`/`create_area` when IRQs are disabled (`HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE`, `are_interrupts_enabled()`); no callbacks invoked while holding internal locks; synchronize IRQ workers / self-rearming `delayed_work` before freeing channels/rings; fail-closed hardware crypto (drop frames if key slot invalid; snapshot key structs per packet); remove netdev/socket entries from hash/lists on `ifdown` and release locks on open veto.
- **VFS & path confinement**: Symlink traversal, `..` escaping, TOCTOU between permission check and open/unlink/rename, symmetric teardown for state added on down/uninitialized interfaces, and FD-table / vnode refcount leaks on failure paths.

#### Track 4 — Userspace Servers, Kits, Bootloader & Runtime (`src/servers/`, `src/kits/`, `src/system/libroot/`, `src/system/runtime_loader/`, `src/system/boot/`)
- **IPC & shared memory**: Unvalidated `BMessage` fields/counts/sizes, untrusted `area_id` or `port_id` handles, **never trusting `BMessage::ReturnAddress().Team()` for sender authentication** (caller-controlled `replyTo`), peer-writable shared memory read without snapshotting (TOCTOU), unbounded queue/allocation DoS in `app_server`, `registrar`, `net_server`, `package_daemon`, or `launch_daemon`.
- **Loader, bootloader, packages & archiving**: `runtime_loader` ELF parsing bounds and `DT_NEEDED` destructor ordering, `RPATH`/`LD_LIBRARY_PATH` hygiene, UEFI `panic()` safety (no dynamic Boot Services calls), HPKG archive/path validation, `BUnarchiver` crafted-archive token/ownership/out-param leaks, temp-file races (`/tmp`), command/argument injection in `exec*`/`BProcess`.
- **C/C++ safety**: Format string & custom `printf` `*`-width varargs shifts, `strcpy`/`strcat`/`sprintf` overflows, `BString`/buffer length truncation, missing `InitCheck()` / `malloc` / `new(std::nothrow)` / syscall checks, and `Errors.h` `B_USE_POSITIVE_POSIX_ERRORS` sign mismatches.

### 3. Verify & Report
1. **Direct Source Verification**: Before reporting, spot-verify every **Critical** and **High** finding directly with `read_file` to confirm exact file paths, line ranges, and code behavior. Deduplicate cross-track findings.
2. **Output Structure**:
   - **Executive Summary**: Scope, trust boundaries, severity count table (**Critical / High / Medium / Low-Info**).
   - **Findings Ordered by Severity**: Each with clickable `file://` links to exact line ranges, concrete root cause, conceptual security impact, and actionable defensive remediation.
   - **Strong Existing Defenses**: Explicitly note verified controls that are already solid so the assessment stays accurate and balanced.
   - **Prioritized Remediation Roadmap**: Split into **P0 (immediate high-impact fixes)** and **P1 (architectural hardening)**.
   - For full multi-subsystem audits, write the full report to an artifact and give a concise executive summary in chat; for single-file/small-diff reviews, respond directly inline.
