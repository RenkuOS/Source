/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __HAIKU__
#include <SupportDefs.h>
#else
typedef int32_t status_t;
#define B_OK 0
#define B_IO_ERROR (-2147483647)
#endif

#include "usb_suspend_state.h"


static int sFailures = 0;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
			sFailures++; \
		} \
	} while (0)


struct UsbMock {
	bool		present;
	bool		suspending;
	bool		suspended;
	int			halt_rc;
	int			reset_rc;
	int			trace_len;
	char		trace[32];
};

static void
usb_rec(UsbMock* m, char ch)
{
	if (m->trace_len < (int)sizeof(m->trace) - 1) {
		m->trace[m->trace_len++] = ch;
		m->trace[m->trace_len] = '\0';
	}
}

static bool usb_has_ctrlr(void* ctx) { return static_cast<UsbMock*>(ctx)->present; }

static bool
usb_begin_suspend(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	if (!m->present || m->suspending || m->suspended)
		return false;
	m->suspending = true;
	usb_rec(m, 'B');
	return true;
}

static int
usb_halt(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	usb_rec(m, 'H');
	return m->halt_rc;
}

static void
usb_disable_irqs(void* ctx)
{
	usb_rec(static_cast<UsbMock*>(ctx), 'I');
}

static void
usb_abort_suspend(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	CHECK(m->suspending, "usb abort_suspend without suspending");
	m->suspending = false;
	usb_rec(m, 'A');
}

static void
usb_commit_suspend(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	CHECK(m->suspending, "usb commit_suspend without suspending");
	m->suspending = false;
	m->suspended = true;
	usb_rec(m, 'C');
}

static bool
usb_begin_resume(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	if (!m->suspended)
		return false;
	usb_rec(m, 'r');
	return true;
}

static int
usb_reset_and_reprogram(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	usb_rec(m, 'R');
	return m->reset_rc;
}

static void
usb_notify_ports(void* ctx)
{
	usb_rec(static_cast<UsbMock*>(ctx), 'N');
}

static void
usb_finish_resume(void* ctx)
{
	UsbMock* m = static_cast<UsbMock*>(ctx);
	CHECK(m->suspended, "usb finish_resume without suspended");
	m->suspended = false;
	usb_rec(m, 'E');
}

static UsbHcSuspendOps
make_usb_ops(UsbMock* m)
{
	UsbHcSuspendOps ops;
	ops.cookie = m;
	ops.has_controller = usb_has_ctrlr;
	ops.begin_suspend = usb_begin_suspend;
	ops.halt_controller = usb_halt;
	ops.mask_interrupts = usb_disable_irqs;
	ops.abort_suspend = usb_abort_suspend;
	ops.commit_suspend = usb_commit_suspend;
	ops.begin_resume = usb_begin_resume;
	ops.reset_and_reprogram = usb_reset_and_reprogram;
	ops.notify_ports = usb_notify_ports;
	ops.finish_resume = usb_finish_resume;
	return ops;
}

static void
test_usb_cases()
{
	UsbMock m;
	UsbHcSuspendOps ops = make_usb_ops(&m);

	// 1. Controller absent -> no-op
	memset(&m, 0, sizeof(m));
	CHECK(usb_hc_suspend_sequence(&ops) == B_OK, "usb absent suspend");
	CHECK(usb_hc_resume_sequence(&ops) == B_OK, "usb absent resume");
	CHECK(strcmp(m.trace, "") == 0, "usb absent no callbacks");

	// 2. Normal suspend + resume cycle
	memset(&m, 0, sizeof(m));
	m.present = true;
	CHECK(usb_hc_suspend_sequence(&ops) == B_OK, "usb normal suspend");
	CHECK(!m.suspending && m.suspended, "usb suspended set");
	CHECK(strcmp(m.trace, "BHIC") == 0, "usb suspend order BHIC");
	CHECK(usb_hc_resume_sequence(&ops) == B_OK, "usb normal resume");
	CHECK(!m.suspended, "usb suspended cleared");
	CHECK(strcmp(m.trace, "BHICrRNE") == 0, "usb full cycle BHICrRNE");

	// 3. Halt failure aborts suspend cleanly
	memset(&m, 0, sizeof(m));
	m.present = true;
	m.halt_rc = -1;
	CHECK(usb_hc_suspend_sequence(&ops) == B_IO_ERROR, "usb halt fail rc");
	CHECK(!m.suspending && !m.suspended, "usb halt fail clears state");
	CHECK(strcmp(m.trace, "BHA") == 0, "usb halt fail skips IRQ disable");

	// 4. Resume reset failure keeps suspended set so retry is possible
	memset(&m, 0, sizeof(m));
	m.present = true;
	m.reset_rc = -1;
	CHECK(usb_hc_suspend_sequence(&ops) == B_OK, "usb suspend before fail");
	CHECK(usb_hc_resume_sequence(&ops) == B_IO_ERROR, "usb resume fail rc");
	CHECK(m.suspended, "usb resume fail keeps suspended");
	CHECK(strcmp(m.trace, "BHICrR") == 0, "usb resume fail skips N and E");

	// 4b. NULL ops safety
	CHECK(usb_hc_suspend_sequence(NULL) == B_OK, "usb null ops suspend");
	CHECK(usb_hc_resume_sequence(NULL) == B_OK, "usb null ops resume");

	// 5. Double suspend & resume-when-not-suspended are no-ops
	memset(&m, 0, sizeof(m));
	m.present = true;
	CHECK(usb_hc_resume_sequence(&ops) == B_OK, "usb noop resume");
	CHECK(strcmp(m.trace, "") == 0, "usb noop resume trace");
	CHECK(usb_hc_suspend_sequence(&ops) == B_OK, "usb first suspend");
	CHECK(usb_hc_suspend_sequence(&ops) == B_OK, "usb double suspend");
	CHECK(strcmp(m.trace, "BHIC") == 0, "usb double suspend trace");

	// 6. Resume when controller disappeared while suspended clears flag
	m.present = false;
	CHECK(usb_hc_resume_sequence(&ops) == B_OK, "usb vanish resume");
	CHECK(!m.suspended, "usb vanish clears suspended");
	CHECK(strcmp(m.trace, "BHICrE") == 0, "usb vanish skips HW calls");
}



int
main()
{
	test_usb_cases();

	if (sFailures != 0) {
		fprintf(stderr, "usb_suspend_test: FAIL (%d failure(s))\n",
			sFailures);
		return 1;
	}
	printf("usb_suspend_test: PASS (6/6 cases)\n");
	return 0;
}
