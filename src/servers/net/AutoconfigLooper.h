/*
 * Copyright 2006-2008, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */
#ifndef AUTOCONFIG_LOOPER_H
#define AUTOCONFIG_LOOPER_H


#include <Looper.h>
#include <Messenger.h>
#include <String.h>
#include <netinet6/in6.h>

#include <set>

#include "AutoconfigPolicy.h"

class AutoconfigClient;
class BMessageRunner;
class DHCPv6Client;
class SLAACClient;


// from the net_server: the user asked to join a network on this device
static const uint32 kMsgUserJoiningNetwork = 'ujnw';
// from the net_server: the interface got its address by DHCP, for the
// address families in "family"
static const uint32 kMsgInterfaceConfigured = 'ifcf';
// from the net_server: an auto-join attempt did not start (e.g. no known AP
// in scan results), so the next scan may retry immediately without backoff
static const uint32 kMsgAutoJoinNotStarted = 'ajns';

class AutoconfigLooper : public BLooper {
public:
								AutoconfigLooper(BMessenger target,
									const char* device,
									bool autoIPv4 = true,
									bool autoIPv6 = true);
	virtual						~AutoconfigLooper();

	virtual	void				MessageReceived(BMessage* message);

			BMessenger			Target() const { return fTarget; }

private:
			void				_RemoveClient();
			void				_RemoveSLAAC();
			void				_RemoveDHCPv6();
			void				_ConfigureIPv4();
			void				_ConfigureIPv6();
			void				_ConfigureIPv4Failed();
			void				_SetConfiguring(int family, bool configuring);
			bool				_IsConfiguring(int family) const;
			void				_RequestAutoJoin();
			void				_ScheduleRescan();
			void				_CancelRescan();
			void				_RescanIfDisconnected();
			void				_ReadyToRun();
			void				_StartConfiguration();
			void				_InterfaceWentUp();
			void				_InterfaceWentDown();
			void				_NetworkMonitorNotification(BMessage* message);

			BMessenger			fTarget;
			BString				fDevice;
			AutoconfigClient*	fCurrentClient;
			SLAACClient*		fSLAACClient;
			DHCPv6Client*		fDHCPv6Client;
			BMessageRunner*		fRescanRunner;
			int32				fLastMediaStatus;
			AutoJoinState		fAutoJoin;
			bool				fIsWireless;
			bool				fInterfaceDown;
			bool				fAutoIPv4;
			bool				fAutoIPv6;
			std::set<int>		fConfiguringFamilies;
};

#endif	// AUTOCONFIG_LOOPER_H
