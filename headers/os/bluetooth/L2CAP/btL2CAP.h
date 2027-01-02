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
};


/* Bluetooth Low Energy: the fixed channels of an LE link (Core 5.4, Vol 3,
 * Part A, 2.1). An L2CAP socket bound to a sockaddr_l2cap_le with
 * l2cap_cid L2CAP_CID_ATT or L2CAP_CID_SMP and BDADDR_ANY (root only, one
 * socket per channel) receives every PDU of that channel from every LE link,
 * with recvfrom() giving the link's address, and sends one PDU on the link
 * sendto() names. l2cap_mode then tells whether the link was encrypted when
 * the PDU came (L2CAP_FIXED_ENCRYPTED): the program cannot tell from the
 * events, which reach it on another way. The layout is that of R5's R5BluetoothLE.h (Copyright
 * 2026 R5OS Contributors, MIT), which also uses it for LE credit-based
 * channels (l2cap_psm, l2cap_mode). */
#define L2CAP_CID_ATT				0x0004
#define L2CAP_CID_LE_SIGNALING		0x0005
#define L2CAP_CID_SMP				0x0006

/* l2cap_bdaddr_type */
#define L2CAP_BDADDR_BREDR			0x00
#define L2CAP_BDADDR_LE_PUBLIC		0x01
#define L2CAP_BDADDR_LE_RANDOM		0x02

struct sockaddr_l2cap_le {
	uint8		l2cap_len;			/* sizeof(struct sockaddr_l2cap_le) */
	uint8		l2cap_family;		/* AF_BLUETOOTH */
	uint16		l2cap_psm;			/* 0 for a fixed channel */
	bdaddr_t	l2cap_bdaddr;
	uint16		l2cap_cid;			/* the fixed channel */
	uint8		l2cap_bdaddr_type;	/* L2CAP_BDADDR_* */
	uint8		l2cap_mode;			/* 0, or L2CAP_FIXED_* from recvfrom() */
};

/* l2cap_mode of a PDU received on a fixed channel */
#define L2CAP_FIXED_ENCRYPTED		0x80


#endif // _BTL2CAP_H_