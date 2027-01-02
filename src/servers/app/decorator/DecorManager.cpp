/*
 * Copyright (c) 2001-2020 Haiku, Inc. All right reserved.
 * Distributed under the terms of the MIT license.
 *
 * Author:
 *		DarkWyrm <bpmagic@columbus.rr.com>
 *		Clemens Zeidler <haiku@clemens-zeidler.de>
 *		Joseph Groover <looncraz@satx.rr.com>
 *		John Scipione <jscipione@gmail.com>
 */

#include "DecorManager.h"

#include <Autolock.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Message.h>
#include <Path.h>
#include <Rect.h>

#include <new>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <syslog.h>

#include <safemode_defs.h>
#include <syscalls.h>

#include "AppServer.h"
#include "Desktop.h"
#include "DesktopSettings.h"
#include "ServerConfig.h"
#include "SATDecorator.h"
#include "StyleDecorator.h"
#include "Window.h"

typedef float get_version(void);
typedef DecorAddOn* create_decor_addon(image_id id, const char* name);


/*!	Whether safe mode's "Disable user add-ons" is on, so that only the
	system's own decorators may be loaded.
*/
static bool
user_add_ons_disabled()
{
	char parameter[32];
	size_t parameterLength = sizeof(parameter);
	if (_kern_get_safemode_option(B_SAFEMODE_DISABLE_USER_ADD_ONS, parameter,
			&parameterLength) != B_OK) {
		return false;
	}

	return !strcasecmp(parameter, "enabled") || !strcasecmp(parameter, "on")
		|| !strcasecmp(parameter, "true") || !strcasecmp(parameter, "yes")
		|| !strcasecmp(parameter, "enable") || !strcmp(parameter, "1");
}


//!	Whether \a path is in the system's add-ons folder.
static bool
is_under_directory(const char* path, const char* directory)
{
	if (path == NULL || directory == NULL)
		return false;

	const size_t length = strlen(directory);
	return strncmp(path, directory, length) == 0 && path[length] == '/';
}


static bool
is_system_add_on(const char* path)
{
	BPath systemPath;
	if (find_directory(B_SYSTEM_ADDONS_DIRECTORY, &systemPath) != B_OK)
		return false;

	return is_under_directory(path, systemPath.Path());
}


static bool
is_allowed_decorator_path(const char* path)
{
	static const directory_which kDecoratorRoots[] = {
		B_SYSTEM_ADDONS_DIRECTORY,
		B_SYSTEM_NONPACKAGED_ADDONS_DIRECTORY,
		B_USER_ADDONS_DIRECTORY,
		B_USER_NONPACKAGED_ADDONS_DIRECTORY,
	};

	for (size_t i = 0;
			i < sizeof(kDecoratorRoots) / sizeof(kDecoratorRoots[0]); i++) {
		BPath dirPath;
		if (find_directory(kDecoratorRoots[i], &dirPath) != B_OK)
			continue;
		if (dirPath.Append("decorators") != B_OK)
			continue;
		if (is_under_directory(path, dirPath.Path()))
			return true;
	}

	return false;
}


// Globals
DecorManager gDecorManager;


DecorAddOn::DecorAddOn(image_id id, const char* name)
	:
	fImageID(id),
 	fName(name)
{
}


DecorAddOn::~DecorAddOn()
{
}


status_t
DecorAddOn::InitCheck() const
{
	return B_OK;
}


Decorator*
DecorAddOn::AllocateDecorator(Desktop* desktop, DrawingEngine* engine,
	BRect rect, const char* title, window_look look, uint32 flags)
{
	if (!desktop->LockSingleWindow())
		return NULL;

	DesktopSettings settings(desktop);
	Decorator* decorator;
	decorator = _AllocateDecorator(settings, rect, desktop);
	desktop->UnlockSingleWindow();
	if (!decorator)
		return NULL;

	decorator->UpdateColors(settings);

	if (decorator->AddTab(settings, title, look, flags) == NULL) {
		delete decorator;
		return NULL;
	}

	decorator->SetDrawingEngine(engine);
	return decorator;
}


WindowBehaviour*
DecorAddOn::AllocateWindowBehaviour(Window* window)
{
	return new (std::nothrow)SATWindowBehaviour(window,
		window->Desktop()->GetStackAndTile());
}


const DesktopListenerList&
DecorAddOn::GetDesktopListeners()
{
	return fDesktopListeners;
}


Decorator*
DecorAddOn::_AllocateDecorator(DesktopSettings& settings, BRect rect,
	Desktop* desktop)
{
	return new (std::nothrow)SATDecorator(settings, rect, desktop);
}


//	#pragma mark -


DecorManager::DecorManager()
	:
	fLock("decor manager"),
	fDefaultDecor(-1, "Default"),
	fCurrentDecor(&fDefaultDecor),
	fPreviewDecor(NULL),
	fPreviewWindow(NULL),
	fCurrentDecorPath("Default"),
	fGeneration(0)
{
	BAutolock locker(fLock);
	_LoadSettingsFromDisk();
}


DecorManager::~DecorManager()
{
}


Decorator*
DecorManager::AllocateDecorator(Window* window)
{
	// Create a new instance of the current decorator.
	// Ownership is that of the caller

	DecorAddOn* decor;
	{
		BAutolock locker(fLock);

		if (!fCurrentDecor) {
			// We should *never* be here. If we do, it's a bug.
			debugger("DecorManager::AllocateDecorator has a NULL decorator");
			return NULL;
		}

		decor = fCurrentDecor;

		// Are we previewing a specific decorator?
		if (window == fPreviewWindow) {
			if (fPreviewDecor != NULL)
				decor = fPreviewDecor;
			else
				fPreviewWindow = NULL;
		}
	}

	// The add-on stays loaded (see _LoadDecor()), so it can be used without
	// the lock; it locks the desktop, which must not happen while we hold
	// fLock.
	return decor->AllocateDecorator(window->Desktop(),
		window->GetDrawingEngine(), window->Frame(), window->Title(),
		window->Look(), window->Flags());
}


WindowBehaviour*
DecorManager::AllocateWindowBehaviour(Window* window)
{
	DecorAddOn* decor;
	{
		BAutolock locker(fLock);
		decor = fCurrentDecor;
	}

	if (!decor) {
		// We should *never* be here. If we do, it's a bug.
		debugger("DecorManager::AllocateDecorator has a NULL decorator");
		return NULL;
	}

	return decor->AllocateWindowBehaviour(window);
}


void
DecorManager::CleanupForWindow(Window* window)
{
	// Given window is being deleted, do any cleanup needed
	BAutolock locker(fLock);
	if (fPreviewWindow == window && window != NULL){
		fPreviewWindow = NULL;
		// the add-on stays loaded, as all of them do (see _LoadDecor())
		fPreviewDecor = NULL;
	}
}


status_t
DecorManager::PreviewDecorator(BString path, Window* window)
{
	// fLock is never held while a window reloads its decorator: that calls
	// back into AllocateDecorator() and locks the desktop.
	Window* oldPreviewWindow = NULL;
	{
		BAutolock locker(fLock);
		if (fPreviewWindow != NULL && fPreviewWindow != window) {
			// Reset other window to current decorator - only one can preview
			oldPreviewWindow = fPreviewWindow;
			fPreviewWindow = NULL;
		}
	}
	if (oldPreviewWindow != NULL)
		oldPreviewWindow->ReloadDecor();

	if (window == NULL)
		return B_BAD_VALUE;

	BRegion border;
	window->GetBorderRegion(&border);

	{
		BAutolock locker(fLock);

		status_t error = B_OK;
		DecorAddOn* decorPtr = _LoadDecor(path, error);
		if (decorPtr == NULL)
			return error == B_OK ? B_ERROR : error;

		fPreviewDecor = decorPtr;
		fPreviewWindow = window;
	}
	// After this call, the window has deleted its decorator.
	window->ReloadDecor();

	BRegion newBorder;
	window->GetBorderRegion(&newBorder);

	border.Include(&newBorder);
	window->Desktop()->RebuildAndRedrawAfterWindowChange(window, border);

	return B_OK;
}


const DesktopListenerList&
DecorManager::GetDesktopListeners()
{
	DecorAddOn* decor;
	{
		BAutolock locker(fLock);
		decor = fCurrentDecor;
	}
	// the add-on is never unloaded, so its list stays valid
	return decor->GetDesktopListeners();
}


//!	Returns a copy of the current decorator's path, taken under the lock.
BString
DecorManager::GetCurrentDecorator() const
{
	BAutolock locker(fLock);
	return BString(fCurrentDecorPath.String());
}


status_t
DecorManager::SetDecorator(BString path, Desktop* desktop)
{
	DecorAddOn* oldDecor;
	BString oldPath;
	{
		BAutolock locker(fLock);

		status_t error = B_OK;
		DecorAddOn* newDecor = _LoadDecor(path, error);
		if (newDecor == NULL)
			return error == B_OK ? B_ERROR : error;

		oldDecor = fCurrentDecor;
		oldPath = fCurrentDecorPath;

		fCurrentDecor = newDecor;
		fCurrentDecorPath = path.String();
		atomic_add((int32*)&fGeneration, 1);
	}

	// The desktop reloads the windows' decorators, which locks windows and
	// calls back into AllocateDecorator(): fLock must not be held here.
	if (desktop->ReloadDecor(oldDecor)) {
		// The old add-on stays loaded: a window that was being made, not
		// yet among the desktop's windows, may still be drawn by it until
		// it is added and given the new one.
		_SaveSettingsToDisk();
		return B_OK;
	}

	// TODO: unloading the newDecor and its image
	// problem is we don't know how many windows failed... or why they failed...
	syslog(LOG_WARNING,
		"app_server:DecorManager:SetDecorator:\"%s\" *partly* failed\n",
		path.String());

	BAutolock locker(fLock);
	if (fCurrentDecorPath == path) {
		// only go back if no one else changed it in the meantime
		fCurrentDecor = oldDecor;
		fCurrentDecorPath = oldPath;
		atomic_add((int32*)&fGeneration, 1);
	}
	return B_ERROR;
}


DecorAddOn*
DecorManager::_LoadDecor(BString _path, status_t& error )
{
	if (_path == "Default") {
		error = B_OK;
		return &fDefaultDecor;
	}

	BEntry entry(_path.String(), true);
	if (!entry.Exists()) {
		error = B_ENTRY_NOT_FOUND;
		return NULL;
	}

	BPath path(&entry);
	if (path.InitCheck() != B_OK || !is_allowed_decorator_path(path.Path())) {
		syslog(LOG_WARNING, "app_server: rejecting decorator outside "
			"decorators add-on directory: \"%s\"\n",
			path.InitCheck() == B_OK ? path.Path() : _path.String());
		error = B_NOT_ALLOWED;
		return NULL;
	}

	if (user_add_ons_disabled() && !is_system_add_on(path.Path())) {
		// a decorator can keep app_server from starting
		syslog(LOG_NOTICE, "app_server: safe mode: not loading decorator "
			"\"%s\"\n", path.Path());
		error = B_NOT_ALLOWED;
		return NULL;
	}

	// Loaded before, and the file hasn't changed since. Add-ons are never
	// unloaded: a window that was being made while the decorator changed may
	// still be drawn by the old one until it's added to the desktop.
	const BString key = _LoadedKey(_path);
	std::map<BString, DecorAddOn*>::iterator loaded = fLoaded.find(key);
	if (!key.IsEmpty() && loaded != fLoaded.end()) {
		error = B_OK;
		return loaded->second;
	}

	image_id image = load_add_on(path.Path());
	if (image < 0) {
		error = B_BAD_IMAGE_ID;
		return NULL;
	}

	char name[B_FILE_NAME_LENGTH];
	entry.GetName(name);

	DecorAddOn* newDecor;
	create_decor_addon*	createFunc;
	if (get_image_symbol(image, "instantiate_decor_addon", B_SYMBOL_TYPE_TEXT,
			(void**)&createFunc) == B_OK) {
		newDecor = createFunc(image, name);
	} else {
		// a style, which app_server's own engine draws through
		const decor_style* style = StyleDecorAddOn::StyleOf(image);
		if (style == NULL) {
			unload_add_on(image);
			error = B_MISSING_SYMBOL;
			return NULL;
		}
		newDecor = new(std::nothrow) StyleDecorAddOn(image, name, style);
	}
	if (newDecor == NULL || newDecor->InitCheck() != B_OK) {
		unload_add_on(image);
		error = B_ERROR;
		return NULL;
	}

	if (!key.IsEmpty())
		fLoaded[key] = newDecor;
	return newDecor;
}


//!	The add-on at \a path, as the file is now: its node and when it changed.
BString
DecorManager::_LoadedKey(const BString& path) const
{
	struct stat st;
	if (stat(path.String(), &st) != 0)
		return BString();
	BString key;
	key.SetToFormat("%" B_PRIdDEV ":%" B_PRIdINO ":%" B_PRIdTIME ":%s",
		st.st_dev, st.st_ino, st.st_mtime, path.String());
	return key;
}


static const char* kSettingsDir = "system/app_server";
static const char* kSettingsFile = "decorator_settings";


bool
DecorManager::_LoadSettingsFromDisk()
{
	// get the user settings directory
	BPath path;
	status_t error = find_directory(B_USER_SETTINGS_DIRECTORY, &path, true);
	if (error != B_OK)
		return false;

	path.Append(kSettingsDir);
	path.Append(kSettingsFile);
	BFile file(path.Path(), B_READ_ONLY);
	if (file.InitCheck() != B_OK)
		return false;

	BMessage settings;
	if (settings.Unflatten(&file) == B_OK) {
		BString itemPath;
		if (settings.FindString("decorator", &itemPath) == B_OK) {
			status_t error = B_OK;
			DecorAddOn* decor = _LoadDecor(itemPath, error);
			if (decor != NULL) {
				fCurrentDecor = decor;
				fCurrentDecorPath = itemPath;
				return true;
			} else {
				//TODO: do something with the reported error
			}
		}
	}

	return false;
}


bool
DecorManager::_SaveSettingsToDisk()
{
	// get the user settings directory
	BPath path;
	status_t error = find_directory(B_USER_SETTINGS_DIRECTORY, &path, true);
	if (error != B_OK)
		return false;

	path.Append(kSettingsDir);
	if (create_directory(path.Path(), 777) != B_OK)
		return false;

	path.Append(kSettingsFile);
	BFile file(path.Path(), B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK)
		return false;

	BMessage settings;
	if (settings.AddString("decorator", GetCurrentDecorator().String())
			!= B_OK)
		return false;
	if (settings.Flatten(&file) != B_OK)
		return false;

	return true;
}

