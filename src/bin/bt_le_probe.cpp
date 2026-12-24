/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */

/*!	\file bt_le_probe.cpp
	\brief Reads the Bluetooth Low Energy capabilities of an h2 HCI controller
		and lists the LE devices advertising near it.

	With bluetooth_server running, the commands go through it
	(BT_MSG_HANDLE_SIMPLE_REQUEST answers any command with its return
	parameters) and the LE events come from it (BT_START_WATCHING_LE); the
	server has set up LE already. Without it, the tool does what the server
	does: it creates the kernel's event port, opens the transport device,
	sends commands with ISSUE_BT_COMMAND, reads the events from the port and
	sets the event masks for LE itself. The port has one reader and the
	device one opener, so the server must not start meanwhile.

	-c connects to a device (LE Create Connection), reads its LE features,
	exchanges the ATT MTU on the ATT fixed channel (an L2CAP socket) and
	disconnects.

	The controller keeps its state when the device is closed, so the tool
	always stops scanning, ends its connection and puts back the event masks
	bluetooth_server uses before it exits, also on SIGINT, SIGTERM and
	SIGHUP.
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <ByteOrder.h>
#include <Looper.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/HCI/btHCI_event.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <bluetooth/L2CAP/btL2CAP.h>

#include <bluetoothserver_p.h>


//! The event mask libbluetooth's LocalDevice and bluetooth_server set.
static const uint64 kServerEventMask = 0x1c7f1fffffffffffULL;
static const bigtime_t kCommandTimeout = 2000000;
static const bigtime_t kPollInterval = 200000;
//! 60 ms interval, 30 ms window (0.625 ms units): half duty, as the radio
//! is shared with Wi-Fi.
static const uint16 kScanInterval = 0x0060;
static const uint16 kScanWindow = 0x0030;
static const uint16 kUuidHid = 0x1812;
static const uint16 kCompanyLogitech = 0x01DA;
static const int32 kMaxDevices = 64;
static const bigtime_t kServerTimeout = 3000000;
static const bigtime_t kConnectTimeout = 10000000;
static const uint16 kNoHandle = 0xffff;
//! what -c asks for: 30 to 50 ms, no latency, 5 s supervision timeout
static const uint16 kConnectionIntervalMin = 0x0018;
static const uint16 kConnectionIntervalMax = 0x0028;
static const uint16 kSupervisionTimeout = 0x01f4;
//! ATT (Core 5.4, Vol 3, Part F, 3.4)
static const uint16 kATTMTU = 247;
static const uint8 kATTErrorResponse = 0x01;
static const uint8 kATTExchangeMTURequest = 0x02;
static const uint8 kATTExchangeMTUResponse = 0x03;
static const uint8 kATTHandleValueIndication = 0x1d;
static const uint8 kATTHandleValueConfirmation = 0x1e;
static const uint8 kATTRequestNotSupported = 0x06;
static const uint8 kLESubeventConnectionUpdateComplete = 0x03;

struct le_device {
	uint8		address_type;
	bdaddr_t	address;
	int8		rssi;
	uint32		reports;
	bool		has_appearance;
	uint16		appearance;
	bool		hid;
	bool		has_company;
	uint16		company;
	char		name[32];
};

static int sDevice = -1;
static port_id sPort = -1;
static hci_id sHid = -1;
static volatile sig_atomic_t sQuit = 0;
static bool sScanning = false;
static bool sMasksChanged = false;
static bool sLeHostChanged = false;
static int sLeHostOriginal = -1;
static bigtime_t sScanStart = 0;
static le_device sDevices[kMaxDevices];
static int32 sDeviceCount = 0;
static int32 sDevicesNotStored = 0;
static bool sServerMode = false;
static BMessenger sServer;
static BLooper* sForwarder = NULL;
static bool sConnecting = false;
static uint16 sConnectionHandle = kNoHandle;
static sem_id sPairDone = -1;
static status_t sPairStatus = B_ERROR;


static uint16
Read16(const uint8* data)
{
	return (uint16)(data[0] | (data[1] << 8));
}


static void
QuitSignal(int)
{
	sQuit = 1;
}


static const char*
AddressTypeName(uint8 type, const bdaddr_t& address)
{
	switch (type) {
		case HCI_LE_ADDRESS_PUBLIC:
			return "public";
		case HCI_LE_ADDRESS_RANDOM:
			// the two top bits of the most significant byte (sent last)
			switch (address.b[5] >> 6) {
				case 3:
					return "random static";
				case 1:
					return "random resolvable";
				case 0:
					return "random non-resolvable";
				default:
					return "random (reserved)";
			}
		case HCI_LE_ADDRESS_PUBLIC_IDENTITY:
			return "public identity";
		case HCI_LE_ADDRESS_RANDOM_IDENTITY:
			return "random identity";
	}
	return "unknown";
}


static void
FormatAddress(const bdaddr_t& address, char* buffer, size_t size)
{
	snprintf(buffer, size, "%02X:%02X:%02X:%02X:%02X:%02X", address.b[5],
		address.b[4], address.b[3], address.b[2], address.b[1], address.b[0]);
}


static const char*
AdvertisingTypeName(uint8 type)
{
	switch (type) {
		case HCI_LE_ADV_IND:
			return "ADV_IND";
		case HCI_LE_ADV_DIRECT_IND:
			return "ADV_DIRECT_IND";
		case HCI_LE_ADV_SCAN_IND:
			return "ADV_SCAN_IND";
		case HCI_LE_ADV_NONCONN_IND:
			return "ADV_NONCONN_IND";
		case HCI_LE_SCAN_RSP:
			return "SCAN_RSP";
	}
	return "unknown";
}


static const char*
AppearanceName(uint16 appearance)
{
	switch (appearance) {
		case 0x03C0:
			return "HID";
		case 0x03C1:
			return "keyboard";
		case 0x03C2:
			return "mouse";
		case 0x03C3:
			return "joystick";
		case 0x03C4:
			return "gamepad";
		case 0x03C5:
			return "digitizer tablet";
	}
	// category in the upper ten bits; 0x0F is HID
	if ((appearance >> 6) == 0x0F)
		return "HID (other)";
	return "";
}


static const char*
CompanyName(uint16 company)
{
	switch (company) {
		case 0x0006:
			return "Microsoft";
		case 0x004C:
			return "Apple";
		case kCompanyLogitech:
			return "Logitech";
	}
	return "";
}


static const char*
HciStatusName(uint8 status)
{
	switch (status) {
		case 0x00:
			return "success";
		case 0x01:
			return "unknown HCI command";
		case 0x0C:
			return "command disallowed";
		case 0x11:
			return "unsupported feature or parameter value";
		case 0x12:
			return "invalid HCI command parameters";
	}
	return "error";
}


static le_device*
FindDevice(uint8 addressType, const bdaddr_t& address)
{
	for (int32 i = 0; i < sDeviceCount; i++) {
		if (sDevices[i].address_type == addressType
			&& memcmp(&sDevices[i].address, &address, sizeof(bdaddr_t)) == 0)
			return &sDevices[i];
	}
	if (sDeviceCount == kMaxDevices) {
		sDevicesNotStored++;
		return NULL;
	}

	le_device* device = &sDevices[sDeviceCount++];
	memset(device, 0, sizeof(le_device));
	device->address_type = addressType;
	device->address = address;
	return device;
}


/*!	Prints the AD structures of one advertising or scan response payload
	(Core 5.4, Vol 3, Part C, 11) and keeps what identifies the device.
*/
static void
ParseAdvertisingData(const uint8* data, uint8 length, le_device* device)
{
	uint8 offset = 0;
	while (offset < length) {
		uint8 fieldLength = data[offset];
		if (fieldLength == 0)
			break;
		if (offset + 1 + fieldLength > length) {
			printf("      malformed AD structure at %u\n", offset);
			break;
		}
		uint8 type = data[offset + 1];
		const uint8* field = data + offset + 2;
		uint8 size = fieldLength - 1;

		switch (type) {
			case EIR_FLAGS:
				if (size >= 1) {
					printf("      flags 0x%02x%s%s%s\n", field[0],
						(field[0] & 0x01) != 0 ? " limited-discoverable" : "",
						(field[0] & 0x02) != 0 ? " general-discoverable" : "",
						(field[0] & 0x04) != 0 ? " no-BR/EDR" : "");
				}
				break;

			case EIR_NAME_SHORT:
			case EIR_NAME_COMPLETE:
			{
				char name[HCI_LE_MAX_ADVERTISING_DATA + 1];
				memcpy(name, field, size);
				name[size] = '\0';
				printf("      name \"%s\"%s\n", name,
					type == EIR_NAME_SHORT ? " (shortened)" : "");
				if (device != NULL && (type == EIR_NAME_COMPLETE
						|| device->name[0] == '\0')) {
					strlcpy(device->name, name, sizeof(device->name));
				}
				break;
			}

			case EIR_APPEARANCE:
				if (size >= 2) {
					uint16 appearance = Read16(field);
					printf("      appearance 0x%04x %s\n", appearance,
						AppearanceName(appearance));
					if (device != NULL) {
						device->has_appearance = true;
						device->appearance = appearance;
						if ((appearance >> 6) == 0x0F)
							device->hid = true;
					}
				}
				break;

			case EIR_UUID16_INCOMPLETE:
			case EIR_UUID16_COMPLETE:
				printf("      uuid16");
				for (uint8 i = 0; i + 1 < size; i += 2) {
					uint16 uuid = Read16(field + i);
					printf(" 0x%04x%s", uuid, uuid == kUuidHid ? "(HID)" : "");
					if (uuid == kUuidHid && device != NULL)
						device->hid = true;
				}
				printf("\n");
				break;

			case EIR_UUID32_INCOMPLETE:
			case EIR_UUID32_COMPLETE:
			case EIR_UUID128_INCOMPLETE:
			case EIR_UUID128_COMPLETE:
				printf("      %s-bit service UUIDs, %u bytes\n",
					type <= EIR_UUID32_COMPLETE ? "32" : "128", size);
				break;

			case EIR_TX_POWER:
				if (size >= 1)
					printf("      tx power %d dBm\n", (int8)field[0]);
				break;

			case EIR_MANUFACTURER_DATA:
				if (size >= 2) {
					uint16 company = Read16(field);
					printf("      manufacturer 0x%04x %s:", company,
						CompanyName(company));
					for (uint8 i = 2; i < size; i++)
						printf(" %02x", field[i]);
					printf("\n");
					if (device != NULL) {
						device->has_company = true;
						device->company = company;
					}
				}
				break;

			default:
				printf("      AD type 0x%02x, %u bytes\n", type, size);
				break;
		}
		offset += 1 + fieldLength;
	}
}


static void
HandleAdvertisingReport(const uint8* data, size_t length)
{
	if (length < 1)
		return;

	uint8 count = data[0];
	size_t offset = 1;
	for (uint8 i = 0; i < count; i++) {
		if (offset + sizeof(hci_ev_le_advertising_info) > length) {
			printf("  truncated advertising report\n");
			return;
		}
		const hci_ev_le_advertising_info* info
			= (const hci_ev_le_advertising_info*)(data + offset);
		size_t end = offset + sizeof(hci_ev_le_advertising_info)
			+ info->length;
		if (info->length > HCI_LE_MAX_ADVERTISING_DATA || end + 1 > length) {
			printf("  malformed advertising report\n");
			return;
		}
		int8 rssi = (int8)data[end];

		le_device* device = FindDevice(info->address_type, info->address);
		if (device != NULL) {
			device->reports++;
			device->rssi = rssi;
		}

		char address[18];
		FormatAddress(info->address, address, sizeof(address));
		printf("[%5.1fs] %s %-21s %-15s rssi %4d\n",
			(system_time() - sScanStart) / 1000000.0, address,
			AddressTypeName(info->address_type, info->address),
			AdvertisingTypeName(info->event_type), rssi);
		ParseAdvertisingData(info->data, info->length, device);
		if (device != NULL && device->hid)
			printf("      *** HID device ***\n");

		offset = end + 1;
	}
}


static void
HandleEvent(const uint8* event, size_t size)
{
	if (size < HCI_EVENT_HDR_SIZE
		|| (size_t)event[1] + HCI_EVENT_HDR_SIZE > size)
		return;

	uint8 code = event[0];
	const uint8* params = event + HCI_EVENT_HDR_SIZE;
	size_t length = event[1];

	if (code == HCI_EVENT_DISCONNECTION_COMPLETE && length >= 4) {
		uint16 handle = Read16(params + 1) & 0x0fff;
		printf("  disconnection complete: handle %#x, status 0x%02x, reason "
			"0x%02x\n", handle, params[0], params[3]);
		if (params[0] == 0 && handle == sConnectionHandle)
			sConnectionHandle = kNoHandle;
		return;
	}
	if (code != HCI_EVENT_LE_META) {
		if (code == HCI_EVENT_CMD_COMPLETE && length >= 3) {
			printf("  late Command Complete for opcode 0x%04x\n",
				Read16(params + 1));
		} else
			printf("  event 0x%02x (%u bytes) ignored\n", code, (unsigned)length);
		return;
	}
	if (length < 1)
		return;

	switch (params[0]) {
		case HCI_LE_SUBEVENT_ADVERTISING_REPORT:
			HandleAdvertisingReport(params + 1, length - 1);
			break;

		case kLESubeventConnectionUpdateComplete:
			// status, handle, interval, latency, supervision timeout
			if (length >= 10) {
				printf("  connection update: status 0x%02x, handle %#x, "
					"interval %.2f ms, latency %u, supervision timeout %u ms\n",
					params[1], Read16(params + 2) & 0x0fff,
					Read16(params + 4) * 1.25, Read16(params + 6),
					Read16(params + 8) * 10);
			}
			break;

		case HCI_LE_SUBEVENT_CONN_COMPLETE:
		case HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE:
			// nothing here asks for a connection
			printf("  unexpected LE connection complete (subevent 0x%02x, "
				"status 0x%02x)\n", params[0], length >= 2 ? params[1] : 0);
			break;

		default:
			printf("  LE subevent 0x%02x ignored\n", params[0]);
			break;
	}
}


/*!	Waits up to \a timeout for the next event of our controller.
	\return the event size, 0 for a message to skip, or an error
		(B_TIMED_OUT).
*/
static ssize_t
ReadEvent(uint8* buffer, size_t size, bigtime_t timeout)
{
	int32 code;
	ssize_t result = read_port_etc(sPort, &code, buffer, size,
		B_RELATIVE_TIMEOUT, timeout);
	if (result < 0)
		return result;
	if (GET_PORTCODE_TYPE(code) != BT_EVENT || GET_PORTCODE_HID(code) != sHid)
		return 0;
	if (result < HCI_EVENT_HDR_SIZE
		|| (size_t)buffer[1] + HCI_EVENT_HDR_SIZE > (size_t)result)
		return 0;
	return result;
}


/*!	Sends \a command through bluetooth_server and waits for its answer:
	the status, and the return parameters of a command the server does not
	know itself.
*/
static bool
ServerCommand(const char* name, uint16 opcode, const uint8* command,
	size_t size, void* reply, size_t replySize, bool statusOnly)
{
	BMessage request(BT_MSG_HANDLE_SIMPLE_REQUEST);
	request.AddInt32("hci_id", sHid);
	request.AddData("raw command", B_ANY_TYPE, command, size);
	request.AddInt16("eventExpected",
		statusOnly ? HCI_EVENT_CMD_STATUS : HCI_EVENT_CMD_COMPLETE);
	request.AddInt16("opcodeExpected", opcode);

	BMessage answer;
	status_t status = sServer.SendMessage(&request, &answer,
		B_INFINITE_TIMEOUT, kServerTimeout);
	uint8 hciStatus;
	if (status == B_OK && answer.FindUInt8("status", &hciStatus) != B_OK)
		status = B_BAD_DATA;
	if (status != B_OK) {
		fprintf(stderr, "%s: no answer from bluetooth_server (%s); a server "
			"without the LE changes does not answer LE commands\n", name,
			strerror(status));
		return false;
	}
	if (hciStatus != 0) {
		printf("%s: %s (0x%02x)\n", name, HciStatusName(hciStatus),
			hciStatus);
		return false;
	}
	if (statusOnly)
		return true;

	const void* data;
	ssize_t dataSize;
	if (answer.FindData("parameters", B_ANY_TYPE, &data, &dataSize) != B_OK) {
		printf("%s: bluetooth_server keeps the answer\n", name);
		return false;
	}
	memset(reply, 0, replySize);
	memcpy(reply, data, min_c((size_t)dataSize, replySize));
	if ((size_t)dataSize < replySize) {
		printf("%s: short answer, %u of %u bytes\n", name,
			(unsigned)dataSize, (unsigned)replySize);
		return false;
	}
	return true;
}


/*!	Sends a command and waits for its Command Complete, or for its Command
	Status with \a statusOnly; events that arrive meanwhile are handled as
	usual.
	\param reply receives the return parameters; the first byte is the
		HCI status.
	\param replySize the size of the return parameters the caller expects.
	\return true when the controller answered with status 0 and at least
		\a replySize bytes.
*/
static bool
SendCommand(const char* name, uint16 opcode, const void* params, uint8 length,
	void* reply, size_t replySize, bool statusOnly)
{
	uint8 command[HCI_COMMAND_HDR_SIZE + 255];
	hci_command_header* header = (hci_command_header*)command;
	header->opcode = B_HOST_TO_LENDIAN_INT16(opcode);
	header->clen = length;
	if (length > 0)
		memcpy(command + HCI_COMMAND_HDR_SIZE, params, length);

	if (sServerMode) {
		return ServerCommand(name, opcode, command,
			HCI_COMMAND_HDR_SIZE + length, reply, replySize, statusOnly);
	}

	if (ioctl(sDevice, ISSUE_BT_COMMAND, command,
			HCI_COMMAND_HDR_SIZE + length) < 0) {
		fprintf(stderr, "%s: could not send: %s\n", name, strerror(errno));
		return false;
	}

	bigtime_t deadline = system_time() + kCommandTimeout;
	while (true) {
		bigtime_t left = deadline - system_time();
		if (left <= 0) {
			fprintf(stderr, "%s: no answer in %d s\n", name,
				(int)(kCommandTimeout / 1000000));
			return false;
		}

		uint8 event[HCI_MAX_EVENT_SIZE];
		ssize_t size = ReadEvent(event, sizeof(event), left);
		if (size == B_TIMED_OUT || size == B_INTERRUPTED || size == 0)
			continue;
		if (size < 0) {
			fprintf(stderr, "%s: reading the event port: %s\n", name,
				strerror(size));
			return false;
		}

		const uint8* eventParams = event + HCI_EVENT_HDR_SIZE;
		uint8 eventLength = event[1];
		if (event[0] == HCI_EVENT_CMD_COMPLETE
			&& eventLength >= sizeof(hci_ev_cmd_complete) + 1
			&& Read16(eventParams + 1) == opcode) {
			size_t returned = eventLength - sizeof(hci_ev_cmd_complete);
			const uint8* returnParams
				= eventParams + sizeof(hci_ev_cmd_complete);
			memset(reply, 0, replySize);
			memcpy(reply, returnParams,
				returned < replySize ? returned : replySize);
			if (returnParams[0] != 0) {
				printf("%s: %s (0x%02x)\n", name,
					HciStatusName(returnParams[0]), returnParams[0]);
				return false;
			}
			if (returned < replySize) {
				printf("%s: short answer, %u of %u bytes\n", name,
					(unsigned)returned, (unsigned)replySize);
				return false;
			}
			return true;
		}
		if (event[0] == HCI_EVENT_CMD_STATUS
			&& eventLength >= sizeof(hci_ev_cmd_status)
			&& Read16(eventParams + 2) == opcode) {
			if (statusOnly && eventParams[0] == 0)
				return true;
			printf("%s: refused, %s (0x%02x)\n", name,
				HciStatusName(eventParams[0]), eventParams[0]);
			return false;
		}

		HandleEvent(event, size);
	}
}


static bool
RunCommand(const char* name, uint16 opcode, const void* params, uint8 length,
	void* reply, size_t replySize)
{
	return SendCommand(name, opcode, params, length, reply, replySize, false);
}


//! A command that the controller answers with Command Status.
static bool
RunStatusCommand(const char* name, uint16 opcode, const void* params,
	uint8 length)
{
	uint8 status;
	return SendCommand(name, opcode, params, length, &status, sizeof(status),
		true);
}


//! Commands that return only a status.
static bool
RunSimpleCommand(const char* name, uint16 opcode, const void* params,
	uint8 length)
{
	uint8 status;
	return RunCommand(name, opcode, params, length, &status, sizeof(status));
}


static bool
SetEventMasks(uint64 mask, uint64 leMask)
{
	hci_cp_set_event_mask eventMask;
	eventMask.mask = B_HOST_TO_LENDIAN_INT64(mask);
	bool ok = RunSimpleCommand("Set Event Mask",
		PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_SET_EVENT_MASK), &eventMask,
		sizeof(eventMask));

	hci_cp_le_set_event_mask leEventMask;
	leEventMask.mask = B_HOST_TO_LENDIAN_INT64(leMask);
	ok &= RunSimpleCommand("LE Set Event Mask",
		PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_EVENT_MASK), &leEventMask,
		sizeof(leEventMask));
	return ok;
}


static bool
SetScanEnable(bool enable)
{
	hci_cp_le_set_scan_enable scanEnable;
	scanEnable.enable = enable ? 1 : 0;
	scanEnable.filter_duplicates = enable ? 1 : 0;
	return RunSimpleCommand(enable ? "LE Set Scan Enable" : "LE Scan Disable",
		PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_ENABLE), &scanEnable,
		sizeof(scanEnable));
}


static bool
WriteLeHostSupport(uint8 supported)
{
	hci_cp_write_le_host_support host;
	host.le_supported_host = supported;
	host.unused = 0;
	return RunSimpleCommand("Write LE Host Support",
		PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_LE_HOST_SUPPORT), &host,
		sizeof(host));
}


static const char* const kLeFeatureNames[32] = {
	"LE Encryption", "Connection Parameters Request",
	"Extended Reject Indication", "Peripheral-initiated Features Exchange",
	"LE Ping", "LE Data Packet Length Extension", "LL Privacy",
	"Extended Scanner Filter Policies", "LE 2M PHY",
	"Stable Modulation Index TX", "Stable Modulation Index RX",
	"LE Coded PHY", "LE Extended Advertising", "LE Periodic Advertising",
	"Channel Selection Algorithm #2", "LE Power Class 1",
	"Minimum Number of Used Channels", "Connection CTE Request",
	"Connection CTE Response", "Connectionless CTE Transmitter",
	"Connectionless CTE Receiver", "Antenna Switching (AoD)",
	"Antenna Switching (AoA)", "Receiving Constant Tone Extensions",
	"Periodic Advertising Sync Transfer Sender",
	"Periodic Advertising Sync Transfer Recipient",
	"Sleep Clock Accuracy Updates", "Remote Public Key Validation",
	"Connected Isochronous Stream Central",
	"Connected Isochronous Stream Peripheral", "Isochronous Broadcaster",
	"Synchronized Receiver"
};


/*!	Reads and prints the version, the supported commands, the LMP features
	and LE Host Support (direct mode: the server keeps their answers).
	\return false when the controller has no LE, or does not answer.
*/
static bool
_ReadControllerInformation(hci_rp_read_loc_supported_cmd& commands,
	bool& haveCommands)
{
	hci_rp_read_loc_version version;
	if (!RunCommand("Read Local Version",
			PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_VERSION), NULL,
			0, &version, sizeof(version)))
		return false;
	printf("controller: HCI version %u revision 0x%04x, LMP version %u "
		"subversion 0x%04x, manufacturer %u\n", version.hci_version,
		B_LENDIAN_TO_HOST_INT16(version.hci_revision), version.lmp_version,
		B_LENDIAN_TO_HOST_INT16(version.lmp_subversion),
		B_LENDIAN_TO_HOST_INT16(version.manufacturer));

	haveCommands = RunCommand("Read Local Supported Commands",
		PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_SUPPORTED_COMMANDS),
		NULL, 0, &commands, sizeof(commands));

	hci_rp_read_loc_features features;
	if (!RunCommand("Read Local Supported Features",
			PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_FEATURES), NULL,
			0, &features, sizeof(features)))
		return false;
	printf("LMP features page 0:");
	for (int i = 0; i < 8; i++)
		printf(" %02x", features.features[i]);
	bool le = (features.features[4] & LMP_LE) != 0;
	printf("\n  LE Supported (Controller), bit 38: %s\n", le ? "yes" : "no");
	printf("  Simultaneous LE and BR/EDR (Controller), bit 49: %s\n",
		(features.features[6] & LMP_LE_BREDR) != 0 ? "yes" : "no");
	printf("  BR/EDR Not Supported, bit 37: %s\n",
		(features.features[4] & LMP_NO_BREDR) != 0 ? "yes" : "no");
	if (!le) {
		printf("the controller has no LE; nothing more to do\n");
		return false;
	}

	hci_rp_read_le_host_support host;
	if (RunCommand("Read LE Host Support",
			PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_READ_LE_HOST_SUPPORT), NULL,
			0, &host, sizeof(host))) {
		sLeHostOriginal = host.le_supported_host;
		printf("LE Supported (Host): %s\n", sLeHostOriginal ? "yes" : "no");
	}
	return true;
}


/*!	Reads and prints what the controller says about LE.
	\return false when the controller has no LE, or does not answer.
*/
static bool
ReadInformation()
{
	hci_rp_read_loc_supported_cmd commands;
	bool haveCommands = false;
	if (sServerMode) {
		// the server answers these itself, and keeps what they say
		printf("bluetooth_server runs: the LMP features are its own; stop it "
			"to see them here\n");
	} else if (!_ReadControllerInformation(commands, haveCommands))
		return false;

	hci_rp_le_read_local_features leFeatures;
	bool haveLeFeatures = RunCommand("LE Read Local Supported Features",
		PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_LOCAL_FEATURES), NULL, 0,
		&leFeatures, sizeof(leFeatures));
	if (haveLeFeatures) {
		printf("LE features:");
		for (int i = 0; i < 8; i++)
			printf(" %02x", leFeatures.features[i]);
		printf("\n");
		for (int bit = 0; bit < 64; bit++) {
			if ((leFeatures.features[bit / 8] & (1 << (bit % 8))) == 0)
				continue;
			printf("  bit %2d %s\n", bit, bit < 32 ? kLeFeatureNames[bit] : "");
		}
	}

	hci_rp_le_read_buffer_size buffer;
	if (RunCommand("LE Read Buffer Size",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_BUFFER_SIZE), NULL, 0,
			&buffer, sizeof(buffer))) {
		printf("LE ACL buffers (v1): %u bytes x %u%s\n",
			B_LENDIAN_TO_HOST_INT16(buffer.le_acl_mtu), buffer.le_acl_max_pkt,
			buffer.le_acl_mtu == 0 ? " (0: shared with BR/EDR)" : "");
	}

	// Supported Commands octet 41 bit 5
	if (haveCommands && (commands.supported_commands[41] & 0x20) != 0) {
		hci_rp_le_read_buffer_size_v2 buffer2;
		if (RunCommand("LE Read Buffer Size v2",
				PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_BUFFER_SIZE_V2), NULL,
				0, &buffer2, sizeof(buffer2))) {
			printf("LE buffers (v2): ACL %u bytes x %u, ISO %u bytes x %u\n",
				B_LENDIAN_TO_HOST_INT16(buffer2.le_acl_mtu),
				buffer2.le_acl_max_pkt,
				B_LENDIAN_TO_HOST_INT16(buffer2.iso_mtu), buffer2.iso_max_pkt);
		}
	} else
		printf("LE Read Buffer Size v2: not in Supported Commands, not sent\n");

	hci_rp_le_read_supported_states states;
	if (RunCommand("LE Read Supported States",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_SUPPORTED_STATES), NULL, 0,
			&states, sizeof(states))) {
		printf("LE supported states: 0x");
		for (int i = 7; i >= 0; i--)
			printf("%02x", states.states[i]);
		printf("\n");
	}

	hci_rp_le_read_accept_list_size acceptList;
	if (RunCommand("LE Read Filter Accept List Size",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_ACCEPT_LIST_SIZE), NULL, 0,
			&acceptList, sizeof(acceptList)))
		printf("LE filter accept list: %u entries\n", acceptList.size);

	if (haveLeFeatures
		&& (leFeatures.features[0] & HCI_LE_FEATURE_DATA_LENGTH_EXT) != 0) {
		hci_rp_le_read_max_data_length dataLength;
		if (RunCommand("LE Read Maximum Data Length",
				PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_MAX_DATA_LENGTH), NULL,
				0, &dataLength, sizeof(dataLength))) {
			printf("LE maximum data length: TX %u bytes / %u us, "
				"RX %u bytes / %u us\n",
				B_LENDIAN_TO_HOST_INT16(dataLength.max_tx_octets),
				B_LENDIAN_TO_HOST_INT16(dataLength.max_tx_time),
				B_LENDIAN_TO_HOST_INT16(dataLength.max_rx_octets),
				B_LENDIAN_TO_HOST_INT16(dataLength.max_rx_time));
		}
	} else
		printf("LE Read Maximum Data Length: no Data Length Extension, not sent\n");

	return true;
}


static bool
EnableLeEvents()
{
	// bluetooth_server has set up LE
	if (sServerMode)
		return true;

	sMasksChanged = true;
	// -c needs the remote features and sees the updates of the link
	if (!SetEventMasks(kServerEventMask | HCI_EVENT_MASK_LE_META,
			HCI_LE_EVENT_MASK_CONN_COMPLETE
				| HCI_LE_EVENT_MASK_ADVERTISING_REPORT
				| HCI_LE_EVENT_MASK_CONN_UPDATE_COMPLETE
				| HCI_LE_EVENT_MASK_READ_REMOTE_FEATURES
				| HCI_LE_EVENT_MASK_ENHANCED_CONN_COMPLETE))
		return false;

	if (sLeHostOriginal == 0) {
		sLeHostChanged = true;
		if (!WriteLeHostSupport(1))
			return false;
		printf("LE Supported (Host) set for the scan\n");
	}
	return true;
}


static void
Scan(uint8 type, int seconds)
{
	hci_cp_le_set_scan_parameters parameters;
	parameters.type = type;
	parameters.interval = B_HOST_TO_LENDIAN_INT16(kScanInterval);
	parameters.window = B_HOST_TO_LENDIAN_INT16(kScanWindow);
	parameters.own_address_type = HCI_LE_ADDRESS_PUBLIC;
	parameters.filter_policy = 0;
	if (!RunSimpleCommand("LE Set Scan Parameters",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_PARAMETERS),
			&parameters, sizeof(parameters)))
		return;

	printf("\n%s scan for %d s (duplicate filter on); Ctrl-C stops\n",
		type == HCI_LE_SCAN_ACTIVE ? "active" : "passive", seconds);
	sScanning = true;
	sScanStart = system_time();
	if (!SetScanEnable(true))
		return;

	bigtime_t end = sScanStart + (bigtime_t)seconds * 1000000;
	while (sQuit == 0 && system_time() < end) {
		uint8 event[HCI_MAX_EVENT_SIZE];
		ssize_t size = ReadEvent(event, sizeof(event), kPollInterval);
		if (size > 0)
			HandleEvent(event, size);
		else if (size < 0 && size != B_TIMED_OUT && size != B_INTERRUPTED) {
			fprintf(stderr, "reading the event port: %s\n", strerror(size));
			break;
		}
	}

	if (SetScanEnable(false))
		sScanning = false;
}


static void
PrintSummary()
{
	printf("\n%" B_PRId32 " LE devices seen", sDeviceCount);
	if (sDevicesNotStored > 0)
		printf(" (and %" B_PRId32 " reports not kept)", sDevicesNotStored);
	printf("\n");

	// HID devices first
	for (int pass = 0; pass < 2; pass++) {
		for (int32 i = 0; i < sDeviceCount; i++) {
			const le_device& device = sDevices[i];
			if (device.hid != (pass == 0))
				continue;
			char address[18];
			FormatAddress(device.address, address, sizeof(address));
			printf("%s %s %-21s rssi %4d, %3" B_PRIu32 " reports",
				device.hid ? "HID" : "   ", address,
				AddressTypeName(device.address_type, device.address),
				device.rssi, device.reports);
			if (device.name[0] != '\0')
				printf(", \"%s\"", device.name);
			if (device.has_appearance) {
				printf(", appearance 0x%04x %s", device.appearance,
					AppearanceName(device.appearance));
			}
			if (device.has_company) {
				printf(", company 0x%04x %s", device.company,
					CompanyName(device.company));
			}
			printf("\n");
		}
	}
}


// #pragma mark - -c


static bool
ParseAddress(const char* text, bdaddr_t* address)
{
	unsigned int bytes[6];
	if (sscanf(text, "%x:%x:%x:%x:%x:%x", &bytes[5], &bytes[4], &bytes[3],
			&bytes[2], &bytes[1], &bytes[0]) != 6)
		return false;
	for (int i = 0; i < 6; i++) {
		if (bytes[i] > 0xff)
			return false;
		address->b[i] = bytes[i];
	}
	return true;
}


/*!	Waits up to \a timeout for the LE subevent \a subevent or \a other;
	the events before it are handled as usual.
	\return the size of the event, 0 when none came.
*/
static ssize_t
WaitForLESubevent(uint8 subevent, uint8 other, uint8* event, size_t size,
	bigtime_t timeout)
{
	bigtime_t deadline = system_time() + timeout;
	while (sQuit == 0) {
		bigtime_t left = deadline - system_time();
		if (left <= 0)
			break;
		ssize_t length = ReadEvent(event, size, min_c(left, kPollInterval));
		if (length <= 0)
			continue;
		if (event[0] == HCI_EVENT_LE_META && event[1] >= 1
			&& (event[2] == subevent || event[2] == other))
			return length;
		HandleEvent(event, length);
	}
	return 0;
}


//! A command nobody answers: bluetooth_server does not pass its end on.
static void
SendWithoutAnswer(uint16 opcode, const void* params, uint8 length)
{
	uint8 command[HCI_COMMAND_HDR_SIZE + 255];
	hci_command_header* header = (hci_command_header*)command;
	header->opcode = B_HOST_TO_LENDIAN_INT16(opcode);
	header->clen = length;
	memcpy(command + HCI_COMMAND_HDR_SIZE, params, length);

	BMessage request(BT_MSG_HANDLE_SIMPLE_REQUEST);
	request.AddInt32("hci_id", sHid);
	request.AddData("raw command", B_ANY_TYPE, command,
		HCI_COMMAND_HDR_SIZE + length);
	sServer.SendMessage(&request);
}


static bool
Connect(const bdaddr_t& address, uint8 addressType)
{
	hci_cp_le_create_conn create;
	memset(&create, 0, sizeof(create));
	create.scan_interval = B_HOST_TO_LENDIAN_INT16(kScanInterval);
	create.scan_window = B_HOST_TO_LENDIAN_INT16(kScanWindow);
	create.filter_policy = 0;
	create.peer_address_type = addressType;
	create.peer_address = address;
	create.own_address_type = HCI_LE_ADDRESS_PUBLIC;
	create.interval_min = B_HOST_TO_LENDIAN_INT16(kConnectionIntervalMin);
	create.interval_max = B_HOST_TO_LENDIAN_INT16(kConnectionIntervalMax);
	create.latency = 0;
	create.supervision_timeout = B_HOST_TO_LENDIAN_INT16(kSupervisionTimeout);

	char text[18];
	FormatAddress(address, text, sizeof(text));
	printf("\nconnecting to %s (%s), up to %d s\n", text,
		addressType == HCI_LE_ADDRESS_PUBLIC ? "public" : "random",
		(int)(kConnectTimeout / 1000000));

	sConnecting = true;
	if (!RunStatusCommand("LE Create Connection",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN), &create,
			sizeof(create))) {
		sConnecting = false;
		return false;
	}

	uint8 event[HCI_MAX_EVENT_SIZE];
	ssize_t length = WaitForLESubevent(HCI_LE_SUBEVENT_CONN_COMPLETE,
		HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE, event, sizeof(event),
		kConnectTimeout);
	if (length == 0) {
		// the cancelled attempt ends with a connection complete (status
		// 0x02), or with the link that came up meanwhile
		printf("no connection: cancelled\n");
		uint8 status;
		RunCommand("LE Create Connection Cancel",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN_CANCEL), NULL, 0,
			&status, sizeof(status));
		length = WaitForLESubevent(HCI_LE_SUBEVENT_CONN_COMPLETE,
			HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE, event, sizeof(event),
			kCommandTimeout);
	}
	sConnecting = false;
	if (length == 0)
		return false;

	// both start the same way: status, handle, role, address
	const uint8* params = event + HCI_EVENT_HDR_SIZE + 1;
	uint8 paramsLength = event[1] - 1;
	uint16 interval, latency, timeout;
	if (event[2] == HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE
		&& paramsLength >= sizeof(hci_ev_le_enhanced_conn_complete)) {
		const hci_ev_le_enhanced_conn_complete* complete
			= (const hci_ev_le_enhanced_conn_complete*)params;
		interval = B_LENDIAN_TO_HOST_INT16(complete->interval);
		latency = B_LENDIAN_TO_HOST_INT16(complete->latency);
		timeout = B_LENDIAN_TO_HOST_INT16(complete->supervision_timeout);
	} else if (event[2] == HCI_LE_SUBEVENT_CONN_COMPLETE
		&& paramsLength >= sizeof(hci_ev_le_conn_complete)) {
		const hci_ev_le_conn_complete* complete
			= (const hci_ev_le_conn_complete*)params;
		interval = B_LENDIAN_TO_HOST_INT16(complete->interval);
		latency = B_LENDIAN_TO_HOST_INT16(complete->latency);
		timeout = B_LENDIAN_TO_HOST_INT16(complete->supervision_timeout);
	} else {
		printf("connection complete too short\n");
		return false;
	}

	if (params[0] != 0) {
		printf("connection failed: %s (0x%02x)\n", HciStatusName(params[0]),
			params[0]);
		return false;
	}
	sConnectionHandle = Read16(params + 1) & 0x0fff;
	printf("connected: handle %#x, %s, interval %.2f ms, latency %u, "
		"supervision timeout %u ms\n", sConnectionHandle,
		params[3] == 0 ? "we are central" : "we are peripheral",
		interval * 1.25, latency, timeout * 10);
	return true;
}


static void
ReadRemoteFeatures()
{
	hci_cp_le_read_remote_features read;
	read.handle = B_HOST_TO_LENDIAN_INT16(sConnectionHandle);
	if (!RunStatusCommand("LE Read Remote Features",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_REMOTE_FEATURES), &read,
			sizeof(read)))
		return;

	uint8 event[HCI_MAX_EVENT_SIZE];
	ssize_t length = WaitForLESubevent(
		HCI_LE_SUBEVENT_READ_REMOTE_FEATURES_COMPLETE,
		HCI_LE_SUBEVENT_READ_REMOTE_FEATURES_COMPLETE, event, sizeof(event),
		5000000);
	if (length == 0 || event[1] < 1
			+ sizeof(hci_ev_le_read_remote_features_complete)) {
		printf("no remote LE features in 5 s\n");
		return;
	}
	const hci_ev_le_read_remote_features_complete* complete
		= (const hci_ev_le_read_remote_features_complete*)(event + 3);
	if (complete->status != 0) {
		printf("remote LE features: %s (0x%02x)\n",
			HciStatusName(complete->status), complete->status);
		return;
	}
	printf("remote LE features:");
	for (int i = 0; i < 8; i++)
		printf(" %02x", complete->features[i]);
	printf("\n");
	for (int bit = 0; bit < 32; bit++) {
		if ((complete->features[bit / 8] & (1 << (bit % 8))) != 0)
			printf("  bit %2d %s\n", bit, kLeFeatureNames[bit]);
	}
}


static const char*
IOCapabilityName(uint8 capability)
{
	switch (capability) {
		case 0:
			return "DisplayOnly";
		case 1:
			return "DisplayYesNo";
		case 2:
			return "KeyboardOnly";
		case 3:
			return "NoInputNoOutput";
		case 4:
			return "KeyboardDisplay";
	}
	return "reserved";
}


static void
PrintAuthReq(uint8 authReq)
{
	printf("    AuthReq 0x%02x: bonding %s, MITM %s, SC %s, keypress %s, CT2 %s\n",
		authReq, (authReq & 0x03) == 0x01 ? "yes" : "no",
		(authReq & 0x04) != 0 ? "yes" : "no",
		(authReq & 0x08) != 0 ? "yes" : "no",
		(authReq & 0x10) != 0 ? "yes" : "no",
		(authReq & 0x20) != 0 ? "yes" : "no");
}


static void
PrintKeyDistribution(const char* who, uint8 keys)
{
	printf("    %s key distribution 0x%02x:%s%s%s%s\n", who, keys,
		(keys & 0x01) != 0 ? " EncKey" : "", (keys & 0x02) != 0 ? " IdKey" : "",
		(keys & 0x04) != 0 ? " SignKey" : "",
		(keys & 0x08) != 0 ? " LinkKey" : "");
}


/*!	Prints an SMP PDU (Core 5.4, Vol 3, Part H, 3.5 and 3.6). Nothing is
	answered: what the device does after an unanswered request is part of
	what is to be learned.
*/
static void
PrintSMP(const uint8* pdu, ssize_t size)
{
	printf("[%5.1fs] SMP in:", (system_time() - sScanStart) / 1000000.0);
	for (ssize_t i = 0; i < size; i++)
		printf(" %02x", pdu[i]);
	printf("\n");
	if (size < 1)
		return;

	switch (pdu[0]) {
		case 0x01:
		case 0x02:
			printf("  Pairing %s\n", pdu[0] == 0x01 ? "Request" : "Response");
			if (size >= 7) {
				printf("    IO capability %u %s, OOB data %s\n", pdu[1],
					IOCapabilityName(pdu[1]), pdu[2] != 0 ? "present" : "none");
				PrintAuthReq(pdu[3]);
				printf("    maximum key size %u\n", pdu[4]);
				PrintKeyDistribution("initiator", pdu[5]);
				PrintKeyDistribution("responder", pdu[6]);
			}
			break;
		case 0x05:
			printf("  Pairing Failed, reason 0x%02x\n", size >= 2 ? pdu[1] : 0);
			break;
		case 0x0b:
			printf("  Security Request\n");
			if (size >= 2)
				PrintAuthReq(pdu[1]);
			break;
		default:
			printf("  SMP code 0x%02x\n", pdu[0]);
			break;
	}
}


static int
BindFixedChannel(uint16 cid)
{
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET, BLUETOOTH_PROTO_L2CAP);
	if (fd < 0) {
		fprintf(stderr, "CID %u: socket: %s\n", cid, strerror(errno));
		return -1;
	}
	sockaddr_l2cap_le local;
	memset(&local, 0, sizeof(local));
	local.l2cap_len = sizeof(local);
	local.l2cap_family = AF_BLUETOOTH;
	// any controller: BDADDR_ANY is all ones here, not all zeros
	local.l2cap_bdaddr = BDADDR_ANY;
	local.l2cap_cid = cid;
	if (bind(fd, (sockaddr*)&local, sizeof(local)) != 0) {
		fprintf(stderr, "CID %u: bind: %s (an older l2cap module, or another "
			"program holds the channel)\n", cid, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}


/*!	Exchanges the ATT MTU on the ATT fixed channel of the link, through an
	L2CAP socket, then keeps the link for \a waitSeconds and logs what the
	device sends on ATT and SMP. ATT requests of the device are answered as
	by a GATT server without attributes; SMP is only logged.
*/
static void
ProbeChannels(const bdaddr_t& address, uint8 addressType, int waitSeconds)
{
	int att = BindFixedChannel(L2CAP_CID_ATT);
	if (att < 0)
		return;
	int smp = BindFixedChannel(L2CAP_CID_SMP);

	sockaddr_l2cap_le peer;
	memset(&peer, 0, sizeof(peer));
	peer.l2cap_len = sizeof(peer);
	peer.l2cap_family = AF_BLUETOOTH;
	peer.l2cap_bdaddr = address;
	peer.l2cap_cid = L2CAP_CID_ATT;
	peer.l2cap_bdaddr_type = addressType == HCI_LE_ADDRESS_PUBLIC
		? L2CAP_BDADDR_LE_PUBLIC : L2CAP_BDADDR_LE_RANDOM;

	const uint8 request[3] = { kATTExchangeMTURequest, kATTMTU & 0xff,
		kATTMTU >> 8 };
	sScanStart = system_time();
	if (sendto(att, request, sizeof(request), 0, (sockaddr*)&peer,
			sizeof(peer)) != (ssize_t)sizeof(request)) {
		fprintf(stderr, "ATT: sendto: %s\n", strerror(errno));
		close(att);
		if (smp >= 0)
			close(smp);
		return;
	}
	printf("ATT: Exchange MTU Request, %u bytes\n", kATTMTU);

	// up to 10 s for the answer, then waitSeconds of listening
	bigtime_t deadline = system_time() + 10000000;
	bool done = false;
	while (sQuit == 0 && system_time() < deadline
		&& sConnectionHandle != kNoHandle) {
		struct pollfd fds[2];
		fds[0].fd = att;
		fds[0].events = POLLIN;
		fds[1].fd = smp;
		fds[1].events = POLLIN;
		int ready = poll(fds, smp >= 0 ? 2 : 1, 200);
		if (ready <= 0)
			continue;

		uint8 pdu[kATTMTU + 8];
		sockaddr_l2cap_le from;
		socklen_t fromLength = sizeof(from);
		if (smp >= 0 && (fds[1].revents & POLLIN) != 0) {
			ssize_t size = recvfrom(smp, pdu, sizeof(pdu), 0,
				(sockaddr*)&from, &fromLength);
			if (size > 0 && memcmp(&from.l2cap_bdaddr, &address,
					sizeof(bdaddr_t)) == 0)
				PrintSMP(pdu, size);
		}
		if ((fds[0].revents & POLLIN) == 0)
			continue;

		fromLength = sizeof(from);
		ssize_t size = recvfrom(att, pdu, sizeof(pdu), 0, (sockaddr*)&from,
			&fromLength);
		if (size < 1 || memcmp(&from.l2cap_bdaddr, &address,
				sizeof(bdaddr_t)) != 0)
			continue;

		printf("[%5.1fs] ATT in:", (system_time() - sScanStart) / 1000000.0);
		for (ssize_t i = 0; i < size && i < 24; i++)
			printf(" %02x", pdu[i]);
		printf("\n");

		uint8 answer[5];
		size_t answerSize = 0;
		switch (pdu[0]) {
			case kATTExchangeMTUResponse:
				if (size >= 3) {
					uint16 mtu = Read16(pdu + 1);
					printf("ATT MTU: we offered %u, the device %u: %u in use\n",
						kATTMTU, mtu, min_c(mtu, kATTMTU));
				}
				break;

			case kATTErrorResponse:
				if (size >= 5 && pdu[1] == kATTExchangeMTURequest) {
					printf("ATT: Exchange MTU refused (error 0x%02x): the MTU "
						"stays 23\n", pdu[4]);
				}
				break;

			case kATTExchangeMTURequest:
				// the device asks too: our MTU
				answer[0] = kATTExchangeMTUResponse;
				answer[1] = kATTMTU & 0xff;
				answer[2] = kATTMTU >> 8;
				answerSize = 3;
				break;

			case kATTHandleValueIndication:
				answer[0] = kATTHandleValueConfirmation;
				answerSize = 1;
				break;

			default:
				// a request (not a command, notification or response): we
				// have no attributes
				if ((pdu[0] & 0x41) == 0
					&& pdu[0] != kATTHandleValueConfirmation) {
					answer[0] = kATTErrorResponse;
					answer[1] = pdu[0];
					answer[2] = 0;
					answer[3] = 0;
					answer[4] = kATTRequestNotSupported;
					answerSize = 5;
				}
				break;
		}
		if (answerSize > 0)
			sendto(att, answer, answerSize, 0, (sockaddr*)&peer, sizeof(peer));

		if (!done && (pdu[0] == kATTExchangeMTUResponse
				|| (pdu[0] == kATTErrorResponse && size >= 5
					&& pdu[1] == kATTExchangeMTURequest))) {
			done = true;
			deadline = system_time() + (bigtime_t)waitSeconds * 1000000;
			printf("listening %d s for ATT and SMP (-w)\n", waitSeconds);
		}
	}
	if (!done)
		printf("ATT: no Exchange MTU Response\n");
	if (sConnectionHandle == kNoHandle)
		printf("the link went down\n");
	close(att);
	if (smp >= 0)
		close(smp);
}


static void
Disconnect()
{
	hci_disconnect command;
	command.handle = B_HOST_TO_LENDIAN_INT16(sConnectionHandle);
	command.reason = 0x13;
		// remote user terminated connection
	if (sServerMode) {
		// the server answers a disconnect to nobody but itself
		SendWithoutAnswer(PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT),
			&command, sizeof(command));
		printf("Disconnect sent through bluetooth_server\n");
		sConnectionHandle = kNoHandle;
		snooze(1000000);
		return;
	}

	if (!RunStatusCommand("Disconnect",
			PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT), &command,
			sizeof(command)))
		return;
	// HandleEvent() forgets the handle at Disconnection Complete
	bigtime_t deadline = system_time() + kServerTimeout;
	while (sConnectionHandle != kNoHandle && system_time() < deadline) {
		uint8 event[HCI_MAX_EVENT_SIZE];
		ssize_t size = ReadEvent(event, sizeof(event), kPollInterval);
		if (size > 0)
			HandleEvent(event, size);
	}
	if (sConnectionHandle != kNoHandle) {
		printf("no disconnection complete\n");
		sConnectionHandle = kNoHandle;
	}
}


/*!	Leaves the controller as bluetooth_server expects it: not scanning,
	its event mask, the LE event mask at its default.
*/
static void
Restore(bool force)
{
	// a second Ctrl-C must not cut this short
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);

	if (!sScanning && !sMasksChanged && !sLeHostChanged && !sConnecting
		&& sConnectionHandle == kNoHandle && !force)
		return;

	if (sConnecting) {
		uint8 status;
		RunCommand("LE Create Connection Cancel",
			PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN_CANCEL), NULL, 0,
			&status, sizeof(status));
		sConnecting = false;
	}
	if (sConnectionHandle != kNoHandle)
		Disconnect();
	if (sScanning || force) {
		if (SetScanEnable(false))
			sScanning = false;
	}
	// the server's masks are its own business
	if (!sServerMode && (sMasksChanged || force)) {
		if (SetEventMasks(kServerEventMask, HCI_LE_EVENT_MASK_DEFAULT))
			sMasksChanged = false;
	}
	if (sLeHostChanged) {
		if (WriteLeHostSupport(0))
			sLeHostChanged = false;
	}

	if (sScanning || sMasksChanged || sLeHostChanged) {
		fprintf(stderr, "could not restore the controller state (scanning "
			"%d, masks %d, LE host %d); run bt_le_probe -r, or power the "
			"controller off and on\n", sScanning, sMasksChanged,
			sLeHostChanged);
	} else
		printf("controller restored: scan off, event masks as "
			"bluetooth_server sets them\n");
}


static bool
FindTransport(const char* directory, char* path, size_t size, int depth)
{
	DIR* dir = opendir(directory);
	if (dir == NULL)
		return false;

	bool found = false;
	struct dirent* entry;
	while (!found && (entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		char entryPath[B_PATH_NAME_LENGTH];
		snprintf(entryPath, sizeof(entryPath), "%s/%s", directory,
			entry->d_name);
		struct stat st;
		if (stat(entryPath, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			if (depth > 0)
				found = FindTransport(entryPath, path, size, depth - 1);
		} else if (S_ISCHR(st.st_mode)) {
			strlcpy(path, entryPath, size);
			found = true;
		}
	}
	closedir(dir);
	return found;
}


/*!	Puts the LE events bluetooth_server sends to its watchers into the
	port the direct mode reads the kernel's events from: the rest of the
	tool sees no difference.
*/
// #pragma mark - -p


static const char*
PairingStageName(int32 stage)
{
	static const char* kNames[] = { "connected", "bond lookup", "SMP",
		"SMP channel", "Pairing Request sent", "Pairing Response received",
		"confirm values", "random values", "encrypting", "keys", "saving",
		"HID", "done", "cleanup" };
	return stage >= 0 && stage < (int32)(sizeof(kNames) / sizeof(kNames[0]))
		? kNames[stage] : "?";
}


static const char*
PairingMethodName(int32 method)
{
	switch (method) {
		case 0:
			return "Just Works";
		case 1:
			return "Numeric Comparison";
		case 2:
			return "Passkey Entry, shown here, typed on the device";
		case 3:
			return "Passkey Entry, shown on the device, typed here";
		case 4:
			return "Passkey Entry, typed on both";
	}
	return "none";
}


//! what bluetooth_server tells of a pairing (BT_MSG_LE_PAIR), printed
static void
PrintPairing(BMessage* message)
{
	if (message->what == BT_MSG_LE_PAIR_PROGRESS) {
		int32 passkey;
		if (message->FindInt32("passkey", &passkey) == B_OK) {
			// a Logitech left/right click sequence is for its Bolt
			// receiver (HID++), not for Bluetooth pairing
			printf("PASSKEY: type %06" B_PRId32 " on the device, then "
				"Enter\n", passkey);
		} else {
			printf("pairing: %s\n",
				PairingStageName(message->GetInt32("stage", -1)));
		}
		return;
	}
	if (message->what == BT_MSG_LE_HID_REPORT) {
		const void* data;
		ssize_t size;
		if (message->FindData("report", B_RAW_TYPE, &data, &size) != B_OK)
			return;
		printf("[%5.1fs] input report %u:",
			(system_time() - sScanStart) / 1000000.0,
			message->GetUInt8("report_id", 0));
		for (ssize_t i = 0; i < size; i++)
			printf(" %02x", ((const uint8*)data)[i]);
		printf("\n");
		return;
	}

	// BT_MSG_LE_PAIR_RESULT
	sPairStatus = message->GetInt32("status", B_ERROR);
	printf("pairing: %s", strerror(sPairStatus));
	const char* detail;
	if (message->FindString("detail", &detail) == B_OK && detail[0] != '\0')
		printf(" (%s)", detail);
	printf("\n");
	const void* data;
	ssize_t size;
	if (message->FindData("pairing_response", B_RAW_TYPE, &data, &size)
			== B_OK && size == 7) {
		const uint8* response = (const uint8*)data;
		printf("the device's Pairing Response:");
		for (int i = 0; i < 7; i++)
			printf(" %02x", response[i]);
		printf("\n");
		if (response[0] == 0x02) {
			printf("    IO capability %u %s, OOB data %s\n", response[1],
				IOCapabilityName(response[1]),
				response[2] != 0 ? "present" : "none");
			PrintAuthReq(response[3]);
			printf("    maximum key size %u\n", response[4]);
			PrintKeyDistribution("initiator", response[5]);
			PrintKeyDistribution("responder", response[6]);
		}
	}
	printf("method %s, Secure Connections %s, authenticated %s, bonded %s\n",
		PairingMethodName(message->GetInt32("method", -1)),
		message->GetBool("secure_connections", false) ? "yes" : "no",
		message->GetBool("authenticated", false) ? "yes" : "no",
		message->GetBool("bonded", false) ? "yes" : "no");
	int32 hid;
	if (message->FindInt32("hid", &hid) == B_OK)
		printf("HID over GATT: %s\n", strerror(hid));
	release_sem(sPairDone);
}


class EventForwarder : public BLooper {
public:
	EventForwarder()
		:
		BLooper("bt_le_probe events")
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == BT_MSG_LE_PAIR_PROGRESS
			|| message->what == BT_MSG_LE_PAIR_RESULT
			|| message->what == BT_MSG_LE_HID_REPORT) {
			PrintPairing(message);
			return;
		}

		const void* event;
		ssize_t size;
		int32 hid;
		if (message->what != BT_MSG_LE_EVENT
			|| message->FindInt32("hci_id", &hid) != B_OK
			|| message->FindData("event", B_ANY_TYPE, &event, &size) != B_OK) {
			BLooper::MessageReceived(message);
			return;
		}
		// dropped when the reader falls behind, as the server drops them
		write_port_etc(sPort, PACK_PORTCODE(BT_EVENT, hid, 0), event, size,
			B_RELATIVE_TIMEOUT, 0);
	}
};


static status_t
StartServerMode()
{
	sServer = BMessenger(BLUETOOTH_SIGNATURE);
	BMessage request(BT_MSG_ACQUIRE_LOCAL_DEVICE);
	BMessage reply;
	if (!sServer.IsValid()
		|| sServer.SendMessage(&request, &reply, B_INFINITE_TIMEOUT,
			kServerTimeout) != B_OK
		|| reply.FindInt32("hci_id", &sHid) != B_OK || sHid < 0) {
		fprintf(stderr, "bluetooth_server has no controller\n");
		return B_ERROR;
	}

	sPort = create_port(256, "bt_le_probe events");
	if (sPort < 0)
		return sPort;
	sForwarder = new EventForwarder;
	sForwarder->Run();

	BMessage watch(BT_START_WATCHING_LE);
	watch.AddMessenger("messenger", BMessenger(sForwarder));
	sServer.SendMessage(&watch, &reply, B_INFINITE_TIMEOUT, kServerTimeout);
	printf("through bluetooth_server, HCI device %" B_PRId32 "\n", sHid);
	return B_OK;
}


static void
StopServerMode()
{
	BMessage watch(BT_STOP_WATCHING_LE);
	watch.AddMessenger("messenger", BMessenger(sForwarder));
	BMessage reply;
	sServer.SendMessage(&watch, &reply, B_INFINITE_TIMEOUT, kServerTimeout);
	if (sForwarder->Lock())
		sForwarder->Quit();
	delete_port(sPort);
}


/*!	Asks bluetooth_server to pair with the device (BT_MSG_LE_PAIR): it
	connects, pairs, bonds and sets up HID over GATT, and keeps the link;
	the input reports are printed for \a seconds. Legacy pairing only with
	\a allowLegacy.
*/
static int
PairThroughServer(const bdaddr_t& address, uint8 type, int seconds,
	bool allowLegacy)
{
	if (!sServerMode) {
		fprintf(stderr, "-p: pairing goes through bluetooth_server, which "
			"does not run\n");
		return 1;
	}
	sPairDone = create_sem(0, "pairing done");
	sScanStart = system_time();

	BMessage request(BT_MSG_LE_PAIR);
	request.AddInt32("hci_id", sHid);
	request.AddData("address", B_ANY_TYPE, &address, sizeof(address));
	request.AddUInt8("address_type", type);
	request.AddMessenger("listener", BMessenger(sForwarder));
	request.AddInt32("report_seconds", seconds);
	request.AddBool("allow_legacy", allowLegacy);
	BMessage reply;
	status_t status = sServer.SendMessage(&request, &reply,
		B_INFINITE_TIMEOUT, kServerTimeout);
	if (status == B_OK)
		status = reply.GetInt32("status", B_ERROR);
	if (status != B_OK) {
		fprintf(stderr, "-p: bluetooth_server: %s\n", strerror(status));
		return 1;
	}
	char text[18];
	FormatAddress(address, text, sizeof(text));
	printf("pairing with %s through bluetooth_server: answer its window if "
		"it shows one\n", text);

	// the user may have to answer a window: up to two minutes
	bigtime_t deadline = system_time() + 120000000;
	while (sQuit == 0 && system_time() < deadline
		&& acquire_sem_etc(sPairDone, 1, B_RELATIVE_TIMEOUT, kPollInterval)
			!= B_OK)
		;
	if (sPairStatus != B_OK)
		return 1;

	printf("input reports for %d s: move the mouse (Ctrl-C stops)\n",
		seconds);
	deadline = system_time() + (bigtime_t)seconds * 1000000;
	while (sQuit == 0 && system_time() < deadline)
		snooze(kPollInterval);
	printf("done; bluetooth_server keeps the link and the device\n");
	return 0;
}


static void
Usage()
{
	fprintf(stderr, "usage: bt_le_probe [-d device] [-t seconds] "
		"[-s passive|active|both|none] [-r]\n"
		"       [-c|-p address public|random [-w seconds] [-l]]\n"
		"  -d  HCI transport device (default: the first in /dev/bluetooth/h2);\n"
		"      bluetooth_server must not run\n"
		"  -t  seconds per scan (default 20)\n"
		"  -s  which scans to run (default both)\n"
		"  -r  only restore the controller (scan off, event masks) and exit\n"
		"  -c  connect to a device, read its LE features and ATT MTU, log\n"
		"      what it sends on ATT and SMP (unanswered) for -w seconds\n"
		"      (default 30), and disconnect\n"
		"  -p  pair through bluetooth_server (bond, HID over GATT; the server\n"
		"      keeps the link) and print the input reports for -w seconds\n"
		"  -l  with -p: allow legacy pairing with a device without Secure\n"
		"      Connections (weaker; its Just Works is asked about again)\n"
		"With bluetooth_server running, the commands and events go through\n"
		"it; without it, the tool opens the controller itself.\n");
}


static status_t OpenDevice(const char* devicePath);


int
main(int argc, char** argv)
{
	const char* devicePath = NULL;
	int seconds = 20;
	bool passive = true;
	bool active = true;
	bool restoreOnly = false;
	const char* connectTo = NULL;
	const char* pairWith = NULL;
	int waitSeconds = 30;
	bool allowLegacy = false;

	int option;
	while ((option = getopt(argc, argv, "d:t:s:rc:p:w:lh")) != -1) {
		switch (option) {
			case 'l':
				allowLegacy = true;
				break;
			case 'c':
				connectTo = optarg;
				break;
			case 'p':
				pairWith = optarg;
				break;
			case 'w':
				waitSeconds = atoi(optarg);
				if (waitSeconds < 0 || waitSeconds > 600) {
					Usage();
					return 1;
				}
				break;
			case 'd':
				devicePath = optarg;
				break;
			case 't':
				seconds = atoi(optarg);
				if (seconds <= 0 || seconds > 3600) {
					Usage();
					return 1;
				}
				break;
			case 's':
				passive = strcmp(optarg, "passive") == 0
					|| strcmp(optarg, "both") == 0;
				active = strcmp(optarg, "active") == 0
					|| strcmp(optarg, "both") == 0;
				if (!passive && !active && strcmp(optarg, "none") != 0) {
					Usage();
					return 1;
				}
				break;
			case 'r':
				restoreOnly = true;
				break;
			default:
				Usage();
				return 1;
		}
	}

	bdaddr_t connectAddress;
	uint8 connectType = HCI_LE_ADDRESS_PUBLIC;
	if (pairWith != NULL && connectTo == NULL)
		connectTo = pairWith;
	if (connectTo != NULL) {
		const char* type = optind < argc ? argv[optind] : "";
		if (strcmp(type, "random") == 0 || strcmp(type, "1") == 0)
			connectType = HCI_LE_ADDRESS_RANDOM;
		else if (strcmp(type, "public") != 0 && strcmp(type, "0") != 0) {
			Usage();
			return 1;
		}
		if (!ParseAddress(connectTo, &connectAddress)) {
			fprintf(stderr, "%s: not an address\n", connectTo);
			return 1;
		}
	}

	// the kernel's event port is the server's
	sServerMode = find_port(BT_USERLAND_PORT_NAME) >= 0;
	if (sServerMode && devicePath != NULL) {
		fprintf(stderr, "-d: bluetooth_server runs and holds the device\n");
		return 1;
	}

	signal(SIGINT, QuitSignal);
	signal(SIGTERM, QuitSignal);
	signal(SIGHUP, QuitSignal);

	if (sServerMode) {
		if (StartServerMode() != B_OK)
			return 1;
	} else if (OpenDevice(devicePath) != B_OK)
		return 1;

	int result = 0;
	if (restoreOnly)
		Restore(true);
	else if (pairWith != NULL)
		result = PairThroughServer(connectAddress, connectType, waitSeconds,
			allowLegacy);
	else if (connectTo != NULL) {
		if (ReadInformation() && sQuit == 0 && EnableLeEvents() && sQuit == 0
			&& Connect(connectAddress, connectType)) {
			ReadRemoteFeatures();
			ProbeChannels(connectAddress, connectType, waitSeconds);
			Disconnect();
		} else
			result = 1;
		Restore(false);
	} else {
		if (ReadInformation() && sQuit == 0 && EnableLeEvents()) {
			if (passive && sQuit == 0)
				Scan(HCI_LE_SCAN_PASSIVE, seconds);
			if (active && sQuit == 0)
				Scan(HCI_LE_SCAN_ACTIVE, seconds);
			PrintSummary();
		} else
			result = 1;
		Restore(false);
	}
	if (sScanning || sMasksChanged || sLeHostChanged)
		result = 1;

	if (sServerMode)
		StopServerMode();
	else {
		close(sDevice);
		delete_port(sPort);
	}
	return result;
}


/*!	Opens the controller, as bluetooth_server does: the events of every
	controller go to the port it creates from BT_UP on.
*/
static status_t
OpenDevice(const char* devicePath)
{
	char path[B_PATH_NAME_LENGTH];
	if (devicePath == NULL) {
		if (!FindTransport("/dev/bluetooth/h2", path, sizeof(path), 2)) {
			fprintf(stderr, "no device in /dev/bluetooth/h2\n");
			return B_ENTRY_NOT_FOUND;
		}
		devicePath = path;
	}

	// the kernel posts the events of every controller to this port, from
	// BT_UP on
	sPort = create_port(64, BT_USERLAND_PORT_NAME);
	if (sPort < 0) {
		fprintf(stderr, "cannot create the event port: %s\n", strerror(sPort));
		return sPort;
	}

	sDevice = open(devicePath, O_RDWR);
	if (sDevice < 0) {
		fprintf(stderr, "cannot open %s: %s (is another program using it?)\n",
			devicePath, strerror(errno));
		delete_port(sPort);
		return B_ERROR;
	}

	uint32 dummy = 0;
	if (ioctl(sDevice, GET_HCI_ID, &sHid, sizeof(sHid)) < 0
		|| ioctl(sDevice, BT_UP, &dummy, sizeof(dummy)) < 0) {
		fprintf(stderr, "%s: cannot start the device: %s\n", devicePath,
			strerror(errno));
		close(sDevice);
		delete_port(sPort);
		return B_ERROR;
	}
	printf("%s: HCI device %" B_PRId32 "\n", devicePath, sHid);
	return B_OK;
}
