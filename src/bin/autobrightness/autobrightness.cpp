/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Ambient Light Sensor (ALS) auto-brightness utility and background daemon.
 * Reads illuminance from /dev/sensor/acpi_als/0 and smoothly adjusts display
 * brightness (via BScreen) and optional keyboard backlight
 * (/dev/misc/kbd_backlight), while preserving manual user adjustments as a
 * curve offset.
 */


#include "AutoBrightnessLogic.h"

#include <Application.h>
#include <OS.h>
#include <Screen.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* kDefaultAlsDevice = "/dev/sensor/acpi_als/0";
static const char* kDefaultKbdDevice = "/dev/misc/kbd_backlight";

static volatile sig_atomic_t sStopRequested = 0;


static void
handle_signal(int /*sig*/)
{
	sStopRequested = 1;
}


static status_t
read_als_lux(const char* path, uint32_t* outLux)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return errno != 0 ? errno : B_ERROR;

	char buffer[32];
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer) - 1);
	int readError = errno;
	close(fd);
	if (bytesRead < 0)
		return readError != 0 ? readError : B_IO_ERROR;
	if (bytesRead == 0)
		return B_BAD_DATA;

	buffer[bytesRead] = '\0';
	return als_parse_lux(buffer, outLux) ? B_OK : B_BAD_DATA;
}


static bool
read_kbd_backlight(const char* path, uint8_t* outLevel)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;

	char buffer[32];
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer) - 1);
	close(fd);
	if (bytesRead <= 0)
		return false;

	buffer[bytesRead] = '\0';
	char* end = NULL;
	long value = strtol(buffer, &end, 10);
	if (end == buffer || value < 0)
		return false;
	if (value > 255)
		value = 255;

	*outLevel = (uint8_t)value;
	return true;
}


static bool
write_kbd_backlight(const char* path, uint8_t level)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return false;

	char text[16];
	int written = snprintf(text, sizeof(text), "%u", (unsigned)level);
	bool ok = false;
	if (written > 0 && (size_t)written < sizeof(text))
		ok = write(fd, text, (size_t)written) == written;

	close(fd);
	return ok;
}


static void
ramp_screen_brightness(BScreen& screen, float current, float target)
{
	float value = current;
	const float kMaxStep = 0.02f;
	for (int i = 0; i < 64 && !sStopRequested && fabsf(value - target) > 0.002f;
			i++) {
		value = als_step_toward(value, target, kMaxStep);
		if (screen.SetBrightness(value) != B_OK)
			break;
		if (fabsf(value - target) > 0.002f)
			snooze(35000);
	}
}


static void
usage(const char* prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -1, --once           Read ALS and apply brightness once (default)\n"
		"  -d, --daemon         Continuously adjust brightness from ALS\n"
		"  -n, --dry-run        Print computed targets without applying\n"
		"  -i, --interval MS    Poll interval in milliseconds (default: 2000)\n"
		"      --no-screen      Do not adjust display brightness\n"
		"      --no-kbd         Do not adjust keyboard backlight\n"
		"      --als PATH       ALS device path (default: %s)\n"
		"      --kbd PATH       Keyboard backlight path (default: %s)\n"
		"  -v, --verbose        Log adjustments to stdout\n"
		"  -h, --help           Show this help\n",
		prog, kDefaultAlsDevice, kDefaultKbdDevice);
}


struct AutoBrightnessRunner {
	const char*		alsPath;
	const char*		kbdPath;
	bool			daemonMode;
	bool			dryRun;
	bool			controlScreen;
	bool			controlKbd;
	bool			verbose;
	bool			hasApp;
	bool			hasKbd;
	uint8_t			observedKbd;
	als_controller	controller;

	bool PollOnce()
	{
		uint32_t lux = 0;
		if (read_als_lux(alsPath, &lux) != B_OK)
			return false;

		float observedScreen = 0.5f;
		bool hasScreen = false;
		if (hasApp) {
			BScreen screen;
			hasScreen = screen.GetBrightness(&observedScreen) == B_OK;
		}

		if (hasKbd)
			read_kbd_backlight(kbdPath, &observedKbd);

		float targetScreen = observedScreen;
		uint8_t targetKbd = observedKbd;
		bool screenChanged = false;
		bool kbdChanged = false;
		als_controller_update(&controller, lux, hasScreen, observedScreen,
			hasKbd, observedKbd, &targetScreen, &targetKbd,
			&screenChanged, &kbdChanged);

		if (dryRun || verbose || !daemonMode) {
			printf("ALS: %u lux -> screen %.0f%%%s",
				(unsigned)lux, (double)(targetScreen * 100.0f),
				dryRun ? " (dry-run)" : "");
			if (controlKbd)
				printf(", kbd %u/255%s", (unsigned)targetKbd,
					hasKbd ? "" : " (unavailable)");
			if (fabsf(controller.user_bias) >= 0.005f)
				printf(" [bias %+.0f%%]",
					(double)(controller.user_bias * 100.0f));
			if (hasKbd && controller.kbd_bias != 0)
				printf(" [kbd bias %+d]", (int)controller.kbd_bias);
			printf("\n");
			fflush(stdout);
		}

		if (!dryRun) {
			if (screenChanged && hasScreen && hasApp) {
				BScreen screen;
				ramp_screen_brightness(screen, observedScreen, targetScreen);
			}
			if (kbdChanged && hasKbd)
				write_kbd_backlight(kbdPath, targetKbd);
		}

		return true;
	}
};


class AutoBrightnessApp : public BApplication {
public:
	AutoBrightnessApp(AutoBrightnessRunner* runner, long intervalMs)
		:
		BApplication("application/x-vnd.Haiku-autobrightness"),
		fRunner(runner),
		fIntervalUs((bigtime_t)intervalMs * 1000),
		fLastPoll(0)
	{
	}

	virtual void ReadyToRun()
	{
		if (sStopRequested) {
			PostMessage(B_QUIT_REQUESTED);
			return;
		}
		fRunner->PollOnce();
		fLastPoll = system_time();
		bigtime_t tickUs = fIntervalUs < 200000 ? fIntervalUs : 200000;
		SetPulseRate(tickUs);
	}

	virtual void Pulse()
	{
		if (sStopRequested) {
			PostMessage(B_QUIT_REQUESTED);
			return;
		}
		bigtime_t now = system_time();
		if (now - fLastPoll >= fIntervalUs) {
			fRunner->PollOnce();
			fLastPoll = system_time();
		}
	}

	virtual bool QuitRequested()
	{
		sStopRequested = 1;
		return true;
	}

private:
	AutoBrightnessRunner*	fRunner;
	bigtime_t				fIntervalUs;
	bigtime_t				fLastPoll;
};


int
main(int argc, char** argv)
{
	bool daemonMode = false;
	bool dryRun = false;
	bool controlScreen = true;
	bool controlKbd = true;
	bool verbose = false;
	long intervalMs = 2000;
	const char* alsPath = kDefaultAlsDevice;
	const char* kbdPath = kDefaultKbdDevice;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else if (strcmp(argv[i], "-1") == 0
			|| strcmp(argv[i], "--once") == 0) {
			daemonMode = false;
		} else if (strcmp(argv[i], "-d") == 0
			|| strcmp(argv[i], "--daemon") == 0) {
			daemonMode = true;
		} else if (strcmp(argv[i], "-n") == 0
			|| strcmp(argv[i], "--dry-run") == 0) {
			dryRun = true;
		} else if (strcmp(argv[i], "--no-screen") == 0) {
			controlScreen = false;
		} else if (strcmp(argv[i], "--no-kbd") == 0) {
			controlKbd = false;
		} else if (strcmp(argv[i], "-v") == 0
			|| strcmp(argv[i], "--verbose") == 0) {
			verbose = true;
		} else if ((strcmp(argv[i], "-i") == 0
				|| strcmp(argv[i], "--interval") == 0) && i + 1 < argc) {
			const char* arg = argv[++i];
			errno = 0;
			char* end = NULL;
			long parsed = strtol(arg, &end, 10);
			if (end == arg || *end != '\0' || errno == ERANGE || parsed <= 0) {
				fprintf(stderr, "%s: invalid interval '%s'\n", argv[0], arg);
				usage(argv[0]);
				return 1;
			}
			intervalMs = parsed;
			if (intervalMs < 200)
				intervalMs = 200;
			else if (intervalMs > 60000)
				intervalMs = 60000;
		} else if (strcmp(argv[i], "--als") == 0 && i + 1 < argc) {
			alsPath = argv[++i];
		} else if (strcmp(argv[i], "--kbd") == 0 && i + 1 < argc) {
			kbdPath = argv[++i];
		} else {
			fprintf(stderr, "%s: unknown option '%s'\n", argv[0], argv[i]);
			usage(argv[0]);
			return 1;
		}
	}

	uint32_t initialLux = 0;
	status_t alsStatus = read_als_lux(alsPath, &initialLux);
	if (alsStatus != B_OK) {
		fprintf(stderr, "%s: cannot read ambient light sensor at %s: %s\n",
			argv[0], alsPath, strerror(alsStatus));
		return 1;
	}

	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);

	AutoBrightnessRunner runner;
	runner.alsPath = alsPath;
	runner.kbdPath = kbdPath;
	runner.daemonMode = daemonMode;
	runner.dryRun = dryRun;
	runner.controlScreen = controlScreen;
	runner.controlKbd = controlKbd;
	runner.verbose = verbose;
	runner.hasApp = controlScreen && !dryRun;
	runner.observedKbd = 0;
	runner.hasKbd = controlKbd && read_kbd_backlight(kbdPath,
		&runner.observedKbd);
	als_controller_init(&runner.controller);

	if (daemonMode && runner.hasApp) {
		AutoBrightnessApp app(&runner, intervalMs);
		if (app.InitCheck() != B_OK)
			return 1;
		app.Run();
		return 0;
	}

	BApplication* app = NULL;
	if (runner.hasApp)
		app = new BApplication("application/x-vnd.Haiku-autobrightness");

	do {
		if (!runner.PollOnce()) {
			if (!daemonMode) {
				delete app;
				return 1;
			}
			snooze((bigtime_t)intervalMs * 1000);
			continue;
		}

		if (daemonMode && !sStopRequested) {
			long remaining = intervalMs;
			while (remaining > 0 && !sStopRequested) {
				long slice = remaining > 200 ? 200 : remaining;
				snooze((bigtime_t)slice * 1000);
				remaining -= slice;
			}
		}
	} while (daemonMode && !sStopRequested);

	delete app;
	return 0;
}
