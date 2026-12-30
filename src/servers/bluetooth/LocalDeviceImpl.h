/*
 * Copyright 2007 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef _LOCALDEVICE_IMPL_H_
#define _LOCALDEVICE_IMPL_H_

#include <String.h>
#include <string.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/L2CAP/btL2CAP.h>
#include <bluetoothserver_p.h>
#include <bluetooth/RemoteDevice.h>
#include <ObjectList.h>

#include "BondStore.h"
#include "DeviceCache.h"
#include "LocalDeviceHandler.h"

#include "HCIDelegate.h"
#include "HCIControllerAccessor.h"
#include "HCITransportAccessor.h"


// no link uses it: the handles go up to 0x0eff
static const uint16 kInvalidHandle = 0xffff;


struct ServerRemoteDevice
{
						ServerRemoteDevice()
							:
							clock_offset(0),
							pscan_rep_mode(0),
							link_type(0),
							serviceClassCount(0),
							encryption_enabled(0),
							keySizeChecked(false),
							autoPinTried(false),
							remoteIOKnown(false),
							remoteIOCapability(0),
							remoteAuthentication(0),
							handle(kInvalidHandle),
							conn_state(RemoteDevice::DISCONNECTED),
							outgoing(false),
							announced(false),
							services_running(0)
						{
							memset(&bdaddr, 0, sizeof(bdaddr));
							memset(classOfDevice, 0, sizeof(classOfDevice));
							memset(serviceClasses, 0, sizeof(serviceClasses));
						}

	bdaddr_t			bdaddr;
	BString     		friendly_name;
	uint16				clock_offset;
	uint8				pscan_rep_mode;
	uint8				classOfDevice[3];
	uint8				link_type;
		// the kind of the link, ACL or SCO
	uint16				serviceClasses[16];
	uint8				serviceClassCount;
		// the classes of its SDP records (Audio Sink, HID...), as the
		// device cache keeps them; 0 if unknown
	uint8				encryption_enabled;
	bool				keySizeChecked;
		// the encryption key is long enough: the services may start
	bool				autoPinTried;
		// "0000" was offered for a legacy pairing, nobody typed it
	bool				remoteIOKnown;
	uint8				remoteIOCapability;
	uint8				remoteAuthentication;
		// what the device told of itself for a simple pairing

	uint16				handle;
	RemoteDevice::ConnectionState			conn_state;
	BMessage			services;
	bool				outgoing;
		// we opened the connection, rather than the device
	bool				announced;
		// the user was told that the device is connected
	int32				services_running;
		// a services thread reads the records of the device now
};


// sent to the server when a command of the controller setup got no answer
static const uint32 kMsgInitTimeout = 'btIT';

typedef BObjectList<ServerRemoteDevice> RemoteDevicesList;

class LocalDeviceImpl : public LocalDeviceHandler {

private:
	LocalDeviceImpl(HCIDelegate* hd);

public:

	// Factory methods
	static LocalDeviceImpl* CreateControllerAccessor(BPath* path);
	static LocalDeviceImpl* CreateTransportAccessor(BPath* path);
	~LocalDeviceImpl();
	void Unregister();

	void HandleEvent(struct hci_event_header* event);

	// Controller setup
	void		StartInit();
	void		InitTimeout(int32 step, int32 tries);

	// Request handling
	status_t 	ProcessSimpleRequest(BMessage* request);

	// Connection
	void CreateConnection(BMessage* message);
	void CancelConnection(BMessage* message);
	void Disconnect(BMessage* message);
	void DisconnectAll();
	bool HasLinks();
	void		SetConnectable(bool discoverable = false);
	bool		IsDiscoverable() const { return fDiscoverable; }
	void		RequestRemoteName(ServerRemoteDevice* rd);
	void		AllowRoleSwitch();
	void SetConnEncryption(uint16 handle, bool encryption_enabled);
	void Authenticate(uint16 handle, bool answerKeyRequest = false);

	ServerRemoteDevice*	RemoteDeviceByAddr(bdaddr_t bdaddr);
	ServerRemoteDevice*	RemoteDeviceByHandle(uint16 handle);
	void				AddRemoteDevice(ServerRemoteDevice* rd);
	void				RemoveRemoteDevice(ServerRemoteDevice* rd);
	RemoteDevicesList*	GetRemoteDevicesList();

	// the bonds and the known devices of this controller; NULL until its
	// address is known (Read BD_ADDR)
	BondStore*			Bonds() const { return fBonds; }
	DeviceCache*		Devices() const { return fDevices; }
	bool				IsBonded(const bdaddr_t& address) const;
	// the services of a device were read
	void				ServicesRead(ServerRemoteDevice* rd);

	// the user answered the confirmation of a pairing
	void				UserConfirmationReply(bdaddr_t address, bool accept);

private:

	RemoteDevicesList	fRemoteDevicesList;
	RemoteDevicesList	fLeavingDevices;
		// removed by the user, but their link is not down yet
	BondStore*			fBonds;
	DeviceCache*		fDevices;
	bool				fDiscoverable;
	int32				fInitStep;
	int32				fInitTries;
	uint8				fLmpVersion;

	void _AllLinksDown();
	void _SendInitStep();
	void _InitStepDone(uint16 opcode, uint8 status, const uint8* params,
		size_t length);

	void _AttachStores(const bdaddr_t& address);
	void _RememberDevice(ServerRemoteDevice* rd);

	void _LinkUp(ServerRemoteDevice* rd, uint16 handle);
	void _LinkDown(ServerRemoteDevice* rd);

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
	void RemoteNameRequestComplete(struct hci_ev_remote_name_request_complete_reply*
		remotename, BMessage* request);

	// Connection
	void ConnectionComplete(struct hci_ev_conn_complete* event);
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
	void UserPasskeyNotification(struct hci_ev_user_passkey_notification* event);
	void PairingDataRequest(uint8 eventCode, bdaddr_t address,
		BMessage* request);
	void SimplePairingComplete(struct hci_ev_simple_pairing_complete* event,
		BMessage* request);
	void AuthComplete(struct hci_ev_auth_complete* eventData, BMessage* request);

	void EncryptChange(struct hci_ev_encrypt_change* eventData);
	void EncryptionKeySize(const struct hci_rp_read_encryption_key_size* reply,
		size_t length);
	void _LinkSecured(ServerRemoteDevice* rd);
	void _ForgetRejectedKey(ServerRemoteDevice* rd, uint8 reason);
	bool _HasNoKeypad(ServerRemoteDevice* rd);
};

#endif
