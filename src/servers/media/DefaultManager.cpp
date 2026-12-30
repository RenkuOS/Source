/*
 * Copyright 2002, 2003 Marcus Overhagen, Jérôme Duval. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "DefaultManager.h"

#include <Application.h>
#include <Directory.h>
#include <File.h>
#include <FindDirectory.h>
#include <MediaNode.h>
#include <OS.h>
#include <Path.h>
#include <TimeSource.h>
#include <string.h>
#include <syslog.h>

#include "MediaDebug.h"
#include "DormantNodeManager.h"
#include "media_server.h"
#include "NodeManager.h"


/* no locking used in this file, we assume that the caller (NodeManager) does it.
 */


// This listed 10 live physical nodes at most, and a device found after the
// tenth was invisible here. A device republished under a new name gets a new
// node and the old one lives on (the FA-101 makes one per channel count
// change), so a machine had 11 physical outputs, the newest FA-101 the
// eleventh, and the default stayed on HD Audio.
#define MAX_NODE_INFOS 64
#define MAX_INPUT_INFOS 10

// The hda driver names a device with only HDMI or DisplayPort outputs like this,
// see get_description() in its hda_multi_audio.cpp.
static const char* const kDigitalOnlyName = "HD Audio (digital)";

const uint32 kMsgHeader = 'sepx';
const uint32 kMsgTypeVideoIn = 0xffffffef;
const uint32 kMsgTypeVideoOut = 0xffffffee;
const uint32 kMsgTypeAudioIn = 0xfffffffe;
const uint32 kMsgTypeAudioOut = 0xffffffff;

const char *kDefaultManagerType 			= "be:_default";
const char *kDefaultManagerAddon 			= "be:_addon_id";
const char *kDefaultManagerFlavorId 		= "be:_internal_id";
const char *kDefaultManagerFlavorName 		= "be:_flavor_name";
const char *kDefaultManagerPath 			= "be:_path";
const char *kDefaultManagerInput 			= "be:_input_id";

const char *kDefaultManagerSettingsDirectory			= "Media";
const char *kDefaultManagerSettingsFile				= "MDefaultManager";


DefaultManager::DefaultManager()
	:
	fMixerConnected(false),
 	fPhysicalVideoOut(-1),
	fPhysicalVideoIn(-1),
	fPhysicalAudioOut(-1),
	fPhysicalAudioIn(-1),
	fSystemTimeSource(-1),
	fTimeSource(-1),
	fAudioMixer(-1),
	fPhysicalAudioOutInputID(0),
	fMsgListLock("default manager saved defaults"),
	fRescanThread(-1),
	fRescanRequested(0),
	fRescanLock("rescan default manager"),
	fRoster(NULL)
{
	strcpy(fPhysicalAudioOutInputName, "default");
	for (int32 i = 0; i < 4; i++)
		fUsingFallback[i] = false;
	fAbsentCount = 0;
	fPendingPresenceCount = 0;
	fAudioOutAwayFrom = -1;
	fAudioOutAwayInputID = 0;
	fAudioOutAwayInputName[0] = '\0';
	fAudioOutAwayWasFallback = false;
	fAudioInAwayFrom = -1;
	fAudioInAwayWasFallback = false;
	fAudioOutPluggedIn = -1;
	fAudioOutBefore = -1;
	fAudioOutBeforeInputID = 0;
	fAudioOutBeforeInputName[0] = '\0';
	fAudioOutBeforeWasFallback = false;
	fAudioOutDeclined = -1;
	fBeginHeader[0] = 0xab00150b;
	fBeginHeader[1] = 0x18723462;
	fBeginHeader[2] = 0x00000002;
	fEndHeader[0] = 0x7465726d;
	fEndHeader[1] = 0x6d666c67;
	fEndHeader[2] = 0x00000002;

	fRoster = BMediaRoster::Roster();
	if (fRoster == NULL)
		TRACE("DefaultManager: The roster is NULL\n");
}


DefaultManager::~DefaultManager()
{
}


// this is called by the media_server *before* any add-ons have been loaded
status_t
DefaultManager::LoadState()
{
	CALLED();
	status_t err = B_OK;
	BPath path;
	if ((err = find_directory(B_USER_SETTINGS_DIRECTORY, &path)) != B_OK)
		return err;

	path.Append(kDefaultManagerSettingsDirectory);
	path.Append(kDefaultManagerSettingsFile);

	BFile file(path.Path(), B_READ_ONLY);

	uint32 categoryCount;
	ssize_t size = sizeof(uint32) * 3;
	if (file.Read(fBeginHeader, size) < size)
		return B_ERROR;
	TRACE("0x%08lx %ld\n", fBeginHeader[0], fBeginHeader[0]);
	TRACE("0x%08lx %ld\n", fBeginHeader[1], fBeginHeader[1]);
	TRACE("0x%08lx %ld\n", fBeginHeader[2], fBeginHeader[2]);
	size = sizeof(uint32);
	if (file.Read(&categoryCount, size) < size) {
		fprintf(stderr,
			"DefaultManager::LoadState() failed to read categoryCount\n");
		return B_ERROR;
	}
	TRACE("DefaultManager::LoadState() categoryCount %ld\n", categoryCount);
	while (categoryCount--) {
		BMessage settings;
		uint32 msg_header;
		uint32 default_type;
		if (file.Read(&msg_header, size) < size) {
			fprintf(stderr,
				"DefaultManager::LoadState() failed to read msg_header\n");
			return B_ERROR;
		}
		if (file.Read(&default_type, size) < size) {
			fprintf(stderr,
				"DefaultManager::LoadState() failed to read default_type\n");
			return B_ERROR;
		}
		if (settings.Unflatten(&file) == B_OK)
			fMsgList.AddItem(new BMessage(settings));
		else
			fprintf(stderr, "DefaultManager::LoadState() failed to unflatten\n");
	}
	size = sizeof(uint32) * 3;
	if (file.Read(fEndHeader,size) < size) {
		fprintf(stderr,
			"DefaultManager::LoadState() failed to read fEndHeader\n");
		return B_ERROR;
	}

	TRACE("LoadState returns B_OK\n");
	return B_OK;
}


status_t
DefaultManager::SaveState(NodeManager *node_manager)
{
	CALLED();
	status_t err = B_OK;
	BPath path;
	BList list;
	if ((err = find_directory(B_USER_SETTINGS_DIRECTORY, &path, true)) != B_OK)
		return err;
	path.Append(kDefaultManagerSettingsDirectory);
	if ((err = create_directory(path.Path(), 0755)) != B_OK)
		return err;
	path.Append(kDefaultManagerSettingsFile);

	uint32 default_types[] = {kMsgTypeVideoIn, kMsgTypeVideoOut,
		kMsgTypeAudioIn, kMsgTypeAudioOut};
	media_node_id media_node_ids[] = {fPhysicalVideoIn, fPhysicalVideoOut,
		fPhysicalAudioIn, fPhysicalAudioOut};
	int32 audioOutInputID = fPhysicalAudioOutInputID;
	bool audioOutFallback = fUsingFallback[_TypeIndex(kMsgTypeAudioOut)];

	// A device that took the sound over when it was plugged in is not the
	// choice to keep: save the output it took the sound from, so that a
	// boot without the device uses that one again.
	if (fAudioOutPluggedIn >= 0 && fPhysicalAudioOut == fAudioOutPluggedIn
		&& fAudioOutBefore >= 0) {
		media_node_ids[3] = fAudioOutBefore;
		audioOutInputID = fAudioOutBeforeInputID;
		audioOutFallback = fAudioOutBeforeWasFallback;
	}

	for (uint32 i = 0; i < sizeof(default_types) / sizeof(default_types[0]);
		i++) {
		bool usingFallback = default_types[i] == kMsgTypeAudioOut
			? audioOutFallback : fUsingFallback[_TypeIndex(default_types[i])];

		// A fallback must not replace the saved preference, or one
		// boot without the device forgets it for good -- and neither must
		// having found no node at all, which this used to skip. Write back
		// what was loaded instead.
		BMessage saved;
		if (_SavedDefault(default_types[i], &saved)
			&& (media_node_ids[i] == -1 || usingFallback)) {
			list.AddItem(new BMessage(saved));
			continue;
		}

		// we call the node manager to have more infos about nodes
		dormant_node_info info;
		media_node node;
		entry_ref ref;
		if (node_manager->GetCloneForID(media_node_ids[i], be_app->Team(),
				&node) != B_OK
			|| node_manager->GetDormantNodeInfo(node, &info) != B_OK
			|| node_manager->ReleaseNodeReference(media_node_ids[i],
				be_app->Team()) != B_OK
			|| node_manager->GetAddOnRef(info.addon, &ref) != B_OK) {
			if (media_node_ids[i] != -1) {
				// failed to get node info thus just return
				return B_ERROR;
			}
			continue;
		}

		BMessage *settings = new BMessage();
		settings->AddInt32(kDefaultManagerType, default_types[i]);
		BPath path(&ref);
		settings->AddInt32(kDefaultManagerAddon, info.addon);
		settings->AddInt32(kDefaultManagerFlavorId, info.flavor_id);
		settings->AddInt32(kDefaultManagerInput,
			default_types[i] == kMsgTypeAudioOut ? audioOutInputID : 0);
		settings->AddString(kDefaultManagerFlavorName, info.name);
		settings->AddString(kDefaultManagerPath, path.Path());

		list.AddItem(settings);
		TRACE("message %s added\n", info.name);
	}

	BFile file(path.Path(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);

	if (file.Write(fBeginHeader, sizeof(uint32)*3) < (int32)sizeof(uint32)*3)
		return B_ERROR;
	int32 categoryCount = list.CountItems();
	if (file.Write(&categoryCount, sizeof(uint32)) < (int32)sizeof(uint32))
		return B_ERROR;

	for (int32 i = 0; i < categoryCount; i++) {
		BMessage *settings = (BMessage *)list.ItemAt(i);
		uint32 default_type;
		if (settings->FindInt32(kDefaultManagerType,
			(int32*)&default_type) < B_OK)
			return B_ERROR;
		if (file.Write(&kMsgHeader, sizeof(uint32)) < (int32)sizeof(uint32))
			return B_ERROR;
		if (file.Write(&default_type, sizeof(uint32)) < (int32)sizeof(uint32))
			return B_ERROR;
		if (settings->Flatten(&file) < B_OK)
			return B_ERROR;
	}
	if (file.Write(fEndHeader, sizeof(uint32)*3) < (int32)sizeof(uint32)*3)
		return B_ERROR;

	// What was written is the preference from now on. It was only read at
	// start, so a default chosen later in Media was not known as saved: an
	// output standing in for it was then taken for the saved one "present
	// again", and the chosen one was never gone back to.
	BAutolock locker(fMsgListLock);
	for (int32 i = 0; i < fMsgList.CountItems(); i++)
		delete (BMessage*)fMsgList.ItemAt(i);
	fMsgList.MakeEmpty();
	fMsgList.AddList(&list);

	return B_OK;
}


status_t
DefaultManager::Set(media_node_id node_id, const char *input_name,
	int32 input_id, node_type type)
{
	CALLED();
	TRACE("DefaultManager::Set type : %i, node : %li, input : %li\n", type,
		node_id, input_id);
	switch (type) {
		// An explicit choice is the new preference, so it is saved
		// as such even if the previous default was only a fallback.
		case VIDEO_INPUT:
			fPhysicalVideoIn = node_id;
			fUsingFallback[_TypeIndex(kMsgTypeVideoIn)] = false;
			return B_OK;
		case AUDIO_INPUT:
			fPhysicalAudioIn = node_id;
			fUsingFallback[_TypeIndex(kMsgTypeAudioIn)] = false;
			fAudioInAwayFrom = -1;
			return B_OK;
		case VIDEO_OUTPUT:
			fPhysicalVideoOut = node_id;
			fUsingFallback[_TypeIndex(kMsgTypeVideoOut)] = false;
			return B_OK;
		case AUDIO_MIXER:
			return B_ERROR;
		case AUDIO_OUTPUT:
			if (fPhysicalAudioOut == node_id && fPhysicalAudioOutInputID == input_id)
				return B_OK;

			// Another output chosen while a plugged in device has the sound:
			// that device no longer takes the sound over when it comes back
			// (a short drop of a USB device looks the same as a replug),
			// until it is chosen again.
			if (fAudioOutPluggedIn >= 0 && node_id != fAudioOutPluggedIn)
				fAudioOutDeclined = fAudioOutPluggedIn;
			if (node_id == fAudioOutDeclined)
				fAudioOutDeclined = -1;

			fPhysicalAudioOut = node_id;
			fUsingFallback[_TypeIndex(kMsgTypeAudioOut)] = false;
			fAudioOutAwayFrom = -1;
			// A choice in the Media preferences is final: unplugging a
			// device does not bring back what was used before it.
			fAudioOutPluggedIn = -1;
			fAudioOutBefore = -1;
			fPhysicalAudioOutInputID = input_id;
			strcpy(fPhysicalAudioOutInputName,
				input_name ? input_name : "<null>");

			fMixerConnected = false;
			Rescan();
			return B_OK;
		case TIME_SOURCE:
			return B_ERROR;

		// called by the media_server's ServerApp::StartSystemTimeSource()
		case SYSTEM_TIME_SOURCE:
		{
			ASSERT(fSystemTimeSource == -1);
			fSystemTimeSource = node_id;
			return B_OK;
		}

		default:
		{
			ERROR("DefaultManager::Set Error: called with unknown type %d\n",
				type);
			return B_ERROR;
		}
	}
}


status_t
DefaultManager::Get(media_node_id *nodeid, char *input_name, int32 *inputid,
	node_type type)
{
	CALLED();
	switch (type) {
		case VIDEO_INPUT: 		// output: nodeid
			if (fPhysicalVideoIn == -1)
				return B_NAME_NOT_FOUND;
			*nodeid = fPhysicalVideoIn;
			return B_OK;

		case AUDIO_INPUT: 		// output: nodeid
			if (fPhysicalAudioIn == -1)
				return B_NAME_NOT_FOUND;
			*nodeid = fPhysicalAudioIn;
			return B_OK;

		case VIDEO_OUTPUT: 		// output: nodeid
			if (fPhysicalVideoOut == -1)
				return B_NAME_NOT_FOUND;
			*nodeid = fPhysicalVideoOut;
			return B_OK;

		case AUDIO_OUTPUT:		// output: nodeid
			if (fPhysicalAudioOut == -1)
				return B_NAME_NOT_FOUND;
			*nodeid = fPhysicalAudioOut;
			return B_OK;

		case AUDIO_OUTPUT_EX:	// output: nodeid, input_name, input_id
			if (fPhysicalAudioOut == -1)
				return B_NAME_NOT_FOUND;
			*nodeid = fPhysicalAudioOut;
			*inputid = fPhysicalAudioOutInputID;
			strcpy(input_name, fPhysicalAudioOutInputName);
			return B_OK;

		case AUDIO_MIXER:		// output: nodeid
			if (fAudioMixer == -1)
				return B_NAME_NOT_FOUND;
			*nodeid = fAudioMixer;
			return B_OK;

		case TIME_SOURCE:
			if (fTimeSource != -1)
				*nodeid = fTimeSource;
			else
				*nodeid = fSystemTimeSource;
			return B_OK;

		case SYSTEM_TIME_SOURCE:
			*nodeid = fSystemTimeSource;
			return B_OK;

		default:
		{
			ERROR("DefaultManager::Get Error: called with unknown type %d\n",
				type);
			return B_ERROR;
		}
	}
}


// this is called by the media_server *after* the initial add-on loading
// has been done
status_t
DefaultManager::Rescan()
{
	BAutolock locker(fRescanLock);
	atomic_add(&fRescanRequested, 1);
	if (fRescanThread < 0) {
		fRescanThread = spawn_thread(rescan_thread, "rescan defaults",
			B_NORMAL_PRIORITY - 2, this);
		resume_thread(fRescanThread);
	}

	return B_OK;
}


int32
DefaultManager::rescan_thread(void *arg)
{
	reinterpret_cast<DefaultManager *>(arg)->_RescanThread();
	return 0;
}


void
DefaultManager::_RescanThread()
{
	TRACE("DefaultManager::_RescanThread() enter\n");

	BAutolock locker(fRescanLock);

	while (atomic_and(&fRescanRequested, 0) != 0) {
		// Devices that went away or came back since the last pass.
		PendingPresence pending[kMaxAbsentNodes];
		int32 pendingCount = fPendingPresenceCount;
		memcpy(pending, fPendingPresence, sizeof(PendingPresence) * pendingCount);
		fPendingPresenceCount = 0;

		locker.Unlock();

		for (int32 i = 0; i < pendingCount; i++)
			_HandlePresence(pending[i].node, pending[i].present,
				pending[i].pluggedIn);

		// We do not search for the system time source,
		// it should already exist
		ASSERT(fSystemTimeSource != -1);

		// A video node whose device was unplugged is released by
		// media_addon_server; the default must not keep pointing to it, or
		// the device would never become the default again when it comes
		// back, as this only looks for a new one while there is none.
		_ForgetGoneNode(&fPhysicalVideoOut);
		_ForgetGoneNode(&fPhysicalVideoIn);

		if (fPhysicalVideoOut == -1) {
			_FindPhysical(&fPhysicalVideoOut, kMsgTypeVideoOut, false,
				B_MEDIA_RAW_VIDEO);
			_FindPhysical(&fPhysicalVideoOut, kMsgTypeVideoOut, false,
				B_MEDIA_ENCODED_VIDEO);
		}
		if (fPhysicalVideoIn == -1) {
			_FindPhysical(&fPhysicalVideoIn, kMsgTypeVideoIn, true,
				B_MEDIA_RAW_VIDEO);
			_FindPhysical(&fPhysicalVideoIn, kMsgTypeVideoIn, true,
				B_MEDIA_ENCODED_VIDEO);
		}
		if (fPhysicalAudioOut == -1)
			_FindPhysical(&fPhysicalAudioOut, kMsgTypeAudioOut, false,
				B_MEDIA_RAW_AUDIO);
		if (fPhysicalAudioIn == -1)
			_FindPhysical(&fPhysicalAudioIn, kMsgTypeAudioIn, true,
				B_MEDIA_RAW_AUDIO);

		// A default that only stands in for an absent saved device goes
		// back to that device once it has a node, e.g. a USB sound card
		// plugged in after the media services started. The mixer is
		// reconnected to the new output below, live.
		if (fPhysicalAudioOut != -1
			&& fUsingFallback[_TypeIndex(kMsgTypeAudioOut)]) {
			media_node_id saved = fPhysicalAudioOut;
			_FindPhysical(&saved, kMsgTypeAudioOut, false, B_MEDIA_RAW_AUDIO,
				true);
			if (saved != fPhysicalAudioOut) {
				fPhysicalAudioOut = saved;
				fMixerConnected = false;
			}
		}
		if (fPhysicalAudioIn != -1
			&& fUsingFallback[_TypeIndex(kMsgTypeAudioIn)]) {
			media_node_id saved = fPhysicalAudioIn;
			_FindPhysical(&saved, kMsgTypeAudioIn, true, B_MEDIA_RAW_AUDIO,
				true);
			fPhysicalAudioIn = saved;
		}

		if (fAudioMixer == -1)
			_FindAudioMixer();

		// The normal time source is searched for after the
		// Physical Audio Out has been created.
		if (fTimeSource == -1)
			_FindTimeSource();

		// Connect the mixer and physical audio out (soundcard)
		if (!fMixerConnected && fAudioMixer != -1 && fPhysicalAudioOut != -1) {
			fMixerConnected = _ConnectMixerToOutput() == B_OK;
			if (!fMixerConnected)
				TRACE("DefaultManager: failed to connect mixer and "
					"soundcard\n");
		} else {
			TRACE("DefaultManager: Did not try to connect mixer and "
				"soundcard\n");
		}

		if (fMixerConnected) {
			add_on_server_rescan_finished_notify_command cmd;
			SendToAddOnServer(ADD_ON_SERVER_RESCAN_FINISHED_NOTIFY, &cmd,
				sizeof(cmd));
		}

		locker.Lock();
	}

	fRescanThread = -1;

	BMessage msg(MEDIA_SERVER_RESCAN_COMPLETED);
	be_app->PostMessage(&msg);

	TRACE("DefaultManager::_RescanThread() leave\n");
}


static bool
_IsDigitalOnly(const char* name)
{
	return strcmp(name, kDigitalOnlyName) == 0;
}


void
DefaultManager::_FindPhysical(volatile media_node_id *id, uint32 default_type,
	bool isInput, media_type type, bool savedOnly, bool quiet)
{
	live_node_info info[MAX_NODE_INFOS];
	media_format format;
	int32 count;
	status_t rv;
	BPath msgPath;
	dormant_node_info msgDninfo;
	int32 input_id = 0;
	bool isAudio = (type == B_MEDIA_RAW_AUDIO)
		|| (type == B_MEDIA_ENCODED_AUDIO);

	// This used to assign `msg` on every iteration of a search loop and
	// broke out only on a type match, so with no entry saved for THIS type it
	// was left pointing at another type's entry, with msgDninfo never filled
	// in -- and the uninitialised name then matched no device at all.
	BMessage savedMsg;
	BMessage *msg = _SavedDefault(default_type, &savedMsg) ? &savedMsg : NULL;
	if (msg != NULL) {
		const char *name = NULL;
		const char *path = NULL;
		msgDninfo.addon = -1;
		msgDninfo.flavor_id = -1;
		msgDninfo.name[0] = '\0';
		msg->FindInt32(kDefaultManagerAddon, &msgDninfo.addon);
		msg->FindInt32(kDefaultManagerFlavorId, &msgDninfo.flavor_id);
		msg->FindInt32(kDefaultManagerInput, &input_id);
		msg->FindString(kDefaultManagerFlavorName, &name);
		msg->FindString(kDefaultManagerPath, &path);
		if (name)
			strlcpy(msgDninfo.name, name, sizeof(msgDninfo.name));
		if (path)
			msgPath = BPath(path);
	} else if (savedOnly)
		return;

	format.type = type;
	count = MAX_NODE_INFOS;
	rv = fRoster->GetLiveNodes(&info[0], &count,
		isInput ? NULL : &format, isInput ? &format : NULL, NULL,
		isInput ? B_BUFFER_PRODUCER | B_PHYSICAL_INPUT
			: B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT);
	if (rv != B_OK || count < 1) {
		TRACE("Couldn't find physical %s %s node\n",
			isAudio ? "audio" : "video", isInput ? "input" : "output");
		return;
	}
	for (int i = 0; i < count; i++)
		TRACE("info[%d].name %s\n", i, info[i].name);

	// This used to restore the saved default only from a node matching its
	// flavor id AND name AND add-on path, and with a saved default present
	// it accepted nothing else -- so a miss left NO default at
	// all, not even the built-in card. A flavor id is just the device's index
	// in its add-on's list, which multi_audio fills in discovery order: one USB
	// device absent at boot, or enumerated in another order, renumbers the
	// rest. Measured on the Beta 6 bench: the RMX came up as flavor 1 with the
	// default saved as flavor 2, and the machine booted with no audio output.
	//
	// So: an exact match first; else the same name from the same add-on (the
	// name carries the instance suffix -- "#2" -- that tells identical
	// devices apart); else the first real device, as when nothing is saved,
	// marked as a fallback so SaveState() keeps the preference.
	//
	// And between those two, the same name from an add-on with the same file
	// name in another directory. The add-on's path is where it was installed,
	// not what it is: when an update moved hmulti_audio.media_addon from
	// system non-packaged into its package, the device saved as the default
	// was "not present" at every boot until it was picked again.
	media_node_id exactMatch = -1;
	media_node_id nameMatch = -1;
	int32 nameMatchIndex = -1;
	media_node_id leafMatch = -1;
	int32 leafMatchIndex = -1;
	int32 firstReal = -1;

	for (int i = 0; i < count; i++) {
		// An unplugged device keeps its node until it comes back; it can be
		// neither restored nor stood in with.
		if (_IsAbsent(info[i].node.node))
			continue;
		if (isAudio) {
			if (isInput) {
				if (0 == strcmp(info[i].name, "None In")) {
					// we keep the Null audio driver if none else matchs
					if (!savedOnly)
						*id = info[i].node.node;
					continue;
				}
				// skip the Firewire audio driver
				if (0 == strcmp(info[i].name, "DV Input"))
					continue;
			} else {
				if (0 == strcmp(info[i].name, "None Out")) {
					// we keep the Null audio driver if none else matchs
					if (!savedOnly) {
						*id = info[i].node.node;
						if (msg)
							fPhysicalAudioOutInputID = input_id;
					}
					continue;
				}
				// skip the Firewire audio driver
				if (0 == strcmp(info[i].name, "DV Output"))
					continue;
			}
		}
		// A digital-only HD Audio device is the one of a display output. Where
		// its controller comes first, it hid the speakers.
		if (firstReal < 0
			|| (_IsDigitalOnly(info[firstReal].name)
				&& !_IsDigitalOnly(info[i].name))) {
			firstReal = i;
		}

		if (msg == NULL) {
			// Nothing saved: the first real device that is not digital only.
			if (_IsDigitalOnly(info[i].name))
				continue;
			break;
		}

		dormant_node_info dninfo;
		if (fRoster->GetDormantNodeFor(info[i].node, &dninfo) != B_OK) {
			syslog(LOG_DEBUG, "media_server: no dormant node for \"%s\"\n",
				info[i].name);
			continue;
		}
		if (strcmp(dninfo.name, msgDninfo.name) != 0)
			continue;
		BPath path;
		if (gDormantNodeManager->FindAddOnPath(&path, dninfo.addon) != B_OK) {
			syslog(LOG_DEBUG, "media_server: no add-on path for \"%s\"\n",
				info[i].name);
			continue;
		}
		if (path != msgPath) {
			const char* leaf = path.Leaf();
			const char* savedLeaf = msgPath.Leaf();
			if (leaf != NULL && savedLeaf != NULL
				&& strcmp(leaf, savedLeaf) == 0) {
				if (leafMatch < 0) {
					leafMatch = info[i].node.node;
					leafMatchIndex = i;
				}
			} else {
				syslog(LOG_DEBUG, "media_server: \"%s\" is from %s, not %s\n",
					info[i].name, path.Path(), msgPath.Path());
			}
			continue;
		}
		if (dninfo.flavor_id == msgDninfo.flavor_id) {
			exactMatch = info[i].node.node;
			break;
		}
		if (nameMatch < 0) {
			nameMatch = info[i].node.node;
			nameMatchIndex = i;
		}
	}

	if (exactMatch < 0 && nameMatch < 0 && leafMatch >= 0) {
		nameMatch = leafMatch;
		nameMatchIndex = leafMatchIndex;
		BPath path;
		dormant_node_info dninfo;
		if (fRoster->GetDormantNodeFor(info[leafMatchIndex].node, &dninfo)
				== B_OK
			&& gDormantNodeManager->FindAddOnPath(&path, dninfo.addon)
				== B_OK) {
			syslog(LOG_NOTICE, "media_server: default %s %s \"%s\" restored"
				" from %s; it was saved from %s\n", isAudio ? "audio" : "video",
				isInput ? "input" : "output", info[leafMatchIndex].name,
				path.Path(), msgPath.Path());
		}
	}

	const int32 typeIndex = _TypeIndex(default_type);

	if (msg != NULL && (exactMatch >= 0 || nameMatch >= 0)) {
		*id = exactMatch >= 0 ? exactMatch : nameMatch;
		if (exactMatch < 0 && nameMatch != leafMatch) {
			syslog(LOG_NOTICE, "media_server: default %s %s \"%s\" restored by"
				" name; its flavor id moved from %" B_PRId32 "\n",
				isAudio ? "audio" : "video", isInput ? "input" : "output",
				info[nameMatchIndex].name, msgDninfo.flavor_id);
		}
		if (isAudio && !isInput)
			fPhysicalAudioOutInputID = input_id;
		fUsingFallback[typeIndex] = false;
		if (savedOnly) {
			syslog(LOG_NOTICE, "media_server: default %s %s \"%s\" is present"
				" again; using it\n", isAudio ? "audio" : "video",
				isInput ? "input" : "output", msgDninfo.name);
		}
		TRACE("Default physical %s %s restored!\n",
			isAudio ? "audio" : "video", isInput ? "input" : "output");
		return;
	}

	if (savedOnly || firstReal < 0) {
		// Only "None" (if anything) was found; *id already says so.
		return;
	}

	*id = info[firstReal].node.node;
	if (msg != NULL) {
		// The saved device is not here. Use the first real one for this
		// session, but keep the preference: the next start with the device
		// present restores it, and so does _RescanThread() once it is
		// plugged in.
		fUsingFallback[typeIndex] = true;
		if (!quiet) {
			syslog(LOG_NOTICE, "media_server: default %s %s \"%s\" not present;"
				" using \"%s\" until it is\n", isAudio ? "audio" : "video",
				isInput ? "input" : "output", msgDninfo.name,
				info[firstReal].name);
		}
	} else
		fUsingFallback[typeIndex] = false;
	TRACE("Default physical %s %s \"%s\" created!\n",
		isAudio ? "audio" : "video", isInput ? "input" : "output",
		info[firstReal].name);
}


/*!	Index into fUsingFallback[] for a saved-settings type. */
int32
DefaultManager::_TypeIndex(uint32 defaultType)
{
	switch (defaultType) {
		case kMsgTypeVideoIn:	return 0;
		case kMsgTypeVideoOut:	return 1;
		case kMsgTypeAudioIn:	return 2;
		default:				return 3;	// kMsgTypeAudioOut
	}
}


/*!	Copies the saved default of \a defaultType into \a _saved: a copy, as
	SaveState() replaces the list while a rescan reads it.
*/
bool
DefaultManager::_SavedDefault(uint32 defaultType, BMessage* _saved) const
{
	BAutolock locker(fMsgListLock);
	for (int32 i = 0; i < fMsgList.CountItems(); i++) {
		BMessage* msg = (BMessage*)fMsgList.ItemAt(i);
		int32 msgType;
		if (msg->FindInt32(kDefaultManagerType, &msgType) == B_OK
			&& (uint32)msgType == defaultType) {
			*_saved = *msg;
			return true;
		}
	}
	return false;
}


bool
DefaultManager::_IsAbsent(media_node_id node) const
{
	for (int32 i = 0; i < fAbsentCount; i++) {
		if (fAbsentNodes[i] == node)
			return true;
	}
	return false;
}


void
DefaultManager::_SetAbsent(media_node_id node, bool absent)
{
	for (int32 i = 0; i < fAbsentCount; i++) {
		if (fAbsentNodes[i] == node) {
			if (!absent)
				fAbsentNodes[i] = fAbsentNodes[--fAbsentCount];
			return;
		}
	}
	if (absent && fAbsentCount < kMaxAbsentNodes)
		fAbsentNodes[fAbsentCount++] = node;
}


/*!	\a node's device was unplugged, or came back.

	multi_audio keeps the node of an unplugged USB device, so that the mixer
	and every application connected to it survive a replug (MultiAudioNode::
	_EnterDeviceGone()). Until now nothing moved the defaults off it, and
	everything played into silence until the device was plugged in again.

	When the default audio output goes, the mixer is moved, live, to the
	saved device if that is here, else to the first other real one -- as at
	start without the saved device -- and the saved preference is kept. When
	it comes back, the mixer goes back to it, on the same channel, unless the
	user has chosen another output in between. The default input does the
	same; there is no connection to move for it.

	Runs in the rescan thread, like _FindPhysical(): the roster calls made
	here are answered by this server's own looper, which may be waiting for
	the NodeManager lock its caller holds.
*/
void
DefaultManager::_HandlePresence(media_node_id node, bool present,
	bool pluggedIn)
{
	// A device plugged in for the first time was never absent; it is
	// handled all the same.
	if (present == !_IsAbsent(node) && !(present && pluggedIn))
		return;
	_SetAbsent(node, !present);

	if (fRoster == NULL)
		fRoster = BMediaRoster::Roster();

	live_node_info info;
	const char* name = "?";
	uint64 kinds = 0;
	media_node clone;
	if (fRoster->GetNodeFor(node, &clone) == B_OK) {
		if (fRoster->GetLiveNodeInfo(clone, &info) == B_OK) {
			name = info.name;
			kinds = info.node.kind;
		}
		fRoster->ReleaseNode(clone);
	}

	const int32 outIndex = _TypeIndex(kMsgTypeAudioOut);
	const int32 inIndex = _TypeIndex(kMsgTypeAudioIn);

	if (!present) {
		if (node == fPhysicalAudioOut && node == fAudioOutPluggedIn
			&& fAudioOutBefore >= 0 && !_IsAbsent(fAudioOutBefore)) {
			// The device took the sound over when it was plugged in: the
			// sound goes back to the output used before, which is the
			// default again. Plugged in again, the device takes it over
			// again (below).
			fPhysicalAudioOut = fAudioOutBefore;
			fPhysicalAudioOutInputID = fAudioOutBeforeInputID;
			strlcpy(fPhysicalAudioOutInputName, fAudioOutBeforeInputName,
				sizeof(fPhysicalAudioOutInputName));
			fUsingFallback[outIndex] = fAudioOutBeforeWasFallback;
			fAudioOutPluggedIn = -1;
			fAudioOutBefore = -1;
			fMixerConnected = false;
			syslog(LOG_NOTICE, "media_server: \"%s\" was unplugged; the"
				" sound goes back to node %" B_PRId32 "\n", name,
				fPhysicalAudioOut);
		} else if (node == fPhysicalAudioOut) {
			media_node_id standIn = -1;
			int32 savedInputID = fPhysicalAudioOutInputID;
			bool wasFallback = fUsingFallback[outIndex];
			// A stand-in plays on its first channel unless it is the saved
			// device, whose channel _FindPhysical() sets.
			fPhysicalAudioOutInputID = 0;
			_FindPhysical(&standIn, kMsgTypeAudioOut, false, B_MEDIA_RAW_AUDIO,
				false, true);
			if (standIn >= 0 && standIn != node) {
				if (fAudioOutAwayFrom < 0) {
					fAudioOutAwayFrom = node;
					fAudioOutAwayInputID = savedInputID;
					strlcpy(fAudioOutAwayInputName, fPhysicalAudioOutInputName,
						sizeof(fAudioOutAwayInputName));
					fAudioOutAwayWasFallback = wasFallback;
				}
				fPhysicalAudioOut = standIn;
				// Keep the saved preference whatever _FindPhysical() decided.
				fUsingFallback[outIndex] = true;
				fMixerConnected = false;
				syslog(LOG_NOTICE, "media_server: default audio output \"%s\""
					" went away; using node %" B_PRId32 " until it is back\n",
					name, standIn);
			} else {
				fPhysicalAudioOutInputID = savedInputID;
				fUsingFallback[outIndex] = wasFallback;
				syslog(LOG_NOTICE, "media_server: default audio output \"%s\""
					" went away; no other output to use\n", name);
			}
		}
		if (node == fPhysicalAudioIn) {
			media_node_id standIn = -1;
			bool wasFallback = fUsingFallback[inIndex];
			_FindPhysical(&standIn, kMsgTypeAudioIn, true, B_MEDIA_RAW_AUDIO,
				false, true);
			if (standIn >= 0 && standIn != node) {
				if (fAudioInAwayFrom < 0) {
					fAudioInAwayFrom = node;
					fAudioInAwayWasFallback = wasFallback;
				}
				fPhysicalAudioIn = standIn;
				fUsingFallback[inIndex] = true;
				syslog(LOG_NOTICE, "media_server: default audio input \"%s\""
					" went away; using node %" B_PRId32 " until it is back\n",
					name, standIn);
			} else
				fUsingFallback[inIndex] = wasFallback;
		}
	} else {
		if (node == fAudioOutAwayFrom) {
			fPhysicalAudioOut = node;
			fPhysicalAudioOutInputID = fAudioOutAwayInputID;
			strlcpy(fPhysicalAudioOutInputName, fAudioOutAwayInputName,
				sizeof(fPhysicalAudioOutInputName));
			fUsingFallback[outIndex] = fAudioOutAwayWasFallback;
			fAudioOutAwayFrom = -1;
			fMixerConnected = false;
			syslog(LOG_NOTICE, "media_server: default audio output \"%s\" is"
				" back; using it\n", name);
		}
		if (node == fAudioInAwayFrom) {
			fPhysicalAudioIn = node;
			fUsingFallback[inIndex] = fAudioInAwayWasFallback;
			fAudioInAwayFrom = -1;
			syslog(LOG_NOTICE, "media_server: default audio input \"%s\" is"
				" back; using it\n", name);
		}

		// An output that is plugged in takes the sound when the output
		// chosen in the Media preferences is not there: nothing was chosen,
		// a stand-in plays, or the chosen device is gone. When the chosen
		// output is present it keeps the sound, so that a device plugged in
		// to be used by one application (a DJ controller, a recording
		// interface) does not take the system's sound as well. The device
		// becomes the default output; the saved preference stays the output
		// it took the sound from (SaveState()), and unplugged again, the
		// sound goes back there (above). A device for which another output
		// was chosen meanwhile is left alone.
		if (pluggedIn && (kinds & B_PHYSICAL_OUTPUT) != 0
			&& (kinds & B_BUFFER_CONSUMER) != 0 && node != fAudioOutDeclined
			&& (fPhysicalAudioOut < 0 || fUsingFallback[outIndex]
				|| _IsAbsent(fPhysicalAudioOut))) {
			// Remember the output in use, unless it is a device that was
			// plugged in itself: then the one before it stays the one to go
			// back to.
			if (fPhysicalAudioOut >= 0 && fPhysicalAudioOut != node
				&& fPhysicalAudioOut != fAudioOutPluggedIn
				&& !_IsAbsent(fPhysicalAudioOut)) {
				fAudioOutBefore = fPhysicalAudioOut;
				fAudioOutBeforeInputID = fPhysicalAudioOutInputID;
				strlcpy(fAudioOutBeforeInputName, fPhysicalAudioOutInputName,
					sizeof(fAudioOutBeforeInputName));
				fAudioOutBeforeWasFallback = fUsingFallback[outIndex];
			}
			fAudioOutPluggedIn = node;
			fPhysicalAudioOut = node;
			fPhysicalAudioOutInputID = 0;
			fPhysicalAudioOutInputName[0] = '\0';
			fUsingFallback[outIndex] = false;
			fAudioOutAwayFrom = -1;
			fMixerConnected = false;
			syslog(LOG_NOTICE, "media_server: \"%s\" was plugged in; the"
				" sound goes there\n", name);
		}
	}
	// The rest of this pass of _RescanThread() reconnects the mixer, and
	// restores a saved default that was absent at start and has this node.
}


/*!	Sets \a id to -1 if the node it names is not registered anymore. */
void
DefaultManager::_ForgetGoneNode(volatile media_node_id* id)
{
	if (*id < 0)
		return;

	if (fRoster == NULL)
		fRoster = BMediaRoster::Roster();

	media_node clone;
	if (fRoster->GetNodeFor(*id, &clone) == B_OK) {
		fRoster->ReleaseNode(clone);
		return;
	}

	syslog(LOG_NOTICE, "media_server: default video node %" B_PRId32
		" is gone\n", *id);
	*id = -1;
}


/*!	Called from the notification thread when a node reports that
	its device went away or came back. Queues it for _HandlePresence().
*/
void
DefaultManager::DevicePresenceChanged(media_node_id node, bool present,
	bool pluggedIn)
{
	BAutolock locker(fRescanLock);
	if (fPendingPresenceCount < kMaxAbsentNodes) {
		fPendingPresence[fPendingPresenceCount].node = node;
		fPendingPresence[fPendingPresenceCount].present = present;
		fPendingPresence[fPendingPresenceCount].pluggedIn = pluggedIn;
		fPendingPresenceCount++;
	}
	Rescan();
}


void
DefaultManager::_FindTimeSource()
{
	live_node_info info[MAX_NODE_INFOS];
	media_format input; /* a physical audio output has a logical data input (DAC)*/
	int32 count;
	status_t rv;

	/* First try to use the current default physical audio out
	 */
	if (fPhysicalAudioOut != -1) {
		media_node clone;
		if (fRoster->GetNodeFor(fPhysicalAudioOut,
				&clone) == B_OK) {
			if (clone.kind & B_TIME_SOURCE) {
				fTimeSource = clone.node;
				fRoster->StartTimeSource(clone,
					system_time() + 1000);
				fRoster->ReleaseNode(clone);
				TRACE("Default DAC timesource created!\n");
				return;
			}
			fRoster->ReleaseNode(clone);
		} else {
			TRACE("Default DAC is not a timesource!\n");
		}
	} else {
		TRACE("Default DAC node does not exist!\n");
	}

	/* Now try to find another physical audio out node
	 */
	input.type = B_MEDIA_RAW_AUDIO;
	count = MAX_NODE_INFOS;
	rv = fRoster->GetLiveNodes(&info[0], &count, &input, NULL, NULL,
		B_TIME_SOURCE | B_PHYSICAL_OUTPUT);
	if (rv == B_OK && count >= 1) {
		for (int i = 0; i < count; i++)
			printf("info[%d].name %s\n", i, info[i].name);

		for (int i = 0; i < count; i++) {
			// The BeOS R5 None Out node pretend to be a physical time source,
			// that is pretty dumb
			// skip the Null audio driver
			if (0 == strcmp(info[i].name, "None Out"))
				continue;
			// skip the Firewire audio driver
			if (0 != strstr(info[i].name, "DV Output"))
				continue;
			TRACE("Default DAC timesource \"%s\" created!\n", info[i].name);
			fTimeSource = info[i].node.node;
			fRoster->StartTimeSource(info[i].node,
				system_time() + 1000);
			return;
		}
	} else {
		TRACE("Couldn't find DAC timesource node\n");
	}

	/* XXX we might use other audio or video clock timesources
	 */
}


void
DefaultManager::_FindAudioMixer()
{
	live_node_info info;
	int32 count;
	status_t rv;

	if (fRoster == NULL)
		fRoster = BMediaRoster::Roster();

	count = 1;
	rv = fRoster->GetLiveNodes(&info, &count, NULL, NULL, NULL,
		B_BUFFER_PRODUCER | B_BUFFER_CONSUMER | B_SYSTEM_MIXER);
	if (rv != B_OK || count != 1) {
		TRACE("Couldn't find audio mixer node\n");
		return;
	}
	fAudioMixer = info.node.node;
	TRACE("Default audio mixer node created\n");
}


status_t
DefaultManager::_ConnectMixerToOutput()
{
	if (fPhysicalAudioOutFromMixer.node != media_node::null) {
		// Disconnect the old output. (The mixer should be in auto-stop mode,
		// and stop the output on its own.)
		// The old output may be gone already (its node released, which
		// disconnected it): that must not keep the mixer from the new one.
		status_t status = fRoster->Disconnect(fMixerToPhysicalAudioOut,
			fPhysicalAudioOutFromMixer);
		if (status != B_OK) {
			syslog(LOG_NOTICE, "media_server: disconnecting the mixer from the"
				" old output failed (%s); connecting it to the new one anyway\n",
				strerror(status));
		}

		fMixerToPhysicalAudioOut.node = media_node::null;
		fPhysicalAudioOutFromMixer.node = media_node::null;

		// Find and start the new timesource.
		_FindTimeSource();
	}

	media_node timesource, mixer, soundcard;
	media_input inputs[MAX_INPUT_INFOS];
	media_input input;
	media_output output;
	media_input newinput;
	media_output newoutput;
	media_format format;
	int32 count;

	if (fRoster == NULL)
		fRoster = BMediaRoster::Roster();

	status_t rv = fRoster->GetNodeFor(fPhysicalAudioOut, &soundcard);
	if (rv != B_OK) {
		TRACE("DefaultManager: failed to find soundcard (physical audio "
			"output)\n");
		return B_ERROR;
	}

	rv = fRoster->GetNodeFor(fAudioMixer, &mixer);
	if (rv != B_OK) {
		fRoster->ReleaseNode(soundcard);
		TRACE("DefaultManager: failed to find mixer\n");
		return B_ERROR;
	}

	// we now have the mixer and soundcard nodes,
	// find a free input/output and connect them

	fRoster->GetTimeSource(&timesource);
	fRoster->SetTimeSourceFor(soundcard.node, timesource.node);

	rv = fRoster->GetFreeOutputsFor(mixer, &output, 1, &count,
		B_MEDIA_RAW_AUDIO);
	if (rv != B_OK || count != 1) {
		TRACE("DefaultManager: can't find free mixer output\n");
		rv = B_ERROR;
		goto finish;
	}

	rv = fRoster->GetFreeInputsFor(soundcard, inputs, MAX_INPUT_INFOS, &count,
		B_MEDIA_RAW_AUDIO);
	if (rv != B_OK || count < 1) {
		TRACE("DefaultManager: can't find free soundcard inputs\n");
		rv = B_ERROR;
		goto finish;
	}

	// Without the chosen input among the free ones, this went on with the
	// last one it looked at -- for the FA-101 at 192 kHz, which has three
	// outputs where the other rates have five, its jacks 5/6. The first is
	// the one a device's main outputs are on.
	input = inputs[0];
	for (int32 i = 0; i < count; i++) {
		if (inputs[i].destination.id == fPhysicalAudioOutInputID) {
			input = inputs[i];
			break;
		}
	}

	for (int i = 0; i < 6; i++) {
		switch (i) {
			case 0:
				TRACE("DefaultManager: Trying connect in native format (1)\n");
				if (fRoster->GetFormatFor(input, &format) != B_OK) {
					ERROR("DefaultManager: GetFormatFor failed\n");
					continue;
				}
				// XXX BeOS R5 multiaudio node bug workaround
				if (format.u.raw_audio.channel_count == 1) {
					TRACE("##### WARNING! DefaultManager: ignored mono format\n");
					continue;
				}
				break;

			case 1:
				TRACE("DefaultManager: Trying connect in format 1\n");
				format.Clear();
				format.type = B_MEDIA_RAW_AUDIO;
				format.u.raw_audio.frame_rate = 44100;
				format.u.raw_audio.channel_count = 2;
				format.u.raw_audio.format = 0x2;
				break;

			case 2:
				TRACE("DefaultManager: Trying connect in format 2\n");
				format.Clear();
				format.type = B_MEDIA_RAW_AUDIO;
				format.u.raw_audio.frame_rate = 48000;
				format.u.raw_audio.channel_count = 2;
				format.u.raw_audio.format = 0x2;
				break;

			case 3:
				TRACE("DefaultManager: Trying connect in format 3\n");
				format.Clear();
				format.type = B_MEDIA_RAW_AUDIO;
				break;

			case 4:
				// BeOS R5 multiaudio node bug workaround
				TRACE("DefaultManager: Trying connect in native format (2)\n");
				if (fRoster->GetFormatFor(input, &format) != B_OK) {
					ERROR("DefaultManager: GetFormatFor failed\n");
					continue;
				}
				break;

			case 5:
				TRACE("DefaultManager: Trying connect in format 4\n");
				format.Clear();
				break;

		}
		rv = fRoster->Connect(output.source, input.destination, &format,
			&newoutput, &newinput);
		if (rv == B_OK)
			break;
	}
	if (rv != B_OK) {
		ERROR("DefaultManager: connect failed\n");
		goto finish;
	}

	fRoster->SetRunModeNode(mixer, BMediaNode::B_INCREASE_LATENCY);
	fRoster->SetRunModeNode(soundcard, BMediaNode::B_RECORDING);

	fRoster->PrerollNode(mixer);
	fRoster->PrerollNode(soundcard);

	{
		BTimeSource* ts = fRoster->MakeTimeSourceFor(mixer);
		bigtime_t startAt;
		if (ts == NULL) {
			rv = B_ERROR;
			goto finish;
		}

		startAt = ts->Now() + 50000;
		fRoster->StartNode(mixer, startAt);

		// The mixer will be in "auto-stop" mode, so it'll start the output on its own.
		ts->Release();
	}

	fMixerToPhysicalAudioOut = newoutput;
	fPhysicalAudioOutFromMixer = newinput;

finish:
	fRoster->ReleaseNode(mixer);
	fRoster->ReleaseNode(soundcard);
	fRoster->ReleaseNode(timesource);
	return rv;
}


void
DefaultManager::Dump()
{
}


void
DefaultManager::CleanupTeam(team_id team)
{
}
