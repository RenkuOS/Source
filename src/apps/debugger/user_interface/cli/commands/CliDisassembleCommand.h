/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef CLI_DISASSEMBLE_COMMAND_H
#define CLI_DISASSEMBLE_COMMAND_H


#include "CliCommand.h"


class CliDisassembleCommand : public CliCommand {
public:
								CliDisassembleCommand();
	virtual	void				Execute(int argc, const char* const* argv,
									CliContext& context);
};


#endif	// CLI_DISASSEMBLE_COMMAND_H
