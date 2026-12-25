/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LE_MANAGER_H_
#define _LE_MANAGER_H_


#include <List.h>
#include <Locker.h>
#include <Message.h>
#include <Messenger.h>
#include <ObjectList.h>
#include <OS.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_event.h>

#include "LEBonds.h"


struct LELink;
namespace Bluetooth { struct LESMPResult; }


// to the looper: a program's command that waited for the controller may go
// ("hci_id" int32, "generation" int32, "timed_out" bool)
static const uint32 kMsgLEControllerFree = 'leFr';


/*!	The LE links of bluetooth_server: pairing (SMP over the fixed channel
	6), the bonds, encrypting the link again when a bonded device comes
	back, and what runs on a secured link.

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
			bool				Stop();
				// false when a worker did not end: then it must not be
				// deleted

	// from the event thread, with the server's devices lock held: these
	// never wait
			void				ControllerReady(hci_id hid);
			void				ControllerGone(hci_id hid);
			void				HandleEvent(hci_id hid,
									const struct hci_event_header* event);

	// from the looper, around a raw HCI command of a program: a scan or a
	// connection of its own needs the controller, so the connection to the
	// bonded devices waits meanwhile. Never waits: when Before...() returns
	// true, the command is held until kMsgLEControllerFree, and
	// ControllerFree() says whether it may go now
			bool				BeforeProgramCommand(hci_id hid,
									const uint8* command, size_t size);
			void				AfterProgramCommand(hci_id hid,
									const uint8* command, size_t size,
									status_t sent);
			bool				ControllerFree(int32 generation,
									bool timedOut);

	// from the looper
			void				Pair(BMessage* request);
				// takes the (detached) request
			void				ConfirmationReply(int32 id, bool accept);
				// the answer to the question id (Confirm())

	// for the workers
			bool				Confirm(hci_id hid, const bdaddr_t& address,
									uint32 value, bool showCode,
									const char* question, bigtime_t deadline);

private:
	static	status_t			_DispatcherThread(void* data);
			void				_Dispatch();
			void				_ReadFixed(int descriptor, uint16 cid);
			void				_Unserved(LELink* link, uint16 cid,
									const uint8* pdu, size_t length);
			void				_WakeUp();

	static	status_t			_PairThread(void* data);
	static	status_t			_ServeThread(void* data);
			status_t			_Pair(BMessage* request);
			status_t			_PairForDevice(LELink* link);
			status_t			_Secure(LELink* link,
									const Bluetooth::LESMPResult& outcome,
									bool& _bonded);
			status_t			_ReceiveKeys(LELink* link, uint8 keys,
									LEBond& bond);
			status_t			_Connect(hci_id hid, const bdaddr_t& address,
									uint8 type, LELink** _link);
			void				_Serve(LELink* link, bool asked);
			status_t			_Encrypt(LELink* link, const uint8 ltk[16],
									uint16 ediv, const uint8 rand[8]);
			status_t			_SecureWithBond(LELink* link);
			void				_RunLink(LELink* link,
									const BMessenger* listener,
									bigtime_t reportUntil, BMessage* result);
			void				_StartWorker(LELink* link, bool asked,
									const char* name);
			bool				_AddWorker(thread_id thread);
			void				_WorkerDone();

			status_t			_Attach(LELink* link);
			void				_Release(LELink* link);
			LELink*				_FindLink(hci_id hid, uint16 handle);
			LELink*				_FindLink(const bdaddr_t& address);
			void				_LinkUp(hci_id hid, const uint8* complete,
									bool enhanced);
			void				_LinkDown(hci_id hid, uint16 handle,
									uint8 reason);

			void				_StartAutoConnect(hci_id hid);
			void				_RefreshAutoConnect(hci_id hid);
			void				_PauseAutoConnect(hci_id hid);
			void				_ResumeAutoConnect(hci_id hid);
			void				_CancelInitiating(hci_id hid);
			void				_ForgetPrograms();
			void				_InitiatingEnded();
			status_t			_Command(hci_id hid, uint16 opcode,
									const void* parameters, uint8 length);
			bool				_LocalAddress(hci_id hid, bdaddr_t& _address);

private:
			BLocker				fLock;
			LEBonds				fBonds;
			BObjectList<LELink>	fLinks;

			int					fATTSocket;
			int					fSMPSocket;
			int					fWakeUp[2];
			thread_id			fDispatcher;
			bool				fQuitting;
			bool				fStopped;

			// one connection attempt at a time on a controller
			hci_id				fConnectingHid;
			bdaddr_t			fConnectingAddress;
			sem_id				fConnected;
			LELink*				fConnectedLink;
			uint8				fConnectStatus;
			bool				fConnectIssued;
				// our LE Create Connection is out
			bool				fInitiating;
				// the controller has an LE Create Connection pending, as
				// its events tell (Command Status, LE Connection Complete)
			bool				fAutoConnecting;
				// the pending one is the accept list connection of the
				// bonded devices
			bool				fRestartAutoConnect;
				// started again once its cancel completes, with the bonds
				// as they are then
			int32				fAutoConnectPauses;
				// what needs the controller without it meanwhile: a scan or
				// a connection of a program, a pairing
			bool				fProgramScanning;
			bool				fProgramConnecting;
			bool				fProgramWaiting;
				// a program's command waits for the end of the cancelled
				// accept list connection
			hci_id				fProgramWaitingHid;
			int32				fProgramWaitGeneration;

			struct Controller {
				hci_id			hid;
				bdaddr_t		address;
				bool			addressKnown;
			};
			BObjectList<Controller> fControllers;

			// a question to the user, answered by its window
			struct Question {
				int32			id;
				sem_id			answered;
				bool			accept;
			};
			BObjectList<Question> fQuestions;
			int32				fNextQuestion;

			BList				fWorkers;
				// the thread_ids of the threads serving links
};


#endif	// _LE_MANAGER_H_
