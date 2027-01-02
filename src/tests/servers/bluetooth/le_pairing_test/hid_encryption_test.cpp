/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	Input from an LE keyboard or mouse counts only when it came over the
	encrypted link: a simulated device sends it before the encryption, after
	encryption that failed, was turned off or could not start again with
	another key, and the ATT client must give out none of it.

	Each PDU goes the way it goes in bluetooth_server: with the state of the
	link when it came (LEEncryptedAfter(), from the parameters of the HCI
	events), through LEPassesToLink(), into the socket of the ATT client.
	Host only (run.sh).
*/


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "LEAttributeClient.h"
#include "LEEncryption.h"
#include "LELog.h"


using namespace Bluetooth;


namespace Bluetooth {

void
LELog(int32, const char*, const char*, ...)
{
}


void
LELogHex(int32, const char*, const char*, const void*, size_t)
{
}

} // namespace Bluetooth


static const uint8 kNotification = 0x1b;
static const uint8 kIndication = 0x1d;
static const uint16 kReport = 0x002a;
static const uint8 kForged = 0xee;
static const uint8 kTyped = 0x04;

static int sFailures = 0;
static int sChecks = 0;


static void
Check(bool condition, const char* what)
{
	sChecks++;
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


//! a keyboard, its link, and the ATT client that serves it
class Keyboard {
public:
	Keyboard()
		:
		fEncrypted(false)
	{
#ifdef __APPLE__
		const int kType = SOCK_DGRAM;
#else
		const int kType = SOCK_SEQPACKET;
#endif
		int sockets[2];
		if (socketpair(AF_UNIX, kType, 0, sockets) != 0) {
			perror("socketpair");
			exit(2);
		}
		fClient.AdoptConnectedSocket(sockets[0]);
		fSocket = sockets[1];
	}

	~Keyboard()
	{
		close(fSocket);
	}

	void EncryptionChange(uint8 status, uint8 enabled)
	{
		const uint8 parameters[4] = { status, 0x40, 0x00, enabled };
		fEncrypted = LEEncryptedAfter(false, parameters, sizeof(parameters));
	}

	void KeyRefresh(uint8 status)
	{
		const uint8 parameters[3] = { status, 0x40, 0x00 };
		fEncrypted = LEEncryptedAfter(true, parameters, sizeof(parameters));
	}

	void Send(uint8 key, uint8 opcode = kNotification)
	{
		const uint8 pdu[11] = { opcode, (uint8)kReport, kReport >> 8, 0, 0,
			key };
		if (LEPassesToLink(L2CAP_CID_ATT, pdu, sizeof(pdu), fEncrypted))
			send(fSocket, pdu, sizeof(pdu), 0);
	}

	//! whether a key typed on the encrypted link is all that comes
	bool OnlyTyped()
	{
		EncryptionChange(0x00, 1);
		Send(kTyped);
		uint16 handle;
		std::vector<uint8> report;
		return fClient.ReadNotification(handle, report) == B_OK
			&& handle == kReport && report.size() == 8
			&& report[2] == kTyped;
	}

private:
	LEAttributeClient	fClient;
	int					fSocket;
	bool				fEncrypted;
};


int
main()
{
	{
		Keyboard keyboard;
		Check(keyboard.OnlyTyped(), "input on the encrypted link comes");
	}
	{
		Keyboard keyboard;
		keyboard.Send(kForged);
		keyboard.Send(kForged, kIndication);
		Check(keyboard.OnlyTyped(), "none from before the encryption, as "
			"during a pairing");
	}
	{
		Keyboard keyboard;
		keyboard.EncryptionChange(0x06, 0);
		keyboard.Send(kForged);
		keyboard.EncryptionChange(0x3d, 1);
		keyboard.Send(kForged);
		Check(keyboard.OnlyTyped(), "none when the encryption failed");
	}
	{
		Keyboard keyboard;
		keyboard.EncryptionChange(0x00, 1);
		keyboard.EncryptionChange(0x00, 0);
		keyboard.Send(kForged);
		Check(keyboard.OnlyTyped(), "none once it was turned off");
	}
	{
		Keyboard keyboard;
		keyboard.EncryptionChange(0x00, 1);
		keyboard.EncryptionChange(0x06, 1);
		keyboard.Send(kForged);
		Check(keyboard.OnlyTyped(), "none when it could not start again");
	}
	{
		Keyboard keyboard;
		keyboard.EncryptionChange(0x00, 1);
		keyboard.KeyRefresh(0x06);
		keyboard.Send(kForged);
		Check(keyboard.OnlyTyped(), "none when the new key was refused");
	}
	{
		Keyboard keyboard;
		keyboard.EncryptionChange(0x00, 1);
		keyboard.KeyRefresh(0x00);
		keyboard.Send(kTyped);
		keyboard.EncryptionChange(0x00, 0);
		keyboard.Send(kForged);
		Check(keyboard.OnlyTyped() && keyboard.OnlyTyped(),
			"input after a new key comes, and what came stays");
	}
	{
		const uint8 parameters[4] = { 0x00, 0x40, 0x00, 1 };
		Check(!LEEncryptedAfter(false, parameters, 3)
			&& !LEEncryptedAfter(false, parameters, 0)
			&& !LEEncryptedAfter(true, parameters, 2),
			"an event cut short: not encrypted");
	}

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}
