/*****************************************************************************/
// Haiku InputServer
//
// This is the InputServerMethod implementation
//
// This application and all source files used in its construction, except 
// where noted, are licensed under the MIT License, and have been written 
// and are:
//
// Copyright (c) 2002-2004 Haiku Project
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense, 
// and/or sell copies of the Software, and to permit persons to whom the 
// Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included 
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL 
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING 
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
// DEALINGS IN THE SOFTWARE.
/*****************************************************************************/

#include <Autolock.h>
#include <InputServerMethod.h>
#include <Menu.h>
#include <Messenger.h>
#include "InputServer.h"
#include "InputServerTypes.h"
#include "remote_icon.h"
/**
 *  Method: BInputServerMethod::BInputServerMethod()
 *   Descr: 
 */
BInputServerMethod::BInputServerMethod(const char *name,
                                       const uchar *icon)
{
	CALLED();
	fOwner = new _BMethodAddOn_(this, name, icon);
}


/**
 *  Method: BInputServerMethod::~BInputServerMethod()
 *   Descr: 
 */
BInputServerMethod::~BInputServerMethod()
{
	CALLED();
	delete fOwner;
}


/**
 *  Method: BInputServerMethod::MethodActivated()
 *   Descr: 
 */
status_t
BInputServerMethod::MethodActivated(bool active)
{
    return B_OK;
}


/**
 *  Method: BInputServerMethod::EnqueueMessage()
 *   Descr: 
 */
status_t
BInputServerMethod::EnqueueMessage(BMessage *message)
{
	return ((InputServer*)be_app)->EnqueueMethodMessage(message);
}


/**
 *  Method: BInputServerMethod::SetName()
 *   Descr: 
 */
status_t
BInputServerMethod::SetName(const char *name)
{
    return fOwner->SetName(name);
}


/**
 *  Method: BInputServerMethod::SetIcon()
 *   Descr: 
 */
status_t
BInputServerMethod::SetIcon(const uchar *icon)
{
    return fOwner->SetIcon(icon);
}


/**
 *  Method: BInputServerMethod::SetIcon()
 *   Descr: A vector icon, which is drawn at any size. NULL removes it.
 */
status_t
BInputServerMethod::SetIcon(const uint8 *data, size_t size)
{
    return fOwner->SetVectorIcon(data, size);
}


/**
 *  Method: BInputServerMethod::SetMenu()
 *   Descr: 
 */
status_t
BInputServerMethod::SetMenu(const BMenu *menu,
                            const BMessenger target)
{
    return fOwner->SetMenu(menu, target);
}


/**
 *  Method: BInputServerMethod::_ReservedInputServerMethod1()
 *   Descr: 
 */
void
BInputServerMethod::_ReservedInputServerMethod1()
{
}


/**
 *  Method: BInputServerMethod::_ReservedInputServerMethod2()
 *   Descr: 
 */
void
BInputServerMethod::_ReservedInputServerMethod2()
{
}


/**
 *  Method: BInputServerMethod::_ReservedInputServerMethod3()
 *   Descr: 
 */
void
BInputServerMethod::_ReservedInputServerMethod3()
{
}


/**
 *  Method: BInputServerMethod::_ReservedInputServerMethod4()
 *   Descr: 
 */
void
BInputServerMethod::_ReservedInputServerMethod4()
{
}


static int32 sNextMethodCookie = 1;


_BMethodAddOn_::_BMethodAddOn_(BInputServerMethod *method, const char *name,
	const uchar *icon)
	: fMethod(method),
	fIconLock("input method icon"),
	fVectorIcon(NULL),
	fVectorIconSize(0),
	fMenu(NULL),
	fCookie(sNextMethodCookie++)
{
	fName = strdup(name);
	if (icon != NULL)
		memcpy(fIcon, icon, 16*16*1);
	else
		memset(fIcon, 0x1d, 16*16*1);
}


_BMethodAddOn_::~_BMethodAddOn_()
{
	free(fName);
	free(fVectorIcon);
	delete fMenu;
}


status_t
_BMethodAddOn_::SetName(const char* name)
{
	CALLED();
	if (fName)
		free(fName);
	if (name)
		fName = strdup(name);

	BMessage msg(IS_UPDATE_NAME);
	msg.AddInt32("cookie", fCookie);
	msg.AddString("name", name);
	if (((InputServer*)be_app)->MethodReplicant())
		return ((InputServer*)be_app)->MethodReplicant()->SendMessage(&msg);
	else
		return B_ERROR;
}


status_t
_BMethodAddOn_::SetIcon(const uchar* icon)
{	
	CALLED();

	BMessage msg(IS_UPDATE_ICON);
	msg.AddInt32("cookie", fCookie);
	{
		BAutolock _(fIconLock);

		if (icon != NULL)
			memcpy(fIcon, icon, 16*16*1);
		else
			memset(fIcon, 0x1d, 16*16*1);

		// the icon set last is the one shown
		free(fVectorIcon);
		fVectorIcon = NULL;
		fVectorIconSize = 0;

		msg.AddData("icon", B_RAW_TYPE, fIcon, 16*16*1);
	}

	if (((InputServer*)be_app)->MethodReplicant())
		return ((InputServer*)be_app)->MethodReplicant()->SendMessage(&msg);
	else
		return B_ERROR;
}


/*!	A vector icon is drawn at any size; the 16x16 icon stays as the fallback.
*/
status_t
_BMethodAddOn_::SetVectorIcon(const uint8* data, size_t size)
{
	uint8* copy = NULL;
	if (data != NULL && size > 0) {
		copy = (uint8*)malloc(size);
		if (copy == NULL)
			return B_NO_MEMORY;
		memcpy(copy, data, size);
	} else
		size = 0;

	BMessage msg(IS_UPDATE_ICON);
	msg.AddInt32("cookie", fCookie);
	{
		BAutolock _(fIconLock);

		free(fVectorIcon);
		fVectorIcon = copy;
		fVectorIconSize = size;

		msg.AddData("icon", B_RAW_TYPE, fIcon, sizeof(fIcon));
		if (fVectorIcon != NULL) {
			msg.AddData("vector icon", B_VECTOR_ICON_TYPE, fVectorIcon,
				fVectorIconSize);
		}
	}

	if (((InputServer*)be_app)->MethodReplicant() == NULL)
		return B_OK;

	return ((InputServer*)be_app)->MethodReplicant()->SendMessage(&msg);
}


status_t
_BMethodAddOn_::SetMenu(const BMenu *menu, const BMessenger &messenger)
{
	CALLED();

	// Archive the menu here, on the method's own thread; AddMethod() runs
	// on the add-on manager thread and only uses the archive.
	BMessage menuMsg;
	if (menu)
		menu->Archive(&menuMsg);

	BMessage msg(IS_UPDATE_MENU);
	msg.AddInt32("cookie", fCookie);
	{
		BAutolock _(fIconLock);

		fMenu = menu;
		fMenuArchive = menuMsg;
		fMessenger = messenger;
	}
	msg.AddMessage("menu", &menuMsg);
	msg.AddMessenger("target", messenger);
	if (((InputServer*)be_app)->MethodReplicant())
		return ((InputServer*)be_app)->MethodReplicant()->SendMessage(&msg);
	else
		return B_ERROR;
}


status_t
_BMethodAddOn_::MethodActivated(bool activate)
{
	CALLED();
	if (fMethod) {
		PRINT(("%s cookie %" B_PRId32 "\n", __PRETTY_FUNCTION__, fCookie));
		if (activate && ((InputServer*)be_app)->MethodReplicant()) {
			BMessage msg(IS_UPDATE_METHOD);
        		msg.AddInt32("cookie", fCookie);
                	((InputServer*)be_app)->MethodReplicant()->SendMessage(&msg);
		}
		return fMethod->MethodActivated(activate);
	}
	return B_ERROR;
}


status_t
_BMethodAddOn_::AddMethod()
{
	PRINT(("%s cookie %" B_PRId32 "\n", __PRETTY_FUNCTION__, fCookie));
	BMessage msg(IS_ADD_METHOD);
	msg.AddInt32("cookie", fCookie);
	msg.AddString("name", fName);
	{
		BAutolock _(fIconLock);

		msg.AddData("icon", B_RAW_TYPE, fIcon, 16*16*1);
		if (fVectorIcon != NULL) {
			msg.AddData("vector icon", B_VECTOR_ICON_TYPE, fVectorIcon,
				fVectorIconSize);
		}

		msg.AddMessage("menu", &fMenuArchive);
		msg.AddMessenger("target", fMessenger);
	}
	if (((InputServer*)be_app)->MethodReplicant())
		return ((InputServer*)be_app)->MethodReplicant()->SendMessage(&msg);
	else
		return B_ERROR;
}


KeymapMethod::KeymapMethod()
        : BInputServerMethod("Roman", kRemoteBits)
{

}


KeymapMethod::~KeymapMethod()
{

}

