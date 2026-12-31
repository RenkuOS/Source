/*
 * Copyright 2007 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef _LOCALDEVICE_IMPL_H_
#define _LOCALDEVICE_IMPL_H_

#include <Locker.h>
#include <String.h>
#include <string.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/L2CAP/btL2CAP.h>
#include <bluetoothserver_p.h>
#include <bluetooth/RemoteDevice.h>
#include <ObjectList.h>

#include "LocalDeviceHandler.h"

#include "HCIDelegate.h"
#include "SmpPairing.h"
#include "HCIControllerAccessor.h"
#include "HCITransportAccessor.h"


class BondStore;


// the IO capability of a device that has not told it yet
static const uint8 kUnknownIOCapability = 0xff;

// the LE address type of a device never seen on LE
static const uint8 kNoAddressType = 0xff;

struct ServerRemoteDevice
{
						ServerRemoteDevice()
							:
							clock_offset(0),
							pscan_rep_mode(0),
							link_type(0),
							encryption_enabled(0),
							handle(0),
							is_le(false),
							address_type(kNoAddressType),
							conn_state(RemoteDevice::DISCONNECTED),
							outgoing(false),
							services_running(0),
							peer_io_capability(kUnknownIOCapability),
							hogp_running(0),
							hogp_failures(0)
						{
							memset(&bdaddr, 0, sizeof(bdaddr));
							memset(classOfDevice, 0, sizeof(classOfDevice));
							memset(&link_key, 0, sizeof(link_key));
						}

	bdaddr_t			bdaddr;
	BString     		friendly_name;
	uint16				clock_offset;
	uint8				pscan_rep_mode;
	uint8				classOfDevice[3];
	linkkey_t			link_key;
	uint8				link_type;
	uint8				encryption_enabled;

	uint16				handle;
	bool				is_le;
		// the running link is a Low Energy one (not saved: cleared when
		// the link goes down, set again by each LE Connection Complete)
	uint8				address_type;
		// of an LE peer: 0 public, 1 (static) random; kNoAddressType
		// until the device is seen on LE
	RemoteDevice::ConnectionState			conn_state;
	BMessage			services;
	bool				outgoing;
		// we opened the connection, rather than the device
	int32				services_running;
		// a services thread reads the records of the device now
	uint8				peer_io_capability;
		// told in its IO capability response, while pairing
	int32				hogp_running;
		// a HID-over-GATT worker drives the device now (set and cleared
		// atomically: the worker runs on a thread of its own)
	int32				hogp_failures;
		// workers in a row that gave the device up (no HID service, setup
		// failed); zeroed by one that served it out. The reconnect watch
		// stops trying a device after a few: without this, a bonded non-HID
		// device in range would be reconnected and dropped in a loop.
};

// no link uses it: the handles go up to 0x0eff
static const uint16 kInvalidHandle = 0xffff;

typedef BObjectList<ServerRemoteDevice> RemoteDevicesList;

static const uint32 kMsgResetComplete = 'rsCm';

// a HID-over-GATT worker gave up on its device
static const uint32 kMsgHogpFailed = 'hgFl';

// an LE Create Connection that got no LE Connection Complete in time
static const uint32 kMsgLEConnectTimeout = 'leCt';
static const bigtime_t kLEConnectTimeout = 10000000;
	// 10 s: an LE peer that advertises is found within a scan interval or
	// two, one that does not would keep the attempt (and the controller's
	// initiator state) pending forever


class LocalDeviceImpl : public LocalDeviceHandler, public SmpDelegate {

private:
	LocalDeviceImpl(HCIDelegate* hd);

public:

	// Factory methods
	static LocalDeviceImpl* CreateControllerAccessor(BPath* path);
	static LocalDeviceImpl* CreateTransportAccessor(BPath* path);
	~LocalDeviceImpl();
	void Unregister();

	void HandleEvent(struct hci_event_header* event);

	// Request handling
	status_t 	ProcessSimpleRequest(BMessage* request);

	// Connection
	void CreateConnection(BMessage* message);
	void LECreateConnection(BMessage* message);
	void LEConnectTimedOut(BMessage* message);
	void HogpFailed(BMessage* message);
	void CancelConnection(BMessage* message);
	void Disconnect(BMessage* message);
	void DisconnectAll();
	bool HasLinks();
	status_t	Reset();
	bool		CancelPendingReset();
	void		SetConnectable(bool discoverable = false);
	bool		IsDiscoverable() const { return fDiscoverable; }
	void		RequestRemoteName(ServerRemoteDevice* rd);
	void		AllowRoleSwitch();

	// steps of the set-up of a controller, a while apart from each other
	enum {
		kSetUpReadVersion = 0,
		kSetUpLocalAddress,
		kSetUpEventMask,
		kSetUpSimplePairing,
		kSetUpClassOfDevice
	};
	void		SetUpController(int32 step);
	void SetConnEncryption(uint16 handle, bool encryption_enabled);
	void		UserConfirmationReply(bdaddr_t address, bool accept);

	// SmpDelegate: raw HCI commands and the LE link of a peer, for the
	// pairing (its workers run in threads of their own)
	virtual status_t	IssueCommand(void* command, size_t size);
	virtual status_t	LeConnectionOf(const bdaddr_t& peer, uint16& _handle)
							{ return LEConnectionOf(peer, _handle); }

	ServerRemoteDevice*	RemoteDeviceByAddr(bdaddr_t bdaddr);
	ServerRemoteDevice*	RemoteDeviceByHandle(uint16 handle);
	status_t			LEConnectionOf(const bdaddr_t& peer, uint16& _handle);
							// the handle of the open LE link to \a peer
	void				AddRemoteDevice(ServerRemoteDevice* rd);
	void				RemoveRemoteDevice(ServerRemoteDevice* rd);
	RemoteDevicesList*	GetRemoteDevicesList();

private:

	RemoteDevicesList	fRemoteDevicesList;
	BLocker				fRemoteDevicesLock;
		// guards the array of fRemoteDevicesList: the HOGP/SMP workers
		// look devices up from threads of their own while the app looper
		// and the event thread add and remove entries. Taken innermost -
		// after BluetoothServer::fDevicesLock when both are held - and
		// never across IssueCommand(), a socket operation or anything
		// else that blocks. The ServerRemoteDevice objects are never
		// freed, so a pointer found under the lock outlives it.
	bool				fDiscoverable;
	int32				fResetPending;
	bool				fLEScanActive;
	BObjectList<bdaddr_t, true>	fLEReportedDevices;
		// addresses already replied during the running LE scan

	BondStore*			fBondStore;
		// acquired from the registry, shared with any other
		// LocalDeviceImpl of the same adapter address
	SmpPairing*			fSmpPairing;
		// made when Read BD_ADDR tells the address the bonds belong to
		// (the kSetUpLocalAddress step of the setup); NULL before that

	bdaddr_t			fLEConnectPeer;
	int32				fLEConnectAttempt;
	bool				fLEConnectPending;
		// the pending LE connection attempt (the controller allows only one
		// at a time: a new one is refused while this is set) and its number,
		// so the timeout of an attempt cannot cancel a later one. Set
		// exactly while the controller initiates: from the issued LE Create
		// Connection to the LE Connection Complete that ends the attempt -
		// a timed-out attempt stays pending until its cancel's completion
		// (status 0x02) arrives

	int32				fRunningWorkers;
	int32				fWorkersAborted;
		// how many HOGP workers run on threads of their own, and the flag
		// that calls them back: they hold raw pointers to fSmpPairing and,
		// through it, to this object, so the destructor cancels them and
		// waits for the count to drop before tearing anything down

	// The reconnect watch: a low-duty passive LE scan that waits for a
	// bonded LE input device (they sleep and drop the link) to advertise
	// again, so it can be connected and driven without the user asking.
	// It must not fight whoever else wants the radio: see
	// _UpdateReconnectWatch(), the one method that moves this.
	enum {
		kWatchOff,		// nothing bonded and disconnected to wait for
		kWatchArmed,	// the watch scan runs in the controller
		kWatchPaused	// an inquiry or an LE connect owns the radio
	};
	int32				fReconnectWatch;

	void SaveRemoteDevices();
	void _WriteClassOfDevice();
	void LoadRemoteDevices();

	void _LinkUp(ServerRemoteDevice* rd, uint16 handle);
	void _LinkDown(ServerRemoteDevice* rd);
	void _SpawnHogpWorker(ServerRemoteDevice* rd);

	void HandleUnexpectedEvent(struct hci_event_header* event);
	void HandleExpectedRequest(struct hci_event_header* event,
		BMessage* request);

	// Events handling
	void CommandComplete(struct hci_ev_cmd_complete* event, BMessage* request,
		int32 index);
	void CommandStatus(struct hci_ev_cmd_status* event, BMessage* request,
		int32 index);

	void NumberOfCompletedPackets(struct hci_ev_num_comp_pkts* event);

	// Inquiry
	void InquiryResult(uint8* numberOfResponses, size_t length,
		BMessage* request);
	void InquiryResultWithRSSI(uint8* numberOfResponses, size_t length,
		BMessage* request);
	void ExtendedInquiryResult(uint8* numberOfResponses, size_t length,
		BMessage* request);
	void ParseEIR(const uint8* eir, BMessage& reply);
	void InquiryComplete(uint8* status, BMessage* request);

	// LE scan, ridden along with the inquiry
	bool _IsLESupported();
	void _StartLEScan();
	void _StartLEScanWith(uint16 interval, uint16 window);
	void _StopLEScan();

	// the reconnect watch over the bonded LE input devices
	bool _WantsReconnect(const bdaddr_t& address);
	bool _HasWatchedLEDevices();
	void _UpdateReconnectWatch();
	void LEMetaEvent(struct hci_event_header* event, BMessage* request);
	void LEAdvertisingReport(uint8* data, size_t length, BMessage* request);
	void RemoteNameRequestComplete(struct hci_ev_remote_name_request_complete_reply*
		remotename, BMessage* request);

	// Connection
	void Authenticate(uint16 handle);
	void ConnectionComplete(struct hci_ev_conn_complete* event);
	void HandleLEConnectionComplete(
		struct hci_ev_le_connection_complete* event);
	void ConnectionRequest(struct hci_ev_conn_request* event, BMessage* request);
	void DisconnectionComplete(struct hci_ev_disconnection_complete_reply* event);

	// Pairing
	void PinCodeRequest(struct hci_ev_pin_code_req* event, BMessage* request);
	void RoleChange(struct hci_ev_role_change* event, BMessage* request);
	void LinkKeyNotify(struct hci_ev_link_key_notify* event, BMessage* request);
	void ReturnLinkKeys(struct hci_ev_return_link_keys* returnedKeys);

	void LinkKeyRequested(struct hci_ev_link_key_req* keyReqyested,
		BMessage* request);

	void PageScanRepetitionModeChange(struct hci_ev_page_scan_rep_mode_change* event,
		BMessage* request);
	void MaxSlotChange(struct hci_ev_max_slot_change* event, BMessage* request);

	void HardwareError(struct hci_ev_hardware_error* event);

	// Simple Secure Pairing
	void IOCapabilityRequest(struct hci_ev_io_capability_request* event,
		BMessage* request);
	void IOCapabilityResponse(struct hci_ev_io_capability_response* event,
		BMessage* request);
	void UserConfirmationRequest(struct hci_ev_user_confirmation_request* event, BMessage* request);
	void PairingDataRequest(uint8 eventCode, bdaddr_t address,
		BMessage* request);
	void SimplePairingComplete(struct hci_ev_simple_pairing_complete* event,
		BMessage* request);
	void AuthComplete(struct hci_ev_auth_complete* eventData, BMessage* request);

	void EncryptChange(struct hci_ev_encrypt_change* eventData);
};

#endif
