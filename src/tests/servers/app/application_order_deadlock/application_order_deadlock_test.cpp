/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	\file application_order_deadlock_test.cpp
	\brief Checks that the desktop does not freeze while the active application
		changes.

	Usage: application_order_deadlock_test [order | focus]
	Without an argument, both checks are run, "focus" last.

	The window lock of app_server has to be taken before its application list
	lock. Two places used to do it the other way around, while
	Desktop::ActivateWindow() holds the window lock for writing when
	SetFocusWindow() takes the application list lock. Once each thread has its
	first lock, no window is served any more.

	order: Desktop::WriteApplicationOrder() took the application list lock and
	then the window lock. Two applications take the focus from each other, and
	others ask for the application order without a pause.

	focus: Desktop::SelectWindow() calls SetFocusWindow() without the window
	lock, if the window is under the mouse, has the focus, and the mouse is in
	click-to-focus mode. If another window gets the focus right after that was
	checked, the application is activated again, and ServerApp::Activate() asked
	for the window lock to set the cursor while SetFocusWindow() held the
	application list lock. One application activates a window under the mouse
	over and over, and others take the focus from it. Nobody asks for the
	application order. The mouse mode is changed for the time of the check; the
	pointer stays where it is, the window is put below it.

	The test keeps taking the focus while it runs, so don't type meanwhile.
	In both, an application of its own checks that app_server still answers its
	window. The main program only watches shared counters and never talks to
	app_server, so that it cannot get stuck itself. It exits with 0 (passed), 1
	(failed) or 2 (could not run). After a freeze, app_server has to be
	restarted.
*/


#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <image.h>
#include <Messenger.h>
#include <OS.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <AppServerLink.h>
#include <WindowInfo.h>


extern char** environ;

enum {
	kPassed = 0,
	kFailed = 1,
	kCannotRun = 2
};

enum {
	kModeOrder,
	kModeFocus
};

static const char* const kModeNames[] = { "order", "focus" };

enum {
	kPhaseSetup,
	kPhaseRace,
	kPhaseSettle,
	kPhaseDone
};

static const int32 kActivatorCount = 2;
static const int32 kRequesterCount = 4;
static const int32 kChildCount = 1 + kActivatorCount + kRequesterCount;

static const bigtime_t kSetupLimit = 10000000;
static const bigtime_t kRaceTime = 20000000;
static const bigtime_t kSettleTime = 1000000;
// A single Sync() takes milliseconds, even on a busy Raspberry Pi.
static const bigtime_t kFreezeLimit = 12000000;
static const bigtime_t kQuitLimit = 3000000;
// The children give up by themselves, should the main program get killed.
static const bigtime_t kChildLifeTime = 60000000;

// With fewer than these, a passed test would not mean much.
static const int32 kMinFocusChanges = 200;
static const int32 kMinRequests = 1000;
static const int32 kMinRegained = 10;

// The first application after the probe has the window under the mouse.
static const int32 kPointerChild = 1;
static const char* const kPointerTitle = "order pointer";
static const char* const kActivatorTitle = "order activator";
static const int32 kActivationsPerSync = 4;
static const int32 kDrawCalls = 20;

struct shared_data {
	int32	mode;
	int32	phase;
	int32	ready;
	int32	serverTeam;
	int32	activators[kActivatorCount];
	int32	focusChanges;
	int32	requests;
	int32	failedRequests;
	int32	wrongLists;
	int32	syncs;

	// only used by the focus check
	int32	oldMouseMode;
	int32	mouseModeChanged;
	int32	mouseModeFailed;
	int32	pointerFailed;
	int32	windowTokens[kChildCount];
	int32	activationsStarted;
	int32	activationsDone;
	int32	pointerActivations;
	int32	regained;
};

static shared_data* sShared;
static bigtime_t sChildDeadline;
static team_id sChildren[kChildCount];
static int32 sStarted = 0;
static volatile sig_atomic_t sInterrupted = 0;


static bool
team_exists(team_id team)
{
	team_info info;
	return get_team_info(team, &info) == B_OK;
}


// #pragma mark - children


class TestWindow : public BWindow {
public:
	TestWindow(BRect frame, const char* title, uint32 flags,
		window_look look = B_TITLED_WINDOW_LOOK)
		:
		BWindow(frame, title, look, B_NORMAL_WINDOW_FEEL,
			flags | B_NOT_CLOSABLE, B_ALL_WORKSPACES)
	{
	}

	virtual void WindowActivated(bool active)
	{
		if (active)
			atomic_add(&sShared->focusChanges, 1);
	}
};


static BPoint
mouse_position()
{
	BPoint where(0, 0);
	get_mouse(&where, NULL);
	return where;
}


/*!	In the focus check, all windows but the one below the pointer must keep
	clear of it.
*/
static BRect
window_frame(int32 index)
{
	BRect frame(0, 0, 200, 60);
	if (sShared->mode == kModeOrder)
		return frame.OffsetByCopy(60 + 40 * index, 60 + 90 * index);

	const BRect screen = BScreen().Frame();
	const bool pointerIsLeft
		= mouse_position().x < (screen.left + screen.right) / 2;
	return frame.OffsetByCopy(
		pointerIsLeft ? screen.right - 220 : screen.left + 20,
		60 + 40 * index);
}


static bool
is_phase(int32 phase)
{
	return atomic_get(&sShared->phase) == phase
		&& system_time() < sChildDeadline;
}


static void
child_ready()
{
	atomic_add(&sShared->ready, 1);
	while (is_phase(kPhaseSetup))
		snooze(1000);
}


/*!	Checks that app_server still answers a window that is not involved. */
static void
probe()
{
	{
		BPrivate::AppServerLink link;
		atomic_set(&sShared->serverTeam, link.TargetTeam());
	}

	if (sShared->mode == kModeFocus) {
		sShared->oldMouseMode = mouse_mode();
		atomic_set(&sShared->mouseModeChanged, 1);
		set_mouse_mode(B_CLICK_TO_FOCUS_MOUSE);
		if (mouse_mode() != B_CLICK_TO_FOCUS_MOUSE)
			atomic_set(&sShared->mouseModeFailed, 1);
	}

	BWindow* window = new TestWindow(window_frame(0), "order probe",
		B_AVOID_FOCUS);
	window->Show();
	window->Sync();
	atomic_add(&sShared->ready, 1);

	while (!is_phase(kPhaseDone) && system_time() < sChildDeadline) {
		window->Sync();
		atomic_add(&sShared->syncs, 1);
		snooze(5000);
	}

	// After a freeze, this is never reached.
	if (atomic_get(&sShared->mouseModeChanged) != 0) {
		const mode_mouse oldMode = (mode_mouse)sShared->oldMouseMode;
		set_mouse_mode(oldMode);
		// mouse_mode() does not tell when app_server is gone.
		if (mouse_mode() == oldMode && team_exists(sShared->serverTeam))
			atomic_set(&sShared->mouseModeChanged, 0);
	}
}


/*!	Takes the focus back whenever another application has got it. */
static void
activate(int32 index)
{
	BWindow* window = new TestWindow(window_frame(1 + index), kActivatorTitle,
		0);
	window->Show();
	window->Sync();
	atomic_set(&sShared->activators[index], getpid());
	child_ready();

	while (is_phase(kPhaseRace)) {
		if (window->Lock()) {
			if (!window->IsActive()) {
				window->Activate();
				// don't let the requests pile up in a slow app_server
				window->Sync();
			}
			window->Unlock();
		}
		snooze(3000);
	}
}


/*!	Asks for the application order, as the Deskbar's Switcher does. */
static void
request()
{
	child_ready();

	while (is_phase(kPhaseRace)) {
		team_id* teams;
		int32 count;
		if (BPrivate::get_application_order(-1, &teams, &count) != B_OK) {
			atomic_add(&sShared->failedRequests, 1);
			snooze(1000);
			continue;
		}

		int32 found = 0;
		for (int32 i = 0; i < kActivatorCount; i++) {
			for (int32 j = 0; j < count; j++) {
				if (teams[j] == sShared->activators[i]) {
					found++;
					break;
				}
			}
		}
		free(teams);

		// The activators keep their windows until this phase is over.
		if (found != kActivatorCount && is_phase(kPhaseRace))
			atomic_add(&sShared->wrongLists, 1);
		atomic_add(&sShared->requests, 1);
	}
}


/*!	Returns app_server's token of this application's window \a title. */
static int32
window_token(const char* title)
{
	int32 result = -1;
	int32 count = 0;
	int32* tokens = get_token_list(getpid(), &count);
	for (int32 i = 0; tokens != NULL && i < count; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info != NULL && strcmp(info->name, title) == 0)
			result = tokens[i];
		free(info);
	}
	free(tokens);
	return result;
}


/*!	Returns whether one of the windows in sShared->windowTokens is in front of
	the window with \a token.
*/
static bool
is_behind_test_window(int32 token)
{
	int32* tokens;
	int32 count;
	if (BPrivate::get_window_order(-1, &tokens, &count) != B_OK)
		return false;

	bool behind = false;
	for (int32 i = 0; i < count && !behind && tokens[i] != token; i++) {
		for (int32 j = 0; j < kChildCount; j++) {
			if (tokens[i] == atomic_get(&sShared->windowTokens[j]))
				behind = true;
		}
	}
	free(tokens);
	return behind;
}


/*!	Returns whether \a window has the focus, once it has handled all messages
	that app_server has sent it so far.
*/
static bool
has_focus(BWindow* window)
{
	BMessage reply;
	BMessenger(window).SendMessage('ping', &reply);
	return window->IsActive();
}


/*!	Checks that app_server takes the path in question for \a window: only if
	it is under the mouse, has the focus, and the mouse mode is right, it is not
	brought to front when it is activated.
*/
static bool
check_pointer_window(BWindow* window, int32 token, BWindow* cover)
{
	if (token < 0 || !has_focus(window) || is_behind_test_window(token))
		return false;

	// This one does not take the focus.
	cover->Activate();
	cover->Sync();
	if (!is_behind_test_window(token))
		return false;

	window->Activate();
	window->Sync();
	return is_behind_test_window(token) && has_focus(window);
}


/*!	Activates the window under the mouse, whether it has the focus or not. */
static void
activate_under_pointer()
{
	// The other windows must not interfere with the setup.
	while (atomic_get(&sShared->ready) < kChildCount - 1
		&& is_phase(kPhaseSetup))
		snooze(1000);

	BWindow* cover = new TestWindow(window_frame(kPointerChild), "order cover",
		B_AVOID_FOCUS);
	cover->Show();
	cover->Sync();
	sShared->windowTokens[0] = window_token("order cover");

	const BPoint where = mouse_position();
	BWindow* window = new TestWindow(
		BRect(where.x - 50, where.y - 20, where.x + 50, where.y + 20),
		kPointerTitle, 0, B_NO_BORDER_WINDOW_LOOK);
	BView* view = new BView(window->Bounds(), "view", B_FOLLOW_ALL,
		B_WILL_DRAW);
	window->AddChild(view);
	window->Show();
	window->Sync();

	const int32 token = window_token(kPointerTitle);
	if (!check_pointer_window(window, token, cover)) {
		atomic_set(&sShared->pointerFailed, 1);
		return;
	}
	if (cover->Lock())
		cover->Quit();
	child_ready();

	int32 lastStarted = 0;
	while (is_phase(kPhaseRace)) {
		for (int32 i = 0; i < kActivationsPerSync; i++) {
			if (!window->Lock())
				return;
			// app_server keeps the window lock for reading from here to the
			// activation. An application that lines up for it meanwhile gets it
			// right after the focus was checked.
			for (int32 j = 0; j < kDrawCalls; j++)
				view->FillEllipse(view->Bounds());
			window->Activate();
			window->Unlock();
		}
		window->Sync();
		atomic_add(&sShared->pointerActivations, kActivationsPerSync);

		// Having the focus without being in front means that it was lost after
		// the check, and set again without the window lock. This can only be
		// told while no other application is activating its window, so it
		// happens more often than counted here.
		const int32 started = atomic_get(&sShared->activationsStarted);
		if (started != lastStarted
			&& atomic_get(&sShared->activationsDone) == started
			&& is_behind_test_window(token) && has_focus(window)
			&& atomic_get(&sShared->activationsStarted) == started) {
			atomic_add(&sShared->regained, 1);
			lastStarted = started;
		}
	}
}


/*!	Takes the focus from the window under the mouse. */
static void
activate_elsewhere(int32 index)
{
	BWindow* window = new TestWindow(window_frame(index), kActivatorTitle, 0);
	window->Show();
	window->Sync();
	atomic_set(&sShared->windowTokens[index], window_token(kActivatorTitle));
	child_ready();

	while (is_phase(kPhaseRace)) {
		const bigtime_t start = system_time();
		atomic_add(&sShared->activationsStarted, 1);
		window->Activate();
		window->Sync();
		atomic_add(&sShared->activationsDone, 1);
		// If app_server was always busy with these, the window under the mouse
		// would never keep the focus until its next activation.
		snooze(1000 + 4 * (system_time() - start));
	}
}


static status_t
child_thread(void* data)
{
	const int32 index = (int32)(addr_t)data;
	if (index == 0)
		probe();
	else if (sShared->mode == kModeFocus) {
		if (index == kPointerChild)
			activate_under_pointer();
		else
			activate_elsewhere(index);
	} else if (index <= kActivatorCount)
		activate(index - 1);
	else
		request();

	be_app->PostMessage(B_QUIT_REQUESTED);
	return B_OK;
}


static int
run_child(int32 index, area_id sharedArea)
{
	// The main program takes care of these, and tells us to quit.
	signal(SIGHUP, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);

	sChildDeadline = system_time() + kChildLifeTime;
	if (clone_area("order test", (void**)&sShared, B_ANY_ADDRESS,
			B_READ_AREA | B_WRITE_AREA, sharedArea) < 0)
		return kCannotRun;

	BApplication app("application/x-vnd.Renku-ApplicationOrderTest");
	thread_id thread = spawn_thread(child_thread, "order worker",
		B_NORMAL_PRIORITY, (void*)(addr_t)index);
	if (thread < 0 || resume_thread(thread) != B_OK)
		return kCannotRun;

	app.Run();
	return 0;
}


// #pragma mark - main program


static void
handle_signal(int)
{
	sInterrupted = 1;
}


static bool
start_children(const char* path, area_id sharedArea)
{
	char area[16];
	snprintf(area, sizeof(area), "%" B_PRId32, sharedArea);

	for (; sStarted < kChildCount; sStarted++) {
		char index[16];
		snprintf(index, sizeof(index), "%" B_PRId32, sStarted);
		const char* args[] = { path, "--child", index, area, NULL };
		thread_id child = load_image(4, args, (const char**)environ);
		if (child < 0) {
			printf("cannot start %s: %s\n", path, strerror(child));
			return false;
		}
		// the main thread has the ID of its team
		sChildren[sStarted] = child;
		resume_thread(child);
	}
	return true;
}


static void
stop_children()
{
	atomic_set(&sShared->phase, kPhaseDone);

	const bigtime_t deadline = system_time() + kQuitLimit;
	for (int32 i = 0; i < sStarted; i++) {
		status_t result;
		status_t status;
		do {
			status = wait_for_thread_etc(sChildren[i], B_ABSOLUTE_TIMEOUT,
				deadline, &result);
		} while (status == B_INTERRUPTED);
		if (status == B_TIMED_OUT || status == B_WOULD_BLOCK)
			kill_team(sChildren[i]);
	}
	sStarted = 0;

	if (atomic_get(&sShared->mouseModeChanged) != 0) {
		const int32 oldMode = sShared->oldMouseMode;
		printf("NOT RESTORED: the mouse is still in click-to-focus mode. When "
			"app_server runs again,\n  set \"Focus mode\" in the Input "
			"preferences back to \"%s\".\n",
			oldMode == B_NORMAL_MOUSE ? "Click to focus and raise"
				: oldMode == B_CLICK_TO_FOCUS_MOUSE ? "Click to focus"
				: "Focus follows mouse");
	}
}


/*!	Tells these deadlocks from any other freeze: a window thread of app_server
	that waits for the application list can only be stuck in SetFocusWindow().
	The window lock is an rw_lock, which has no semaphore: a thread that waits
	for it looks like one that waits for a message.
*/
static void
print_blocked_threads()
{
	int32 windowThreads = 0;
	int32 cookie = 0;
	thread_info thread;
	while (get_next_thread_info(sShared->serverTeam, &cookie, &thread)
			== B_OK) {
		if (thread.sem < 0 && thread.state == B_THREAD_WAITING
			&& (strstr(thread.name, kPointerTitle) != NULL
				|| strstr(thread.name, kActivatorTitle) != NULL)) {
			printf("  app_server thread %" B_PRId32 " \"%s\" waits for the "
				"window lock or a message\n", thread.thread, thread.name);
			continue;
		}

		sem_info sem;
		if (thread.sem < 0 || get_sem_info(thread.sem, &sem) != B_OK
			|| strcmp(sem.name, "application list") != 0)
			continue;

		printf("  app_server thread %" B_PRId32 " \"%s\" waits for the "
			"application list\n", thread.thread, thread.name);
		if (strncmp(thread.name, "w:", 2) == 0)
			windowThreads++;
	}
	printf("deadlock evidence: %" B_PRId32 " window threads wait for the "
		"application list (%s)\n", windowThreads, windowThreads > 0
			? "this is the lock order deadlock"
			: "the freeze may have another cause");
	printf("for the stack traces, try: Debugger --save-report --team %" B_PRId32
		"\n", sShared->serverTeam);
}


static int
run_test(const char* path, area_id sharedArea)
{
	if (!start_children(path, sharedArea))
		return kCannotRun;

	const bigtime_t setupEnd = system_time() + kSetupLimit;
	while (atomic_get(&sShared->ready) < kChildCount
		|| atomic_get(&sShared->syncs) == 0) {
		if (sInterrupted) {
			printf("interrupted\n");
			return kCannotRun;
		}
		if (atomic_get(&sShared->mouseModeFailed) != 0) {
			printf("setup: cannot set the mouse to click-to-focus mode\n");
			return kCannotRun;
		}
		if (atomic_get(&sShared->pointerFailed) != 0) {
			printf("setup: the test window is not under the mouse or does not "
				"have the focus, is another window in front?\n");
			return kCannotRun;
		}
		if (system_time() > setupEnd) {
			printf("setup: only %" B_PRId32 " of %" B_PRId32 " applications "
				"ready after %g s, is app_server running?\n",
				atomic_get(&sShared->ready), kChildCount, kSetupLimit / 1e6);
			return kCannotRun;
		}
		snooze(10000);
	}

	const bigtime_t start = system_time();
	const int32 firstFocusChange = atomic_get(&sShared->focusChanges);
	atomic_set(&sShared->phase, kPhaseRace);

	int32 lastSyncs = atomic_get(&sShared->syncs);
	bigtime_t lastAnswer = start;
	bigtime_t longestGap = 0;
	bool frozen = false;

	// Only an answer from after the race proves that it did no harm.
	while (lastAnswer < start + kRaceTime + kSettleTime) {
		snooze(20000);
		if (sInterrupted) {
			printf("interrupted\n");
			return kCannotRun;
		}

		const bigtime_t now = system_time();
		if (now >= start + kRaceTime)
			atomic_set(&sShared->phase, kPhaseSettle);

		const int32 syncs = atomic_get(&sShared->syncs);
		if (syncs != lastSyncs) {
			lastSyncs = syncs;
			lastAnswer = now;
		}
		if (now - lastAnswer > longestGap)
			longestGap = now - lastAnswer;

		// Without app_server, Sync() returns at once.
		if (!team_exists(sShared->serverTeam)) {
			printf("app_server went away after %g s\n", (now - start) / 1e6);
			return kFailed;
		}
		if (now - lastAnswer > kFreezeLimit) {
			if (!team_exists(sChildren[0])) {
				printf("the probe application went away\n");
				return kCannotRun;
			}
			frozen = true;
			break;
		}
	}

	const bool orderMode = sShared->mode == kModeOrder;
	const int32 focusChanges = atomic_get(&sShared->focusChanges)
		- firstFocusChange;
	const int32 requests = atomic_get(&sShared->requests);
	const int32 wrongLists = atomic_get(&sShared->wrongLists);
	const int32 regained = atomic_get(&sShared->regained);

	printf("load: %" B_PRId32 " focus changes (at least %" B_PRId32 ")\n",
		focusChanges, kMinFocusChanges);
	if (orderMode) {
		printf("application order: %" B_PRId32 " requests (at least %" B_PRId32
			"), %" B_PRId32 " failed, %" B_PRId32 " lists without a visible "
			"application (expected 0)\n", requests, kMinRequests,
			atomic_get(&sShared->failedRequests), wrongLists);
	} else {
		printf("window under the mouse: %" B_PRId32 " activations against %"
			B_PRId32 " of other windows, focus lost after the check and set "
			"again at least %" B_PRId32 " times (at least %" B_PRId32 ")\n",
			atomic_get(&sShared->pointerActivations),
			atomic_get(&sShared->activationsDone), regained, kMinRegained);
	}
	printf("probe window: %" B_PRId32 " answers, longest gap %g ms (limit %g "
		"ms)\n", lastSyncs, longestGap / 1e3, kFreezeLimit / 1e3);

	if (frozen) {
		printf("app_server stopped answering %g s after the start\n",
			(lastAnswer - start) / 1e6);
		print_blocked_threads();
		return kFailed;
	}
	if (wrongLists > 0)
		return kFailed;
	if (focusChanges < kMinFocusChanges
		|| (orderMode ? requests < kMinRequests : regained < kMinRegained)) {
		printf("too little load for a result; is another window keeping the "
			"focus, the screen locked, or was the mouse moved?\n");
		return kCannotRun;
	}
	return kPassed;
}


static const char*
result_name(int result)
{
	return result == kPassed ? "PASS"
		: result == kFailed ? "FAIL" : "CANNOT RUN";
}


static int
run_mode(const char* path, int32 mode)
{
	area_id area = create_area("order test", (void**)&sShared, B_ANY_ADDRESS,
		B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	int result = kCannotRun;
	if (area < 0)
		printf("cannot create the shared area: %s\n", strerror(area));
	else {
		sShared->mode = mode;
		result = run_test(path, area);
		stop_children();
		delete_area(area);
	}

	printf("%s: %s\n", kModeNames[mode], result_name(result));
	return result;
}


int
main(int argc, char** argv)
{
	if (argc == 4 && strcmp(argv[1], "--child") == 0)
		return run_child(atoi(argv[2]), atoi(argv[3]));

	const bool order = argc == 1
		|| (argc == 2 && strcmp(argv[1], kModeNames[kModeOrder]) == 0);
	const bool focus = argc == 1
		|| (argc == 2 && strcmp(argv[1], kModeNames[kModeFocus]) == 0);
	if (!order && !focus) {
		fprintf(stderr, "usage: %s [order | focus]\n", argv[0]);
		return kCannotRun;
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGHUP, handle_signal);
	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);

	int result = kPassed;
	if (order)
		result = run_mode(argv[0], kModeOrder);
	// After a failure, app_server may be frozen.
	if (focus && result != kFailed && !sInterrupted) {
		const int focusResult = run_mode(argv[0], kModeFocus);
		if (focusResult != kPassed)
			result = focusResult;
	}

	printf("%s\n", result_name(result));
	return result;
}
