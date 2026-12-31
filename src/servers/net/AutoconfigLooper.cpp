/*
 * Copyright 2006-2012, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Alexander von Gluck, kallisti5@unixzen.com
 */


#include "AutoconfigLooper.h"

#include <errno.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/sockio.h>

#include <new>

#include <MessageRunner.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkNotifications.h>

#include "DHCPClient.h"
#include "DHCPv6Client.h"
#include "NetServer.h"
#include "SLAACClient.h"


extern bool wifi_scan_pending(const char* name);


static const uint32 kMsgReadyToRun = 'rdyr';
static const uint32 kMsgAutoJoinRescan = 'ajrs';


AutoconfigLooper::AutoconfigLooper(BMessenger target, const char* device,
	bool autoIPv4, bool autoIPv6)
	: BLooper(device),
	fTarget(target),
	fDevice(device),
	fCurrentClient(NULL),
	fSLAACClient(NULL),
	fDHCPv6Client(NULL),
	fRescanRunner(NULL),
	fLastMediaStatus(0),
	fIsWireless(false),
	fInterfaceDown(false),
	fAutoIPv4(autoIPv4),
	fAutoIPv6(autoIPv6)
{
	BMessage ready(kMsgReadyToRun);
	PostMessage(&ready);
}


AutoconfigLooper::~AutoconfigLooper()
{
	stop_watching_network(this);
	_CancelRescan();
	_RemoveClient();
	_RemoveSLAAC();
	_RemoveDHCPv6();
}


void
AutoconfigLooper::_RemoveClient()
{
	if (fCurrentClient == NULL)
		return;

	delete fCurrentClient;
	fCurrentClient = NULL;
}


void
AutoconfigLooper::_RemoveSLAAC()
{
	if (fSLAACClient == NULL)
		return;

	delete fSLAACClient;
	fSLAACClient = NULL;
}


void
AutoconfigLooper::_RemoveDHCPv6()
{
	if (fDHCPv6Client == NULL)
		return;

	delete fDHCPv6Client;
	fDHCPv6Client = NULL;
}


void
AutoconfigLooper::_ConfigureIPv6()
{
	if (fSLAACClient == NULL) {
		fSLAACClient = new SLAACClient(fTarget, fDevice.String());
		AddHandler(fSLAACClient);
	}
	fSLAACClient->Start();

	if (fDHCPv6Client == NULL) {
		fDHCPv6Client = new DHCPv6Client(fTarget, fDevice.String());
		AddHandler(fDHCPv6Client);
	}
	fDHCPv6Client->Start();
}


void
AutoconfigLooper::_ConfigureIPv4()
{
	// start with DHCP

	if (fCurrentClient == NULL) {
		fCurrentClient = new DHCPClient(fTarget, fDevice.String());
		AddHandler(fCurrentClient);
	}

	_SetConfiguring(AF_INET, true);

	if (fCurrentClient->Start() == B_OK)
		return;

	_ConfigureIPv4Failed();
}


void
AutoconfigLooper::_ConfigureIPv4Failed()
{
	_RemoveClient();

	puts("DHCP failed miserably!");

	// DHCP obviously didn't work out, take some default values for now
	// TODO: have a look at zeroconf
	// TODO: this could also be done add-on based

	if (!_IsConfiguring(AF_INET)) {
		// The interface got an IPv4 address in the mean time
		return;
	}

	BNetworkInterface interface(fDevice.String());
	if ((interface.Flags() & IFF_CONFIGURING) == 0) {
		// Someone else configured the interface in the mean time
		fConfiguringFamilies.erase(AF_INET);
		return;
	}

	BMessage message(kMsgConfigureInterface);
	message.AddString("device", fDevice.String());
	message.AddBool("auto_configured", true);

	BNetworkAddress link;
	uint8 last = 56;
	if (interface.GetHardwareAddress(link) == B_OK) {
		// choose IP address depending on the MAC address, if available
		uint8* mac = link.LinkLevelAddress();
		last = mac[0] ^ mac[1] ^ mac[2] ^ mac[3] ^ mac[4] ^ mac[5];
		if (last > 253)
			last = 253;
		else if (last == 0)
			last = 1;
	}

	// IANA defined the default autoconfig network (for when a DHCP request
	// fails for some reason) as being 169.254.0.0/255.255.0.0. We are only
	// generating the last octet but we could also use the 2 last octets if
	// wanted.
	char string[64];
	snprintf(string, sizeof(string), "169.254.0.%u", last);

	BMessage address;
	address.AddInt32("family", AF_INET);
	address.AddString("address", string);
	message.AddMessage("address", &address);

	fTarget.SendMessage(&message, this);
}


/*!	Notes whether the address \a family is being configured. The interface
	shows IFF_CONFIGURING as long as any family is.
*/
void
AutoconfigLooper::_SetConfiguring(int family, bool configuring)
{
	if (configuring)
		fConfiguringFamilies.insert(family);
	else if (fConfiguringFamilies.erase(family) == 0)
		return;

	BNetworkInterface interface(fDevice.String());
	int32 flags = interface.Flags();
	if (configuring) {
		// As before, the interface no longer counts as configured while
		// the new configuration runs
		flags = (flags & ~IFF_AUTO_CONFIGURED) | IFF_CONFIGURING;
	} else if (fConfiguringFamilies.empty())
		flags &= ~IFF_CONFIGURING;
	else
		return;

	interface.SetFlags(flags);
}


bool
AutoconfigLooper::_IsConfiguring(int family) const
{
	return fConfiguringFamilies.find(family) != fConfiguringFamilies.end();
}


void
AutoconfigLooper::_CancelRescan()
{
	delete fRescanRunner;
	fRescanRunner = NULL;
}


void
AutoconfigLooper::_ScheduleRescan()
{
	if (!fIsWireless || fInterfaceDown)
		return;

	_CancelRescan();

	int64_t delay = fAutoJoin.NextRescanDelay(system_time(),
		(fLastMediaStatus & IFM_ACTIVE) != 0);
	if (delay < 0)
		return;

	BMessage rescan(kMsgAutoJoinRescan);
	fRescanRunner = new(std::nothrow) BMessageRunner(this, &rescan, delay, 1);
	if (fRescanRunner != NULL && fRescanRunner->InitCheck() != B_OK)
		_CancelRescan();
}


void
AutoconfigLooper::_RescanIfDisconnected()
{
	if (!fIsWireless || fInterfaceDown
		|| (fLastMediaStatus & IFM_ACTIVE) != 0) {
		return;
	}

	BNetworkInterface interface(fDevice.String());
	if (interface.HasLink())
		return;

	// Kick a non-blocking scan so a VAP left in INIT (IEEE80211_ROAMING_MANUAL)
	// after a failed or deauthed join emits B_NETWORK_WLAN_SCANNED and retries.
	BNetworkDevice device(fDevice.String());
	device.Scan(false);
	_ScheduleRescan();
}


void
AutoconfigLooper::_RequestAutoJoin()
{
	uint32_t sequence = 0;
	if (!fAutoJoin.OnScan(system_time(),
			(fLastMediaStatus & IFM_ACTIVE) != 0, sequence)) {
		// We already have a link or are already joining.
		_ScheduleRescan();
		return;
	}

	_ScheduleRescan();

	BMessage message(kMsgAutoJoinNetwork);
	message.AddString("device", fDevice);
	message.AddUInt32("sequence", (uint32)sequence);
	fTarget.SendMessage(&message, this);
}


void
AutoconfigLooper::_ReadyToRun()
{
	start_watching_network(B_WATCH_NETWORK_INTERFACE_CHANGES
		| B_WATCH_NETWORK_LINK_CHANGES | B_WATCH_NETWORK_WLAN_CHANGES, this);

	BNetworkDevice device(fDevice.String());
	fIsWireless = device.IsWireless();

	_StartConfiguration();
}


/*!	Configures the interface if it has a link, or else looks for a network to
	join if it is a wireless one.
*/
void
AutoconfigLooper::_StartConfiguration()
{
	BNetworkDevice device(fDevice.String());
	BNetworkInterface interface(fDevice.String());
	if (interface.HasLink()) {
		if (fAutoIPv4)
			_ConfigureIPv4();
		if (fAutoIPv6)
			_ConfigureIPv6();
		if (!fAutoIPv4 && !fAutoIPv6)
			fAutoJoin.OnInterfaceConfigured();

		// Also make sure we don't spuriously try to configure again from
		// a link changed notification that might race us.
		fLastMediaStatus |= IFM_ACTIVE;
	} else {
		// If the interface already completed an initial scan before this
		// looper started watching, inspect cached scan results immediately;
		// otherwise trigger a non-blocking scan so a VAP left in
		// IEEE80211_ROAMING_MANUAL (e.g. after wpa_supplicant left on lid
		// close) does not sit idle in INIT.
		if (fIsWireless) {
			wireless_network* networks = NULL;
			uint32 count = 0;
			if (device.GetNetworks(networks, count) == B_OK && count > 0) {
				delete[] networks;
				_RequestAutoJoin();
			} else {
				delete[] networks;
				if (!wifi_scan_pending(fDevice.String()))
					device.Scan(false);
				_ScheduleRescan();
			}
		}
	}
}


/*!	The routes of the interface were removed when it went down, and the stack
	only restores those of its addresses. The link may have been there all the
	time, or its changes went unnoticed, so start over as for a new interface.
*/
void
AutoconfigLooper::_InterfaceWentUp()
{
	BNetworkInterface interface(fDevice.String());
	if ((interface.Flags() & IFF_UP) == 0) {
		// It went down again in the mean time
		return;
	}

	if (!fInterfaceDown) {
		// It was already down when we started to watch it
		_InterfaceWentDown();
	}

	fInterfaceDown = false;
	_StartConfiguration();
}


void
AutoconfigLooper::_InterfaceWentDown()
{
	fInterfaceDown = true;
	fLastMediaStatus = 0;

	_CancelRescan();
	_RemoveClient();
	_RemoveSLAAC();
	_RemoveDHCPv6();

	// Nobody waits for an address any more, not even the default one that is
	// set when DHCP fails: that would bring the interface up again.
	fConfiguringFamilies.clear();

	fAutoJoin.OnInterfaceDown();
}


void
AutoconfigLooper::_NetworkMonitorNotification(BMessage* message)
{
	int32 opcode;
	if (message->FindInt32("opcode", &opcode) != B_OK)
		return;

	if (opcode == B_NETWORK_INTERFACE_CHANGED) {
		const char* name;
		int32 oldFlags;
		int32 newFlags;
		if (message->FindString("interface", &name) != B_OK || fDevice != name
			|| message->FindInt32("old flags", &oldFlags) != B_OK
			|| message->FindInt32("new flags", &newFlags) != B_OK) {
			return;
		}

		if ((oldFlags & IFF_UP) != 0 && (newFlags & IFF_UP) == 0)
			_InterfaceWentDown();
		else if ((oldFlags & IFF_UP) == 0 && (newFlags & IFF_UP) != 0)
			_InterfaceWentUp();
		return;
	}

	if (fInterfaceDown) {
		// _InterfaceWentUp() looks at the link itself
		return;
	}

	BString device;
	if (message->FindString("device", &device) != B_OK) {
		if (message->FindString("interface", &device) != B_OK)
			return;

		// TODO: Clean this mess up. Wireless devices currently use their
		// "device_name" in the interface field. First of all the
		// joins/leaves/scans should be device, not interface specific, so
		// the field should be changed. Then the device_name as seen by the
		// driver is missing the "/dev" part, as it is a relative path within
		// "/dev". On the other hand the net stack uses names that include
		// "/dev" as it uses them to open the fds, hence a full absolute path.
		// Note that the wpa_supplicant does the same workaround as we do here
		// to build an interface name, so that has to be changed as well when
		// this is fixed.
		device.Prepend("/dev/");
	}

	if (device != fDevice)
		return;

	switch (opcode) {
		case B_NETWORK_DEVICE_LINK_CHANGED:
		{
			int32 media;
			if (message->FindInt32("media", &media) != B_OK)
				break;

			if ((fLastMediaStatus & IFM_ACTIVE) == 0 && (media & IFM_ACTIVE) != 0) {
				_CancelRescan();
				fAutoJoin.OnLinkUp();
				// Reconfigure the interface when we have a link again
				if (fAutoIPv4)
					_ConfigureIPv4();
				if (fAutoIPv6)
					_ConfigureIPv6();
				if (!fAutoIPv4 && !fAutoIPv6) {
					// Static addressing needs no DHCP/SLAAC completion; mark
					// configured on link-up so OnLinkDown() clears the join
					// lockout cleanly.
					fAutoJoin.OnInterfaceConfigured();
				}
			} else if ((media & IFM_ACTIVE) == 0) {
				_RemoveClient();
				_RemoveSLAAC();
				_RemoveDHCPv6();
				// A link that worked may be re-joined on the next scan; one
				// that never got an address (the WPA handshake failed) waits
				// for the timeout of its attempt.
				fAutoJoin.OnLinkDown();
				fLastMediaStatus = media;
				_ScheduleRescan();
				break;
			}

			fLastMediaStatus = media;
			break;
		}

		case B_NETWORK_WLAN_SCANNED:
			_RequestAutoJoin();
			break;
	}
}


void
AutoconfigLooper::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgReadyToRun:
			_ReadyToRun();
			break;

		case kMsgAutoConfigureFailed:
			_ConfigureIPv4Failed();
			break;

		case B_NETWORK_MONITOR:
			_NetworkMonitorNotification(message);
			break;

		case kMsgUserJoiningNetwork:
			fAutoJoin.OnUserJoining(system_time());
			_ScheduleRescan();
			break;

		case kMsgInterfaceConfigured:
		{
			int32 family;
			for (int32 index = 0; message->FindInt32("family", index, &family)
					== B_OK; index++) {
				_SetConfiguring(family, false);
			}

			fAutoJoin.OnInterfaceConfigured();
			break;
		}

		case kMsgAutoJoinNotStarted:
		{
			uint32 sequence = 0;
			if (message->FindUInt32("sequence", &sequence) == B_OK) {
				fAutoJoin.OnAutoJoinNotStarted(sequence);
				_ScheduleRescan();
			}
			break;
		}

		case kMsgAutoJoinRescan:
			_RescanIfDisconnected();
			break;

		default:
			BLooper::MessageReceived(message);
			break;
	}
}

