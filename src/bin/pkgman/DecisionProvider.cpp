/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefer.de>
 * Distributed under the terms of the MIT License.
 */


#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "DecisionProvider.h"


/*!	Returns whether an answer can be read from stdin, or its end. A terminal
	is always waited on. Anything else (a pipe, a file, an ssh session without
	a terminal) only counts if it has input ready within a second: an open
	pipe that nobody writes to would otherwise make the prompt wait forever.
*/
bool
stdin_has_answer()
{
	// The prompt has no newline: make sure whoever answers can see it.
	fflush(stdout);

	if (isatty(STDIN_FILENO))
		return true;

	struct pollfd pollData;
	pollData.fd = STDIN_FILENO;
	pollData.events = POLLIN;
	return poll(&pollData, 1, 1000) > 0;
}


DecisionProvider::DecisionProvider(bool interactive)
	:
	fInteractive(interactive)
{
}


bool
DecisionProvider::YesNoDecisionNeeded(const BString& description,
	const BString& question, const BString& yes, const BString& no,
	const BString& defaultChoice)
{
	if (description.Length() > 0)
		printf("%s\n", description.String());

	bool haveDefault = defaultChoice.Length() > 0;

	while (true) {
		printf("%s [%s/%s]%s: ", question.String(), yes.String(), no.String(),
			haveDefault
				? (BString(" (") << defaultChoice << ") ").String() : "");

		if (!fInteractive) {
			printf("%s\n", yes.String());
			return true;
		}

		// Nobody answering on a pipe (as over ssh without a terminal, where
		// someone may still be reading) means "no", whatever the default.
		if (!stdin_has_answer()) {
			printf("%s\n", no.String());
			return false;
		}

		char buffer[32];
		if (fgets(buffer, 32, stdin) == NULL) {
			// No more input (closed or redirected stdin): asking again would
			// loop forever, so take the default, or "no" without one.
			bool answer = haveDefault && defaultChoice == yes;
			printf("%s\n", answer ? yes.String() : no.String());
			return answer;
		}

		if (haveDefault &&  (buffer[0] == '\n' || buffer[0] == '\0'))
			return defaultChoice == yes;
		int length = strlen(buffer);
		for (int i = 1; i <= length; ++i) {
			if (yes.ICompare(buffer, i) == 0) {
				if (no.ICompare(buffer, i) != 0)
					return true;
			} else if (no.ICompare(buffer, i) == 0) {
				if (yes.ICompare(buffer, i) != 0)
					return false;
			} else
				break;
		}
		fprintf(stderr, "*** please enter '%s' or '%s'\n", yes.String(),
			no.String());
	}
}
