/*
 * Copyright 2001-2016, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Pfeiffer
 */


#include "Globals.h"

#include <stdio.h>

#include <Catalog.h>
#include <Roster.h>

#include "pr_server.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Globals"


BString
ActivePrinterName()
{
	BMessenger msgr;
	if (GetPrinterServerMessenger(msgr) != B_OK)
		return BString();

	BMessage getNameOfActivePrinter(B_GET_PROPERTY);
	getNameOfActivePrinter.AddSpecifier("ActivePrinter");

	BMessage reply;
	msgr.SendMessage(&getNameOfActivePrinter, &reply);

	BString activePrinterName;
	reply.FindString("result", &activePrinterName);

	return activePrinterName;
}


status_t
GetPrinterServerMessenger(BMessenger& msgr)
{
	msgr = BMessenger(PSRV_SIGNATURE_TYPE);
	return msgr.IsValid() ? B_OK : B_ERROR;
}


/*!	The name of a transport add-on is what printers store to find it again,
	so it stays as it is; this is the name shown for it.
*/
BString
TransportLabel(const BString& transport)
{
	if (transport == "Print To File")
		return B_TRANSLATE("Print to file");
	if (transport == "USB Port")
		return B_TRANSLATE("USB port");
	if (transport == "Serial Port")
		return B_TRANSLATE("Serial port");
	if (transport == "Parallel Port")
		return B_TRANSLATE("Parallel port");

	return transport;
}
