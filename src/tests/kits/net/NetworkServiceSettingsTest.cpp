/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BNetworkServiceSettings must read the "disabled" field of a service's
	settings message, so net_server does not start a service that is set to
	"disabled true", and so the setting survives a load and save.
*/


#include <stdio.h>

#include <Message.h>
#include <NetworkSettings.h>


using BNetworkKit::BNetworkServiceSettings;


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static BMessage
service_message(const char* disabled)
{
	BMessage message;
	message.AddString("name", "telnet");
	message.AddString("launch", "/bin/login");
	BMessage address;
	address.AddString("family", "inet");
	address.AddString("protocol", "tcp");
	address.AddInt32("port", 23);
	message.AddMessage("address", &address);
	if (disabled != NULL)
		message.AddBool("disabled", disabled[0] == 't');
	return message;
}


int
main()
{
	BNetworkServiceSettings enabled(service_message(NULL));
	check(enabled.IsEnabled(), "a service without \"disabled\" is enabled");

	BNetworkServiceSettings disabled(service_message("true"));
	check(!disabled.IsEnabled(), "a service with \"disabled true\" is not"
		" enabled");

	BNetworkServiceSettings notDisabled(service_message("false"));
	check(notDisabled.IsEnabled(),
		"a service with \"disabled false\" is enabled");

	BMessage saved;
	check(disabled.GetMessage(saved) == B_OK, "GetMessage() works");
	BNetworkServiceSettings reloaded(saved);
	check(!reloaded.IsEnabled(),
		"a disabled service stays disabled after a save and load");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
