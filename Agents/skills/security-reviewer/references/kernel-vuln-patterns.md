<!-- SPDX-License-Identifier: MIT -->
# Kernel Vulnerability Patterns for RenkuOS / Haiku

Which kinds of kernel bugs turn into security problems, counted over four public sources and mapped to RenkuOS. Use it to decide where an audit looks first. The tables in section 1 are the output of [`refresh-cve-sources.py`](../scripts/refresh-cve-sources.py); run it again to refresh them.

| Source | What is counted | Why it is here |
| :--- | :--- | :--- |
| Linux kernel CVEs (kernel.org CNA, via NVD) | Rated HIGH or CRITICAL by CVSS v3 in NVD, published since 2024 | Large and current; the severity filter keeps one busy area of routine fixes from dominating. |
| FreeBSD security advisories | Advisories since 2024 whose description names the kernel | A BSD kernel close to Haiku's design; RenkuOS imports FreeBSD network and Wi-Fi drivers through `freebsd_network` and `freebsd_wlan`. Every advisory is a bug the project judged serious. |
| OpenBSD errata | SECURITY FIX errata since 2024 that fix the kernel | Same reasoning, from a project that audits for security first. |
| CISA Known Exploited Vulnerabilities | OS kernel entries of every year (Linux, Android, Arm Mali, Windows, Apple) | Bugs attackers actually used, which is the best guide to what matters. |

**Read the numbers with care:**
- Linux issues a CVE for almost every fix, and few are rated HIGH or above: 2,404 of the 22,374 kernel.org CVEs published since 2024 have a HIGH or CRITICAL score. A newer CVE is less likely to be scored yet, so the most recent months are thin.
- The classes come from keywords and CWE numbers in each description, so the shares are approximate, and one record can be in several classes.
- The BSD columns are small (56 FreeBSD advisories, 18 OpenBSD errata), so a few points of difference there mean little.
- About 60% of the KEV kernel entries (64 of 107) are Windows. They count for the root causes, but not for the subsystems.

---

## 1. What the sources show

Generated 2026-12-23, since 2024. Records: Linux HIGH+ 2404, FreeBSD SA 56, OpenBSD errata 18, KEV (all years) 107.

| Root-cause class | Linux HIGH+ | FreeBSD SA | OpenBSD errata | KEV (all years) |
| :--- | ---: | ---: | ---: | ---: |
| Use-after-free and teardown races | 40% | 25% | 33% | 20% |
| Bounds, length and integer errors | 44% | 38% | 17% | 30% |
| Error paths, double free and missing checks | 13% | 4% | 0% | 8% |
| Untrusted input parsing | 3% | 25% | 0% | 11% |
| Locking, races and TOCTOU | 22% | 25% | 11% | 7% |
| NULL dereference | 2% | 4% | 6% | 0% |
| Uninitialized memory and info leaks | 5% | 14% | 6% | 3% |
| Privilege and permission checks | 1% | 12% | 0% | 18% |

| Subsystem | Linux HIGH+ | FreeBSD SA | OpenBSD errata | RenkuOS / Haiku counterpart |
| :--- | ---: | ---: | ---: | :--- |
| Networking | 30% | 27% | 44% | `src/add-ons/kernel/network/`, `freebsd_network`, `freebsd_wlan`, `drivers/network/` |
| Kernel core | 4% | 34% | 28% | `src/system/kernel/` (syscalls, signals, `exec`, ports, `xsi_*` IPC, tty) |
| File systems | 9% | 12% | 0% | `src/add-ons/kernel/file_systems/`, `src/system/kernel/fs/` |
| USB, input, media and sound | 10% | 5% | 0% | `bus_managers/usb/`, `drivers/input/`, `drivers/audio/`, media add-ons |
| Storage, PCI and DMA | 8% | 7% | 0% | `drivers/disk/`, `bus_managers/pci/`, `virtio` |
| Graphics | 8% | 2% | 17% | `drivers/graphics/`, `accelerants/` |
| Memory management | 1% | 7% | 0% | `src/system/kernel/vm/`, `src/system/kernel/cache/` |
| Hypervisor | 1% | 2% | 0% | `drivers/nvmm/`, `src/libs/nvmm/` |
| Other drivers and platform | 12% | 0% | 0% | other `drivers/`, `bus_managers/` |
| Linux-only features | 9% | 0% | 0% | none (`bpf`, `io_uring`, netfilter, cgroups): discount these |
| Other | 7% | 4% | 11% | |

Network file systems (NFS, SMB, Ceph) count as Networking, not as File systems: their bugs are in the code that parses what the server or client sends. USB network adapters count as USB. Patterns match whole words only; `refresh-cve-sources.py --self-test` checks them against sample titles.

**What this means for an audit:**
1. **Use-after-free and bounds or integer errors lead in every source.** Races come next for Linux, FreeBSD and OpenBSD, but not among exploited bugs, where missing permission checks (18%) and input parsing (11%) rank higher. Start with object lifetime across teardown (interface down, device removal, descriptor close, team exit), every length or count that crosses a trust boundary, and every check that a dropped lock makes stale.
2. **Networking is the largest subsystem for Linux and OpenBSD, and second for FreeBSD, after the kernel core (system calls, jails, System V IPC, credentials).** Networking is also the code RenkuOS shares most directly with FreeBSD.
3. **The FreeBSD advisories weight untrusted input parsing (25% against 3%) and info leaks (14% against 5%) far more than the scored Linux set.** Look hard at network and RPC parsers, and at every structure copied out to userland (padding and tails). OpenBSD's 18 errata are too few to tell.
4. **Exploited bugs need a reachable attacker.** The KEV entries are reached by an unprivileged local user, a plugged-in USB device, or the network. Rank findings by who can reach them, not by the class alone.

---

## 2. Patterns from the BSD advisories and the exploited list

Each item names a fixed bug and where the same mistake could sit in RenkuOS. Check the RenkuOS code; the match is a lead, not a finding.

- **Malicious USB devices (KEV):** USB-audio descriptor parsing (`CVE-2024-53197`, `CVE-2024-53150`), the UVC video streaming descriptors (`CVE-2024-53104`), and an uninitialized HID report buffer (`CVE-2024-50302`) were exploited with a crafted device. Treat every descriptor and report length from a device as untrusted in `drivers/audio/usb`, `usb_hid`, and the webcam code (`drivers/video/usb_vision`, the `usb_webcam` media add-on), and zero report buffers before they are copied out.
- **Interface and socket teardown (KEV, OpenBSD, FreeBSD):** packets arriving after a `wg(4)` interface was destroyed (OpenBSD `wgbind`), a TCP stack option handler using a freed object (FreeBSD-SA-26:43.tcp), and the IPv6 multicast filter option (FreeBSD-SA-26:29). In RenkuOS: interface removal in the stack and in `tunnel`, and socket options that keep pointers to per-interface state.
- **Remote parsers in RPC and file sharing (FreeBSD):** RPCSEC_GSS packet validation (FreeBSD-SA-26:08, remote code execution) and an NFSv4 server stateid type confusion (FreeBSD-SA-26:79). In RenkuOS: the `nfs4` client's reply parsing and any new SMB or RPC code.
- **System V IPC (FreeBSD, OpenBSD):** heap out-of-bounds access in `semctl(2)` and `semop(2)` (FreeBSD-SA-26:54, 26:64), and use-after-free in `semop(2)` and a reference-count bug in System V IPC (OpenBSD errata). In RenkuOS: `src/system/kernel/posix/xsi_semaphore.cpp` and `xsi_message_queue.cpp`, which implement the same calls.
- **Buffers shared with userland and then resized (FreeBSD):** `sound(4)` buffer resizing raced with `mmap` three times (FreeBSD-SA-26:27, 26:71, 26:88). In RenkuOS: any area handed to a team (`create_area`, `clone_area`) that a driver can resize or delete while it stays mapped.
- **Kernel memory copied out (FreeBSD, OpenBSD):** stack disclosure through `timer_settime(2)` (FreeBSD-SA-26:51), `ktrace(2)` (FreeBSD-SA-25:04), the 32-bit and Linux compatibility layers, and 4 bytes from an interface ioctl (OpenBSD `ifioctl`). In RenkuOS: every `user_memcpy()` of a structure filled field by field: `memset` it first.
- **Descriptors across fork and close (FreeBSD):** use-after-free in `kqueue` copy-on-fork (FreeBSD-SA-26:50) and in file descriptor syscalls (FreeBSD-SA-26:19). In RenkuOS: descriptor duplication at `fork()`, `select`/`poll` objects, and `wait_for_objects()`.
- **`exec` of setuid programs (FreeBSD):** `ktrace(2)` stayed attached across a setuid `execve` (FreeBSD-SA-24:06), and an `execve(2)` TOCTOU race (FreeBSD-SA-26:39). In RenkuOS: a debugger or tracing installed on a team before it executes a setuid binary.
- **Consoles and terminals (FreeBSD, OpenBSD):** an integer overflow in the `vt(4)` `CONS_HISTORY` ioctl (FreeBSD-SA-26:34), an out-of-bounds write from the console (OpenBSD `wscons`), and controlling-terminal ioctls allowed on a pty master (OpenBSD `pty`). In RenkuOS: the `tty` layer and the console drivers.

---

## 3. Subsystem audit patterns from Linux CVEs

The patterns below come from an earlier pass over the 1,000 highest-numbered 2026 Linux kernel CVEs in `kernel.org/pub/scm/linux/security/vulns.git` (`CVE-2026-143132` to `CVE-2026-146240`, plus seven lower-numbered records that illustrate a pattern). Their counts are replaced by section 1; the patterns and the CVEs they cite stand as examples.

### A. NVMM Hypervisor (`src/add-ons/kernel/drivers/nvmm/`, `src/libs/nvmm/`)
*Inspired by `CVE-2026-146225`–`146238` (KVM x86/arm64 MMU, vLAPIC, VMX):*
- **TLB flush before lock drop / yield / huge-page split:** Whenever unmapping a GPA range, splitting a huge EPT/NPT mapping, or yielding an MMU/`vmspace` lock mid-operation, flush EPT/NPT TLBs *before* releasing the lock (`CVE-2026-146232`–`146235`, `146238`). Stale TLB entries let a guest vCPU corrupt freed host memory.
- **Invalidate GPA→HPA caches on VM or team death:** Ensure cached guest-to-host translations are invalidated when the VM or owning team exits (`CVE-2026-146231`).
- **vLAPIC / timer reset & wraparound:** Reset all virtual APIC timer metadata on `RESET`, `INIT`, and `SET_STATE` ioctls (`CVE-2026-146236`); disable or clamp VMX preemption timers when TSC-deadline subtraction wraps (`CVE-2026-146237`).
- **Posted-IRQ / IPI target validation:** Verify target host pCPU index is valid and online before sending an IPI (`CVE-2026-146228`).
- **Guest table bounds & `B_INTERRUPTED` checks:** Bound every guest-restored interrupt/device ID (`CVE-2026-146227`) and check signals (`B_INTERRUPTED`) in loops walking guest-controlled tables (`CVE-2026-146225`).

### B. Networking & Wireless (`src/add-ons/kernel/network/`, `freebsd_wlan`, `drivers/network/wlan/`)
*Inspired by `CVE-2026-146163`–`146221`, `CVE-2026-99978`–`99979`:*
- **Remove from hash/lists on `ifdown` / socket teardown:** Objects freed during interface down or socket close must be unlinked from every hash table, delegated list, and address list first (`CVE-2026-99979`, `146163`, `146167`); serialize address publication with device teardown (`CVE-2026-99978`).
- **Release locks on open/up veto paths:** Audit every early-return veto in interface `up`/`open` hooks so device locks are never left held (`CVE-2026-146205`).
- **Cloned socket & tail-byte initialization:** Initialize every lock/field on cloned sockets (`CVE-2026-146208`) and zero address-list/report tails to prevent heap info leaks (`CVE-2026-146202`, `146211`).
- **Shift-out-of-bounds in backoff timers:** Cap exponent `n` before `1U << n` in TCP/802.11 retransmit calculations (`CVE-2026-146219`).
- **IRQ status clear order & buffer refcount caps:** Clear hardware RX-overflow/status bits *before* unmasking interrupts (`CVE-2026-146218`); bound buffer/page refcounts during socket splicing (`CVE-2026-146177`, `146178`).
- **Fail-closed HW crypto & per-packet key snapshots:** Drop hardware-encrypted frames if the PTK/GTK slot is invalid (never send plaintext); snapshot key structs per skb under lock.

### C. Filesystems & VFS (`src/add-ons/kernel/file_systems/`, `src/system/kernel/fs/`)
*Inspired by `CVE-2026-146127`–`146173`, `CVE-2026-99992`–`99997`:*
- **Runlist / extent locking & failed-lookup semantics:** Hold runlist/extent locks across non-resident attribute expansion (`CVE-2026-99996`); never treat a failed extent/runlist lookup as a sparse hole (`CVE-2026-99997`).
- **Mount-time validation & negative reservations:** Validate and reserve bad clusters/reserved extents at mount (`CVE-2026-146155`); guard signed-to-unsigned underflow so negative reservations are never treated as huge free space (`CVE-2026-146127`).
- **Collision (`-EEXIST`) double-free & uninitialized `error`:** Audit `-EEXIST` / concurrent snapshot-read paths for double-frees and ID leaks (`CVE-2026-146129`, `146130`), and initialize `status_t error = B_OK;` before conditional loops (`CVE-2026-146138`).
- **`O_APPEND` limit ordering & `dirent` bounds:** Validate write size/offset limits *after* `O_APPEND` adjusts position (`CVE-2026-146134`); subtract `offsetof(struct dirent, d_name)` + NUL when bounding `readdir`/`read_attr_dir` outputs; widen narrow (`uint16`) length helpers before bounds checks.
- **Chroot / jail & disconnected directories:** Ensure empty/detached mounts cannot escape `chroot`/`team_jail` (`CVE-2026-146171`) and handle disconnected directories safely (`CVE-2026-146173`).

### D. VM & Page Cache (`src/system/kernel/vm/`, `src/system/kernel/cache/`)
*Inspired by `CVE-2026-146186`–`146196`:*
- **TLB flush before page unlock / CoW install:** Flush deferred writable TLB entries before unlocking pages or installing CoW copies (`CVE-2026-146188`, `146189`), on both UP and SMP (`CVE-2026-146190`).
- **Dirty-bit preservation:** Mark pages dirty after DMA/device reads (`lock_memory_etc()`) and CoW unshare copies so low-memory eviction never drops live data (`CVE-2026-146192`, `146194`).
- **Allocate before locking:** Allocate destination pages/structs *before* acquiring batch or `VMCache` locks (`CVE-2026-146191`).

### E. USB, HID, Audio, Media, GPU & PCI Drivers (`src/add-ons/kernel/drivers/`)
*Inspired by `CVE-2026-146001`–`146176`, `CVE-2026-143652`–`143660`, `CVE-2026-99988`:*
- **Publish-before-init & post-disconnect guards:** Do not publish `/dev` entries or enable IRQs before full init (`CVE-2026-146084`, `99963`); check disconnected/removed flag under `dev->lock` on every `read`/`write`/`ioctl` (`CVE-2026-146176`, `146003`).
- **Partial `probe()` unwind & hardware reset:** Never call full `remove()`/`detach()` from a partial `probe()` failure (`CVE-2026-146002`, `143652`); hold hardware back in reset on partial firmware boot failure; quarantine timed-out DMA/IPC buffers until reset.
- **Untrusted disk firmware & ioctl info leaks:** Treat `data/firmware/...` offsets/counts as untrusted input (alignment + overflow + BAR bounds before MMIO); `memset` all heap/stack ioctl output structs before `user_memcpy` (`CVE-2026-146097`); clear `actual_length` on failed receives (`CVE-2026-146174`); cap user-supplied handle counts (`CVE-2026-143660`).
- **Locking & callbacks:** Hold buffer-list locks while submitting stream-start buffers (`CVE-2026-146051`); invoke audio/completion callbacks *outside* internal locks (`CVE-2026-99988`); never block inside critical sections or vblank/IRQ timers (`CVE-2026-143659`); clear full GPU/IOMMU mapping on partial unmap (`CVE-2026-146240`).

### F. RenkuOS-Specific High-Impact Traps
- **Unauthenticated `BMessage` IPC:** `BMessage::ReturnAddress().Team()` is caller-controlled (`replyTo`), NEVER kernel-verified sender identity.
- **Non-recursive Haiku `mutex` self-deadlock:** Always release `MutexLocker` before calling cleanup helpers that acquire the same mutex.
- **1-CPU Haiku spinlocks & atomic allocs:** `spin_lock()`/`spin_lock_bh()` must disable interrupts; use `HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE` + `are_interrupts_enabled()` in atomic paths.
