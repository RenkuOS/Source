/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LEBonds.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <new>

#include <Autolock.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Path.h>
#include <String.h>

#include <bluetooth/bdaddrUtils.h>

#include "LELegacyPairingCrypto.h"
#include "LELog.h"


using namespace Bluetooth;


static const char* kBondsFile = "Bluetooth_LE_bonds";


LEBond::LEBond()
	:
	addressType(0),
	hasIdentity(false),
	identityType(0),
	hasIRK(false),
	ediv(0),
	keySize(0),
	secureConnections(false),
	authenticated(false)
{
	memset(&address, 0, sizeof(address));
	memset(&identity, 0, sizeof(identity));
	memset(irk, 0, sizeof(irk));
	memset(ltk, 0, sizeof(ltk));
	memset(rand, 0, sizeof(rand));
}


static void
ClearBond(LEBond& bond)
{
	volatile uint8* bytes = (volatile uint8*)bond.ltk;
	for (size_t i = 0; i < sizeof(bond.ltk); i++)
		bytes[i] = 0;
	bytes = (volatile uint8*)bond.irk;
	for (size_t i = 0; i < sizeof(bond.irk); i++)
		bytes[i] = 0;
}


static status_t
BondsPath(BPath& path)
{
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	if (status == B_OK)
		status = path.Append(kBondsFile);
	return status;
}


LEBonds::LEBonds()
	:
	fLock("le bonds"),
	fSaveLock("le bonds file"),
	fBonds(4)
{
}


LEBonds::~LEBonds()
{
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		ClearBond(*fBonds.ItemAt(i));
		delete fBonds.ItemAt(i);
	}
}


status_t
LEBonds::Load()
{
	BPath path;
	status_t status = BondsPath(path);
	if (status != B_OK)
		return status;
	BFile file(path.Path(), B_READ_ONLY);
	if (file.InitCheck() != B_OK)
		return B_OK;
		// none yet
	// owner only, even if someone changed it
	file.SetPermissions(S_IRUSR | S_IWUSR);
	BMessage bonds;
	status = bonds.Unflatten(&file);
	if (status != B_OK) {
		LELog(LE_LOG_ERROR, "bonds", "%s is broken: %s", path.Path(),
			strerror(status));
		return status;
	}

	BAutolock locker(fLock);
	BMessage record;
	for (int32 i = 0; bonds.FindMessage("bond", i, &record) == B_OK; i++) {
		const void* data;
		ssize_t size;
		LEBond* bond = new LEBond;
		bool okay = record.FindData("address", B_RAW_TYPE, &data, &size)
				== B_OK && size == sizeof(bdaddr_t);
		if (okay)
			memcpy(&bond->address, data, size);
		okay = okay && record.FindData("ltk", B_RAW_TYPE, &data, &size)
			== B_OK && size == 16;
		if (okay)
			memcpy(bond->ltk, data, size);
		if (!okay || _IndexOf(bond->address) >= 0) {
			delete bond;
			continue;
		}
		bond->addressType = record.GetUInt8("address_type", 0);
		bond->ediv = record.GetUInt16("ediv", 0);
		if (record.FindData("rand", B_RAW_TYPE, &data, &size) == B_OK
			&& size == 8)
			memcpy(bond->rand, data, size);
		bond->keySize = record.GetUInt8("key_size", 16);
		if (bond->keySize != 16) {
			// pairing takes only 16-byte keys
			LELog(LE_LOG_ERROR, "bonds", "a bond with a %u-byte key is "
				"dropped", bond->keySize);
			ClearBond(*bond);
			delete bond;
			continue;
		}
		bond->secureConnections = record.GetBool("secure_connections", false);
		bond->authenticated = record.GetBool("authenticated", false);
		if (record.FindData("identity", B_RAW_TYPE, &data, &size) == B_OK
			&& size == sizeof(bdaddr_t)) {
			bond->hasIdentity = true;
			memcpy(&bond->identity, data, size);
			bond->identityType = record.GetUInt8("identity_type", 0);
		}
		if (record.FindData("irk", B_RAW_TYPE, &data, &size) == B_OK
			&& size == 16) {
			bond->hasIRK = true;
			memcpy(bond->irk, data, size);
		}
		record.FindMessage("services", &bond->services);
		fBonds.AddItem(bond);
	}
	LELog(LE_LOG_INFO, "bonds", "%" B_PRId32 " LE bonds", fBonds.CountItems());
	return B_OK;
}


bool
LEBonds::Find(const bdaddr_t& address, uint8 type, LEBond& _bond) const
{
	BAutolock locker(fLock);
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		const LEBond* bond = fBonds.ItemAt(i);
		bool found = bdaddrUtils::Compare(bond->address, address)
			|| (bond->hasIdentity
				&& bdaddrUtils::Compare(bond->identity, address));
		// a resolvable private address: random, the top two bits 01
		if (!found && bond->hasIRK && type == 1
			&& (address.b[5] & 0xc0) == 0x40)
			found = LEResolvePrivateAddress(bond->irk, address.b);
		if (found) {
			_bond = *bond;
			return true;
		}
	}
	return false;
}


status_t
LEBonds::Put(const LEBond& bond)
{
	BAutolock saveLocker(fSaveLock);
	BMessage bonds;
	{
		BAutolock locker(fLock);
		int32 index = _IndexOf(bond.address);
		if (index >= 0) {
			ClearBond(*fBonds.ItemAt(index));
			delete fBonds.RemoveItemAt(index);
		}
		LEBond* copy = new(std::nothrow) LEBond(bond);
		if (copy == NULL || !fBonds.AddItem(copy)) {
			delete copy;
			return B_NO_MEMORY;
		}
		_Archive(bonds);
	}
	return _Write(bonds);
}


status_t
LEBonds::SetServices(const bdaddr_t& address, const BMessage& services)
{
	BAutolock saveLocker(fSaveLock);
	BMessage bonds;
	{
		BAutolock locker(fLock);
		int32 index = _IndexOf(address);
		if (index < 0)
			return B_ENTRY_NOT_FOUND;
		fBonds.ItemAt(index)->services = services;
		_Archive(bonds);
	}
	return _Write(bonds);
}


status_t
LEBonds::Remove(const bdaddr_t& address)
{
	BAutolock saveLocker(fSaveLock);
	BMessage bonds;
	{
		BAutolock locker(fLock);
		int32 index = _IndexOf(address);
		if (index < 0)
			return B_ENTRY_NOT_FOUND;
		ClearBond(*fBonds.ItemAt(index));
		delete fBonds.RemoveItemAt(index);
		_Archive(bonds);
	}
	return _Write(bonds);
}


int32
LEBonds::Count() const
{
	BAutolock locker(fLock);
	return fBonds.CountItems();
}


bool
LEBonds::BondAt(int32 index, LEBond& _bond) const
{
	BAutolock locker(fLock);
	const LEBond* bond = fBonds.ItemAt(index);
	if (bond == NULL)
		return false;
	_bond = *bond;
	return true;
}


int32
LEBonds::_IndexOf(const bdaddr_t& address) const
{
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		if (bdaddrUtils::Compare(fBonds.ItemAt(i)->address, address))
			return i;
	}
	return -1;
}


/*!	The bonds as they are kept in the file. Called with fLock held. */
void
LEBonds::_Archive(BMessage& bonds) const
{
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		const LEBond* bond = fBonds.ItemAt(i);
		BMessage record;
		record.AddData("address", B_RAW_TYPE, &bond->address,
			sizeof(bdaddr_t));
		record.AddUInt8("address_type", bond->addressType);
		record.AddData("ltk", B_RAW_TYPE, bond->ltk, sizeof(bond->ltk));
		record.AddUInt16("ediv", bond->ediv);
		record.AddData("rand", B_RAW_TYPE, bond->rand, sizeof(bond->rand));
		record.AddUInt8("key_size", bond->keySize);
		record.AddBool("secure_connections", bond->secureConnections);
		record.AddBool("authenticated", bond->authenticated);
		if (bond->hasIdentity) {
			record.AddData("identity", B_RAW_TYPE, &bond->identity,
				sizeof(bdaddr_t));
			record.AddUInt8("identity_type", bond->identityType);
		}
		if (bond->hasIRK)
			record.AddData("irk", B_RAW_TYPE, bond->irk, sizeof(bond->irk));
		if (!bond->services.IsEmpty())
			record.AddMessage("services", &bond->services);
		bonds.AddMessage("bond", &record);
	}
}


/*!	Written aside, readable by the owner only, and then put in place: the
	keys survive a crash in the middle. The file aside is created anew, so
	that a link put there cannot redirect the keys. Called with fSaveLock
	held, without fLock.
*/
status_t
LEBonds::_Write(const BMessage& bonds)
{
	BPath path;
	status_t status = BondsPath(path);
	if (status != B_OK)
		return status;
	BString temporary(path.Path());
	temporary << ".new";
	unlink(temporary.String());

	ssize_t size = bonds.FlattenedSize();
	char* buffer = size > 0 ? (char*)malloc(size) : NULL;
	if (buffer == NULL)
		status = B_NO_MEMORY;
	if (status == B_OK)
		status = bonds.Flatten(buffer, size);

	BFile file;
	if (status == B_OK) {
		status = file.SetTo(temporary.String(), B_WRITE_ONLY | B_CREATE_FILE
			| B_FAIL_IF_EXISTS);
	}
	if (status == B_OK)
		status = file.SetPermissions(S_IRUSR | S_IWUSR);
	if (status == B_OK) {
		ssize_t written = file.Write(buffer, size);
		if (written != size)
			status = written < 0 ? written : B_IO_ERROR;
	}
	if (status == B_OK)
		status = file.Sync();
	if (status == B_OK) {
		BEntry entry(temporary.String());
		status = entry.Rename(path.Leaf(), true);
	}

	if (buffer != NULL) {
		volatile char* bytes = buffer;
		for (ssize_t i = 0; i < size; i++)
			bytes[i] = 0;
		free(buffer);
	}
	if (status != B_OK) {
		LELog(LE_LOG_ERROR, "bonds", "could not save %s: %s", path.Path(),
			strerror(status));
	}
	return status;
}
