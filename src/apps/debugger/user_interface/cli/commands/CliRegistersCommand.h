/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef CLI_REGISTERS_COMMAND_H
#define CLI_REGISTERS_COMMAND_H


#include "CliCommand.h"


class CliRegistersCommand : public CliCommand {
public:
								CliRegistersCommand();
	virtual	void				Execute(int argc, const char* const* argv,
									CliContext& context);
};


#endif	// CLI_REGISTERS_COMMAND_H
