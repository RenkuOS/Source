/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LELog.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <syslog.h>

#include <OS.h>


namespace Bluetooth {


int32
LELogLevel()
{
	static int32 sLevel = -1;
	if (sLevel < 0) {
		const char* level = getenv("BT_LE_LOG");
		sLevel = level != NULL ? atoi(level) : LE_LOG_ERROR;
		if (sLevel < LE_LOG_ERROR)
			sLevel = LE_LOG_ERROR;
	}
	return sLevel;
}


void
LELog(int32 level, const char* component, const char* format, ...)
{
	if (level > LELogLevel())
		return;

	char text[512];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);

	printf("[%10.3f] le %s: %s\n", system_time() / 1000000.0, component, text);
	if (level == LE_LOG_ERROR)
		syslog(LOG_ERR, "bluetooth_server: le %s: %s", component, text);
}


void
LELogHex(int32 level, const char* component, const char* label,
	const void* data, size_t length)
{
	if (level > LELogLevel())
		return;

	char text[3 * 64 + 8];
	size_t used = 0;
	const uint8* bytes = (const uint8*)data;
	for (size_t i = 0; i < length && i < 64; i++)
		used += snprintf(text + used, sizeof(text) - used, " %02x", bytes[i]);
	if (length > 64)
		snprintf(text + used, sizeof(text) - used, " ...");
	LELog(level, component, "%s%s", label, text);
}


const char*
LEAddressString(const uint8 address[6], char buffer[18])
{
	snprintf(buffer, 18, "%02X:%02X:%02X:%02X:%02X:%02X", address[5],
		address[4], address[3], address[2], address[1], address[0]);
	return buffer;
}


} // namespace Bluetooth
