/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The BeOS R5 compatibility classes BNetBuffer, BNetAddress and BNetEndpoint:
	messages round-trip through a BNetBuffer (also over 2048 bytes), archives
	can be instantiated again, an empty archive does not give a valid address,
	and BNetEndpoint::Error() reports why Bind() failed.
*/


#include <errno.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Message.h>
#include <NetAddress.h>
#include <NetBuffer.h>
#include <NetEndpoint.h>
#include <String.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static void
test_message(int size)
{
	BMessage in('TEST');
	BString payload;
	payload.SetTo('x', size);
	in.AddString("payload", payload);

	BNetBuffer buffer;
	status_t appended = buffer.AppendMessage(in);
	buffer.AppendInt32(0x12345678);
		// data after the message must stay in the buffer

	ssize_t flatSize = in.FlattenedSize();
	char* flat = (char*)malloc(flatSize);
	in.Flatten(flat, flatSize);
	bool sameBytes = buffer.Size() == (size_t)flatSize + 4
		&& memcmp(buffer.Data(), flat, flatSize) == 0;
	free(flat);

	char what[128];
	snprintf(what, sizeof(what), "a %d byte message: AppendMessage() %s, the"
		" buffer holds the flattened message", (int)flatSize,
		strerror(appended));
	check(appended == B_OK && sameBytes, what);

	BMessage out;
	BString got;
	status_t removed = buffer.RemoveMessage(out);
	out.FindString("payload", &got);
	snprintf(what, sizeof(what), "  RemoveMessage() %s gives it back",
		strerror(removed));
	check(removed == B_OK && out.what == 'TEST' && got == payload, what);

	int32 after = 0;
	check(buffer.RemoveInt32(after) == B_OK && after == 0x12345678,
		"  and leaves the data after it");
}


static void
test_archives()
{
	BNetBuffer buffer(64);
	buffer.AppendData("hello", 5);
	BMessage archive;
	const void* data = NULL;
	ssize_t size = 0;
	check(buffer.Archive(&archive) == B_OK
			&& archive.FindData("buffer", B_RAW_TYPE, &data, &size) == B_OK
			&& size == 5 && memcmp(data, "hello", 5) == 0,
		"BNetBuffer::Archive() stores the 5 buffered bytes");
	BArchivable* object = instantiate_object(&archive);
	BNetBuffer* copy = dynamic_cast<BNetBuffer*>(object);
	check(copy != NULL && copy->Size() == 5
			&& memcmp(copy->Data(), "hello", 5) == 0,
		"  and instantiate_object() gives the buffer back");
	delete object;

	BNetAddress address("127.0.0.1", 80);
	BMessage addressArchive;
	check(address.Archive(&addressArchive) == B_OK,
		"BNetAddress::Archive() works");
	object = instantiate_object(&addressArchive);
	BNetAddress* addressCopy = dynamic_cast<BNetAddress*>(object);
	unsigned short port = 0;
	in_addr inAddress;
	check(addressCopy != NULL && addressCopy->InitCheck() == B_OK
			&& addressCopy->GetAddr(inAddress, &port) == B_OK && port == 80
			&& inAddress.s_addr == htonl(INADDR_LOOPBACK),
		"  and instantiate_object() gives 127.0.0.1:80 back");
	delete object;

	// An empty archive must not give a valid address, whatever the memory
	// held before.
	BMessage empty;
	for (int fill = 0; fill < 2; fill++) {
		void* memory = malloc(sizeof(BNetAddress));
		memset(memory, fill == 0 ? 0 : 0xff, sizeof(BNetAddress));
		BNetAddress* fromEmpty = new(memory) BNetAddress(&empty);
		char what[96];
		snprintf(what, sizeof(what), "BNetAddress from an empty archive is"
			" not valid (memory was 0x%02x)", fill == 0 ? 0 : 0xff);
		check(fromEmpty->InitCheck() != B_OK, what);
		fromEmpty->~BNetAddress();
		free(memory);
	}
}


static void
test_bind_error()
{
	BNetEndpoint first;
	if (first.Bind(0) != B_OK) {
		check(false, "bind a first endpoint");
		return;
	}
	first.Listen();
	unsigned short port = 0;
	in_addr address;
	first.LocalAddr().GetAddr(address, &port);

	BNetEndpoint second;
	status_t status = second.Bind(port);
	char what[128];
	snprintf(what, sizeof(what), "a second Bind() to port %u fails, and"
		" Error() says why (%d, \"%s\")", port, second.Error(),
		second.ErrorStr());
	check(status != B_OK && second.Error() == EADDRINUSE, what);
}


int
main()
{
	test_message(100);
	test_message(4000);
	test_archives();
	test_bind_error();

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
