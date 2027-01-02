/*
 * Copyright 2005, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler
 */
#ifndef _LINK_MESSAGE_H_
#define _LINK_MESSAGE_H_


#include <OS.h>
#include <SupportDefs.h>


static const int32 kLinkCode = '_PTL';

static const size_t kInitialBufferSize = 2048;
static const size_t kMaxBufferSize = 65536;
	// anything beyond that should be sent with a different mechanism

struct message_header {
	int32	size;
	uint32	code;
	uint32	flags;
};

static const uint32 kNeedsReply = 0x01;

static const bigtime_t kLinkCheckInterval = 1000000;
	// how often to check whether the target of a link still exists while
	// waiting for it


/*!	Returns whether nobody will ever answer messages sent to \a port.
	app_server makes its clients the owner of the port an application sends its
	messages to, so that port survives app_server, and only \a team tells. The
	port is deleted then, so that nobody else waits for it in vain.
	\param team The team that reads from the port, or -1 if it owns the port.
*/
static inline bool
is_link_target_gone(port_id port, team_id team)
{
	port_info portInfo;
	if (get_port_info(port, &portInfo) != B_OK)
		return true;

	team_info teamInfo;
	if (team < 0 || get_team_info(team, &teamInfo) == B_OK)
		return false;

	delete_port(port);
	return true;
}

#endif	/* _LINK_MESSAGE_H_ */
