/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LE_BONDS_H_
#define _LE_BONDS_H_


#include <Locker.h>
#include <Message.h>
#include <ObjectList.h>

#include <bluetooth/bluetooth.h>


/*!	What is kept of an LE pairing that lasts (Core 5.4, Vol 3, Part H,
	3.6): the key the link is encrypted with on the next connection, and
	the identity of the device, by which it is known again.
*/
struct LEBond {
								LEBond();

			bdaddr_t			address;
			uint8				addressType;
				// as the device connected (HCI: public 0, random 1)
			bool				hasIdentity;
			bdaddr_t			identity;
			uint8				identityType;
			bool				hasIRK;
			uint8				irk[16];
				// resolves the device's resolvable private addresses

			uint8				ltk[16];
			uint16				ediv;
			uint8				rand[8];
				// zero for a Secure Connections key
			uint8				keySize;
			bool				secureConnections;
			bool				authenticated;
				// paired with MITM protection

			BMessage			services;
				// what is known of the device's GATT services, so that a
				// reconnection does not discover them again (P4)
};


/*!	The LE bonds of the server, kept in Bluetooth_LE_bonds beside the BR/EDR
	link keys (Bluetooth_paired_devices) in the user's settings, readable by
	the owner only. All methods may be called from any thread; what they
	give out are copies. The file is written outside the lock Find() takes,
	so the event thread never waits for the disk.
*/
class LEBonds {
public:
								LEBonds();
								~LEBonds();

			status_t			Load();

			// the bond of a device that connects with \a address: stored
			// under it, under its identity, or resolved with its IRK
			bool				Find(const bdaddr_t& address, uint8 type,
									LEBond& _bond) const;
			status_t			Put(const LEBond& bond);
			status_t			SetServices(const bdaddr_t& address,
									const BMessage& services);
			status_t			Remove(const bdaddr_t& address);

			int32				Count() const;
			bool				BondAt(int32 index, LEBond& _bond) const;

private:
			int32				_IndexOf(const bdaddr_t& address) const;
			void				_Archive(BMessage& bonds) const;
			status_t			_Write(const BMessage& bonds);

	mutable	BLocker				fLock;
				// the list
			BLocker				fSaveLock;
				// taken before fLock by what changes the list, and held
				// until the file is written: the writes come in order
			BObjectList<LEBond>	fBonds;
};


#endif	// _LE_BONDS_H_
