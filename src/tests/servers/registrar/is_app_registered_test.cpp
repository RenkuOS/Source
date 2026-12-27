/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that the registrar answers IsAppRegistered() requests about an
	executable that is early pre-registered (a launcher called
	AddApplication(), but not SetThreadAndTeam() yet):
	- a team that is not registered, asking about itself, must get an answer
	  at once (an app started from Terminal while a launcher starts the same
	  executable used to wait forever in the BApplication constructor);
	- a request parked on the pre-registration token (BRoster::Launch() of a
	  single launch app that another launcher is starting) must be answered
	  when that pre-registration is removed (the launch failed).
*/


#include <stdio.h>
#include <string.h>

#include <Entry.h>
#include <OS.h>
#include <Roster.h>

#include <RegistrarDefs.h>
#include <RosterPrivate.h>


static const bigtime_t kTimeout = 5000000;
static const char* kSignature = "application/x-vnd.test-is-app-registered";


struct Request {
	entry_ref	ref;
	team_id		team;
	uint32		token;
	status_t	result;
	bool		preRegistered;
};


static status_t
ask_registrar(void* data)
{
	Request* request = (Request*)data;
	app_info info;
	request->result = BRoster::Private().IsAppRegistered(&request->ref,
		request->team, request->token, &request->preRegistered, &info);
	return B_OK;
}


static thread_id
start_request(Request& request)
{
	thread_id thread = spawn_thread(ask_registrar, "is app registered",
		B_NORMAL_PRIORITY, &request);
	if (thread >= 0)
		resume_thread(thread);
	return thread;
}


//!	Returns whether the request got an answer within kTimeout.
static bool
wait_for_answer(thread_id thread)
{
	status_t result;
	if (wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, kTimeout, &result)
			== B_OK) {
		return true;
	}

	kill_thread(thread);
	return false;
}


static status_t
pre_register(const entry_ref& ref, uint32& token)
{
	team_id otherTeam;
	return BRoster::Private().AddApplication(kSignature, &ref,
		B_SINGLE_LAUNCH, -1, -1, -1, false, &token, &otherTeam);
}


//!	What BRoster::Launch() does when starting the app failed.
static status_t
remove_pre_registration(uint32 token)
{
	BMessage request(BPrivate::B_REG_REMOVE_PRE_REGISTERED_APP);
	request.AddInt32("token", (int32)token);

	BMessage reply;
	status_t status = BRoster::Private().SendTo(&request, &reply, false);
	if (status == B_OK && reply.what != BPrivate::B_REG_SUCCESS
		&& reply.FindInt32("error", &status) != B_OK) {
		status = B_ERROR;
	}
	return status;
}


static bool
test_unregistered_team(const entry_ref& ref)
{
	uint32 token;
	status_t status = pre_register(ref, token);
	if (status != B_OK) {
		printf("pre-registering failed: %s\n", strerror(status));
		return false;
	}

	Request request = { ref, B_CURRENT_TEAM, 0, B_OK, false };
	thread_info info;
	get_thread_info(find_thread(NULL), &info);
	request.team = info.team;

	bool answered = wait_for_answer(start_request(request));
	remove_pre_registration(token);

	printf("unregistered team asking about itself: %s\n",
		answered ? "answered" : "no answer within 5 s");
	return answered && request.result != B_OK;
}


static bool
test_removed_pre_registration(const entry_ref& ref)
{
	uint32 token;
	status_t status = pre_register(ref, token);
	if (status != B_OK) {
		printf("pre-registering failed: %s\n", strerror(status));
		return false;
	}

	Request request = { ref, -1, token, B_OK, false };
	thread_id thread = start_request(request);
	snooze(200000);
		// let the request reach the registrar and be parked

	status = remove_pre_registration(token);
	bool answered = wait_for_answer(thread);

	printf("request parked on a removed pre-registration: %s\n",
		answered ? "answered" : "no answer within 5 s");
	return status == B_OK && answered && request.result != B_OK;
}


int
main(int argc, char** argv)
{
	entry_ref ref;
	status_t status = get_ref_for_path(argv[0], &ref);
	if (status != B_OK) {
		printf("no entry_ref for %s: %s\n", argv[0], strerror(status));
		return 1;
	}

	bool ok = test_unregistered_team(ref);
	ok = test_removed_pre_registration(ref) && ok;

	printf("%s\n", ok ? "PASSED" : "FAILED");
	return ok ? 0 : 1;
}
