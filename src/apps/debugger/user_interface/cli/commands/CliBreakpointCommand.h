/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef CLI_BREAKPOINT_COMMAND_H
#define CLI_BREAKPOINT_COMMAND_H


#include "CliCommand.h"


class CliBreakpointCommand : public CliCommand {
public:
								CliBreakpointCommand(bool clear);
	virtual	void				Execute(int argc, const char* const* argv,
									CliContext& context);

private:
			bool				fClear;
};


#endif	// CLI_BREAKPOINT_COMMAND_H
