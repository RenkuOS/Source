/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "BondStore.h"

#include <new>
#include <string.h>
#include <syslog.h>
#include <time.h>

#include <Autolock.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/HCI/btHCI_event.h>

#include "KeyVault.h"
#include "SettingsFile.h"


static const uint32 kMsgBonds = 'btBd';
static const int32 kBondsVersion = 1;


struct BondStore::Bond {
			BondRecord			record;
			BMessage			archive;
				// as it was read: what a later version added stays
};


struct BondStore::TemporaryKey {
			bdaddr_t			address;
			linkkey_t			key;
			uint8				keyType;
};


static int64
now()
{
	return (int64)time(NULL);
}


static BString
address_string(const bdaddr_t& address)
{
	return bdaddrUtils::ToString(address);
}


//	#pragma mark - BondRecord, PairingContext


BondRecord::BondRecord()
	:
	address(bdaddrUtils::NullAddress()),
	keyType(kLinkKeyUnknown),
	encryptionKeySize(0),
	pairedByUs(false),
	created(0),
	lastUsed(0),
	leAddressType(kLeAddressNone),
	leEdiv(0),
	leRand(0),
	leKeySize(0),
	leAuthenticated(false)
{
}


bool
BondRecord::IsAuthenticated() const
{
	return keyType == kLinkKeyAuthenticatedP192
		|| keyType == kLinkKeyAuthenticatedP256;
}


bool
BondRecord::IsSecureConnections() const
{
	return keyType == kLinkKeyUnauthenticatedP256
		|| keyType == kLinkKeyAuthenticatedP256;
}


PairingContext::PairingContext()
	:
	simplePairing(false),
	localAuthentication(kAuthenticationUnknown),
	remoteAuthentication(kAuthenticationUnknown),
	pairedByUs(false)
{
}


//	#pragma mark - BondStore


BondStore::Listener::~Listener()
{
}


BondStore::BondStore(const BPath& directory, const bdaddr_t& adapter,
	KeyVault* vault)
	:
	fLock("bluetooth bonds"),
	fAdapter(adapter),
	fVault(vault),
	fListener(NULL),
	fBonds(10),
	fTemporaryKeys(4),
	fDirty(false),
	fReferences(1),
	fOwnedVault(NULL)
{
	BPath adapterDirectory;
	if (SettingsFile::AdapterDirectory(directory, adapter, adapterDirectory)
			== B_OK) {
		fPath.SetTo(adapterDirectory.Path(), "bonds");
	}
}


BondStore::~BondStore()
{
	Flush();
}


// The registry of the documented contract: one store serves an adapter
// address for as long as anything uses it. The node monitor can announce a
// re-enumerated controller before the old node is gone, so two
// LocalDeviceImpl for the same address can live at once: they must share
// the one store, or the stale one's destructor would rewrite the files
// from stale memory.
static BLocker sBondStores("bond store registry");
static BObjectList<BondStore> sBondStoreList(4);


/*static*/ BondStore*
BondStore::Acquire(const BPath& directory, const bdaddr_t& adapter)
{
	BAutolock locker(sBondStores);

	for (int32 i = 0; i < sBondStoreList.CountItems(); i++) {
		BondStore* store = sBondStoreList.ItemAt(i);
		if (bdaddrUtils::Compare(store->fAdapter, adapter)) {
			store->fReferences++;
			return store;
		}
	}

	FileKeyVault* vault = new(std::nothrow) FileKeyVault(directory);
	if (vault == NULL)
		return NULL;
	BondStore* store = new(std::nothrow) BondStore(directory, adapter, vault);
	if (store == NULL || !sBondStoreList.AddItem(store)) {
		delete store;
		delete vault;
		return NULL;
	}
	store->fOwnedVault = vault;
	store->Load();
	return store;
}


/*static*/ void
BondStore::Release(BondStore* store)
{
	if (store == NULL)
		return;

	BAutolock locker(sBondStores);
	if (--store->fReferences > 0)
		return;

	sBondStoreList.RemoveItem(store);
	KeyVault* vault = store->fOwnedVault;
	delete store;
	delete vault;
}


/*!	Reads the bonds. A bond whose key the vault does not have is dropped;
	a key the vault has for a device with no bond becomes a bond of an
	unknown kind: a key is never thrown away on reading, as the file of the
	bonds may have been put aside as broken.
*/
status_t
BondStore::Load()
{
	BAutolock locker(fLock);
	if (fPath.InitCheck() != B_OK)
		return fPath.InitCheck();

	fBonds.MakeEmpty();
	BMessage file;
	status_t status = SettingsFile::Read(fPath, file);
	if (status != B_OK && status != B_ENTRY_NOT_FOUND
		&& status != B_BAD_DATA) {
		return status;
	}

	BMessage archive;
	for (int32 i = 0; file.FindMessage("bond", i, &archive) == B_OK; i++) {
		const void* address;
		ssize_t size;
		if (archive.FindData("address", B_RAW_TYPE, &address, &size) != B_OK
			|| size != sizeof(bdaddr_t)
			|| _FindBond(*(const bdaddr_t*)address) != NULL) {
			continue;
		}

		Bond* bond = new(std::nothrow) Bond;
		if (bond == NULL)
			return B_NO_MEMORY;
		BondRecord& record = bond->record;
		record.address = *(const bdaddr_t*)address;
		record.keyType = archive.GetUInt8("key type", kLinkKeyUnknown);
		record.encryptionKeySize
			= archive.GetUInt8("encryption key size", 0);
		record.pairedByUs = archive.GetBool("paired by us", false);
		record.created = archive.GetInt64("created", 0);
		record.lastUsed = archive.GetInt64("last used", 0);
		record.leAddressType
			= archive.GetUInt8("le address type", kLeAddressNone);
		record.leEdiv = archive.GetUInt16("le ediv", 0);
		record.leRand = archive.GetUInt64("le rand", 0);
		record.leKeySize = archive.GetUInt8("le key size", 0);
		record.leAuthenticated = archive.GetBool("le authenticated", false);
		bond->archive = archive;

		linkkey_t key;
		if (fVault->Get(fAdapter, record.address, key) != B_OK
			&& (record.leAddressType == kLeAddressNone
				|| fVault->GetNamed(fAdapter, record.address,
					kKeyLeLongTerm, key) != B_OK)) {
			syslog(LOG_WARNING, "bluetooth_server: the key of %s is "
				"missing, the bond is dropped\n",
				address_string(record.address).String());
			delete bond;
			fDirty = true;
			continue;
		}
		fBonds.AddItem(bond);
	}

	BMessage remotes;
	fVault->GetRemotes(fAdapter, remotes);
	const void* address;
	ssize_t size;
	for (int32 i = 0; remotes.FindData("address", B_RAW_TYPE, i, &address,
			&size) == B_OK; i++) {
		if (size != sizeof(bdaddr_t)
			|| _FindBond(*(const bdaddr_t*)address) != NULL) {
			continue;
		}
		Bond* bond = new(std::nothrow) Bond;
		if (bond == NULL)
			return B_NO_MEMORY;
		bond->record.address = *(const bdaddr_t*)address;
		syslog(LOG_NOTICE, "bluetooth_server: a key is kept for %s without "
			"a bond, the bond is made again\n",
			address_string(bond->record.address).String());
		fBonds.AddItem(bond);
		fDirty = true;
	}

	if (fDirty)
		_Save();
	return B_OK;
}


status_t
BondStore::Flush()
{
	BAutolock locker(fLock);
	return fDirty ? _Save() : B_OK;
}


void
BondStore::SetListener(Listener* listener)
{
	BAutolock locker(fLock);
	fListener = listener;
}


/*!	The key for a Link Key Request: that of the connection when it is not
	kept, else that of the bond.
*/
status_t
BondStore::KeyForRequest(const bdaddr_t& remote, linkkey_t& _key)
{
	BAutolock locker(fLock);
	TemporaryKey* temporary = _FindTemporary(remote);
	if (temporary != NULL) {
		_key = temporary->key;
		return B_OK;
	}
	if (_FindBond(remote) == NULL)
		return B_ENTRY_NOT_FOUND;
	return fVault->Get(fAdapter, remote, _key);
}


/*!	A Link Key Notification. The key is kept as a bond unless it is a debug
	key, or a simple pairing where one side asked for no bond: then it
	serves the connection only, and a bond kept before goes, as its key is
	no longer the device's. A changed combination key replaces the key of
	the bond or of the connection, and keeps the kind it replaces.
*/
BondStore::PairingResult
BondStore::PairingFinished(const bdaddr_t& remote, const linkkey_t& key,
	uint8 keyType, const PairingContext& context)
{
	int32 change = -1;
	PairingResult result = kTemporary;
	{
		BAutolock locker(fLock);
		Bond* bond = _FindBond(remote);
		TemporaryKey* temporary = _FindTemporary(remote);

		bool keep;
		bool changedKey = keyType == kLinkKeyChangedCombination
			&& (bond != NULL || temporary != NULL);
		if (changedKey) {
			// the key of a bond stays that of a bond, the key of the
			// connection that of the connection
			keep = temporary == NULL;
			keyType = keep ? bond->record.keyType : temporary->keyType;
		} else {
			if (keyType == kLinkKeyChangedCombination)
				keyType = kLinkKeyCombination;
			keep = keyType != kLinkKeyDebugCombination
				&& (!context.simplePairing
					|| (_AsksForBond(context.localAuthentication)
						&& _AsksForBond(context.remoteAuthentication)));
		}

		bool pairedByUs = changedKey && keep
			? bond->record.pairedByUs : context.pairedByUs;

		if (keep && _KeepBond(remote, key, keyType, pairedByUs, change)
				== B_OK) {
			if (temporary != NULL)
				fTemporaryKeys.RemoveItem(temporary, true);
			result = kBonded;
		} else {
			if (bond != NULL) {
				// the device has another key now, which is not kept
				fVault->Remove(fAdapter, remote);
				fBonds.RemoveItem(bond, true);
				_Save();
				change = kBondRemoved;
			}
			if (temporary == NULL) {
				temporary = new(std::nothrow) TemporaryKey;
				if (temporary != NULL && !fTemporaryKeys.AddItem(temporary)) {
					delete temporary;
					temporary = NULL;
				}
			}
			if (temporary != NULL) {
				temporary->address = remote;
				temporary->key = key;
				temporary->keyType = keyType;
			}
			syslog(LOG_INFO, "bluetooth_server: the key of %s serves this "
				"connection only\n", address_string(remote).String());
		}
	}

	if (change >= 0)
		_Notify(remote, change);
	return result;
}


/*!	An authentication failed, or a link went away for it. "PIN or Key
	Missing" says the device no longer has the key. "Authentication
	Failure" says so only on a link the device opened itself; on a link we
	opened, it is also how a device refuses to be called (a Google Home
	does), and the key is good.
*/
bool
BondStore::AuthenticationFailed(const bdaddr_t& remote, uint8 status,
	bool remoteOpened)
{
	bool forget = status == BT_PIN_OR_KEY_MISSING
		|| (status == BT_AUTHENTICATION_FAILURE && remoteOpened);

	bool hadBond;
	{
		BAutolock locker(fLock);
		hadBond = _FindBond(remote) != NULL;
		if (!forget) {
			if (hadBond && status == BT_AUTHENTICATION_FAILURE) {
				syslog(LOG_NOTICE, "bluetooth_server: %s refused our call, "
					"its key is kept\n", address_string(remote).String());
			}
			return false;
		}
		if (!_Forget(remote))
			return false;
		syslog(LOG_NOTICE, "bluetooth_server: %s refused its key (%#x), it "
			"pairs again next time\n", address_string(remote).String(),
			status);
	}

	if (hadBond)
		_Notify(remote, kBondRemoved);
	return true;
}


void
BondStore::ConnectionClosed(const bdaddr_t& remote)
{
	BAutolock locker(fLock);
	TemporaryKey* temporary = _FindTemporary(remote);
	if (temporary != NULL)
		fTemporaryKeys.RemoveItem(temporary, true);
}


void
BondStore::SetEncryptionKeySize(const bdaddr_t& remote, uint8 size)
{
	BAutolock locker(fLock);
	Bond* bond = _FindBond(remote);
	if (bond != NULL && bond->record.encryptionKeySize != size) {
		bond->record.encryptionKeySize = size;
		fDirty = true;
	}
}


void
BondStore::Used(const bdaddr_t& remote)
{
	BAutolock locker(fLock);
	Bond* bond = _FindBond(remote);
	if (bond != NULL) {
		bond->record.lastUsed = now();
		fDirty = true;
	}
}


bool
BondStore::IsBonded(const bdaddr_t& remote) const
{
	BAutolock locker(fLock);
	return _FindBond(remote) != NULL;
}


bool
BondStore::GetBond(const bdaddr_t& remote, BondRecord& _bond) const
{
	BAutolock locker(fLock);
	Bond* bond = _FindBond(remote);
	if (bond == NULL)
		return false;
	_bond = bond->record;
	return true;
}


BondStore::Security
BondStore::SecurityOf(const bdaddr_t& remote) const
{
	BAutolock locker(fLock);
	TemporaryKey* temporary = _FindTemporary(remote);
	if (temporary != NULL)
		return _SecurityOf(temporary->keyType);
	Bond* bond = _FindBond(remote);
	return bond != NULL ? _SecurityOf(bond->record.keyType) : kSecurityNone;
}


/*!	The user removed the device: its bond and its key go. */
status_t
BondStore::Remove(const bdaddr_t& remote)
{
	{
		BAutolock locker(fLock);
		if (_FindBond(remote) == NULL && _FindTemporary(remote) == NULL)
			return B_ENTRY_NOT_FOUND;
		_Forget(remote);
	}
	_Notify(remote, kBondRemoved);
	return B_OK;
}


void
BondStore::Describe(BMessage& bonds) const
{
	BAutolock locker(fLock);
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		const BondRecord& record = fBonds.ItemAt(i)->record;
		BMessage bond;
		bond.AddData("address", B_RAW_TYPE, &record.address,
			sizeof(bdaddr_t));
		bond.AddUInt8("key type", record.keyType);
		bond.AddBool("authenticated", record.IsAuthenticated());
		bond.AddBool("secure connections", record.IsSecureConnections());
		bond.AddUInt8("encryption key size", record.encryptionKeySize);
		bond.AddBool("paired by us", record.pairedByUs);
		bond.AddInt64("created", record.created);
		bond.AddInt64("last used", record.lastUsed);
		if (record.leAddressType != kLeAddressNone)
			bond.AddUInt8("le address type", record.leAddressType);
		bonds.AddMessage("bond", &bond);
	}
}


/*!	The addresses of the bonds that have an LE part: the devices a
	reconnect watch waits for. Copies, like everything the store gives out.
*/
void
BondStore::LeBondedAddresses(BObjectList<bdaddr_t, true>& _addresses) const
{
	BAutolock locker(fLock);
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		const BondRecord& record = fBonds.ItemAt(i)->record;
		if (record.leAddressType == kLeAddressNone)
			continue;
		bdaddr_t* address = new(std::nothrow) bdaddr_t(record.address);
		if (address != NULL && !_addresses.AddItem(address))
			delete address;
	}
}


status_t
BondStore::Import(const bdaddr_t& remote, const linkkey_t& key,
	uint8 keyType)
{
	int32 change = -1;
	status_t status;
	{
		BAutolock locker(fLock);
		status = _KeepBond(remote, key, keyType, false, change);
	}
	if (change >= 0)
		_Notify(remote, change);
	return status;
}


//	#pragma mark - LE (SMP) bonds


/*!	An LE pairing ended with the peer's keys distributed: they become
	the LE part of the bond, \a key being the peer's LTK.
*/
status_t
BondStore::LePairingFinished(const bdaddr_t& remote, uint8 addressType,
	const linkkey_t& key, uint16 ediv, uint64 rand, uint8 keySize,
	bool authenticated, const linkkey_t* identityKey)
{
	int32 change = -1;
	status_t status;
	{
		BAutolock locker(fLock);
		status = fVault->PutNamed(fAdapter, remote, kKeyLeLongTerm, key);
		if (status != B_OK)
			return status;
		if (identityKey != NULL) {
			fVault->PutNamed(fAdapter, remote, kKeyLeIdentity,
				*identityKey);	// losing an IRK loses no bond
		}

		Bond* bond = _FindBond(remote);
		if (bond == NULL) {
			bond = new(std::nothrow) Bond;
			if (bond == NULL || !fBonds.AddItem(bond)) {
				delete bond;
				return B_NO_MEMORY;
			}
			bond->record.address = remote;
			bond->record.created = now();
			bond->record.pairedByUs = true;	// SMP here: we started it
			change = kBondAdded;
		} else
			change = kBondChanged;

		BondRecord& record = bond->record;
		record.leAddressType = addressType;
		record.leEdiv = ediv;
		record.leRand = rand;
		record.leKeySize = keySize;
		record.leAuthenticated = authenticated;
		record.lastUsed = now();
		status = _Save();
	}
	if (change >= 0)
		_Notify(remote, change);
	return status;
}


status_t
BondStore::LeKeyOf(const bdaddr_t& remote, linkkey_t& _key, uint16& _ediv,
	uint64& _rand, uint8& _keySize)
{
	BAutolock locker(fLock);
	Bond* bond = _FindBond(remote);
	if (bond == NULL || bond->record.leAddressType == kLeAddressNone)
		return B_ENTRY_NOT_FOUND;
	status_t status = fVault->GetNamed(fAdapter, remote, kKeyLeLongTerm,
		_key);
	if (status != B_OK)
		return status;
	_ediv = bond->record.leEdiv;
	_rand = bond->record.leRand;
	_keySize = bond->record.leKeySize;
	bond->record.lastUsed = now();
	fDirty = true;
	return B_OK;
}


BondStore::Bond*
BondStore::_FindBond(const bdaddr_t& remote) const
{
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		Bond* bond = fBonds.ItemAt(i);
		if (bdaddrUtils::Compare(bond->record.address, remote))
			return bond;
	}
	return NULL;
}


BondStore::TemporaryKey*
BondStore::_FindTemporary(const bdaddr_t& remote) const
{
	for (int32 i = 0; i < fTemporaryKeys.CountItems(); i++) {
		TemporaryKey* temporary = fTemporaryKeys.ItemAt(i);
		if (bdaddrUtils::Compare(temporary->address, remote))
			return temporary;
	}
	return NULL;
}


/*!	Drops the bond and the key of \a remote. The lock is held. */
bool
BondStore::_Forget(const bdaddr_t& remote)
{
	bool forgotten = false;
	TemporaryKey* temporary = _FindTemporary(remote);
	if (temporary != NULL) {
		fTemporaryKeys.RemoveItem(temporary, true);
		forgotten = true;
	}
	Bond* bond = _FindBond(remote);
	if (bond != NULL) {
		fVault->Remove(fAdapter, remote);
		fBonds.RemoveItem(bond, true);
		_Save();
		forgotten = true;
	}
	return forgotten;
}


/*!	Keeps \a key in the vault and the bond with it, and writes the bonds.
	The lock is held.
*/
status_t
BondStore::_KeepBond(const bdaddr_t& remote, const linkkey_t& key,
	uint8 keyType, bool pairedByUs, int32& _change)
{
	status_t status = fVault->Put(fAdapter, remote, key);
	if (status != B_OK) {
		syslog(LOG_ERR, "bluetooth_server: the key of %s could not be kept: "
			"%s\n", address_string(remote).String(), strerror(status));
		return status;
	}

	Bond* bond = _FindBond(remote);
	if (bond == NULL) {
		bond = new(std::nothrow) Bond;
		if (bond == NULL || !fBonds.AddItem(bond)) {
			delete bond;
			fVault->Remove(fAdapter, remote);
			return B_NO_MEMORY;
		}
		bond->record.address = remote;
		bond->record.created = now();
		_change = kBondAdded;
	} else
		_change = kBondChanged;

	BondRecord& record = bond->record;
	if (record.keyType != keyType)
		record.encryptionKeySize = 0;
	record.keyType = keyType;
	record.pairedByUs = pairedByUs;
	record.lastUsed = now();
	return _Save();
}


/*!	Writes the bonds, without their keys. The lock is held. */
status_t
BondStore::_Save()
{
	BMessage file(kMsgBonds);
	file.AddInt32("version", kBondsVersion);
	for (int32 i = 0; i < fBonds.CountItems(); i++) {
		Bond* bond = fBonds.ItemAt(i);
		const BondRecord& record = bond->record;
		BMessage& archive = bond->archive;
		archive.RemoveName("address");
		archive.RemoveName("key type");
		archive.RemoveName("encryption key size");
		archive.RemoveName("paired by us");
		archive.RemoveName("created");
		archive.RemoveName("last used");
		archive.RemoveName("le address type");
		archive.RemoveName("le ediv");
		archive.RemoveName("le rand");
		archive.RemoveName("le key size");
		archive.RemoveName("le authenticated");
		archive.AddData("address", B_RAW_TYPE, &record.address,
			sizeof(bdaddr_t));
		archive.AddUInt8("key type", record.keyType);
		archive.AddUInt8("encryption key size", record.encryptionKeySize);
		archive.AddBool("paired by us", record.pairedByUs);
		archive.AddInt64("created", record.created);
		archive.AddInt64("last used", record.lastUsed);
		if (record.leAddressType != kLeAddressNone) {
			// a bond without an LE part keeps its file as it was
			archive.AddUInt8("le address type", record.leAddressType);
			archive.AddUInt16("le ediv", record.leEdiv);
			archive.AddUInt64("le rand", record.leRand);
			archive.AddUInt8("le key size", record.leKeySize);
			archive.AddBool("le authenticated", record.leAuthenticated);
		}
		file.AddMessage("bond", &archive);
	}

	status_t status = SettingsFile::Write(fPath, file,
		S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
	if (status == B_OK)
		fDirty = false;
	return status;
}


void
BondStore::_Notify(const bdaddr_t& remote, int32 change)
{
	Listener* listener;
	{
		BAutolock locker(fLock);
		listener = fListener;
	}
	if (listener != NULL)
		listener->BondChanged(fAdapter, remote, change);
}


/*!	Whether the Authentication Requirements of a side ask for a bond
	(Dedicated or General Bonding). Unknown requirements count as asking:
	a legacy pairing has none, and is kept.
*/
/*static*/ bool
BondStore::_AsksForBond(uint8 authentication)
{
	if (authentication == kAuthenticationUnknown)
		return true;
	return authentication >= HCI_AUTH_REQ_NO_MITM_DEDICATED_BOND
		&& authentication <= HCI_AUTH_REQ_MITM_GENERAL_BOND;
}


/*static*/ BondStore::Security
BondStore::_SecurityOf(uint8 keyType)
{
	switch (keyType) {
		case kLinkKeyAuthenticatedP256:
			return kSecurityAuthenticatedSecure;
		case kLinkKeyAuthenticatedP192:
			return kSecurityAuthenticated;
		default:
			return kSecurityUnauthenticated;
	}
}
