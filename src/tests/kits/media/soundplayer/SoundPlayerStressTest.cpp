/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Stress test for creating and deleting BSoundPlayers in overlapping
	fashion, as a web browser does for ad -> ad -> content.

	Several threads each create a BSoundPlayer, start it, let it play
	silence for a random time, stop and delete it, again and again, with
	random offsets, so that a player is often created while another one is
	being deleted. At the end the test checks that media_addon_server is
	still the same team, has no debugger attached, and still answers for
	the system mixer and the audio output node, and that a new player can
	still be created.

	The players create and free time source objects in this team only. The
	system mixer and the audio output, in media_addon_server, keep theirs
	for as long as the output is not rewired. With -t, two more threads
	switch the time source of these two nodes between the default and the
	system time source meanwhile, so that media_addon_server creates, frees
	and shares time source objects between running nodes as well. Nothing in
	the system does that while sounds play; it is a test of the locking.
	The time sources are set back to the default one at the end.

	More than 300 cycles also show whether deleted players leave the slave
	list of the time source: if not, media_addon_server prints "reached
	maximum number of slaves" to its stderr.

	Usage: SoundPlayerStressTest [-t] [threads [seconds]]
	Needs the media services running. Exits with 0 on success.
*/


#include <Application.h>
#include <MediaRoster.h>
#include <OS.h>
#include <Roster.h>
#include <SoundPlayer.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static const char* kAddOnServerSignature = "application/x-vnd.Be.addon-host";
	// B_MEDIA_ADDON_SERVER_SIGNATURE, which is private

static bigtime_t sDeadline;
static int32 sCycles = 0;
static int32 sFailures = 0;
static int32 sSwitches = 0;
static team_id sAddOnServer;
static media_node sTimeSource;


//! Plays silence, so the test can run unattended.
static void
SilenceProc(void* cookie, void* buffer, size_t size,
	const media_raw_audio_format& format)
{
	memset(buffer, 0, size);
}


//! Random time in [0, maxTime) microseconds; \a seed is per thread.
static bigtime_t
RandomTime(unsigned int* seed, bigtime_t maxTime)
{
	return (bigtime_t)(rand_r(seed) % (int)maxTime);
}


//! Returns whether media_addon_server runs and is not stopped in the debugger.
static bool
AddOnServerIsFine()
{
	team_info info;
	return get_team_info(sAddOnServer, &info) == B_OK
		&& info.debugger_nub_thread < 0;
}


static status_t
PlayerThread(void* data)
{
	unsigned int seed = (unsigned int)(addr_t)data ^ (unsigned int)system_time();

	while (system_time() < sDeadline && AddOnServerIsFine()) {
		snooze(RandomTime(&seed, 50000));

		BSoundPlayer* player = new BSoundPlayer("stress player", SilenceProc);
		status_t status = player->InitCheck();
		if (status != B_OK) {
			fprintf(stderr, "thread %ld: BSoundPlayer: %s\n", (long)(addr_t)data,
				strerror(status));
			atomic_add(&sFailures, 1);
			delete player;
			// Do not spin against a broken media server.
			snooze(100000);
			continue;
		}

		player->SetVolume(0.0f);
		status = player->Start();
		if (status != B_OK) {
			fprintf(stderr, "thread %ld: Start: %s\n", (long)(addr_t)data,
				strerror(status));
			atomic_add(&sFailures, 1);
		} else {
			player->SetHasData(true);
			snooze(RandomTime(&seed, 200000));
			player->Stop();
		}

		// Sometimes delete right away, sometimes leave the next player of
		// another thread time to connect first.
		if ((rand_r(&seed) & 1) != 0)
			snooze(RandomTime(&seed, 20000));
		delete player;

		atomic_add(&sCycles, 1);
	}

	return B_OK;
}


//! Switches the time source of one node of media_addon_server back and forth.
static status_t
SwitchThread(void* data)
{
	media_node_id node = (media_node_id)(addr_t)data;
	unsigned int seed = (unsigned int)node ^ (unsigned int)system_time();

	BMediaRoster* roster = BMediaRoster::Roster();
	media_node systemTimeSource;
	if (roster == NULL
		|| roster->GetSystemTimeSource(&systemTimeSource) != B_OK) {
		fprintf(stderr, "no system time source\n");
		atomic_add(&sFailures, 1);
		return B_ERROR;
	}

	while (system_time() < sDeadline && AddOnServerIsFine()) {
		roster->SetTimeSourceFor(node, systemTimeSource.node);
		snooze(RandomTime(&seed, 2000));
		roster->SetTimeSourceFor(node, sTimeSource.node);
		snooze(RandomTime(&seed, 2000));
		atomic_add(&sSwitches, 1);
	}

	// The last switch above was to the default time source.
	return B_OK;
}


//! Asks \a node for its latency, which goes through its control port.
static bool
NodeAnswers(BMediaRoster* roster, const media_node& node, const char* what)
{
	bigtime_t latency;
	bigtime_t start = system_time();
	status_t status = roster->GetLatencyFor(node, &latency);
	if (status != B_OK) {
		fprintf(stderr, "%s does not answer: %s (after %" B_PRIdBIGTIME
			" us)\n", what, strerror(status), system_time() - start);
		return false;
	}
	return true;
}


int
main(int argc, char** argv)
{
	const char* program = argv[0];
	bool switchTimeSources = argc > 1 && strcmp(argv[1], "-t") == 0;
	if (switchTimeSources) {
		argc--;
		argv++;
	}

	int threadCount = argc > 1 ? atoi(argv[1]) : 2;
	int seconds = argc > 2 ? atoi(argv[2]) : 60;
	if (threadCount < 1 || seconds < 1) {
		fprintf(stderr, "usage: %s [-t] [threads [seconds]]\n", program);
		return 2;
	}

	BApplication app("application/x-vnd.RenkuOS-SoundPlayerStressTest");

	team_id addOnServer = be_roster->TeamFor(kAddOnServerSignature);
	if (addOnServer < 0) {
		fprintf(stderr, "media_addon_server is not running\n");
		return 2;
	}
	sAddOnServer = addOnServer;

	printf("%d threads, %d s, media_addon_server team %" B_PRId32 "\n",
		threadCount, seconds, addOnServer);

	sDeadline = system_time() + (bigtime_t)seconds * 1000000;
	thread_id* threads = new thread_id[threadCount];
	for (int i = 0; i < threadCount; i++) {
		threads[i] = spawn_thread(PlayerThread, "stress player thread",
			B_NORMAL_PRIORITY, (void*)(addr_t)i);
		resume_thread(threads[i]);
	}

	thread_id switchers[2] = { -1, -1 };
	if (switchTimeSources) {
		BMediaRoster* roster = BMediaRoster::Roster();
		media_node nodes[2];
		if (roster == NULL || roster->GetTimeSource(&sTimeSource) != B_OK
			|| roster->GetAudioMixer(&nodes[0]) != B_OK
			|| roster->GetAudioOutput(&nodes[1]) != B_OK) {
			fprintf(stderr, "no mixer, audio output or time source\n");
			return 2;
		}
		for (int i = 0; i < 2; i++) {
			switchers[i] = spawn_thread(SwitchThread, "time source switcher",
				B_NORMAL_PRIORITY, (void*)(addr_t)nodes[i].node);
			resume_thread(switchers[i]);
			roster->ReleaseNode(nodes[i]);
		}
	}

	status_t result;
	for (int i = 0; i < threadCount; i++)
		wait_for_thread(threads[i], &result);
	delete[] threads;
	if (switchTimeSources) {
		for (int i = 0; i < 2; i++)
			wait_for_thread(switchers[i], &result);
	}

	bool ok = true;

	team_id addOnServerNow = be_roster->TeamFor(kAddOnServerSignature);
	if (addOnServerNow != addOnServer) {
		fprintf(stderr, "media_addon_server changed: team %" B_PRId32
			" is now %" B_PRId32 "\n", addOnServer, addOnServerNow);
		ok = false;
	}

	team_info teamInfo;
	if (get_team_info(addOnServer, &teamInfo) != B_OK) {
		fprintf(stderr, "media_addon_server team %" B_PRId32 " is gone\n",
			addOnServer);
		ok = false;
	} else if (teamInfo.debugger_nub_thread >= 0) {
		fprintf(stderr, "media_addon_server has a debugger attached"
			" (crashed?)\n");
		ok = false;
	}

	status_t status;
	BMediaRoster* roster = BMediaRoster::Roster(&status);
	if (roster == NULL || status != B_OK) {
		fprintf(stderr, "no media roster: %s\n", strerror(status));
		ok = false;
	} else {
		media_node node;
		if (roster->GetAudioMixer(&node) != B_OK) {
			fprintf(stderr, "no system mixer\n");
			ok = false;
		} else {
			ok &= NodeAnswers(roster, node, "system mixer");
			roster->ReleaseNode(node);
		}
		if (roster->GetAudioOutput(&node) != B_OK) {
			fprintf(stderr, "no audio output\n");
			ok = false;
		} else {
			ok &= NodeAnswers(roster, node, "audio output");
			roster->ReleaseNode(node);
		}
	}

	BSoundPlayer player("stress final player", SilenceProc);
	if (player.InitCheck() != B_OK) {
		fprintf(stderr, "final BSoundPlayer: %s\n",
			strerror(player.InitCheck()));
		ok = false;
	}

	printf("%" B_PRId32 " cycles, %" B_PRId32 " time source switches, %"
		B_PRId32 " failures\n", sCycles, sSwitches, sFailures);
	if (sFailures > 0)
		ok = false;

	printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
