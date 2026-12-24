/*
 * Copyright 2010, Haiku. All rights reserved.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		Marcus Overhagen
 *		Jérôme Duval
 */
/*
 * Copyright 2002, Marcus Overhagen. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _DEFAULT_MANAGER_H
#define _DEFAULT_MANAGER_H


/*!	Manager for defaults (audio and video, input and output)
*/


#include "DataExchange.h"

#include <Autolock.h>
#include <MediaRoster.h>
#include <Message.h>

class NodeManager;


class DefaultManager {
public:
								DefaultManager();
								~DefaultManager();

			status_t 			LoadState();
			status_t			SaveState(NodeManager *node_manager);

			status_t			Set(media_node_id nodeid,
									const char *input_name, int32 input_id,
									node_type type);
			status_t			Get(media_node_id *nodeid, char *input_name,
									int32 *input_id, node_type type);
			status_t			Rescan();

			// A physical node's device went away or came back. A device
			// that is plugged in (for the first time or again) becomes the
			// default output if it has one.
			void				DevicePresenceChanged(media_node_id node,
									bool present, bool pluggedIn);

			void				Dump();

			void 				CleanupTeam(team_id team);

private:
			static int32		rescan_thread(void *arg);
			void				_RescanThread();

			// savedOnly: only look for the saved default, and leave *id
			// alone if it is not there. quiet: do not log the fallback (the
			// caller logs why it needs one).
			void				_FindPhysical(volatile media_node_id *id,
									uint32 default_type, bool isInput,
									media_type type, bool savedOnly = false,
									bool quiet = false);
			void				_FindAudioMixer();
			void				_FindTimeSource();
			void				_ForgetGoneNode(volatile media_node_id* id);

			status_t			_ConnectMixerToOutput();

			// See _FindPhysical().
			static	int32		_TypeIndex(uint32 defaultType);
			bool				_SavedDefault(uint32 defaultType,
									BMessage* _saved) const;
			bool				_IsAbsent(media_node_id node) const;
			void				_SetAbsent(media_node_id node, bool absent);
			void				_HandlePresence(media_node_id node,
									bool present, bool pluggedIn);

private:
			volatile bool 		fMixerConnected;
			volatile media_node_id fPhysicalVideoOut;
			volatile media_node_id fPhysicalVideoIn;
			volatile media_node_id fPhysicalAudioOut;
			volatile media_node_id fPhysicalAudioIn;
			volatile media_node_id fSystemTimeSource;
			volatile media_node_id fTimeSource;
			volatile media_node_id fAudioMixer;
			volatile int32 		fPhysicalAudioOutInputID;
			char fPhysicalAudioOutInputName[B_MEDIA_NAME_LENGTH];

			media_output 		fMixerToPhysicalAudioOut;
			media_input 		fPhysicalAudioOutFromMixer;

			BList				fMsgList;
			mutable BLocker		fMsgListLock;

			// Per default type (_TypeIndex()), whether the current
			// default is only standing in because the saved one was absent at
			// boot. SaveState() then keeps the saved preference.
			bool				fUsingFallback[4];

			// Nodes whose device is unplugged (they stay published
			// and come back with it), which no default may move to; and, while
			// the default audio output or input stands in for one of them, that
			// node, to go back to once it returns.
			enum { kMaxAbsentNodes = 16 };
			media_node_id		fAbsentNodes[kMaxAbsentNodes];
			int32				fAbsentCount;
			volatile media_node_id fAudioOutAwayFrom;
			int32				fAudioOutAwayInputID;
			char				fAudioOutAwayInputName[B_MEDIA_NAME_LENGTH];
			bool				fAudioOutAwayWasFallback;
			volatile media_node_id fAudioInAwayFrom;
			bool				fAudioInAwayWasFallback;

			// The audio output that was in use when a plugged in device took
			// the sound over (fAudioOutPluggedIn): the sound goes back to it
			// when that device is unplugged.
			media_node_id		fAudioOutPluggedIn;
			media_node_id		fAudioOutBefore;
			int32				fAudioOutBeforeInputID;
			char				fAudioOutBeforeInputName[B_MEDIA_NAME_LENGTH];
			bool				fAudioOutBeforeWasFallback;
			// A plugged in device for which another output was chosen while
			// it had the sound: it does not take the sound over again.
			media_node_id		fAudioOutDeclined;

			// Reports not yet handled by the rescan thread; fRescanLock.
			struct PendingPresence {
				media_node_id	node;
				bool			present;
				bool			pluggedIn;
			};
			PendingPresence		fPendingPresence[kMaxAbsentNodes];
			int32				fPendingPresenceCount;

			uint32				fBeginHeader[3];
			uint32				fEndHeader[3];
			thread_id			fRescanThread;
			int32 				fRescanRequested;
			BLocker				fRescanLock;
			BMediaRoster*		fRoster;
};

#endif // _DEFAULT_MANAGER_H
