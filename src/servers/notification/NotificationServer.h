/*
 * Copyright 2010-2017, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _NOTIFICATION_SERVER_H
#define _NOTIFICATION_SERVER_H


#include <vector>

#include <Messenger.h>
#include <Path.h>
#include <Server.h>

#include "NotificationHistory.h"


class BMessageRunner;
class NotificationWindow;


class NotificationServer : public BServer {
public:
								NotificationServer(status_t& error);
	virtual						~NotificationServer();

	virtual	void				ReadyToRun();
	virtual	void				MessageReceived(BMessage* message);

	virtual	status_t			GetSupportedSuites(BMessage* msg);
	virtual	BHandler*			ResolveSpecifier(BMessage* msg, int32 index,
									BMessage* spec, int32 form,
									const char* prop);

private:
	static	status_t			_WatchOOMKiller(void* data);

			void				_LoadHistory();
			void				_SaveHistory();
			void				_LoadAppMutesFromSettings(bool startMonitor);
			status_t			_SaveAppMuteToSettings(const char* appKey,
									bool muted);
			void				_ScheduleDndTimer();
			void				_ExpireDndIfNeeded();
			bool				_RecordNotification(const BMessage* message,
									NotificationHistoryEntry& outEntry);
			void				_HandleGetHistory(BMessage* message);
			void				_HandleDismissEntry(BMessage* message);
			void				_HandleSetAppMuted(BMessage* message);
			void				_HandleSubscribe(BMessage* message, bool add);
			void				_NotifySubscribers();

			NotificationWindow*	fWindow;
			BMessageRunner*		fDndTimer;
			port_id				fOOMKillerPort;
			thread_id			fOOMKillerThread;
			NotificationHistoryStore fHistory;
			BPath				fHistoryPath;
			std::vector<BMessenger> fSubscribers;
};


#endif	// _NOTIFICATION_SERVER_H
