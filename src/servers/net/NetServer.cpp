/*
 * Copyright 2006-2019, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 * 		Vegard Wærp, vegarwa@online.no
 *		Alexander von Gluck, kallisti5@unixzen.com
 */


#include "NetServer.h"
#include "IPv6Dad.h"

#include <algorithm>
#include <vector>

#include <errno.h>
#include <map>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <strings.h>
#include <syslog.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/sockio.h>

#include <Alert.h>
#include <Deskbar.h>
#include <Directory.h>
#include <Entry.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <NetworkSettings.h>
#include <Path.h>
#include <PathMonitor.h>
#include <Roster.h>
#include <Server.h>
#include <TextView.h>
#include <FindDirectory.h>

#include <AutoDeleter.h>
#include <WPASupplicant.h>

#include "AutoconfigLooper.h"
#include "Services.h"

extern "C" {
#	include <freebsd_network/compat/sys/cdefs.h>
#	include <freebsd_network/compat/sys/ioccom.h>
#	include <net80211/ieee80211_ioctl.h>
}


using namespace BNetworkKit;


typedef std::map<std::string, AutoconfigLooper*> LooperMap;


static std::string
join_key(const char* device, const char* name)
{
	std::string key(device != NULL ? device : "");
	key += '\n';
	key += name != NULL ? name : "";
	return key;
}


struct ResolverSourceState {
	std::vector<std::string> servers;
	std::string domain;
};


struct InterfaceResolverState {
	InterfaceResolverState()
		:
		order(0)
	{
	}

	std::map<std::string, ResolverSourceState> sources;
	uint32 order;
};


typedef std::map<std::string, InterfaceResolverState> ResolverStateMap;


class NetServer : public BServer {
public:
								NetServer(status_t& status);
	virtual						~NetServer();

	virtual	void				ReadyToRun();
	virtual	void				MessageReceived(BMessage* message);

private:
			bool				_IsValidFamily(uint32 family);
			bool				_IsValidInterface(BNetworkInterface& interface);
			void				_RemoveInvalidInterfaces();
			status_t			_RemoveInterface(const char* name);
			status_t			_DisableInterface(const char* name);
			bool				_TestForInterface(const char* name);
			status_t			_ConfigureInterface(BMessage& interface,
									bool fromSettings = false);
			status_t			_ConfigureResolver(
									BMessage& resolverConfiguration);
			status_t			_WriteResolverConfiguration();
			void				_RememberResolverInterface(const char* device);
			void				_ClearResolverInterface(const char* device);
			bool				_QuitLooperForDevice(const char* device);
			AutoconfigLooper*	_LooperForDevice(const char* device);
			bool				_IsFromLooperForDevice(const BMessage& message,
									const char* device);
			status_t			_ConfigureDevice(const char* path);
			status_t			_ConfigureSavedInterface(BMessage& interface);
			bool				_ConfigureDevices(const char* path,
									BStringList& devicesAlreadyConfigured,
									BMessage* suggestedInterface = NULL);
			void				_ConfigureInterfacesFromSettings(
									BStringList& devicesSet,
									BMessage* _missingDevice = NULL);
			void				_ConfigureIPv6LinkLocal(const char* name);

			void				_BringUpInterfaces();
			void				_StartServices();
			status_t			_HandleDeviceMonitor(BMessage* message);
			status_t			_RestoreStaticRoutes(const char* name);

			status_t			_AutoJoinNetwork(const BMessage& message);
			void				_GetAutoJoinNetworks(const char* device,
									std::vector<BMessage>& networks) const;
			status_t			_JoinNetwork(const BMessage& message,
									const BNetworkAddress* address = NULL,
									const char* name = NULL);
			void				_RememberNetwork(const BMessage& message);
			void				_ApplyWifiScanHint(const char* device);
			void				_SaveWifiScanHint(const char* device);
			void				_NotifyAutoJoinNotStarted(const char* device,
									uint32 sequence);
			void				_InterfaceConfigured(
									const BMessage& configuration);
			status_t			_LeaveNetwork(const BMessage& message);

			status_t			_ConvertNetworkToSettings(BMessage& message);
			status_t			_ConvertNetworkFromSettings(BMessage& message);

private:
			BNetworkSettings	fSettings;
			LooperMap			fDeviceMap;
			BMessenger			fServices;
			ResolverStateMap	fResolverState;
			uint32				fNextResolverOrder;
			std::map<std::string, BMessage> fPendingJoins;
			std::set<std::string> fCanceledJoins;
			std::map<std::string, uint32> fHintedDevices;
			BString				fLentInterface;
				// missing at boot, another device got its settings
};


// #pragma mark - private functions


static status_t
set_80211(const char* name, int32 type, void* data,
	int32 length = 0, int32 value = 0)
{
	FileDescriptorCloser socket(::socket(AF_INET, SOCK_DGRAM, 0));
	if (!socket.IsSet())
		return errno;

	struct ieee80211req ireq;
	strlcpy(ireq.i_name, name, IF_NAMESIZE);
	ireq.i_type = type;
	ireq.i_val = value;
	ireq.i_len = length;
	ireq.i_data = data;

	if (ioctl(socket.Get(), SIOCS80211, &ireq, sizeof(struct ieee80211req))
		< 0)
		return errno;

	return B_OK;
}


static status_t
get_80211(const char* name, int32 type, void* data, int32 length)
{
	FileDescriptorCloser socket(::socket(AF_INET, SOCK_DGRAM, 0));
	if (!socket.IsSet())
		return errno;

	struct ieee80211req ireq;
	memset(&ireq, 0, sizeof(ireq));
	strlcpy(ireq.i_name, name, IF_NAMESIZE);
	ireq.i_type = type;
	ireq.i_len = length;
	ireq.i_data = data;

	if (ioctl(socket.Get(), SIOCG80211, &ireq, sizeof(struct ieee80211req))
		< 0)
		return errno;

	return B_OK;
}


bool
wifi_scan_pending(const char* name)
{
	FileDescriptorCloser socket(::socket(AF_INET, SOCK_DGRAM, 0));
	if (!socket.IsSet())
		return false;

	struct ieee80211req ireq;
	memset(&ireq, 0, sizeof(ireq));
	strlcpy(ireq.i_name, name, IF_NAMESIZE);
	ireq.i_type = IEEE80211_IOC_HAIKU_SCAN_HINT;
	if (ioctl(socket.Get(), SIOCG80211, &ireq, sizeof(struct ieee80211req))
		< 0) {
		return false;
	}
	return ireq.i_val != 0;
}


static bool
wifi_hint_path(BPath& path)
{
	return find_directory(B_SYSTEM_CACHE_DIRECTORY, &path, true) == B_OK
		&& path.Append("net_server_wifi_hint") == B_OK;
}


static bool
valid_wifi_hint_token(const char* text, size_t maxLength)
{
	if (text == NULL || text[0] == '\0')
		return false;
	size_t length = 0;
	for (; text[length] != '\0'; length++) {
		unsigned char c = (unsigned char)text[length];
		if (c < 0x20 || c == 0x7f || c == '\t')
			return false;
		if (length >= maxLength)
			return false;
	}
	return length > 0;
}


static bool
parse_wifi_hint_line(char* line, const char*& outDevice, uint16& outFreq,
	const char*& outSsid)
{
	size_t len = strlen(line);
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		line[--len] = '\0';

	char* tab1 = strchr(line, '\t');
	if (tab1 == NULL)
		return false;
	*tab1++ = '\0';
	char* tab2 = strchr(tab1, '\t');
	if (tab2 == NULL)
		return false;
	*tab2++ = '\0';

	char* end = NULL;
	long freq = strtol(tab1, &end, 10);
	if (end == tab1 || *end != '\0' || freq < 2300 || freq > 6000)
		return false;
	if (!valid_wifi_hint_token(line, IF_NAMESIZE - 1)
		|| !valid_wifi_hint_token(tab2, IEEE80211_NWID_LEN))
		return false;

	outDevice = line;
	outFreq = (uint16)freq;
	outSsid = tab2;
	return true;
}


static bool
load_wifi_hint(const char* device, uint16& outFreq, BString& outSsid)
{
	if (!valid_wifi_hint_token(device, IF_NAMESIZE - 1))
		return false;

	BPath path;
	if (!wifi_hint_path(path))
		return false;

	int fd = open(path.Path(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return false;
	FILE* file = fdopen(fd, "r");
	if (file == NULL) {
		close(fd);
		return false;
	}

	bool found = false;
	char line[256];
	int32 count = 0;
	while (count < 64 && fgets(line, sizeof(line), file) != NULL) {
		count++;
		const char* parsedDevice = NULL;
		const char* parsedSsid = NULL;
		uint16 parsedFreq = 0;
		if (!parse_wifi_hint_line(line, parsedDevice, parsedFreq, parsedSsid)
			|| strcmp(parsedDevice, device) != 0)
			continue;

		outFreq = parsedFreq;
		outSsid = parsedSsid;
		found = true;
		break;
	}
	fclose(file);
	return found;
}


static void
save_wifi_hint(const char* device, uint16 freq, const char* ssid)
{
	if (!valid_wifi_hint_token(device, IF_NAMESIZE - 1)
		|| freq < 2300 || freq > 6000
		|| !valid_wifi_hint_token(ssid, IEEE80211_NWID_LEN)) {
		return;
	}

	BPath path;
	if (!wifi_hint_path(path))
		return;

	typedef std::map<std::string, std::pair<uint16, std::string> > HintMap;
	HintMap hints;
	int inFd = open(path.Path(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (inFd >= 0) {
		FILE* file = fdopen(inFd, "r");
		if (file == NULL) {
			close(inFd);
		} else {
			char line[256];
			while (hints.size() < 64
				&& fgets(line, sizeof(line), file) != NULL) {
				const char* parsedDevice = NULL;
				const char* parsedSsid = NULL;
				uint16 parsedFreq = 0;
				if (!parse_wifi_hint_line(line, parsedDevice, parsedFreq,
						parsedSsid))
					continue;
				hints[parsedDevice] = std::make_pair(parsedFreq,
					std::string(parsedSsid));
			}
			fclose(file);
		}
	}

	HintMap::const_iterator existing = hints.find(device);
	if (existing != hints.end() && existing->second.first == freq
		&& existing->second.second == ssid) {
		return;
	}

	hints[device] = std::make_pair(freq, std::string(ssid));

	char temporary[B_PATH_NAME_LENGTH + 16];
	snprintf(temporary, sizeof(temporary), "%s.new", path.Path());
	unlink(temporary);
	int outFd = open(temporary,
		O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (outFd < 0)
		return;
	FILE* out = fdopen(outFd, "w");
	if (out == NULL) {
		close(outFd);
		unlink(temporary);
		return;
	}

	for (HintMap::const_iterator it = hints.begin(); it != hints.end(); ++it) {
		fprintf(out, "%s\t%u\t%s\n", it->first.c_str(),
			(unsigned)it->second.first, it->second.second.c_str());
	}

	bool ok = fflush(out) == 0 && fsync(fileno(out)) == 0;
	if (fclose(out) != 0)
		ok = false;
	if (!ok || rename(temporary, path.Path()) != 0)
		unlink(temporary);
}


static bool
is_link_local_address(const BNetworkAddress& address)
{
	if (address.IsLinkLocal())
		return true;
	if (address.Family() != AF_INET)
		return false;
	const sockaddr_in& sin = (const sockaddr_in&)address.SockAddr();
	return sin.sin_family == AF_INET
		&& (ntohl(sin.sin_addr.s_addr) & 0xffff0000) == 0xa9fe0000;
}


//	#pragma mark -


NetServer::NetServer(status_t& error)
	:
	BServer(kNetServerSignature, false, &error)
{
	fNextResolverOrder = 1;
}


NetServer::~NetServer()
{
	BPrivate::BPathMonitor::StopWatching("/dev/net", this);
	BNetworkRoster::Default().StopWatching(this);
}


void
NetServer::ReadyToRun()
{
	fSettings.StartMonitoring(this);
	_BringUpInterfaces();
	_StartServices();

	BPrivate::BPathMonitor::StartWatching("/dev/net",
		B_WATCH_FILES_ONLY | B_WATCH_RECURSIVELY, this);
	BNetworkRoster::Default().StartWatching(this,
		B_WATCH_NETWORK_INTERFACE_CHANGES);
}


void
NetServer::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case B_PATH_MONITOR:
		{
			fSettings.Update(message);
			_HandleDeviceMonitor(message);
			break;
		}

		case BNetworkSettings::kMsgInterfaceSettingsUpdated:
		{
			BStringList devicesSet;
			_ConfigureInterfacesFromSettings(devicesSet);
			break;
		}

		case BNetworkSettings::kMsgServiceSettingsUpdated:
		{
			BMessage update = fSettings.Services();
			update.what = kMsgUpdateServices;

			fServices.SendMessage(&update);
			break;
		}

		case kMsgConfigureInterface:
		{
			status_t status = _ConfigureInterface(*message);
			if (status == B_OK && message->GetBool("auto_configured", false))
				_InterfaceConfigured(*message);

			BMessage reply(B_REPLY);
			reply.AddInt32("status", status);
			message->SendReply(&reply);
			break;
		}

		case kMsgDisableInterface:
		{
			const char* device = NULL;
			status_t status = message->FindString("device", &device);
			if (status == B_OK)
				status = _DisableInterface(device);

			if (message->IsSourceWaiting()) {
				BMessage reply(B_REPLY);
				reply.AddInt32("status", status);
				message->SendReply(&reply);
			}
			break;
		}

		case kMsgConfigureResolver:
		{
			// The auto-configuration client does not wait for the reply.
			// Ignore its message if the interface has been configured anew
			// since.
			status_t status = B_INTERRUPTED;
			if (_IsFromLooperForDevice(*message,
					message->GetString("device", "")))
				status = _ConfigureResolver(*message);

			BMessage reply(B_REPLY);
			reply.AddInt32("status", status);
			message->SendReply(&reply);
			break;
		}

		case kMsgUpdateResolver:
		{
			// The DNS settings changed resolv.conf to the automatic mode
			BMessage reply(B_REPLY);
			reply.AddInt32("status", _WriteResolverConfiguration());
			message->SendReply(&reply);
			break;
		}

		case kMsgJoinNetwork:
		{
			const char* device = message->GetString("device", NULL);
			status_t status = _JoinNetwork(*message);
			if (status == B_OK) {
				if (device != NULL && device[0] != '\0')
					fHintedDevices.erase(device);

				// remembered once DHCP configured the interface
				fPendingJoins[message->GetString("device", "")] = *message;

				AutoconfigLooper* looper
					= _LooperForDevice(message->GetString("device", ""));
				if (looper != NULL)
					looper->PostMessage(kMsgUserJoiningNetwork);
			}

			BMessage reply(B_REPLY);
			reply.AddInt32("status", status);
			message->SendReply(&reply);
			break;
		}

		case kMsgLeaveNetwork:
		{
			status_t status = _LeaveNetwork(*message);

			BMessage reply(B_REPLY);
			reply.AddInt32("status", status);
			message->SendReply(&reply);
			break;
		}

		case kMsgAutoJoinNetwork:
		{
			const char* device = message->GetString("device", NULL);
			status_t status = _AutoJoinNetwork(*message);
			bool hinted = device != NULL
				&& fHintedDevices.find(device) != fHintedDevices.end();
			uint32 sequence = 0;
			if (device != NULL && _IsFromLooperForDevice(*message, device))
				message->FindUInt32("sequence", &sequence);

			if (status == B_ENTRY_NOT_FOUND || (hinted && status == B_NO_INIT)) {
				// No known network appeared in this scan (e.g. initial boot
				// scan before all channels were probed), or a hinted short
				// scan only saw a network whose join failed synchronously.
				// Clear the in-flight join lockout so the full-scan fallback
				// can act on the next scan result.
				_NotifyAutoJoinNotStarted(device, sequence);
			}
			if (hinted) {
				if (status == B_ENTRY_NOT_FOUND || status == B_NO_INIT) {
					if (!wifi_scan_pending(device)) {
						fHintedDevices.erase(device);
						BNetworkDevice(device).Scan(false, true);
					}
				} else {
					fHintedDevices[device] = sequence;
				}
			}
			break;
		}

		case kMsgWPAJoinNetworkReply:
		{
			status_t status;
			if (message->FindInt32("status", &status) != B_OK)
				break;

			const char* device = message->GetString("device", NULL);
			const char* name = message->GetString("name", NULL);
			bool automatic = message->GetBool("automatic", false);
			if (device == NULL || name == NULL || name[0] == '\0')
				break;

			// B_CANCELED means the user dismissed the password dialog.
			// B_NOT_ALLOWED is used for an automatic join that has no usable
			// credentials; retrying it would only produce the same failure.
			if (status == B_CANCELED
				|| (automatic && status == B_NOT_ALLOWED)) {
				fCanceledJoins.insert(join_key(device, name));
				syslog(LOG_INFO, "net_server: auto join of \"%s\" on %s "
					"disabled until a user join\n", name, device);
			} else if (!automatic && status == B_OK) {
				fCanceledJoins.erase(join_key(device, name));
				syslog(LOG_INFO, "net_server: auto join of \"%s\" on %s "
					"re-enabled after user join\n", name, device);
			}
			std::map<std::string, uint32>::iterator hinted
				= fHintedDevices.find(device);
			if (status == B_OK) {
				if (hinted != fHintedDevices.end())
					fHintedDevices.erase(hinted);
			} else if (automatic && hinted != fHintedDevices.end()) {
				uint32 sequence = hinted->second;
				fHintedDevices.erase(hinted);
				_NotifyAutoJoinNotStarted(device, sequence);
				if (!wifi_scan_pending(device))
					BNetworkDevice(device).Scan(false, true);
			}
			break;
		}

		case kMsgCountPersistentNetworks:
		{
			BMessage reply(B_REPLY);
			reply.AddInt32("count", fSettings.CountNetworks());
			message->SendReply(&reply);
			break;
		}

		case kMsgGetPersistentNetwork:
		{
			uint32 index = 0;
			status_t result = message->FindInt32("index", (int32*)&index);

			BMessage reply(B_REPLY);
			if (result == B_OK) {
				BMessage network;
				result = fSettings.GetNextNetwork(index, network);
				if (result == B_OK)
					result = reply.AddMessage("network", &network);
			}

			reply.AddInt32("status", result);
			message->SendReply(&reply);
			break;
		}

		case kMsgAddPersistentNetwork:
		{
			BMessage network = *message;
			status_t result = fSettings.AddNetwork(network);

			BMessage reply(B_REPLY);
			reply.AddInt32("status", result);
			message->SendReply(&reply);
			break;
		}

		case kMsgRemovePersistentNetwork:
		{
			const char* networkName = NULL;
			status_t result = message->FindString("name", &networkName);
			if (result == B_OK)
				result = fSettings.RemoveNetwork(networkName);

			BMessage reply(B_REPLY);
			reply.AddInt32("status", result);
			message->SendReply(&reply);
			break;
		}

		case kMsgIsServiceRunning:
		{
			// Forward the message to the handler that can answer it
			BHandler* handler = fServices.Target(NULL);
			if (handler != NULL)
				handler->MessageReceived(message);
			break;
		}

		case B_NETWORK_MONITOR:
		{
			int32 opcode;
			if (message->FindInt32("opcode", &opcode) != B_OK
				|| opcode != B_NETWORK_INTERFACE_CHANGED)
				break;

			const char* name = NULL;
			if (message->FindString("interface", &name) != B_OK
				|| name == NULL)
				break;

			int32 oldFlags = 0;
			int32 newFlags = 0;
			message->FindInt32("old flags", &oldFlags);
			message->FindInt32("new flags", &newFlags);
			if ((oldFlags & IFF_UP) == 0 && (newFlags & IFF_UP) != 0)
				_RestoreStaticRoutes(name);
			break;
		}

		default:
			BApplication::MessageReceived(message);
			return;
	}
}


/*!	Checks if provided address family is valid.
	Families include AF_INET, AF_INET6, AF_APPLETALK, etc
*/
bool
NetServer::_IsValidFamily(uint32 family)
{
	// Mostly verifies add-on is present
	int socket = ::socket(family, SOCK_DGRAM, 0);
	if (socket < 0)
		return false;

	close(socket);
	return true;
}


/*!	Checks if an interface is valid, that is, if it has an address in any
	family, and, in case of ethernet, a hardware MAC address.
*/
bool
NetServer::_IsValidInterface(BNetworkInterface& interface)
{
	// check if it has an address

	if (interface.CountAddresses() == 0)
		return false;

	// check if it has a hardware address, too, in case of ethernet

	BNetworkAddress link;
	if (interface.GetHardwareAddress(link) != B_OK)
		return false;

	if (link.LinkLevelType() == IFT_ETHER && link.LinkLevelAddressLength() != 6)
		return false;

	return true;
}


void
NetServer::_RemoveInvalidInterfaces()
{
	BNetworkRoster& roster = BNetworkRoster::Default();
	BNetworkInterface interface;
	uint32 cookie = 0;

	while (roster.GetNextInterface(&cookie, interface) == B_OK) {
		if (!_IsValidInterface(interface)) {
			// remove invalid interface
			_RemoveInterface(interface.Name());
		}
	}
}


bool
NetServer::_TestForInterface(const char* name)
{

	BNetworkRoster& roster = BNetworkRoster::Default();
	int32 nameLength = strlen(name);
	BNetworkInterface interface;
	uint32 cookie = 0;

	while (roster.GetNextInterface(&cookie, interface) == B_OK) {
		if (!strncmp(interface.Name(), name, nameLength))
			return true;
	}

	return false;
}


status_t
NetServer::_RemoveInterface(const char* name)
{
	BNetworkRoster& roster = BNetworkRoster::Default();
	status_t status = roster.RemoveInterface(name);
	if (status != B_OK) {
		fprintf(stderr, "%s: Could not delete interface %s: %s\n",
			Name(), name, strerror(status));
		return status;
	}

	_QuitLooperForDevice(name);
	_ClearResolverInterface(name);
	return B_OK;
}


status_t
NetServer::_DisableInterface(const char* name)
{
	if (name == NULL || name[0] == '\0')
		return B_BAD_VALUE;

	// Quit the autoconfig looper first so no scan notification starts an
	// auto-join while leaving or bringing the interface down.
	_QuitLooperForDevice(name);
	fPendingJoins.erase(name);
	fHintedDevices.erase(name);

	BNetworkDevice device(name);
	if (device.IsWireless()) {
		BMessage leave(kMsgLeaveNetwork);
		if (leave.AddString("device", name) == B_OK
			&& leave.AddInt32("reason", IEEE80211_REASON_UNSPECIFIED) == B_OK)
			_LeaveNetwork(leave);
	}

	BNetworkInterface interface(name);
	int32 flags = interface.Flags();

	// Set interface down
	flags &= ~(IFF_UP | IFF_AUTO_CONFIGURED | IFF_CONFIGURING);

	status_t status = interface.SetFlags(flags);
	if (status != B_OK) {
		fprintf(stderr, "%s: Setting flags failed: %s\n", Name(),
			strerror(status));
		return status;
	}

	fprintf(stderr, "%s: set %s interface down...\n", Name(), name);
	_ClearResolverInterface(name);
	return B_OK;
}


status_t
NetServer::_ConfigureInterface(BMessage& message, bool fromSettings)
{
	const char* name;
	if (message.FindString("device", &name) != B_OK)
		return B_BAD_VALUE;

	_RememberResolverInterface(name);

	InterfaceAutoconfigInput policyInput;
	policyInput.sawIPv4 = false;
	policyInput.sawIPv6 = false;
	policyInput.explicitAutoIPv4 = false;
	policyInput.explicitAutoIPv6 = false;
	policyInput.isWireless = false;
	policyInput.isEthernetOrWireless = false;
	policyInput.isLoopback = false;
	policyInput.fromSettings = fromSettings;

	int32 flags;
	if (message.FindInt32("flags", &flags) != B_OK)
		flags = IFF_UP;

	// The flags of the addresses set from this message
	uint32 addressFlags = 0;

	bool autoConfigured = false;
	if (message.FindBool("auto_configured", &autoConfigured) == B_OK
			&& autoConfigured) {
		// The auto-configuration client does not wait for the reply. Ignore
		// its message if the interface has been configured anew since.
		if (!_IsFromLooperForDevice(message, name))
			return B_INTERRUPTED;

		flags |= IFF_AUTO_CONFIGURED;
		addressFlags |= IFAF_AUTO_CONFIGURED;
	} else {
		_QuitLooperForDevice(name);
	}

	int32 mtu;
	if (message.FindInt32("mtu", &mtu) != B_OK)
		mtu = -1;

	int32 metric;
	if (message.FindInt32("metric", &metric) != B_OK)
		metric = -1;

	BNetworkInterface interface(name);
	if (!interface.Exists()) {
		// the interface does not exist yet, we have to add it first
		BNetworkRoster& roster = BNetworkRoster::Default();

		status_t status = roster.AddInterface(interface);
		if (status != B_OK) {
			fprintf(stderr, "%s: Could not add interface: %s\n",
				interface.Name(), strerror(status));
			return status;
		}
	}

	// Set up IPv6 Link Local address (based on MAC, if not loopback)

	// TODO: our IPv6 stack is still fairly fragile. We need more v6 work
	// (including IPv6 address scope flags before we start attaching link
	// local addresses by default.
	//_ConfigureIPv6LinkLocal(name);

	BMessage addressMessage;
	for (int32 index = 0; message.FindMessage("address", index,
			&addressMessage) == B_OK; index++) {
		BNetworkInterfaceAddressSettings addressSettings(addressMessage);

		if (addressSettings.Family() == AF_INET)
			policyInput.sawIPv4 = true;
		else if (addressSettings.Family() == AF_INET6)
			policyInput.sawIPv6 = true;
		if (addressSettings.IsAutoConfigure()) {
			if (addressSettings.Family() == AF_INET6)
				policyInput.explicitAutoIPv6 = true;
			else
				policyInput.explicitAutoIPv4 = true;
		}

		// set address/mask/broadcast/peer

		bool hasAddressFields = !addressSettings.Address().IsEmpty()
			|| !addressSettings.Mask().IsEmpty()
			|| !addressSettings.Broadcast().IsEmpty()
			|| !addressSettings.Peer().IsEmpty();
		bool shouldClearExisting = !addressSettings.IsAutoConfigure()
			&& addressSettings.Family() != AF_UNSPEC
			&& interface.FindFirstAddress(addressSettings.Family()) >= 0;
		if (hasAddressFields || shouldClearExisting) {
			BNetworkInterfaceAddress interfaceAddress;
			interfaceAddress.SetAddress(addressSettings.Address());
			interfaceAddress.SetMask(addressSettings.Mask());
			if (!addressSettings.Broadcast().IsEmpty())
				interfaceAddress.SetBroadcast(addressSettings.Broadcast());
			else if (!addressSettings.Peer().IsEmpty())
				interfaceAddress.SetDestination(addressSettings.Peer());
			interfaceAddress.SetFlags(addressFlags);

			status_t status = interface.SetAddress(interfaceAddress);
			if (status != B_OK) {
				fprintf(stderr, "%s: Setting address failed: %s\n", Name(),
					strerror(status));
				return status;
			}
		}

		// set gateway

		if (!addressSettings.Gateway().IsEmpty()) {
			// add gateway route, if we're asked for it
			interface.RemoveDefaultRoute(addressSettings.Family());
				// Try to remove a previous default route, doesn't matter
				// if it fails.

			status_t status = interface.AddDefaultRoute(
				addressSettings.Gateway());
			if (status != B_OK) {
				fprintf(stderr, "%s: Could not add route for %s: %s\n",
					Name(), name, strerror(errno));
			}
		}

		// set flags

		if (flags != 0) {
			int32 newFlags = interface.Flags() | flags;
			if (!autoConfigured) {
				// The auto-configuration looper has been stopped. When it runs,
				// it clears IFF_CONFIGURING itself once it no longer configures
				// any address family.
				newFlags &= ~(IFF_AUTO_CONFIGURED | IFF_CONFIGURING);
			}

			status_t status = interface.SetFlags(newFlags);
			if (status != B_OK) {
				fprintf(stderr, "%s: Setting flags failed: %s\n", Name(),
					strerror(status));
			}
		}

		// set options

		if (mtu != -1) {
			status_t status = interface.SetMTU(mtu);
			if (status != B_OK) {
				fprintf(stderr, "%s: Setting MTU failed: %s\n", Name(),
					strerror(status));
			}
		}

		if (metric != -1) {
			status_t status = interface.SetMetric(metric);
			if (status != B_OK) {
				fprintf(stderr, "%s: Setting metric failed: %s\n", Name(),
					strerror(status));
			}
		}
	}

	BNetworkDevice networkDevice(name);
	if (!autoConfigured && !message.HasMessage("network")
		&& (interface.Flags() & IFF_UP) != 0
		&& networkDevice.IsWireless() && !networkDevice.HasLink()) {
		_ApplyWifiScanHint(name);
	}

	policyInput.isWireless = networkDevice.IsWireless();
	policyInput.isLoopback = (interface.Flags() & IFF_LOOPBACK) != 0;
	policyInput.isEthernetOrWireless = policyInput.isWireless
		|| (!policyInput.isLoopback
			&& (interface.Flags() & IFF_POINTOPOINT) == 0
			&& strncmp(name, "/dev/net/", 9) == 0);

	InterfaceAutoconfigDecision policy
		= resolve_interface_autoconfig(policyInput);

	// When automatic IPv6 configuration runs, SLAACClient creates the
	// link-local address itself after duplicate-address detection. Static
	// interfaces and interfaces without IPv6 configuration retain the legacy
	// immediate link-local address.
	if (!policy.autoIPv6)
		_ConfigureIPv6LinkLocal(name);

	if (policy.needsLooper) {
		// start auto configuration
		if (_LooperForDevice(name) == NULL) {
			AutoconfigLooper* looper = new AutoconfigLooper(this, name,
				policy.autoIPv4, policy.autoIPv6);
			looper->Run();
			fDeviceMap[name] = looper;
		}
	}

	return B_OK;
}


static bool
r5_copy_nameserver(const char* nameserver, const char* device, char* out,
	size_t outSize)
{
	if (nameserver == NULL || nameserver[0] == '\0' || outSize == 0)
		return false;

	// A link-local RDNSS without a zone id is not usable. The resolver has
	// no interface for a bare fe80:: address, so attach %<device> when we
	// know the device and drop the address when we do not.
	if (strncasecmp(nameserver, "fe80:", 5) == 0
		&& strchr(nameserver, '%') == NULL) {
		if (device == NULL || device[0] == '\0')
			return false;
		int length = snprintf(out, outSize, "%s%%%s", nameserver, device);
		return length >= 0 && (size_t)length < outSize;
	}

	return strlcpy(out, nameserver, outSize) < outSize;
}


static bool
valid_resolver_source(const char* source)
{
	return source != NULL
		&& (strcmp(source, kResolverSourceDHCPv4) == 0
			|| strcmp(source, kResolverSourceSLAAC) == 0
			|| strcmp(source, kResolverSourceDHCPv6) == 0);
}


static bool
valid_resolver_domain(const char* domain)
{
	if (domain == NULL)
		return false;
	size_t length = strlen(domain);
	if (length == 0 || length > 253)
		return false;
	for (size_t i = 0; i < length; i++) {
		unsigned char c = (unsigned char)domain[i];
		if (c <= ' ' || c == 0x7f)
			return false;
	}
	return true;
}


static bool
valid_nameserver_text(const char* server)
{
	if (server == NULL)
		return false;
	size_t length = strlen(server);
	if (length == 0 || length > 127)
		return false;

	std::string address(server);
	size_t zone = address.find('%');
	if (zone != std::string::npos) {
		std::string zoneName = address.substr(zone + 1);
		address.resize(zone);
		if (zoneName.empty() || zoneName.length() > 63
			|| zoneName.find('%') != std::string::npos)
			return false;
		for (size_t i = 0; i < zoneName.length(); i++) {
			unsigned char c = (unsigned char)zoneName[i];
			if (c <= ' ' || c == 0x7f)
				return false;
		}
	}
	if (address.empty() || address.length() >= INET6_ADDRSTRLEN)
		return false;

	char text[INET6_ADDRSTRLEN];
	strlcpy(text, address.c_str(), sizeof(text));
	in_addr ipv4;
	in6_addr ipv6;
	return inet_pton(AF_INET, text, &ipv4) == 1
		|| inet_pton(AF_INET6, text, &ipv6) == 1;
}


static bool
resolver_file_manually_owned(const char* path)
{
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return false;
	bool staticOnly = false;
	bool generated = false;
	bool records = false;
	char line[192];
	while (fgets(line, sizeof(line), file) != NULL) {
		char* text = line;
		while (*text == ' ' || *text == '\t')
			text++;
		if (strncmp(text, "# Static DNS Only", 17) == 0)
			staticOnly = true;
		else if (strncmp(text, "# Added automatically", 21) == 0
			|| strncmp(text, "# Dynamic DNS entries", 21) == 0
			|| strncmp(text, "# interface", 11) == 0
			|| strncmp(text, "# End of automatic", 18) == 0)
			generated = true;
		else if (strncmp(text, "nameserver", 10) == 0
			|| strncmp(text, "domain", 6) == 0)
			records = true;
	}
	fclose(file);

	// "# Static DNS Only" is the explicit manual mode. Before that convention
	// existed, a hand-written resolver file did not necessarily have a marker;
	// do not silently take ownership of such a file. Files written by the old
	// block merger or by the Settings dynamic placeholder are generated files
	// and may be replaced.
	return staticOnly || (records && !generated);
}


typedef std::pair<std::string, const InterfaceResolverState*>
	ResolverWriteEntry;


static bool
resolver_write_entry_less(const ResolverWriteEntry& left,
	const ResolverWriteEntry& right)
{
	if (left.second->order != right.second->order)
		return left.second->order < right.second->order;
	return left.first < right.first;
}


status_t
NetServer::_WriteResolverConfiguration()
{
	BPath path;
	if (find_directory(B_SYSTEM_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append("network/resolv.conf") != B_OK)
		return B_ERROR;

	// Automatic state never replaces a manually owned resolver file.
	if (resolver_file_manually_owned(path.Path()))
		return B_OK;

	char temporary[B_PATH_NAME_LENGTH + 8];
	snprintf(temporary, sizeof(temporary), "%s.new", path.Path());
	FILE* file = fopen(temporary, "w");
	if (file == NULL)
		return errno;

	fprintf(file, "# Added automatically by net_server\n");
	fprintf(file, "# Per-interface resolver state; do not edit while dynamic\n");

	std::vector<ResolverWriteEntry> entries;
	for (ResolverStateMap::const_iterator it = fResolverState.begin();
			it != fResolverState.end(); ++it) {
		if (!it->second.sources.empty())
			entries.push_back(ResolverWriteEntry(it->first, &it->second));
	}
	std::sort(entries.begin(), entries.end(), resolver_write_entry_less);

	// The ordering policy is deliberately in one place. Interface activation
	// order is the compatibility policy for now; explicit metrics can replace
	// this comparator later without changing the per-interface state model.
	static const char* const sourceOrder[] = {
		kResolverSourceDHCPv4,
		kResolverSourceDHCPv6,
		kResolverSourceSLAAC
	};
	std::set<std::string> writtenServers;
	std::string domain;
	int32 written = 0;
	for (size_t i = 0; i < entries.size(); i++) {
		const InterfaceResolverState& interfaceState = *entries[i].second;
		for (size_t sourceIndex = 0;
				sourceIndex < sizeof(sourceOrder) / sizeof(sourceOrder[0]);
				sourceIndex++) {
			std::map<std::string, ResolverSourceState>::const_iterator found
				= interfaceState.sources.find(sourceOrder[sourceIndex]);
			if (found == interfaceState.sources.end())
				continue;
			const ResolverSourceState& state = found->second;
			bool opened = false;
			for (size_t serverIndex = 0; serverIndex < state.servers.size()
					&& written < 8; serverIndex++) {
				const std::string& server = state.servers[serverIndex];
				if (!writtenServers.insert(server).second)
					continue;
				if (!opened) {
					fprintf(file, "# interface %s source %s\n",
						entries[i].first.c_str(), found->first.c_str());
					opened = true;
				}
				fprintf(file, "nameserver %s\n", server.c_str());
				written++;
			}
			if (domain.empty() && !state.domain.empty())
				domain = state.domain;
		}
	}

	if (!domain.empty())
		fprintf(file, "domain %s\n", domain.c_str());
	fprintf(file, "# End of automatic resolver configuration\n");

	status_t writeError = B_OK;
	if (fflush(file) != 0)
		writeError = errno;
	if (writeError == B_OK && fsync(fileno(file)) != 0)
		writeError = errno;
	if (fclose(file) != 0 && writeError == B_OK)
		writeError = errno;
	if (writeError == B_OK && rename(temporary, path.Path()) != 0)
		writeError = errno;
	if (writeError != B_OK) {
		unlink(temporary);
		fprintf(stderr, "Could not write resolv.conf: %s\n",
			strerror(writeError));
		return writeError;
	}
	return B_OK;
}


void
NetServer::_RememberResolverInterface(const char* device)
{
	if (device == NULL || device[0] == '\0')
		return;
	if (fResolverState.find(device) != fResolverState.end())
		return;
	InterfaceResolverState state;
	state.order = fNextResolverOrder++;
	fResolverState.insert(std::make_pair(device, state));
}


void
NetServer::_ClearResolverInterface(const char* device)
{
	if (device == NULL)
		return;
	ResolverStateMap::iterator found = fResolverState.find(device);
	if (found == fResolverState.end())
		return;
	fResolverState.erase(found);
	status_t status = _WriteResolverConfiguration();
	if (status != B_OK) {
		syslog(LOG_ERR, "net_server: resolver cleanup for %s failed: %s\n",
			device, strerror(status));
	}
}


status_t
NetServer::_ConfigureResolver(BMessage& resolverConfiguration)
{
	const char* device = NULL;
	const char* source = NULL;
	if (resolverConfiguration.FindString("device", &device) != B_OK
		|| device == NULL || device[0] == '\0'
		|| resolverConfiguration.FindString(kResolverFieldSource, &source) != B_OK
		|| !valid_resolver_source(source))
		return B_BAD_VALUE;

	bool active = true;
	resolverConfiguration.FindBool(kResolverFieldActive, &active);

	std::vector<std::string> servers;
	std::set<std::string> seenServers;
	if (active) {
		const char* nameserver = NULL;
		for (int32 i = 0; resolverConfiguration.FindString("nameserver", i,
				&nameserver) == B_OK; i++) {
			char copied[160];
			if (!r5_copy_nameserver(nameserver, device, copied, sizeof(copied))
				|| !valid_nameserver_text(copied))
				continue;
			if (seenServers.insert(copied).second
				&& servers.size() < 8)
				servers.push_back(copied);
		}
	}

	std::string domain;
	const char* domainText = NULL;
	if (active && resolverConfiguration.FindString("domain", &domainText) == B_OK
		&& valid_resolver_domain(domainText))
		domain = domainText;

	ResolverStateMap::iterator interfaceIt = fResolverState.find(device);
	if (active && (!servers.empty() || !domain.empty())) {
		if (interfaceIt == fResolverState.end()) {
			_RememberResolverInterface(device);
			interfaceIt = fResolverState.find(device);
		}

		ResolverSourceState next;
		next.servers = servers;
		next.domain = domain;
		std::map<std::string, ResolverSourceState>::iterator sourceIt
			= interfaceIt->second.sources.find(source);
		if (sourceIt != interfaceIt->second.sources.end()
			&& sourceIt->second.servers == next.servers
			&& sourceIt->second.domain == next.domain) {
			// Router advertisements repeat often. Identical state must not
			// rewrite resolv.conf every time.
			return B_OK;
		}
		interfaceIt->second.sources[source] = next;
	} else {
		if (interfaceIt == fResolverState.end())
			return B_OK;
		std::map<std::string, ResolverSourceState>::iterator sourceIt
			= interfaceIt->second.sources.find(source);
		if (sourceIt == interfaceIt->second.sources.end())
			return B_OK;
		interfaceIt->second.sources.erase(sourceIt);
		// Keep the interface entry itself until the interface is disabled or
		// removed. Its activation order remains stable across DHCP renewal or
		// short DNS outages instead of depending on packet arrival order.
	}

	return _WriteResolverConfiguration();
}


bool
NetServer::_QuitLooperForDevice(const char* device)
{
	LooperMap::iterator iterator = fDeviceMap.find(device);
	if (iterator == fDeviceMap.end())
		return false;

	// there is a looper for this device - quit it
	if (iterator->second->Lock())
		iterator->second->Quit();

	fDeviceMap.erase(iterator);
	return true;
}


AutoconfigLooper*
NetServer::_LooperForDevice(const char* device)
{
	LooperMap::const_iterator iterator = fDeviceMap.find(device);
	if (iterator == fDeviceMap.end())
		return NULL;

	return iterator->second;
}


/*!	Returns whether \a message may configure \a device. The DHCPv4 client
	does not wait for the reply to its configuration, and names its looper as
	the reply target instead: such a message is only accepted from the
	auto-configuration looper currently in charge of \a device. Messages sent
	without a reply target (resolver updates and withdrawals) reply to
	net_server itself, and are always accepted.
*/
bool
NetServer::_IsFromLooperForDevice(const BMessage& message, const char* device)
{
	BLooper* looper = NULL;
	message.ReturnAddress().Target(&looper);
	return looper == this || (looper != NULL
		&& looper == _LooperForDevice(device));
}


status_t
NetServer::_ConfigureDevice(const char* device)
{
	// bring interface up, but don't configure it just yet
	BMessage interface;
	interface.AddString("device", device);
	BMessage address;
	address.AddString("family", "inet");
	address.AddBool("auto_config", true);
	interface.AddMessage("address", &address);

	if (_IsValidFamily(AF_INET6)) {
		BMessage address6;
		address6.AddString("family", "inet6");
		address6.AddBool("auto_config", true);
		interface.AddMessage("address", &address6);
	}

	return _ConfigureInterface(interface);
}


/*!	Configures an interface as it is saved in the settings. If it is disabled
	there, it is only added, and left down, so that it can still be seen and
	enabled.
*/
status_t
NetServer::_ConfigureSavedInterface(BMessage& interface)
{
	if (!interface.GetBool("disabled", false))
		return _ConfigureInterface(interface, true);

	const char* device;
	if (interface.FindString("device", &device) != B_OK)
		return B_BAD_VALUE;

	BNetworkInterface networkInterface(device);
	if (!networkInterface.Exists() && !strncmp(device, "/dev/net/", 9)) {
		status_t status
			= BNetworkRoster::Default().AddInterface(networkInterface);
		if (status != B_OK)
			return status;
	}

	return _DisableInterface(device);
}


/*! \brief Traverses the device tree starting from \a startPath, and configures
		everything that has not yet been configured via settings before.

	\param suggestedInterface Contains the configuration of an interface that
		does not have any hardware left. It is used to configure the first
		unconfigured device. This allows to move a Haiku configuration around
		without losing the network configuration.

	\return true, if a device has been configured with \a suggestedInterface.
*/
bool
NetServer::_ConfigureDevices(const char* startPath,
	BStringList& devicesAlreadyConfigured, BMessage* suggestedInterface)
{
	bool suggestionUsed = false;
	BDirectory directory(startPath);
	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		char name[B_FILE_NAME_LENGTH];
		struct stat stat;
		BPath path;
		if (entry.GetName(name) != B_OK
			|| entry.GetPath(&path) != B_OK
			|| entry.GetStat(&stat) != B_OK
			|| devicesAlreadyConfigured.HasString(path.Path()))
			continue;

		if (S_ISBLK(stat.st_mode) || S_ISCHR(stat.st_mode)) {
			if (suggestedInterface != NULL
				&& suggestedInterface->SetString("device", path.Path()) == B_OK
				&& _ConfigureInterface(*suggestedInterface, true) == B_OK) {
				suggestionUsed = true;
				suggestedInterface = NULL;
			} else
				_ConfigureDevice(path.Path());
		} else if (entry.IsDirectory()) {
			if (_ConfigureDevices(path.Path(), devicesAlreadyConfigured,
					suggestedInterface))
				suggestionUsed = true;
		}
	}

	return suggestionUsed;
}


void
NetServer::_ConfigureInterfacesFromSettings(BStringList& devicesSet,
	BMessage* _missingDevice)
{
	BMessage interface;
	uint32 cookie = 0;
	bool missing = false;
	while (fSettings.GetNextInterface(cookie, interface) == B_OK) {
		const char *device;
		if (interface.FindString("device", &device) != B_OK)
			continue;

		if (interface.GetBool("disabled", false)) {
			// Disabled by user request. It still counts as configured, as it
			// would be brought up with the defaults otherwise.
			_ConfigureSavedInterface(interface);
			devicesSet.Add(device);
			continue;
		}

		if (!strncmp(device, "/dev/net/", 9)) {
			// it's a kernel device, check if it's present
			BEntry entry(device);
			if (!entry.Exists()) {
				if (!missing && _missingDevice != NULL) {
					*_missingDevice = interface;
					missing = true;
				}
				continue;
			}
		}

		if (_ConfigureInterface(interface, true) == B_OK)
			devicesSet.Add(device);
	}
}


void
NetServer::_BringUpInterfaces()
{
	// we need a socket to talk to the networking stack
	if (!_IsValidFamily(AF_LINK)) {
		fprintf(stderr, "%s: The networking stack doesn't seem to be "
			"available.\n", Name());
		Quit();
		return;
	}

	_RemoveInvalidInterfaces();

	// First, we look into the settings, and try to bring everything up from
	// there

	BStringList devicesAlreadyConfigured;
	BMessage missingDevice;
	_ConfigureInterfacesFromSettings(devicesAlreadyConfigured, &missingDevice);

	// Check configuration

	if (!_TestForInterface("loop")) {
		// there is no loopback interface, create one
		BMessage interface;
		interface.AddString("device", "loop");
		BMessage v4address;
		v4address.AddString("family", "inet");
		v4address.AddString("address", "127.0.0.1");
		interface.AddMessage("address", &v4address);

		// Check for IPv6 support and add ::1
		if (_IsValidFamily(AF_INET6)) {
			BMessage v6address;
			v6address.AddString("family", "inet6");
			v6address.AddString("address", "::1");
			interface.AddMessage("address", &v6address);
		}
		_ConfigureInterface(interface);
	}

	// TODO: also check if the networking driver is correctly initialized!
	//	(and check for other devices to take over its configuration)

	// There is no driver configured - see if there is one and try to use it
	BString missingName = missingDevice.GetString("device", "");
	if (_ConfigureDevices("/dev/net", devicesAlreadyConfigured,
			missingDevice.HasString("device") ? &missingDevice : NULL)
		&& missingName != missingDevice.GetString("device", "")) {
		// another device than the missing one got its settings
		fLentInterface = missingName;
	}
}


/*!	Configure the link local address based on the network card's MAC address
	if this isn't a loopback device.
*/
void
NetServer::_ConfigureIPv6LinkLocal(const char* name)
{
	// Check for IPv6 support
	if (!_IsValidFamily(AF_INET6))
		return;

	BNetworkInterface interface(name);

	// Lets make sure this is *not* the loopback interface
	if ((interface.Flags() & IFF_LOOPBACK) != 0)
		return;

	BNetworkAddress link;
	status_t result = interface.GetHardwareAddress(link);

	if (result != B_OK || link.LinkLevelAddressLength() != 6)
		return;

	const uint8* mac = link.LinkLevelAddress();

	// Check for a few failure situations
	static const uint8 zeroMac[6] = {0, 0, 0, 0, 0, 0};
	static const uint8 fullMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
	if (memcmp(mac, zeroMac, 6) == 0
		|| memcmp(mac, fullMac, 6) == 0) {
		// Mac address is all 0 or all FF's
		syslog(LOG_DEBUG, "%s: MacAddress for interface '%s' is invalid.",
			__func__, name);
		return;
	}

	// Generate a Link Local Scope address
	// (IPv6 address based on Mac address)
	in6_addr addressRaw;
	memset(addressRaw.s6_addr, 0, sizeof(addressRaw.s6_addr));
	addressRaw.s6_addr[0] = 0xfe;
	addressRaw.s6_addr[1] = 0x80;
	addressRaw.s6_addr[8] = mac[0] ^ 0x02;
	addressRaw.s6_addr[9] = mac[1];
	addressRaw.s6_addr[10] = mac[2];
	addressRaw.s6_addr[11] = 0xff;
	addressRaw.s6_addr[12] = 0xfe;
	addressRaw.s6_addr[13] = mac[3];
	addressRaw.s6_addr[14] = mac[4];
	addressRaw.s6_addr[15] = mac[5];

	BNetworkAddress localLinkAddress(addressRaw, 0);
	BNetworkAddress localLinkMask(
		AF_INET6,
		"ffff:ffff:ffff:ffff::", // 64
		(uint16)0,
		B_UNCONFIGURED_ADDRESS_FAMILIES);
	BNetworkAddress localLinkBroadcast(
		AF_INET6,
		"fe80::ffff:ffff:ffff:ffff",
		(uint16)0,
		B_UNCONFIGURED_ADDRESS_FAMILIES);

	if (ipv6_has_address(name, addressRaw)) {
		// uhoh... already has a local link address

		/*	TODO: Check for any local link scope addresses assigned to card
			There isn't any flag at the moment though for address scope
		*/
		syslog(LOG_DEBUG, "%s: Local Link address already assigned to %s\n",
			__func__, name);
		return;
	}

	BNetworkInterfaceAddress interfaceAddress;
	interfaceAddress.SetAddress(localLinkAddress);
	interfaceAddress.SetMask(localLinkMask);
	interfaceAddress.SetBroadcast(localLinkMask);

	/*	TODO: Duplicate Address Detection.  (DAD)
		Need to blast an icmp packet over the IPv6 network from :: to ensure
		there aren't duplicate MAC addresses on the network. (definitely an
		edge case, but a possible issue)
	*/

	interface.AddAddress(interfaceAddress);
}


void
NetServer::_StartServices()
{
	BHandler* services = new (std::nothrow) Services(fSettings.Services());
	if (services != NULL) {
		AddHandler(services);
		fServices = BMessenger(services);
	}
}


status_t
NetServer::_RestoreStaticRoutes(const char* name)
{
	BMessage interface;
	if (fSettings.GetInterface(name, interface) != B_OK)
		return B_NAME_NOT_FOUND;

	bool disabled = false;
	if (interface.FindBool("disabled", &disabled) == B_OK && disabled)
		return B_OK;

	BNetworkInterface nic(name);
	if (!nic.Exists() || (nic.Flags() & IFF_UP) == 0)
		return B_OK;

	BMessage addressMessage;
	for (int32 index = 0; interface.FindMessage("address", index,
			&addressMessage) == B_OK; index++) {
		BNetworkInterfaceAddressSettings addressSettings(addressMessage);
		if (addressSettings.IsAutoConfigure()
			|| addressSettings.Gateway().IsEmpty())
			continue;

		BNetworkAddress current;
		if (nic.GetDefaultGateway(addressSettings.Family(), current) == B_OK
			&& current == addressSettings.Gateway())
			continue;

		nic.RemoveDefaultRoute(addressSettings.Family());
		status_t status = nic.AddDefaultRoute(addressSettings.Gateway());
		if (status != B_OK) {
			fprintf(stderr, "%s: Could not restore route for %s: %s\n",
				Name(), name, strerror(status));
		}
	}

	return B_OK;
}


status_t
NetServer::_HandleDeviceMonitor(BMessage* message)
{
	int32 opcode;
	const char* path;
	if (message->FindInt32("opcode", &opcode) != B_OK
		|| (opcode != B_ENTRY_CREATED && opcode != B_ENTRY_REMOVED)
		|| message->FindString("path", &path) != B_OK)
		return B_BAD_VALUE;

	if (strncmp(path, "/dev/net/", 9)) {
		// not a valid device entry, ignore
		return B_NAME_NOT_FOUND;
	}

	if (opcode == B_ENTRY_CREATED) {
		BMessage interface;
		if (fSettings.GetInterface(path, interface) == B_OK) {
			bool disabled = interface.GetBool("disabled", false);
			if (disabled || (interface.HasMessage("address")
					&& fLentInterface != path)) {
				status_t status = _ConfigureSavedInterface(interface);
				if (disabled || status == B_OK)
					return status;
			}
		}

		// There are no saved addresses, they could not be set, or they may be
		// in use by the device that got them at boot
		_ConfigureDevice(path);
	} else
		_RemoveInterface(path);

	return B_OK;
}


status_t
NetServer::_AutoJoinNetwork(const BMessage& message)
{
	const char* name = NULL;
	if (message.FindString("device", &name) != B_OK)
		return B_BAD_VALUE;

	BNetworkDevice device(name);

	// Choose among configured networks

	std::vector<BMessage> networks;
	_GetAutoJoinNetworks(name, networks);

	bool attemptedJoin = false;
	for (size_t i = 0; i < networks.size(); i++) {
		const BMessage& networkMessage = networks[i];
		status_t status = B_ERROR;
		wireless_network network;
		const char* networkName;
		BNetworkAddress link;

		const char* mac = NULL;
		if (networkMessage.FindString("mac", &mac) == B_OK) {
			link.SetTo(AF_LINK, mac);
			status = device.GetNetwork(link, network);
			if (status == B_OK
				&& networkMessage.FindString("name", &networkName) == B_OK
				&& strcmp(networkName, network.name) != 0) {
				// The access point belongs to another network now
				status = B_ENTRY_NOT_FOUND;
			}
		} else if (networkMessage.FindString("name", &networkName) == B_OK)
			status = device.GetNetwork(networkName, network);

		if (status == B_OK && networkMessage.HasBool("unsaved")
			&& (network.flags & B_NETWORK_IS_ENCRYPTED) != 0) {
			// There is no password for it. The authentication mode does not
			// tell, as a scan reports a WEP network without one.
			printf("auto join network \"%s\": skipped, not saved\n",
				network.name);
			continue;
		}

		if (status == B_OK
			&& network.authentication_mode > B_NETWORK_AUTHENTICATION_NONE
			&& !networkMessage.HasUInt32("authentication_mode")
			&& !networkMessage.HasString("password")) {
			// A name-only entry (see _RememberNetwork()) of a protected
			// network: the wpa_supplicant has no password for it, or it would
			// have stored the network with its authentication mode (which
			// BNetworkSettings keeps as "authentication_mode", converted from
			// the "authentication" string of the file), so it could only ask
			// the user for one. Its dialog keeps it from handling any event
			// while it is open, which stalls a join that is in progress, and
			// every auto-join retry would open another.
			printf("auto join network \"%s\": skipped, no password\n",
				network.name);
			continue;
		}

		if (status == B_OK) {
			if (fCanceledJoins.find(join_key(name, network.name))
					!= fCanceledJoins.end()) {
				printf("auto join network \"%s\" skipped after cancel\n",
					network.name);
				continue;
			}

			attemptedJoin = true;
			status = _JoinNetwork(message, mac != NULL ? &link : NULL,
				network.name);
			printf("auto join network \"%s\": %s\n", network.name,
				strerror(status));
			if (status == B_OK)
				return B_OK;
		}
	}

	return attemptedJoin ? B_NO_INIT : B_ENTRY_NOT_FOUND;
}


/*!	Collects the networks \a device may join automatically, in the order they
	should be tried: first those listed in the settings of the interface, then
	all saved networks.
*/
void
NetServer::_GetAutoJoinNetworks(const char* device,
	std::vector<BMessage>& networks) const
{
	BMessage interface;
	if (fSettings.GetInterface(device, interface) == B_OK) {
		BMessage listed;
		for (int32 index = 0; interface.FindMessage("network", index, &listed)
				== B_OK; index++) {
			// The interface only lists the name and the MAC address, the
			// authentication mode and password are in the saved network.
			BMessage network;
			if (fSettings.GetNetwork(listed.GetString("name", ""), network)
					!= B_OK) {
				network = listed;
				network.AddBool("unsaved", true);
			} else if (listed.HasString("mac")) {
				network.RemoveName("mac");
				network.AddString("mac", listed.GetString("mac", ""));
			}
			networks.push_back(network);
		}
	}

	uint32 cookie = 0;
	BMessage network;
	while (fSettings.GetNextNetwork(cookie, network) == B_OK)
		networks.push_back(network);
}


static bool
parse_authentication_mode(const char* string, uint32& authenticationMode)
{
	if (string == NULL || string[0] == '\0')
		return false;
	if (strcasecmp(string, "wpa2") == 0) {
		authenticationMode = B_NETWORK_AUTHENTICATION_WPA2;
		return true;
	}
	if (strcasecmp(string, "wpa") == 0) {
		authenticationMode = B_NETWORK_AUTHENTICATION_WPA;
		return true;
	}
	if (strcasecmp(string, "wep") == 0) {
		authenticationMode = B_NETWORK_AUTHENTICATION_WEP;
		return true;
	}
	if (strcasecmp(string, "eap") == 0) {
		authenticationMode = B_NETWORK_AUTHENTICATION_EAP;
		return true;
	}
	if (strcasecmp(string, "none") == 0 || strcasecmp(string, "open") == 0) {
		authenticationMode = B_NETWORK_AUTHENTICATION_NONE;
		return true;
	}
	return false;
}


static bool
apply_authentication_mode(uint32 authenticationMode, wireless_network& network)
{
	switch (authenticationMode) {
		case B_NETWORK_AUTHENTICATION_WPA2:
		case B_NETWORK_AUTHENTICATION_EAP:
			network.authentication_mode = authenticationMode;
			network.key_mode = B_KEY_MODE_IEEE802_1X;
			network.cipher = network.group_cipher = B_NETWORK_CIPHER_CCMP;
			return true;
		case B_NETWORK_AUTHENTICATION_WPA:
			network.authentication_mode = B_NETWORK_AUTHENTICATION_WPA;
			network.key_mode = B_KEY_MODE_IEEE802_1X;
			network.cipher = network.group_cipher = B_NETWORK_CIPHER_TKIP;
			return true;
		case B_NETWORK_AUTHENTICATION_WEP:
			network.authentication_mode = B_NETWORK_AUTHENTICATION_WEP;
			network.key_mode = B_KEY_MODE_NONE;
			network.cipher = network.group_cipher = B_NETWORK_CIPHER_WEP_40;
			return true;
		case B_NETWORK_AUTHENTICATION_NONE:
			network.authentication_mode = B_NETWORK_AUTHENTICATION_NONE;
			network.key_mode = B_KEY_MODE_NONE;
			network.cipher = network.group_cipher = 0;
			return true;
		default:
			return false;
	}
}


status_t
NetServer::_JoinNetwork(const BMessage& message, const BNetworkAddress* address,
	const char* name)
{
	const char* deviceName;
	if (message.FindString("device", &deviceName) != B_OK)
		return B_BAD_VALUE;

	BNetworkAddress deviceAddress;
	message.FindFlat("address", &deviceAddress);
	if (address == NULL)
		address = &deviceAddress;

	if (name == NULL)
		message.FindString("name", &name);
	if (name == NULL) {
		// No name specified, we need a network address
		if (address->Family() != AF_LINK)
			return B_BAD_VALUE;
	}

	// Search for a network configuration that may override the defaults

	bool found = false;
	uint32 cookie = 0;
	BMessage networkMessage;
	while (fSettings.GetNextNetwork(cookie, networkMessage) == B_OK) {
		const char* networkName;
		if (networkMessage.FindString("name", &networkName) == B_OK
			&& name != NULL && !strcmp(name, networkName)) {
			found = true;
			break;
		}

		const char* mac;
		if (networkMessage.FindString("mac", &mac) == B_OK
			&& address->Family() == AF_LINK) {
			BNetworkAddress link(AF_LINK, mac);
			if (link == *address) {
				found = true;
				break;
			}
		}
	}

	const char* password;
	if (message.FindString("password", &password) != B_OK && found)
		password = networkMessage.FindString("password");

	// Get network
	BNetworkDevice device(deviceName);
	wireless_network network;

	bool askForConfig = false;
	if ((address->Family() != AF_LINK
			|| device.GetNetwork(*address, network) != B_OK)
		&& device.GetNetwork(name, network) != B_OK) {
		// We did not find a network - just ignore that, and continue
		// with some defaults
		strlcpy(network.name, name != NULL ? name : "", sizeof(network.name));
		network.address = *address;
		network.authentication_mode = B_NETWORK_AUTHENTICATION_NONE;
		network.cipher = 0;
		network.group_cipher = 0;
		network.key_mode = 0;
		askForConfig = true;
	}

	BString string;
	uint32 authenticationMode = 0;
	if (message.FindString("authentication", &string) == B_OK
		&& !string.IsEmpty()) {
		if (parse_authentication_mode(string.String(), authenticationMode)
			&& apply_authentication_mode(authenticationMode, network)) {
			askForConfig = false;
		} else {
			fprintf(stderr, "%s: invalid authentication mode.\n",
				name != NULL ? name : "");
			askForConfig = true;
		}
	} else if (askForConfig && found) {
		// Only fall back to saved security settings when the live scan lookup
		// missed the AP, so stale settings never override live scan IEs.
		bool hasSavedMode = false;
		bool validSavedMode = false;
		if (networkMessage.FindUInt32("authentication_mode",
				&authenticationMode) == B_OK) {
			hasSavedMode = true;
			validSavedMode = apply_authentication_mode(authenticationMode,
				network);
		} else if (networkMessage.FindString("authentication", &string) == B_OK
			&& !string.IsEmpty()) {
			hasSavedMode = true;
			validSavedMode = parse_authentication_mode(string.String(),
					authenticationMode)
				&& apply_authentication_mode(authenticationMode, network);
		}

		if (hasSavedMode) {
			if (validSavedMode) {
				askForConfig = false;
			} else {
				fprintf(stderr, "%s: invalid authentication mode.\n",
					name != NULL ? name : "");
			}
		}
	}

	// We always try to join via the wpa_supplicant. Even if we could join
	// ourselves, we need to make sure that the wpa_supplicant knows about
	// our intention, as otherwise it would interfere with it.

	BMessenger wpaSupplicant(kWPASupplicantSignature);
	if (!wpaSupplicant.IsValid()) {
		// The wpa_supplicant isn't running yet, we may join ourselves.
		if (!askForConfig
			&& network.authentication_mode == B_NETWORK_AUTHENTICATION_NONE) {
			// We can join this network ourselves.
			status_t status = set_80211(deviceName, IEEE80211_IOC_SSID,
				network.name, strlen(network.name));
			if (status != B_OK) {
				fprintf(stderr, "%s: joining SSID failed: %s\n", name,
					strerror(status));
				return status;
			}
		}

		// We need the supplicant, try to launch it.
		status_t status = be_roster->Launch(kWPASupplicantSignature);
		if (status != B_OK && status != B_ALREADY_RUNNING)
			return status;

		wpaSupplicant.SetTo(kWPASupplicantSignature);
		if (!wpaSupplicant.IsValid())
			return B_ERROR;
	}

	// TODO: listen to notifications from the supplicant!

	BMessage join(kMsgWPAJoinNetwork);
	status_t status = join.AddString("device", deviceName);
	if (status == B_OK)
		status = join.AddString("name", network.name);
	if (status == B_OK)
		status = join.AddFlat("address", &network.address);
	if (status == B_OK && !askForConfig)
		status = join.AddUInt32("authentication", network.authentication_mode);
	if (status == B_OK && password != NULL)
		status = join.AddString("password", password);
	if (status == B_OK && message.what == kMsgAutoJoinNetwork)
		status = join.AddBool("automatic", true);
	if (status != B_OK)
		return status;

	status = wpaSupplicant.SendMessage(&join, this);
	if (status != B_OK)
		return status;

	return B_OK;
}


/*!	Adds a name-only persistent network entry for an interactively joined
	network that worked, so it is auto-joined later. The password is never
	stored here, the wpa_supplicant keeps it in the keystore.
*/
void
NetServer::_RememberNetwork(const BMessage& message)
{
	const char* name = message.GetString("name", NULL);

	BNetworkDevice device(message.GetString("device", ""));
	wireless_network network;
	BNetworkAddress address;
	bool found = false;
	if (name == NULL && message.FindFlat("address", &address) == B_OK
		&& device.GetNetwork(address, network) == B_OK) {
		name = network.name;
		found = true;
	}
	if (name == NULL || name[0] == '\0')
		return;

	// A protected network is stored by the wpa_supplicant itself, with its
	// authentication mode, when the user asks it to save the configuration;
	// it keeps the password in its keyring. A name-only entry would only make
	// auto-join ask for the password again on every start.
	if (!found && device.GetNetwork(name, network) == B_OK)
		found = true;
	if (found && network.authentication_mode > B_NETWORK_AUTHENTICATION_NONE)
		return;

	uint32 cookie = 0;
	BMessage existing;
	while (fSettings.GetNextNetwork(cookie, existing) == B_OK) {
		if (strcmp(existing.GetString("name", ""), name) == 0)
			return;
	}

	BMessage persistent;
	status_t status = persistent.AddString("name", name);
	if (status == B_OK)
		status = fSettings.AddNetwork(persistent);
	if (status != B_OK) {
		fprintf(stderr, "%s: could not remember network \"%s\": %s\n",
			Name(), name, strerror(status));
	}
}


void
NetServer::_ApplyWifiScanHint(const char* device)
{
	uint16 freq = 0;
	BString ssid;
	if (!load_wifi_hint(device, freq, ssid))
		return;

	// The networks listed for the interface come before all saved ones.
	BMessage interface;
	if (fSettings.GetInterface(device, interface) == B_OK
		&& interface.HasMessage("network")) {
		return;
	}

	// Only apply the early-stop hint when the hinted network is still the
	// highest-priority eligible saved network, so preference order is preserved.
	bool isTopPriority = false;
	uint32 cookie = 0;
	BMessage networkMessage;
	while (fSettings.GetNextNetwork(cookie, networkMessage) == B_OK) {
		if (networkMessage.HasString("mac"))
			break;
		const char* networkName = NULL;
		if (networkMessage.FindString("name", &networkName) != B_OK)
			continue;
		if (fCanceledJoins.find(join_key(device, networkName))
				!= fCanceledJoins.end()) {
			continue;
		}
		isTopPriority = (ssid == networkName);
		break;
	}
	if (!isTopPriority)
		return;

	struct ieee80211_haiku_scan_hint hint;
	memset(&hint, 0, sizeof(hint));
	hint.i_freq = freq;
	size_t ssidLength = ssid.Length();
	if (ssidLength > IEEE80211_NWID_LEN)
		ssidLength = IEEE80211_NWID_LEN;
	hint.i_ssid_len = (uint8_t)ssidLength;
	memcpy(hint.i_ssid, ssid.String(), ssidLength);

	if (set_80211(device, IEEE80211_IOC_HAIKU_SCAN_HINT, &hint,
			sizeof(hint)) == B_OK) {
		fHintedDevices[device] = 0;
		syslog(LOG_INFO, "net_server: applied Wi-Fi scan hint for %s "
			"(%u MHz, \"%s\")\n", device, (unsigned)freq, ssid.String());
	}
}


void
NetServer::_SaveWifiScanHint(const char* device)
{
	BNetworkDevice networkDevice(device);
	if (!networkDevice.IsWireless() || !networkDevice.HasLink())
		return;

	wireless_network network;
	uint32 cookie = 0;
	if (networkDevice.GetNextAssociatedNetwork(cookie, network) != B_OK)
		return;

	size_t length = strnlen(network.name, sizeof(network.name));
	if (length == 0)
		return;
	BString ssid(network.name, length);

	BMessage saved;
	if (fSettings.GetNetwork(ssid.String(), saved) != B_OK)
		return;
	if (network.authentication_mode > B_NETWORK_AUTHENTICATION_NONE
		&& !saved.HasUInt32("authentication_mode")
		&& !saved.HasString("password")) {
		return;
	}

	struct ieee80211_channel chan;
	memset(&chan, 0, sizeof(chan));
	if (get_80211(device, IEEE80211_IOC_CURCHAN, &chan, sizeof(chan)) != B_OK)
		return;

	save_wifi_hint(device, chan.ic_freq, ssid.String());
}


void
NetServer::_NotifyAutoJoinNotStarted(const char* device, uint32 sequence)
{
	if (device == NULL || sequence == 0)
		return;

	AutoconfigLooper* looper = _LooperForDevice(device);
	if (looper == NULL)
		return;

	BMessage notStarted(kMsgAutoJoinNotStarted);
	notStarted.AddUInt32("sequence", sequence);
	looper->PostMessage(&notStarted);
}


/*!	The device of \a configuration was configured automatically:
	whatever network it is on works.
*/
void
NetServer::_InterfaceConfigured(const BMessage& configuration)
{
	const char* device = configuration.GetString("device", "");
	if (device[0] != '\0')
		fHintedDevices.erase(device);

	std::map<std::string, BMessage>::iterator pending
		= fPendingJoins.find(device);
	if (pending != fPendingJoins.end()) {
		_RememberNetwork(pending->second);
		fPendingJoins.erase(pending);
	}

	// Tell the looper which address families are configured now
	bool hasRoutableAddress = false;
	BMessage configured(kMsgInterfaceConfigured);
	BMessage addressMessage;
	for (int32 index = 0; configuration.FindMessage("address", index,
			&addressMessage) == B_OK; index++) {
		BNetworkInterfaceAddressSettings addressSettings(addressMessage);
		configured.AddInt32("family", addressSettings.Family());
		if (!addressSettings.Address().IsEmpty()
			&& !is_link_local_address(addressSettings.Address())) {
			hasRoutableAddress = true;
		}
	}
	if (hasRoutableAddress)
		_SaveWifiScanHint(device);

	AutoconfigLooper* looper = _LooperForDevice(device);
	if (looper == NULL)
		return;
	looper->PostMessage(&configured);
}


status_t
NetServer::_LeaveNetwork(const BMessage& message)
{
	const char* deviceName;
	if (message.FindString("device", &deviceName) != B_OK)
		return B_BAD_VALUE;

	int32 reason;
	if (message.FindInt32("reason", &reason) != B_OK)
		reason = IEEE80211_REASON_AUTH_LEAVE;

	// We always try to send the leave request to the wpa_supplicant.

	BMessenger wpaSupplicant(kWPASupplicantSignature);
	if (wpaSupplicant.IsValid()) {
		BMessage leave(kMsgWPALeaveNetwork);
		status_t status = leave.AddString("device", deviceName);
		if (status == B_OK)
			status = leave.AddInt32("reason", reason);
		if (status != B_OK)
			return status;

		status = wpaSupplicant.SendMessage(&leave);
		if (status == B_OK)
			return B_OK;
	}

	// The wpa_supplicant doesn't seem to be running, check if this was an open
	// network we connected ourselves.
	BNetworkDevice device(deviceName);
	wireless_network network;

	uint32 cookie = 0;
	if (device.GetNextAssociatedNetwork(cookie, network) != B_OK
		|| network.authentication_mode != B_NETWORK_AUTHENTICATION_NONE) {
		// We didn't join ourselves, we can't do much.
		return B_ERROR;
	}

	// We joined ourselves, so we can just disassociate again.
	ieee80211req_mlme mlmeRequest;
	memset(&mlmeRequest, 0, sizeof(mlmeRequest));
	mlmeRequest.im_op = IEEE80211_MLME_DISASSOC;
	mlmeRequest.im_reason = reason;

	return set_80211(deviceName, IEEE80211_IOC_MLME, &mlmeRequest,
		sizeof(mlmeRequest));
}


//	#pragma mark -


int
main(int argc, char** argv)
{
	srand(system_time());

	status_t status;
	NetServer server(status);
	if (status != B_OK) {
		fprintf(stderr, "net_server: Failed to create application: %s\n",
			strerror(status));
		return 1;
	}

	server.Run();
	return 0;
}

