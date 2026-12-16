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


/*!	The name of a transport add-on is what printers store to find it again.
	It is shown like other add-on and application names: translated as a
	system name, if the user wants system names translated.
*/
BString
TransportLabel(const BString& transport)
{
	// the bundled ones, for the catalog
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("HP JetDirect");
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("IPP");
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("LPR");
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("Parallel Port");
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("Print To File");
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("Serial Port");
	B_TRANSLATE_MARK_SYSTEM_NAME_VOID("USB Port");

	return B_TRANSLATE_NOCOLLECT_SYSTEM_NAME(transport.String());
}
