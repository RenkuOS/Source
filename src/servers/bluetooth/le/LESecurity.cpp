/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	The workers that serve LE links (part of the LE manager), and the
	encryption of a link with the key of its bond.
*/


#include "LEManagerPrivate.h"

#include <new>

#include <Autolock.h>

#include <bluetooth/bluetooth_error.h>
#include <bluetooth/HCI/btHCI_command.h>

#include "LESMPChannel.h"


using namespace Bluetooth;


/*!	Starts a thread serving \a link (_Serve()), with a reference of its
	own. Called with fLock held.
*/
void
LEManager::_StartWorker(LELink* link, bool asked, const char* name)
{
	ServeJob* job = new(std::nothrow) ServeJob;
	if (job == NULL)
		return;
	job->manager = this;
	job->link = link;
	job->asked = asked;
	thread_id thread = spawn_thread(_ServeThread, name, B_NORMAL_PRIORITY,
		job);
	if (thread < 0 || !_AddWorker(thread)) {
		if (thread >= 0)
			kill_thread(thread);
		delete job;
		return;
	}
	link->references++;
	resume_thread(thread);
}


status_t
LEManager::_ServeThread(void* data)
{
	ServeJob* job = (ServeJob*)data;
	job->manager->_Serve(job->link, job->asked);
	job->manager->_WorkerDone();
	delete job;
	return B_OK;
}


/*!	Takes note of a thread serving a link, so that Stop() waits for it.
	Called with fLock held.
*/
bool
LEManager::_AddWorker(thread_id thread)
{
	return fWorkers.AddItem((void*)(addr_t)thread);
}


/*!	The calling worker ends: nothing of the manager may be used after. */
void
LEManager::_WorkerDone()
{
	BAutolock locker(fLock);
	fWorkers.RemoveItem((void*)(addr_t)find_thread(NULL));
}


/*!	A link that came up without the user asking: a bonded device that came
	back is encrypted with its key and served; a device that asked for
	security (a Security Request) is paired after the user agrees.
*/
void
LEManager::_Serve(LELink* link, bool asked)
{
	status_t status = _Attach(link);
	if (status == B_OK)
		status = _SecureWithBond(link);
	if (status == B_ENTRY_NOT_FOUND && asked)
		status = _PairForDevice(link);

	if (status == B_OK)
		_RunLink(link, NULL, 0, NULL);
	else
		_Disconnect(link);
	_Release(link);
}


/*!	Ends a link that is not secured. */
void
LEManager::_Disconnect(LELink* link)
{
	if (link->gone)
		return;
	uint8 disconnect[3] = { (uint8)link->handle, (uint8)(link->handle >> 8),
		kAuthenticationFailure };
	_Command(link->hid, PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT),
		disconnect, sizeof(disconnect));
}


/*!	Encrypts the link with the key of its bond, if it has one
	(B_ENTRY_NOT_FOUND if not). A device that lost the bond answers with
	"PIN or Key Missing": the bond is kept, the user may pair again.
*/
status_t
LEManager::_SecureWithBond(LELink* link)
{
	LEBond bond;
	if (!fBonds.Find(link->address, link->addressType, bond))
		return B_ENTRY_NOT_FOUND;
	char address[18];
	LOG(LE_LOG_INFO, "%s is bonded: encrypting with its key",
		LEAddressString(link->address.b, address));
	status_t status = _Encrypt(link, bond.ltk, bond.ediv, bond.rand);
	SMPClearSecret(bond.ltk, sizeof(bond.ltk));
	return status;
}


/*!	LE Start Encryption, then the Encryption Change event. */
status_t
LEManager::_Encrypt(LELink* link, const uint8 ltk[16], uint16 ediv,
	const uint8 rand[8])
{
	hci_cp_le_start_encryption command;
	command.handle = B_HOST_TO_LENDIAN_INT16(link->handle);
	memcpy(command.rand, rand, sizeof(command.rand));
	command.ediv = B_HOST_TO_LENDIAN_INT16(ediv);
	memcpy(command.ltk, ltk, sizeof(command.ltk));

	fLock.Lock();
	link->encrypting = true;
	link->encryptStatus = kNoStatus;
	link->encrypted = false;
	fLock.Unlock();

	status_t status = _Command(link->hid,
		PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_START_ENCRYPTION), &command,
		sizeof(command));
	SMPClearSecret(command.ltk, sizeof(command.ltk));
	if (status != B_OK)
		return status;

	bigtime_t deadline = system_time() + kEncryptTimeout;
	while (true) {
		fLock.Lock();
		uint8 result = link->encryptStatus;
		bool encrypted = link->encrypted;
		bool gone = link->gone;
		fLock.Unlock();
		if (gone)
			return B_DEV_NOT_READY;
		if (result != kNoStatus) {
			if (result != BT_OK || !encrypted) {
				LOG(LE_LOG_ERROR, "encryption failed: 0x%02x", result);
				return B_PERMISSION_DENIED;
			}
			LOG(LE_LOG_INFO, "link %#x encrypted", link->handle);
			return B_OK;
		}
		if (acquire_sem_etc(link->changed, 1, B_ABSOLUTE_TIMEOUT, deadline)
				== B_TIMED_OUT)
			return B_TIMED_OUT;
	}
}
