/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	LE pairing (part of the LE manager): asked for by the user
	(BT_MSG_LE_PAIR), or by a device without a bond (a Security Request),
	with the SMP initiator; the keys the device distributes; the bond.
*/


#include "LEManagerPrivate.h"

#include <errno.h>
#include <new>
#include <stdio.h>

#include <Alert.h>
#include <Autolock.h>
#include <String.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetoothserver_p.h>

#include "LESMPChannel.h"
#include "LESMPInitiator.h"
#include "PairingConfirmationWindow.h"


using namespace Bluetooth;


// #pragma mark - the user's part


/*!	The user's part in a pairing (LESMPUserAgent). The policy is the one of
	BR/EDR pairing (#1941): Secure Connections Just Works goes ahead without
	asking only when the user started the pairing; when the device started
	it, the user is asked whether to pair at all. Legacy Just Works, which
	does not protect the link, is always asked about. A number to compare is
	always shown; a passkey the device is to type is shown until the
	pairing ends.
*/
class LEAgent : public LESMPUserAgent {
public:
	LEAgent(LEManager* manager, hci_id hid, const bdaddr_t& address,
		bool userStarted, const BMessenger* listener)
		:
		fManager(manager),
		fHid(hid),
		fAddress(address),
		fUserStarted(userStarted),
		fListener(listener),
		fPasskeyAlert()
	{
	}

	virtual bool Confirm(LESMPMethod method, uint32 value, bigtime_t deadline)
	{
		if (method == LE_SMP_JUST_WORKS && fUserStarted) {
			LOG(LE_LOG_INFO, "Just Works, asked for by the user: accepted");
			return true;
		}
		LOG(LE_LOG_INFO, "asking the user (%s)",
			method == LE_SMP_JUST_WORKS ? "pair?" : "compare the numbers");
		return fManager->Confirm(fHid, fAddress, value,
			method == LE_SMP_NUMERIC_COMPARISON, NULL, deadline);
	}

	virtual bool ConfirmUnprotected(bigtime_t deadline)
	{
		LOG(LE_LOG_INFO, "legacy Just Works: asking the user");
		char address[18];
		BString question;
		question.SetToFormat("Pair with %s without protection? Anyone who "
			"records this pairing can read the connection.",
			LEAddressString(fAddress.b, address));
		return fManager->Confirm(fHid, fAddress, 0, false, question.String(),
			deadline);
	}

	virtual void DisplayPasskey(uint32 passkey)
	{
		// Logitech's left and right clicks are for pairing with its Bolt
		// receiver (HID++), not for Bluetooth: here a passkey is six digits.
		// It is the key of a legacy pairing: never logged.
		char address[18];
		LOG(LE_LOG_INFO, "a passkey for %s to type: shown to the user",
			LEAddressString(fAddress.b, address));
		if (fListener != NULL) {
			BMessage progress(BT_MSG_LE_PAIR_PROGRESS);
			progress.AddInt32("stage", LE_PAIRING_SMP_CONFIRM);
			progress.AddInt32("passkey", passkey);
			fListener->SendMessage(&progress, (BHandler*)NULL,
				kListenerTimeout);
		}
		BString text;
		text.SetToFormat("Type %06" B_PRIu32 " on %s, then press Enter.",
			passkey, address);
		BAlert* alert = new BAlert("Bluetooth pairing", text.String(), "OK");
		fPasskeyAlert = BMessenger(alert);
		alert->Go(NULL);
	}

	virtual void Finished(status_t status)
	{
		// the user may have closed it already
		if (fPasskeyAlert.IsValid())
			fPasskeyAlert.SendMessage(B_QUIT_REQUESTED);
	}

private:
	LEManager*			fManager;
	hci_id				fHid;
	bdaddr_t			fAddress;
	bool				fUserStarted;
	const BMessenger*	fListener;
	BMessenger			fPasskeyAlert;
};


// #pragma mark - pairing


void
LEManager::Pair(BMessage* request)
{
	BAutolock locker(fLock);
	thread_id thread = fQuitting ? B_NOT_ALLOWED
		: spawn_thread(_PairThread, "le pairing", B_NORMAL_PRIORITY, request);
	if (thread >= 0 && !_AddWorker(thread)) {
		kill_thread(thread);
		thread = B_NO_MEMORY;
	}
	if (thread < 0) {
		BMessage reply(B_REPLY);
		reply.AddInt32("status", thread);
		request->SendReply(&reply);
		delete request;
		return;
	}
	resume_thread(thread);
}


status_t
LEManager::_PairThread(void* data)
{
	BMessage* request = (BMessage*)data;
	LEManager* manager = Default();
	if (manager != NULL)
		manager->_Pair(request);
	delete request;
	if (manager != NULL)
		manager->_WorkerDone();
	return B_OK;
}


/*!	A pairing the user asked for (BT_MSG_LE_PAIR): connect, pair, encrypt,
	take the device's keys, bond, then serve the link.
*/
status_t
LEManager::_Pair(BMessage* request)
{
	int32 hid;
	const void* data;
	ssize_t size;
	uint8 type;
	BMessenger listener;
	status_t status = B_OK;
	if (request->FindInt32("hci_id", &hid) != B_OK
		|| request->FindData("address", B_ANY_TYPE, &data, &size) != B_OK
		|| size != sizeof(bdaddr_t)
		|| request->FindUInt8("address_type", &type) != B_OK
		|| type > 1)
		status = B_BAD_VALUE;
	request->FindMessenger("listener", &listener);
	bigtime_t reportUntil = system_time()
		+ (bigtime_t)request->GetInt32("report_seconds", 0) * 1000000;

	// the request is answered at once, the rest goes to the listener
	BMessage reply(B_REPLY);
	reply.AddInt32("status", status);
	request->SendReply(&reply);
	if (status != B_OK)
		return status;

	bdaddr_t address;
	memcpy(&address, data, sizeof(address));
	char text[18];
	LOG(LE_LOG_INFO, "pairing with %s (%s), asked for by the user",
		LEAddressString(address.b, text), type != 0 ? "random" : "public");

	BMessage result(BT_MSG_LE_PAIR_RESULT);
	LELink* link = NULL;
	status = _Connect(hid, address, type, &link);
	if (status != B_OK) {
		result.AddInt32("status", status);
		result.AddString("detail", "No connection to the device.");
		listener.SendMessage(&result, (BHandler*)NULL, kListenerTimeout);
		return status;
	}

	BMessage progress(BT_MSG_LE_PAIR_PROGRESS);
	progress.AddInt32("stage", LE_PAIRING_CONNECT);
	listener.SendMessage(&progress, (BHandler*)NULL, kListenerTimeout);

	bdaddr_t local;
	LEAgent agent(this, hid, address, true, &listener);
	LESMPOptions options;
	options.ioCapability = LE_SMP_IO_DISPLAY_YES_NO;
	options.mitm = true;
	options.secureConnections = true;
	options.allowLegacy = request->GetBool("allow_legacy", false);
	options.responderKeys = LE_SMP_KEY_ENCRYPTION | LE_SMP_KEY_IDENTITY;
	LESMPResult outcome;
	memset(&outcome, 0, sizeof(outcome));
	char detail[256] = "";
	status = _Attach(link);
	if (status == B_OK && !_LocalAddress(hid, local)) {
		status = B_NO_INIT;
		strlcpy(detail, "The address of the controller is not known.",
			sizeof(detail));
	}
	if (status == B_OK) {
		status = LESMPPairAsInitiator(link->smp[0], local.b, 0, address.b,
			type, options, &agent, outcome, &listener, detail,
			sizeof(detail));
	}

	char response[64] = "";
	for (int i = 0; i < 7; i++) {
		snprintf(response + 3 * i, sizeof(response) - 3 * i, " %02x",
			outcome.response[i]);
	}
	LOG(LE_LOG_INFO, "the device's Pairing Response:%s (IO capability %u, "
		"AuthReq 0x%02x)", response, outcome.response[1],
		outcome.response[3]);

	bool bonded = false;
	if (status == B_OK) {
		status = _Secure(link, outcome, bonded);
		if (status != B_OK && detail[0] == '\0') {
			strlcpy(detail, "The link could not be encrypted, or the "
				"device's keys did not come.", sizeof(detail));
		}
	}
	SMPClearSecret(outcome.key, sizeof(outcome.key));

	LOG(status == B_OK ? LE_LOG_INFO : LE_LOG_ERROR, "pairing with %s: %s%s%s",
		text, status == B_OK ? "done" : strerror(status),
		detail[0] != '\0' ? ": " : "", detail);
	result.AddInt32("status", status);
	result.AddString("detail", detail);
	result.AddData("pairing_response", B_RAW_TYPE, outcome.response,
		sizeof(outcome.response));
	result.AddInt32("method", outcome.method);
	result.AddBool("secure_connections", outcome.secureConnections);
	result.AddBool("authenticated", outcome.authenticated);
	result.AddBool("bonded", bonded);

	if (status != B_OK) {
		uint8 disconnect[3] = { (uint8)link->handle, (uint8)(link->handle >> 8),
			kAuthenticationFailure };
		_Command(hid, PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT),
			disconnect, sizeof(disconnect));
		listener.SendMessage(&result, (BHandler*)NULL, kListenerTimeout);
		_Release(link);
		return status;
	}

	_RunLink(link, &listener, reportUntil, &result);
	_Release(link);
	return B_OK;
}


/*!	A device without a bond asked for security (a Security Request): it is
	paired after the user agrees (LEAgent::Confirm()), with LE Secure
	Connections only, as nobody agreed to less beforehand.
*/
status_t
LEManager::_PairForDevice(LELink* link)
{
	bdaddr_t local;
	if (!_LocalAddress(link->hid, local))
		return B_NO_INIT;

	LEAgent agent(this, link->hid, link->address, false, NULL);
	LESMPOptions options;
	options.ioCapability = LE_SMP_IO_DISPLAY_YES_NO;
	options.mitm = true;
	options.secureConnections = true;
	options.allowLegacy = false;
	LESMPResult outcome;
	memset(&outcome, 0, sizeof(outcome));
	char detail[256] = "";
	status_t status = LESMPPairAsInitiator(link->smp[0], local.b, 0,
		link->address.b, link->addressType, options, &agent, outcome, NULL,
		detail, sizeof(detail));
	bool bonded = false;
	if (status == B_OK)
		status = _Secure(link, outcome, bonded);
	SMPClearSecret(outcome.key, sizeof(outcome.key));
	LOG(status == B_OK ? LE_LOG_INFO : LE_LOG_ERROR, "pairing the device "
		"asked for: %s%s%s", strerror(status), detail[0] != '\0' ? ": " : "",
		detail);
	return status;
}


/*!	After a pairing: encrypts the link with its key, takes the keys the
	device distributes, and keeps the bond when both sides asked for one
	and there is a long term key (the Secure Connections key, or the one
	the device sent): a legacy pairing without one leaves no key to bond
	with.
*/
status_t
LEManager::_Secure(LELink* link, const LESMPResult& outcome, bool& _bonded)
{
	_bonded = false;
	static const uint8 kZero[8] = { 0 };
	status_t status = _Encrypt(link, outcome.key, 0, kZero);
	if (status != B_OK)
		return status;

	LEBond bond;
	bond.address = link->address;
	bond.addressType = link->addressType;
	bond.keySize = outcome.keySize;
	bond.secureConnections = outcome.secureConnections;
	bond.authenticated = outcome.authenticated;
	if (outcome.secureConnections)
		memcpy(bond.ltk, outcome.key, sizeof(bond.ltk));
	status = _ReceiveKeys(link, outcome.responderKeys, bond);

	uint8 any = 0;
	for (size_t i = 0; i < sizeof(bond.ltk); i++)
		any |= bond.ltk[i];
	if (status == B_OK && outcome.bonding && any != 0
		&& (outcome.secureConnections
			|| (outcome.responderKeys & LE_SMP_KEY_ENCRYPTION) != 0)) {
		_bonded = fBonds.Put(bond) == B_OK;
		// it comes back on its own from now on
		if (_bonded)
			_RefreshAutoConnect(link->hid);
	}
	SMPClearSecret(bond.ltk, sizeof(bond.ltk));
	SMPClearSecret(bond.irk, sizeof(bond.irk));
	return status;
}


/*!	The keys the device distributes once the link is encrypted (Core 5.4,
	Vol 3, Part H, 3.6): the LTK with its EDIV and Rand (legacy pairing),
	its IRK and identity address. A signing key is not asked for.
*/
status_t
LEManager::_ReceiveKeys(LELink* link, uint8 keys, LEBond& bond)
{
	bool needEncryption = (keys & LE_SMP_KEY_ENCRYPTION) != 0;
	bool needIdentity = (keys & LE_SMP_KEY_IDENTITY) != 0;
	bool gotLTK = false;
	bool gotIRK = false;
	bigtime_t deadline = system_time() + kSMPTimeout;
	while (needEncryption || needIdentity) {
		uint8 packet[32];
		size_t length;
		status_t status = SMPReceive(link->smp[0], packet, sizeof(packet),
			length, deadline);
		if (status != B_OK)
			return status;
		switch (packet[0]) {
			case LE_SMP_ENCRYPTION_INFORMATION:
				if (length >= 17) {
					memcpy(bond.ltk, packet + 1, 16);
					gotLTK = true;
				}
				break;
			case LE_SMP_CENTRAL_IDENTIFICATION:
				if (length >= 11 && gotLTK) {
					bond.ediv = packet[1] | packet[2] << 8;
					memcpy(bond.rand, packet + 3, 8);
					needEncryption = false;
				}
				break;
			case LE_SMP_IDENTITY_INFORMATION:
				if (length >= 17) {
					memcpy(bond.irk, packet + 1, 16);
					gotIRK = true;
				}
				break;
			case LE_SMP_IDENTITY_ADDRESS:
				if (length >= 8 && gotIRK) {
					bond.hasIRK = true;
					bond.hasIdentity = true;
					bond.identityType = packet[1] & 1;
					memcpy(&bond.identity, packet + 2, sizeof(bdaddr_t));
					needIdentity = false;
				}
				break;
			case LE_SMP_PAIRING_FAILED:
				return B_PERMISSION_DENIED;
			default:
				break;
		}
		SMPClearSecret(packet, sizeof(packet));
	}
	return B_OK;
}


// #pragma mark - connecting


/*!	LE Create Connection to \a address, one attempt at a time, cancelled
	after kConnectTimeout. The accept list connection of the bonded devices
	is paused meanwhile: cancelled, and its end waited for, as the
	controller takes one LE Create Connection at a time.
*/
status_t
LEManager::_Connect(hci_id hid, const bdaddr_t& address, uint8 type,
	LELink** _link)
{
	{
		BAutolock locker(fLock);
		if (fConnectingHid >= 0)
			return B_BUSY;
		LELink* existing = _FindLink(address);
		if (existing != NULL) {
			// already connected (bt_le_probe -c, or the device came back)
			existing->references++;
			*_link = existing;
			return B_OK;
		}
		fConnectingHid = hid;
		fConnectingAddress = address;
		fConnectedLink = NULL;
		fConnectStatus = kNoStatus;
		while (acquire_sem_etc(fConnected, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
			;
	}
	_PauseAutoConnect(hid);
	{
		// what the cancel of the accept list connection left behind
		BAutolock locker(fLock);
		while (acquire_sem_etc(fConnected, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
			;
		fConnectStatus = kNoStatus;
		fConnectIssued = true;
	}

	hci_cp_le_create_conn create;
	memset(&create, 0, sizeof(create));
	create.scan_interval = B_HOST_TO_LENDIAN_INT16(0x0060);
	create.scan_window = B_HOST_TO_LENDIAN_INT16(0x0030);
	create.filter_policy = 0;
	create.peer_address_type = type;
	create.peer_address = address;
	create.own_address_type = 0;
	create.interval_min = B_HOST_TO_LENDIAN_INT16(kIntervalMin);
	create.interval_max = B_HOST_TO_LENDIAN_INT16(kIntervalMax);
	create.supervision_timeout = B_HOST_TO_LENDIAN_INT16(kSupervisionTimeout);
	status_t status = _Command(hid,
		PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN), &create,
		sizeof(create));
	if (status == B_OK) {
		status = acquire_sem_etc(fConnected, 1, B_RELATIVE_TIMEOUT,
			kConnectTimeout);
		if (status == B_TIMED_OUT) {
			LOG(LE_LOG_INFO, "no connection in %d s: cancelled",
				(int)(kConnectTimeout / 1000000));
			_Command(hid, PACK_OPCODE(OGF_LE_CONTROL,
				OCF_LE_CREATE_CONN_CANCEL), NULL, 0);
			acquire_sem_etc(fConnected, 1, B_RELATIVE_TIMEOUT,
				kCancelTimeout);
		}
	}

	fLock.Lock();
	LELink* link = fConnectedLink;
	fConnectingHid = -1;
	fConnectIssued = false;
	fConnectedLink = NULL;
	fLock.Unlock();

	// the bonded devices may come back again
	_ResumeAutoConnect(hid);

	if (link == NULL)
		return status != B_OK ? status : B_ERROR;
	*_link = link;
	return B_OK;
}


// #pragma mark - the user's answers


/*!	Asks the user (PairingConfirmationWindow: the number to compare with
	\a showCode, else whether to pair, or \a question) and waits for the
	answer until \a deadline; no answer is a no. The window answers with
	the id of the question: an answer that comes too late finds none.
*/
bool
LEManager::Confirm(hci_id hid, const bdaddr_t& address, uint32 value,
	bool showCode, const char* question, bigtime_t deadline)
{
	Question* entry = new(std::nothrow) Question;
	if (entry == NULL)
		return false;
	entry->accept = false;
	entry->answered = create_sem(0, "le pairing answer");
	{
		BAutolock locker(fLock);
		if (fQuitting || entry->answered < 0) {
			if (entry->answered >= 0)
				delete_sem(entry->answered);
			delete entry;
			return false;
		}
		entry->id = fNextQuestion++;
		fQuestions.AddItem(entry);
	}

	char name[18];
	LEAddressString(address.b, name);
	PairingConfirmationWindow* window = new PairingConfirmationWindow(hid,
		address, value, name, showCode, question, entry->id);
	BMessenger windowMessenger(window);
	window->Show();

	acquire_sem_etc(entry->answered, 1, B_ABSOLUTE_TIMEOUT, deadline);

	fLock.Lock();
	fQuestions.RemoveItem(entry);
	bool accept = entry->accept;
	fLock.Unlock();
	delete_sem(entry->answered);
	delete entry;

	// still open when the pairing gave up: its answer would find nothing
	if (windowMessenger.IsValid())
		windowMessenger.SendMessage(B_QUIT_REQUESTED);
	return accept;
}


/*!	The answer of the window of the question \a id; an answer to a question
	that gave up is dropped.
*/
void
LEManager::ConfirmationReply(int32 id, bool accept)
{
	BAutolock locker(fLock);
	for (int32 i = 0; i < fQuestions.CountItems(); i++) {
		Question* question = fQuestions.ItemAt(i);
		if (question->id != id)
			continue;
		question->accept = accept;
		release_sem(question->answered);
		return;
	}
}
