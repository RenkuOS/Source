/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "RemoveAction.h"

#include <string.h>

#include <String.h>


/*!	Reads the next word of the shell command line at \a line, the way the
	shell splits it: quotes and backslashes are taken away.
	\param line The rest of the command line; set to what follows the word.
	\param word Set to the word.
	\param known Set to \c false if the word has something in it that only
		the shell can tell the value of (a variable, a command substitution,
		a pattern).
	\return \c true if there was a word, \c false at the end of the command:
		the end of the line or one of the characters that end a command, at
		which \a line is left.
*/
static bool
next_word(const char*& line, BString& word, bool& known)
{
	static const char* const kCommandEnd = ";&|()<>\n";

	while (*line == ' ' || *line == '\t')
		line++;
	if (*line == '\0' || strchr(kCommandEnd, *line) != NULL)
		return false;

	word = "";
	known = true;
	char quote = '\0';
	for (; *line != '\0'; line++) {
		char c = *line;
		if (quote == '\'') {
			if (c == '\'')
				quote = '\0';
			else
				word << c;
			continue;
		}

		if (c == '\\' && line[1] != '\0') {
			// between double quotes a backslash stays, unless it is in
			// front of one of these
			if (quote == '"' && strchr("\"\\$`", line[1]) == NULL)
				word << c;
			word << *++line;
			continue;
		}

		if (c == '$' || c == '`')
			known = false;

		if (quote == '"') {
			if (c == '"')
				quote = '\0';
			else
				word << c;
			continue;
		}

		if (c == '\'' || c == '"') {
			quote = c;
			continue;
		}

		if (c == ' ' || c == '\t' || strchr(kCommandEnd, c) != NULL)
			break;

		if (c == '*' || c == '?' || c == '[' || c == '~')
			known = false;
		word << c;
	}

	return true;
}


/*!	Returns whether the shell command line \a action, an action of a link's
	menu given by the user, has a command "desklink --remove=<name>" in it
	that removes the link \a name, the way main() reads the arguments.
	Only what can be seen in the line counts: with the name in a variable, or
	desklink started by another command, the answer is \c false.
*/
bool
action_removes_link(const char* action, const char* name)
{
	const char* line = action;
	while (*line != '\0') {
		BString word;
		bool known;
		bool isDesklink = false;
		if (next_word(line, word, known) && known) {
			int32 slash = word.FindLast('/');
			isDesklink = strcmp(word.String() + slash + 1, "desklink") == 0;
		}

		// the arguments, up to the first one that makes desklink do
		// something else and quit
		bool done = !isDesklink;
		while (next_word(line, word, known)) {
			if (done)
				continue;

			if (word == "--help" || word == "--list"
				|| word == "--add-volume" || word == "--volume-control") {
				done = true;
			} else if (word.StartsWith("--remove")) {
				// without a name it removes the items called "DeskButton",
				// with an empty one nothing
				const char* removed = "DeskButton";
				if (word.Length() > 8 && word[8] == '=')
					removed = word.String() + 9;
				if (known && removed[0] != '\0' && strcmp(removed, name) == 0)
					return true;
				done = true;
			}
		}

		// skip what ended the command
		if (*line != '\0')
			line++;
	}

	return false;
}
