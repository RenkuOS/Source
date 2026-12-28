/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "CliStepCommand.h"

#include <stdio.h>

#include <AutoLocker.h>

#include "CliContext.h"
#include "FunctionInstance.h"
#include "StackFrame.h"
#include "StackTrace.h"
#include "Team.h"
#include "UserInterface.h"


CliStepCommand::CliStepCommand(uint32 action, const char* summary,
	const char* usage)
	:
	CliCommand(summary, usage),
	fAction(action)
{
}


void
CliStepCommand::Execute(int argc, const char* const* argv, CliContext& context)
{
	AutoLocker<Team> teamLocker(context.GetTeam());
	Thread* thread = context.CurrentThread();
	if (thread == NULL) {
		printf("Error: No current thread.\n");
		return;
	}

	// stepping depends on the stack trace
	while (thread->State() == THREAD_STATE_STOPPED
		&& thread->GetStackTrace() == NULL) {
		context.WaitForEvent(CliContext::MSG_THREAD_STACK_TRACE_CHANGED);
		if (context.IsTerminating())
			return;
	}

	if (thread->State() != THREAD_STATE_STOPPED) {
		printf("Error: The current thread is not stopped.\n");
		return;
	}

	thread_id threadID = thread->ID();
	StackFrame* frame = thread->GetStackTrace()->FrameAt(0);
	FunctionInstance* function = frame != NULL ? frame->Function() : NULL;
	BReference<FunctionInstance> functionReference(function);
	teamLocker.Unlock();

	if (function != NULL)
		context.LoadSourceCode(function);

	context.GetUserInterfaceListener()->ThreadActionRequested(threadID,
		fAction);
}
