/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "CliDisassembleCommand.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AutoLocker.h>

#include "CliContext.h"
#include "DisassembledCode.h"
#include "FunctionInstance.h"
#include "StackFrame.h"
#include "StackTrace.h"
#include "Statement.h"
#include "Team.h"
#include "TeamDebugInfo.h"


static const int32 kDefaultContextLines = 8;


CliDisassembleCommand::CliDisassembleCommand()
	:
	CliCommand("disassemble the current stack frame's function",
		"%s [ <lines> | all ]\n"
		"Disassembles the current stack frame's function: the given number of "
		"lines\nbefore and after the frame's instruction pointer (8 by "
		"default) or all of it.")
{
}


void
CliDisassembleCommand::Execute(int argc, const char* const* argv,
	CliContext& context)
{
	if (argc > 2) {
		PrintUsage(argv[0]);
		return;
	}

	bool all = argc == 2 && strcmp(argv[1], "all") == 0;
	int32 contextLines = kDefaultContextLines;
	if (argc == 2 && !all) {
		char* end;
		contextLines = strtol(argv[1], &end, 0);
		if (end == argv[1] || *end != '\0' || contextLines < 0) {
			PrintUsage(argv[0]);
			return;
		}
	}

	Team* team = context.GetTeam();
	AutoLocker<Team> teamLocker(team);
	StackTrace* stackTrace = context.GetStackTrace();
	StackFrame* frame = stackTrace != NULL
		? stackTrace->FrameAt(context.CurrentStackFrameIndex()) : NULL;
	FunctionInstance* function = frame != NULL ? frame->Function() : NULL;
	if (function == NULL) {
		printf("Error: No stack frame with a known function.\n");
		return;
	}
	target_addr_t instructionPointer = frame->InstructionPointer();
	BReference<FunctionInstance> functionReference(function);
	teamLocker.Unlock();

	DisassembledCode* code = NULL;
	status_t error = team->DebugInfo()->DisassembleFunction(function, code);
	if (error != B_OK) {
		printf("Error: Failed to disassemble the function: %s\n",
			strerror(error));
		return;
	}
	BReference<DisassembledCode> codeReference(code, true);

	int32 current = -1;
	Statement* statement = code->StatementAtAddress(instructionPointer);
	if (statement != NULL)
		current = statement->StartSourceLocation().Line();

	int32 count = code->CountLines();
	for (int32 i = 0; i < count; i++) {
		if (!all && current >= 0 && abs(i - current) > contextLines)
			continue;
		printf("%s %s\n", i == current ? "=>" : "  ", code->LineAt(i));
	}
}
