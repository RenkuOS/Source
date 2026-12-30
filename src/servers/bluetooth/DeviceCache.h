/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef _BLUETOOTH_DEVICE_CACHE_H_
#define _BLUETOOTH_DEVICE_CACHE_H_


#include <Locker.h>
#include <Message.h>
#include <ObjectList.h>
#include <Path.h>
#include <String.h>

#include <bluetooth/bluetooth.h>


class BondStore;


/*!	What is known of a remote device, paired or not: nothing secret. */
struct DeviceRecord {
								DeviceRecord();

			bool				HasServiceClass(uint16 serviceClass) const;

			bdaddr_t			address;
			BString				name;
			uint8				deviceClass[3];
			uint16				clockOffset;
			uint8				pageScanRepetitionMode;
			uint16				serviceClasses[16];
			uint8				serviceClassCount;
				// the classes of its SDP records; 0 if not read yet
			int64				lastSeen;
				// seconds since the epoch
};


/*!	The devices an adapter met: in searches, connections, pairings. Their
	names, classes and services are kept for the next time, so that the
	paired devices show with their names and the Bluetooth audio add-on
	knows speakers without asking them. Devices that are not paired go
	after a while.
*/
class DeviceCache {
public:
								DeviceCache(const BPath& directory,
									const bdaddr_t& adapter);
								~DeviceCache();

			status_t			Load();
			status_t			Flush();
				// writes what changed; the server calls it now and then

			const bdaddr_t&		Adapter() const { return fAdapter; }

			bool				Get(const bdaddr_t& remote,
									DeviceRecord& _record) const;
			int32				CountRecords() const;
			bool				RecordAt(int32 index,
									DeviceRecord& _record) const;

			void				Update(const DeviceRecord& record);
				// replaces what is known of the device, and marks it seen
			void				SetName(const bdaddr_t& remote,
									const char* name);
			void				SetServiceClasses(const bdaddr_t& remote,
									const uint16* classes, uint8 count);
			void				Remove(const bdaddr_t& remote);

			int32				Prune(const BondStore& bonds, int64 maxAge,
									int32 maxCount);
				// drops the devices without a bond not seen for maxAge
				// seconds, and the oldest of them beyond maxCount; returns
				// how many went

private:
			struct Entry;

			Entry*				_Find(const bdaddr_t& remote) const;
			Entry*				_FindOrAdd(const bdaddr_t& remote);
			status_t			_Save();

private:
	mutable	BLocker				fLock;
			BPath				fPath;
			bdaddr_t			fAdapter;
			BObjectList<Entry, true> fEntries;
			bool				fDirty;
};


#endif	// _BLUETOOTH_DEVICE_CACHE_H_
