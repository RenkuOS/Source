/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "DeviceCache.h"

#include <new>
#include <string.h>
#include <time.h>

#include <Autolock.h>

#include <bluetooth/bdaddrUtils.h>

#include "BondStore.h"
#include "SettingsFile.h"


static const uint32 kMsgDevices = 'btDv';
static const int32 kDevicesVersion = 1;


struct DeviceCache::Entry {
			DeviceRecord		record;
			BMessage			archive;
				// as it was read: what a later version added stays
};


//	#pragma mark - DeviceRecord


DeviceRecord::DeviceRecord()
	:
	address(bdaddrUtils::NullAddress()),
	clockOffset(0),
	pageScanRepetitionMode(0),
	serviceClassCount(0),
	lastSeen(0)
{
	memset(deviceClass, 0, sizeof(deviceClass));
	memset(serviceClasses, 0, sizeof(serviceClasses));
}


bool
DeviceRecord::HasServiceClass(uint16 serviceClass) const
{
	for (uint8 i = 0; i < serviceClassCount; i++) {
		if (serviceClasses[i] == serviceClass)
			return true;
	}
	return false;
}


//	#pragma mark - DeviceCache


DeviceCache::DeviceCache(const BPath& directory, const bdaddr_t& adapter)
	:
	fLock("bluetooth devices"),
	fAdapter(adapter),
	fEntries(20),
	fDirty(false)
{
	BPath adapterDirectory;
	if (SettingsFile::AdapterDirectory(directory, adapter, adapterDirectory)
			== B_OK) {
		fPath.SetTo(adapterDirectory.Path(), "devices");
	}
}


DeviceCache::~DeviceCache()
{
	Flush();
}


status_t
DeviceCache::Load()
{
	BAutolock locker(fLock);
	if (fPath.InitCheck() != B_OK)
		return fPath.InitCheck();

	fEntries.MakeEmpty();
	BMessage file;
	status_t status = SettingsFile::Read(fPath, file);
	if (status == B_ENTRY_NOT_FOUND || status == B_BAD_DATA)
		return B_OK;
	if (status != B_OK)
		return status;

	BMessage archive;
	for (int32 i = 0; file.FindMessage("device", i, &archive) == B_OK;
			i++) {
		const void* data;
		ssize_t size;
		if (archive.FindData("address", B_RAW_TYPE, &data, &size) != B_OK
			|| size != sizeof(bdaddr_t)
			|| _Find(*(const bdaddr_t*)data) != NULL) {
			continue;
		}

		Entry* entry = new(std::nothrow) Entry;
		if (entry == NULL || !fEntries.AddItem(entry)) {
			delete entry;
			return B_NO_MEMORY;
		}
		DeviceRecord& record = entry->record;
		record.address = *(const bdaddr_t*)data;
		record.name = archive.GetString("name", "");
		if (archive.FindData("class", B_RAW_TYPE, &data, &size) == B_OK
			&& size == sizeof(record.deviceClass)) {
			memcpy(record.deviceClass, data, size);
		}
		record.clockOffset = archive.GetUInt16("clock offset", 0);
		record.pageScanRepetitionMode
			= archive.GetUInt8("page scan repetition mode", 0);
		uint16 serviceClass;
		while (record.serviceClassCount < B_COUNT_OF(record.serviceClasses)
			&& archive.FindUInt16("service class", record.serviceClassCount,
				&serviceClass) == B_OK) {
			record.serviceClasses[record.serviceClassCount++] = serviceClass;
		}
		record.lastSeen = archive.GetInt64("last seen", 0);
		entry->archive = archive;
	}
	return B_OK;
}


status_t
DeviceCache::Flush()
{
	BAutolock locker(fLock);
	return fDirty ? _Save() : B_OK;
}


bool
DeviceCache::Get(const bdaddr_t& remote, DeviceRecord& _record) const
{
	BAutolock locker(fLock);
	Entry* entry = _Find(remote);
	if (entry == NULL)
		return false;
	_record = entry->record;
	return true;
}


int32
DeviceCache::CountRecords() const
{
	BAutolock locker(fLock);
	return fEntries.CountItems();
}


bool
DeviceCache::RecordAt(int32 index, DeviceRecord& _record) const
{
	BAutolock locker(fLock);
	Entry* entry = fEntries.ItemAt(index);
	if (entry == NULL)
		return false;
	_record = entry->record;
	return true;
}


void
DeviceCache::Update(const DeviceRecord& record)
{
	BAutolock locker(fLock);
	Entry* entry = _FindOrAdd(record.address);
	if (entry == NULL)
		return;
	entry->record = record;
	entry->record.lastSeen = (int64)time(NULL);
	fDirty = true;
}


void
DeviceCache::SetName(const bdaddr_t& remote, const char* name)
{
	BAutolock locker(fLock);
	Entry* entry = _FindOrAdd(remote);
	if (entry == NULL || entry->record.name == name)
		return;
	entry->record.name = name;
	fDirty = true;
}


void
DeviceCache::SetServiceClasses(const bdaddr_t& remote, const uint16* classes,
	uint8 count)
{
	BAutolock locker(fLock);
	Entry* entry = _FindOrAdd(remote);
	if (entry == NULL)
		return;
	DeviceRecord& record = entry->record;
	if (count > B_COUNT_OF(record.serviceClasses))
		count = B_COUNT_OF(record.serviceClasses);
	if (count == record.serviceClassCount
		&& memcmp(classes, record.serviceClasses,
			count * sizeof(uint16)) == 0) {
		return;
	}
	memcpy(record.serviceClasses, classes, count * sizeof(uint16));
	record.serviceClassCount = count;
	fDirty = true;
}


void
DeviceCache::Remove(const bdaddr_t& remote)
{
	BAutolock locker(fLock);
	Entry* entry = _Find(remote);
	if (entry == NULL)
		return;
	fEntries.RemoveItem(entry, true);
	fDirty = true;
}


int32
DeviceCache::Prune(const BondStore& bonds, int64 maxAge, int32 maxCount)
{
	BAutolock locker(fLock);
	int64 now = (int64)time(NULL);
	int32 removed = 0;

	// the ones not seen for long
	for (int32 i = fEntries.CountItems() - 1; i >= 0; i--) {
		Entry* entry = fEntries.ItemAt(i);
		if (!bonds.IsBonded(entry->record.address)
			&& now - entry->record.lastSeen > maxAge) {
			fEntries.RemoveItemAt(i);
			delete entry;
			removed++;
		}
	}

	// then the oldest, while there are too many
	while (fEntries.CountItems() > maxCount) {
		int32 oldest = -1;
		for (int32 i = 0; i < fEntries.CountItems(); i++) {
			const DeviceRecord& record = fEntries.ItemAt(i)->record;
			if (bonds.IsBonded(record.address))
				continue;
			if (oldest < 0 || record.lastSeen
					< fEntries.ItemAt(oldest)->record.lastSeen) {
				oldest = i;
			}
		}
		if (oldest < 0)
			break;
		delete fEntries.RemoveItemAt(oldest);
		removed++;
	}

	if (removed > 0)
		fDirty = true;
	return removed;
}


DeviceCache::Entry*
DeviceCache::_Find(const bdaddr_t& remote) const
{
	for (int32 i = 0; i < fEntries.CountItems(); i++) {
		Entry* entry = fEntries.ItemAt(i);
		if (bdaddrUtils::Compare(entry->record.address, remote))
			return entry;
	}
	return NULL;
}


DeviceCache::Entry*
DeviceCache::_FindOrAdd(const bdaddr_t& remote)
{
	Entry* entry = _Find(remote);
	if (entry != NULL)
		return entry;

	entry = new(std::nothrow) Entry;
	if (entry == NULL || !fEntries.AddItem(entry)) {
		delete entry;
		return NULL;
	}
	entry->record.address = remote;
	entry->record.lastSeen = (int64)time(NULL);
	return entry;
}


status_t
DeviceCache::_Save()
{
	BMessage file(kMsgDevices);
	file.AddInt32("version", kDevicesVersion);
	for (int32 i = 0; i < fEntries.CountItems(); i++) {
		Entry* entry = fEntries.ItemAt(i);
		const DeviceRecord& record = entry->record;
		BMessage& archive = entry->archive;
		archive.RemoveName("address");
		archive.RemoveName("name");
		archive.RemoveName("class");
		archive.RemoveName("clock offset");
		archive.RemoveName("page scan repetition mode");
		archive.RemoveName("service class");
		archive.RemoveName("last seen");
		archive.AddData("address", B_RAW_TYPE, &record.address,
			sizeof(bdaddr_t));
		archive.AddString("name", record.name);
		archive.AddData("class", B_RAW_TYPE, record.deviceClass,
			sizeof(record.deviceClass));
		archive.AddUInt16("clock offset", record.clockOffset);
		archive.AddUInt8("page scan repetition mode",
			record.pageScanRepetitionMode);
		for (uint8 j = 0; j < record.serviceClassCount; j++)
			archive.AddUInt16("service class", record.serviceClasses[j]);
		archive.AddInt64("last seen", record.lastSeen);
		file.AddMessage("device", &archive);
	}

	status_t status = SettingsFile::Write(fPath, file,
		S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
	if (status == B_OK)
		fDirty = false;
	return status;
}
