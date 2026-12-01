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
| 2026-11-30 | `6c10ad5bd4` | arp: free request_buffer when the cache entry is destroyed | An ARP entry deleted or flushed (`arp -d`, `arp -F`) while it was still resolving leaked the template request buffer it kept for retries. One line in the destructor. Our own change, merged upstream as Gerrit 11789 |
| 2026-11-30 | `2cb66f4e2f` | arp: send ARP gratuitious announcement on interface address(es) change. | Fixes upstream #20358: after an IPv4 address was configured, other hosts and the router did not learn it until we sent them traffic, so the machine could not be reached first. One announcement when an address is set |
| 2026-11-30 | `af754c7c26` | arp: Unify request buffer preparation. | Follow-up to `2cb66f4e2f`: the announcement code duplicated the resolve request code. Taken with it so `arp.cpp` matches upstream apart from our own changes |
| 2026-11-30 | `a4afe8234e` | userlandfs: fix gcc15 error | Drops the template arguments from the `VectorIterator` constructor names, which GCC 15 rejects with `-Werror`. Fixes the netfs and userlandfs builds (#716) |
| 2026-11-30 | `957a137954` | poorman: gcc15 complains about missing syslog function | GCC 15 rejects the call to `closelog()`, which was undeclared because the `syslog.h` include was commented out (#716) |
| 2026-11-30 | `45aa18d022` | math.h: don't redefine NAN and INFINITY | Guards the two macros so `math.h` does not redefine them when GCC 15 headers have already defined them (#716) |
| 2026-11-30 | `be6a3365c9` | libiconv: fix build with gcc15 | Adds a missing cast and drops an unprototyped `mbrtowc()` declaration, which C23 (the GCC 15 default) reads as taking no arguments (#716) |
| 2026-11-30 | `74d9d06b40` | kernel/util: fix inet_ntop parameters style for gcc15 | Replaces the K&R definitions, which C23 removed (#716) |
| 2026-11-30 | `14c29e9fb7` | libroot/musl: fix incompatible pointer type for gcc15 | Spells out the callback type in the `ftw()` cast, as `()` means no arguments in C23 (#716) |
| 2026-11-30 | `7cc639f6bd` | kernel/slab: avoid potential NULL value passed to kprintf | Passes the string "NULL" instead of a null pointer to a `%s` (#716) |
| 2026-11-30 | `18f5da1a8a` | net80211: define IEEE80211_CRYPTO_MODULE_ADD | Defines the macro as empty. Without it, GCC 15 reads its use in the CCMP code as an invalid declaration (#716) |
| 2026-11-30 | `1a5add3e1c` | package kit: Add constructor to silence warning. | Initializes `fDeleting` in a constructor. Our tree has only its follow-up, `b4cc02675f` (#716) |
| 2026-11-30 | `6247ecc5d7` | libnetservices2: gcc15 complains about missing virtual destructor | Adds virtual destructors to the HTTP body parser classes (#716) |
| 2026-11-30 | `c9881c8122` | libiconv: missing part to fix gcc15 build | Completes `be6a3365c9`: without `HAVE_WCHAR_T`, `iconv.h` declared the wide-character fallbacks with no parameters (#716) |
| 2026-11-30 | `7c34ce5470` | aironetwifi: disable int conversion warning for gcc15 | Adds `-Wno-int-conversion` for this driver (#716) |
| 2026-11-30 | `14fbf43015` | ArchitectureRules: disable error for warning unused-local-typedefs with gcc15 | Keeps the unused-local-typedefs warning from failing the kernel, kernel add-on, and boot loader builds (#716) |
| 2026-11-30 | `091337982a` | gutenprint: disable warning for gcc15 | Adds `-Wno-sign-compare` for the C++ code of this driver (#716) |
| 2026-11-30 | `bcd36485e0` | cortex: fix gcc15 warning: unused return value | Casts an intentionally ignored `remove()` result to void (#716) |

## Declined

When an upstream commit is looked at and rejected, record it here with the reason — that record
is what makes "we did not just run away" a checkable claim rather than a sentiment.

| Date | Upstream commit | Subject | Why not |
|---|---|---|---|
| 2026-11-08 | `8564207c29` | nvme_disk: add support for B_GET_DEVICE_NAME and B_GET_DEVICE_SERIAL_NUMBER | It copies the raw Identify Controller fields, which are padded with spaces and have no terminator. Names and serial numbers come back with trailing spaces, a 40-character model or 20-character serial loses its last character, and `user_strlcpy()` reads past the field looking for the end. Replaced by our own version in `nvme_disk.cpp`, which returns the trimmed strings libnvme already makes. `B_GET_DEVICE_SERIAL_NUMBER` keeps upstream's name, value, and line in `Drivers.h` |
