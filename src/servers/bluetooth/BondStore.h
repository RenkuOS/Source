/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef _BLUETOOTH_BOND_STORE_H_
#define _BLUETOOTH_BOND_STORE_H_


#include <Locker.h>
#include <Message.h>
#include <ObjectList.h>
#include <Path.h>

#include <bluetooth/bluetooth.h>


class KeyVault;


// The kinds of link key, as the Link Key Notification event tells them
enum {
	kLinkKeyCombination				= 0x00,
	kLinkKeyLocalUnit				= 0x01,
	kLinkKeyRemoteUnit				= 0x02,
	kLinkKeyDebugCombination		= 0x03,
	kLinkKeyUnauthenticatedP192		= 0x04,
	kLinkKeyAuthenticatedP192		= 0x05,
	kLinkKeyChangedCombination		= 0x06,
	kLinkKeyUnauthenticatedP256		= 0x07,
	kLinkKeyAuthenticatedP256		= 0x08,
	kLinkKeyUnknown					= 0xff
		// kept by a version that did not keep the kind
};


// A bond without an LE part carries this as its LE address type
static const uint8 kLeAddressNone = 0xff;


/*!	What is kept of a pairing that lasts (a bond): everything but the keys,
	which are in the KeyVault. A dual-mode device may have a BR/EDR part
	(keyType) and an LE part (the le* fields) in the one bond.
*/
struct BondRecord {
								BondRecord();

			bool				IsAuthenticated() const;
				// the key protects from a man in the middle
			bool				IsSecureConnections() const;
				// the key comes from a P-256 pairing

			bdaddr_t			address;
			uint8				keyType;
			uint8				encryptionKeySize;
				// as Read Encryption Key Size gave it; 0 if not read
			bool				pairedByUs;
			int64				created;
			int64				lastUsed;
				// seconds since the epoch

			// the LE (SMP) part; kLeAddressNone when there is none
			uint8				leAddressType;
			uint16				leEdiv;
			uint64				leRand;
			uint8				leKeySize;
			bool				leAuthenticated;
};


/*!	How a pairing went, as the server saw it: for Secure Simple Pairing,
	whether both sides asked for a bond in their IO Capability exchange.
*/
struct PairingContext {
								PairingContext();

			bool				simplePairing;
			uint8				localAuthentication;
			uint8				remoteAuthentication;
				// the Authentication Requirements each side gave;
				// kAuthenticationUnknown if not known
			bool				pairedByUs;
};

static const uint8 kAuthenticationUnknown = 0xff;


/*!	The bonds of one adapter (controller) with the remote devices, and the
	rules of the specification on when a pairing is kept and when a key is
	forgotten, all in one place.

	One store serves an adapter address for as long as the server runs:
	when a controller comes back on the bus (a new LocalDeviceImpl for the
	same address), it takes the same store again, so that two never write
	the same files. It is made once the address of the controller is known
	(Read BD_ADDR), as everything in it belongs to that address.

	All of it may be used from any thread: what it gives out are copies.
	The listener is told of changes after the store let go of its lock.
*/
class BondStore {
public:
			enum PairingResult {
				kBonded,
					// kept, also after a restart
				kTemporary
					// for the connection only: no bond was asked for, or a
					// debug key; forgotten at ConnectionClosed()
			};

			enum Security {
				kSecurityNone,
				kSecurityUnauthenticated,
				kSecurityAuthenticated,
				kSecurityAuthenticatedSecure
			};

			enum Change {
				kBondAdded,
				kBondChanged,
				kBondRemoved
			};

			class Listener {
			public:
				virtual					~Listener();
				virtual	void			BondChanged(const bdaddr_t& adapter,
											const bdaddr_t& remote,
											int32 change) = 0;
			};

								BondStore(const BPath& directory,
									const bdaddr_t& adapter,
									KeyVault* vault);
								~BondStore();

			// the registry of the stores: one per adapter address, shared.
			// Acquire() makes the store (and its FileKeyVault) and loads it,
			// or hands out the one already serving the address; the last
			// Release() flushes and deletes it.
	static	BondStore*			Acquire(const BPath& directory,
									const bdaddr_t& adapter);
	static	void				Release(BondStore* store);

			status_t			Load();
			status_t			Flush();
				// writes what changed without hurry (last use, key size)

			const bdaddr_t&		Adapter() const { return fAdapter; }
			void				SetListener(Listener* listener);

			// the events of the controller
			status_t			KeyForRequest(const bdaddr_t& remote,
									linkkey_t& _key);
			PairingResult		PairingFinished(const bdaddr_t& remote,
									const linkkey_t& key, uint8 keyType,
									const PairingContext& context);
			bool				AuthenticationFailed(const bdaddr_t& remote,
									uint8 status, bool remoteOpened);
				// true if the key was forgotten
			void				ConnectionClosed(const bdaddr_t& remote);
			void				SetEncryptionKeySize(const bdaddr_t& remote,
									uint8 size);
			void				Used(const bdaddr_t& remote);

			// what the clients ask, through the server
			bool				IsBonded(const bdaddr_t& remote) const;
			bool				GetBond(const bdaddr_t& remote,
									BondRecord& _bond) const;
			Security			SecurityOf(const bdaddr_t& remote) const;
			status_t			Remove(const bdaddr_t& remote);
			void				Describe(BMessage& bonds) const;
				// a "bond" message for each, never with the key
			void				LeBondedAddresses(BObjectList<bdaddr_t,
									true>& _addresses) const;
				// of every bond with an LE part: whom a reconnect watches

			// a bond kept by a version before this store
			status_t			Import(const bdaddr_t& remote,
									const linkkey_t& key, uint8 keyType);

			// the LE (SMP) part of a bond — PR4
			status_t			LePairingFinished(const bdaddr_t& remote,
									uint8 addressType, const linkkey_t& key,
									uint16 ediv, uint64 rand, uint8 keySize,
									bool authenticated,
									const linkkey_t* identityKey);
									// identityKey may be NULL
			status_t			LeKeyOf(const bdaddr_t& remote,
									linkkey_t& _key, uint16& _ediv,
									uint64& _rand, uint8& _keySize);

private:
			struct Bond;
			struct TemporaryKey;

			Bond*				_FindBond(const bdaddr_t& remote) const;
			TemporaryKey*		_FindTemporary(const bdaddr_t& remote) const;
			bool				_Forget(const bdaddr_t& remote);
			status_t			_KeepBond(const bdaddr_t& remote,
									const linkkey_t& key, uint8 keyType,
									bool pairedByUs, int32& _change);
			status_t			_Save();
			void				_Notify(const bdaddr_t& remote,
									int32 change);

	static	bool				_AsksForBond(uint8 authentication);
	static	Security			_SecurityOf(uint8 keyType);

private:
	mutable	BLocker				fLock;
			BPath				fPath;
			bdaddr_t			fAdapter;
			KeyVault*			fVault;
			Listener*			fListener;
			BObjectList<Bond, true> fBonds;
			BObjectList<TemporaryKey, true> fTemporaryKeys;
			bool				fDirty;
			int32				fReferences;
			KeyVault*			fOwnedVault;
				// the vault Acquire() made, deleted with the store
};


#endif	// _BLUETOOTH_BOND_STORE_H_
