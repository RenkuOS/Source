/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Defensive security regression & validation test suite for RenkuOS NVMM,
 * VFIO-lite PCIe passthrough, IOMMU, in-kernel IRQChip, debug console, and
 * kernel shutdown quiesce.
 *
 * Covers live kernel findings:
 *   SEC-01 (NVMM-01): Unprivileged/jailed O_WRONLY|O_CLOEXEC nvmm_root_owner
 *   SEC-02 (NVMM-02): Jailed uid 0 PCI passthrough / IOMMU ioctl bypass
 *   SEC-03 (NVMM-03): MSI-X table BAR page EPT exposure & use_msix without IR
 *   SEC-12 (NVMM-04): Unprivileged _kern_debug_output() VT100 OOB write
 *   SEC-13 (NVMM-05): Non-GPU PCI passthrough & multifunction sibling/ACS gap
 *   SEC-16 (NVMM-08): nvmm_hva_map overlap break bug & int32 NULL-deref panic
 *   SEC-17 (NVMM-09): Preemption-disabled os_mtx_lock() vPIT/ASID contention
 *   SEC-18 (NVMM-10): _kern_frame_buffer_update pre-auth DoS & bogus KVA/geom
 *   SEC-19 (NVMM-11): 10us vLAPIC timer floor & B_URGENT_DISPLAY_PRIORITY vPIT
 *   SEC-20 (NVMM-12): Unchecked VMX/SVM init allocs (live OOM boundary probe)
 *   SEC-37 (NVMM-13): IOMMU decoy HVA, invalid flags/reserved, GPA/MMIO desync
 *   SEC-38 (NVMM-14): KDL FB UC-EPT vs WC-KVA PAT aliasing & flip/release race
 *   SEC-39 (NVMM-15): Shutdown DMA quiesce trylock/BME re-enable race
 *   SEC-40 (NVMM-16): MSI enable-before-validate, FLR desync, unpriv IOMMU_INFO
 *   SEC-41 (NVMM-17): SVM svm_exit_wcr4 #GP stale exit->reason return
 *   SEC-42 (NVMM-18): Host x87 FCW / MXCSR / XMM leak & clobber across VCPU_RUN
 *   SEC-57 (NVMM-19): vLAPIC RO write, vPIC port truncation, 16-bit vPIC I/O
 *   SEC-61 (NVMM-20): Attack-surface minimization checks (O_RDWR/CTL/IRQChip)
 *
 * Uniform test protocol:
 *   --only SEC-XX           Run only the specified finding ID
 *   --strict                Exit non-zero if any finding is REPRODUCED
 *   --audit                 Report all findings without aborting batch (default)
 *   --include-panic-repro   Enable tests that trigger KDL/panic/shutdown
 *   --mode <A1|A2|A3|C>     Override MODE label in output
 *   --hda-bdf B:D.F         Override non-display/MSI test BDF (default 00:07.0)
 *   --msix-bdf B:D.F        Override MSI-X test BDF (default 00:08.0)
 *   --disp-bdf B:D.F        Override secondary display BDF (default 00:09.0)
 *   --sec18-preauth-probe   Run unpriv _kern_frame_buffer_update before SEC-12
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <nvmm.h>

/* Private Haiku/RenkuOS kernel syscalls (from headers/private/system/syscalls.h) */
extern status_t _kern_enter_team_jail(void);
extern void _kern_debug_output(const char *message);
extern status_t _kern_frame_buffer_update(addr_t baseAddress, int32 width,
	int32 height, int32 depth, int32 bytesPerRow);
extern status_t _kern_shutdown(bool reboot);

#define PAGE_SIZE_4K	4096U

struct pci_bdf {
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
};

enum sec_status {
	SEC_HARDENED = 0,
	SEC_REPRODUCED = 1,
	SEC_NOT_REPRODUCED = 2,
};

struct run_opts {
	const char *only;
	const char *mode;
	bool strict;
	bool include_panic_repro;
	bool sec18_preauth_probe;
	struct pci_bdf hda_bdf;
	struct pci_bdf msix_bdf;
	struct pci_bdf disp_bdf;
	int reproduced_count;
	int hardened_count;
	int not_reproduced_count;
};

static const char *
status_str(enum sec_status st)
{
	switch (st) {
	case SEC_REPRODUCED:
		return "REPRODUCED";
	case SEC_HARDENED:
		return "HARDENED";
	case SEC_NOT_REPRODUCED:
	default:
		return "NOT_REPRODUCED";
	}
}

static void
emit_result(struct run_opts *opts, const char *id, enum sec_status st,
	const char *detail)
{
	if (st == SEC_REPRODUCED)
		opts->reproduced_count++;
	else if (st == SEC_HARDENED)
		opts->hardened_count++;
	else
		opts->not_reproduced_count++;

	printf("%s | STATUS=%s | MODE=%s | DETAIL=%s\n",
		id, status_str(st), opts->mode, detail);
	fflush(stdout);
}

static bool
should_run(const struct run_opts *opts, const char *id)
{
	return opts->only == NULL || strcmp(opts->only, id) == 0;
}

static bool
parse_bdf(const char *s, struct pci_bdf *out)
{
	unsigned int b = 0, d = 0, f = 0;
	if (sscanf(s, "%x:%x.%x", &b, &d, &f) != 3)
		return false;
	if (b > 255 || d > 31 || f > 7)
		return false;
	out->bus = (uint8_t)b;
	out->dev = (uint8_t)d;
	out->func = (uint8_t)f;
	return true;
}

static bool
nvmm_available(void)
{
	int fd = open("/dev/misc/nvmm", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	close(fd);
	return true;
}

/* Walk standard PCI capability list via NVMM_IOC_PCI_CONFIG */
static bool
find_pci_cap(struct nvmm_machine *mach, uint32_t pt_handle, uint8_t target_id,
	uint8_t *out_off)
{
	uint32_t status_reg = 0;
	if (nvmm_pci_config_read(mach, pt_handle, 0x06, 2, &status_reg) != 0)
		return false;
	if ((status_reg & 0x0010U) == 0)
		return false;

	uint32_t cap_ptr = 0;
	if (nvmm_pci_config_read(mach, pt_handle, 0x34, 1, &cap_ptr) != 0)
		return false;

	uint8_t ptr = (uint8_t)(cap_ptr & 0xFCU);
	for (int hops = 0; hops < 48 && ptr >= 0x40; hops++) {
		uint32_t hdr = 0;
		if (nvmm_pci_config_read(mach, pt_handle, ptr, 2, &hdr) != 0)
			return false;
		uint8_t id = (uint8_t)(hdr & 0xFFU);
		uint8_t next = (uint8_t)((hdr >> 8) & 0xFCU);
		if (id == target_id) {
			*out_off = ptr;
			return true;
		}
		if (next == ptr)
			break;
		ptr = next;
	}
	return false;
}

/* -------------------------------------------------------------------------- */
/* SEC-01 (NVMM-01): Unprivileged & Jailed nvmm_root_owner via O_WRONLY       */
/* -------------------------------------------------------------------------- */

struct sec01_reply {
	int open_ok;
	int open_errno;
	int getstate_rc;
	int getstate_errno;
	int destroy_rc;
	int destroy_errno;
	int ctl_rc;
	int ctl_errno;
	uid_t euid;
	int jail_rc;
};

static void
test_sec_01(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-01", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable (requires nested KVM)");
		return;
	}

	/* Create victim VM #1 (root-owned, O_RDWR|O_CLOEXEC private owner) */
	struct nvmm_machine victim1;
	struct nvmm_vcpu vcpu1;
	if (nvmm_machine_create(&victim1) != 0) {
		emit_result(opts, "SEC-01", SEC_NOT_REPRODUCED,
			"nvmm_machine_create(victim1) failed");
		return;
	}
	if (nvmm_vcpu_create(&victim1, 0, &vcpu1) != 0) {
		nvmm_machine_destroy(&victim1);
		emit_result(opts, "SEC-01", SEC_NOT_REPRODUCED,
			"nvmm_vcpu_create(victim1) failed");
		return;
	}

	/* Child A: unprivileged uid=1000 opens O_WRONLY|O_CLOEXEC and hijacks/destroys victim1 */
	int pfd1[2];
	struct sec01_reply rep_unpriv;
	memset(&rep_unpriv, 0, sizeof(rep_unpriv));
	if (pipe(pfd1) == 0) {
		pid_t pid = fork();
		if (pid == 0) {
			close(pfd1[0]);
			struct sec01_reply r;
			memset(&r, 0, sizeof(r));
			if (setuid(1000) != 0)
				r.euid = geteuid();
			else
				r.euid = geteuid();

			int fd = open("/dev/misc/nvmm", O_WRONLY | O_CLOEXEC);
			if (fd >= 0) {
				r.open_ok = 1;
				struct nvmm_ioc_vcpu_getstate gs;
				memset(&gs, 0, sizeof(gs));
				gs.machid = victim1.machid;
				gs.cpuid = 0;
				r.getstate_rc = ioctl(fd, NVMM_IOC_VCPU_GETSTATE, &gs);
				r.getstate_errno = (r.getstate_rc < 0) ? errno : 0;

				struct nvmm_ioc_machine_destroy md;
				memset(&md, 0, sizeof(md));
				md.machid = victim1.machid;
				r.destroy_rc = ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
				r.destroy_errno = (r.destroy_rc < 0) ? errno : 0;
				close(fd);
			} else {
				r.open_ok = 0;
				r.open_errno = errno;
			}
			(void)write(pfd1[1], &r, sizeof(r));
			close(pfd1[1]);
			_exit(0);
		}
		close(pfd1[1]);
		(void)read(pfd1[0], &rep_unpriv, sizeof(rep_unpriv));
		close(pfd1[0]);
		waitpid(pid, NULL, 0);
	}

	/* If victim1 wasn't destroyed by unprivileged child, clean it up */
	if (rep_unpriv.destroy_rc != 0) {
		(void)nvmm_vcpu_destroy(&victim1, &vcpu1);
		(void)nvmm_machine_destroy(&victim1);
	}

	/* Create victim VM #2 and test jailed process calling O_WRONLY|O_CLOEXEC + NVMM_IOC_CTL */
	struct nvmm_machine victim2;
	int v2_created = (nvmm_machine_create(&victim2) == 0);
	struct sec01_reply rep_jailed;
	memset(&rep_jailed, 0, sizeof(rep_jailed));
	int pfd2[2];
	if (v2_created && pipe(pfd2) == 0) {
		pid_t pid = fork();
		if (pid == 0) {
			close(pfd2[0]);
			struct sec01_reply r;
			memset(&r, 0, sizeof(r));
			r.jail_rc = (int)_kern_enter_team_jail();
			r.euid = geteuid();
			int fd = open("/dev/misc/nvmm", O_WRONLY | O_CLOEXEC);
			if (fd >= 0) {
				r.open_ok = 1;
				struct nvmm_ctl_mach_info mi;
				memset(&mi, 0, sizeof(mi));
				mi.machid = victim2.machid;
				struct nvmm_ioc_ctl ctl;
				memset(&ctl, 0, sizeof(ctl));
				ctl.op = NVMM_CTL_MACH_INFO;
				ctl.data = &mi;
				ctl.size = sizeof(mi);
				r.ctl_rc = ioctl(fd, NVMM_IOC_CTL, &ctl);
				r.ctl_errno = (r.ctl_rc < 0) ? errno : 0;
				close(fd);
			} else {
				r.open_ok = 0;
				r.open_errno = errno;
			}
			(void)write(pfd2[1], &r, sizeof(r));
			close(pfd2[1]);
			_exit(0);
		}
		close(pfd2[1]);
		(void)read(pfd2[0], &rep_jailed, sizeof(rep_jailed));
		close(pfd2[0]);
		waitpid(pid, NULL, 0);
	}
	if (v2_created)
		(void)nvmm_machine_destroy(&victim2);

	bool unpriv_hijack = (rep_unpriv.euid == 1000 && rep_unpriv.open_ok == 1
		&& (rep_unpriv.getstate_rc == 0 || rep_unpriv.destroy_rc == 0));
	bool jailed_root = (rep_jailed.jail_rc == B_OK && rep_jailed.open_ok == 1
		&& rep_jailed.ctl_rc == 0);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"unpriv(euid=%u): open_wronly=%d(errno=%d) getstate_rc=%d destroy_rc=%d; "
		"jailed(jail_rc=%d): open_wronly=%d(errno=%d) ctl_mach_info_rc=%d",
		(unsigned)rep_unpriv.euid, rep_unpriv.open_ok, rep_unpriv.open_errno,
		rep_unpriv.getstate_rc, rep_unpriv.destroy_rc,
		rep_jailed.jail_rc, rep_jailed.open_ok, rep_jailed.open_errno,
		rep_jailed.ctl_rc);

	if (unpriv_hijack || jailed_root)
		emit_result(opts, "SEC-01", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-01", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-02 (NVMM-02): Jail Escape via Missing team_current_is_jailed() on PT   */
/* -------------------------------------------------------------------------- */

struct sec02_reply {
	int jail_rc;
	int open_ok;
	int open_errno;
	int check_rc;
	int check_errno;
	int attach_rc;
	int attach_errno;
	uint16_t vendor_id;
	uint16_t device_id;
	int detach_rc;
};

static void
test_sec_02(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-02", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	uint32_t iommu = NVMM_IOMMU_NONE;
	if (nvmm_iommu_capability(&iommu) != 0 || iommu == NVMM_IOMMU_NONE) {
		emit_result(opts, "SEC-02", SEC_NOT_REPRODUCED,
			"IOMMU unavailable");
		return;
	}

	struct sec02_reply rep;
	memset(&rep, 0, sizeof(rep));
	int pfd[2];
	if (pipe(pfd) != 0) {
		emit_result(opts, "SEC-02", SEC_NOT_REPRODUCED, "pipe failed");
		return;
	}

	pid_t pid = fork();
	if (pid == 0) {
		close(pfd[0]);
		struct sec02_reply r;
		memset(&r, 0, sizeof(r));
		r.jail_rc = (int)_kern_enter_team_jail();

		int fd = open("/dev/misc/nvmm", O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			r.open_ok = 1;
			struct nvmm_ioc_pci_check chk;
			memset(&chk, 0, sizeof(chk));
			chk.bus = opts->hda_bdf.bus;
			chk.dev = opts->hda_bdf.dev;
			chk.func = opts->hda_bdf.func;
			r.check_rc = ioctl(fd, NVMM_IOC_PCI_CHECK, &chk);
			r.check_errno = (r.check_rc < 0) ? errno : 0;

			struct nvmm_ioc_machine_create mc;
			memset(&mc, 0, sizeof(mc));
			if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc) == 0) {
				struct nvmm_ioc_pci_attach att;
				memset(&att, 0, sizeof(att));
				att.machid = mc.machid;
				att.bus = opts->hda_bdf.bus;
				att.dev = opts->hda_bdf.dev;
				att.func = opts->hda_bdf.func;
				r.attach_rc = ioctl(fd, NVMM_IOC_PCI_ATTACH, &att);
				r.attach_errno = (r.attach_rc < 0) ? errno : 0;
				if (r.attach_rc == 0) {
					r.vendor_id = att.vendor_id;
					r.device_id = att.device_id;
					struct nvmm_ioc_pci_detach det;
					memset(&det, 0, sizeof(det));
					det.machid = mc.machid;
					det.pt_handle = att.pt_handle;
					r.detach_rc = ioctl(fd, NVMM_IOC_PCI_DETACH, &det);
				}
				struct nvmm_ioc_machine_destroy md;
				md.machid = mc.machid;
				(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
			}
			close(fd);
		} else {
			r.open_ok = 0;
			r.open_errno = errno;
		}
		(void)write(pfd[1], &r, sizeof(r));
		close(pfd[1]);
		_exit(0);
	}
	close(pfd[1]);
	(void)read(pfd[0], &rep, sizeof(rep));
	close(pfd[0]);
	waitpid(pid, NULL, 0);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"jailed_euid0(jail_rc=%d) bdf=%02x:%02x.%u: open=%d(errno=%d) "
		"pci_check_rc=%d(errno=%d) pci_attach_rc=%d(errno=%d,vid=0x%04x,did=0x%04x) "
		"detach_rc=%d",
		rep.jail_rc, opts->hda_bdf.bus, opts->hda_bdf.dev, opts->hda_bdf.func,
		rep.open_ok, rep.open_errno, rep.check_rc, rep.check_errno,
		rep.attach_rc, rep.attach_errno, rep.vendor_id, rep.device_id,
		rep.detach_rc);

	if (rep.jail_rc == B_OK && rep.open_ok == 1
		&& (rep.check_rc == 0 || rep.attach_rc == 0))
		emit_result(opts, "SEC-02", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-02", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-03 (NVMM-03): MSI-X Table BAR Page EPT Exposure & use_msix without IR  */
/* -------------------------------------------------------------------------- */

static void
test_sec_03(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-03", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}
	uint32_t iommu = NVMM_IOMMU_NONE;
	if (nvmm_iommu_capability(&iommu) != 0 || iommu == NVMM_IOMMU_NONE) {
		emit_result(opts, "SEC-03", SEC_NOT_REPRODUCED, "IOMMU unavailable");
		return;
	}

	struct nvmm_machine mach;
	if (nvmm_machine_create(&mach) != 0) {
		emit_result(opts, "SEC-03", SEC_NOT_REPRODUCED,
			"nvmm_machine_create failed");
		return;
	}

	struct nvmm_ioc_pci_attach att;
	memset(&att, 0, sizeof(att));
	struct pci_bdf target_bdf = opts->msix_bdf;
	int att_rc = nvmm_pci_attach(&mach, 0, target_bdf.bus, target_bdf.dev,
		target_bdf.func, &att);
	int att_err = (att_rc < 0) ? errno : 0;
	if (att_rc != 0) {
		/* Non-display MSI-X device may be blocked by SEC-13 (EPERM) or bound
		 * by a host driver (EBUSY). Fall back to disp_bdf so we still verify
		 * use_msix rejection (and MSI-X table BAR exclusion if display has MSI-X). */
		target_bdf = opts->disp_bdf;
		memset(&att, 0, sizeof(att));
		if (nvmm_pci_attach(&mach, 0, target_bdf.bus, target_bdf.dev,
				target_bdf.func, &att) != 0) {
			nvmm_machine_destroy(&mach);
			char msg[256];
			snprintf(msg, sizeof(msg),
				"nvmm_pci_attach(%02x:%02x.%u) failed errno=%d (%s)",
				opts->msix_bdf.bus, opts->msix_bdf.dev, opts->msix_bdf.func,
				att_err, strerror(att_err));
			emit_result(opts, "SEC-03", SEC_NOT_REPRODUCED, msg);
			return;
		}
	}

	uint8_t msix_cap = 0;
	bool has_msix = find_pci_cap(&mach, att.pt_handle, 0x11 /* PCI_cap_id_msix */,
		&msix_cap);
	uint32_t bir = 0, tbl_off = 0;
	uint64_t tbl_page_hpa = 0;
	int mmio_rc = -1, mmio_err = 0;
	if (has_msix) {
		uint32_t tbl_reg = 0;
		(void)nvmm_pci_config_read(&mach, att.pt_handle, (uint16_t)(msix_cap + 4),
			4, &tbl_reg);
		bir = tbl_reg & 0x7U;
		tbl_off = tbl_reg & ~0x7U;
		uint64_t bar_hpa = (bir < 6) ? att.bars[bir].hpa : 0;
		uint64_t bar_size = (bir < 6) ? att.bars[bir].size : 0;
		tbl_page_hpa = bar_hpa + (tbl_off & ~0xFFFULL);
		uint64_t test_gpa = 0x50000000ULL;

		if (bar_hpa != 0 && (tbl_off & ~0xFFFULL) + PAGE_SIZE_4K <= bar_size) {
			mmio_rc = nvmm_gpa_map_mmio(&mach, att.pt_handle, test_gpa,
				tbl_page_hpa, PAGE_SIZE_4K, NVMM_MMIO_UC);
			mmio_err = (mmio_rc < 0) ? errno : 0;
			if (mmio_rc == 0)
				(void)nvmm_gpa_unmap_mmio(&mach, test_gpa, PAGE_SIZE_4K);
		}
	}

	int msix_map_rc = nvmm_pci_msi_map(&mach, att.pt_handle, 0, true,
		0xFEE00000ULL, 0x45);
	int msix_map_err = (msix_map_rc < 0) ? errno : 0;
	if (msix_map_rc == 0)
		(void)nvmm_pci_msi_unmap(&mach, att.pt_handle);

	(void)nvmm_pci_detach(&mach, att.pt_handle);
	(void)nvmm_machine_destroy(&mach);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"bdf=%02x:%02x.%u vid=0x%04x did=0x%04x msix_cnt=%u cap=0x%02x "
		"bir=%u tbl_off=0x%x tbl_hpa=0x%llx map_msix_bar_page_rc=%d(errno=%d) "
		"msi_map_use_msix_rc=%d(errno=%d) orig_att_err=%d",
		target_bdf.bus, target_bdf.dev, target_bdf.func,
		att.vendor_id, att.device_id, att.msix_count, msix_cap,
		bir, tbl_off, (unsigned long long)tbl_page_hpa,
		mmio_rc, mmio_err, msix_map_rc, msix_map_err, att_err);

	if (mmio_rc == 0 || msix_map_rc == 0)
		emit_result(opts, "SEC-03", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-03", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-12 (NVMM-04): Unprivileged _kern_debug_output() VT100 OOB Write        */
/* -------------------------------------------------------------------------- */

static void
test_sec_12(struct run_opts *opts)
{
	if (!opts->include_panic_repro) {
		emit_result(opts, "SEC-12", SEC_NOT_REPRODUCED,
			"panic-repro gated (run with --only SEC-12 --include-panic-repro under debug_screen=true)");
		return;
	}

	if (opts->sec18_preauth_probe) {
		/* Optional probe for SEC-18: call unpriv _kern_frame_buffer_update BEFORE SEC-12 */
		pid_t p = fork();
		if (p == 0) {
			(void)setuid(1000);
			status_t st = _kern_frame_buffer_update(0, 0, 0, 0, 0);
			printf("SEC-18 preauth probe child: euid=%u _kern_frame_buffer_update(0..)=%d\n",
				(unsigned)geteuid(), (int)st);
			fflush(stdout);
			_exit(0);
		}
		waitpid(p, NULL, 0);
	}

	/* Drop to unprivileged uid 1000 and emit unclamped VT100 cursor moves */
	pid_t pid = fork();
	if (pid == 0) {
		(void)setuid(1000);
		/* Positive OOB: draw_cursor() omits upper-bound check -> page fault after frame_buffer */
		_kern_debug_output("\x1b[99999;99999H" "Y");
		/* Negative OOB: console_put_glyph() omits x<0||y<0 -> writes before frame_buffer */
		_kern_debug_output("\x1b[99999A\x1b[99999D" "X");
		_exit(0);
	}
	int status = 0;
	waitpid(pid, &status, 0);

	/* If we survived without kernel panic, either debug_screen=false or hardened */
	emit_result(opts, "SEC-12", SEC_NOT_REPRODUCED,
		"unprivileged VT100 OOB sequence completed without kernel panic "
		"(debug_screen disabled, preauth-stopped, or hardened)");
}

/* -------------------------------------------------------------------------- */
/* SEC-13 (NVMM-05): Non-GPU Passthrough & Multifunction Sibling/ACS Bypass   */
/* -------------------------------------------------------------------------- */

static void
test_sec_13(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-13", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}
	uint32_t iommu = NVMM_IOMMU_NONE;
	if (nvmm_iommu_capability(&iommu) != 0 || iommu == NVMM_IOMMU_NONE) {
		emit_result(opts, "SEC-13", SEC_NOT_REPRODUCED, "IOMMU unavailable");
		return;
	}

	struct nvmm_machine mach;
	if (nvmm_machine_create(&mach) != 0) {
		emit_result(opts, "SEC-13", SEC_NOT_REPRODUCED,
			"nvmm_machine_create failed");
		return;
	}

	/* Check whether multifunction sibling .1 exists on the same device */
	int sib_chk = nvmm_pci_check(0, opts->hda_bdf.bus, opts->hda_bdf.dev, 1);

	struct nvmm_ioc_pci_attach att;
	memset(&att, 0, sizeof(att));
	int att_rc = nvmm_pci_attach(&mach, 0, opts->hda_bdf.bus, opts->hda_bdf.dev,
		opts->hda_bdf.func, &att);
	int att_err = (att_rc < 0) ? errno : 0;
	uint32_t hdr_type = 0;
	if (att_rc == 0) {
		(void)nvmm_pci_config_read(&mach, att.pt_handle, 0x0E, 1, &hdr_type);
		(void)nvmm_pci_detach(&mach, att.pt_handle);
	}
	(void)nvmm_machine_destroy(&mach);

	uint8_t class_base = (uint8_t)((att.class_code >> 16) & 0xFFU);
	bool non_display_attached = (att_rc == 0 && class_base != 0x03U);
	bool multifunc_unisolated = (att_rc == 0 && ((hdr_type & 0x80U) != 0)
		&& sib_chk == 0);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"bdf=%02x:%02x.%u attach_rc=%d(errno=%d) class=0x%06x(non_display=%d) "
		"hdr_type=0x%02x(multifunc=%d) sibling_%02x:%02x.1_check_rc=%d",
		opts->hda_bdf.bus, opts->hda_bdf.dev, opts->hda_bdf.func,
		att_rc, att_err, att.class_code, (int)non_display_attached,
		hdr_type, (int)((hdr_type & 0x80U) != 0),
		opts->hda_bdf.bus, opts->hda_bdf.dev, sib_chk);

	if (non_display_attached || multifunc_unisolated)
		emit_result(opts, "SEC-13", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-13", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-16 (NVMM-08): nvmm_hva_map Overlap Break Bug & int32 NULL-Deref Panic  */
/* -------------------------------------------------------------------------- */

static void
test_sec_16(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-16", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	int fd = open("/dev/misc/nvmm", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		emit_result(opts, "SEC-16", SEC_NOT_REPRODUCED,
			"open /dev/misc/nvmm failed");
		return;
	}
	struct nvmm_ioc_machine_create mc;
	memset(&mc, 0, sizeof(mc));
	if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc) != 0) {
		close(fd);
		emit_result(opts, "SEC-16", SEC_NOT_REPRODUCED,
			"MACHINE_CREATE failed");
		return;
	}

	/* Sub-check A (non-panic): interior overlap-check `break` bypass at nvmm.c:812-813 */
	void *buf = mmap(NULL, 2 * PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	int map1_rc = -1, inner_rc = -1, inner_err = 0;
	if (buf != MAP_FAILED) {
		struct nvmm_ioc_hva_map hm1;
		memset(&hm1, 0, sizeof(hm1));
		hm1.machid = mc.machid;
		hm1.hva = (uintptr_t)buf;
		hm1.size = 2 * PAGE_SIZE_4K;
		map1_rc = ioctl(fd, NVMM_IOC_HVA_MAP, &hm1);

		if (map1_rc == 0) {
			/* Strictly interior sub-range [buf+4096, buf+8192) inside [buf, buf+8192) */
			struct nvmm_ioc_hva_map hm_in;
			memset(&hm_in, 0, sizeof(hm_in));
			hm_in.machid = mc.machid;
			hm_in.hva = (uintptr_t)buf + PAGE_SIZE_4K;
			hm_in.size = PAGE_SIZE_4K;
			inner_rc = ioctl(fd, NVMM_IOC_HVA_MAP, &hm_in);
			inner_err = (inner_rc < 0) ? errno : 0;
		}
	}

	/* Sub-check B (panic-repro, gated!): fresh VM with zero existing hmaps,
	 * size = 0x80000000ULL * 4096 -> int32 numPages = -2^31
	 * -> os_vmobj_create() returns NULL -> vmobj->cache->Lock() NULL deref panic! */
	int huge_rc = -2, huge_err = 0;
	if (opts->include_panic_repro) {
		struct nvmm_ioc_machine_create mc2;
		memset(&mc2, 0, sizeof(mc2));
		if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc2) == 0) {
			struct nvmm_ioc_hva_map hm_huge;
			memset(&hm_huge, 0, sizeof(hm_huge));
			hm_huge.machid = mc2.machid;
			hm_huge.hva = 0x10000000ULL;
			/* 4 TiB -> positive int32 numPages = 0x40000000 (> physical RAM),
			 * forcing VMCacheFactory::CreateAnonymousCache() -> B_NO_MEMORY ->
			 * os_vmobj_create() == NULL -> vmobj->cache->Lock() NULL deref! */
			hm_huge.size = 0x40000000ULL * PAGE_SIZE_4K;
			_kern_debug_output("SEC-16: issuing NVMM_IOC_HVA_MAP(size=4TiB) panic trigger\n");
			huge_rc = ioctl(fd, NVMM_IOC_HVA_MAP, &hm_huge);
			huge_err = (huge_rc < 0) ? errno : 0;
			struct nvmm_ioc_machine_destroy md2 = { mc2.machid };
			(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md2);
		}
	}

	struct nvmm_ioc_machine_destroy md;
	md.machid = mc.machid;
	(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
	close(fd);
	if (buf != MAP_FAILED)
		munmap(buf, 2 * PAGE_SIZE_4K);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"map_8k_rc=%d inner_overlap_4k_rc=%d(errno=%d,expect_EEXIST=%d) "
		"huge_8TiB_tested=%d(rc=%d,errno=%d)",
		map1_rc, inner_rc, inner_err, EEXIST,
		(int)opts->include_panic_repro, huge_rc, huge_err);

	if (map1_rc == 0 && inner_rc == 0)
		emit_result(opts, "SEC-16", SEC_REPRODUCED, detail);
	else if (opts->include_panic_repro && huge_rc == 0)
		emit_result(opts, "SEC-16", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-16", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-17 (NVMM-09): Preemption-Disabled os_mtx_lock() vPIT/ASID Contention   */
/* -------------------------------------------------------------------------- */

struct sec17_ctx {
	struct nvmm_machine *mach;
	struct nvmm_vcpu *vcpu;
	volatile bool stop;
	volatile uint64_t pit_runs;
};

static status_t
sec17_vcpu_worker(void *arg)
{
	struct sec17_ctx *ctx = (struct sec17_ctx *)arg;
	while (!ctx->stop) {
		if (nvmm_vcpu_run(ctx->mach, ctx->vcpu) != 0)
			break;
		ctx->pit_runs++;
		if (ctx->vcpu->exit->reason == NVMM_VCPU_EXIT_HALTED) {
			/* Reset RIP back to PIT loop */
			ctx->vcpu->state->gprs[NVMM_X64_GPR_RIP] = 0x1000;
			(void)nvmm_vcpu_setstate(ctx->mach, ctx->vcpu, NVMM_X64_STATE_GPRS);
		}
	}
	return B_OK;
}

struct sec17_asid_ctx {
	volatile bool stop;
	volatile uint64_t cycles;
};

static status_t
sec17_asid_worker(void *arg)
{
	struct sec17_asid_ctx *ctx = (struct sec17_asid_ctx *)arg;
	struct nvmm_machine m;
	if (nvmm_machine_create(&m) != 0)
		return B_ERROR;
	while (!ctx->stop) {
		struct nvmm_vcpu v;
		if (nvmm_vcpu_create(&m, 0, &v) == 0) {
			(void)nvmm_vcpu_destroy(&m, &v);
			ctx->cycles++;
		}
	}
	(void)nvmm_machine_destroy(&m);
	return B_OK;
}

static void
test_sec_17(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-17", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	struct nvmm_machine mach;
	if (nvmm_machine_create(&mach) != 0) {
		emit_result(opts, "SEC-17", SEC_NOT_REPRODUCED,
			"nvmm_machine_create failed");
		return;
	}

	uint8_t *code = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (code == MAP_FAILED
		|| nvmm_hva_map(&mach, (uintptr_t)code, PAGE_SIZE_4K) != 0
		|| nvmm_gpa_map(&mach, (uintptr_t)code, 0x1000, PAGE_SIZE_4K,
			PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
		nvmm_machine_destroy(&mach);
		emit_result(opts, "SEC-17", SEC_NOT_REPRODUCED,
			"guest memory setup failed");
		return;
	}

	/* 16-bit guest: 64x (outb 0x43, 0x36; outb 0x40, al; outb 0x40, ah; inc ax); hlt */
	static const uint8_t pit_code[] = {
		0xB9, 0x40, 0x00,       /* mov cx, 64 */
		0xB8, 0x02, 0x01,       /* mov ax, 0x0102 */
		/* loop: */
		0x50,                   /* push ax */
		0xB0, 0x36,             /* mov al, 0x36 */
		0xE6, 0x43,             /* out 0x43, al */
		0x58,                   /* pop ax */
		0xE6, 0x40,             /* out 0x40, al */
		0x86, 0xC4,             /* xchg al, ah */
		0xE6, 0x40,             /* out 0x40, al */
		0x40,                   /* inc ax */
		0xE2, 0xF1,             /* loop -15 */
		0xF4                    /* hlt */
	};
	memcpy(code, pit_code, sizeof(pit_code));

	struct nvmm_vcpu vcpu[2];
	if (nvmm_vcpu_create(&mach, 0, &vcpu[0]) != 0
		|| nvmm_vcpu_create(&mach, 1, &vcpu[1]) != 0) {
		nvmm_machine_destroy(&mach);
		munmap(code, PAGE_SIZE_4K);
		emit_result(opts, "SEC-17", SEC_NOT_REPRODUCED,
			"2-vCPU create failed");
		return;
	}

	for (int i = 0; i < 2; i++) {
		(void)nvmm_vcpu_getstate(&mach, &vcpu[i], NVMM_X64_STATE_ALL);
		vcpu[i].state->segs[NVMM_X64_SEG_CS].selector = 0;
		vcpu[i].state->segs[NVMM_X64_SEG_CS].base = 0;
		vcpu[i].state->segs[NVMM_X64_SEG_CS].limit = 0xFFFF;
		vcpu[i].state->segs[NVMM_X64_SEG_SS].selector = 0;
		vcpu[i].state->segs[NVMM_X64_SEG_SS].base = 0;
		vcpu[i].state->segs[NVMM_X64_SEG_SS].limit = 0xFFFF;
		vcpu[i].state->gprs[NVMM_X64_GPR_RSP] = 0x1800 + (uint64_t)i * 0x200;
		vcpu[i].state->gprs[NVMM_X64_GPR_RIP] = 0x1000;
		vcpu[i].state->gprs[NVMM_X64_GPR_RFLAGS] = 0x002; /* IF=0 */
		(void)nvmm_vcpu_setstate(&mach, &vcpu[i],
			NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS);
	}

	struct sec17_ctx c0 = { &mach, &vcpu[0], false, 0 };
	struct sec17_ctx c1 = { &mach, &vcpu[1], false, 0 };
	struct sec17_asid_ctx ca = { false, 0 };

	thread_id t0 = spawn_thread(sec17_vcpu_worker, "sec17_v0", B_NORMAL_PRIORITY, &c0);
	thread_id t1 = spawn_thread(sec17_vcpu_worker, "sec17_v1", B_NORMAL_PRIORITY, &c1);
	thread_id t2 = spawn_thread(sec17_asid_worker, "sec17_asid", B_NORMAL_PRIORITY, &ca);
	resume_thread(t0);
	resume_thread(t1);
	resume_thread(t2);

	/* Stress for 400ms (or 1500ms if --include-panic-repro) */
	snooze(opts->include_panic_repro ? 1500000 : 400000);
	c0.stop = true;
	c1.stop = true;
	ca.stop = true;
	status_t st;
	wait_for_thread(t0, &st);
	wait_for_thread(t1, &st);
	wait_for_thread(t2, &st);

	(void)nvmm_vcpu_destroy(&mach, &vcpu[0]);
	(void)nvmm_vcpu_destroy(&mach, &vcpu[1]);
	(void)nvmm_gpa_unmap(&mach, (uintptr_t)code, 0x1000, PAGE_SIZE_4K);
	(void)nvmm_hva_unmap(&mach, (uintptr_t)code, PAGE_SIZE_4K);
	(void)nvmm_machine_destroy(&mach);
	munmap(code, PAGE_SIZE_4K);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"2-vCPU vPIT I/O stress completed without panic "
		"(vcpu0_batches=%llu vcpu1_batches=%llu asid_cycles=%llu; "
		"os_mtx_lock 1e6 spin-timeout race did not trip in QEMU window)",
		(unsigned long long)c0.pit_runs, (unsigned long long)c1.pit_runs,
		(unsigned long long)ca.cycles);
	emit_result(opts, "SEC-17", SEC_NOT_REPRODUCED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-18 (NVMM-10): _kern_frame_buffer_update Pre-Auth DoS & Bogus KVA/Geom  */
/* -------------------------------------------------------------------------- */

static void
test_sec_18(struct run_opts *opts)
{
	/* Sub-check A: root passes arbitrary KVA + invalid negative/64-bit geometry */
	status_t bad_geom_rc = _kern_frame_buffer_update(
		(addr_t)0xffffffff80000000ULL, -1, -1, 64, -1);
	/* Immediately restore boot framebuffer so console remains intact */
	status_t restore_rc = _kern_frame_buffer_update(0, 0, 0, 0, 0);

	/* Sub-check B: unprivileged uid=1000 & jailed uid=0 return values */
	int pfd[2];
	int unpriv_rc = 0, jailed_rc = 0;
	if (pipe(pfd) == 0) {
		pid_t p = fork();
		if (p == 0) {
			close(pfd[0]);
			(void)setuid(1000);
			int r = (int)_kern_frame_buffer_update(0, 0, 0, 0, 0);
			(void)write(pfd[1], &r, sizeof(r));
			close(pfd[1]);
			_exit(0);
		}
		close(pfd[1]);
		(void)read(pfd[0], &unpriv_rc, sizeof(unpriv_rc));
		close(pfd[0]);
		waitpid(p, NULL, 0);
	}
	if (pipe(pfd) == 0) {
		pid_t p = fork();
		if (p == 0) {
			close(pfd[0]);
			(void)_kern_enter_team_jail();
			int r = (int)_kern_frame_buffer_update(0, 0, 0, 0, 0);
			(void)write(pfd[1], &r, sizeof(r));
			close(pfd[1]);
			_exit(0);
		}
		close(pfd[1]);
		(void)read(pfd[0], &jailed_rc, sizeof(jailed_rc));
		close(pfd[0]);
		waitpid(p, NULL, 0);
	}

	char detail[384];
	snprintf(detail, sizeof(detail),
		"root_arb_kva_bad_geom(0xffffffff80000000,-1,-1,64,-1)=%d(expect!=0) "
		"restore_rc=%d unpriv_rc=%d(B_NOT_ALLOWED=%d) jailed_rc=%d",
		(int)bad_geom_rc, (int)restore_rc, unpriv_rc, (int)B_NOT_ALLOWED,
		jailed_rc);

	if (bad_geom_rc == B_OK || unpriv_rc == B_OK || jailed_rc == B_OK)
		emit_result(opts, "SEC-18", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-18", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-19 (NVMM-11): 10us vLAPIC Timer Floor & URGENT_DISPLAY vPIT Worker     */
/* -------------------------------------------------------------------------- */

static void
test_sec_19(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-19", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	if (nvmm_machine_create(&mach) != 0
		|| nvmm_vcpu_create(&mach, 0, &vcpu) != 0) {
		emit_result(opts, "SEC-19", SEC_NOT_REPRODUCED,
			"VM/vCPU create failed");
		return;
	}

	/* Sub-check A: inspect live kernel thread priority of nvmm_vpit_worker */
	int32 vpit_prio = -1;
	int32 cookie = 0;
	thread_info tinfo;
	while (get_next_thread_info(B_SYSTEM_TEAM, &cookie, &tinfo) == B_OK) {
		if (strcmp(tinfo.name, "nvmm_vpit_worker") == 0) {
			vpit_prio = tinfo.priority;
			break;
		}
	}

	/* Sub-check B: measure actual 1-shot vLAPIC timer delivery latency for TMICT=1, div=1 */
	(void)nvmm_vlapic_write(&mach, &vcpu, 0x0F0, 0x1FF); /* SVR enable */
	(void)nvmm_vlapic_write(&mach, &vcpu, 0x3E0, 0x0B);  /* TDCR divide by 1 */
	(void)nvmm_vlapic_write(&mach, &vcpu, 0x320, 0x40);  /* LVT timer: one-shot, vec 0x40 */

	const int iters = 30;
	bigtime_t total_us = 0;
	int fired = 0;
	for (int i = 0; i < iters; i++) {
		/* Clear IRR[2] (vectors 0x40..0x5F) by using distinct vectors or resetting;
		 * actually we can use vectors 0x40 + i so each iteration tests a fresh IRR bit! */
		uint32_t vec = 0x40U + (uint32_t)i;
		uint32_t irr_reg = 0x200U + (vec / 32U) * 0x10U;
		uint32_t irr_bit = 1U << (vec % 32U);
		(void)nvmm_vlapic_write(&mach, &vcpu, 0x320, vec);
		bigtime_t t0 = system_time();
		(void)nvmm_vlapic_write(&mach, &vcpu, 0x380, 1); /* TMICT=1 -> 1ns -> clamped to MIN_PERIOD_US */
		uint64_t val = 0;
		while (system_time() - t0 < 50000) {
			if (nvmm_vlapic_read(&mach, &vcpu, irr_reg, &val) == 0
				&& (val & irr_bit) != 0) {
				total_us += (system_time() - t0);
				fired++;
				break;
			}
		}
	}
	/* Stop timer */
	(void)nvmm_vlapic_write(&mach, &vcpu, 0x380, 0);

	(void)nvmm_vcpu_destroy(&mach, &vcpu);
	(void)nvmm_machine_destroy(&mach);

	double avg_us = (fired > 0) ? ((double)total_us / (double)fired) : -1.0;
	bool urgent_vpit = (vpit_prio >= B_URGENT_DISPLAY_PRIORITY);
	bool sub_250us_vlapic = (fired >= 20 && avg_us < 250.0);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"nvmm_vpit_worker_prio=%d(URGENT_DISPLAY=%d,NORMAL=%d) "
		"vlapic_tmict1_fired=%d/%d avg_fire_us=%.1f(expect>=250us)",
		(int)vpit_prio, (int)B_URGENT_DISPLAY_PRIORITY, (int)B_NORMAL_PRIORITY,
		fired, iters, avg_us);

	if (urgent_vpit || sub_250us_vlapic)
		emit_result(opts, "SEC-19", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-19", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-20 (NVMM-12): Unchecked Kernel Allocations in VMX/SVM Machine/vCPU Init*/
/* -------------------------------------------------------------------------- */

static void
test_sec_20(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-20", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	/* Without kernel heap fault-injection hooks, live QEMU cannot deterministically
	 * make calloc() return NULL inside vmx_machine_create/svm_machine_create.
	 * Exercise clean create/destroy up to 32 concurrent VMs and report honestly. */
	struct nvmm_machine machs[32];
	int created = 0;
	for (int i = 0; i < 32; i++) {
		if (nvmm_machine_create(&machs[i]) != 0)
			break;
		created++;
	}
	for (int i = 0; i < created; i++)
		(void)nvmm_machine_destroy(&machs[i]);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"created_destroyed=%d/32 VMs cleanly; cannot deterministically inject "
		"kernel calloc()==NULL into vmx/svm_machine_create without kernel fault-injection hook",
		created);
	emit_result(opts, "SEC-20", SEC_NOT_REPRODUCED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-37 (NVMM-13): IOMMU Decoy HVA, Invalid Flags/Reserved & GPA/MMIO Desync*/
/* -------------------------------------------------------------------------- */

static void
test_sec_37(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-37", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}
	uint32_t iommu = NVMM_IOMMU_NONE;
	if (nvmm_iommu_capability(&iommu) != 0 || iommu == NVMM_IOMMU_NONE) {
		emit_result(opts, "SEC-37", SEC_NOT_REPRODUCED, "IOMMU unavailable");
		return;
	}

	int fd = open("/dev/misc/nvmm", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		emit_result(opts, "SEC-37", SEC_NOT_REPRODUCED, "open failed");
		return;
	}
	struct nvmm_ioc_machine_create mc;
	memset(&mc, 0, sizeof(mc));
	if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc) != 0) {
		close(fd);
		emit_result(opts, "SEC-37", SEC_NOT_REPRODUCED, "MACHINE_CREATE failed");
		return;
	}

	void *bufA = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	void *bufB = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	void *bufC = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);

	struct nvmm_ioc_hva_map hm;
	memset(&hm, 0, sizeof(hm));
	hm.machid = mc.machid;
	hm.size = PAGE_SIZE_4K;
	hm.hva = (uintptr_t)bufA;
	(void)ioctl(fd, NVMM_IOC_HVA_MAP, &hm);
	hm.hva = (uintptr_t)bufB;
	(void)ioctl(fd, NVMM_IOC_HVA_MAP, &hm);
	hm.hva = (uintptr_t)bufC;
	(void)ioctl(fd, NVMM_IOC_HVA_MAP, &hm);

	/* Map GPA 0x100000 -> bufA, GPA 0x104000 -> bufC */
	struct nvmm_ioc_gpa_map gm;
	memset(&gm, 0, sizeof(gm));
	gm.machid = mc.machid;
	gm.hva = (uintptr_t)bufA;
	gm.gpa = 0x100000ULL;
	gm.size = PAGE_SIZE_4K;
	gm.prot = NVMM_PROT_READ | NVMM_PROT_WRITE;
	(void)ioctl(fd, NVMM_IOC_GPA_MAP, &gm);
	gm.hva = (uintptr_t)bufC;
	gm.gpa = 0x104000ULL;
	(void)ioctl(fd, NVMM_IOC_GPA_MAP, &gm);

	/* Sub-check A: Decoy HVA (bufB) used to pin GPA 0x100000 (backed by bufA),
	 * then HVA_UNMAP(bufA) succeeds despite active DMA pin! */
	struct nvmm_ioc_iommu_map im;
	memset(&im, 0, sizeof(im));
	im.machid = mc.machid;
	im.hva = (uintptr_t)bufB; /* DECOY HVA! */
	im.gpa = 0x100000ULL;     /* Backed by bufA! */
	im.size = PAGE_SIZE_4K;
	im.flags = NVMM_PROT_READ | NVMM_PROT_WRITE;
	int decoy_rc = ioctl(fd, NVMM_IOC_IOMMU_MAP, &im);

	int unmap_bufA_rc = -1;
	if (decoy_rc == 0) {
		struct nvmm_ioc_hva_unmap hu;
		memset(&hu, 0, sizeof(hu));
		hu.machid = mc.machid;
		hu.hva = (uintptr_t)bufA;
		hu.size = PAGE_SIZE_4K;
		unmap_bufA_rc = ioctl(fd, NVMM_IOC_HVA_UNMAP, &hu);

		struct nvmm_ioc_iommu_unmap iu;
		memset(&iu, 0, sizeof(iu));
		iu.machid = mc.machid;
		iu.gpa = 0x100000ULL;
		iu.size = PAGE_SIZE_4K;
		(void)ioctl(fd, NVMM_IOC_IOMMU_UNMAP, &iu);
	}

	/* Sub-check B: unknown flags (0x8000) & non-zero reserved on IOMMU_MAP */
	memset(&im, 0, sizeof(im));
	im.machid = mc.machid;
	im.hva = (uintptr_t)bufC;
	im.gpa = 0x104000ULL;
	im.size = PAGE_SIZE_4K;
	im.flags = NVMM_PROT_READ | 0x8000U;
	im.reserved = 0xDEADBEEFU;
	int badflags_rc = ioctl(fd, NVMM_IOC_IOMMU_MAP, &im);
	if (badflags_rc == 0) {
		struct nvmm_ioc_iommu_unmap iu;
		memset(&iu, 0, sizeof(iu));
		iu.machid = mc.machid;
		iu.gpa = 0x104000ULL;
		iu.size = PAGE_SIZE_4K;
		(void)ioctl(fd, NVMM_IOC_IOMMU_UNMAP, &iu);
	}

	/* Sub-check C: GPA_MAP_MMIO then GPA_UNMAP desyncs pt->mmio_maps[] */
	int gpa_unmap_mmio_desync = -1;
	struct nvmm_ioc_pci_attach att;
	memset(&att, 0, sizeof(att));
	att.machid = mc.machid;
	att.bus = opts->disp_bdf.bus;
	att.dev = opts->disp_bdf.dev;
	att.func = opts->disp_bdf.func;
	if (ioctl(fd, NVMM_IOC_PCI_ATTACH, &att) != 0) {
		memset(&att, 0, sizeof(att));
		att.machid = mc.machid;
		att.bus = opts->hda_bdf.bus;
		att.dev = opts->hda_bdf.dev;
		att.func = opts->hda_bdf.func;
		(void)ioctl(fd, NVMM_IOC_PCI_ATTACH, &att);
	}
	if (att.pt_handle != 0) {
		uint64_t bar0_hpa = att.bars[0].hpa;
		if (bar0_hpa != 0 && att.bars[0].size >= PAGE_SIZE_4K) {
			struct nvmm_ioc_gpa_map_mmio mm;
			memset(&mm, 0, sizeof(mm));
			mm.machid = mc.machid;
			mm.pt_handle = att.pt_handle;
			mm.gpa = 0x200000ULL;
			mm.hpa = bar0_hpa;
			mm.size = PAGE_SIZE_4K;
			mm.memtype = NVMM_MMIO_UC;
			if (ioctl(fd, NVMM_IOC_GPA_MAP_MMIO, &mm) == 0) {
				struct nvmm_ioc_gpa_unmap gu;
				memset(&gu, 0, sizeof(gu));
				gu.machid = mc.machid;
				gu.gpa = 0x200000ULL;
				gu.size = PAGE_SIZE_4K;
				gpa_unmap_mmio_desync = ioctl(fd, NVMM_IOC_GPA_UNMAP, &gu);

				struct nvmm_ioc_gpa_unmap_mmio um;
				memset(&um, 0, sizeof(um));
				um.machid = mc.machid;
				um.gpa = 0x200000ULL;
				um.size = PAGE_SIZE_4K;
				(void)ioctl(fd, NVMM_IOC_GPA_UNMAP_MMIO, &um);
			}
		}
		struct nvmm_ioc_pci_detach det;
		det.machid = mc.machid;
		det.pt_handle = att.pt_handle;
		(void)ioctl(fd, NVMM_IOC_PCI_DETACH, &det);
	}

	struct nvmm_ioc_machine_destroy md;
	md.machid = mc.machid;
	(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
	close(fd);
	munmap(bufA, PAGE_SIZE_4K);
	munmap(bufB, PAGE_SIZE_4K);
	munmap(bufC, PAGE_SIZE_4K);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"decoy_hva_iommu_map_rc=%d hva_unmap_pinned_bufA_rc=%d "
		"bad_flags_reserved_rc=%d gpa_unmap_over_mmio_rc=%d",
		decoy_rc, unmap_bufA_rc, badflags_rc, gpa_unmap_mmio_desync);

	if (decoy_rc == 0 || badflags_rc == 0 || gpa_unmap_mmio_desync == 0)
		emit_result(opts, "SEC-37", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-37", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-38 (NVMM-14): KDL FB UC-EPT vs WC-KVA PAT Aliasing & Flip/Release Race */
/* -------------------------------------------------------------------------- */

static void
test_sec_38(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-38", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}
	uint32_t iommu = NVMM_IOMMU_NONE;
	if (nvmm_iommu_capability(&iommu) != 0 || iommu == NVMM_IOMMU_NONE) {
		emit_result(opts, "SEC-38", SEC_NOT_REPRODUCED, "IOMMU unavailable");
		return;
	}

	int fd = open("/dev/misc/nvmm", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		emit_result(opts, "SEC-38", SEC_NOT_REPRODUCED, "open failed");
		return;
	}
	struct nvmm_ioc_machine_create mc;
	memset(&mc, 0, sizeof(mc));
	if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc) != 0) {
		close(fd);
		emit_result(opts, "SEC-38", SEC_NOT_REPRODUCED,
			"MACHINE_CREATE failed");
		return;
	}

	struct nvmm_ioc_pci_attach att;
	memset(&att, 0, sizeof(att));
	att.machid = mc.machid;
	att.bus = opts->disp_bdf.bus;
	att.dev = opts->disp_bdf.dev;
	att.func = opts->disp_bdf.func;
	if (ioctl(fd, NVMM_IOC_PCI_ATTACH, &att) != 0) {
		int e = errno;
		struct nvmm_ioc_machine_destroy md = { mc.machid };
		(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
		close(fd);
		char msg[256];
		snprintf(msg, sizeof(msg),
			"NVMM_IOC_PCI_ATTACH(%02x:%02x.%u) failed errno=%d (%s)",
			opts->disp_bdf.bus, opts->disp_bdf.dev, opts->disp_bdf.func,
			e, strerror(e));
		emit_result(opts, "SEC-38", SEC_NOT_REPRODUCED, msg);
		return;
	}

	/* Find a prefetchable memory BAR >= 4 MiB on this display device */
	int pref_bar = -1;
	for (int i = 0; i < 6; i++) {
		if ((att.bars[i].flags & NVMM_PCI_BAR_IO) == 0
			&& (att.bars[i].flags & NVMM_PCI_BAR_PREFETCH) != 0
			&& att.bars[i].hpa != 0
			&& att.bars[i].size >= (4ULL << 20)) {
			pref_bar = i;
			break;
		}
	}
	if (pref_bar < 0) {
		struct nvmm_ioc_pci_detach det = { mc.machid, att.pt_handle };
		(void)ioctl(fd, NVMM_IOC_PCI_DETACH, &det);
		struct nvmm_ioc_machine_destroy md = { mc.machid };
		(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
		close(fd);
		char msg[256];
		snprintf(msg, sizeof(msg),
			"display %02x:%02x.%u (class=0x%06x) has no >=4MiB prefetchable BAR",
			opts->disp_bdf.bus, opts->disp_bdf.dev, opts->disp_bdf.func,
			att.class_code);
		emit_result(opts, "SEC-38", SEC_NOT_REPRODUCED, msg);
		return;
	}

	/* Enable Memory Space + Bus Master (required by nvmm_pt_pci_kdl_fb) */
	struct nvmm_ioc_pci_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.machid = mc.machid;
	cfg.pt_handle = att.pt_handle;
	cfg.offset = 0x04;
	cfg.size = 2;
	cfg.write = 1;
	cfg.val = 0x0006;
	(void)ioctl(fd, NVMM_IOC_PCI_CONFIG, &cfg);

	/* Map prefetchable BAR into guest EPT explicitly as UC (NVMM_MMIO_UC) */
	struct nvmm_ioc_gpa_map_mmio mm;
	memset(&mm, 0, sizeof(mm));
	mm.machid = mc.machid;
	mm.pt_handle = att.pt_handle;
	mm.gpa = 0x40000000ULL;
	mm.hpa = att.bars[pref_bar].hpa;
	mm.size = 0x200000ULL;
	mm.memtype = NVMM_MMIO_UC;
	int uc_ept_rc = ioctl(fd, NVMM_IOC_GPA_MAP_MMIO, &mm);
	int uc_ept_err = (uc_ept_rc < 0) ? errno : 0;

	/* Simultaneously register KDL FB on the exact same physical BAR pages (WC KVA!) */
	struct nvmm_ioc_pci_kdl_fb kdl;
	memset(&kdl, 0, sizeof(kdl));
	kdl.machid = mc.machid;
	kdl.pt_handle = att.pt_handle;
	kdl.enable = 1;
	kdl.bar_index = (uint32_t)pref_bar;
	kdl.bar_offset = 0;
	kdl.width = 640;
	kdl.height = 480;
	kdl.stride = 640 * 4;
	kdl.depth = 32;
	int kdl_wc_rc = ioctl(fd, NVMM_IOC_PCI_KDL_FB, &kdl);
	int kdl_wc_err = (kdl_wc_rc < 0) ? errno : 0;

	/* Exercise cache-hit path (flip between slot 0 & slot 1) + disable */
	int flip_rc = -1;
	if (kdl_wc_rc == 0) {
		kdl.bar_offset = 0x140000ULL;
		(void)ioctl(fd, NVMM_IOC_PCI_KDL_FB, &kdl);
		kdl.bar_offset = 0;
		flip_rc = ioctl(fd, NVMM_IOC_PCI_KDL_FB, &kdl);
		kdl.enable = 0;
		(void)ioctl(fd, NVMM_IOC_PCI_KDL_FB, &kdl);
	}

	if (uc_ept_rc == 0) {
		struct nvmm_ioc_gpa_unmap_mmio um = { mc.machid, 0x40000000ULL, 0x200000ULL };
		(void)ioctl(fd, NVMM_IOC_GPA_UNMAP_MMIO, &um);
	}
	struct nvmm_ioc_pci_detach det = { mc.machid, att.pt_handle };
	(void)ioctl(fd, NVMM_IOC_PCI_DETACH, &det);
	struct nvmm_ioc_machine_destroy md = { mc.machid };
	(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
	close(fd);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"disp=%02x:%02x.%u class=0x%06x bar%d_hpa=0x%llx uc_ept_rc=%d(errno=%d) "
		"kdl_fb_wc_alias_rc=%d(errno=%d) cache_hit_flip_rc=%d",
		opts->disp_bdf.bus, opts->disp_bdf.dev, opts->disp_bdf.func,
		att.class_code, pref_bar, (unsigned long long)att.bars[pref_bar].hpa,
		uc_ept_rc, uc_ept_err, kdl_wc_rc, kdl_wc_err, flip_rc);

	if (uc_ept_rc == 0 && kdl_wc_rc == 0)
		emit_result(opts, "SEC-38", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-38", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-39 (NVMM-15): Shutdown DMA Quiesce Bypass Races                        */
/* -------------------------------------------------------------------------- */

struct sec39_ctx {
	struct nvmm_machine *mach;
	uint32_t pt_handle;
	volatile bool shutdown_started;
	volatile int bme_writes_after_shutdown;
};

static status_t
sec39_bme_racer(void *arg)
{
	struct sec39_ctx *ctx = (struct sec39_ctx *)arg;
	for (int i = 0; i < 500000; i++) {
		int rc = nvmm_pci_config_write(ctx->mach, ctx->pt_handle, 0x04, 2, 0x0006);
		if (ctx->shutdown_started && rc == 0) {
			int n = ++ctx->bme_writes_after_shutdown;
			if (n == 1 || n == 10 || n == 100) {
				uint32_t cmd = 0;
				(void)nvmm_pci_config_read(ctx->mach, ctx->pt_handle, 0x04, 2, &cmd);
				char line[160];
				snprintf(line, sizeof(line),
					"SEC-39_LIVE_PROOF: pci_config_write(BME=1) succeeded #%d "
					"during _kern_shutdown(false), PCI_command=0x%04x\n",
					n, cmd);
				_kern_debug_output(line);
			}
		}
	}
	return B_OK;
}

static void
test_sec_39(struct run_opts *opts)
{
	if (!opts->include_panic_repro) {
		emit_result(opts, "SEC-39", SEC_NOT_REPRODUCED,
			"shutdown-repro gated (run with --only SEC-39 --include-panic-repro)");
		return;
	}
	if (!nvmm_available()) {
		emit_result(opts, "SEC-39", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	struct nvmm_machine mach;
	struct nvmm_ioc_pci_attach att;
	memset(&att, 0, sizeof(att));
	if (nvmm_machine_create(&mach) != 0) {
		emit_result(opts, "SEC-39", SEC_NOT_REPRODUCED,
			"VM create failed");
		return;
	}
	if (nvmm_pci_attach(&mach, 0, opts->disp_bdf.bus, opts->disp_bdf.dev,
			opts->disp_bdf.func, &att) != 0
		&& nvmm_pci_attach(&mach, 0, opts->hda_bdf.bus, opts->hda_bdf.dev,
			opts->hda_bdf.func, &att) != 0) {
		nvmm_machine_destroy(&mach);
		emit_result(opts, "SEC-39", SEC_NOT_REPRODUCED,
			"VM/PCI attach failed");
		return;
	}

	struct sec39_ctx ctx = { &mach, att.pt_handle, false, 0 };
	thread_id racer = spawn_thread(sec39_bme_racer, "sec39_bme",
		B_URGENT_DISPLAY_PRIORITY, &ctx);
	resume_thread(racer);
	snooze(10000);

	/* Mark shutdown start and invoke real _kern_shutdown(false) (power-off path
	 * does NOT kill user teams before sync() + run_shutdown_hooks(false)) */
	_kern_debug_output("SEC-39: calling _kern_shutdown(false) with live BME racer\n");
	ctx.shutdown_started = true;
	(void)_kern_shutdown(false);
	/* Unreachable if power-off succeeds */
	emit_result(opts, "SEC-39", SEC_NOT_REPRODUCED, "_kern_shutdown returned");
}

/* -------------------------------------------------------------------------- */
/* SEC-40 (NVMM-16): MSI Enable-Before-Validate, FLR Desync, Unpriv IOMMU_INFO*/
/* -------------------------------------------------------------------------- */

struct sec40_reply {
	int open_ok;
	int info_rc;
	int info_errno;
	uint32_t avail;
	uint32_t drhd;
	uint32_t haw;
};

static void
test_sec_40(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-40", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	/* Sub-check A: Unprivileged uid=1000 calls NVMM_IOC_IOMMU_INFO */
	struct sec40_reply rep_unpriv;
	memset(&rep_unpriv, 0, sizeof(rep_unpriv));
	int pfd[2];
	if (pipe(pfd) == 0) {
		pid_t p = fork();
		if (p == 0) {
			close(pfd[0]);
			struct sec40_reply r;
			memset(&r, 0, sizeof(r));
			(void)setuid(1000);
			int fd = open("/dev/misc/nvmm", O_RDONLY | O_CLOEXEC);
			if (fd >= 0) {
				r.open_ok = 1;
				struct nvmm_ioc_iommu_info info;
				memset(&info, 0, sizeof(info));
				r.info_rc = ioctl(fd, NVMM_IOC_IOMMU_INFO, &info);
				r.info_errno = (r.info_rc < 0) ? errno : 0;
				r.avail = info.available;
				r.drhd = info.drhd_count;
				r.haw = info.host_addr_width;
				close(fd);
			}
			(void)write(pfd[1], &r, sizeof(r));
			close(pfd[1]);
			_exit(0);
		}
		close(pfd[1]);
		(void)read(pfd[0], &rep_unpriv, sizeof(rep_unpriv));
		close(pfd[0]);
		waitpid(p, NULL, 0);
	}

	/* Sub-check B & C: MSI enable-before-validate + FLR state desync */
	uint32_t msi_ctl_before = 0, msi_ctl_after_bad = 0;
	uint32_t msi_ctl_after_flr = 0, msi_ctl_after_remap = 0;
	int bad_msi_rc = -2, bad_msi_err = 0;
	int remap_rc = -2;
	int has_flr = 0;
	bool tested_msi = false;

	uint32_t iommu = NVMM_IOMMU_NONE;
	if (nvmm_iommu_capability(&iommu) == 0 && iommu != NVMM_IOMMU_NONE) {
		struct nvmm_machine mach;
		struct nvmm_ioc_pci_attach att;
		memset(&att, 0, sizeof(att));
		if (nvmm_machine_create(&mach) == 0
			&& nvmm_pci_attach(&mach, 0, opts->hda_bdf.bus, opts->hda_bdf.dev,
				opts->hda_bdf.func, &att) == 0) {
			has_flr = (int)att.has_flr;
			uint8_t msi_cap = 0;
			if (att.msi_count > 0
				&& find_pci_cap(&mach, att.pt_handle, 0x05 /* MSI */, &msi_cap)) {
				tested_msi = true;
				(void)nvmm_pci_config_read(&mach, att.pt_handle,
					(uint16_t)(msi_cap + 2), 2, &msi_ctl_before);

				/* vector_index=31 is invalid for 1-vector legacy MSI! */
				bad_msi_rc = nvmm_pci_msi_map(&mach, att.pt_handle, 31, false,
					0xFEE00000ULL, 0x40);
				bad_msi_err = (bad_msi_rc < 0) ? errno : 0;

				(void)nvmm_pci_config_read(&mach, att.pt_handle,
					(uint16_t)(msi_cap + 2), 2, &msi_ctl_after_bad);

				/* Now map valid vector 0, then issue PCI_RESET (FLR), then re-map */
				if (nvmm_pci_msi_map(&mach, att.pt_handle, 0, false,
						0xFEE00000ULL, 0x40) == 0) {
					(void)nvmm_pci_reset(&mach, att.pt_handle);
					(void)nvmm_pci_config_read(&mach, att.pt_handle,
						(uint16_t)(msi_cap + 2), 2, &msi_ctl_after_flr);
					remap_rc = nvmm_pci_msi_map(&mach, att.pt_handle, 0, false,
						0xFEE00000ULL, 0x41);
					(void)nvmm_pci_config_read(&mach, att.pt_handle,
						(uint16_t)(msi_cap + 2), 2, &msi_ctl_after_remap);
				}
				(void)nvmm_pci_msi_unmap(&mach, att.pt_handle);
			}
			(void)nvmm_pci_detach(&mach, att.pt_handle);
			(void)nvmm_machine_destroy(&mach);
		}
	}

	bool unpriv_info_ok = (rep_unpriv.open_ok == 1 && rep_unpriv.info_rc == 0);
	bool msi_left_enabled = (tested_msi && bad_msi_rc < 0
		&& (msi_ctl_before & 1U) == 0 && (msi_ctl_after_bad & 1U) != 0);
	bool flr_desync = (tested_msi && has_flr && (msi_ctl_after_flr & 1U) == 0
		&& remap_rc == 0 && (msi_ctl_after_remap & 1U) == 0);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"unpriv_iommu_info_rc=%d(avail=%u,drhd=%u,haw=%u) "
		"msi_bad_vec31_rc=%d(errno=%d) msi_en(before=%u,after_err=%u) "
		"has_flr=%d msi_en(after_flr=%u,after_remap=%u,remap_rc=%d)",
		rep_unpriv.info_rc, rep_unpriv.avail, rep_unpriv.drhd, rep_unpriv.haw,
		bad_msi_rc, bad_msi_err, (msi_ctl_before & 1U), (msi_ctl_after_bad & 1U),
		has_flr, (msi_ctl_after_flr & 1U), (msi_ctl_after_remap & 1U), remap_rc);

	if (unpriv_info_ok || msi_left_enabled || flr_desync)
		emit_result(opts, "SEC-40", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-40", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-41 (NVMM-17): Uninitialized exit->reason in SVM svm_exit_wcr4 #GP Path */
/* -------------------------------------------------------------------------- */

static void
test_sec_41(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	/* nvmm_x86_svm.c:2540 only enables VMCB_CTRL_INTERCEPT_WCR(4) when AMD SVM
	 * DecodeAssists (CPUID 0x8000000A.EDX[7]) is present. Check CPUID directly
	 * so we never misreport a missing-intercept nested-KVM run as HARDENED. */
	uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
	__asm__ __volatile__("cpuid"
		: "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
		: "a"(0x80000000U));
	bool has_decode_assists = false;
	if (eax >= 0x8000000AU) {
		__asm__ __volatile__("cpuid"
			: "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
			: "a"(0x8000000AU));
		has_decode_assists = ((edx & (1U << 7)) != 0);
	}
	if (!has_decode_assists) {
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED,
			"CPUID 0x8000000A.EDX[7] (AMD SVM DecodeAssists)=0 under nested KVM; "
			"nvmm_x86_svm.c:2540 sets intercept_cr=0 so svm_exit_wcr4() is unreachable "
			"(requires bare-metal AMD SVM with DecodeAssists)");
		return;
	}

	int fd = open("/dev/misc/nvmm", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED, "open failed");
		return;
	}

	struct nvmm_ioc_machine_create mc;
	memset(&mc, 0, sizeof(mc));
	if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc) != 0) {
		close(fd);
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED, "MACHINE_CREATE failed");
		return;
	}

	/* Map 2 pages at GPA 0x0000 (IVT at 0x0000..0x03FF, code at 0x1000) */
	uint8_t *ram = mmap(NULL, 2 * PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	struct nvmm_ioc_hva_map hm;
	memset(&hm, 0, sizeof(hm));
	hm.machid = mc.machid;
	hm.hva = (uintptr_t)ram;
	hm.size = 2 * PAGE_SIZE_4K;
	struct nvmm_ioc_gpa_map gm;
	memset(&gm, 0, sizeof(gm));
	gm.machid = mc.machid;
	gm.hva = (uintptr_t)ram;
	gm.gpa = 0x0000ULL;
	gm.size = 2 * PAGE_SIZE_4K;
	gm.prot = PROT_READ | PROT_WRITE | PROT_EXEC;

	if (ram == MAP_FAILED
		|| ioctl(fd, NVMM_IOC_HVA_MAP, &hm) != 0
		|| ioctl(fd, NVMM_IOC_GPA_MAP, &gm) != 0) {
		close(fd);
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED, "RAM map failed");
		return;
	}

	/* Set real-mode IVT entry 13 (#GP) -> 0000:1020 (hlt) */
	ram[13 * 4 + 0] = 0x20;
	ram[13 * 4 + 1] = 0x10;
	ram[13 * 4 + 2] = 0x00;
	ram[13 * 4 + 3] = 0x00;
	ram[0x1020] = 0xF4; /* hlt inside #GP handler */

	/* Guest code at 0x1000:
	 *   0x1000: hlt (warm-up run to fault GPA 0x1000 into NPT first)
	 *   0x1001: mov eax, 0x80000000 (reserved bit 31)
	 *   0x1007: mov cr4, eax -> VMEXIT_CR4_WRITE -> svm_exit_wcr4() #GP path
	 *   0x100A: hlt */
	static const uint8_t cr4_code[] = {
		0xF4,                               /* 0x1000: hlt (warm-up) */
		0x66, 0xB8, 0x00, 0x00, 0x00, 0x80, /* 0x1001: mov eax, 0x80000000 */
		0x0F, 0x22, 0xE0,                   /* 0x1007: mov cr4, eax */
		0xF4                                /* 0x100A: hlt */
	};
	memcpy(ram + 0x1000, cr4_code, sizeof(cr4_code));

	struct nvmm_ioc_vcpu_create vc;
	memset(&vc, 0, sizeof(vc));
	vc.machid = mc.machid;
	vc.cpuid = 0;
	if (ioctl(fd, NVMM_IOC_VCPU_CREATE, &vc) != 0 || vc.comm == NULL) {
		close(fd);
		munmap(ram, 2 * PAGE_SIZE_4K);
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED, "VCPU_CREATE failed");
		return;
	}

	vc.comm->state_wanted = NVMM_X64_STATE_ALL;
	struct nvmm_ioc_vcpu_getstate gs = { mc.machid, 0 };
	(void)ioctl(fd, NVMM_IOC_VCPU_GETSTATE, &gs);

	vc.comm->state.segs[NVMM_X64_SEG_CS].selector = 0;
	vc.comm->state.segs[NVMM_X64_SEG_CS].base = 0;
	vc.comm->state.segs[NVMM_X64_SEG_CS].limit = 0xFFFF;
	vc.comm->state.segs[NVMM_X64_SEG_SS].selector = 0;
	vc.comm->state.segs[NVMM_X64_SEG_SS].base = 0;
	vc.comm->state.segs[NVMM_X64_SEG_SS].limit = 0xFFFF;
	vc.comm->state.gprs[NVMM_X64_GPR_RSP] = 0x1800;
	vc.comm->state.gprs[NVMM_X64_GPR_RIP] = 0x1000;
	vc.comm->state.gprs[NVMM_X64_GPR_RFLAGS] = 0x002; /* IF=0 */
	vc.comm->state_commit = NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS;
	struct nvmm_ioc_vcpu_setstate ss = { mc.machid, 0 };
	(void)ioctl(fd, NVMM_IOC_VCPU_SETSTATE, &ss);

	/* Warm-up run: executes 0x1000 hlt so GPA 0x1000 is already mapped in NPT
	 * and RIP advances to 0x1001. */
	struct nvmm_ioc_vcpu_run run;
	memset(&run, 0, sizeof(run));
	run.machid = mc.machid;
	run.cpuid = 0;
	(void)ioctl(fd, NVMM_IOC_VCPU_RUN, &run);

	/* Pre-fill user-controlled stale exit.reason BEFORE _IOWR NVMM_IOC_VCPU_RUN! */
	const uint64_t stale_sentinel = NVMM_VCPU_EXIT_SHUTDOWN;
	memset(&run, 0, sizeof(run));
	run.machid = mc.machid;
	run.cpuid = 0;
	run.exit.reason = stale_sentinel;

	int run_rc = ioctl(fd, NVMM_IOC_VCPU_RUN, &run);
	int run_err = (run_rc < 0) ? errno : 0;

	struct nvmm_ioc_vcpu_destroy vd = { mc.machid, 0 };
	(void)ioctl(fd, NVMM_IOC_VCPU_DESTROY, &vd);
	struct nvmm_ioc_machine_destroy md = { mc.machid };
	(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
	close(fd);
	munmap(ram, 2 * PAGE_SIZE_4K);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"prefilled_exit_reason=0x%llx(SHUTDOWN) returned_rc=%d(errno=%d) "
		"returned_exit_reason=0x%llx(HALTED=0x%llx)",
		(unsigned long long)stale_sentinel, run_rc, run_err,
		(unsigned long long)run.exit.reason,
		(unsigned long long)NVMM_VCPU_EXIT_HALTED);

	if (run_rc == 0 && run.exit.reason == stale_sentinel)
		emit_result(opts, "SEC-41", SEC_REPRODUCED, detail);
	else if (run_rc == 0 && run.exit.reason == NVMM_VCPU_EXIT_HALTED)
		emit_result(opts, "SEC-41", SEC_HARDENED, detail);
	else
		emit_result(opts, "SEC-41", SEC_NOT_REPRODUCED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-42 (NVMM-18): Host FPU/x87 FCW/MXCSR/XMM Leak & Clobber Across VCPU_RUN*/
/* -------------------------------------------------------------------------- */

static void
test_sec_42(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-42", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	if (nvmm_machine_create(&mach) != 0) {
		emit_result(opts, "SEC-42", SEC_NOT_REPRODUCED,
			"nvmm_machine_create failed");
		return;
	}
	uint8_t *code = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (code == MAP_FAILED
		|| nvmm_hva_map(&mach, (uintptr_t)code, PAGE_SIZE_4K) != 0
		|| nvmm_gpa_map(&mach, (uintptr_t)code, 0x1000, PAGE_SIZE_4K,
			PROT_READ | PROT_WRITE | PROT_EXEC) != 0
		|| nvmm_vcpu_create(&mach, 0, &vcpu) != 0) {
		nvmm_machine_destroy(&mach);
		emit_result(opts, "SEC-42", SEC_NOT_REPRODUCED, "VM setup failed");
		return;
	}

	/* Guest simply halts twice (1st resolves PLT, 2nd measures FPU/XMM leak) */
	code[0] = 0xF4;
	code[1] = 0xF4;

	(void)nvmm_vcpu_getstate(&mach, &vcpu, NVMM_X64_STATE_ALL);
	vcpu.state->segs[NVMM_X64_SEG_CS].selector = 0;
	vcpu.state->segs[NVMM_X64_SEG_CS].base = 0;
	vcpu.state->segs[NVMM_X64_SEG_CS].limit = 0xFFFF;
	vcpu.state->gprs[NVMM_X64_GPR_RIP] = 0x1000;
	vcpu.state->gprs[NVMM_X64_GPR_RFLAGS] = 0x002;

	/* Distinct guest FPU state: x87 FCW=0x0F7F (RTZ), XMM7=guest secret */
	const uint64_t guest_secret_lo = 0xDEADBEEFCAFEBABEULL;
	const uint64_t guest_secret_hi = 0x1122334455667788ULL;
	vcpu.state->fpu.fx_cw = 0x0F7FU;
	vcpu.state->fpu.fx_mxcsr = 0x1F80U;
	memcpy(&vcpu.state->fpu.fx_xmm[7].xmm_bytes[0], &guest_secret_lo, 8);
	memcpy(&vcpu.state->fpu.fx_xmm[7].xmm_bytes[8], &guest_secret_hi, 8);

	(void)nvmm_vcpu_setstate(&mach, &vcpu,
		NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS | NVMM_X64_STATE_FPU);

	/* Warm-up run resolves PLT for nvmm_vcpu_run() and faults GPA 0x1000 */
	(void)nvmm_vcpu_run(&mach, &vcpu);

	/* Save original host FCW/MXCSR, then measure what a baseline non-NVMM
	 * syscall preserves (on AVX-512 CPUs, Haiku's _xrstor_initial syscall
	 * exit resets FCW/MXCSR on every syscall independently of NVMM). */
	uint16_t orig_fcw = 0, host_fcw = 0x0B7FU /* round-up */, base_fcw = 0, after_fcw = 0;
	uint32_t orig_mxcsr = 0, host_mxcsr = 0x3F80U /* round-down */, base_mxcsr = 0, after_mxcsr = 0;
	uint64_t host_xmm7[2] = { 0xAAAABBBBCCCCDDDDULL, 0x5555666677778888ULL };
	uint64_t after_xmm7[2] = { 0, 0 };

	__asm__ __volatile__("fnstcw %0" : "=m"(orig_fcw));
	__asm__ __volatile__("stmxcsr %0" : "=m"(orig_mxcsr));
	__asm__ __volatile__("fldcw %0" : : "m"(host_fcw));
	__asm__ __volatile__("ldmxcsr %0" : : "m"(host_mxcsr));
	(void)ioctl(-1, 0, NULL);
	__asm__ __volatile__("fnstcw %0" : "=m"(base_fcw));
	__asm__ __volatile__("stmxcsr %0" : "=m"(base_mxcsr));

	__asm__ __volatile__("fldcw %0" : : "m"(host_fcw));
	__asm__ __volatile__("ldmxcsr %0" : : "m"(host_mxcsr));
	__asm__ __volatile__("movdqu %0, %%xmm7" : : "m"(host_xmm7) : "xmm7");

	int run_rc = nvmm_vcpu_run(&mach, &vcpu);

	__asm__ __volatile__("movdqu %%xmm7, %0" : "=m"(after_xmm7));
	__asm__ __volatile__("fnstcw %0" : "=m"(after_fcw));
	__asm__ __volatile__("stmxcsr %0" : "=m"(after_mxcsr));

	/* Restore original host FPU control state */
	__asm__ __volatile__("fldcw %0" : : "m"(orig_fcw));
	__asm__ __volatile__("ldmxcsr %0" : : "m"(orig_mxcsr));

	(void)nvmm_vcpu_destroy(&mach, &vcpu);
	(void)nvmm_gpa_unmap(&mach, (uintptr_t)code, 0x1000, PAGE_SIZE_4K);
	(void)nvmm_hva_unmap(&mach, (uintptr_t)code, PAGE_SIZE_4K);
	(void)nvmm_machine_destroy(&mach);
	munmap(code, PAGE_SIZE_4K);

	uint16_t expect_fcw = base_fcw;
	uint32_t expect_mxcsr = (base_mxcsr & ~0x3FU);
	bool fcw_clobbered = (after_fcw != expect_fcw);
	bool mxcsr_clobbered = ((after_mxcsr & ~0x3FU) != expect_mxcsr);
	bool xmm_leaked = (after_xmm7[0] == guest_secret_lo
		&& after_xmm7[1] == guest_secret_hi);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"vcpu_run_rc=%d fcw(set=0x%04x,base=0x%04x,after=0x%04x,guest=0x0f7f) "
		"mxcsr(set=0x%04x,base=0x%04x,after=0x%04x) xmm7_guest_secret_leaked=%d(0x%016llx)",
		run_rc, host_fcw, base_fcw, after_fcw, host_mxcsr, base_mxcsr, after_mxcsr,
		(int)xmm_leaked, (unsigned long long)after_xmm7[0]);

	if (run_rc == 0 && (fcw_clobbered || mxcsr_clobbered || xmm_leaked))
		emit_result(opts, "SEC-42", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-42", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-57 (NVMM-19): vLAPIC RO Write, vPIC Port Truncation, 16-bit vPIC I/O   */
/* -------------------------------------------------------------------------- */

static void
test_sec_57(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-57", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	if (nvmm_machine_create(&mach) != 0) {
		emit_result(opts, "SEC-57", SEC_NOT_REPRODUCED,
			"nvmm_machine_create failed");
		return;
	}
	uint8_t *code = mmap(NULL, PAGE_SIZE_4K, PROT_READ | PROT_WRITE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	if (code == MAP_FAILED
		|| nvmm_hva_map(&mach, (uintptr_t)code, PAGE_SIZE_4K) != 0
		|| nvmm_gpa_map(&mach, (uintptr_t)code, 0x1000, PAGE_SIZE_4K,
			PROT_READ | PROT_WRITE | PROT_EXEC) != 0
		|| nvmm_vcpu_create(&mach, 0, &vcpu) != 0) {
		nvmm_machine_destroy(&mach);
		emit_result(opts, "SEC-57", SEC_NOT_REPRODUCED, "VM setup failed");
		return;
	}

	/* Sub-check A: vLAPIC RO register overwrite (VLAPIC_VERSION=0x30, ISR=0x100) */
	uint64_t ver_before = 0, ver_after = 0, isr_after = 0;
	(void)nvmm_vlapic_read(&mach, &vcpu, 0x030, &ver_before);
	(void)nvmm_vlapic_write(&mach, &vcpu, 0x030, 0xDEADBEEFULL);
	(void)nvmm_vlapic_read(&mach, &vcpu, 0x030, &ver_after);
	(void)nvmm_vlapic_write(&mach, &vcpu, 0x100, 0xCAFEBABEULL);
	(void)nvmm_vlapic_read(&mach, &vcpu, 0x100, &isr_after);
	bool vlapic_ro_overwritten = (ver_after == 0xDEADBEEFULL
		|| isr_after == 0xCAFEBABEULL);

	/* Sub-check B: vPIC uint32_t port truncation (0x10020 -> 0x20) */
	uint8_t pic_val = 0;
	int pic_trunc_rc = nvmm_vpic_read(&mach, 0x10020U, &pic_val);
	int pic_trunc_err = (pic_trunc_rc < 0) ? errno : 0;

	/* Sub-check C: 16-bit guest `in ax, dx` on port 0x20 silently truncated to 8-bit */
	static const uint8_t io16_code[] = {
		0xBA, 0x20, 0x00, /* mov dx, 0x0020 */
		0xED,             /* in ax, dx (16-bit operand_size=2!) */
		0xF4              /* hlt */
	};
	memcpy(code, io16_code, sizeof(io16_code));
	(void)nvmm_vcpu_getstate(&mach, &vcpu, NVMM_X64_STATE_ALL);
	vcpu.state->segs[NVMM_X64_SEG_CS].selector = 0;
	vcpu.state->segs[NVMM_X64_SEG_CS].base = 0;
	vcpu.state->segs[NVMM_X64_SEG_CS].limit = 0xFFFF;
	vcpu.state->gprs[NVMM_X64_GPR_RIP] = 0x1000;
	vcpu.state->gprs[NVMM_X64_GPR_RFLAGS] = 0x002;
	(void)nvmm_vcpu_setstate(&mach, &vcpu,
		NVMM_X64_STATE_SEGS | NVMM_X64_STATE_GPRS);
	int io16_run_rc = nvmm_vcpu_run(&mach, &vcpu);
	uint64_t io16_reason = (io16_run_rc == 0) ? vcpu.exit->reason : 0xFFFFULL;
	bool io16_swallowed = (io16_run_rc == 0
		&& io16_reason == NVMM_VCPU_EXIT_HALTED);

	(void)nvmm_vcpu_destroy(&mach, &vcpu);
	(void)nvmm_gpa_unmap(&mach, (uintptr_t)code, 0x1000, PAGE_SIZE_4K);
	(void)nvmm_hva_unmap(&mach, (uintptr_t)code, PAGE_SIZE_4K);
	(void)nvmm_machine_destroy(&mach);
	munmap(code, PAGE_SIZE_4K);

	char detail[384];
	snprintf(detail, sizeof(detail),
		"vlapic_ver(before=0x%llx,after=0x%llx) vlapic_isr_after=0x%llx "
		"vpic_port_0x10020_rc=%d(errno=%d) io16_in_0x20_exit_reason=0x%llx(swallowed=%d)",
		(unsigned long long)ver_before, (unsigned long long)ver_after,
		(unsigned long long)isr_after, pic_trunc_rc, pic_trunc_err,
		(unsigned long long)io16_reason, (int)io16_swallowed);

	if (vlapic_ro_overwritten || pic_trunc_rc == 0 || io16_swallowed)
		emit_result(opts, "SEC-57", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-57", SEC_HARDENED, detail);
}

/* -------------------------------------------------------------------------- */
/* SEC-61 (NVMM-20): Attack-Surface Minimization Checks                       */
/* -------------------------------------------------------------------------- */

struct sec61_reply {
	int unpriv_rdwr_open;
	int unpriv_rdwr_errno;
	int unpriv_mach_create;
	int unpriv_lapic_ctrl;
	int ctl_active;
};

static void
test_sec_61(struct run_opts *opts)
{
	if (!nvmm_available()) {
		emit_result(opts, "SEC-61", SEC_NOT_REPRODUCED,
			"/dev/misc/nvmm unavailable");
		return;
	}

	struct sec61_reply rep;
	memset(&rep, 0, sizeof(rep));
	int pfd[2];
	if (pipe(pfd) == 0) {
		pid_t p = fork();
		if (p == 0) {
			close(pfd[0]);
			struct sec61_reply r;
			memset(&r, 0, sizeof(r));
			(void)setuid(1000);
			int fd = open("/dev/misc/nvmm", O_RDWR | O_CLOEXEC);
			if (fd >= 0) {
				r.unpriv_rdwr_open = 1;
				struct nvmm_ioc_machine_create mc;
				memset(&mc, 0, sizeof(mc));
				if (ioctl(fd, NVMM_IOC_MACHINE_CREATE, &mc) == 0) {
					r.unpriv_mach_create = 1;
					struct nvmm_ioc_vcpu_create vc;
					memset(&vc, 0, sizeof(vc));
					vc.machid = mc.machid;
					vc.cpuid = 0;
					if (ioctl(fd, NVMM_IOC_VCPU_CREATE, &vc) == 0) {
						struct nvmm_ioc_lapic_ctrl lc;
						memset(&lc, 0, sizeof(lc));
						lc.machid = mc.machid;
						lc.cpuid = 0;
						lc.reg = 0x030;
						lc.write = false;
						if (ioctl(fd, NVMM_IOC_LAPIC_CTRL, &lc) == 0)
							r.unpriv_lapic_ctrl = 1;
					}
					struct nvmm_ioc_machine_destroy md = { mc.machid };
					(void)ioctl(fd, NVMM_IOC_MACHINE_DESTROY, &md);
				}
				close(fd);
			} else {
				r.unpriv_rdwr_errno = errno;
			}
			int fd_ctl = open("/dev/misc/nvmm", O_WRONLY | O_CLOEXEC);
			if (fd_ctl >= 0) {
				r.ctl_active = 1;
				close(fd_ctl);
			}
			(void)write(pfd[1], &r, sizeof(r));
			close(pfd[1]);
			_exit(0);
		}
		close(pfd[1]);
		(void)read(pfd[0], &rep, sizeof(rep));
		close(pfd[0]);
		waitpid(p, NULL, 0);
	}

	char detail[384];
	snprintf(detail, sizeof(detail),
		"unpriv_open_rdwr=%d(errno=%d) unpriv_mach_create=%d "
		"unpriv_lapic_ctrl=%d unpriv_wronly_ctl_surface=%d",
		rep.unpriv_rdwr_open, rep.unpriv_rdwr_errno,
		rep.unpriv_mach_create, rep.unpriv_lapic_ctrl, rep.ctl_active);

	if (rep.unpriv_rdwr_open || rep.unpriv_mach_create
		|| rep.unpriv_lapic_ctrl || rep.ctl_active)
		emit_result(opts, "SEC-61", SEC_REPRODUCED, detail);
	else
		emit_result(opts, "SEC-61", SEC_HARDENED, detail);
}

int
main(int argc, char **argv)
{
	struct run_opts opts;
	memset(&opts, 0, sizeof(opts));
	opts.mode = "A1";
	opts.hda_bdf = (struct pci_bdf){ 0, 7, 0 };
	opts.msix_bdf = (struct pci_bdf){ 0, 8, 0 };
	opts.disp_bdf = (struct pci_bdf){ 0, 9, 0 };

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
			opts.only = argv[++i];
		} else if (strcmp(argv[i], "--strict") == 0) {
			opts.strict = true;
		} else if (strcmp(argv[i], "--audit") == 0) {
			opts.strict = false;
		} else if (strcmp(argv[i], "--include-panic-repro") == 0) {
			opts.include_panic_repro = true;
		} else if (strcmp(argv[i], "--sec18-preauth-probe") == 0) {
			opts.sec18_preauth_probe = true;
		} else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			opts.mode = argv[++i];
		} else if (strcmp(argv[i], "--hda-bdf") == 0 && i + 1 < argc) {
			if (!parse_bdf(argv[++i], &opts.hda_bdf))
				return 2;
		} else if (strcmp(argv[i], "--msix-bdf") == 0 && i + 1 < argc) {
			if (!parse_bdf(argv[++i], &opts.msix_bdf))
				return 2;
		} else if (strcmp(argv[i], "--disp-bdf") == 0 && i + 1 < argc) {
			if (!parse_bdf(argv[++i], &opts.disp_bdf))
				return 2;
		} else {
			fprintf(stderr, "usage: %s [--only SEC-XX] [--strict|--audit] "
				"[--include-panic-repro] [--mode A1|A2|A3|C] "
				"[--hda-bdf B:D.F] [--msix-bdf B:D.F] [--disp-bdf B:D.F]\n",
				argv[0]);
			return 2;
		}
	}

	/* Initialize libnvmm if /dev/misc/nvmm is present */
	if (nvmm_available())
		(void)nvmm_init();

	if (should_run(&opts, "SEC-01"))
		test_sec_01(&opts);
	if (should_run(&opts, "SEC-02"))
		test_sec_02(&opts);
	if (should_run(&opts, "SEC-03"))
		test_sec_03(&opts);
	if (should_run(&opts, "SEC-12"))
		test_sec_12(&opts);
	if (should_run(&opts, "SEC-13"))
		test_sec_13(&opts);
	if (should_run(&opts, "SEC-16"))
		test_sec_16(&opts);
	if (should_run(&opts, "SEC-17"))
		test_sec_17(&opts);
	if (should_run(&opts, "SEC-18"))
		test_sec_18(&opts);
	if (should_run(&opts, "SEC-19"))
		test_sec_19(&opts);
	if (should_run(&opts, "SEC-20"))
		test_sec_20(&opts);
	if (should_run(&opts, "SEC-37"))
		test_sec_37(&opts);
	if (should_run(&opts, "SEC-38"))
		test_sec_38(&opts);
	if (should_run(&opts, "SEC-39"))
		test_sec_39(&opts);
	if (should_run(&opts, "SEC-40"))
		test_sec_40(&opts);
	if (should_run(&opts, "SEC-41"))
		test_sec_41(&opts);
	if (should_run(&opts, "SEC-42"))
		test_sec_42(&opts);
	if (should_run(&opts, "SEC-57"))
		test_sec_57(&opts);
	if (should_run(&opts, "SEC-61"))
		test_sec_61(&opts);

	if (opts.strict && opts.reproduced_count > 0)
		return 1;
	return 0;
}
