/*
 * Copyright 2008, François Revol, revol@free.fr. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "SystemInfoHandler.h"

#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>

#include <Catalog.h>
#include <Clipboard.h>
#include <Drivers.h>
#include <Handler.h>
#include <Input.h>
#include <List.h>
#include <MediaRoster.h>
#include <Messenger.h>
#include <NaturalCompare.h>
#include <Roster.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "SystemInfoHandler"


static bool
compare_paths(const BString& a, const BString& b)
{
	return BPrivate::NaturalCompare(a.String(), b.String()) < 0;
}


SystemInfoHandler::SystemInfoHandler()
	: BHandler("SystemInfoHandler")
{
	fRunningApps = 0;
	fClipboardSize = 0;
	fClipboardTextSize = 0;
	fMediaNodes = 0;
	fMediaConnections = 0;
	fMediaBuffers = 0;

	// A sensor that cannot be opened keeps its slot, so that the indices
	// match the ones of the sensor list.
	const ThermalSensorList& sensors = _ThermalSensors();
	for (size_t i = 0; i < sensors.size(); i++)
		fThermalFDs.push_back(open(sensors[i].path.String(), O_RDONLY));
}


SystemInfoHandler::~SystemInfoHandler()
{
	for (size_t i = 0; i < fThermalFDs.size(); i++) {
		if (fThermalFDs[i] >= 0)
			close(fThermalFDs[i]);
	}
}


/*!	Returns the devices that report a "Current Temperature": the ACPI thermal
	zones first, then the other thermal drivers in /dev/power, then the sensors
	in /dev/sensor (as on boards without ACPI).
	The devices are looked up only once, the first time this is called.
*/
/*static*/ const SystemInfoHandler::ThermalSensorList&
SystemInfoHandler::_ThermalSensors()
{
	static ThermalSensorList* sSensors = NULL;
	if (sSensors != NULL)
		return *sSensors;

	ThermalSensorList* sensors = new ThermalSensorList;

	_AddThermalSensors("/dev/power/acpi_thermal", *sensors);

	std::vector<BString> drivers;
	DIR* dir = opendir("/dev/power");
	if (dir != NULL) {
		dirent* entry;
		while ((entry = readdir(dir)) != NULL) {
			size_t length = strlen(entry->d_name);
			if (length <= 8 || strcmp(entry->d_name + length - 8, "_thermal") != 0
				|| strcmp(entry->d_name, "acpi_thermal") == 0) {
				continue;
			}
			drivers.push_back(BString("/dev/power/") << entry->d_name);
		}
		closedir(dir);
	}
	std::sort(drivers.begin(), drivers.end(), compare_paths);
	for (size_t i = 0; i < drivers.size(); i++)
		_AddThermalSensors(drivers[i].String(), *sensors);

	_AddThermalSensors("/dev/sensor", *sensors);

	sSensors = sensors;
	return *sSensors;
}


/*!	Appends the devices in \a directory that report a temperature to
	\a sensors, in the natural order of their names.
*/
/*static*/ void
SystemInfoHandler::_AddThermalSensors(const char* directory,
	ThermalSensorList& sensors)
{
	DIR* dir = opendir(directory);
	if (dir == NULL)
		return;

	std::vector<BString> paths;
	dirent* entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		paths.push_back(BString(directory) << "/" << entry->d_name);
	}
	closedir(dir);
	std::sort(paths.begin(), paths.end(), compare_paths);

	for (size_t i = 0; i < paths.size(); i++) {
		int fd = open(paths[i].String(), O_RDONLY);
		if (fd < 0)
			continue;

		if (!isnan(_ReadTemperature(fd))) {
			thermal_sensor sensor;
			sensor.path = paths[i];

			char buffer[256];
			buffer[0] = '\0';
			if (ioctl(fd, B_GET_DEVICE_NAME, buffer, sizeof(buffer)) == B_OK) {
				buffer[sizeof(buffer) - 1] = '\0';
				sensor.name = buffer;
				sensor.name.Trim();
			}
			if (sensor.name.IsEmpty()) {
				// name it after its device, like "acpi_thermal/0"
				sensor.name = paths[i];
				if (sensor.name.StartsWith("/dev/power/"))
					sensor.name.Remove(0, strlen("/dev/power/"));
				else if (sensor.name.StartsWith("/dev/"))
					sensor.name.Remove(0, strlen("/dev/"));
			}
			sensors.push_back(sensor);
		}
		close(fd);
	}
}


/*static*/ float
SystemInfoHandler::_ReadTemperature(int fd)
{
	float temperature = std::nanf("");
	char buffer[512];
	// TODO it would be nice to use ioctl to get direct access to the temperature instead,
	// but that provides raw values from the sensors without the "kelvin offset" fixup, making
	// it unusable.
	// The ioctl reply also uses a different format for each of the *_thermal drivers.
	ssize_t length = pread(fd, buffer, sizeof(buffer) - 1, 0);
	if (length <= 0)
		return temperature;
	buffer[length] = '\0';

	const char* currTemp = strstr(buffer, "Current Temperature: ");
	if (currTemp != NULL)
		sscanf(currTemp + strlen("Current Temperature: "), "%f", &temperature);
	return temperature;
}


status_t
SystemInfoHandler::Archive(BMessage* data, bool deep) const
{
	// we don't want ourselves to be archived at all...
	// return BHandler::Archive(data, deep);
	return B_OK;
}


void
SystemInfoHandler::StartWatching()
{
	status_t status;
	fRunningApps = 0;
	fClipboardSize = 0;
	fClipboardTextSize = 0;
	fMediaNodeIDs.clear();
	fMediaNodes = 0;
	fMediaConnections = 0;
	fMediaBuffers = 0;

	// running applications count
	BList teamList;
	if (be_roster) {
		be_roster->StartWatching(BMessenger(this),
			B_REQUEST_LAUNCHED | B_REQUEST_QUIT);
		be_roster->GetAppList(&teamList);
		fRunningApps = teamList.CountItems();
		teamList.MakeEmpty();
	}

	// useless clipboard size
	if (be_clipboard) {
		be_clipboard->StartWatching(BMessenger(this));
		_UpdateClipboardData();
	}

	if (BMediaRoster::Roster(&status) && (status >= B_OK)) {
		BMediaRoster::Roster()->StartWatching(BMessenger(this), B_MEDIA_NODE_CREATED);
		BMediaRoster::Roster()->StartWatching(BMessenger(this), B_MEDIA_NODE_DELETED);
		BMediaRoster::Roster()->StartWatching(BMessenger(this), B_MEDIA_CONNECTION_MADE);
		BMediaRoster::Roster()->StartWatching(BMessenger(this), B_MEDIA_CONNECTION_BROKEN);
		BMediaRoster::Roster()->StartWatching(BMessenger(this), B_MEDIA_BUFFER_CREATED);
		BMediaRoster::Roster()->StartWatching(BMessenger(this), B_MEDIA_BUFFER_DELETED);
		// XXX: this won't survive a media_server restart...

		// The roster sends the existing nodes in B_MEDIA_NODE_CREATED.
		// TODO: use GetNodeInput/Output to find the initial connection count
		// TODO: get initial buffer count
	}

	// doesn't work on R5
	watch_input_devices(BMessenger(this), true);
}


void
SystemInfoHandler::StopWatching()
{
	status_t status;
	watch_input_devices(BMessenger(this), false);
	if (BMediaRoster::Roster(&status) && (status >= B_OK)) {
		BMediaRoster::Roster()->StopWatching(BMessenger(this), B_MEDIA_NODE_CREATED);
		BMediaRoster::Roster()->StopWatching(BMessenger(this), B_MEDIA_NODE_DELETED);
		BMediaRoster::Roster()->StopWatching(BMessenger(this), B_MEDIA_CONNECTION_MADE);
		BMediaRoster::Roster()->StopWatching(BMessenger(this), B_MEDIA_CONNECTION_BROKEN);
		BMediaRoster::Roster()->StopWatching(BMessenger(this), B_MEDIA_BUFFER_CREATED);
		BMediaRoster::Roster()->StopWatching(BMessenger(this), B_MEDIA_BUFFER_DELETED);
	}
	if (be_clipboard)
		be_clipboard->StopWatching(BMessenger(this));
	if (be_roster)
		be_roster->StopWatching(BMessenger(this));
}


void
SystemInfoHandler::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case B_SOME_APP_LAUNCHED:
			fRunningApps++;
			// TODO: maybe resync periodically in case we miss one
			break;
		case B_SOME_APP_QUIT:
			fRunningApps--;
			// TODO: maybe resync periodically in case we miss one
			break;
		case B_CLIPBOARD_CHANGED:
			_UpdateClipboardData();
			break;
		case B_MEDIA_NODE_CREATED:
		case B_MEDIA_NODE_DELETED:
			_UpdateMediaNodes(message);
			break;
		case B_MEDIA_CONNECTION_MADE:
			fMediaConnections++;
			break;
		case B_MEDIA_CONNECTION_BROKEN:
			fMediaConnections--;
			break;
		case B_MEDIA_BUFFER_CREATED:
			fMediaBuffers++;
			break;
		case B_MEDIA_BUFFER_DELETED:
			fMediaBuffers--;
			break;
		default:
			BHandler::MessageReceived(message);
	}
}


/*!	A message can contain several nodes, and the media server sends all
	existing nodes again for every StartWatching() call. Each node must only
	count once.
*/
void
SystemInfoHandler::_UpdateMediaNodes(const BMessage* message)
{
	int32 id;
	for (int32 i = 0; message->FindInt32("media_node_id", i, &id) == B_OK;
			i++) {
		if (message->what == B_MEDIA_NODE_CREATED)
			fMediaNodeIDs.insert(id);
		else
			fMediaNodeIDs.erase(id);
	}

	fMediaNodes = fMediaNodeIDs.size();
}


uint32
SystemInfoHandler::RunningApps() const
{
	return fRunningApps;
}


uint32
SystemInfoHandler::ClipboardSize() const
{
	return fClipboardSize;
}


uint32
SystemInfoHandler::ClipboardTextSize() const
{
	return fClipboardTextSize;
}


uint32
SystemInfoHandler::MediaNodes() const
{
	return fMediaNodes;
}


uint32
SystemInfoHandler::MediaConnections() const
{
	return fMediaConnections;
}


uint32
SystemInfoHandler::MediaBuffers() const
{
	return fMediaBuffers;
}


/*static*/ int32
SystemInfoHandler::CountThermalSensors()
{
	return (int32)_ThermalSensors().size();
}


/*static*/ const char*
SystemInfoHandler::ThermalSensorName(int32 index)
{
	const ThermalSensorList& sensors = _ThermalSensors();
	if (index < 0 || index >= (int32)sensors.size())
		return B_TRANSLATE("No thermal sensor");
	return sensors[index].name.String();
}


float
SystemInfoHandler::Temperature(int32 index) const
{
	if (index < 0 || index >= (int32)fThermalFDs.size() || fThermalFDs[index] < 0)
		return std::nanf("");
	return _ReadTemperature(fThermalFDs[index]);
}


void
SystemInfoHandler::_UpdateClipboardData()
{
	fClipboardSize = 0;
	fClipboardTextSize = 0;

	if (be_clipboard == NULL || !be_clipboard->Lock())
		return;

	BMessage* data = be_clipboard->Data();
	if (data) {
		ssize_t size = data->FlattenedSize();
		fClipboardSize = size < 0 ? 0 : (uint32)size;

		const void* text;
		ssize_t textSize;
		if (data->FindData("text/plain", B_MIME_TYPE, &text, &textSize) >= B_OK)
			fClipboardTextSize = textSize;
	}

	be_clipboard->Unlock();
}

