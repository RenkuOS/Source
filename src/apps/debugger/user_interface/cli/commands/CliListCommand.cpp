/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "CliListCommand.h"

#include <stdio.h>
#include <stdlib.h>

#include <AutoLocker.h>

#include "CliContext.h"
#include "FileSourceCode.h"
#include "Function.h"
#include "FunctionDebugInfo.h"
#include "FunctionInstance.h"
#include "LocatableFile.h"
#include "SpecificImageDebugInfo.h"
#include "StackFrame.h"
#include "StackTrace.h"
#include "Statement.h"
#include "Team.h"


static const int32 kDefaultContextLines = 5;


CliListCommand::CliListCommand()
	:
	CliCommand("print the source code of the current stack frame",
		"%s [ <lines> ]\n"
		"Prints the source code line of the current stack frame and the given "
		"number of\nlines before and after it (5 by default).")
{
}


void
CliListCommand::Execute(int argc, const char* const* argv,
	CliContext& context)
{
	if (argc > 2) {
		PrintUsage(argv[0]);
		return;
	}
	int32 contextLines = kDefaultContextLines;
	if (argc == 2) {
		char* end;
		contextLines = strtol(argv[1], &end, 0);
		if (end == argv[1] || *end != '\0' || contextLines < 0) {
			PrintUsage(argv[0]);
			return;
		}
	}

	AutoLocker<Team> teamLocker(context.GetTeam());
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

	context.LoadSourceCode(function);

	teamLocker.Lock();
	FileSourceCode* sourceCode = function->GetFunction()->GetSourceCode();
	BReference<FileSourceCode> sourceCodeReference(sourceCode);
	teamLocker.Unlock();
	if (sourceCode == NULL) {
		printf("Error: The source code isn't available.\n");
		return;
	}

	FunctionDebugInfo* functionInfo = function->GetFunctionDebugInfo();
	Statement* statement = NULL;
	if (functionInfo->GetSpecificImageDebugInfo()->GetStatement(functionInfo,
			instructionPointer, statement) != B_OK) {
		printf("Error: No source code line for the instruction pointer.\n");
		return;
	}
	BReference<Statement> statementReference(statement, true);

	BString path;
	if (function->SourceFile() != NULL)
		function->SourceFile()->GetPath(path);
	int32 current = statement->StartSourceLocation().Line();
	printf("%s:%" B_PRId32 "\n", path.String(), current + 1);

	int32 count = sourceCode->CountLines();
	for (int32 i = 0; i < count; i++) {
		if (abs(i - current) <= contextLines) {
			printf("%s %5" B_PRId32 "  %s\n", i == current ? "=>" : "  ", i + 1,
				sourceCode->LineAt(i));
		}
	}
}
