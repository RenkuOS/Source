/*
 * Copyright 2007 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */

#ifndef _BTL2CAP_H_
#define _BTL2CAP_H_

#include <bluetooth/bluetooth.h>

struct sockaddr_l2cap {
	uint8		l2cap_len;		/* total length */
	uint8		l2cap_family;	/* address family */
	uint16		l2cap_psm;		/* PSM (Protocol/Service Multiplexor) */
	bdaddr_t	l2cap_bdaddr;	/* address */
	uint16		l2cap_cid;		/* fixed channel ID (zero = unused) */
		/* Appended, so users of the older, shorter structure stay
		 * layout-compatible. connect() with l2cap_psm == 0 and a nonzero
		 * l2cap_cid binds the socket to the fixed channel l2cap_cid (e.g.
		 * ATT, SMP) on the existing (LE or classic) ACL link to
		 * l2cap_bdaddr: no connection or configuration is exchanged, every
		 * send() is one frame on the channel and every recv() one received
		 * frame. Without a link to the address, connect() fails (ENOTCONN);
		 * a second socket on the same link and channel is refused
		 * (EADDRINUSE). */
};


#endif // _BTL2CAP_H_