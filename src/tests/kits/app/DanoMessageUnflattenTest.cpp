/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	DanoMessageUnflattenTest: unflattens a fixed message in the DANO format
	of BeOS (magic 'FOB2') and checks its fields. The sizes in that format
	are 32 bit values, also on 64 bit systems: a reader that takes them as
	ssize_t rejects the message, or reads its fields from the wrong offsets.

	The message has a non-zero what code, a single item (int32) and a
	variable size array of two strings. It is checked twice: through
	BMessage::Unflatten() of a buffer and of a BDataIO.

	The bytes are in little endian order; on a big endian host the test
	does nothing.
*/


#include <ByteOrder.h>
#include <DataIO.h>
#include <Message.h>

#include <stdio.h>
#include <string.h>


#define LE32(value) \
	(uint8)((uint32)(value) & 0xff), (uint8)(((uint32)(value) >> 8) & 0xff), \
	(uint8)(((uint32)(value) >> 16) & 0xff), (uint8)((uint32)(value) >> 24)


static const uint8 kDanoMessage[] = {
	// message header: magic, size of the whole message, what, padding
	LE32('FOB2'), LE32(104), LE32('Dano'), LE32(0),

	// single item section: code, section size, type, item size
	LE32('SGDa'), LE32(32), LE32(B_INT32_TYPE), LE32(4),
	// name length, name, padding to 8 after the section header
	3, 'i', 'n', 't', 0, 0, 0, 0,
	// the int32, padding to the end of the section
	LE32(0x12345678), 0, 0, 0, 0,

	// variable size array section: code, section size, type, padding
	LE32('VADa'), LE32(56), LE32(B_STRING_TYPE), LE32(0),
	// name length, name, padding to 8 after the section header
	3, 's', 't', 'r', 0, 0, 0, 0,
	// count, total size of the items
	LE32(2), LE32(14),
	// "one" at 0, "three" at the next multiple of 8
	'o', 'n', 'e', 0, 0, 0, 0, 0,
	't', 'h', 'r', 'e', 'e', 0,
	// where each item ends, padding to the end of the section
	LE32(4), LE32(14), 0, 0
};


static int sFailures;


static void
check(bool ok, const char* how, const char* what)
{
	if (!ok) {
		printf("FAIL (%s): %s\n", how, what);
		sFailures++;
	}
}


static void
check_message(status_t status, const BMessage& message, const char* how)
{
	check(status == B_OK, how, "unflatten returns B_OK");
	if (status != B_OK)
		return;

	check(message.what == 'Dano', how, "what code");
	check(message.CountNames(B_ANY_TYPE) == 2, how, "two fields");

	int32 value;
	check(message.FindInt32("int", &value) == B_OK && value == 0x12345678,
		how, "int32 field");

	type_code type;
	int32 count;
	check(message.GetInfo("str", &type, &count) == B_OK
		&& type == B_STRING_TYPE && count == 2, how, "string array info");

	const char* string;
	check(message.FindString("str", 0, &string) == B_OK
		&& strcmp(string, "one") == 0, how, "first string");
	check(message.FindString("str", 1, &string) == B_OK
		&& strcmp(string, "three") == 0, how, "second string");
}


int
main()
{
	if (!B_HOST_IS_LENDIAN) {
		printf("DanoMessageUnflattenTest: big endian host, skipped\n");
		return 0;
	}

	BMessage message;
	check_message(message.Unflatten(kDanoMessage, sizeof(kDanoMessage)),
		message, "buffer");

	BMessage streamMessage;
	BMemoryIO stream(kDanoMessage, sizeof(kDanoMessage));
	check_message(streamMessage.Unflatten(&stream), streamMessage, "BDataIO");

	printf("DanoMessageUnflattenTest: %s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
