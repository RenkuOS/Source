/*
 * Copyright 2026, Akakor, 197073812+12akakor@users.noreply.github.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	rotation_daemon: turns the picture of a tablet's built-in screen the way
	the tablet is held, by the accelerometer behind the screen (see
	<accelerometer.h>). Lying flat, it leaves the picture as it is.

	The orientation rule (which axis points up, the threshold, twice in a
	row) follows air/OS's tablet_server.
	Ported-from: air/OS (github.com/airos-works/haiku),
		src/servers/tablet/TabletServer.cpp, _ReadOrientation()
	Ported-from-license: MIT

	On a machine without such an accelerometer it quits at once.
*/


#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <unistd.h>

#include <Application.h>
#include <MessageRunner.h>
#include <Screen.h>

#include <accelerometer.h>
#include <PrivateScreen.h>


static const uint32 kMsgCheck = 'ARck';

// how often the accelerometer is read
static const bigtime_t kInterval = 300000;
// The screen's top or side must point this far up (mg, of 1000 for upright),
// and further than the other axis, to count; and twice in a row.
static const int32 kThreshold = 550;


class RotationDaemon : public BApplication {
public:
								RotationDaemon();
	virtual						~RotationDaemon();

	virtual	void				ReadyToRun();
	virtual	void				MessageReceived(BMessage* message);

private:
			bool				_FindAccelerometer();
			int32				_ReadRotation();
			void				_SetRotation(int32 degrees);

			int					fAccelerometer;
			BMessageRunner*		fRunner;
			int32				fLastRotation;
			int32				fAppliedRotation;
};


RotationDaemon::RotationDaemon()
	:
	BApplication("application/x-vnd.RenkuOS-rotation_daemon"),
	fAccelerometer(-1),
	fRunner(NULL),
	fLastRotation(-1),
	fAppliedRotation(-1)
{
}


RotationDaemon::~RotationDaemon()
{
	delete fRunner;
	if (fAccelerometer >= 0)
		close(fAccelerometer);
}


void
RotationDaemon::ReadyToRun()
{
	if (!_FindAccelerometer()) {
		Quit();
		return;
	}

	BMessage check(kMsgCheck);
	fRunner = new BMessageRunner(this, &check, kInterval);
}


void
RotationDaemon::MessageReceived(BMessage* message)
{
	if (message->what != kMsgCheck) {
		BApplication::MessageReceived(message);
		return;
	}

	// Only a turn of the tablet calls app_server, so a rotation chosen in
	// Screen stays until the tablet is really turned.
	int32 rotation = _ReadRotation();
	if (rotation >= 0 && rotation == fLastRotation
		&& rotation != fAppliedRotation) {
		_SetRotation(rotation);
		fAppliedRotation = rotation;
	}
	fLastRotation = rotation;
}


/*!	Opens the accelerometer behind the screen, if there is one. */
bool
RotationDaemon::_FindAccelerometer()
{
	DIR* directory = opendir(ACCELEROMETER_DEVICE_DIRECTORY);
	if (directory == NULL)
		return false;

	while (dirent* entry = readdir(directory)) {
		if (entry->d_name[0] == '.')
			continue;

		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), ACCELEROMETER_DEVICE_DIRECTORY "/%s",
			entry->d_name);
		int fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;

		accelerometer_info info;
		memset(&info, 0, sizeof(info));
		if (ioctl(fd, ACCELEROMETER_GET_INFO, &info, sizeof(info)) == 0
			&& info.version == ACCELEROMETER_API_VERSION
			&& info.location == ACCELEROMETER_LOCATION_DISPLAY) {
			fAccelerometer = fd;
			break;
		}
		close(fd);
	}
	closedir(directory);
	return fAccelerometer >= 0;
}


/*!	Returns the rotation of the picture for the way the screen is held now,
	or -1 when that cannot be told (lying flat, or in between).
*/
int32
RotationDaemon::_ReadRotation()
{
	accelerometer_sample sample;
	if (ioctl(fAccelerometer, ACCELEROMETER_GET_SAMPLE, &sample,
			sizeof(sample)) != 0) {
		return -1;
	}

	int32 x = sample.x;
	int32 y = sample.y;
	if (y > kThreshold && y > abs(x))
		return 0;
	if (x > kThreshold && x > abs(y))
		return 90;
	if (y < -kThreshold && -y > abs(x))
		return 180;
	if (x < -kThreshold && -x > abs(y))
		return 270;
	return -1;
}


void
RotationDaemon::_SetRotation(int32 degrees)
{
	BPrivate::BPrivateScreen* screen
		= BPrivate::BPrivateScreen::Get(B_MAIN_SCREEN_ID.id);
	if (screen == NULL)
		return;

	int32 current;
	if (screen->GetRotation(&current) == B_OK && current != degrees) {
		status_t status = screen->SetRotation(degrees);
		if (status != B_OK) {
			syslog(LOG_WARNING, "rotation_daemon: could not turn the picture to %"
				B_PRId32 " degrees: %s\n", degrees, strerror(status));
		}
	}
	BPrivate::BPrivateScreen::Put(screen);
}


int
main()
{
	RotationDaemon app;
	app.Run();
	return 0;
}
