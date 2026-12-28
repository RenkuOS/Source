/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef CLI_LIST_COMMAND_H
#define CLI_LIST_COMMAND_H


#include "CliCommand.h"


class CliListCommand : public CliCommand {
public:
								CliListCommand();
	virtual	void				Execute(int argc, const char* const* argv,
									CliContext& context);
};


#endif	// CLI_LIST_COMMAND_H
