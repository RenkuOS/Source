<img src="Planning/DocsForRelease/assets/logo.png" alt="RenkuOS" width="260">

# Upstream import ledger

Required by D1. Every commit taken from Haiku is recorded here, with why. Code moves one way,
per commit, on merit — Haiku is not upstream in the GNU sense, and we do not merge wholesale.

Imports are made with `git cherry-pick -x`, which writes the source commit into the message,
so provenance is also permanent and greppable in the history itself. The original author is
preserved; only the committer changes.

**On sign-off.** An imported commit carries no `Signed-off-by` of ours, and `lint.yml` requires
one. Add it with `git commit --amend -s`. This is not rubber-stamping someone else's work: DCO
clauses (b) and (c) cover exactly this case — certifying that the contribution was received
under an appropriate licence and that you have the right to submit it.

**Imports go in verbatim.** If an imported commit contains a mistake, fix it in a separate,
clearly-labelled commit rather than quietly editing the import. That keeps the diff against
upstream honest and the fix attributable.

**Interfaces we keep stable.** RenkuOS promises add-on authors that some classes don't change
the way upstream may change them. An upstream commit that touches one of these is reworked
before it's imported, never cherry-picked verbatim, and the rework is named in its row:

- `headers/os/interface/ControlLook.h`: `BControlLook` only changes through its reserved virtual
  slots (`_ReservedControlLook6`–`10`) and `_reserved`. Virtual methods are never added in the
  middle, reordered or removed, and members are never added. Control looks built once against
  it depend on this.

| Date | Upstream commit | Subject | Why |
|---|---|---|---|
| 2026-09-16 | `fcdee3a787` | deskbar: don't loop forever if replicant is larger than the row itself | Fixes a Deskbar hang (#19394): a replicant wider than the tray made the placement loop spin at 100% CPU, so Deskbar never appeared |
| 2026-09-19 | `e9ade57f61` | ntfs: fix vnode leak on mkdir | Creating one directory on an NTFS volume leaked a vnode reference, so the volume could never be unmounted again ("inode is still referenced") |
| 2026-09-21 | `056cd81185` | deskbar: fix replicant loop guard regression on first empty row | Follow-up to `fcdee3a787`: with the clock shown, a replicant too wide for the first row but narrow enough for a full row was forced onto the first row and overlapped the clock, instead of moving to the second row |
| 2026-10-06 | `d1111656df` | usb_manager: check descriptors length integrity | A device reporting a malformed configuration could make the USB stack overread its descriptor buffer: a total length shorter than the configuration header, descriptors of length 1, or interface and endpoint descriptors shorter than their structures. Also refuses a device with no configurations |
| 2026-10-07 | `7f32a78c62` | radeon_hd: fix crtc control register state tracing on evergreen+ | The mode-set register dump read the pre-Evergreen D1/D2 addresses on every card, so it showed nothing useful on DCE4 and later. Debug output only (`TRACE_MODE`). Taken ahead of the RadeonHD port, which edits the same files |
| 2026-10-20 | `1d73eca40b` | freebsd_network: enable on arm64 | Prerequisite of `ae25f101ad`, which rewrites the same lines |
| 2026-10-20 | `ae25f101ad` | freebsd_network: use generic bus.h and cpufunc.h for all non-x86 architectures | The FreeBSD compatibility layer did not build for 32-bit ARM, so no FreeBSD network driver could be built there (the USB Ethernet adapters used with the Toshiba AC100) |
| 2026-10-20 | `5f79cf3d8e` | freebsd_network: add missing bpf stub | Companion of `ae25f101ad`: a stub the drivers need once the layer builds on the other architectures |
| 2026-10-30 | `ad3afc3a2f` | tcp: _Spawn() resets local address | Fixes a kernel panic on shutdown (#167, "bound endpoint not in hash!"). A spawned connection that failed to bind kept the listening socket's local address, so destroying it tried to remove it from a hash it was never added to |
| 2026-11-29 | `d1c9025ab8` | FAT: fix filename character handling | Non-ASCII file names on FAT volumes were read and written as ISO 8859-1 instead of UTF-8, so names with characters such as "™" or "’" could be listed but not opened, and Cyrillic became "?" (#19323). Adds the `fatfixname` repair tool. Followed by our fix commit: `fatfixname` linked `libkernelland_emu.so`, which no package installs, so it could not start |
| 2026-11-29 | `6778d8b7c8` | fat add-on: fix buffer overflow | Follow-up to `d1c9025ab8`: the partition identification still used a label buffer sized for ASCII, which a UTF-8 label overflows |
| 2026-11-30 | `6c10ad5bd4` | arp: free request_buffer when the cache entry is destroyed | An ARP entry deleted or flushed (`arp -d`, `arp -F`) while it was still resolving leaked the template request buffer it kept for retries. One line in the destructor. Our own change, merged upstream as Gerrit 11789 |
| 2026-11-30 | `2cb66f4e2f` | arp: send ARP gratuitious announcement on interface address(es) change. | Fixes upstream #20358: after an IPv4 address was configured, other hosts and the router did not learn it until we sent them traffic, so the machine could not be reached first. One announcement when an address is set |
| 2026-11-30 | `af754c7c26` | arp: Unify request buffer preparation. | Follow-up to `2cb66f4e2f`: the announcement code duplicated the resolve request code. Taken with it so `arp.cpp` matches upstream apart from our own changes |
| 2026-11-30 | `8d43504781` | ipv4: initialize MulticastGroupInterface filter mode to include | A new multicast group's filter mode was never initialized, so whether joining worked, and whether the group was left again when it was dropped, depended on leftover memory. Our own change, merged upstream as Gerrit 11791 |
| 2026-11-30 | `04c75f4b79` | ipv4: free IP_MULTICAST_IF address in protocol destructor | Every socket that set `IP_MULTICAST_IF` leaked the stored address when it was closed. Our own change, merged upstream as Gerrit 11827 |
| 2026-11-30 | `533cec96bc` | ipv4: Acquire multicast lock in setsockopt. | Joining and leaving groups changed the shared multicast state without the lock the receive path holds while it walks that state, so a membership change racing an incoming multicast packet could corrupt it |
| 2026-11-30 | `0d904b7833` | ipv4: Avoid leaking route references. | Every multicast join or leave without an explicit interface leaked a route reference, so that route could never be freed |
| 2026-11-30 | `5f092542b6` | ipv4: Check that the mutex is locked only in IPv4Multicast. | Follow-up to `533cec96bc`: joining and leaving a group now expects the caller to hold the lock instead of taking it again |
| 2026-11-30 | `be5f346940` | ipv4: Clear multicast states with the lock held. | Required with `5f092542b6`: a closing socket left its groups without holding the lock (upstream #20386) |
| 2026-11-30 | `e6ecc742c1` | ipv4: UnblockSource/DropSSM must remove the source address | `IP_UNBLOCK_SOURCE` and `IP_DROP_SOURCE_MEMBERSHIP` added the source again instead of removing it, so an unblocked source stayed blocked and dropping the last source did not leave the group. IPv4 and IPv6. Our own change, merged upstream as Gerrit 11850 |
| 2026-12-01 | `bec555c259` | usb_midi: add support for reading more than one byte at once | `read()` on a USB MIDI port returned one byte per call, so a reader paid a kernel round trip for every MIDI byte. It now takes as many as are waiting. Conflict with #17's interruptible read resolved to upstream's code. Followed by our fix commit: a byte already counted is delivered instead of dropped when the device goes, the length returned is what was read, and a zero-length read returns at once |
| 2026-12-01 | `ac9aaea72e` | usb_midi: fix regression I've introduced in hrev60248 | Follow-up to `bec555c259`, fixes upstream #20430 |
| 2026-12-01 | `31add1ce44` | usb: give ehci/uhci/ohci a spinlock per controller instance. | OHCI's interrupt handler serialised on a function-static spinlock shared by every OHCI controller in the machine, so each one spun on an unrelated controller's lock with interrupts disabled. OHCI part only: EHCI and UHCI got the same change here in #37 (`698d1c3159`) |
| 2026-12-01 | `82df65071e` | usb: process only hub descriptor requests as class | Fixes upstream #20399: every descriptor request to a hub went out as a class request, so a hub's device, configuration and string descriptors were asked for with the wrong request type |
| 2026-12-01 | `aec85863ef` | ehci: fix the alignment check | The iTD/siTD alignment check tested a single bit, so a misaligned physical base could pass. It now tests the whole 32-byte alignment |
| 2026-12-03 | `f5a64ce619` | fat: Fix label handling | Follow-up to `d1c9025ab8`, which converts volume labels with the 8.3 file name code: a label of nine or more characters gets a dot after the eighth (`RENKUDIAG` became `RENKUDIA.G`) and spaces are dropped (`HAIKU ESP` became `HAIKUESP`), so `mountvolume` and scripts no longer find volumes by their name. Labels are now read as stored (`RENKUDIAG`, `HAIKU ESP`), not lowercased as before #736 (`renkudiag`), so mount points and scripts that use the lowercase name change once. Upstream #20496 |
| 2026-11-30 | `a4afe8234e` | userlandfs: fix gcc15 error | Drops the template arguments from the `VectorIterator` constructor names, which GCC 15 rejects with `-Werror`. Fixes the netfs and userlandfs builds (#716) |
| 2026-11-30 | `957a137954` | poorman: gcc15 complains about missing syslog function | GCC 15 rejects the call to `closelog()`, which was undeclared because the `syslog.h` include was commented out (#716) |
| 2026-11-30 | `45aa18d022` | math.h: don't redefine NAN and INFINITY | Guards the two macros so `math.h` does not redefine them when GCC 15 headers have already defined them (#716) |
| 2026-11-30 | `be6a3365c9` | libiconv: fix build with gcc15 | Adds a missing cast and drops an unprototyped `mbrtowc()` declaration, which C23 (the GCC 15 default) reads as taking no arguments (#716) |
| 2026-11-30 | `74d9d06b40` | kernel/util: fix inet_ntop parameters style for gcc15 | Replaces the K&R definitions, which C23 removed (#716) |
| 2026-11-30 | `14c29e9fb7` | libroot/musl: fix incompatible pointer type for gcc15 | Spells out the callback type in the `ftw()` cast, as `()` means no arguments in C23 (#716) |
| 2026-11-30 | `7cc639f6bd` | kernel/slab: avoid potential NULL value passed to kprintf | Passes the string "NULL" instead of a null pointer to a `%s` (#716) |
| 2026-11-30 | `18f5da1a8a` | net80211: define IEEE80211_CRYPTO_MODULE_ADD | Defines the macro as empty. Without it, GCC 15 reads its use in the CCMP code as an invalid declaration (#716) |
| 2026-11-30 | `1a5add3e1c` | package kit: Add constructor to silence warning. | Initializes `fDeleting` in a constructor. Our tree has only its follow-up, `b4cc02675f` (#716) |
| 2026-11-30 | `6247ecc5d7` | libnetservices2: gcc15 complains about missing virtual destructor | Adds a virtual destructor to `HttpRawBodyParser`. The one on `HttpBodyParser` came with `af9f7c296b1` (#716) |
| 2026-11-30 | `c9881c8122` | libiconv: missing part to fix gcc15 build | Completes `be6a3365c9`: without `HAVE_WCHAR_T`, `iconv.h` declared the wide-character fallbacks with no parameters (#716) |
| 2026-11-30 | `7c34ce5470` | aironetwifi: disable int conversion warning for gcc15 | Adds `-Wno-int-conversion` for this driver (#716) |
| 2026-11-30 | `14fbf43015` | ArchitectureRules: disable error for warning unused-local-typedefs with gcc15 | Keeps the unused-local-typedefs warning from failing the kernel, kernel add-on, and boot loader builds (#716) |
| 2026-11-30 | `091337982a` | gutenprint: disable warning for gcc15 | Adds `-Wno-sign-compare` for the C++ code of this driver (#716) |
| 2026-11-30 | `bcd36485e0` | cortex: fix gcc15 warning: unused return value | Casts an intentionally ignored `remove()` result to void (#716) |
| 2026-12-15 | `9434f6fb93` | btrfs: Fix xattrs traversal | Reading a btrfs extended attribute copied its value to the caller's buffer with `memcpy()` instead of `user_memcpy()`, and listing a file's attributes showed none because the iterator starts at the beginning of the tree and stepped backward from there. Applied over #1357, which changed the same lines in `Attribute::Read()`: the conflict was resolved by keeping #1357's length clamp and taking upstream's `user_memcpy()` call. Our follow-up commit frees the entry buffer when `user_memcpy()` fails, which the import does not |
| 2026-12-19 | `9afe9d114d` | btrfs: zlib.h only needed by Inode.cpp | A clean parallel build could fail in the btrfs add-on with "zlib.h: No such file or directory": `system_dependencies.h` included `<zlib.h>`, but only `Inode.cpp` waits for the zlib headers, so the other btrfs objects raced the package extraction |
| 2026-12-19 | `a55fc5f490` | virtio_input: Fix ineffective MutexLocker in QueryConfig | The `MutexLocker` in `QueryConfig()` was an unnamed temporary that unlocked at the end of its statement, so `QueryConfig()` ran its select/subsel writes and the read unlocked. Defensive in our tree: the only caller is `virtio_input_init_device()`, which the device manager runs once per device under its own lock, so no two queries overlap today |
| 2026-12-19 | `d0bea294e7` | kernel/vm: fix memory range validation for last page | The range check refused a range ending exactly at the top of the address space, such as `(UINT64_MAX - 4095, 4096)`. On riscv64 the physical memory map sits there, so the Installer failed with "bad address" |
| 2026-12-20 | `f1a3959524` | nvme: use phys_addr_t in nvme_qpair_construct() | On x86 (32-bit) `nvme_qpair_construct()` passed the address of an `unsigned long` where a `phys_addr_t*` (64-bit with PAE) is expected: the call wrote 8 bytes into a 4-byte local, overwriting the stack, and the queue DMA addresses were cut to 32 bits. gcc 15 refuses to build it (incompatible pointer types), so `nvme_disk` did not build for x86 gcc2 hybrid images at all. Three lines. |
| 2026-12-20 | `38f6c0f8d1` | block_cache: Fixed build with block/debug tracing turned on | Building `block_cache.cpp` with its block or debug tracing turned on (`BLOCK_CACHE_BLOCK_TRACING`, `BLOCK_CACHE_DEBUG_CHANGED`) failed: the trace entries referred to `block` and `cache` where they were not declared. Needed to trace the block cache while working on its error handling. |
| 2026-12-26 | `92a19ad7bf` | devfs: Implement permissions and access checks. | devfs showed an owner and a mode for every device node but never checked them, so any user could open, chmod or chown any device. Open, `opendir()`, `access()`, `mkdir()`, `chmod()` and `chown()` now follow the mode, nodes belong to root, and `grantpt()` sets the owner of a terminal through a kernel function. Taken without `dc9fe551ff` (page I/O through the IO hook), which touches the lines next to it and has a bug of its own: the conflict was resolved by keeping our page hooks and adding only `devfs_access()` |
| 2026-12-26 | `fa3c1f61f4` | devfs: Block raw disk devices and partitions from being opened by non-root. | Disks and partitions below `/dev/disk` are published with mode 0660 (root and group 0); registered disk images keep 0644. Without it, the checks of `92a19ad7bf` would still let every user read disks, and with them every file |
| 2026-12-26 | `e15fd48f3b` | devfs: Default to 0666 permissions. | Follow-up to `92a19ad7bf`: with the old mode 0644, now that it is checked, only root could write to `/dev/null` or open `/dev/ptmx` and `/dev/tty` for writing |

## Declined

When an upstream commit is looked at and rejected, record it here with the reason — that record
is what makes "we did not just run away" a checkable claim rather than a sentiment.

| Date | Upstream commit | Subject | Why not |
|---|---|---|---|
| 2026-11-08 | `8564207c29` | nvme_disk: add support for B_GET_DEVICE_NAME and B_GET_DEVICE_SERIAL_NUMBER | It copies the raw Identify Controller fields, which are padded with spaces and have no terminator. Names and serial numbers come back with trailing spaces, a 40-character model or 20-character serial loses its last character, and `user_strlcpy()` reads past the field looking for the end. Replaced by our own version in `nvme_disk.cpp`, which returns the trimmed strings libnvme already makes. `B_GET_DEVICE_SERIAL_NUMBER` keeps upstream's name, value, and line in `Drivers.h` |
| 2026-12-19 | `819a2561bb` | catattr: fix double free | The double free exists only after upstream `54e0bf0d0b`, which moved `catAttr()`'s buffer to `BStackOrHeapArray`. Our tree still allocates it with `malloc()` and frees it once on each path, so the import would leak the buffer for every attribute printed with `-r`. `54e0bf0d0b` itself touches 16 files, including app_server and the Interface Kit, and does not apply cleanly. Proposed in #1729 and closed after review |
| 2026-12-20 | `9629e35925` | telnetd: fix stack buffer overflow processing SLC suboptions | `add_slc()` and the rest of the SLC negotiation in `slc.c` are inside `#ifdef LINEMODE`, and our build never defines `LINEMODE` (the telnetd Jamfile sets only `USE_TERMIO` and `INET6`), so the overflow is not in our binary and the fix compiles to nothing. Worth taking if LINEMODE is ever enabled. Licence was cleared in #1733 |
