/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ARM64_DECODER_H
#define ARM64_DECODER_H


#include <stddef.h>
#include <stdint.h>


enum arm64_instruction_kind {
	ARM64_INSTRUCTION_OTHER,
	ARM64_INSTRUCTION_CALL,		// bl, blr
	ARM64_INSTRUCTION_JUMP		// b, br
};


struct arm64_instruction {
	arm64_instruction_kind	kind;
	bool					hasTarget;
		// target is the address a direct branch goes to
	uint64_t				target;
	int						targetRegister;
		// the register an indirect branch goes to, or -1
};


// Writes the assembly text of the instruction at address into buffer. Returns
// false if the instruction is not known; the text is then a ".inst" directive.
bool arm64_decode(uint32_t code, uint64_t address, char* buffer,
	size_t bufferSize, arm64_instruction& _info);


#endif	// ARM64_DECODER_H
