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

#include "LocalDeviceHandler.h"

#include "HCIDelegate.h"
#include "HCIControllerAccessor.h"
#include "HCITransportAccessor.h"


// the IO capability of a device that has not told it yet
static const uint8 kUnknownIOCapability = 0xff;
// no link uses it: the handles go up to 0x0eff
static const uint16 kInvalidHandle = 0xffff;


struct ServerRemoteDevice
{
						ServerRemoteDevice()
							:
							clock_offset(0),
							pscan_rep_mode(0),
							link_type(0),
							encryption_enabled(0),
							handle(kInvalidHandle),
							conn_state(RemoteDevice::DISCONNECTED),
							outgoing(false),
							services_running(0),
							peer_io_capability(kUnknownIOCapability),
							connect_attempt(0)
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
	RemoteDevice::ConnectionState			conn_state;
	BMessage			services;
	bool				outgoing;
		// we opened the connection, rather than the device
	int32				services_running;
		// a services thread reads the records of the device now
	uint8				peer_io_capability;
		// told in its IO capability response, while pairing
	uint32				connect_attempt;
		// counts the Create Connection commands, so a timeout knows its own
};

static const uint32 kMsgConnectTimeout = 'cnTo';
	// "hci_id", "bdaddr", "attempt": see LocalDeviceImpl::ConnectTimedOut()
static const bigtime_t kConnectTimeout = 10000000;
	// past the page timeout (5.12 s by default)

typedef BObjectList<ServerRemoteDevice> RemoteDevicesList;

static const uint32 kMsgResetComplete = 'rsCm';
// a step of the LE set-up to send, and one that was not answered in time:
// "hci_id", "step", "attempt" (int32)
static const uint32 kMsgSetUpLowEnergy = 'stLE';
static const uint32 kMsgSetUpLowEnergyTimeout = 'stLT';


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

	// Request handling
	status_t 	ProcessSimpleRequest(BMessage* request);

	// Connection
	void CreateConnection(BMessage* message);
	void CancelConnection(BMessage* message);
	void Disconnect(BMessage* message);
	void DisconnectAll();
	bool HasLinks();
	status_t	Reset();
	bool		CancelPendingReset();
	void		SetConnectable(bool discoverable = false);
	bool		ReadBufferSize();
	bool		IsDiscoverable() const { return fDiscoverable; }
	void		RequestRemoteName(ServerRemoteDevice* rd);
	void		AllowRoleSwitch();

	// steps of the set-up of a controller, a while apart from each other
	enum {
		kSetUpReadVersion = 0,
		kSetUpEventMask,
		kSetUpSimplePairing,
		kSetUpClassOfDevice
	};
	void		SetUpController(int32 step);
	bool		ReconnectAudioDevice(int32& index);
	bool		ConnectPairedDevice(const bdaddr_t& address);
	void		ConnectTimedOut(const bdaddr_t& address, uint32 attempt);

	// steps of the set-up of Bluetooth Low Energy: each one is sent when
	// the controller has answered the one before
	enum {
		kSetUpLEFeatures = 0,
		kSetUpLEEventMask,
		kSetUpLEHostSupport,
		kSetUpLEEvents,
		kSetUpLEBufferSize,
		kSetUpLowEnergySteps
	};
	void		SetUpLowEnergy(int32 step, int32 attempt);
	void		LowEnergyStepTimedOut(int32 step, int32 attempt);
	status_t	IssueRawCommand(const void* command, size_t size);
		// for the LE manager
	void SetConnEncryption(uint16 handle, bool encryption_enabled);
	void		UserConfirmationReply(bdaddr_t address, bool accept);

	ServerRemoteDevice*	RemoteDeviceByAddr(bdaddr_t bdaddr);
	ServerRemoteDevice*	RemoteDeviceByHandle(uint16 handle);
	void				AddRemoteDevice(ServerRemoteDevice* rd);
	void				RemoveRemoteDevice(ServerRemoteDevice* rd);
	RemoteDevicesList*	GetRemoteDevicesList();

private:

	RemoteDevicesList	fRemoteDevicesList;
	bool				fDiscoverable;
	int32				fResetPending;
	int32				fLESetUpStep;
		// the step of the LE set-up waiting for its answer, or -1

	uint16				_LowEnergyStepOpcode(int32 step) const;
	void				_LowEnergyStepAnswered(uint16 opcode,
							const uint8* parameters, size_t length);

	void SaveRemoteDevices();
	void _WriteClassOfDevice();
	void LoadRemoteDevices();

	void _LinkUp(ServerRemoteDevice* rd, uint16 handle);
	void _LinkDown(ServerRemoteDevice* rd);
	bool _CanReconnect(ServerRemoteDevice* rd);
	void _Reconnect(ServerRemoteDevice* rd);
	void _KeepBufferSize(struct hci_ev_cmd_complete* event);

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
	void Authenticate(uint16 handle);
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
	void PairingDataRequest(uint8 eventCode, bdaddr_t address,
		BMessage* request);
	void SimplePairingComplete(struct hci_ev_simple_pairing_complete* event,
		BMessage* request);
	void AuthComplete(struct hci_ev_auth_complete* eventData, BMessage* request);

	void EncryptChange(struct hci_ev_encrypt_change* eventData);
};

#endif
