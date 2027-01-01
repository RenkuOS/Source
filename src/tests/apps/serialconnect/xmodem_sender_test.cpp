/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Receives a file from SerialConnect's XMODEM sender over a pseudo terminal. The
// sender must answer each request with exactly one block.


#include <fcntl.h>
#include <pty.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

#include <DataIO.h>
#include <SerialPort.h>

#include "XModem.h"


static const uint8 kSOH = 1;
static const uint8 kEOT = 4;
static const uint8 kACK = 6;
static const uint8 kNAK = 21;
static const uint8 kSUB = 26;

static const size_t kFileSize = 300;

static int sMaster;

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


static uint8
file_byte(size_t position)
{
	return position < kFileSize ? (uint8)(position * 7) : kSUB;
}


// Passes one byte of the receiver to the sender, and reads the whole answer.
static size_t
request(XModemSender& sender, uint8 byte, uint8* answer, size_t size,
	bool* _done = NULL)
{
	bool done = sender.BytesReceived(&byte, 1);
	if (_done != NULL)
		*_done = done;

	size_t length = 0;
	while (length < size) {
		fd_set set;
		FD_ZERO(&set);
		FD_SET(sMaster, &set);
		struct timeval timeout = {0, 200000};
		if (select(sMaster + 1, &set, NULL, NULL, &timeout) != 1)
			break;
		ssize_t bytesRead = read(sMaster, answer + length, size - length);
		if (bytesRead <= 0)
			break;
		length += bytesRead;
	}
	return length;
}


static bool
is_block(const uint8* answer, size_t length, uint8 number, bool useCRC)
{
	if (length != (useCRC ? 133 : 132)) {
		printf("  the answer has %zu bytes\n", length);
		return false;
	}
	if (answer[0] != kSOH || answer[1] != number || answer[2] != 255 - number)
		return false;

	uint16 crc = 0;
	uint8 sum = 0;
	for (size_t i = 0; i < 128; i++) {
		uint8 byte = answer[3 + i];
		if (byte != file_byte((number - 1) * 128 + i))
			return false;
		sum += byte;
		crc ^= (uint16)byte << 8;
		for (int32 bit = 0; bit < 8; bit++)
			crc = (crc & 0x8000) != 0 ? (crc << 1) ^ 0x1021 : crc << 1;
	}
	if (useCRC)
		return answer[131] == crc >> 8 && answer[132] == (crc & 0xff);
	return answer[131] == sum;
}


static void
test_transfer(BSerialPort& port, bool useCRC)
{
	printf("%s\n", useCRC ? "CRC" : "checksum");

	BMallocIO* file = new BMallocIO;
	for (size_t i = 0; i < kFileSize; i++) {
		uint8 byte = file_byte(i);
		file->Write(&byte, 1);
	}
	file->Seek(0, SEEK_SET);

	XModemSender sender(file, &port, NULL);
		// owns the file

	uint8 answer[1024];
	size_t length = request(sender, useCRC ? 'C' : kNAK, answer,
		sizeof(answer));
	check(is_block(answer, length, 1, useCRC), "the first block comes once");
	length = request(sender, kACK, answer, sizeof(answer));
	check(is_block(answer, length, 2, useCRC), "the second block comes once");
	length = request(sender, kNAK, answer, sizeof(answer));
	check(is_block(answer, length, 2, useCRC), "it is sent again on request");
	length = request(sender, 'C', answer, sizeof(answer));
	check(length == 0, "a late request for CRC is ignored");
	length = request(sender, kACK, answer, sizeof(answer));
	check(is_block(answer, length, 3, useCRC), "the last block comes once");

	bool done;
	length = request(sender, kACK, answer, sizeof(answer), &done);
	check(length == 1 && answer[0] == kEOT && !done, "the end is announced");
	length = request(sender, kACK, answer, sizeof(answer), &done);
	check(length == 0 && done, "the transfer is over");
}


int
main()
{
	int slave;
	char name[64];
	struct termios options;
	memset(&options, 0, sizeof(options));
	cfmakeraw(&options);
	if (openpty(&sMaster, &slave, name, &options, NULL) != 0) {
		perror("openpty");
		return 1;
	}

	BSerialPort port;
	if (port.Open(name) < 0) {
		printf("cannot open %s\n", name);
		return 1;
	}
	close(slave);

	test_transfer(port, true);
	test_transfer(port, false);

	return sFailures == 0 ? 0 : 1;
}
