/*
 * Copyright 2018-2020, Jérôme Duval, jerome.duval@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include <asm_defs.h>

#include "asm_offsets.h"


.section .rodata

FUNCTION(_stac):
	stac
FUNCTION_END(_stac)

FUNCTION(_clac):
	clac
FUNCTION_END(_clac)

FUNCTION(_xsave):
	xsave64		(%rdi)
FUNCTION_END(_xsave)

FUNCTION(_xsavec):
	xsavec64	(%rdi)
FUNCTION_END(_xsavec)

FUNCTION(_xrstor):
	xrstor64	(%rdi)
FUNCTION_END(_xrstor)

FUNCTION(_vzeroall):
	vzeroall
FUNCTION_END(_vzeroall)

// Clears the vector registers on return to userland. The x87 control word and
// MXCSR are callee-saved, so they must stay as they are: XRSTOR loads MXCSR
// whenever SSE or AVX is in its mask, and sets up x87 as FNINIT would, so it is
// only used for the components after AVX (opmask, ZMM_Hi256, Hi16_ZMM and so
// on); VZEROALL does the rest.
FUNCTION(_xrstor_initial):
	vzeroall
	movabsq		$gInitialState + ARCH_THREAD_user_fpu_state, %rdi
	mov 		$0xFFFFFFF8, %eax	// everything but x87, SSE and AVX
	xor 		%edx, %edx
	xrstor64	(%rdi)
FUNCTION_END(_xrstor_initial)
