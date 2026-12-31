/*
 * Copyright 2026, Felipe De Bene
 * SPDX-License-Identifier: MIT
 */
#ifndef _HOGP_DRIVER_H_
#define _HOGP_DRIVER_H_


#include <bluetooth/bluetooth.h>

#include "GattClient.h"


class SmpPairing;


// Run() when the device exposes no HID service: it was not paired with and
// its link was left untouched - the link belongs to whoever asked for it.
static const status_t kHogpNotHidDevice = B_NAME_NOT_FOUND;


/*!	Drives one HID-over-GATT device (HOGP 1.0): encrypts the link, finds
	the HID service, reads the Report Map, turns the Input Report
	notifications on, hands the device to the bluetooth_hid driver and
	feeds it every report until the connection goes away. Run() blocks for
	the life of the device: give it a worker thread of its own.
*/
class HogpDriver {
public:
								HogpDriver(const bdaddr_t& peer,
									uint8 addressType,
									SmpPairing* pairing,
									int32* aborted);
								~HogpDriver();

			status_t			Run();

	static	bool				DescriptorUsesReportIDs(
									const uint8* descriptor, size_t length);

private:
			struct Report;

			status_t			_Setup();
			void				_UpdateConnectionParameters();
			status_t			_DiscoverReports(uint16 serviceStart,
									uint16 serviceEnd, uint16* reportMapHandle,
									uint16* protocolModeHandle);
			bool				_PairAndRetry();
	static	void				_NotificationHook(void* cookie,
									const uint8* value, size_t length);

private:
			bdaddr_t			fPeer;
			uint8				fAddressType;
			SmpPairing*			fPairing;
				// the server's; NULL leaves the link in the clear
			GattClient			fClient;
			int					fControlDevice;
			bool				fTriedPairing;
			bool				fUsesReportIDs;
			BObjectList<Report, true> fReports;
};


/*	Runs a HOGP device to its end on the calling thread.

	Call site: LocalDeviceImpl::HandleLEConnectionComplete(), once the link
	of an LE connection we made as the central is up - it spawn_thread()s a
	worker over this. \a pairing is the server's SmpPairing (NULL before
	Read BD_ADDR made it: the link then stays in the clear). \a aborted,
	polled in the receive loops, calls the thread back home: the owner sets
	it (and SmpPairing::Abort()) before anything the worker uses goes away.
	When the device sleeps and comes back, the reconnect watch of
	LocalDeviceImpl catches its advertising and runs a new worker.
*/
status_t run_hogp_device(const bdaddr_t& peer, uint8 addressType,
	SmpPairing* pairing, int32* aborted);


#endif	// _HOGP_DRIVER_H_
