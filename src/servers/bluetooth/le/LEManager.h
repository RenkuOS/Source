/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LE_MANAGER_H_
#define _LE_MANAGER_H_


#include <Locker.h>
#include <ObjectList.h>
#include <OS.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_event.h>


struct LELink;


/*!	The LE links of bluetooth_server.

	The kernel gives the fixed channels of all LE links to one socket each
	(ATT and SMP, <bluetooth/L2CAP/btL2CAP.h>). A thread here reads them and
	hands every link that is being served a socket pair of its own for each
	channel, so that the SMP initiator and the ATT client talk to one device
	over a connected socket, as they were written for (air/OS's). What comes
	for a link nobody serves gets the answer the specification asks for.

	The design follows R5's LEManager (r5os c3a8499f30,
	distro/bluetooth/server): the server owns the fixed channels, pairs as
	the central, keeps the bonds, and reconnects bonded devices from the
	controller's accept list.
*/
class LEManager {
public:
								LEManager();
								~LEManager();

	static	LEManager*			Default();

			status_t			Start();
			void				Stop();

	// from the event thread, with the server's devices lock held: these
	// never wait
			void				ControllerGone(hci_id hid);
			void				HandleEvent(hci_id hid,
									const struct hci_event_header* event);

private:
	static	status_t			_DispatcherThread(void* data);
			void				_Dispatch();
			void				_ReadFixed(int descriptor, uint16 cid);
			void				_Unserved(LELink* link, uint16 cid,
									const uint8* pdu, size_t length);
			void				_WakeUp();

			void				_Release(LELink* link);
			LELink*				_FindLink(hci_id hid, uint16 handle);
			LELink*				_FindLink(const bdaddr_t& address);
			void				_LinkUp(hci_id hid, const uint8* complete,
									bool enhanced);
			void				_LinkDown(hci_id hid, uint16 handle,
									uint8 reason);

private:
			BLocker				fLock;
			BObjectList<LELink>	fLinks;

			int					fATTSocket;
			int					fSMPSocket;
			int					fWakeUp[2];
			thread_id			fDispatcher;
			bool				fQuitting;
};


#endif	// _LE_MANAGER_H_
