/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "CliBreakpointCommand.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>

#include <AutoLocker.h>

#include "Breakpoint.h"
#include "CliContext.h"
#include "FunctionInstance.h"
#include "Image.h"
#include "ImageDebugInfo.h"
#include "Team.h"
#include "UserBreakpoint.h"
#include "UserInterface.h"


/*!	Finds the function with the given name, with or without its parameters. The
	team must be locked.
*/
static FunctionInstance*
find_function(Team* team, const char* name)
{
	BString prefix(name);
	prefix << '(';

	for (ImageList::ConstIterator it = team->Images().GetIterator();
			Image* image = it.Next();) {
		ImageDebugInfo* info = image->GetImageDebugInfo();
		if (info == NULL)
			continue;

		for (int32 i = 0; FunctionInstance* function = info->FunctionAt(i);
				i++) {
			if (function->Name() == name || function->PrettyName() == name
				|| function->PrettyName().StartsWith(prefix)) {
				return function;
			}
		}
	}

	return NULL;
}


/*!	Prints the function an address belongs to. The team must be locked. */
static void
print_address(Team* team, target_addr_t address)
{
	printf("%#" B_PRIx64, (uint64)address);

	Image* image = team->ImageByAddress(address);
	ImageDebugInfo* info = image != NULL ? image->GetImageDebugInfo() : NULL;
	FunctionInstance* function = info != NULL
		? info->FunctionAtAddress(address) : NULL;
	if (function != NULL) {
		printf("  %s + %#" B_PRIx64, function->PrettyName().String(),
			(uint64)(address - function->Address()));
	}
	printf("\n");
}


CliBreakpointCommand::CliBreakpointCommand(bool clear)
	:
	CliCommand(clear ? "remove a breakpoint" : "set or list breakpoints",
		clear
			? "%s <function> | <address>\n"
				"Removes the breakpoint at the given function or address."
			: "%s [ <function> | <address> ]\n"
				"Sets a breakpoint at the given function or address. Lists the "
				"breakpoints,\nif neither is given."),
	fClear(clear)
{
}


void
CliBreakpointCommand::Execute(int argc, const char* const* argv,
	CliContext& context)
{
	Team* team = context.GetTeam();
	AutoLocker<Team> teamLocker(team);

	if (argc == 1 && !fClear) {
		for (UserBreakpointList::ConstIterator it
				= team->UserBreakpoints().GetIterator();
				UserBreakpoint* breakpoint = it.Next();) {
			if (breakpoint->IsHidden())
				continue;
			for (int32 i = 0; i < breakpoint->CountInstances(); i++) {
				printf("%s  ", breakpoint->IsEnabled() ? "enabled " : "disabled");
				print_address(team, breakpoint->InstanceAt(i)->Address());
			}
		}
		return;
	}

	if (argc != 2) {
		PrintUsage(argv[0]);
		return;
	}

	target_addr_t address;
	if (isdigit(argv[1][0])) {
		char* end;
		address = strtoull(argv[1], &end, 0);
		if (*end != '\0') {
			printf("Error: Invalid address \"%s\".\n", argv[1]);
			return;
		}
	} else {
		FunctionInstance* function = find_function(team, argv[1]);
		if (function == NULL) {
			printf("Error: No function \"%s\".\n", argv[1]);
			return;
		}
		address = function->Address();
	}

	if (fClear) {
		Breakpoint* breakpoint = team->BreakpointAtAddress(address);
		if (breakpoint == NULL || breakpoint->FirstUserBreakpoint() == NULL) {
			printf("Error: No breakpoint at %#" B_PRIx64 ".\n",
				(uint64)address);
			return;
		}
	}

	printf("%s breakpoint at ", fClear ? "removing" : "setting");
	print_address(team, address);
	teamLocker.Unlock();

	if (fClear)
		context.GetUserInterfaceListener()->ClearBreakpointRequested(address);
	else {
		context.GetUserInterfaceListener()->SetBreakpointRequested(address,
			true);
	}
}
