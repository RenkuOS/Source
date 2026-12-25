/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */

/*!	\file bt_le_probe.cpp
	\brief Reads the Bluetooth Low Energy capabilities of an h2 HCI controller
		and lists the LE devices advertising near it.

	bluetooth_server cannot carry this: it answers only the commands it knows
	(an unknown Command Complete gets no reply at all), and it does not pass
	LE Meta events on. The tool therefore does what the server does: it
	creates the kernel's event port, opens the transport device, sends
	commands with ISSUE_BT_COMMAND and reads the events from the port. The
	port has one reader and the device one opener, so bluetooth_server must
	not run at the same time; the tool refuses to start when it finds the
	port.

	The controller keeps its state when the device is closed, so the tool
	always stops scanning and puts back the event masks bluetooth_server
	uses before it exits, also on SIGINT, SIGTERM and SIGHUP.
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ByteOrder.h>
#include <OS.h>

#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/HCI/btHCI_event.h>
#include <bluetooth/HCI/btHCI_transport.h>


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


/*!	Sends a command and waits for its Command Complete; events that arrive
	meanwhile are handled as usual.
	\param reply receives the return parameters; the first byte is the
		HCI status.
	\param replySize the size of the return parameters the caller expects.
	\return true when the controller answered with status 0 and at least
		\a replySize bytes.
*/
static bool
RunCommand(const char* name, uint16 opcode, const void* params, uint8 length,
	void* reply, size_t replySize)
{
	uint8 command[HCI_COMMAND_HDR_SIZE + 255];
	hci_command_header* header = (hci_command_header*)command;
	header->opcode = B_HOST_TO_LENDIAN_INT16(opcode);
	header->clen = length;
	if (length > 0)
		memcpy(command + HCI_COMMAND_HDR_SIZE, params, length);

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
			// none of our commands has a Command Status on success
			printf("%s: refused, %s (0x%02x)\n", name,
				HciStatusName(eventParams[0]), eventParams[0]);
			return false;
		}

		HandleEvent(event, size);
	}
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


/*!	Reads and prints what the controller says about LE.
	\return false when the controller has no LE, or does not answer.
*/
static bool
ReadInformation()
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

	hci_rp_read_loc_supported_cmd commands;
	bool haveCommands = RunCommand("Read Local Supported Commands",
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
	sMasksChanged = true;
	if (!SetEventMasks(kServerEventMask | HCI_EVENT_MASK_LE_META,
			HCI_LE_EVENT_MASK_CONN_COMPLETE
				| HCI_LE_EVENT_MASK_ADVERTISING_REPORT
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

	if (!sScanning && !sMasksChanged && !sLeHostChanged && !force)
		return;

	if (sScanning || force) {
		if (SetScanEnable(false))
			sScanning = false;
	}
	if (sMasksChanged || force) {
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


static void
Usage()
{
	fprintf(stderr, "usage: bt_le_probe [-d device] [-t seconds] "
		"[-s passive|active|both|none] [-r]\n"
		"  -d  HCI transport device (default: the first in /dev/bluetooth/h2)\n"
		"  -t  seconds per scan (default 20)\n"
		"  -s  which scans to run (default both)\n"
		"  -r  only restore the controller (scan off, event masks) and exit\n"
		"bluetooth_server must not be running: quit it with\n"
		"  hey -s application/x-vnd.Haiku-bluetooth_server quit\n");
}


int
main(int argc, char** argv)
{
	const char* devicePath = NULL;
	int seconds = 20;
	bool passive = true;
	bool active = true;
	bool restoreOnly = false;

	int option;
	while ((option = getopt(argc, argv, "d:t:s:rh")) != -1) {
		switch (option) {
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

	if (find_port(BT_USERLAND_PORT_NAME) >= 0) {
		fprintf(stderr, "the port \"%s\" exists: bluetooth_server (or another "
			"HCI client) is running.\n", BT_USERLAND_PORT_NAME);
		Usage();
		return 1;
	}

	char path[B_PATH_NAME_LENGTH];
	if (devicePath == NULL) {
		if (!FindTransport("/dev/bluetooth/h2", path, sizeof(path), 2)) {
			fprintf(stderr, "no device in /dev/bluetooth/h2\n");
			return 1;
		}
		devicePath = path;
	}

	// the kernel posts the events of every controller to this port, from
	// BT_UP on
	sPort = create_port(64, BT_USERLAND_PORT_NAME);
	if (sPort < 0) {
		fprintf(stderr, "cannot create the event port: %s\n", strerror(sPort));
		return 1;
	}

	sDevice = open(devicePath, O_RDWR);
	if (sDevice < 0) {
		fprintf(stderr, "cannot open %s: %s (is another program using it?)\n",
			devicePath, strerror(errno));
		delete_port(sPort);
		return 1;
	}

	uint32 dummy = 0;
	if (ioctl(sDevice, GET_HCI_ID, &sHid, sizeof(sHid)) < 0
		|| ioctl(sDevice, BT_UP, &dummy, sizeof(dummy)) < 0) {
		fprintf(stderr, "%s: cannot start the device: %s\n", devicePath,
			strerror(errno));
		close(sDevice);
		delete_port(sPort);
		return 1;
	}
	printf("%s: HCI device %" B_PRId32 "\n", devicePath, sHid);

	signal(SIGINT, QuitSignal);
	signal(SIGTERM, QuitSignal);
	signal(SIGHUP, QuitSignal);

	int result = 0;
	if (restoreOnly)
		Restore(true);
	else {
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

	close(sDevice);
	delete_port(sPort);
	return result;
}
