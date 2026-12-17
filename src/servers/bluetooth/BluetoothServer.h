/*
 * Copyright 2007 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef _BLUETOOTH_SERVER_APP_H
#define _BLUETOOTH_SERVER_APP_H

#include <stdlib.h>

#include <Application.h>
#include <Locker.h>
#include <ObjectList.h>
#include <OS.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <bluetooth/HCI/btHCI_command.h>

#include "BondStore.h"
#include "DeviceCache.h"
#include "DeviceManager.h"
#include "KeyVault.h"

class SDPClient;
#include "HCIDelegate.h"
#include "LocalDeviceImpl.h"
#include "SDPServer.h"
#include "SDPClient.h"

#include <PortListener.h>

#define BT "bluetooth_server: "

typedef enum {
	BLACKBOARD_GENERAL = 0,
	BLACKBOARD_DEVICEMANAGER,
	BLACKBOARD_KIT,
	BLACKBOARD_SDP,
	// more blackboards
	BLACKBOARD_END
} BluetoothServerBlackBoardIndex;

#define BLACKBOARD_LD(X) (BLACKBOARD_END+X-HCI_DEVICE_INDEX_OFFSET)

// a controller went away: the devices are looked for again, the controller
// may come back on the bus under another name
static const uint32 kMsgRescanDevices = 'btRS';

typedef BObjectList<LocalDeviceImpl> LocalDevicesList;
typedef BObjectList<BMessenger> WatchersList;
typedef PortListener<struct hci_event_header, 
	HCI_MAX_EVENT_SIZE, // Event Body can hold max 255 + 2 header
	24					// Some devices have sent chunks of 24 events(inquiry result)
	> BluetoothPortListener;

class BluetoothServer : public BApplication, public BondStore::Listener
{
public:

	BluetoothServer();

	virtual bool QuitRequested(void);
	virtual void ArgvReceived(int32 argc, char **argv);
	virtual void ReadyToRun(void);


	virtual void AppActivated(bool act);
	virtual void MessageReceived(BMessage *message);

	// scripting, for hey and the like (Scripting.cpp)
	virtual BHandler* ResolveSpecifier(BMessage* message, int32 index,
		BMessage* specifier, int32 what, const char* property);
	virtual status_t GetSupportedSuites(BMessage* data);

	static int32 SDPServerThread(void* data);
	
	/* Messages reply */
	status_t	HandleLocalDevicesCount(BMessage* message, BMessage* reply);
	status_t    HandleAcquireLocalDevice(BMessage* message, BMessage* reply);
	
	status_t    HandleGetProperty(BMessage* message, BMessage* reply);
	status_t    HandleSimpleRequest(BMessage* message, BMessage* reply);

	void		NotifyWatchers(BMessage* notice);
	void		StartServices(ServerRemoteDevice* rd);
	// only reads them, for a device that connected to us
	void		ReadServices(ServerRemoteDevice* rd);
	void		DiscoverServices(ServerRemoteDevice* rd);
	void		NotifyServices(ServerRemoteDevice* rd);

    LocalDeviceImpl*    LocateLocalDeviceImpl(hci_id hid);

	// The bonds and the known devices of a controller address, for as long
	// as the server runs: a controller that comes back on the bus takes
	// the same ones again, so that two never write the same files.
	BondStore*			BondStoreFor(const bdaddr_t& adapter);
	DeviceCache*		DeviceCacheFor(const bdaddr_t& adapter);

	// BondStore::Listener: told to the watchers from the looper
	virtual	void		BondChanged(const bdaddr_t& adapter,
							const bdaddr_t& remote, int32 change);

	bool				LinkSecurity(const bdaddr_t& address, bool& bonded,
							bool& encrypted, bool authenticate);

	/*!	The local devices and their remote devices are used by the looper
		and by the thread that receives the events of the controllers:
		both hold this lock while they do.
	*/
	BLocker&			DevicesLock() { return fDevicesLock; }

private:

	static status_t		_ServicesThread(void* data);
	static status_t		_ReadServicesThread(void* data);

	void				_AddLocalDevice(const char* path);
	void				_RemoveLocalDevice(LocalDeviceImpl* device);
	LocalDeviceImpl*	_LocalDeviceByPath(const char* path);
	void				_RescanDevices();
	void				_KeepServiceClasses(ServerRemoteDevice* rd,
							SDPClient& client);

	LocalDeviceImpl*	LocateDelegateFromMessage(BMessage* message);

	bool				_HandleScripting(BMessage* message);
	ServerRemoteDevice*	_FindDevice(LocalDeviceImpl* local,
							BMessage* specifier, int32 what);

	void 				ShowWindow(BWindow* pWindow);

	void				_InstallDeskbarIcon();
	void				_RemoveDeskbarIcon();

	status_t			_StateDirectory(BPath& path);
	void				_ImportPairedDevicesFile(BondStore* bonds,
							DeviceCache* devices);
	void				_RetirePairedDevicesFile();

	BLocker				fDevicesLock;
	LocalDevicesList   	fLocalDevicesList;
	WatchersList		fWatchersList;


	// Notification system
	BluetoothPortListener*	fEventListener2;
	
	DeviceManager*			fDeviceManager;
	
	BPoint 					fCenter;
	
	SDPServer*              fSDPServer;
	SDPClient*				fSDPClient;

	BLocker					fStoresLock;
	KeyVault*				fKeyVault;
	BObjectList<BondStore, true> fBondStores;
	BObjectList<DeviceCache, true> fDeviceCaches;
};

#endif
