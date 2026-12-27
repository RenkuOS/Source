/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef DEVICE_WORKER_H
#define DEVICE_WORKER_H


#include <Looper.h>
#include <MediaNode.h>
#include <Messenger.h>
#include <String.h>


// to the worker; those about audio carry the "name" of the device
static const uint32 kMsgWorkConnect = 'wkCo';		// "connect" (bool)
static const uint32 kMsgWorkForget = 'wkFo';
static const uint32 kMsgWorkAudioInfo = 'wkAi';
static const uint32 kMsgWorkAudioOutput = 'wkAo';
static const uint32 kMsgWorkVolume = 'wkVo';		// "percent" (float)

// from the worker
static const uint32 kMsgForgetDone = 'wdFo';		// "status" (int32)
static const uint32 kMsgVolumeDone = 'wdVo';
static const uint32 kMsgAudioInfo = 'wdAi';
	// "found" (bool): the device has an audio output; "current" (bool): it is
	// that of the system; "percent" (float), if it has a volume


/*!	Does for a device window what waits for somebody else: the kit asks the
	Bluetooth server, and the media kit the nodes, which may not answer. The
	window goes on meanwhile.
*/
class DeviceWorker : public BLooper {
public:
								DeviceWorker(const char* address,
									const BMessenger& window);

	virtual	void				MessageReceived(BMessage* message);

private:
			void				_Connect(bool connect);
			void				_Forget();
			void				_SendAudioInfo(const char* name);
			void				_UseAsAudioOutput(const char* name);
			void				_SetVolume(const char* name, float percent);
			bool				_FindOutput(const char* name,
									media_node* node);

private:
			BString				fAddress;
			BMessenger			fWindow;
};


#endif	// DEVICE_WORKER_H
