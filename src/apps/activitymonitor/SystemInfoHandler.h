/*
 * Copyright 2008, François Revol, revol@free.fr. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef SYSTEM_INFO_HANDLER_H
#define SYSTEM_INFO_HANDLER_H


#include <set>
#include <vector>

#include <Handler.h>
#include <String.h>


class SystemInfoHandler : public BHandler {
public:
						SystemInfoHandler();
	virtual				~SystemInfoHandler();

	virtual	status_t	Archive(BMessage* data, bool deep = true) const;

			void		StartWatching();
			void		StopWatching();

			void		MessageReceived(BMessage* message);

			uint32		RunningApps() const;
			uint32		ClipboardSize() const;
			uint32		ClipboardTextSize() const;
			uint32		MediaNodes() const;
			uint32		MediaConnections() const;
			uint32		MediaBuffers() const;

	static	int32		CountThermalSensors();
	static	const char*	ThermalSensorName(int32 index);
			float		Temperature(int32 index) const;

private:
	struct thermal_sensor {
		BString			path;
		BString			name;
	};
	typedef std::vector<thermal_sensor> ThermalSensorList;

			void		_UpdateClipboardData();
			void		_UpdateMediaNodes(const BMessage* message);
	static	const ThermalSensorList& _ThermalSensors();
	static	void		_AddThermalSensors(const char* directory,
							ThermalSensorList& sensors);
	static	float		_ReadTemperature(int fd);

	uint32				fRunningApps;
	uint32				fClipboardSize;
	uint32				fClipboardTextSize;
	uint32				fMediaNodes;
	std::set<int32>		fMediaNodeIDs;
	uint32				fMediaConnections;
	uint32				fMediaBuffers;

	std::vector<int>	fThermalFDs;
};

#endif	// SYSTEM_INFO_HANDLER_H
