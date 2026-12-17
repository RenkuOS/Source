/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Checks that the IMAP commands quote their string arguments as RFC 3501
 * (4.3) wants: a backslash or a double quote in a mailbox name, user name
 * or password must be escaped. A folder named "aerc\ml" (ticket #17217) gave
 * SELECT "aerc\ml", which the server rejects.
 */


#include <stdio.h>
#include <string.h>

#include "Commands.h"


static int sFailures = 0;


static void
check(const char* what, IMAP::Command& command, const char* expected)
{
	BString result = command.CommandString();
	bool ok = result == expected;
	printf("%s %s: %s\n", ok ? "ok  " : "FAIL", what, result.String());
	if (!ok) {
		printf("     expected: %s\n", expected);
		sFailures++;
	}
}


int
main()
{
	IMAP::SelectCommand plain("INBOX");
	check("plain mailbox", plain, "SELECT \"INBOX\"");

	IMAP::SelectCommand backslash("aerc\\ml");
	check("mailbox with backslash", backslash, "SELECT \"aerc\\\\ml\"");

	IMAP::SelectCommand quote("say \"hi\"");
	check("mailbox with quotes", quote, "SELECT \"say \\\"hi\\\"\"");

	IMAP::LoginCommand login("user", "pa\"ss\\word");
	check("password with quote and backslash", login,
		"LOGIN \"user\" \"pa\\\"ss\\\\word\"");

	IMAP::SubscribeCommand subscribe("a\\b");
	check("subscribe", subscribe, "SUBSCRIBE \"a\\\\b\"");

	IMAP::UnsubscribeCommand unsubscribe("a\\b");
	check("unsubscribe", unsubscribe, "UNSUBSCRIBE \"a\\\\b\"");

	IMAP::GetQuotaCommand quota("a\\b");
	check("quota", quota, "GETQUOTAROOT \"a\\\\b\"");

	IMAP::ListCommand list("a\\b", false);
	check("list with prefix", list, "LIST \"\" \"a\\\\b%\"");

	IMAP::ListCommand all(NULL, true);
	check("list all", all, "LSUB \"\" \"*\"");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
