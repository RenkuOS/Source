/*
 * Copyright 2026, Alan Shearer.
 * Distributed under the terms of the MIT License.
 */
#ifndef _SHELL_QUOTE_H
#define _SHELL_QUOTE_H


#include <String.h>


/*!	Returns the string as a single quoted word for /bin/sh. Nothing in it is
	special to the shell then. A leading '-' still is to the called program.
*/
static inline BString
shell_quote(const BString& string)
{
	BString quoted(string);
	quoted.ReplaceAll("'", "'\\''");
	quoted.Prepend("'");
	quoted.Append("'");
	return quoted;
}


#endif // _SHELL_QUOTE_H
