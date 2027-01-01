/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <assert.h>
#include <stdio.h>

#include "LockSessionPolicy.h"


static void
test_acquire_and_release()
{
	LockSessionState state;
	assert(!state.IsLocked());
	assert(state.OwnerTeam() == -1);

	// Non-root cannot lock the session
	assert(state.TryLock(100, 1000) == B_PERMISSION_DENIED);
	assert(!state.IsLocked());

	// Invalid team ID rejected even for root
	assert(state.TryLock(0, 0) == B_BAD_VALUE);
	assert(state.TryLock(-1, 0) == B_BAD_VALUE);
	assert(!state.IsLocked());

	// Root locks the session successfully
	assert(state.TryLock(42, 0) == B_OK);
	assert(state.IsLocked());
	assert(state.OwnerTeam() == 42);

	// Idempotent lock by the same owner succeeds
	assert(state.TryLock(42, 0) == B_OK);

	// Another team (even root) gets B_BUSY
	assert(state.TryLock(99, 0) == B_BUSY);
	assert(state.OwnerTeam() == 42);

	// Non-owner cannot unlock (even if root)
	assert(state.TryUnlock(99) == B_PERMISSION_DENIED);
	assert(state.IsLocked());
	assert(state.OwnerTeam() == 42);

	// Owner unlocks cleanly
	assert(state.TryUnlock(42) == B_OK);
	assert(!state.IsLocked());
	assert(state.OwnerTeam() == -1);

	// Unlocking when already unlocked is B_NOT_ALLOWED
	assert(state.TryUnlock(42) == B_NOT_ALLOWED);
}


static void
test_input_and_activation_gating()
{
	LockSessionState state;

	// Unlocked: everything permitted
	assert(state.AllowsTeamInput(10));
	assert(state.AllowsWindowActivation(10));
	assert(state.AllowsWorkspaceSwitch());
	assert(state.AllowsGlobalShortcut());

	// Locked by team 42
	assert(state.TryLock(42, 0) == B_OK);
	assert(state.AllowsTeamInput(42));
	assert(!state.AllowsTeamInput(10));
	assert(!state.AllowsTeamInput(-1));
	assert(state.AllowsWindowActivation(42));
	assert(!state.AllowsWindowActivation(10));
	assert(!state.AllowsWorkspaceSwitch());
	assert(!state.AllowsGlobalShortcut());

	// After unlock, everything permitted again
	assert(state.TryUnlock(42) == B_OK);
	assert(state.AllowsTeamInput(10));
	assert(state.AllowsWorkspaceSwitch());
	assert(state.AllowsGlobalShortcut());
}


static void
test_owner_exit_cleanup()
{
	LockSessionState state;
	assert(state.TryLock(42, 0) == B_OK);

	// Unrelated team exit does not unlock
	assert(!state.HandleTeamExited(10));
	assert(state.IsLocked());
	assert(state.OwnerTeam() == 42);

	// Owner team exit clears lock and signals crash-recovery
	assert(state.HandleTeamExited(42));
	assert(!state.IsLocked());
	assert(state.OwnerTeam() == -1);

	// Calling again is a no-op
	assert(!state.HandleTeamExited(42));
}


int
main()
{
	test_acquire_and_release();
	test_input_and_activation_gating();
	test_owner_exit_cleanup();
	printf("LockSessionPolicyTest: PASS (3/3 suites)\n");
	return 0;
}
