/*
 Touchpad sensitivity filter
 Most windows/mac/etc laptops have a sensitivity filter/mechanism
 which protects the user from accidently rubbing the
 touchpad while typing and thus deleting text or moving
 the cursor to a new insertion point. I've been grousing
 about this to myself for months, and finally decided to
 write something for BeOS which other people might benefit
 from.

 Just an input_server add_on. I wrote it in < hour. Works on
 my inspiron 3500, but I imagine it would work fine on any BeOS
 machine. Not that desktops would benefit. Compiled under 4.5.2

 Do what you want with it. Enjoy.

 --Shamyl Zakariya
 --March 22 2000
 --zakariya@earthlink.net

 Note:
 reads Touchpad_settings file in home/config/settings .
 padblocker_threshold value represents the delay between the last
 B_KEY_UP message and when the filter will allow
 a B_MOUSE_DOWN message. Eg, if less than _threshold has
 transpired between a B_KEY_DOWN and a B_MOUSE_DOWN, the mouse
 down event will be skipped, cast into oblivion.

 Kudos to the people at Be for making this kind of thing
 so damnably easy to do. Bravo!

 And a hearty thanks to Magnus Landahl for his superb
 debug console, without which I wouldn't have ever known if
 this damn thing worked at all.

*/


#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <input/touchpad_settings.h>
#include <Debug.h>
#include <List.h>
#include <Message.h>
#include <OS.h>
#include <StorageKit.h>

#include <add-ons/input_server/InputServerDevice.h>
#include <add-ons/input_server/InputServerFilter.h>

#if DEBUG
#	define LOG(text...) PRINT((text))
#else
#	define LOG(text...)
#endif

//#define Z_DEBUG 1


#if Z_DEBUG
#include <BeDC.h>
#endif

extern "C" _EXPORT BInputServerFilter* instantiate_input_filter();

class PadBlocker : public BInputServerFilter
{
	public:
		PadBlocker();
		virtual ~PadBlocker();
		virtual	filter_result Filter(BMessage *message, BList *outList);

	private:
		bigtime_t 			_lastKeyUp; //timestamp of last B_KEY_DOWN
		bigtime_t 			_threshold;
		uint32				_previousButtons;
		uint32				_blockedButtons;
		status_t			GetSettingsPath(BPath& path);
};


status_t
PadBlocker::GetSettingsPath(BPath &path)
{
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	if (status < B_OK)
		return status;

	return path.Append(TOUCHPAD_SETTINGS_FILE);
}


PadBlocker::PadBlocker()
{
	_lastKeyUp = 0;
	_threshold = 300; //~one third of a second?
	_previousButtons = 0;
	_blockedButtons = 0;

	touchpad_settings settings;

	#if Z_DEBUG
	BeDC dc("PadBlocker");
	#endif
	BPath path;
	status_t status = GetSettingsPath(path);
	if (status == B_OK) {
		BFile settingsFile(path.Path(), B_READ_ONLY);
		status = settingsFile.InitCheck();
		if (status == B_OK) {
			BMessage settingsMsg;
			status = settingsMsg.Unflatten(&settingsFile);
			if (status != B_OK) {
				off_t size;
				settingsFile.Seek(0, SEEK_SET);
				if (settingsFile.GetSize(&size) == B_OK && size == 28) {
					if (settingsFile.Read(&settings, 20) != 20) {
						LOG("failed to load old settings\n");
						status = B_ERROR;
					} else
						status = B_OK;
				} else {
					LOG("failed to load settings\n");
					status = B_ERROR;
				}
			} else
				settingsMsg.FindInt16("padblocker_threshold",
					(int16*)&settings.padblocker_threshold);
		}
	}

	//load settings file

	if (status == B_OK)
	{
		#if Z_DEBUG
		dc.SendMessage("Settings file Exists");
		#endif
		_threshold = settings.padblocker_threshold;
	}



	_threshold *= 1000; //I'd rather keep the number in the file in thousandths

	#ifdef Z_DEBUG
	dc.SendInt(_threshold, "Touchpad threshold.");
	#endif
}


PadBlocker::~PadBlocker()
{
}


filter_result PadBlocker::Filter(BMessage *message, BList *outList)
{
	filter_result res = B_DISPATCH_MESSAGE;

	switch (message->what)
	{
		case B_KEY_UP: case B_KEY_DOWN:
		{
			if (!message->HasInt32("be:key_repeat"))
				_lastKeyUp = system_time();	//update timestamp
			break;
		}

		case B_MOUSE_DOWN:
		{
			int32 device;
			// only block touchpad devices
			if (message->FindInt32("be:device_subtype", &device) != B_OK
				|| device != B_TOUCHPAD_POINTING_DEVICE)
				break;

			int32 buttons = 0;
			message->FindInt32("buttons", &buttons);
			uint32 current = (uint32)buttons;
			uint32 newlyPressed = current & ~_previousButtons;
			_previousButtons = current;

			// do nothing if disabled
			if (_threshold == 0)
				break;

			bigtime_t now = system_time();
			// if less than the threshold has passed, tell input server
			// to ignore this message and record which button(s) were blocked
			if ((now - _lastKeyUp) < _threshold) {
				_blockedButtons |= newlyPressed != 0 ? newlyPressed : current;
				res = B_SKIP_MESSAGE;
			} else if (_blockedButtons != 0) {
				message->ReplaceInt32("buttons",
					(int32)(current & ~_blockedButtons));
			}
			break;
		}

		case B_MOUSE_UP:
		{
			int32 device;
			if (message->FindInt32("be:device_subtype", &device) != B_OK
				|| device != B_TOUCHPAD_POINTING_DEVICE)
				break;

			int32 buttons = 0;
			message->FindInt32("buttons", &buttons);
			uint32 current = (uint32)buttons;
			uint32 newlyReleased = _previousButtons & ~current;
			_previousButtons = current;

			if (_blockedButtons == 0)
				break;

			uint32 unblockedReleased = newlyReleased & ~_blockedButtons;
			_blockedButtons &= current;

			if (unblockedReleased == 0 && newlyReleased != 0) {
				res = B_SKIP_MESSAGE;
			} else if (_blockedButtons != 0) {
				message->ReplaceInt32("buttons",
					(int32)(current & ~_blockedButtons));
			}
			break;
		}

		case B_MOUSE_MOVED:
		{
			int32 device;
			if (_threshold == 0)
				break;

			if (message->FindInt32("be:device_subtype", &device) != B_OK
				|| device != B_TOUCHPAD_POINTING_DEVICE)
				break;

			// Suppress accidental palm brushes while typing, but never
			// interrupt an active unblocked button drag.
			int32 buttons = 0;
			message->FindInt32("buttons", &buttons);
			uint32 effectiveButtons = (uint32)buttons & ~_blockedButtons;
			if (effectiveButtons != 0) {
				if (_blockedButtons != 0)
					message->ReplaceInt32("buttons", (int32)effectiveButtons);
				break;
			}

			bigtime_t now = system_time();
			if ((now - _lastKeyUp) < _threshold)
				res = B_SKIP_MESSAGE;
			else if (_blockedButtons != 0)
				message->ReplaceInt32("buttons", 0);
			break;
		}

		default:
		{
			//we don't want to mess with anybody else
			break;
		}
	}

	#if Z_DEBUG
	if (res == B_SKIP_MESSAGE)
	{
		BeDC dc("PadBlocker");
		dc.SendMessage("Skipping mouse down event");
	}
	#endif

	return (res);
}


//*************************************************************************
//Exported instantiator

BInputServerFilter* instantiate_input_filter()
{
	return new (std::nothrow) PadBlocker();
}
