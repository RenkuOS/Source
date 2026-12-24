/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	desklink adds a "Remove replicant" item to the menu of a link unless one
	of the actions the user gave for it removes that link. An action that
	removes another link must not keep the item away, and a name counts as a
	whole: "desklink '--remove=Terminal 2'" does not remove the link
	"Terminal".
	Checks action_removes_link(), which decides that.
*/


#include <stdio.h>

#include "RemoveAction.h"


static int sFailures = 0;


static void
check(const char* action, const char* name, bool expected)
{
	bool result = action_removes_link(action, name);
	printf("%s: [%s] %s \"%s\"\n", result == expected ? "PASS" : "FAIL",
		action, expected ? "removes" : "does not remove", name);
	if (result != expected)
		sFailures++;
}


int
main()
{
	// the link itself, in the ways a name can be written for the shell
	check("desklink --remove=Terminal", "Terminal", true);
	check("/bin/desklink --remove=Terminal", "Terminal", true);
	check("desklink '--remove=My App'", "My App", true);
	check("desklink --remove='My App'", "My App", true);
	check("desklink \"--remove=My App\"", "My App", true);
	check("desklink --remove=My\\ App", "My App", true);
	check("desklink --remove='it'\\''s'", "it's", true);
	check("desklink --remove=\"a\\\"b\\\\c\\d\"", "a\"b\\c\\d", true);
	check("desklink --remove='a;b$(c)`d`'", "a;b$(c)`d`", true);
	check("desklink --remove=a\\;b", "a;b", true);
	check("  desklink\t--remove=Terminal  ", "Terminal", true);

	// one command of several
	check("echo bye; desklink --remove=Terminal", "Terminal", true);
	check("true && desklink --remove=Terminal &", "Terminal", true);
	check("(sleep 1;desklink --remove=Terminal)", "Terminal", true);
	check("desklink --remove=Other; desklink --remove=Terminal", "Terminal",
		true);

	// without a name desklink removes the items called "DeskButton"
	check("desklink --remove", "DeskButton", true);
	check("desklink --remove", "Terminal", false);
	check("desklink --remove=", "Terminal", false);
	check("desklink --remove=", "", false);

	// another link
	check("desklink --remove=Other", "Terminal", false);
	check("desklink --remove=Terminal 2", "Terminal 2", false);
	check("desklink '--remove=Terminal 2'", "Terminal", false);
	check("desklink --remove=Terminal", "Terminal 2", false);
	check("desklink --remove=Term", "Terminal", false);
	check("desklink --remove=Terminal", "Term", false);
	check("desklink --remove=terminal", "Terminal", false);
	check("desklink --remove='Terminal '", "Terminal", false);

	// only the first thing desklink is told to do is done
	check("desklink --remove=Other --remove=Terminal", "Terminal", false);
	check("desklink --list --remove=Terminal", "Terminal", false);
	check("desklink --help --remove=Terminal", "Terminal", false);

	// not a removal by desklink
	check("echo desklink --remove=Terminal", "Terminal", false);
	check("echo 'desklink --remove=Terminal'", "Terminal", false);
	check("desklink2 --remove=Terminal", "Terminal", false);
	check("desklink /boot/home/--remove=Terminal", "Terminal", false);
	check("desklink cmd=x:--remove=Terminal", "Terminal", false);
	check("", "Terminal", false);
	check(";;", "Terminal", false);
	check("desklink", "Terminal", false);

	// only the shell knows what these come to
	check("desklink --remove=$NAME", "$NAME", false);
	check("desklink \"--remove=$NAME\"", "$NAME", false);
	check("desklink --remove=`cat name`", "`cat name`", false);
	check("desklink --remove=$NAME; desklink --remove=Terminal", "Terminal",
		true);
	check("desklink --remove=Term*", "Term*", false);
	check("$TOOL --remove=Terminal", "Terminal", false);

	// unfinished quotes, a backslash at the end
	check("desklink --remove='Terminal", "Terminal", true);
	check("desklink --remove=Terminal\\", "Terminal\\", true);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
