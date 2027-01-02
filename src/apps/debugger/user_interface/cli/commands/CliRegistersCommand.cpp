/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "CliRegistersCommand.h"

#include <stdio.h>

#include <AutoLocker.h>

#include "Architecture.h"
#include "CliContext.h"
#include "CpuState.h"
#include "Register.h"
#include "StackFrame.h"
#include "StackTrace.h"
#include "Team.h"


CliRegistersCommand::CliRegistersCommand()
	:
	CliCommand("print the current stack frame's registers",
		"%s\n"
		"Prints the registers of the current stack frame.")
{
}


void
CliRegistersCommand::Execute(int argc, const char* const* argv,
	CliContext& context)
{
	Team* team = context.GetTeam();
	AutoLocker<Team> teamLocker(team);
	StackTrace* stackTrace = context.GetStackTrace();
	StackFrame* frame = stackTrace != NULL
		? stackTrace->FrameAt(context.CurrentStackFrameIndex()) : NULL;
	if (frame == NULL) {
		printf("Error: No current stack frame.\n");
		return;
	}

	Architecture* architecture = team->GetArchitecture();
	const Register* registers = architecture->Registers();
	int32 column = 0;
	for (int32 i = 0; i < architecture->CountRegisters(); i++) {
		BVariant value;
		if (registers[i].Format() != REGISTER_FORMAT_INTEGER
			|| !frame->GetCpuState()->GetRegisterValue(&registers[i], value)) {
			continue;
		}
		printf("%5s 0x%016" B_PRIx64 "%s", registers[i].Name(),
			value.ToUInt64(), ++column % 4 == 0 ? "\n" : "  ");
	}
	if (column % 4 != 0)
		printf("\n");
}
