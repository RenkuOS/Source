/*
 * Copyright 2004-2015 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Alexander von Gluck, kallisti5@unixzen.com
 *		John Scipione, jscipione@gmail.com
 */
#ifndef INTERFACE_ADDRESS_VIEW_H
#define INTERFACE_ADDRESS_VIEW_H


#include <GroupView.h>
#include <NetworkInterface.h>
#include <NetworkSettings.h>
#include <NetworkSettingsAddOn.h>
#include <String.h>


class BButton;
class BMenuField;
class BMessage;
class BPopUpMenu;
class BRect;
class BTextControl;
class IPAddressControl;


using namespace BNetworkKit;


class InterfaceAddressView : public BGroupView {
public:
								InterfaceAddressView(int family,
									const char* interface,
									BNetworkSettings& settings);
	virtual						~InterfaceAddressView();

	virtual void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage* message);

			status_t			Revert();
			bool				IsRevertable() const;

			void				ConfigurationUpdated(const BMessage& message);

private:
			void				_EnableFields(bool enable);
			void				_UpdateFields();
			void				_SetModeField(uint32 mode);
			bool				_HasUnsavedEdits() const;
			void				_RememberFields();
			void				_UpdateSettings();
			bool				_IsAutomaticByDefault(int family) const;
			BNetworkInterfaceAddressSettings
								_SavedAddress() const;
			status_t			_SaveAddress(
									const BNetworkInterfaceAddressSettings&
										address);
			uint32				_Mode() const;
			bool				_ValidateStaticFields();

			void				_ConfigureAddress(
									BNetworkInterfaceAddressSettings& address);
			void				_SetAddress(BNetworkAddress& address,
									const char* text);

private:
			int					fFamily;
			BNetworkInterface	fInterface;
			BNetworkSettings&	fSettings;
			uint32				fLastMode;

			// What the fields contained when they were last filled in or saved
			uint32				fKnownMode;
			BString				fKnownAddress;
			BString				fKnownNetmask;
			BString				fKnownGateway;

			BNetworkInterfaceAddressSettings
								fOriginalAddress;

			BPopUpMenu*			fModePopUpMenu;
			BMenuField*			fModeField;
			IPAddressControl*	fAddressField;
			IPAddressControl*	fNetmaskField;
			IPAddressControl*	fGatewayField;
			BButton*			fApplyButton;
};


#endif // INTERFACE_ADDRESS_VIEW_H
