/*
 * Copyright 2015 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, <axeld@pinc-software.de>
 */


#include "IPAddressControl.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <String.h>


static const uint32 kMsgModified = 'txmd';


IPAddressControl::IPAddressControl(int family, const char* label,
	const char* name)
	:
	BTextControl(name, label, "", NULL),
	fFamily(family),
	fAllowEmpty(true)
{
	SetModificationMessage(new BMessage(kMsgModified));
}


IPAddressControl::~IPAddressControl()
{
}


bool
IPAddressControl::AllowEmpty() const
{
	return fAllowEmpty;
}


void
IPAddressControl::SetAllowEmpty(bool empty)
{
	fAllowEmpty = empty;
}


/*!	Returns whether \a text is a complete numeric address of the \a family, or
	of either family for AF_UNSPEC. Unlike BNetworkAddress, this accepts neither
	a port, nor a short form like "1.1". The zone of an IPv6 address, as in
	"fe80::1%zone", is only accepted for AF_UNSPEC, as used for DNS servers.
*/
/*static*/ bool
IPAddressControl::IsValidAddress(int family, const char* text)
{
	BString address(text);
	address.Trim();

	in6_addr buffer;
	if (family != AF_INET6 && inet_pton(AF_INET, address, &buffer) == 1)
		return true;
	if (family == AF_INET)
		return false;

	if (family == AF_UNSPEC) {
		int32 zone = address.FindFirst('%');
		if (zone >= 0 && zone < address.Length() - 1)
			address.Truncate(zone);
	}

	return inet_pton(AF_INET6, address, &buffer) == 1;
}


void
IPAddressControl::AttachedToWindow()
{
	BTextControl::AttachedToWindow();
	SetTarget(this);
	_UpdateMark();
}


void
IPAddressControl::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgModified:
			_UpdateMark();
			break;

		default:
			BTextControl::MessageReceived(message);
			break;
	}
}


void
IPAddressControl::_UpdateMark()
{
	if (TextLength() == 0) {
		MarkAsInvalid(!fAllowEmpty);
		return;
	}

	MarkAsInvalid(!IsValidAddress(fFamily, Text()));
}
