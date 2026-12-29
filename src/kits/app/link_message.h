/*
 * Copyright 2005, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler
 */
#ifndef _LINK_MESSAGE_H_
#define _LINK_MESSAGE_H_


#include <SupportDefs.h>


static const int32 kLinkCode = '_PTL';

static const size_t kInitialBufferSize = 2048;
static const size_t kMaxBufferSize = 65536;
	// a single item of that size or more is sent in an area
static const size_t kMaxMessageSize = 4 * kMaxBufferSize;
	// the largest message the kernel accepts for a port

struct message_header {
	int32	size;
	uint32	code;
	uint32	flags;
};

static const uint32 kNeedsReply = 0x01;

// If items were sent in areas, the flags also contain the number of areas, and
// where in the message their IDs start. With this, the receiver can delete the
// areas of a message it didn't read. Only IDs that directly follow each other
// are covered. Older senders leave these bits 0, older receivers ignore them.
static const uint32 kAreaCountShift = 1;
static const uint32 kAreaCountMask = 0x7f;
static const uint32 kAreaOffsetShift = 8;

#endif	/* _LINK_MESSAGE_H_ */
