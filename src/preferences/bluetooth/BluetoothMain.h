/*
 * Copyright 2008-09, Oliver Ruiz Dorantes, <oliver.ruiz.dorantes_at_gmail.com>
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef BLUETOOTH_MAIN_H
#define BLUETOOTH_MAIN_H

#include <Application.h>
#include <Message.h>
#include <Messenger.h>

class BluetoothApplication : public BApplication
{
public:
				 BluetoothApplication();
	virtual void ReadyToRun();
	virtual void MessageReceived(BMessage*);
	virtual void AboutRequested();

private:
	void		_ShowDevice(BMessage* message);

private:
	BMessenger	fWindow;
	BMessage	fDeviceWindows;
		// a messenger for each, by the address of its device
};

#endif
