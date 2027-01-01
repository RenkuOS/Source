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

#include "nvme_suspend_state.h"


static int sFailures = 0;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
			sFailures++; \
		} \
	} while (0)


struct MockState {
	bool		has_controller;
	bool		suspending;
	bool		suspended;
	status_t	flush_status;
	int			ctrlr_suspend_status;
	int			ctrlr_resume_status;
	int			trace_len;
	char		trace[32];
};

static void
record(MockState* s, char ch)
{
	if (s->trace_len < (int)sizeof(s->trace) - 1) {
		s->trace[s->trace_len++] = ch;
		s->trace[s->trace_len] = '\0';
	}
}

static bool
mock_has_controller(void* ctx)
{
	return static_cast<MockState*>(ctx)->has_controller;
}

static bool
mock_begin_suspend(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	if (!s->has_controller || s->suspending || s->suspended)
		return false;
	s->suspending = true;
	record(s, 'B');
	return true;
}

static void
mock_abort_suspend(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	CHECK(s->suspending, "abort_suspend called without suspending");
	s->suspending = false;
	record(s, 'A');
}

static void
mock_commit_suspend(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	CHECK(s->suspending, "commit_suspend called without suspending");
	s->suspending = false;
	s->suspended = true;
	record(s, 'C');
}

static bool
mock_begin_resume(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	if (!s->suspended)
		return false;
	record(s, 'r');
	return true;
}

static void
mock_finish_resume(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	CHECK(s->suspended, "finish_resume called without suspended");
	s->suspended = false;
	record(s, 'E');
}

static status_t
mock_flush_cache(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	CHECK(s->suspending, "flush_cache called without suspending");
	record(s, 'F');
	return s->flush_status;
}

static int
mock_ctrlr_suspend(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	CHECK(s->suspending, "ctrlr_suspend called without suspending");
	record(s, 'S');
	return s->ctrlr_suspend_status;
}

static int
mock_ctrlr_resume(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	CHECK(s->suspending || s->suspended, "ctrlr_resume called outside transition");
	record(s, 'R');
	return s->ctrlr_resume_status;
}

static void
mock_poll_qpairs(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	record(s, 'P');
}

static void
mock_restore_features(void* ctx)
{
	MockState* s = static_cast<MockState*>(ctx);
	record(s, 'T');
}

static NvmeSuspendOps
make_ops(MockState* s)
{
	NvmeSuspendOps ops;
	ops.cookie = s;
	ops.has_controller = mock_has_controller;
	ops.begin_suspend = mock_begin_suspend;
	ops.abort_suspend = mock_abort_suspend;
	ops.commit_suspend = mock_commit_suspend;
	ops.begin_resume = mock_begin_resume;
	ops.finish_resume = mock_finish_resume;
	ops.flush_cache = mock_flush_cache;
	ops.ctrlr_suspend = mock_ctrlr_suspend;
	ops.ctrlr_resume = mock_ctrlr_resume;
	ops.poll_qpairs = mock_poll_qpairs;
	ops.restore_features = mock_restore_features;
	return ops;
}

static void
init_mock(MockState* s)
{
	memset(s, 0, sizeof(*s));
	s->has_controller = true;
	s->flush_status = B_OK;
	s->ctrlr_suspend_status = 0;
	s->ctrlr_resume_status = 0;
}

static void
test_uninitialized_controller()
{
	MockState s;
	init_mock(&s);
	s.has_controller = false;
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"suspend without controller should return B_OK");
	CHECK(!s.suspending && !s.suspended, "state must stay clear");
	CHECK(strcmp(s.trace, "") == 0, "no callbacks should run on suspend");

	CHECK(nvme_resume_controller_sequence(&ops) == B_OK,
		"resume without controller should return B_OK");
	CHECK(!s.suspended, "suspended must stay false on resume");
	CHECK(strcmp(s.trace, "") == 0, "no callbacks should run on resume");
}

static void
test_normal_suspend_and_resume()
{
	MockState s;
	init_mock(&s);
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"normal suspend should return B_OK");
	CHECK(!s.suspending && s.suspended, "must transition to suspended");
	CHECK(strcmp(s.trace, "BFSC") == 0, "suspend order must be B->F->S->C");

	CHECK(nvme_resume_controller_sequence(&ops) == B_OK,
		"normal resume should return B_OK");
	CHECK(!s.suspending && !s.suspended, "must clear suspended after resume");
	CHECK(strcmp(s.trace, "BFSCrRPTE") == 0,
		"full cycle order must be B->F->S->C->r->R->P->T->E");
}

static void
test_flush_failure_aborts_suspend()
{
	MockState s;
	init_mock(&s);
	s.flush_status = B_IO_ERROR;
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_IO_ERROR,
		"flush failure must propagate error");
	CHECK(!s.suspending && !s.suspended, "state must clear on flush failure");
	CHECK(strcmp(s.trace, "BFA") == 0,
		"flush failure must abort without calling ctrlr_suspend");
}

static void
test_shutdown_failure_rolls_back()
{
	MockState s;
	init_mock(&s);
	s.ctrlr_suspend_status = -1;
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_IO_ERROR,
		"ctrlr_suspend failure must return B_IO_ERROR");
	CHECK(!s.suspending && !s.suspended, "state must clear after rollback");
	CHECK(strcmp(s.trace, "BFSRPTA") == 0,
		"shutdown failure must roll back via R->P->T->A");
}

static void
test_double_failure_rollback_clears_state()
{
	MockState s;
	init_mock(&s);
	s.ctrlr_suspend_status = -1;
	s.ctrlr_resume_status = -1;
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_IO_ERROR,
		"double failure must return B_IO_ERROR");
	CHECK(!s.suspending && !s.suspended, "state must clear on double failure");
	CHECK(strcmp(s.trace, "BFSRA") == 0,
		"failed rollback resume must skip P/T and abort cleanly");
}

static void
test_resume_failure_clears_suspended()
{
	MockState s;
	init_mock(&s);
	s.ctrlr_resume_status = -1;
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"suspend before failing resume should return B_OK");
	CHECK(nvme_resume_controller_sequence(&ops) == B_IO_ERROR,
		"ctrlr_resume failure must return B_IO_ERROR");
	CHECK(!s.suspended, "suspended must be cleared even if resume fails");
	CHECK(strcmp(s.trace, "BFSCrRE") == 0,
		"failed resume must skip P/T and finish_resume");
}

static void
test_resume_when_not_suspended_is_noop()
{
	MockState s;
	init_mock(&s);
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_resume_controller_sequence(&ops) == B_OK,
		"resume when not suspended should return B_OK");
	CHECK(!s.suspended, "suspended must stay false");
	CHECK(strcmp(s.trace, "") == 0, "no callbacks should run");
}

static void
test_resume_when_controller_gone_clears_suspended()
{
	MockState s;
	init_mock(&s);
	NvmeSuspendOps ops = make_ops(&s);

	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"initial suspend should succeed");
	s.has_controller = false;

	CHECK(nvme_resume_controller_sequence(&ops) == B_OK,
		"resume after controller vanished should return B_OK");
	CHECK(!s.suspended, "suspended must be cleared even if controller vanished");
	CHECK(strcmp(s.trace, "BFSCrE") == 0,
		"resume without controller must skip hardware calls and finish");
}

static void
test_double_suspend_and_concurrent_guard()
{
	MockState s;
	init_mock(&s);
	NvmeSuspendOps ops = make_ops(&s);

	s.suspending = true;
	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"suspend while already suspending must be a no-op");
	CHECK(strcmp(s.trace, "") == 0, "no callbacks while suspending");
	s.suspending = false;

	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"first suspend should succeed");
	CHECK(nvme_suspend_controller_sequence(&ops) == B_OK,
		"second suspend while already suspended should be a no-op");
	CHECK(strcmp(s.trace, "BFSC") == 0, "second suspend must not re-run");
}


int
main()
{
	test_uninitialized_controller();
	test_normal_suspend_and_resume();
	test_flush_failure_aborts_suspend();
	test_shutdown_failure_rolls_back();
	test_double_failure_rollback_clears_state();
	test_resume_failure_clears_suspended();
	test_resume_when_not_suspended_is_noop();
	test_resume_when_controller_gone_clears_suspended();
	test_double_suspend_and_concurrent_guard();

	if (sFailures != 0) {
		fprintf(stderr, "nvme_suspend_test: FAIL (%d failure(s))\n", sFailures);
		return 1;
	}
	printf("nvme_suspend_test: PASS (9/9 test groups)\n");
	return 0;
}
