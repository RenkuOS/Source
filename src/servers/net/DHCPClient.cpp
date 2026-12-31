/*
 * Copyright 2006-2018, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Vegard Wærp, vegarwa@online.no
 *		Philippe Houdoin, <phoudoin at haiku-os dot org>
 */


#include "DHCPClient.h"

#include <Message.h>
#include <MessageRunner.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>

#include <algorithm>
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <syslog.h>
#include <sys/sockio.h>
#include <sys/time.h>
#include <unistd.h>

#include <Debug.h>
#include <Message.h>
#include <MessageRunner.h>
#include <Looper.h>

#include "AutoconfigPolicy.h"
#include "NetServer.h"


// See RFC 2131 for DHCP, see RFC 1533 for BOOTP/DHCP options

#define DHCP_CLIENT_PORT	68
#define DHCP_SERVER_PORT	67

#define DEFAULT_TIMEOUT		0.25	// secs
#define MAX_TIMEOUT			64		// secs

#define AS_USECS(t) (1000000 * t)

#define MAX_RETRIES			5

enum message_opcode {
	BOOT_REQUEST = 1,
	BOOT_REPLY
};

enum message_option {
	OPTION_MAGIC = 0x63825363,

	// generic options
	OPTION_PAD = 0,
	OPTION_END = 255,
	OPTION_SUBNET_MASK = 1,
	OPTION_TIME_OFFSET = 2,
	OPTION_ROUTER_ADDRESS = 3,
	OPTION_DOMAIN_NAME_SERVER = 6,
	OPTION_HOST_NAME = 12,
	OPTION_DOMAIN_NAME = 15,
	OPTION_MAX_DATAGRAM_SIZE = 22,
	OPTION_INTERFACE_MTU = 26,
	OPTION_BROADCAST_ADDRESS = 28,
	OPTION_NETWORK_TIME_PROTOCOL_SERVERS = 42,
	OPTION_NETBIOS_NAME_SERVER = 44,
	OPTION_NETBIOS_SCOPE = 47,

	// DHCP specific options
	OPTION_REQUEST_IP_ADDRESS = 50,
	OPTION_ADDRESS_LEASE_TIME = 51,
	OPTION_OVERLOAD = 52,
	OPTION_MESSAGE_TYPE = 53,
	OPTION_SERVER_ADDRESS = 54,
	OPTION_REQUEST_PARAMETERS = 55,
	OPTION_ERROR_MESSAGE = 56,
	OPTION_MAX_MESSAGE_SIZE = 57,
	OPTION_RENEWAL_TIME = 58,
	OPTION_REBINDING_TIME = 59,
	OPTION_CLASS_IDENTIFIER = 60,
	OPTION_CLIENT_IDENTIFIER = 61,
};

enum message_type {
	DHCP_NONE = 0,
	DHCP_DISCOVER = 1,
	DHCP_OFFER = 2,
	DHCP_REQUEST = 3,
	DHCP_DECLINE = 4,
	DHCP_ACK = 5,
	DHCP_NACK = 6,
	DHCP_RELEASE = 7,
	DHCP_INFORM = 8
};

struct dhcp_option_cookie {
	dhcp_option_cookie()
		:
		state(0),
		file_has_options(false),
		server_name_has_options(false)
	{
	}

	const uint8* next;
	uint8	state;
	bool	file_has_options;
	bool	server_name_has_options;
};

struct dhcp_message {
	dhcp_message(message_type type);

	uint8		opcode;
	uint8		hardware_type;
	uint8		hardware_address_length;
	uint8		hop_count;
	uint32		transaction_id;
	uint16		seconds_since_start;
	uint16		flags;
	in_addr_t	client_address;
	in_addr_t	your_address;
	in_addr_t	server_address;
	in_addr_t	gateway_address;
	uint8		mac_address[16];
	uint8		server_name[64];
	uint8		file[128];
	uint32		options_magic;
	uint8		options[1260];

	size_t MinSize() const { return 576; }
	size_t Size() const;

	bool HasOptions() const;
	bool NextOption(dhcp_option_cookie& cookie, message_option& option,
		const uint8*& data, size_t& size, size_t receivedSize) const;
	const uint8* FindOption(message_option which) const;
	const uint8* LastOption() const;
	message_type Type() const;
	message_type Type(size_t receivedSize) const;

	uint8* PrepareMessage(uint8 type);
	uint8* PutOption(uint8* options, message_option option);
	uint8* PutOption(uint8* options, message_option option, uint8 data);
	uint8* PutOption(uint8* options, message_option option, uint16 data);
	uint8* PutOption(uint8* options, message_option option, uint32 data);
	uint8* PutOption(uint8* options, message_option option, const uint8* data,
		uint32 size);
	uint8* FinishOptions(uint8* options);

	static const char* TypeToString(message_type type);
} _PACKED;

struct socket_timeout {
	socket_timeout(int socket)
		:
		timeout(time_t(AS_USECS(DEFAULT_TIMEOUT))),
		tries(0)
	{
		UpdateSocket(socket);
	}

	bigtime_t timeout; // in micro secs
	uint8 tries;

	bool Shift(int socket, bigtime_t stateMaxTime, bool renewing,
		const char* device);
	void UpdateSocket(int socket) const;
};

#define DHCP_FLAG_BROADCAST		0x8000

#define ARP_HARDWARE_TYPE_ETHER	1

const uint32 kMsgLeaseTime = 'lstm';

static const uint8 kRequestParameters[] = {
	OPTION_SUBNET_MASK, OPTION_ROUTER_ADDRESS,
	OPTION_DOMAIN_NAME_SERVER, OPTION_BROADCAST_ADDRESS,
	OPTION_DOMAIN_NAME
};

static bool
is_valid_unicast_ipv4_address(const uint8* data)
{
	in_addr_t address;
	memcpy(&address, data, sizeof(address));
	uint32 host = ntohl(address);

	// Reject this-net, loopback, multicast, reserved class-E, and the
	// limited broadcast address. Subnet-directed broadcasts cannot be known
	// before the offered mask is validated, but these ranges are never valid
	// hosts, gateways, or resolvers on a LAN interface.
	if ((host & 0xff000000) == 0
		|| (host & 0xff000000) == 0x7f000000
		|| (host & 0xf0000000) == 0xe0000000
		|| (host & 0xf0000000) == 0xf0000000)
		return false;
	return true;
}


static bool
is_valid_ipv4_netmask(const uint8* data)
{
	in_addr_t maskAddress;
	memcpy(&maskAddress, data, sizeof(maskAddress));
	uint32 mask = ntohl(maskAddress);
	uint32 inverse = ~mask;
	return (inverse & (inverse + 1)) == 0;
}


dhcp_message::dhcp_message(message_type type)
{
	// ASSERT(this == offsetof(this, opcode));
	memset(this, 0, sizeof(*this));
	options_magic = htonl(OPTION_MAGIC);

	uint8* next = PrepareMessage(type);
	FinishOptions(next);
}


bool
dhcp_message::HasOptions() const
{
	return options_magic == htonl(OPTION_MAGIC);
}


static size_t
field_bytes_left(size_t fieldOffset, size_t fieldSize, const uint8* field,
	const uint8* next, size_t receivedSize)
{
	if (receivedSize > sizeof(dhcp_message))
		receivedSize = sizeof(dhcp_message);
	if (receivedSize <= fieldOffset)
		return 0;

	size_t available = std::min(fieldSize, receivedSize - fieldOffset);
	if (next < field || next > field + available)
		return 0;
	return available - (size_t)(next - field);
}


bool
dhcp_message::NextOption(dhcp_option_cookie& cookie,
	message_option& option, const uint8*& data, size_t& size,
	size_t receivedSize) const
{
	if (!HasOptions())
		return false;

	if (cookie.state == 0) {
		cookie.state++;
		cookie.next = options;
	}

	uint32 bytesLeft = 0;

	switch (cookie.state) {
		case 1:
			// options from "options"
			bytesLeft = field_bytes_left(offsetof(dhcp_message, options),
				sizeof(options), options, cookie.next, receivedSize);
			break;

		case 2:
			// options from "file"
			bytesLeft = field_bytes_left(offsetof(dhcp_message, file),
				sizeof(file), file, cookie.next, receivedSize);
			break;

		case 3:
			// options from "server_name"
			bytesLeft = field_bytes_left(offsetof(dhcp_message, server_name),
				sizeof(server_name), server_name, cookie.next, receivedSize);
			break;
	}

	while (true) {
		if (bytesLeft == 0) {
			cookie.state++;

			// handle option overload in file and/or server_name fields.
			switch (cookie.state) {
				case 2:
					// options from "file" field
					if (cookie.file_has_options) {
						bytesLeft = field_bytes_left(offsetof(dhcp_message, file),
							sizeof(file), file, file, receivedSize);
						cookie.next = file;
					}
					break;

				case 3:
					// options from "server_name" field
					if (cookie.server_name_has_options) {
						bytesLeft = field_bytes_left(offsetof(dhcp_message, server_name),
							sizeof(server_name), server_name, server_name, receivedSize);
						cookie.next = server_name;
					}
					break;

				default:
					// no more place to look for options
					// if last option is not OPTION_END,
					// there is no space left for other option!
					if (option != OPTION_END)
						cookie.next = NULL;
					return false;
			}

			if (bytesLeft == 0) {
				// no options in this state, try next one
				continue;
			}
		}

		option = (message_option)cookie.next[0];
		if (option == OPTION_END) {
			bytesLeft = 0;
			continue;
		} else if (option == OPTION_PAD) {
			bytesLeft--;
			cookie.next++;
			continue;
		}

		if (bytesLeft < 2)
			return false;

		size = cookie.next[1];
		if (size > bytesLeft - 2)
			return false;

		data = &cookie.next[2];
		cookie.next += 2 + size;
		bytesLeft -= 2 + size;

		if (option == OPTION_OVERLOAD) {
			if (size != 1)
				return false;
			cookie.file_has_options = data[0] & 1;
			cookie.server_name_has_options = data[0] & 2;
			continue;
		}

		return true;
	}
}


const uint8*
dhcp_message::FindOption(message_option which) const
{
	dhcp_option_cookie cookie;
	message_option option;
	const uint8* data;
	size_t size;
	while (NextOption(cookie, option, data, size, sizeof(dhcp_message))) {
		// iterate through all options
		if (option == which)
			return data;
	}

	return NULL;
}


const uint8*
dhcp_message::LastOption() const
{
	dhcp_option_cookie cookie;
	message_option option;
	const uint8* data;
	size_t size;
	while (NextOption(cookie, option, data, size, sizeof(dhcp_message))) {
		// iterate through all options
	}

	return cookie.next;
}


message_type
dhcp_message::Type() const
{
	return Type(sizeof(dhcp_message));
}


message_type
dhcp_message::Type(size_t receivedSize) const
{
	dhcp_option_cookie cookie;
	message_option option;
	const uint8* data;
	size_t size;
	while (NextOption(cookie, option, data, size, receivedSize)) {
		if (option == OPTION_MESSAGE_TYPE) {
			if (size != 1)
				return DHCP_NONE;
			return (message_type)data[0];
		}
	}

	return DHCP_NONE;
}


size_t
dhcp_message::Size() const
{
	const uint8* last = LastOption();

	if (last < options) {
		// if last option is stored above "options" field, it means
		// the whole options field and message is already filled...
		return sizeof(dhcp_message);
	}

	return sizeof(dhcp_message) - sizeof(options) + last + 1 - options;
}


uint8*
dhcp_message::PrepareMessage(uint8 type)
{
	uint8* next = options;
	next = PutOption(next, OPTION_MESSAGE_TYPE, type);
	next = PutOption(next, OPTION_MAX_MESSAGE_SIZE,
		(uint16)htons(sizeof(dhcp_message)));
	return next;
}


uint8*
dhcp_message::PutOption(uint8* options, message_option option)
{
	options[0] = option;
	return options + 1;
}


uint8*
dhcp_message::PutOption(uint8* options, message_option option, uint8 data)
{
	return PutOption(options, option, &data, 1);
}


uint8*
dhcp_message::PutOption(uint8* options, message_option option, uint16 data)
{
	return PutOption(options, option, (uint8*)&data, sizeof(data));
}


uint8*
dhcp_message::PutOption(uint8* options, message_option option, uint32 data)
{
	return PutOption(options, option, (uint8*)&data, sizeof(data));
}


uint8*
dhcp_message::PutOption(uint8* options, message_option option,
	const uint8* data, uint32 size)
{
	if (options == NULL || size > 255)
		return NULL;

	uintptr_t end = reinterpret_cast<uintptr_t>(this->options + sizeof(this->options));
	uintptr_t current = reinterpret_cast<uintptr_t>(options);
	uintptr_t needed = 3 + size;
		// option header, payload, and space for OPTION_END
	if (current < reinterpret_cast<uintptr_t>(this->options)
		|| current > end || needed > end - current) {
		return NULL;
	}

	options[0] = option;
	options[1] = size;
	memcpy(&options[2], data, size);

	return options + 2 + size;
}


uint8*
dhcp_message::FinishOptions(uint8* options)
{
	if (options == NULL)
		return NULL;
	return PutOption(options, OPTION_END);
}


/*static*/ const char*
dhcp_message::TypeToString(message_type type)
{
	switch (type) {
#define CASE(x) case x: return #x;
		CASE(DHCP_NONE)
		CASE(DHCP_DISCOVER)
		CASE(DHCP_OFFER)
		CASE(DHCP_REQUEST)
		CASE(DHCP_DECLINE)
		CASE(DHCP_ACK)
		CASE(DHCP_NACK)
		CASE(DHCP_RELEASE)
		CASE(DHCP_INFORM)
#undef CASE
	}

	return "<unknown>";
}


void
socket_timeout::UpdateSocket(int socket) const
{
	struct timeval value;
	value.tv_sec = timeout / 1000000;
	value.tv_usec = timeout % 1000000;
	setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
}


bool
socket_timeout::Shift(int socket, bigtime_t stateMaxTime, bool renewing,
	const char* device)
{
	if (tries == UINT8_MAX)
		return false;

	tries++;

	if (tries > MAX_RETRIES) {
		bigtime_t now = system_time();
		if (stateMaxTime == -1 || stateMaxTime < now)
			return false;
		bigtime_t remaining = stateMaxTime - now;
		if (renewing) {
			// We still have an address: RFC 2131, section 4.4.5 asks for half
			// of the remaining time, but at least 60 seconds.
			timeout = std::max(remaining / 2 + 1, bigtime_t(AS_USECS(60)));
		} else {
			// Keep doubling (section 4.1), but start over when the time for
			// this state is up.
			timeout = std::min(timeout * 2, remaining + 1);
		}
	} else
		timeout += timeout;

	if (timeout > AS_USECS(MAX_TIMEOUT))
		timeout = AS_USECS(MAX_TIMEOUT);

	syslog(LOG_DEBUG, "%s: Timeout shift: %" B_PRIdTIME " msecs (try %" B_PRIu8 ")\n",
		device, timeout / 1000, tries);

	UpdateSocket(socket);
	return true;
}


//	#pragma mark -


DHCPClient::DHCPClient(BMessenger target, const char* device)
	:
	AutoconfigClient("dhcp", target, device),
	fConfiguration(kMsgConfigureInterface),
	fResolverConfiguration(kMsgConfigureResolver),
	fRunner(NULL),
	fNegotiateThread(-1),
	fAssignedAddress(0),
	fServer(AF_INET, NULL, DHCP_SERVER_PORT, B_UNCONFIGURED_ADDRESS_FAMILIES),
	fStartTime(0),
	fRequestTime(0),
	fRenewalTime(0),
	fRebindingTime(0),
	fLeaseTime(0)
{
	if (getentropy(&fTransactionID, sizeof(fTransactionID)) != 0)
		fTransactionID = (uint32)system_time() ^ ((uint32)getpid() << 16);

	BNetworkAddress link;
	BNetworkInterface interface(device);
	fStatus = interface.GetHardwareAddress(link);
	if (fStatus != B_OK)
		return;

	memcpy(fMAC, link.LinkLevelAddress(), sizeof(fMAC));

	// Check for interface previous auto-configured address, if any.
	BNetworkInterfaceAddress interfaceAddress;
	int index = interface.FindFirstAddress(AF_INET);
	if (index >= 0
		&& interface.GetAddressAt(index, interfaceAddress) == B_OK
		&& (interfaceAddress.Flags() & IFAF_AUTO_CONFIGURED) != 0) {
		BNetworkAddress address = interfaceAddress.Address();
		const sockaddr_in& addr = (sockaddr_in&)address.SockAddr();
		fAssignedAddress = addr.sin_addr.s_addr;

		if ((ntohl(fAssignedAddress) & IN_CLASSB_NET) == 0xa9fe0000) {
			// previous auto-configured address is a link-local one:
			// there is no point asking a DHCP server to renew such
			// server-less assigned address...
			fAssignedAddress = 0;
		}
	}
}


DHCPClient::~DHCPClient()
{
	thread_id thread = fNegotiateThread;
	if (thread != -1) {
		fNegotiateThread = -1;
		suspend_thread(thread);
		resume_thread(thread);

		UnlockLooper();
		wait_for_thread(thread, NULL);
		LockLooper();
	}

	delete fRunner;

	// Withdraw the resolver source owned by this client as well as the lease.
	BMessage withdrawal(kMsgConfigureResolver);
	withdrawal.AddString("device", Device());
	withdrawal.AddString(kResolverFieldSource, kResolverSourceDHCPv4);
	withdrawal.AddBool(kResolverFieldActive, false);
	Target().SendMessage(&withdrawal);

	if (fStatus != B_OK)
		return;

	int socket = ::socket(AF_INET, SOCK_DGRAM, 0);
	if (socket < 0)
		return;

	// release lease

	dhcp_message release(DHCP_RELEASE);
	_PrepareMessage(release, BOUND);

	_SendMessage(socket, release, fServer);
	close(socket);
}


status_t
DHCPClient::Start()
{
	if (fNegotiateThread != -1)
		return EINPROGRESS;

	fNegotiateThread = spawn_thread(_NegotiatorThread, "DHCP negotiator",
		B_NORMAL_PRIORITY, this);
	return resume_thread(fNegotiateThread);
}


status_t
DHCPClient::_NegotiatorThread(void* data)
{
	openlog_thread("DHCP", 0, LOG_DAEMON);

	DHCPClient* client = (DHCPClient*)data;
	client->LockLooper();
	client->fStatus = client->_Negotiate();
	syslog(LOG_DEBUG, "%s: DHCP status = %s\n", client->Device(), strerror(client->fStatus));
	client->fNegotiateThread = -1;
	client->UnlockLooper();

	closelog_thread();
	return B_OK;
}


status_t
DHCPClient::_Negotiate()
{
	dhcp_state state = _CurrentState();
	if (state == BOUND)
		return B_OK;

	fStartTime = system_time();
	fTransactionID++;

	char hostName[MAXHOSTNAMELEN];
	if (gethostname(hostName, MAXHOSTNAMELEN) == 0)
		fHostName.SetTo(hostName, MAXHOSTNAMELEN);
	else
		fHostName.Truncate(0);

	int socket = ::socket(AF_INET, SOCK_DGRAM, 0);
	if (socket < 0)
		return errno;

	// Enable reusing the port. This is needed in case there is more
	// than 1 interface that needs to be configured. Note that the only reason
	// this works is because there is code below to bind to a specific
	// interface.
	int option = 1;
	setsockopt(socket, SOL_SOCKET, SO_REUSEPORT, &option, sizeof(option));

	BNetworkAddress local;
	local.SetToWildcard(AF_INET, DHCP_CLIENT_PORT);

	option = 1;
	setsockopt(socket, SOL_SOCKET, SO_BROADCAST, &option, sizeof(option));

	if (bind(socket, local, local.Length()) < 0) {
		close(socket);
		return errno;
	}

	// The replies are usually sent to the address the server offers. The stack
	// accepts them only while the interface has an unconfigured IPv4 address,
	// which is gone when the last address was deleted. An interface that
	// was removed must not come back, though.
	BNetworkInterface interface(Device());
	if (interface.Exists() && interface.FindFirstAddress(AF_INET) < 0) {
		status_t status = interface.AddAddress(BNetworkInterfaceAddress());
		if (status != B_OK) {
			syslog(LOG_ERR, "%s: Could not add an empty address: %s\n",
				Device(), strerror(status));
		}
	}

	status_t status = B_OK;
	while (state != BOUND && fNegotiateThread != -1) {
		status = _StateTransition(socket, state);
		if (status != B_OK && (state == SELECTING || state == REBOOTING))
			break;
	}

	close(socket);

	fStatus = status;
	if (status != B_OK) {
		// If we were asked to quit, don't inform the looper that we failed.
		if (fNegotiateThread != -1)
			Looper()->PostMessage(kMsgAutoConfigureFailed, Looper(), this);
		return status;
	}

	// If we were asked to quit, the interface is being configured anew.
	if (fNegotiateThread == -1)
		return status;

	dhcp_lease_times(fRequestTime, fLeaseTime, fRenewalTime, fRebindingTime);
	_RestartLease(fRenewalTime);

	// Do not wait for the replies: the server may be waiting for our looper
	// to quit, and our looper waits for this thread.

	// configure interface
	status = Target().SendMessage(&fConfiguration, this);

	// configure resolver
	fResolverConfiguration.SetString("device", Device());
	fResolverConfiguration.SetString(kResolverFieldSource,
		kResolverSourceDHCPv4);
	fResolverConfiguration.SetBool(kResolverFieldActive, true);
	if (status == B_OK)
		status = Target().SendMessage(&fResolverConfiguration, this);
	return status;
}


status_t
DHCPClient::_GotMessage(dhcp_state& state, dhcp_message* message,
	size_t receivedSize)
{
	message_type type = message->Type(receivedSize);
	switch (state) {
		case SELECTING:
			if (type == DHCP_OFFER) {
				if (!is_valid_unicast_ipv4_address(
						reinterpret_cast<const uint8*>(&message->your_address)))
					return B_BAD_VALUE;

				state = REQUESTING;
				fAssignedAddress = message->your_address;
				syslog(LOG_INFO, "  your_address: %s\n",
					_AddressToString(fAssignedAddress).String());

				fConfiguration.MakeEmpty();
				fConfiguration.AddString("device", Device());
				fConfiguration.AddBool("auto_configured", true);

				BMessage address;
				address.AddString("family", "inet");
				address.AddString("address", _AddressToString(fAssignedAddress));
				fResolverConfiguration.MakeEmpty();
				_ParseOptions(*message, address, fResolverConfiguration,
					receivedSize);

				fConfiguration.AddMessage("address", &address);
				return B_OK;
			}

			return B_BAD_VALUE;

		case REBOOTING:
		case REBINDING:
		case RENEWING:
		case REQUESTING:
			if (type == DHCP_ACK) {
				if (!is_valid_unicast_ipv4_address(
						reinterpret_cast<const uint8*>(&message->your_address)))
					return B_BAD_VALUE;

				fAssignedAddress = message->your_address;

				if (state == REBOOTING || state == REQUESTING) {
					// Rebuild fConfiguration from the authoritative DHCP_ACK
					// (essential in REBOOTING, which bypasses SELECTING, and
					// restores gateway/subnet routes after link down/up).
					fConfiguration.MakeEmpty();
					fConfiguration.AddString("device", Device());
					fConfiguration.AddBool("auto_configured", true);

					BMessage address;
					address.AddString("family", "inet");
					address.AddString("address",
						_AddressToString(fAssignedAddress));
					fResolverConfiguration.MakeEmpty();
					_ParseOptions(*message, address, fResolverConfiguration,
						receivedSize);
					fConfiguration.AddMessage("address", &address);
				} else {
					// On RENEWING/REBINDING, merge options from the renewal
					// ACK into the existing configuration so servers that omit
					// unchanged options (mask, gateway, DNS) do not wipe them.
					BMessage renewalAddress;
					BMessage renewalResolver;
					_ParseOptions(*message, renewalAddress, renewalResolver,
						receivedSize);

					BMessage existingAddress;
					if (fConfiguration.FindMessage("address",
							&existingAddress) != B_OK) {
						fConfiguration.MakeEmpty();
						fConfiguration.AddString("device", Device());
						fConfiguration.AddBool("auto_configured", true);
						existingAddress.AddString("family", "inet");
					}
					existingAddress.SetString("address",
						_AddressToString(fAssignedAddress));
					const char* value;
					if (renewalAddress.FindString("mask", &value) == B_OK)
						existingAddress.SetString("mask", value);
					if (renewalAddress.FindString("gateway", &value) == B_OK)
						existingAddress.SetString("gateway", value);
					if (renewalAddress.FindString("broadcast", &value) == B_OK)
						existingAddress.SetString("broadcast", value);
					fConfiguration.RemoveName("address");
					fConfiguration.AddMessage("address", &existingAddress);

					int32 nameserverCount;
					if (renewalResolver.FindInt32("nameserver_count",
							&nameserverCount) == B_OK && nameserverCount > 0) {
						fResolverConfiguration.RemoveName("nameserver");
						fResolverConfiguration.RemoveName("nameserver_count");
						const char* nameserver;
						for (int32 i = 0; renewalResolver.FindString(
								"nameserver", i, &nameserver) == B_OK; i++) {
							fResolverConfiguration.AddString("nameserver",
								nameserver);
						}
						fResolverConfiguration.AddInt32("nameserver_count",
							nameserverCount);
					}
					const char* domain;
					if (renewalResolver.FindString("domain", &domain) == B_OK)
						fResolverConfiguration.SetString("domain", domain);
				}

				// our address request has been acknowledged
				state = BOUND;

				return B_OK;
			}

			if (type == DHCP_NACK) {
				// server reject our request on previous assigned address
				// back to square one...
				fAssignedAddress = 0;
				state = INIT;
				return B_OK;
			}

		default:
			return B_BAD_VALUE;
	}
}


status_t
DHCPClient::_StateTransition(int socket, dhcp_state& state)
{
	if (state == INIT || state == INIT_REBOOT) {
		// The local interface may not have an address or routes yet, bind the
		// socket to the device directly.
		BNetworkDevice device(Device());
		int index = device.Index();

		setsockopt(socket, SOL_SOCKET, SO_BINDTODEVICE, &index, sizeof(int));
	}

	BNetworkAddress broadcast;
	broadcast.SetToBroadcast(AF_INET, DHCP_SERVER_PORT);

	socket_timeout timeout(socket);

	dhcp_message discover(DHCP_DISCOVER);
	_PrepareMessage(discover, state);

	dhcp_message request(DHCP_REQUEST);
	_PrepareMessage(request, state);

	bool skipRequest = false;
	dhcp_state originalState = state;
	fRequestTime = system_time();
	while (true) {
		if (!skipRequest) {
			_SendMessage(socket, originalState == INIT ? discover : request,
				originalState == RENEWING ? fServer : broadcast);

			if (originalState == INIT)
				state = SELECTING;
			else if (originalState == INIT_REBOOT)
				state = REBOOTING;
		}

		char buffer[2048] = {};
		struct sockaddr_in from;
		socklen_t fromLength = sizeof(from);

		UnlockLooper();
		ssize_t bytesReceived = recvfrom(socket, buffer, sizeof(buffer),
			0, (struct sockaddr*)&from, &fromLength);
		LockLooper();

		if (bytesReceived < 0 && errno == B_TIMED_OUT) {
			// depending on the state, we'll just try again
			if (!_TimeoutShift(socket, state, timeout))
				return B_TIMED_OUT;
			skipRequest = false;
			continue;
		} else if (bytesReceived < 0)
			return errno;

		skipRequest = true;
		if (static_cast<size_t>(bytesReceived) < offsetof(dhcp_message, options))
			continue;

		dhcp_message* message = (dhcp_message*)buffer;
		if (message->opcode != BOOT_REPLY
			|| message->hardware_type != ARP_HARDWARE_TYPE_ETHER
			|| message->hardware_address_length != discover.hardware_address_length)
			continue;
		if (message->transaction_id != htonl(fTransactionID)
			|| !message->HasOptions()
			|| memcmp(message->mac_address, discover.mac_address,
				discover.hardware_address_length)) {
			// this message is not for us
			syslog(LOG_DEBUG, "%s: Ignoring %s not for us from %s\n",
			Device(), dhcp_message::TypeToString(message->Type(bytesReceived)),
				_AddressToString(from.sin_addr.s_addr).String());
			continue;
		}

		syslog(LOG_DEBUG, "%s: Received %s from %s\n",
			Device(), dhcp_message::TypeToString(message->Type(bytesReceived)),
			_AddressToString(from.sin_addr.s_addr).String());

		if (_GotMessage(state, message, (size_t)bytesReceived) == B_OK)
			break;
	}

	return B_OK;
}


void
DHCPClient::_RestartLease(bigtime_t leaseTime)
{
	if (leaseTime == 0)
		return;

	BMessage lease(kMsgLeaseTime);
	fRunner = new BMessageRunner(this, &lease, leaseTime - system_time(), 1);
}


void
DHCPClient::_ParseOptions(dhcp_message& message, BMessage& address,
	BMessage& resolverConfiguration, size_t receivedSize)
{
	dhcp_option_cookie cookie;
	message_option option;
	const uint8* data;
	size_t size;

	// These still hold the times of the previous lease. _Negotiate() sets the
	// ones that the server leaves out.
	fLeaseTime = 0;
	fRenewalTime = 0;
	fRebindingTime = 0;

	while (message.NextOption(cookie, option, data, size, receivedSize)) {
		// iterate through all options
		switch (option) {
			case OPTION_ROUTER_ADDRESS:
				if (size < 4 || size % 4 != 0
					|| !is_valid_unicast_ipv4_address(data))
					break;
				syslog(LOG_DEBUG, "  gateway: %s\n",
					_AddressToString(data).String());
				address.AddString("gateway", _AddressToString(data));
				break;
			case OPTION_SUBNET_MASK:
				if (size != 4 || !is_valid_ipv4_netmask(data))
					break;
				syslog(LOG_DEBUG, "  subnet: %s\n",
					_AddressToString(data).String());
				address.AddString("mask", _AddressToString(data));
				break;
			case OPTION_BROADCAST_ADDRESS:
				if (size != 4)
					break;
				syslog(LOG_DEBUG, "  broadcast: %s\n",
					_AddressToString(data).String());
				address.AddString("broadcast", _AddressToString(data));
				break;
			case OPTION_DOMAIN_NAME_SERVER:
			{
				if (size == 0 || size % 4 != 0)
					break;
				int32 nameserverCount = 0;
				for (uint32 i = 0; i < size / 4; i++) {
					if (!is_valid_unicast_ipv4_address(&data[i * 4])) {
						syslog(LOG_INFO, "  invalid nameserver[%d] ignored\n", i);
						continue;
					}
					syslog(LOG_DEBUG, "  nameserver[%d]: %s\n", i,
						_AddressToString(&data[i * 4]).String());
					resolverConfiguration.AddString("nameserver",
						_AddressToString(&data[i * 4]).String());
					nameserverCount++;
				}
				if (nameserverCount > 0) {
					resolverConfiguration.AddInt32("nameserver_count",
						nameserverCount);
				}
				break;
			}
			case OPTION_SERVER_ADDRESS:
			{
				if (size != 4)
					break;
				syslog(LOG_DEBUG, "  server: %s\n",
					_AddressToString(data).String());
				in_addr_t serverAddress;
				memcpy(&serverAddress, data, sizeof(serverAddress));
				status_t status = fServer.SetAddress(serverAddress);
				if (status != B_OK) {
					syslog(LOG_ERR, "   BNetworkAddress::SetAddress failed with %s!\n",
						strerror(status));
					fServer.Unset();
				}
				break;
			}

			case OPTION_ADDRESS_LEASE_TIME:
			{
				if (size != 4)
					break;
				uint32 lease;
				memcpy(&lease, data, sizeof(lease));
				lease = ntohl(lease);
				if (lease == 0)
					lease = 60;
				syslog(LOG_DEBUG, "  lease time: %lu seconds\n", lease);
				fLeaseTime = (bigtime_t)lease * 1000000LL;
				break;
			}
			case OPTION_RENEWAL_TIME:
			{
				if (size != 4)
					break;
				uint32 renewal;
				memcpy(&renewal, data, sizeof(renewal));
				renewal = ntohl(renewal);
				syslog(LOG_DEBUG, "  renewal time: %lu seconds\n", renewal);
				fRenewalTime = (bigtime_t)renewal * 1000000LL;
				break;
			}
			case OPTION_REBINDING_TIME:
			{
				if (size != 4)
					break;
				uint32 rebinding;
				memcpy(&rebinding, data, sizeof(rebinding));
				rebinding = ntohl(rebinding);
				syslog(LOG_DEBUG, "  rebinding time: %lu seconds\n", rebinding);
				fRebindingTime = (bigtime_t)rebinding * 1000000LL;
				break;
			}

			case OPTION_HOST_NAME:
				syslog(LOG_DEBUG, "  host name: \"%.*s\"\n", (int)size,
					(const char*)data);
				break;

			case OPTION_DOMAIN_NAME:
			{
				char domain[256];
				strlcpy(domain, (const char*)data,
					min_c(size + 1, sizeof(domain)));

				syslog(LOG_DEBUG, "  domain name: \"%s\"\n", domain);

				resolverConfiguration.AddString("domain", domain);
				break;
			}

			case OPTION_MESSAGE_TYPE:
				break;

			case OPTION_ERROR_MESSAGE:
				syslog(LOG_INFO, "  error message: \"%.*s\"\n", (int)size,
					(const char*)data);
				break;

			default:
				syslog(LOG_DEBUG, "  UNKNOWN OPTION %" B_PRIu32 " (0x%" B_PRIx32 ")\n",
					(uint32)option, (uint32)option);
				break;
		}
	}
}


void
DHCPClient::_PrepareMessage(dhcp_message& message, dhcp_state state)
{
	message.opcode = BOOT_REQUEST;
	message.hardware_type = ARP_HARDWARE_TYPE_ETHER;
	message.hardware_address_length = 6;
	message.transaction_id = htonl(fTransactionID);
	message.seconds_since_start = htons(min_c((system_time() - fStartTime)
		/ 1000000LL, 65535));
	memcpy(message.mac_address, fMAC, 6);

	message_type type = message.Type();

	uint8 *next = message.PrepareMessage(type);

	switch (type) {
		case DHCP_DISCOVER:
			next = message.PutOption(next, OPTION_REQUEST_PARAMETERS,
				kRequestParameters, sizeof(kRequestParameters));

			if (fHostName.Length() > 0 && fHostName.Length() <= 255) {
				next = message.PutOption(next, OPTION_HOST_NAME,
					reinterpret_cast<const uint8*>(fHostName.String()),
					fHostName.Length());
			}
			break;

		case DHCP_REQUEST:
			next = message.PutOption(next, OPTION_REQUEST_PARAMETERS,
				kRequestParameters, sizeof(kRequestParameters));

			if (fHostName.Length() > 0 && fHostName.Length() <= 255) {
				next = message.PutOption(next, OPTION_HOST_NAME,
					reinterpret_cast<const uint8*>(fHostName.String()),
					fHostName.Length());
			}

			if (state == REQUESTING) {
				const sockaddr_in& server = (sockaddr_in&)fServer.SockAddr();
				next = message.PutOption(next, OPTION_SERVER_ADDRESS,
					(uint32)server.sin_addr.s_addr);
			}

			if (state == INIT || state == INIT_REBOOT
				|| state == REQUESTING) {
				next = message.PutOption(next, OPTION_REQUEST_IP_ADDRESS,
					(uint32)fAssignedAddress);
			} else
				message.client_address = fAssignedAddress;
			break;

		case DHCP_RELEASE: {
			const sockaddr_in& server = (sockaddr_in&)fServer.SockAddr();
			next = message.PutOption(next, OPTION_SERVER_ADDRESS,
				(uint32)server.sin_addr.s_addr);

			message.client_address = fAssignedAddress;
			break;
		}

		default:
			break;
	}

	message.FinishOptions(next);
}


bool
DHCPClient::_TimeoutShift(int socket, dhcp_state& state,
	socket_timeout& timeout)
{
	DhcpPolicyState policyState = kDhcpStateInit;
	switch (state) {
		case INIT:			policyState = kDhcpStateInit; break;
		case SELECTING:		policyState = kDhcpStateSelecting; break;
		case INIT_REBOOT:	policyState = kDhcpStateInitReboot; break;
		case REBOOTING:		policyState = kDhcpStateRebooting; break;
		case REQUESTING:	policyState = kDhcpStateRequesting; break;
		case BOUND:			policyState = kDhcpStateBound; break;
		case RENEWING:		policyState = kDhcpStateRenewing; break;
		case REBINDING:		policyState = kDhcpStateRebinding; break;
	}

	bigtime_t stateMaxTime = dhcp_state_max_time(policyState, fRequestTime,
		fRebindingTime, fLeaseTime);

	if (system_time() > stateMaxTime) {
		if (dhcp_rebooting_timed_out_next_state(policyState) == kDhcpStateInit) {
			fAssignedAddress = 0;
			state = INIT;
		} else {
			state = REBINDING;
		}
		return false;
	}

	return timeout.Shift(socket, stateMaxTime,
		state == RENEWING || state == REBINDING, Device());
}


/*static*/ BString
DHCPClient::_AddressToString(const uint8* data)
{
	BString target = inet_ntoa(*(in_addr*)data);
	return target;
}


/*static*/ BString
DHCPClient::_AddressToString(in_addr_t address)
{
	BString target = inet_ntoa(*(in_addr*)&address);
	return target;
}


status_t
DHCPClient::_SendMessage(int socket, dhcp_message& message,
	const BNetworkAddress& address) const
{
	message_type type = message.Type();
	BString text;
	text << dhcp_message::TypeToString(type);

	const uint8* requestAddress = message.FindOption(OPTION_REQUEST_IP_ADDRESS);
	if (type == DHCP_REQUEST && requestAddress != NULL)
		text << " for " << _AddressToString(requestAddress).String();

	syslog(LOG_DEBUG, "%s: Send %s to %s\n", Device(), text.String(),
		address.ToString().String());

	ssize_t bytesSent = sendto(socket, &message, message.Size(),
		address.IsBroadcast() ? MSG_BCAST : 0, address, address.Length());
	if (bytesSent < 0)
		return errno;

	return B_OK;
}


dhcp_state
DHCPClient::_CurrentState() const
{
	bigtime_t now = system_time();

	if (now > fLeaseTime || fStatus != B_OK)
		return fAssignedAddress == 0 ? INIT : INIT_REBOOT;
	if (now >= fRebindingTime)
		return REBINDING;
	if (now >= fRenewalTime)
		return RENEWING;
	return BOUND;
}


void
DHCPClient::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgLeaseTime:
			Start();
			break;

		case B_REPLY:
			// the server's replies to the configuration messages
			break;

		default:
			BHandler::MessageReceived(message);
			break;
	}
}
