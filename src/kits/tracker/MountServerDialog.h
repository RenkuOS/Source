/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#ifndef _MOUNT_SERVER_DIALOG_H
#define _MOUNT_SERVER_DIALOG_H


#include <Window.h>


class BTextControl;


namespace BPrivate {

class MountServerDialog : public BWindow {
public:
								MountServerDialog();

	virtual	void				MessageReceived(BMessage* message);

private:
			void				_Mount();
			void				_UpdateMountPoint();

			BTextControl*		fServer;
			BTextControl*		fShare;
			BTextControl*		fUser;
			BTextControl*		fPassword;
			BTextControl*		fMountPoint;
			bool				fMountPointAuto;
			bool				fSettingMountPoint;
};

} // namespace BPrivate

using namespace BPrivate;


#endif	// _MOUNT_SERVER_DIALOG_H
