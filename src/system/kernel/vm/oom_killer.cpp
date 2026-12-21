/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Kills the user team that holds the most memory when userland is about
	to run out of it.

	Userland allocations fail once less than VM_MEMORY_RESERVE_USER is left,
	and from then on every team that asks for memory fails, including
	app_server and Tracker. Killing the biggest team first keeps the rest of
	the system alive. System servers are never killed: launch_daemon could
	restart them, but every application would go with them.

	Memory a server or the kernel shares with clients, like app_server's
	area for a client's bitmaps, counts for those clients. Kernel heap memory
	a team causes (port messages, socket buffers) is not counted for anyone.
*/


#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <KernelExport.h>
#include <block_cache.h>
#include <driver_settings.h>

#include <cpu.h>
#include <fs/KPath.h>
#include <low_resource_manager.h>
#include <oom_killer_defs.h>
#include <smp.h>
#include <team.h>
#include <thread.h>
#include <util/AutoLock.h>
#include <util/ThreadAutoLock.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_priv.h>
#include <vm/VMAddressSpace.h>


// Below this, users are as good as out of memory: one more large
// allocation fails.
static const off_t kKillLimit = 4 * VM_MEMORY_RESERVE_USER;

// A thread that waits this long for a page means nothing frees pages
// anymore, whatever the memory figure says: what fills RAM can't be paged
// out (no swap, swap failing, zram refusing pages that don't compress).
static const bigtime_t kPageStallLimit = 10000000;

// When less than this part of the RAM isn't wired, nothing worth having can
// be paged out, while a team that wires memory, or small requests that are
// still served, keep the other two triggers quiet.
static const page_num_t kPageableShare = 16;

// Seen in QEMU: the free memory figure can still count a dead victim's
// memory a moment after its address space is gone.
static const bigtime_t kSettleTime = 2000000;

// A victim stuck in an uninterruptible wait is given up on after this.
static const bigtime_t kVictimDeadline = 10000000;

// Thrashing: with swap, a team whose threads fault in parallel can keep the
// system paging for many minutes. Memory can still be committed, and pages
// come often enough that no wait reaches kPageStallLimit, but user threads
// spend their time queued in page faults while the CPUs idle. Measured in
// windows of kThrashWindow while memory is low; kThrashWindows of them in a
// row that each show all of this mean thrashing:
// - free and cached pages stayed below a few times the page daemon's target
//   (kThrashFreeFactor);
// - user threads spent at least as long in page faults as the window
//   lasted (one waits all the time, on average), and kThrashWaitFactor
//   times as long as the CPUs ran anything;
// - a user page fault took kThrashFaultTime on average: threads queue for
//   pages instead of getting them.
// A heavy build keeps the CPUs busy and a file copy doesn't fault. A
// program that streams through more memory than there is waits all the
// time, but each fault is served quickly.
static const bigtime_t kThrashWindow = 10000000;
static const int32 kThrashWindows = 3;
static const int32 kThrashFreeFactor = 4;
static const int32 kThrashWaitFactor = 4;
static const bigtime_t kThrashFaultTime = 10000;

//#define TRACE_THRASH
#ifdef TRACE_THRASH
#	define TT(x...) dprintf("oom_killer: " x)
#else
#	define TT(x...) do {} while (false)
#endif

static bool sThrashDetection = true;
static bigtime_t sThrashWindowStart = 0;
static int64 sThrashWindowFaults;
static bigtime_t sThrashWindowWait;
static bigtime_t sThrashWindowBusy;
static bool sThrashWindowFreeLow;
static int32 sThrashingWindows = 0;
	// windows in a row that thrashed

static team_id sLastVictim = -1;
static bigtime_t sReclaimUntil = 0;
	// until when teams waiting for memory may expect the victim's back
// Teams that didn't die in time; a few, so that two stuck teams aren't
// killed by turns while nothing comes back. Team IDs aren't reused soon.
static const int32 kGivenUpVictims = 8;
static team_id sGivenUpVictims[kGivenUpVictims] = {
	-1, -1, -1, -1, -1, -1, -1, -1 };
static int32 sNextGivenUpVictim = 0;
static bigtime_t sVictimDeadline = 0;
static bigtime_t sSettledTime = 0;


static bool
is_protected(Team* team)
{
	return team == team_get_kernel_team()
		|| (atomic_get(&team->flags) & TEAM_FLAG_OOM_PROTECTED) != 0;
}


static bool
given_up_on(team_id team)
{
	for (int32 i = 0; i < kGivenUpVictims; i++) {
		if (sGivenUpVictims[i] == team)
			return true;
	}
	return false;
}


struct team_memory {
	team_id	team;
	off_t	committed;
};

// shortcut: teams past this many go uncounted; Renku has a few hundred at
// most.
static const int32 kMaxTeams = 1024;
static team_memory sTeamMemory[kMaxTeams];


static void
add_memory(team_id team, off_t committed)
{
	// open addressing on the team ID
	for (int32 i = 0; i < kMaxTeams; i++) {
		team_memory& entry = sTeamMemory[(team + i) % kMaxTeams];
		if (entry.team == team) {
			entry.committed += committed;
			return;
		}
		if (entry.team < 0) {
			entry.team = team;
			entry.committed = committed;
			return;
		}
	}
}


// Memory a server or the kernel shares with a client, such as the area
// app_server keeps a client's bitmaps in.
struct proxy_memory {
	team_id	owner;
	team_id	client;
	off_t	committed;
};

// shortcut: shared caches past this many stay with their owner.
static const int32 kMaxProxies = 1024;
static proxy_memory sProxyMemory[kMaxProxies];
static int32 sProxyCount;


static void
count_cache(team_id owner, team_id cloner, off_t committed, void* /*data*/)
{
	if (cloner < 0)
		add_memory(owner, committed);
	else if (sProxyCount < kMaxProxies)
		sProxyMemory[sProxyCount++] = { owner, cloner, committed };
}


static bool
is_protected(team_id id)
{
	Team* team = Team::Get(id);
	if (team == NULL)
		return false;
	const bool result = is_protected(team);
	team->ReleaseReference();
	return result;
}


/*!	Fills sTeamMemory with what each team holds. Memory a protected team
	shares with unprotected ones counts in full for each of them: a client
	that forks must not hide its bitmaps that way, and killing one of them
	frees it once the others are gone too.
*/
static void
count_team_memory(bool ramOnly)
{
	for (int32 i = 0; i < kMaxTeams; i++)
		sTeamMemory[i].team = -1;
	sProxyCount = 0;

	vm_count_committed_memory(ramOnly, &count_cache, NULL);

	// Teams are looked up only now, with the VM locks released.
	for (int32 i = 0; i < sProxyCount; i++) {
		const proxy_memory& proxy = sProxyMemory[i];
		if (is_protected(proxy.owner) && !is_protected(proxy.client))
			add_memory(proxy.client, proxy.committed);
	}
}


// The last kill, for the notifier thread; a newer one replaces it.
static spinlock sNotificationLock = B_SPINLOCK_INITIALIZER;
static oom_killer_notification sNotification;
static sem_id sNotifySem = -1;


static bool
port_is_trusted(port_id port)
{
	port_info info;
	if (port < 0 || get_port_info(port, &info) != B_OK)
		return false;
	Team* owner = Team::Get(info.team);
	if (owner == NULL)
		return false;
	const bool trusted = is_protected(owner)
		&& strcmp(info.name, OOM_KILLER_PORT_NAME) == 0;
	owner->ReleaseReference();
	return trusted;
}


/*!	Tells notification_server about kills. A thread of its own, since
	writing to a port allocates and can wait for memory, which the low
	resource manager thread must not do.
*/
static status_t
oom_notifier(void* /*data*/)
{
	port_id trustedPort = -1;
	while (acquire_sem(sNotifySem) == B_OK) {
		oom_killer_notification notification;
		{
			InterruptsSpinLocker locker(sNotificationLock);
			notification = sNotification;
		}

		// Only the protected team that made the port gets to hear it; port
		// names aren't unique. Once found, keep using that port, so another
		// one made later with the same name can't stand in for it.
		if (!port_is_trusted(trustedPort))
			trustedPort = find_port(OOM_KILLER_PORT_NAME);
		if (!port_is_trusted(trustedPort))
			continue;
		write_port_etc(trustedPort, OOM_KILLER_TEAM_KILLED, &notification,
			sizeof(notification), B_RELATIVE_TIMEOUT, 0);
	}
	return B_OK;
}


static void
notify_killed(team_id team, off_t committed, const char* name,
	const char* path)
{
	if (sNotifySem < 0)
		return;

	InterruptsSpinLocker locker(sNotificationLock);
	sNotification.team = team;
	sNotification.committed = committed;
	strlcpy(sNotification.name, name, sizeof(sNotification.name));
	strlcpy(sNotification.path, path, sizeof(sNotification.path));
	locker.Unlock();

	release_sem_etc(sNotifySem, 1, B_DO_NOT_RESCHEDULE);
}


static bigtime_t
cpu_busy_time()
{
	bigtime_t busy = 0;
	for (int32 i = 0; i < smp_get_num_cpus(); i++)
		busy += cpu_get_active_time(i);
	return busy;
}


static void
start_thrash_window(bigtime_t now)
{
	sThrashWindowStart = now;
	vm_get_user_fault_stats(&sThrashWindowFaults, &sThrashWindowWait);
	sThrashWindowBusy = cpu_busy_time();
	sThrashWindowFreeLow = true;
}


/*!	Called whenever the OOM killer runs. Returns whether the system has
	thrashed for the last kThrashWindows windows, and then says why in
	\a why.
*/
static bool
is_thrashing(char* why, size_t whySize)
{
	// This only runs while memory is low. A window that also spans a time
	// it wasn't has its threads wait less, so it counts as thrashing less
	// easily.
	const bigtime_t now = system_time();
	if (sThrashWindowStart == 0)
		start_thrash_window(now);

	const page_num_t freeLimit = kThrashFreeFactor
		* (VM_PAGE_RESERVE_USER + vm_page_num_pages() / 1024);
	if (vm_page_num_free_pages() >= freeLimit)
		sThrashWindowFreeLow = false;

	const bigtime_t elapsed = now - sThrashWindowStart;
	if (elapsed < kThrashWindow)
		return false;

	int64 faults;
	bigtime_t wait;
	vm_get_user_fault_stats(&faults, &wait);
	faults -= sThrashWindowFaults;
	wait -= sThrashWindowWait;
	const bigtime_t ran = cpu_busy_time() - sThrashWindowBusy;
	const bigtime_t faultTime = faults > 0 ? wait / faults : 0;
	const bool thrashing = sThrashWindowFreeLow && wait >= elapsed
		&& wait >= kThrashWaitFactor * ran && faultTime >= kThrashFaultTime;
	TT("%" B_PRId64 " ms: faults waited %" B_PRId64 " ms, CPUs ran %" B_PRId64
		" ms, %" B_PRId64 " faults of %" B_PRId64 " us, free %s%s\n",
		elapsed / 1000, wait / 1000, ran / 1000, faults, faultTime,
		sThrashWindowFreeLow ? "low" : "ok", thrashing ? ", thrashing" : "");

	sThrashingWindows = thrashing ? sThrashingWindows + 1 : 0;
	if (sThrashingWindows >= kThrashWindows) {
		snprintf(why, whySize, "in the last %" B_PRId64 " s, user threads "
			"waited %" B_PRId64 " s in %" B_PRId64 " page faults while the "
			"CPUs ran %" B_PRId64 " ms", elapsed / 1000000, wait / 1000000,
			faults, ran / 1000);
	}
	start_thrash_window(now);
	return sThrashingWindows >= kThrashWindows;
}


static void
oom_killer(void* /*data*/, uint32 /*resources*/, int32 level)
{
	// Give the last victim time to die and hand its memory back. A team
	// leaves the team list before its areas are deleted, so wait for its
	// address space instead.
	if (sLastVictim >= 0) {
		bool alive = false;
		if (Team* victim = Team::Get(sLastVictim)) {
			alive = true;
			if (victim->state < TEAM_STATE_SHUTDOWN)
				kill_team(sLastVictim);
			victim->ReleaseReference();
			vm_page_hurry_team_waiters(sLastVictim);
		} else if (VMAddressSpace* space = VMAddressSpace::Get(sLastVictim)) {
			alive = true;
			space->Put();
		}

		// sLastVictim is written before sReclaimUntil, and
		// oom_killer_reclaim_deadline() reads them the other way round.
		if (!alive) {
			// What thrashed before is gone with the victim.
			sThrashingWindows = 0;
			start_thrash_window(system_time());
			// A victim that died long ago, before memory ran short again,
			// leaves nothing to settle.
			sSettledTime = system_time() < sVictimDeadline
				? system_time() + kSettleTime : 0;
			atomic_set(&sLastVictim, -1);
			atomic_set64(&sReclaimUntil, sSettledTime);
		} else if (system_time() > sVictimDeadline) {
			dprintf("oom_killer: team %" B_PRId32 " doesn't die, giving up on "
				"it\n", sLastVictim);
			sGivenUpVictims[sNextGivenUpVictim] = sLastVictim;
			sNextGivenUpVictim = (sNextGivenUpVictim + 1) % kGivenUpVictims;
			// Deadline first: the victim must never see one without itself.
			atomic_set64(&sReclaimUntil, 0);
			atomic_set(&sLastVictim, -1);
		} else
			return;
	}

	// Not counting what blocked reservations ask for: one request that can
	// never be met must not cost another team its life.
	const off_t available = vm_available_memory();
	const bigtime_t pageStall = vm_page_longest_reservation_wait();
	// The block cache's buffers are wired, but it gives them back when
	// memory is low, and killing a team doesn't; nor does anything else that
	// is wired, so only kill for it when pages are really short.
	const page_num_t pageable = vm_page_num_pageable_pages()
		+ block_cache_used_memory() / B_PAGE_SIZE;
	const bool wiredFull = level == B_LOW_RESOURCE_CRITICAL
		&& pageable < vm_page_num_pages() / kPageableShare;
	char thrashWhy[128];
	const bool thrashing = sThrashDetection
		&& is_thrashing(thrashWhy, sizeof(thrashWhy));
	if ((available >= kKillLimit && pageStall < kPageStallLimit && !wiredFull
			&& !thrashing)
		|| system_time() < sSettledTime) {
		return;
	}

	// When only the memory figure is low, and low for want of RAM, killing a
	// team gives back only what it holds that can't be swapped out: count
	// just that, so that a team holding none of it isn't killed for nothing.
	const bool ramOnly = available < kKillLimit && pageStall < kPageStallLimit
		&& !wiredFull && !thrashing && vm_available_memory_is_ram();

	// shortcut: counts only the cache each area maps, so memory shared with
	// a fork() parent counts for nobody; good enough to find a hog.
	count_team_memory(ramOnly);

	team_id victimID = -1;
	Team* victim = NULL;
	off_t victimMemory = 0;
	char victimArgs[64];
	char victimName[B_OS_NAME_LENGTH];
	// For the notification's icon. Static, as a path is large for a kernel
	// stack and the low resource handlers run one at a time. It comes from
	// the team, not its images: the image lock is held by fork() while it
	// allocates, so this thread must not wait for it.
	static char victimPath[B_PATH_NAME_LENGTH];
	for (int32 i = 0; i < kMaxTeams; i++) {
		const team_memory& entry = sTeamMemory[i];
		if (entry.team < 0 || entry.committed <= victimMemory
			|| given_up_on(entry.team))
			continue;

		Team* team = Team::Get(entry.team);
		if (team == NULL)
			continue;
		if (!is_protected(team) && team->state < TEAM_STATE_SHUTDOWN) {
			victimID = entry.team;
			victimMemory = entry.committed;
			strlcpy(victimArgs, team->Args(), sizeof(victimArgs));
			strlcpy(victimName, team->Name(), sizeof(victimName));
			if (victim != NULL)
				victim->ReleaseReference();
			victim = team;
		} else
			team->ReleaseReference();
	}

	if (victim == NULL)
		return;

	// Only try the team lock: a thread of the victim can hold it while it
	// waits for memory (team_allocate_user_thread() resizes an area), and
	// that memory may be what this kill frees. Without the lock the
	// notification just has no icon.
	victimPath[0] = '\0';
	if (victim->TryLock()) {
		if (victim->executable_path != NULL)
			strlcpy(victimPath, victim->executable_path, sizeof(victimPath));
		victim->Unlock();
	}
	victim->ReleaseReference();

	if (wiredFull) {
		dprintf("oom_killer: only %" B_PRIuPHYSADDR " pages aren't wired\n",
			pageable);
	}
	if (thrashing) {
		dprintf("oom_killer: the system thrashes: %s\n", thrashWhy);
	}
	if (pageStall >= kPageStallLimit) {
		dprintf("oom_killer: a thread has waited %" B_PRId64 " s for a page\n",
			pageStall / 1000000);
	}
	dprintf("oom_killer: %" B_PRIdOFF " KiB left, killing team %" B_PRId32
		" (%s), which holds %" B_PRIdOFF " KiB\n", available / 1024, victimID,
		victimArgs, victimMemory / 1024);

	if (kill_team(victimID) == B_OK) {
		sThrashingWindows = 0;
		sVictimDeadline = system_time() + kVictimDeadline;
		atomic_set(&sLastVictim, victimID);
		atomic_set64(&sReclaimUntil, sVictimDeadline);
		vm_page_hurry_team_waiters(victimID);
		notify_killed(victimID, victimMemory, victimName, victimPath);
	}
}


/*!	Until when a request of \a team for memory may wait for the memory of
	the team being killed to come back; 0 when there is nothing to wait for.
	The victim itself never waits: it is to die.
*/
bigtime_t
oom_killer_reclaim_deadline(team_id team)
{
	// A new deadline is set after its victim, so whoever sees the deadline
	// also sees the victim it belongs to.
	const bigtime_t until = atomic_get64(&sReclaimUntil);
	const team_id victim = atomic_get(&sLastVictim);
	if (team == victim || until <= system_time())
		return 0;
	// Holding another team's address space, as vm_resize_area() does for
	// every team that maps an area, may hold up the victim's death; app_server
	// growing a bitmap area the victim shares did. Not waiting fails the
	// request, as it did before requests waited for a victim.
	Thread* thread = thread_get_current_thread();
	if (thread != NULL && thread->foreign_address_space_locks > 0)
		return 0;
	// A server may hold memory for the victim itself, as app_server does its
	// bitmaps, and waits with its own address space locked: none of its
	// threads can fault in a page, nor free that memory, until the wait ends.
	// app_server froze, and the next team was killed.
	if (thread != NULL && thread->team != NULL && thread->team->id == team
		&& is_protected(thread->team)) {
		return 0;
	}
	return until;
}


/*!	Whether a team running the executable at \a path is left alone: system
	servers, whose loss would take every application with them, and Tracker
	and Deskbar, the desktop. Called when a team is created or execs. The
	real location counts, so "..", links and how the server was started
	can't make other programs look like one. /boot/system is read-only.
	shortcut: the path is checked before the loader opens it, so swapping a
	directory link in between could start another program protected; it
	isn't a security boundary.
	\a _normalizedPath is set to the real location, which the caller frees,
	or to \c NULL. It is kept as Team::executable_path, for notifications.
*/
bool
oom_killer_protects(const char* path, char** _normalizedPath)
{
	// Normalizing allocates, and can fail when memory is short, which is when
	// a server that launch_daemon restarts most needs protection: compare
	// the path as given then, unless ".." could lead out of the directory.
	*_normalizedPath = NULL;
	KPath normalized;
	if (normalized.SetTo(path, KPath::NORMALIZE | KPath::TRAVERSE_LEAF_LINK)
			== B_OK) {
		path = normalized.Path();
		*_normalizedPath = strdup(path);
			// may be NULL; the team then has no icon in a notification
	} else if (strstr(path, "/..") != NULL)
		return false;
	const char* const kProtected = "/boot/system/servers/";
	return strncmp(path, kProtected, strlen(kProtected)) == 0
		|| strcmp(path, "/boot/system/Tracker") == 0
		|| strcmp(path, "/boot/system/Deskbar") == 0;
}


void
oom_killer_init(void)
{
	// "oom_killer false" in the kernel settings file turns it off.
	bool enabled = true;
	if (void* handle = load_driver_settings("kernel")) {
		enabled = get_driver_boolean_parameter(handle, "oom_killer", true,
			true);
		// "oom_killer_thrash false" leaves thrashing systems alone.
		sThrashDetection = get_driver_boolean_parameter(handle,
			"oom_killer_thrash", true, true);
		unload_driver_settings(handle);
	}
	dprintf("oom_killer: %s%s\n", enabled ? "on" : "off",
		enabled && !sThrashDetection ? ", thrash detection off" : "");
	if (!enabled)
		return;

	sNotifySem = create_sem(0, "oom killer notifications");
	if (sNotifySem >= 0) {
		const thread_id thread = spawn_kernel_thread(&oom_notifier,
			"oom killer notifier", B_LOW_PRIORITY, NULL);
		if (thread < 0 || resume_thread(thread) != B_OK) {
			delete_sem(sNotifySem);
			sNotifySem = -1;
		}
	}

	// Lowest priority: the caches are emptied before anyone is killed.
	register_low_resource_handler(&oom_killer, NULL,
		B_KERNEL_RESOURCE_MEMORY | B_KERNEL_RESOURCE_PAGES,
		INT32_MIN);
}
