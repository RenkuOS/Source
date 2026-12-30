<!-- SPDX-License-Identifier: MIT -->
# RenkuOS Pre-PR Validation Checklist & Defect Catalog

Battle-tested checklist distilled from real `RenkuOS/Source` code reviews (`REVIEW.md`, `AGENTS.md`, `policy checks`, `x86_gcc2h`, and kernel/driver audits). Consult this reference during every `/strict-code-reviewer` pass before opening or updating a PR.

---

## 1. RenkuOS PR Policy Gate (`REVIEW.md §2, §4, D3`)

- **Hard `< 1,000`-line CI cap (`§2`):**
  - Check `git diff --shortstat origin/main...HEAD`. Total insertions + deletions (including stacked commits while a base PR is still open!) must be `< 1,000` lines, or `policy checks` fails unless a maintainer applies `oversize-approved`.
  - When a feature exceeds ~800 lines, split along natural seams: **Part 1** = pure decode/state/policy helpers + host ASan/UBSan unit tests; **Part 2** = kernel/driver/kit wiring + packaging.
- **High-risk path isolation (`§4`):**
  - Changes under the paths listed in `REVIEW.md §4` (kernel, boot loader, `runtime_loader`, `libroot`, kernel busses, file system write paths, the package kit and packagefs, key handling, `headers/os/**`, and the build system; `REVIEW.md` is the list, not this summary) require **2 write-access approvals** (filesystem read-only paths need 1) and an explicit **Revert Plan** section in the PR description. A change to `headers/os/**` also needs an ABI-impact note.
  - Never bundle a `§4` kernel/boot change into a driver or userland PR — split it into its own small, independently revertible PR.
- **Auto-fail PR hygiene (`CodeReviewer` / `AGENTS.md`):**
  - `Author:` must be the real human contributor (never an AI tool name).
  - **Every** commit subject must be `<= 72` chars (`git log --format='%s' origin/main..HEAD | awk 'length > 72'`) with a `subsystem: ` prefix; every commit needs `Signed-off-by:` and (when substantially AI-assisted) `Assisted-by:`.
  - **Haiku coding style:** Keep changed lines `<= 100` columns (ideally `<= 80`) with binary operators (`&&`, `||`) at the **start** of wrapped continuation lines (`clang-format` on changed lines).
  - **Keep PR description synced:** Whenever pushing follow-up commits, update both the PR summary and **How this was tested** so they match the final diff and test output.
  - Every **new** file — **including `Jamfile`s and `README.md`** — must carry an `SPDX-License-Identifier:` header (MIT for new RenkuOS code).
  - Ported code requires `Ported-from:` and `Ported-from-license:` together. Non-MIT / GPL-2.0 code requires a council **D3** decision and clear effective-license disclosure; clean-room hardware drivers should document provenance explicitly.
  - Check **open and recently merged PRs** touching the same files (`gh pr list --repo RenkuOS/Source --search ...`) to avoid duplicating or conflicting with companion fixes, and check upstream (FreeBSD, DragonFlyBSD, Haiku) for ported subsystems.

---

## 2. Kernel, Locking & IRQ Defect Catalog

- **Non-recursive Haiku mutex self-deadlock on error unwind:**
  - Haiku `mutex` is NOT recursive. Audit every `error` / early-return branch inside a `MutexLocker` scope to verify it does NOT call a cleanup helper (`*_unmap`, `*_free_*`, `*_detach`) that locks the same mutex again.
- **1-CPU & hardirq spinlock deadlock:**
  - Every `spin_lock()` and `spin_lock_bh()` (including Linux compat shims) MUST disable interrupts before spinning and restore on unlock. Bare atomic spin loops deadlock on 1-CPU preemption or when a hardirq interrupts the holder on the same CPU.
- **Blocking allocation with interrupts disabled / spinlock held:**
  - Never call blocking `malloc()` or `create_area()` in `GFP_ATOMIC` or IRQ-disabled paths. Use `malloc_etc()`/`realloc_etc()` with `HEAP_DONT_WAIT_FOR_MEMORY | HEAP_DONT_LOCK_KERNEL_SPACE`, and guard any `create_area()` DMA bounce fallback with `are_interrupts_enabled()`.
- **Worker thread, timer & completion teardown races:**
  - Synchronize IRQ worker threads before freeing channels/ring state or unmasking PCI interrupts (e.g., atomic `irqEnabled` flag + `irqWorkerLock` acquired by `irq_disable()`).
  - Guard self-rearming `delayed_work` against `cancel_delayed_work_sync()` (e.g., a `cancelling` counter checked under the workqueue lock in `queue_work()` / `queue_delayed_work()`).
  - Ensure `complete_all()` wakes **all** waiters (not just one semaphore token).
- **Lock balance & error-stub ownership:**
  - Check every unlock/relock pair across all branches and loops.
  - Verify error stubs (e.g., unsupported PIO/TX stubs) honor caller ownership — do not free a buffer (`kfree_skb`) if returning an error causes the caller to free it too.
- **Bounds arithmetic, `dirent` offsets & lifecycle symmetry:**
  - Never rely on narrow-return (`uint16`) length helpers inside bounds checks (e.g., `sizeof(*this) + nameLen + dataLen` wrapping at `65536`); widen to `uint32`/`size_t`, use subtraction-based checks (`remaining >= hdr && nameLen <= remaining - hdr`), and test inputs that actually cross `UINT16_MAX`.
  - In `readdir` / `read_attr_dir` handlers, subtract `offsetof(struct dirent, d_name)` (plus NUL) from `bufferSize` before bounding `d_name` copies.
  - Audit **all** constructors (including copy/redirect/secondary constructors) and teardown helpers (`DeleteBuffer()`) so flags and derived-getter counters (`fBufferSize`, `fWriteAvailable`) never start uninitialized or remain stale after free.
  - Whenever adding state in a setup/add path (e.g., installing default routes), check lifecycle preconditions (`IFF_UP`) and trace the symmetric remove/teardown path (`SetDown()` / `remove_interface()`) to verify zero leaked references.

---

## 3. Drivers, Firmware, Hardware & Non-Target Machines

- **Disk-loaded firmware is untrusted input:**
  - Firmware loaded from `data/firmware/...` comes from a user-writable directory. Every firmware-supplied offset, stride, count, table index, or ring size reaching MMIO MUST be checked for alignment, integer overflow (`count * entrySize`, `offset + byteSize`), and BAR bounds before dereferencing.
- **Partial bring-up reset & timeout buffer quarantine:**
  - If hardware/firmware initialization fails partway after releasing reset, put the hardware **back into reset** so the next `open()` does not reinitialize allocators under running firmware.
  - If an IPC/DMA command times out while firmware still owns the ring entry, **quarantine** its DMA/S2 buffer until hardware reset instead of freeing it into a pool where a late response could corrupt reused descriptors.
- **Fail-closed hardware crypto & per-packet key snapshots:**
  - Never transmit a hardware-encrypted frame in the clear when the requested key slot is invalid (e.g., during a rekey or teardown) — drop it immediately.
  - Snapshot mutable key configuration into the queued packet/skb under lock rather than keeping raw pointers into shared mutable key slots.
- **Multi-device global state & attach failure cleanup:**
  - Clear any global active-device pointer and tear down module state on attach failure; tear down interrupt handlers before detaching core state; reject a second concurrent card cleanly if compat glue is single-device.
- **Non-target hardware & boot/panic paths:**
  - For hardware-specific workarounds (MacBook EFI GPU skip, eDP panel-fitter, PCH backlight handoff), verify behavior on non-target machines (desktops with monitor on iGPU, other pipes/firmware pre-states) and add a driver-settings escape hatch (e.g., `force_bind`) where heuristics could misclassify.
  - Never call UEFI Boot Services (`LocateProtocol`) dynamically inside `panic()` / switch-to-text paths — cache negative probes during boot init.
  - Never run `open_module_list_etc()` across disk on post-boot `/dev` probes — publish specific directories via `devfs_publish_directory()`.

---

## 4. Haiku IPC, Kits, Daemons & `x86_gcc2h` Traps

- **Haiku `BMessage` IPC is NOT sender-authenticated:**
  - `BMessage::ReturnAddress().Team()` reflects the caller-chosen `replyTo` messenger, not kernel-verified sender identity. Never implement or document ownership/permission checks using `ReturnAddress()`.
- **`Errors.h` POSIX sign convention (`B_USE_POSITIVE_POSIX_ERRORS`):**
  - Host unit tests and Haiku add-ons can disagree on the sign of `EINVAL`/`ENOENT`. Return Haiku `B_*` error codes (`B_BAD_VALUE`, `B_ENTRY_NOT_FOUND`, `B_NOT_SUPPORTED`) in shared code.
- **Non-happy-path state machines:**
  - Audit roaming (`RUN → AUTH → ASSOC → RUN` skipping `INIT`/`SCAN`), DHCP `RENEWING`/`REBINDING` ACKs omitting optional options, optional-hardware flags (`--no-kbd`), and clean daemon shutdown (`BApplication::SetPulseRate()` / `Pulse()` / `QuitRequested()` instead of blocking `snooze()` loops).
- **Custom printf/format parsers:**
  - Consume `*` width/precision arguments (`%*ph`, `%*d`, `%.*s`) so subsequent varargs are not shifted.
- **Haiku Kit archiving & header include-guard traps:**
  - Do not pass a live member pointer by reference to a helper (`BUnarchiver::FindObject`) that zeroes the out-param on failure without deleting or preserving the old object first.
  - Watch for placeholder-init idempotency traps (setting `fEnabled = false` on a placeholder causing a subsequent setter call on the replacement widget to early-return as a no-op) and `BUnarchiver` token-order clearing (`UnarchiverLeaving()` clearing `fArchivingToken`).
  - Double-inclusion check new or modified headers (`g++ -fsyntax-only -Werror` including the header twice in one TU).
- **`x86_gcc2h` build & test Jamfile traps:**
  - `atomic_set(int32*, int32)` takes non-volatile `int32*`.
  - No `goto` jumping over C++ local variable initializations.
  - Check `UsePrivateHeaders` in `src/tests/.../Jamfile` and build the Haiku test targets themselves (not just host `g++`).
  - Keep `test_*` code C++98 / C99 compatible for gcc 2.95.3 where built under `x86_gcc2h`.

---

## 5. Pre-PR Verification & Mac-Like QEMU Smoke Check

### A. Automated Pre-Push Policy Gate, Host Harnesses & Cross-Architecture Builds
1. **Local PR policy/hygiene gate ([pr-preflight.sh](../scripts/pr-preflight.sh)):**
   ```bash
   Agents/skills/strict-code-reviewer/scripts/pr-preflight.sh \
     --base origin/main --head HEAD [--allow-oversize] [--check-headers]
   ```
   Mirrors `RenkuOS/Source` `policy checks` (`< 1,000`-line `§2` cap, `§4` core-path isolation, `<= 72`-char commit subjects, `Signed-off-by:` with a name and an email address, a warning when the `Author:` looks like a tool, paired `Ported-from:`/`Ported-from-license:`, an SPDX line or Haiku MIT notice on every new file including Jamfiles/`README.md`, Haiku `<= 100`-col & leading `&&`/`||` style, and static security traps).
2. **Host ASan/UBSan + TSan, fault-injection, and fuzzing tests** for driver, ring, and parser changes: mock the kernel primitives the code uses (a non-recursive mutex that detects self-deadlock, an IRQ-disciplined spinlock, bounds-checked MMIO, an allocator that fails on the N-th call), run IRQ/teardown races under `-fsanitize=thread`, and fuzz untrusted firmware/key/ring parsers under `-fsanitize=address,undefined`.
3. **Target `x86_64` build:** `(cd <your x86_64 build directory> && jam -q -j8 <affected targets and test targets>)`
4. **Target `x86_gcc2h` build:** Build the same targets (including `SimpleTest`/`UnitTester` binaries) in the official `ghcr.io/renkuos/cross-compiler:x86_gcc2h-*` container mounted at `/gen` (`-w /gen -sHAIKU_TOP=/src -sHAIKU_REVISION=hrev0`).

### B. Mac-Like QEMU Pre-PR Smoke Check (`#mac-like-qemu-pre-pr-smoke-check`)

Before creating or pushing any PR with runtime, kernel, boot, driver, server, or kit changes, re-run the built image/packages in a **non-destructive (`-snapshot`) Mac-like QEMU VM** so the guest exercises a MacBook-like driver stack:

| Subsystem | QEMU Device / Flag | RenkuOS Driver Exercised |
| :--- | :--- | :--- |
| Chipset / PCIe / ACPI | `-machine q35,accel=kvm` | PCIe root complex, ACPI, ICH9 |
| UEFI Bootloader | OVMF (`OVMF_CODE_4M.fd` + temp `OVMF_VARS_4M.fd`) | `haiku_loader.efi`, UEFI GOP |
| CPU & SMBIOS | `-cpu host` + `-smbios type=1,manufacturer="Apple Inc.",product="MacBookPro11,3"` | Apple SMBIOS quirks, optional `+vmx`/`+svm` for NVMM |
| Apple SMC | `-device isa-applesmc` | `apple_smc` (I/O port `0x300`) |
| Audio | `-device ich9-intel-hda -device hda-duplex` | `hda` |
| USB & HID | `-device qemu-xhci -device usb-kbd -device usb-mouse` | `xhci`, `usb_hid` |
| Storage | `-device nvme,drive=boot,serial=macssd` (or ICH9 AHCI `--bus ahci`) | `nvme_disk` / `ahci` |
| Network / TLS / SSH | `-device e1000e,netdev=net0 -netdev user,id=net0,hostfwd=tcp::22222-:22` | `ipro1000`, `net_server`, DHCP, `BSecureSocket` |

**Pass criteria:**
- Serial log shows kernel boot reaching userspace with **zero** `PANIC:`, `kdebug>`, or fatal assertion failures across both UP (`-smp 1`) and SMP (`-smp 4`) runs.
- Expected drivers attach cleanly (no hangs or fault loops on `apple_smc`, `hda`, `xhci`, `nvme`/`ahci`, `e1000e`, `devfs`) and survive live QMP USB hot-unplug and NIC link flap; a generic (non-Mac) PC profile boots as well.
- When native tests are run in the VM, Haiku tests (`UnitTester`, `SimpleTest`, `/dev` inspection) execute cleanly over forwarded SSH (`port 22222`) and return exit code `0`.

### C. Verification Honesty Rules
- Clearly separate what was verified **on the latest commit** (host ASan/UBSan, `x86_64` build, `x86_gcc2h` build, Mac-like QEMU smoke boot, CI QEMU) from what requires **physical Mac hardware** (`intel_extreme` Haswell eDP/LPT PWM, Broadcom `BCM4360` Wi-Fi, `BCM1570` FaceTime HD, real ACPI ALS/battery EC).
- Never claim an earlier hardware run covers newly modified code paths; list exact hardware model, PCI/USB/ACPI IDs, firmware versions, and any remaining live hardware checks.
