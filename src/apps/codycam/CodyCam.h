/*
 * Copyright 1998-1999 Be, Inc. All Rights Reserved.
 * Copyright 2003-2019 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef CODYCAM_H
#define CODYCAM_H


#include <string.h>

#include <Application.h>
#include <Box.h>
#include <Button.h>
#include <GroupView.h>
#include <Catalog.h>
#include <CheckBox.h>
#include <Locale.h>
#include <Menu.h>
#include <MenuField.h>
#include <StringView.h>
#include <TextControl.h>
#include <String.h>
#include <Window.h>

#include "Settings.h"
#include "VideoConsumer.h"


class BDiscreteParameter;
class BMessageRunner;
class WebStreamServer;
class BMediaRoster;
class BParameterWeb;


enum {
	msg_filename	= 'file',

	msg_rate_changed = 'rate',

	msg_translate	= 'tran',

	msg_upl_client	= 'ucli',
	msg_server		= 'srvr',
	msg_login		= 'lgin',
	msg_password	= 'pswd',
	msg_directory	= 'drct',
	msg_passiveftp	= 'pasv',
	msg_pswrd_text	= 'pstx',

	msg_capture_now	= 'capn',

	msg_start		= 'strt',
	msg_stop		= 'stop',

	msg_setup		= 'setp',
	msg_video		= 'vdeo',

	msg_control_win = 'ctlw',

	msg_retry		= 'rtry',
	msg_camera		= 'came',
	msg_resolution	= 'reso',
	msg_photo_size	= 'psiz',
	msg_web_status	= 'webu',
	msg_web_secure	= 'webh',
	msg_media_prefs	= 'mprf'
};


struct capture_rate {
	const char* name;
	time_t		seconds;
};


// NOTE: These are translated once the app catalog is loaded.
capture_rate kCaptureRates[] = {
	{"Every 15 seconds", 15 },
	{"Every 30 seconds", 30 },
	{"Every minute", 60 },
	{"Every 5 minutes", 5 * 60 },
	{"Every 10 minutes", 10 * 60 },
	{"Every 15 minutes", 15 * 60 },
	{"Every 30 minutes", 30 * 60 },
	{"Every hour", 60 * 60 },
	{"Every 2 hours", 2 * 60 * 60 },
	{"Every 4 hours", 4 * 60 * 60 },
	{"Every 8 hours", 8 * 60 * 60 },
	{"Every 24 hours", 24 * 60 * 60 },
	{"Never", 0 }
};


const int32 kCaptureRatesCount = sizeof(kCaptureRates) / sizeof(capture_rate);


struct photo_size {
	const char*	name;
	int32		width;
		// 0 for the size of the camera
};

photo_size kPhotoSizes[] = {
	// NOTE: These are translated once the app catalog is loaded.
	{"Like the camera", 0 },
	{"1280 pixels wide", 1280 },
	{"640 pixels wide", 640 },
	{"320 pixels wide", 320 }
};

const int32 kPhotoSizesCount = sizeof(kPhotoSizes) / sizeof(photo_size);


const char* kUploadClients[] = {
	// NOTE: These are translated once the app catalog is loaded.
	"FTP",
	"SFTP",
	"Local",
	"Web stream"
};

// the index of the clients that do not upload
const int32 kLocalClient = 2;
const int32 kWebStreamClient = 3;


const int32 kUploadClientsCount = sizeof(kUploadClients) / sizeof(char*);

class VideoWindow;
class ControlWindow;

class CodyCam : public BApplication {
public:
							CodyCam();
	virtual					~CodyCam();

			void			ReadyToRun();
	virtual	bool			QuitRequested();
	virtual	void			MessageReceived(BMessage* message);

private:
			status_t		_SetUpNodes();
			void			_TearDownNodes();
			void			_ConnectCamera();
			status_t		_FindCamera(media_node& node);
			int32			_ListCameras(live_node_info* cameras,
								int32 capacity);
			void			_UpdateCameraMenu();
			BDiscreteParameter* _FindResolution(BParameterWeb* web);
			void			_UpdateResolutionMenu();
			void			_SetResolution(int32 value);

			BMediaRoster*	fMediaRoster;
			media_node		fTimeSourceNode;
			media_node		fProducerNode;
			VideoConsumer*	fVideoConsumer;
			media_output	fProducerOut;
			media_input		fConsumerIn;
			bool			fConnected;
			VideoWindow*	fWindow;
			port_id			fPort;
			ControlWindow*	fVideoControlWindow;
			WebStreamServer*	fStreamServer;
};


class VideoWindow : public BWindow {
public:
							VideoWindow(const char* title,
								window_type type, uint32 flags,
								port_id* consumerport,
								WebStreamServer* streamServer);
							~VideoWindow();

	virtual	bool			QuitRequested();
	virtual	void			MessageReceived(BMessage* message);

			void			ApplyControls();

			BView*			VideoView();
			BStringView*	StatusLine();
			void			SetVideoEnabled(bool enabled);
			void			SetCameras(const BMessage& names,
								const char* current);
			const char*		CameraName() const;
			void			SetResolutions(const BMessage& sizes,
								int32 current);
			void			ShowVideo();

			void			ErrorAlert(const char*, status_t);

private:
			void			_BuildCaptureControls();

			void			_SetUpSettings(const char* filename,
								const char* dirname);
			void			_UploadClientChanged();
			void			_UpdateWebStream();
			void			_ShowWebStatus();
			void			_QuitSettings();

private:
			media_node*		fProducer;
			port_id*		fPortPtr;

			BView*			fVideoView;
			BTextView*		fErrorView;
			BGroupView*		fErrorGroup;

			BTextControl*	fFileName;
			BBox*			fCaptureSetupBox;
			BMenu*			fCaptureRateMenu;
			BMenuField*		fCaptureRateSelector;
			BMenu*			fPhotoSizeMenu;
			BMenuField*		fPhotoSizeSelector;
			BMenu*			fImageFormatMenu;
			BMenuField*		fImageFormatSelector;
			BMenu*			fUploadClientMenu;
			BMenuField*		fUploadClientSelector;
			BBox*			fFtpSetupBox;
			BTextControl*	fServerName;
			BTextControl*	fLoginId;
			BTextControl*	fPassword;
			BTextControl*	fDirectory;
			BCheckBox*		fPassiveFtp;
			BButton*		fCaptureNowButton;
			WebStreamServer*	fStreamServer;
			BMessageRunner*	fWebStatusRunner;
			BString			fWebAddress;
			BBox*			fStatusBox;
			BStringView*	fStatusLine;

			ftp_msg_info	fFtpInfo;

			Settings*		fSettings;

			BMenu* 			fMenu;
			BMenu*			fCameraMenu;
			BMenu*			fResolutionMenu;

			StringValueSetting*		fServerSetting;
			StringValueSetting*		fLoginSetting;
			StringValueSetting*		fPasswordSetting;
			StringValueSetting*		fDirectorySetting;
			StringValueSetting*		fLocalDirectorySetting;
			BString					fLocalDirectoryDefault;
			bool					fDirectoryIsLocal;
			bool					fDirectoryIsPort;
			BCheckBox*				fWebSecure;
			BooleanValueSetting*	fWebSecureSetting;
			BooleanValueSetting*	fPassiveFtpSetting;
			ScalarValueSetting*		fWebPortSetting;
			StringValueSetting*		fFilenameSetting;
			StringValueSetting*		fImageFormatSettings;
			StringValueSetting*		fCameraSetting;

			EnumeratedStringValueSetting*	fUploadClientSetting;
			EnumeratedStringValueSetting*	fCaptureRateSetting;
			EnumeratedStringValueSetting*	fPhotoSizeSetting;
};


class ControlWindow : public BWindow {
public:
							ControlWindow(BView* controls,
								media_node node);
			void			MessageReceived(BMessage* message);
			bool			QuitRequested();

private:
			void			_FitToControls();

			BView*			fView;
			media_node		fNode;
};

#endif	// CODYCAM_H
