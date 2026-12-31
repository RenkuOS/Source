/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _BLUETOOTH_SMP_PAIRING_H_
#define _BLUETOOTH_SMP_PAIRING_H_


#include <Locker.h>
#include <OS.h>

#include <bluetooth/bluetooth.h>


class BondStore;


//!	What the pairing needs of the rest of the server (LocalDeviceImpl).
class SmpDelegate {
public:
	virtual						~SmpDelegate();

	virtual	status_t			IssueCommand(void* command,
									size_t size) = 0;
									// a raw HCI command, header and all
	virtual	status_t			LeConnectionOf(const bdaddr_t& peer,
									uint16& _handle) = 0;
									// the LE ACL link, or an error
};


/*!	LE legacy pairing (SMP, Bluetooth Core 4.0 Vol 3 Part H) as the
	initiator, Just Works only; the keys the peer distributes become the
	LE part of the bond in the BondStore.

	PairAndEncrypt() and EncryptFromBond() block for up to the SMP
	timeout (30 s): call them from a worker thread of the caller, never
	from the thread that feeds the Handle*() events. LE Secure
	Connections is not spoken here: a peer that requires it refuses the
	first phase, which PairAndEncrypt() reports; ECDH would be its own
	extension of _Pair().
*/
class SmpPairing {
public:
								SmpPairing(BondStore* bonds,
									SmpDelegate* delegate,
									const bdaddr_t& localAddress,
									uint8 localAddressType);
								~SmpPairing();

			void				Abort();
									// makes every running and future
									// procedure fail with B_CANCELED,
									// promptly; permanent - the owner calls
									// it right before tearing down
			status_t			PairAndEncrypt(const bdaddr_t& peer,
									uint8 peerAddressType);
									// over CID 0x0006 on the open LE link
			status_t			EncryptFromBond(const bdaddr_t& peer);
									// a later connection, with the kept LTK
			bool				IsBonded(const bdaddr_t& peer) const;
									// whether the bond has an LE part
			status_t			UpdateConnectionParameters(
									const bdaddr_t& peer,
									uint16 intervalMin, uint16 intervalMax,
									uint16 latency, uint16 timeout);
									// LE Connection Update on the open link,
									// through the delegate kept here

			// the events of the controller, fed by its event thread
			void				HandleEncryptionChange(uint16 handle,
									uint8 status, uint8 enabled);
									// call site: the HCI_EVENT_ENCRYPT_CHANGE
									// case of LocalDeviceImpl; feed each one
			void				HandleLongTermKeyRequest(
									const bdaddr_t& peer, uint16 handle,
									uint64 rand, uint16 ediv);
									// call site: the LE Meta dispatch
									// (subevent 0x05), which knows the
									// peer; replies to the controller

private:
			struct Keys;

			status_t			_Pair(int smpSocket, uint16 handle,
									const bdaddr_t& peer,
									uint8 peerAddressType,
									bigtime_t deadline);
			status_t			_ReceiveKeys(int smpSocket,
									uint8 distributed, bigtime_t deadline,
									Keys& keys);
			status_t			_SendPdu(int smpSocket, const void* pdu,
									size_t size);
			status_t			_ReadPdu(int smpSocket, bigtime_t deadline,
									void* buffer, size_t bufferSize,
									ssize_t& _size);
			status_t			_ReadExpected(int smpSocket,
									bigtime_t deadline, uint8 code,
									void* pdu, size_t size);
			void				_SendFailed(int smpSocket, uint8 reason);
			status_t			_StartEncryption(uint16 handle, uint64 rand,
									uint16 ediv, const uint8 key[16],
									bigtime_t deadline);

private:
			BondStore*			fBonds;
			SmpDelegate*		fDelegate;
			bdaddr_t			fLocalAddress;
			uint8				fLocalAddressType;
			BLocker				fProcedureLock;
									// one procedure at a time
			BLocker				fEventLock;
			sem_id				fEncryptionSem;
			uint16				fWaitHandle;
			uint8				fEncryptionStatus;
			bool				fEncryptionEnabled;
			int32				fAborted;
};


#endif	// _BLUETOOTH_SMP_PAIRING_H_
