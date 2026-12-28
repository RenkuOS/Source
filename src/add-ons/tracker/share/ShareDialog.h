/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */
#ifndef SHARE_DIALOG_H
#define SHARE_DIALOG_H


#include <Window.h>

#include <String.h>


class BCheckBox;
class BTextControl;
class BRadioButton;


// ShareDialog is the share-configuration window for one folder: the
// GNOME Files "Share..." equivalent. It reads and writes share
// definitions through BShareRegistry only -- it knows nothing about
// the server, and the server knows nothing about it, which is the
// point of the registry being the wire contract.
class ShareDialog : public BWindow {
public:
								ShareDialog(const char* folderPath,
									const char* folderName);
	virtual						~ShareDialog();

	virtual	void				MessageReceived(BMessage* message);

private:
			void				_LoadState();
			status_t			_Apply(BString& errorMessage);

			BString				fFolderPath;
			BCheckBox*			fSharedBox;
			BTextControl*		fNameControl;
			BTextControl*		fCommentControl;
			BCheckBox*			fWriteBox;
			BCheckBox*			fGuestBox;
};


#endif // SHARE_DIALOG_H
