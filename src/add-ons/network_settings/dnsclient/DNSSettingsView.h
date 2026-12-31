/*
 * Copyright 2014-2015 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 */
#ifndef DNS_SETTINGS_VIEW_H
#define DNS_SETTINGS_VIEW_H


#include <NetworkSettingsAddOn.h>
#include <String.h>
#include <View.h>


using namespace BNetworkKit;

class BButton;
class BListView;
class BPopUpMenu;
class BTextControl;
class IPAddressControl;


class DNSSettingsView : public BView {
public:
								DNSSettingsView(BNetworkSettingsItem* item);
								~DNSSettingsView();

			status_t			Revert();
			bool				IsRevertable() const;

	virtual	void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage* message);

private:
			void				_Load();
			void				_Apply();
			status_t			_Write(const BString& text);
			status_t			_UpdateResolver();
			void				_AddServer();
			bool				_IsStatic() const;
			void				_UpdateControls();
			void				_ShowError(const char* text);
			void				_ShowSaveError(status_t status);

private:
			BNetworkSettingsItem*
								fItem;
			BPopUpMenu*			fModePopUpMenu;
			BListView*			fServerListView;
			BString				fOriginalText;
			bool				fApplied;
			IPAddressControl*	fTextControl;
			BTextControl*		fDomain;

			BButton*			fAddButton;
			BButton*			fRemoveButton;
			BButton*			fUpButton;
			BButton*			fDownButton;
			BButton*			fApplyButton;
};


#endif // DNS_SETTINGS_VIEW_H
