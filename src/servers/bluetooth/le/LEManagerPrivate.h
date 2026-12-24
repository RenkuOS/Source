/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LE_MANAGER_PRIVATE_H_
#define _LE_MANAGER_PRIVATE_H_


/*!	What the parts of the LE manager share. */


#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <bluetooth/L2CAP/btL2CAP.h>

#include "LEManager.h"
#include "LELog.h"


#define LOG(level, format, args...) \
	Bluetooth::LELog(level, "manager", format, ##args)


static const bigtime_t kLEConnectTimeout = 10000000;
static const bigtime_t kEncryptTimeout = 10000000;
static const bigtime_t kCancelTimeout = 2000000;
static const bigtime_t kStopTimeout = 35000000;
	// longer than anything a worker waits for: the SMP timeout is 30 s
static const bigtime_t kListenerTimeout = 1000000;
	// a program that asked for news and does not read gets no more
static const bigtime_t kProgramWaitTimeout = 2000000;
	// how long a program's scan or connection waits for the end of the
	// cancelled accept list connection
static const size_t kMaximumPDU = 1024;
//! what is asked of a device for the ATT MTU: one LE packet of 251 bytes
static const uint16 kATTMTU = 247;
//! what a link asks for: 30 to 50 ms, no latency, 5 s supervision; the
//! device may ask for its own afterwards (the kernel accepts it)
static const uint16 kIntervalMin = 0x0018;
static const uint16 kIntervalMax = 0x0028;
static const uint16 kSupervisionTimeout = 0x01f4;
//! accept list scanning of the bonded devices: 60 ms every 1.28 s, little
//! air time next to Wi-Fi
static const uint16 kAutoScanInterval = 0x0800;
static const uint16 kAutoScanWindow = 0x0060;
static const uint8 kNoStatus = 0xff;
static const uint8 kAuthenticationFailure = 0x05;
static const uint8 kRemoteUserTerminated = 0x13;
static const uint8 kUnknownConnection = 0x02;


//! what a worker thread for a link is given
struct ServeJob {
	LEManager*	manager;
	LELink*		link;
	bool		asked;
};


/*!	An LE link of a controller. Its sockets pairs exist while a worker
	serves it: [0] is the worker's end, [1] the dispatcher's.
*/
struct LELink {
								LELink();

			hci_id				hid;
			uint16				handle;
			bdaddr_t			address;
			uint8				addressType;
			uint8				role;

			int					smp[2];
			int					att[2];
			bool				served;
			bool				asked;
				// a Security Request of the device was taken up

			bool				gone;
			uint8				reason;
			bool				encrypting;
			uint8				encryptStatus;
			bool				encrypted;
			sem_id				changed;
				// released at every change of the above

			int32				references;
};


inline
LELink::LELink()
	:
	hid(-1),
	handle(0),
	addressType(0),
	role(0),
	served(false),
	asked(false),
	gone(false),
	reason(0),
	encrypting(false),
	encryptStatus(kNoStatus),
	encrypted(false),
	changed(-1),
	references(1)
{
	memset(&address, 0, sizeof(address));
	smp[0] = smp[1] = att[0] = att[1] = -1;
}


static inline void
CloseEnd(int& descriptor)
{
	if (descriptor >= 0)
		close(descriptor);
	descriptor = -1;
}


static inline void
FillPeer(sockaddr_l2cap_le& peer, const bdaddr_t& address, uint8 type,
	uint16 cid)
{
	memset(&peer, 0, sizeof(peer));
	peer.l2cap_len = sizeof(peer);
	peer.l2cap_family = AF_BLUETOOTH;
	peer.l2cap_bdaddr = address;
	peer.l2cap_cid = cid;
	peer.l2cap_bdaddr_type = (type & 1) != 0
		? L2CAP_BDADDR_LE_RANDOM : L2CAP_BDADDR_LE_PUBLIC;
}


#endif	// _LE_MANAGER_PRIVATE_H_
