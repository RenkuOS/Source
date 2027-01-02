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

#include "hda_suspend_state.h"


static int sFailures = 0;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
			sFailures++; \
		} \
	} while (0)

struct HdaMock {
	bool		has_hw;
	bool		suspending;
	bool		suspended;
	int			reset_rc;
	int			corb_rc;
	int			trace_len;
	char		trace[32];
};

static void
hda_rec(HdaMock* m, char ch)
{
	if (m->trace_len < (int)sizeof(m->trace) - 1) {
		m->trace[m->trace_len++] = ch;
		m->trace[m->trace_len] = '\0';
	}
}

static bool hda_has_hw(void* ctx) { return static_cast<HdaMock*>(ctx)->has_hw; }

static bool
hda_begin_suspend(void* ctx)
{
	HdaMock* m = static_cast<HdaMock*>(ctx);
	if (!m->has_hw || m->suspending || m->suspended)
		return false;
	m->suspending = true;
	hda_rec(m, 'B');
	return true;
}

static void hda_stop_streams(void* ctx) { hda_rec(static_cast<HdaMock*>(ctx), 'S'); }
static void hda_quiesce(void* ctx) { hda_rec(static_cast<HdaMock*>(ctx), 'Q'); }

static void
hda_commit_suspend(void* ctx)
{
	HdaMock* m = static_cast<HdaMock*>(ctx);
	CHECK(m->suspending, "hda commit_suspend without suspending");
	m->suspending = false;
	m->suspended = true;
	hda_rec(m, 'C');
}

static bool
hda_begin_resume(void* ctx)
{
	HdaMock* m = static_cast<HdaMock*>(ctx);
	if (!m->suspended)
		return false;
	hda_rec(m, 'r');
	return true;
}

static int
hda_restore_pci_and_reset(void* ctx)
{
	HdaMock* m = static_cast<HdaMock*>(ctx);
	hda_rec(m, 'R');
	return m->reset_rc;
}

static int
hda_program_corb_rirb(void* ctx)
{
	HdaMock* m = static_cast<HdaMock*>(ctx);
	hda_rec(m, 'P');
	return m->corb_rc;
}

static void hda_restore_codecs(void* ctx) { hda_rec(static_cast<HdaMock*>(ctx), 'D'); }
static void hda_restart_streams(void* ctx) { hda_rec(static_cast<HdaMock*>(ctx), 'T'); }

static void
hda_finish_resume(void* ctx)
{
	HdaMock* m = static_cast<HdaMock*>(ctx);
	CHECK(m->suspended, "hda finish_resume without suspended");
	m->suspended = false;
	hda_rec(m, 'E');
}

static HdaSuspendOps
make_hda_ops(HdaMock* m)
{
	HdaSuspendOps ops;
	ops.cookie = m;
	ops.has_hw = hda_has_hw;
	ops.begin_suspend = hda_begin_suspend;
	ops.stop_streams_and_codecs = hda_stop_streams;
	ops.quiesce_controller = hda_quiesce;
	ops.commit_suspend = hda_commit_suspend;
	ops.begin_resume = hda_begin_resume;
	ops.restore_pci_and_reset = hda_restore_pci_and_reset;
	ops.program_corb_rirb = hda_program_corb_rirb;
	ops.restore_codecs = hda_restore_codecs;
	ops.restart_streams = hda_restart_streams;
	ops.finish_resume = hda_finish_resume;
	return ops;
}

static void
test_hda_cases()
{
	HdaMock m;
	HdaSuspendOps ops = make_hda_ops(&m);

	// 1. Unopened controller -> no-op
	memset(&m, 0, sizeof(m));
	CHECK(hda_suspend_sequence(&ops) == B_OK, "hda unopened suspend");
	CHECK(hda_resume_sequence(&ops) == B_OK, "hda unopened resume");
	CHECK(strcmp(m.trace, "") == 0, "hda unopened no callbacks");

	// 2. Normal suspend + resume cycle
	memset(&m, 0, sizeof(m));
	m.has_hw = true;
	CHECK(hda_suspend_sequence(&ops) == B_OK, "hda normal suspend");
	CHECK(!m.suspending && m.suspended, "hda suspended set");
	CHECK(strcmp(m.trace, "BSQC") == 0, "hda suspend order BSQC");
	CHECK(hda_resume_sequence(&ops) == B_OK, "hda normal resume");
	CHECK(!m.suspended, "hda suspended cleared");
	CHECK(strcmp(m.trace, "BSQCrRPDTE") == 0, "hda full cycle BSQCrRPDTE");

	// 3. Reset failure skips CORB/RIRB, codecs, streams, keeps suspended
	memset(&m, 0, sizeof(m));
	m.has_hw = true;
	m.reset_rc = -1;
	CHECK(hda_suspend_sequence(&ops) == B_OK, "hda suspend before reset fail");
	CHECK(hda_resume_sequence(&ops) == B_IO_ERROR, "hda reset fail rc");
	CHECK(m.suspended, "hda reset fail keeps suspended");
	CHECK(strcmp(m.trace, "BSQCrR") == 0, "hda reset fail skips P/D/T/E");

	// 4. CORB/RIRB failure skips codecs and streams, keeps suspended
	memset(&m, 0, sizeof(m));
	m.has_hw = true;
	m.corb_rc = -1;
	CHECK(hda_suspend_sequence(&ops) == B_OK, "hda suspend before corb fail");
	CHECK(hda_resume_sequence(&ops) == B_IO_ERROR, "hda corb fail rc");
	CHECK(m.suspended, "hda corb fail keeps suspended");
	CHECK(strcmp(m.trace, "BSQCrRP") == 0, "hda corb fail skips D/T/E");

	// 4b. NULL ops safety
	CHECK(hda_suspend_sequence(NULL) == B_OK, "hda null ops suspend");
	CHECK(hda_resume_sequence(NULL) == B_OK, "hda null ops resume");

	// 5. Double suspend & resume-when-not-suspended are no-ops
	memset(&m, 0, sizeof(m));
	m.has_hw = true;
	CHECK(hda_resume_sequence(&ops) == B_OK, "hda noop resume");
	CHECK(strcmp(m.trace, "") == 0, "hda noop resume trace");
	CHECK(hda_suspend_sequence(&ops) == B_OK, "hda first suspend");
	CHECK(hda_suspend_sequence(&ops) == B_OK, "hda double suspend");
	CHECK(strcmp(m.trace, "BSQC") == 0, "hda double suspend trace");
}


int
main()
{
	test_hda_cases();

	if (sFailures != 0) {
		fprintf(stderr, "hda_suspend_test: FAIL (%d failure(s))\n",
			sFailures);
		return 1;
	}
	printf("hda_suspend_test: PASS (5/5 cases)\n");
	return 0;
}
