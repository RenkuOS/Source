/*
 * Copyright 2026, The RenkuOS authors.
 * Copyright 2026, Haiku, Inc. (air/OS: the interface)
 * SPDX-License-Identifier: MIT
 *
 * The interface of air/OS's LELog.h (github.com/airos-works/haiku,
 * d2126369c8), which the ported LE code calls; a smaller implementation.
 */
#ifndef _LE_LOG_H_
#define _LE_LOG_H_


#include <SupportDefs.h>
#include <stddef.h>


namespace Bluetooth {


/*!	Diagnostic output of the LE code of bluetooth_server, to its standard
	output (the server's trace) and, for errors, to the syslog. The level is
	taken from the BT_LE_LOG environment variable (0 to 3), LE_LOG_ERROR
	without it. Key material is never logged.
*/
enum {
	LE_LOG_ERROR	= 0,	// failures only
	LE_LOG_INFO		= 1,	// each pairing and connection step
	LE_LOG_DEBUG	= 2,	// SMP and ATT PDU summaries
	LE_LOG_TRACE	= 3		// PDU dumps (keys and randoms redacted)
};

int32		LELogLevel();
void		LELog(int32 level, const char* component, const char* format, ...)
				__attribute__((format(printf, 3, 4)));
void		LELogHex(int32 level, const char* component, const char* label,
				const void* data, size_t length);
// formats an address given in Bluetooth wire order as "AA:BB:CC:DD:EE:FF"
const char*	LEAddressString(const uint8 address[6], char buffer[18]);


} // namespace Bluetooth


#endif	// _LE_LOG_H_
