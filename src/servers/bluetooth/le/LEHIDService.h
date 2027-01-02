/*
 * Copyright 2026, The RenkuOS authors.
 * Copyright 2026, Haiku, Inc. (air/OS: the interface)
 * SPDX-License-Identifier: MIT
 *
 * The interface follows air/OS's LEHIDService.h (github.com/airos-works/
 * haiku, d2126369c8); the implementation is new.
 */
#ifndef _LE_HID_SERVICE_H_
#define _LE_HID_SERVICE_H_


#include <Message.h>

#include <vector>

#include "LEAttributeClient.h"


namespace Bluetooth {


struct LEHIDInputReport {
	uint16	valueHandle;
	uint16	configurationHandle;
	uint8	reportID;
		// from its Report Reference; 0 when the report map has no IDs
};


/*!	The HID service of a device (HID over GATT, HOGP 1.0): its report map
	(the HID report descriptor) and its input reports, which notify. A
	bonded device keeps its attribute handles, so what Discover() finds is
	kept with the bond (Archive()) and used again on the next connection:
	discovery takes some fifty requests, seconds on a mouse that listens
	only every few connection events.
*/
class LEHIDService {
public:
								LEHIDService();

			status_t			Discover(LEAttributeClient& client);
			status_t			EnableInputReports(LEAttributeClient& client)
									const;

			status_t			Archive(BMessage& archive) const;
			status_t			Unarchive(const BMessage& archive);

			const std::vector<uint8>& ReportMap() const { return fReportMap; }
			const LEHIDInputReport* FindInputReport(uint16 valueHandle) const;
			int32				CountInputReports() const
									{ return fInputReports.size(); }
			uint16				BatteryHandle() const
									{ return fBatteryHandle; }
			bool				UsesReportIDs() const;
				// the reports carry their ID first (bluetooth_hid)

private:
			void				_DiscoverBattery(LEAttributeClient& client,
									const LEPrimaryService& service);

			std::vector<uint8>	fReportMap;
			std::vector<LEHIDInputReport> fInputReports;
			uint16				fBatteryHandle;
			uint16				fBatteryConfiguration;
};


} // namespace Bluetooth


#endif	// _LE_HID_SERVICE_H_
