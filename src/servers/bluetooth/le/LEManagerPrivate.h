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


static const size_t kMaximumPDU = 1024;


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

			bool				gone;
			uint8				reason;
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
	gone(false),
	reason(0),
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
