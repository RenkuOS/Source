/*
 * Copyright 1998-1999 Be, Inc. All Rights Reserved.
 * Copyright 2003-2019 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "CodyCam.h"
#include "WebStreamServer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <FindDirectory.h>
#include <LayoutBuilder.h>
#include <MediaDefs.h>
#include <MediaNode.h>
#include <MediaRoster.h>
#include <MediaTheme.h>
#include <ParameterWeb.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <NetworkAddress.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <Path.h>
#include <PopUpMenu.h>
#include <Roster.h>
#include <scheduler.h>
#include <Screen.h>
#include <StringFormat.h>
#include <TabView.h>
#include <TextControl.h>
#include <TimeSource.h>
#include <TranslationUtils.h>
#include <TranslatorFormats.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "CodyCam"

#define VIDEO_SIZE_X 320
#define VIDEO_SIZE_Y 240

#define WINDOW_SIZE_X (VIDEO_SIZE_X + 80)
#define WINDOW_SIZE_Y (VIDEO_SIZE_Y + 230)

#define WINDOW_OFFSET_X 28
#define WINDOW_OFFSET_Y 28

#define	CALL		printf
#define ERROR		printf
#define FTPINFO		printf
#define	INFO		printf


// Utility functions

namespace {

// functions for EnumeratedStringValueSettings

const char*
CaptureRateAt(int32 i)
{
	return (i >= 0 && i < kCaptureRatesCount) ? kCaptureRates[i].name : NULL;
}


const char*
PhotoSizeAt(int32 i)
{
	return (i >= 0 && i < kPhotoSizesCount) ? kPhotoSizes[i].name : NULL;
}


const char*
UploadClientAt(int32 i)
{
	return (i >= 0 && i < kUploadClientsCount) ? kUploadClients[i] : NULL;
}


}; // end anonymous namespace



//	#pragma mark -


CodyCam::CodyCam()
	:
	BApplication("application/x-vnd.Haiku-CodyCam"),
	fMediaRoster(NULL),
	fVideoConsumer(NULL),
	fConnected(false),
	fWindow(NULL),
	fPort(0),
	fVideoControlWindow(NULL),
	fStreamServer(new WebStreamServer)
{
	int32 index = 0;
	kCaptureRates[index++].name = B_TRANSLATE("Every 15 seconds");
	kCaptureRates[index++].name = B_TRANSLATE("Every 30 seconds");
	kCaptureRates[index++].name = B_TRANSLATE("Every minute");
	kCaptureRates[index++].name = B_TRANSLATE("Every 5 minutes");
	kCaptureRates[index++].name = B_TRANSLATE("Every 10 minutes");
	kCaptureRates[index++].name = B_TRANSLATE("Every 15 minutes");
	kCaptureRates[index++].name = B_TRANSLATE("Every 30 minutes");
	kCaptureRates[index++].name = B_TRANSLATE("Every hour");
	kCaptureRates[index++].name = B_TRANSLATE("Every 2 hours");
	kCaptureRates[index++].name = B_TRANSLATE("Every 4 hours");
	kCaptureRates[index++].name = B_TRANSLATE("Every 8 hours");
	kCaptureRates[index++].name = B_TRANSLATE("Every 24 hours");
	kCaptureRates[index++].name = B_TRANSLATE("Never");

	index = 0;
	kPhotoSizes[index++].name = B_TRANSLATE("Like the camera");
	kPhotoSizes[index++].name = B_TRANSLATE("1280 pixels wide");
	kPhotoSizes[index++].name = B_TRANSLATE("640 pixels wide");
	kPhotoSizes[index++].name = B_TRANSLATE("320 pixels wide");

	index = 0;
	kUploadClients[index++] = B_TRANSLATE("FTP");
	kUploadClients[index++] = B_TRANSLATE("SFTP");
	kUploadClients[index++] = B_TRANSLATE("Local");
	kUploadClients[index++] = B_TRANSLATE("Web stream");

	BPath homeDir;
	if (find_directory(B_USER_DIRECTORY, &homeDir) != B_OK)
		homeDir.SetTo("/boot/home");

	chdir(homeDir.Path());
}


CodyCam::~CodyCam()
{
	CALL("CodyCam::~CodyCam\n");

	// release the video consumer node
	// the consumer node cleans up the window
	if (fVideoConsumer) {
		fVideoConsumer->Release();
		fVideoConsumer = NULL;
	}

	// The server is not deleted: a consumer that is still going away may
	// look at it. It is stopped, and goes with the application.
	fStreamServer->Stop();

	CALL("CodyCam::~CodyCam - EXIT\n");
}


void
CodyCam::ReadyToRun()
{
	fWindow = new VideoWindow(
		(const char*) B_TRANSLATE_SYSTEM_NAME("CodyCam"), B_TITLED_WINDOW,
		B_NOT_ZOOMABLE | B_NOT_V_RESIZABLE
		| B_AUTO_UPDATE_SIZE_LIMITS, &fPort, fStreamServer);

	_ConnectCamera();
}


/*!	Connects the camera to the window, showing the video or what went
	wrong, and enables the controls that need a camera accordingly.
*/
void
CodyCam::_ConnectCamera()
{
	bool connected = _SetUpNodes() == B_OK;
	if (connected)
		fWindow->ShowVideo();
	fWindow->SetVideoEnabled(connected);
	_UpdateCameraMenu();
	_UpdateResolutionMenu();

	// the new video consumer starts with no settings
	fWindow->ApplyControls();
}


bool
CodyCam::QuitRequested()
{
	_TearDownNodes();
	snooze(100000);

	if (fWindow != NULL && fWindow->Lock()) {
		fWindow->Quit();
		fWindow = NULL;
	}

	return true;
}


void
CodyCam::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case msg_start:
		{
			BTimeSource* timeSource = fMediaRoster->MakeTimeSourceFor(
				fTimeSourceNode);
			bigtime_t real = BTimeSource::RealTime();
			bigtime_t perf = timeSource->PerformanceTimeFor(real) + 10000;
			status_t status = fMediaRoster->StartNode(fProducerNode, perf);
			if (status != B_OK)
				ERROR("error starting producer!");
			timeSource->Release();
			break;
		}

		case msg_stop:
			fMediaRoster->StopNode(fProducerNode, 0, true);
			break;

		case msg_video:
		{
			if (fVideoControlWindow) {
				fVideoControlWindow->Activate();
				break;
			}
			BParameterWeb* web = NULL;
			BView* view = NULL;
			media_node node = fProducerNode;
			status_t err = fMediaRoster->GetParameterWebFor(node, &web);
			if (err >= B_OK && web != NULL) {
				view = BMediaTheme::ViewFor(web);
				view->SetResizingMode(B_FOLLOW_ALL_SIDES);
				fVideoControlWindow = new ControlWindow(view, node);
				fMediaRoster->StartWatching(BMessenger(NULL,
					fVideoControlWindow), node,	B_MEDIA_WEB_CHANGED);
				fVideoControlWindow->Show();
			}
			break;
		}

		case msg_control_win:
			// our control window is being asked to go away
			// set our pointer to NULL
			fVideoControlWindow = NULL;
			break;

		case msg_resolution:
		{
			int32 value;
			if (message->FindInt32("value", &value) == B_OK)
				_SetResolution(value);
			break;
		}

		case msg_retry:
			if (fVideoControlWindow != NULL) {
				fVideoControlWindow->PostMessage(B_QUIT_REQUESTED);
				fVideoControlWindow = NULL;
			}
			_TearDownNodes();
			_ConnectCamera();
			break;

		default:
			BApplication::MessageReceived(message);
			break;
	}
}


status_t
CodyCam::_SetUpNodes()
{
	status_t status = B_OK;

	/* find the media roster */
	fMediaRoster = BMediaRoster::Roster(&status);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot find the media roster"),
			status);
		return status;
	}

	/* find the time source */
	status = fMediaRoster->GetTimeSource(&fTimeSourceNode);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot get a time source"), status);
		return status;
	}

	/* find a video producer node */
	INFO("CodyCam acquiring VideoInput node\n");
	status = _FindCamera(fProducerNode);
	if (status != B_OK) {
		fProducerNode = media_node::null;
		BString text(B_TRANSLATE("No camera found.\n\n"
			"Connect a webcam and choose \"Try again\". If it is already "
			"connected, restarting the media services in the Media "
			"preferences can help."));
		fWindow->ErrorAlert(text, status);
		return status;
	}

	/* create the video consumer node */
	fVideoConsumer = new VideoConsumer("CodyCam",
		((VideoWindow*)fWindow)->VideoView(),
		((VideoWindow*)fWindow)->StatusLine(), NULL, 0);
	if (fVideoConsumer != NULL)
		fVideoConsumer->SetStreamServer(fStreamServer);
	if (fVideoConsumer == NULL) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot create a video window"),
			B_ERROR);
		return B_ERROR;
	}

	/* register the node */
	status = fMediaRoster->RegisterNode(fVideoConsumer);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot register the video window"),
			status);
		return status;
	}
	fPort = fVideoConsumer->ControlPort();

	/* find free producer output */
	int32 cnt = 0;
	status = fMediaRoster->GetFreeOutputsFor(fProducerNode, &fProducerOut, 1,
		&cnt, B_MEDIA_RAW_VIDEO);
	if (status != B_OK || cnt < 1) {
		status = B_RESOURCE_UNAVAILABLE;
		fWindow->ErrorAlert(
			B_TRANSLATE("Cannot find an available video stream"), status);
		return status;
	}

	/* find free consumer input */
	cnt = 0;
	status = fMediaRoster->GetFreeInputsFor(fVideoConsumer->Node(),
		&fConsumerIn, 1, &cnt, B_MEDIA_RAW_VIDEO);
	if (status != B_OK || cnt < 1) {
		status = B_RESOURCE_UNAVAILABLE;
		fWindow->ErrorAlert(B_TRANSLATE("Can't find an available connection to "
			"the video window"), status);
		return status;
	}

	/* Connect The Nodes!!! */
	// Leave the size to the camera: many offer no 320x240. The window
	// scales whatever comes to its fixed size.
	media_format format;
	format.type = B_MEDIA_RAW_VIDEO;
	format.u.raw_video = media_raw_video_format::wildcard;
	format.u.raw_video.display.format = B_RGB32;

	/* connect producer to consumer */
	status = fMediaRoster->Connect(fProducerOut.source,
		fConsumerIn.destination, &format, &fProducerOut, &fConsumerIn);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot connect the video source to "
			"the video window"), status);
		return status;
	}
	fConnected = true;


	/* set time sources */
	status = fMediaRoster->SetTimeSourceFor(fProducerNode.node,
		fTimeSourceNode.node);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot set the time source for the "
			"video source"), status);
		return status;
	}

	status = fMediaRoster->SetTimeSourceFor(fVideoConsumer->ID(),
		fTimeSourceNode.node);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot set the time source for the "
			"video window"), status);
		return status;
	}

	/* figure out what recording delay to use */
	bigtime_t latency = 0;
	status = fMediaRoster->GetLatencyFor(fProducerNode, &latency);
	status = fMediaRoster->SetProducerRunModeDelay(fProducerNode, latency);

	/* start the nodes */
	bigtime_t initLatency = 0;
	status = fMediaRoster->GetInitialLatencyFor(fProducerNode, &initLatency);
	if (status < B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Error getting initial latency for the "
			"capture node"), status);
		return status;
	}

	initLatency += estimate_max_scheduling_latency();

	BTimeSource* timeSource = fMediaRoster->MakeTimeSourceFor(fProducerNode);
	bool running = timeSource->IsRunning();

	/* workaround for people without sound cards */
	/* because the system time source won't be running */
	bigtime_t real = BTimeSource::RealTime();
	if (!running) {
		status = fMediaRoster->StartTimeSource(fTimeSourceNode, real);
		if (status != B_OK) {
			timeSource->Release();
			fWindow->ErrorAlert(B_TRANSLATE("Cannot start time source!"),
				status);
			return status;
		}
		status = fMediaRoster->SeekTimeSource(fTimeSourceNode, 0, real);
		if (status != B_OK) {
			timeSource->Release();
			fWindow->ErrorAlert(B_TRANSLATE("Cannot seek time source!"),
				status);
			return status;
		}
	}

	bigtime_t perf = timeSource->PerformanceTimeFor(real + latency
		+ initLatency);
	timeSource->Release();

	/* start the nodes */
	status = fMediaRoster->StartNode(fProducerNode, perf);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot start the video source"),
			status);
		return status;
	}
	status = fMediaRoster->StartNode(fVideoConsumer->Node(), perf);
	if (status != B_OK) {
		fWindow->ErrorAlert(B_TRANSLATE("Cannot start the video window"),
			status);
		return status;
	}

	return status;
}


/*!	Lists the cameras: the live nodes that come from a physical input and
	produce raw video. Returns how many were found.
*/
int32
CodyCam::_ListCameras(live_node_info* cameras, int32 capacity)
{
	if (fMediaRoster == NULL)
		return 0;

	live_node_info nodes[32];
	int32 count = B_COUNT_OF(nodes);
	if (fMediaRoster->GetLiveNodes(nodes, &count, NULL, NULL, NULL,
			B_BUFFER_PRODUCER | B_PHYSICAL_INPUT) != B_OK) {
		return 0;
	}

	// sound inputs are physical inputs too
	int32 found = 0;
	for (int32 i = 0; i < count && found < capacity; i++) {
		media_output outputs[8];
		int32 outputCount = 0;
		if (fMediaRoster->GetAllOutputsFor(nodes[i].node, outputs,
				B_COUNT_OF(outputs), &outputCount) != B_OK) {
			continue;
		}
		for (int32 j = 0; j < outputCount; j++) {
			if (outputs[j].format.type == B_MEDIA_RAW_VIDEO) {
				cameras[found++] = nodes[i];
				break;
			}
		}
	}
	return found;
}


/*!	Gets the camera chosen in the Camera menu if it is there, otherwise the
	video input of the Media preferences.
*/
status_t
CodyCam::_FindCamera(media_node& node)
{
	const char* wanted = fWindow->CameraName();
	if (wanted != NULL && wanted[0] != '\0') {
		live_node_info cameras[16];
		int32 count = _ListCameras(cameras, B_COUNT_OF(cameras));
		for (int32 i = 0; i < count; i++) {
			if (strcmp(cameras[i].name, wanted) == 0
				&& fMediaRoster->GetNodeFor(cameras[i].node.node, &node)
					== B_OK) {
				return B_OK;
			}
		}
	}
	return fMediaRoster->GetVideoInput(&node);
}


void
CodyCam::_UpdateCameraMenu()
{
	live_node_info cameras[16];
	int32 count = _ListCameras(cameras, B_COUNT_OF(cameras));

	BMessage names;
	for (int32 i = 0; i < count; i++)
		names.AddString("name", cameras[i].name);

	live_node_info current;
	if (fProducerNode == media_node::null
		|| fMediaRoster->GetLiveNodeInfo(fProducerNode, &current) != B_OK) {
		current.name[0] = '\0';
	}
	fWindow->SetCameras(names, current.name);
}


/*!	The camera's sizes, published by usb_webcam as a discrete parameter of
	kind B_RESOLUTION, or NULL. The parameter belongs to \a web.
*/
BDiscreteParameter*
CodyCam::_FindResolution(BParameterWeb* web)
{
	for (int32 i = 0; i < web->CountParameters(); i++) {
		BParameter* parameter = web->ParameterAt(i);
		if (parameter->Type() == BParameter::B_DISCRETE_PARAMETER
			&& strcmp(parameter->Kind(), B_RESOLUTION) == 0) {
			return static_cast<BDiscreteParameter*>(parameter);
		}
	}
	return NULL;
}


void
CodyCam::_UpdateResolutionMenu()
{
	BMessage sizes;
	int32 current = -1;

	BParameterWeb* web = NULL;
	if (fProducerNode != media_node::null
		&& fMediaRoster->GetParameterWebFor(fProducerNode, &web) == B_OK
		&& web != NULL) {
		BDiscreteParameter* resolution = _FindResolution(web);
		if (resolution != NULL) {
			for (int32 i = 0; i < resolution->CountItems(); i++) {
				sizes.AddString("name", resolution->ItemNameAt(i));
				sizes.AddInt32("value", resolution->ItemValueAt(i));
			}
			size_t size = sizeof(current);
			bigtime_t when;
			if (resolution->GetValue(&current, &size, &when) != B_OK)
				current = -1;
		}
	}
	delete web;

	fWindow->SetResolutions(sizes, current);
}


/*!	Chooses the size of the camera and reconnects, since the size is only
	taken when connecting.
*/
void
CodyCam::_SetResolution(int32 value)
{
	BParameterWeb* web = NULL;
	if (fProducerNode == media_node::null
		|| fMediaRoster->GetParameterWebFor(fProducerNode, &web) != B_OK
		|| web == NULL) {
		return;
	}

	BDiscreteParameter* resolution = _FindResolution(web);
	status_t status = B_ERROR;
	if (resolution != NULL)
		status = resolution->SetValue(&value, sizeof(value), 0);
	delete web;

	if (status == B_OK)
		PostMessage(msg_retry);
}


void
CodyCam::_TearDownNodes()
{
	CALL("CodyCam::_TearDownNodes\n");
	if (fMediaRoster == NULL)
		return;

	if (fVideoConsumer) {
		/* stop */
		INFO("stopping nodes!\n");
//		fMediaRoster->StopNode(fProducerNode, 0, true);
		fMediaRoster->StopNode(fVideoConsumer->Node(), 0, true);

		/* disconnect */
		if (fConnected) {
			fMediaRoster->Disconnect(fProducerOut.node.node,
				fProducerOut.source, fConsumerIn.node.node,
				fConsumerIn.destination);
			fConnected = false;
		}

		fMediaRoster->ReleaseNode(fVideoConsumer->Node());
		fVideoConsumer = NULL;
		fPort = 0;
	}

	// a camera may be found without a window to show it in
	if (fProducerNode != media_node::null) {
		INFO("CodyCam releasing fProducerNode\n");
		fMediaRoster->ReleaseNode(fProducerNode);
		fProducerNode = media_node::null;
	}
}


//	#pragma mark - Video Window Class


VideoWindow::VideoWindow(const char* title, window_type type,
		uint32 flags, port_id* consumerPort, WebStreamServer* streamServer)
	:
	BWindow(BRect(50, 50, 50, 50), title, type, flags),
	fPortPtr(consumerPort),
	fVideoView(NULL),
	fStreamServer(streamServer),
	fWebStatusRunner(NULL)
{
	fFtpInfo.port = 0;
	fFtpInfo.rate = 0x7fffffff;
	fFtpInfo.imageFormat = 0;
	fFtpInfo.translator = 0;
	fFtpInfo.passiveFtp = true;
	fFtpInfo.uploadClient = 0;
	fFtpInfo.photoWidth = 0;
	strcpy(fFtpInfo.fileNameText, "filename");
	strcpy(fFtpInfo.serverText, "server");
	strcpy(fFtpInfo.loginText, "login");
	strcpy(fFtpInfo.passwordText, "password");
	strcpy(fFtpInfo.directoryText, "directory");
	fFtpInfo.localDirectoryText[0] = '\0';
	fDirectoryIsLocal = false;

	_SetUpSettings("codycam", "");
	strlcpy(fFtpInfo.directoryText, fDirectorySetting->Value(),
		sizeof(fFtpInfo.directoryText));
	strlcpy(fFtpInfo.localDirectoryText, fLocalDirectorySetting->Value(),
		sizeof(fFtpInfo.localDirectoryText));

	BMenuBar* menuBar = new BMenuBar("menu bar");

	BMenuItem* menuItem;
	fMenu = new BMenu(B_TRANSLATE("File"));

	menuItem = new BMenuItem(B_TRANSLATE("Video settings"),
		new BMessage(msg_video), 'P');
	menuItem->SetTarget(be_app);
	fMenu->AddItem(menuItem);

	fMenu->AddSeparatorItem();

	menuItem = new BMenuItem(B_TRANSLATE("Take picture now"),
		new BMessage(msg_capture_now), 'T');
	menuItem->SetTarget(this);
	fMenu->AddItem(menuItem);

	fMenu->AddSeparatorItem();

	menuItem = new BMenuItem(B_TRANSLATE("Start video"),
		new BMessage(msg_start), 'A');
	menuItem->SetTarget(be_app);
	fMenu->AddItem(menuItem);

	menuItem = new BMenuItem(B_TRANSLATE("Stop video"),
		new BMessage(msg_stop), 'O');
	menuItem->SetTarget(be_app);
	fMenu->AddItem(menuItem);

	fMenu->AddSeparatorItem();

	menuItem = new BMenuItem(B_TRANSLATE("Quit"),
		new BMessage(B_QUIT_REQUESTED), 'Q');
	menuItem->SetTarget(be_app);
	fMenu->AddItem(menuItem);

	menuBar->AddItem(fMenu);

	// filled once the cameras are known
	fCameraMenu = new BMenu(B_TRANSLATE("Camera"));
	menuBar->AddItem(fCameraMenu);

	fResolutionMenu = new BMenu(B_TRANSLATE("Resolution"));
	fResolutionMenu->SetRadioMode(true);
	fResolutionMenu->SetEnabled(false);
	fCameraMenu->AddItem(fResolutionMenu);

	/* add some controls */
	_BuildCaptureControls();

	BBox* box = new BBox("box");
	BGroupLayout* layout = new BGroupLayout(B_VERTICAL);
	box->SetLayout(layout);
	layout->SetInsets(2, 2, 2, 2);
	box->AddChild(fVideoView);
	box->AddChild(fErrorGroup);
	fErrorGroup->Hide();

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(menuBar)
		.AddGroup(B_VERTICAL)
			.SetInsets(B_USE_WINDOW_SPACING)
			.AddGroup(B_HORIZONTAL)
				.AddGlue()
				.Add(box)
				.AddGlue()
			.End()
			.AddGroup(B_HORIZONTAL, B_USE_DEFAULT_SPACING)
				.Add(fCaptureSetupBox)
				.Add(fFtpSetupBox)
				.End()
			.Add(fStatusLine)
			.End()
		.AddGlue();

	Show();
}


VideoWindow::~VideoWindow()
{
	delete fWebStatusRunner;
	_QuitSettings();
}


bool
VideoWindow::QuitRequested()
{
	be_app->PostMessage(B_QUIT_REQUESTED);
	return false;
}


void
VideoWindow::MessageReceived(BMessage* message)
{
	BControl* control = NULL;
	message->FindPointer((const char*)"source", (void**)&control);

	switch (message->what) {
		case msg_camera:
		{
			const char* name;
			if (message->FindString("name", &name) == B_OK) {
				fCameraSetting->ValueChanged(name);
				be_app->PostMessage(msg_retry);
			}
			return;
		}

		case msg_media_prefs:
			be_roster->Launch("application/x-vnd.Haiku-Media");
			return;

		case msg_web_status:
			_ShowWebStatus();
			return;

		case msg_web_secure:
			fWebSecureSetting->ValueChanged(fWebSecure->Value());
			_UpdateWebStream();
			return;

		case msg_capture_now:
			// with the current settings, like a timed capture; the web
			// stream keeps no pictures
			if (*fPortPtr && fFtpInfo.uploadClient != kWebStreamClient)
				write_port(*fPortPtr, CAPTURE_NOW, NULL, 0);
			return;

		case msg_filename:
			if (control != NULL) {
				strlcpy(fFtpInfo.fileNameText,
					((BTextControl*)control)->Text(), 64);
				FTPINFO("file is '%s'\n", fFtpInfo.fileNameText);
			}
			break;

		case msg_rate_changed: {
			int32 seconds;
			message->FindInt32("seconds", &seconds);
			if (seconds == 0) {
				FTPINFO("never\n");
				fFtpInfo.rate = (bigtime_t)(B_INFINITE_TIMEOUT);
			} else {
				FTPINFO("%" B_PRId32 " seconds\n", seconds);
				fFtpInfo.rate = (bigtime_t)(seconds * 1000000LL);
			}
			break;
		}

		case msg_translate:
			message->FindInt32("be:type", (int32*)&(fFtpInfo.imageFormat));
			message->FindInt32("be:translator", &(fFtpInfo.translator));
			break;

		case msg_photo_size:
			message->FindInt32("width", &fFtpInfo.photoWidth);
			break;

		case msg_upl_client:
			message->FindInt32("client", &(fFtpInfo.uploadClient));
			FTPINFO("upl client = %" B_PRId32 "\n", fFtpInfo.uploadClient);
			_UploadClientChanged();
			break;

		case msg_server:
			if (control != NULL) {
				strlcpy(fFtpInfo.serverText,
					((BTextControl*)control)->Text(), 64);
				FTPINFO("server = '%s'\n", fFtpInfo.serverText);
			}
			break;

		case msg_login:
			if (control != NULL) {
				strlcpy(fFtpInfo.loginText,
					((BTextControl*)control)->Text(), 64);
				FTPINFO("login = '%s'\n", fFtpInfo.loginText);
			}
			break;

		case msg_password:
			if (control != NULL) {
				strlcpy(fFtpInfo.passwordText,
					((BTextControl*)control)->Text(), 64);
				FTPINFO("password = '%s'\n", fFtpInfo.passwordText);
			}
			break;

		case msg_directory:
			// the folder of the pictures for "Local", the one on the
			// server otherwise
			if (control != NULL && fDirectoryIsPort) {
				// the port of the web stream
				int32 port = atoi(((BTextControl*)control)->Text());
				if (port > 0 && port <= 65535)
					fWebPortSetting->ValueChanged(port);
				_UpdateWebStream();
			} else if (control != NULL && fDirectoryIsLocal) {
				strlcpy(fFtpInfo.localDirectoryText,
					((BTextControl*)control)->Text(),
					sizeof(fFtpInfo.localDirectoryText));
				fLocalDirectorySetting->ValueChanged(
					fFtpInfo.localDirectoryText);
			} else if (control != NULL) {
				strlcpy(fFtpInfo.directoryText,
					((BTextControl*)control)->Text(),
					sizeof(fFtpInfo.directoryText));
				fDirectorySetting->ValueChanged(fFtpInfo.directoryText);
				FTPINFO("directory = '%s'\n", fFtpInfo.directoryText);
			}
			break;

		case msg_passiveftp:
			if (control != NULL) {
				fFtpInfo.passiveFtp = ((BCheckBox*)control)->Value();
				if (fFtpInfo.passiveFtp)
					FTPINFO("using passive ftp\n");
			}
			break;

		default:
			BWindow::MessageReceived(message);
			return;
	}

	if (*fPortPtr)
		write_port(*fPortPtr, FTP_INFO, (void*)&fFtpInfo, sizeof(ftp_msg_info));

}


BView*
VideoWindow::VideoView()
{
	return fVideoView;
}


BStringView*
VideoWindow::StatusLine()
{
	return fStatusLine;
}


void
VideoWindow::_BuildCaptureControls()
{
	// a view to hold the video image
	fVideoView = new BView("Video preview", B_WILL_DRAW);
	fVideoView->SetExplicitMinSize(BSize(VIDEO_SIZE_X, VIDEO_SIZE_Y));
	fVideoView->SetExplicitMaxSize(BSize(VIDEO_SIZE_X, VIDEO_SIZE_Y));

	fErrorView = new BTextView("error");
	fErrorView->SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));

	// what to do when there is no video: shown in its place
	BButton* mediaButton = new BButton("Media preferences",
		B_TRANSLATE("Media preferences" B_UTF8_ELLIPSIS),
		new BMessage(msg_media_prefs));
	mediaButton->SetTarget(this);
	BButton* retryButton = new BButton("Try again", B_TRANSLATE("Try again"),
		new BMessage(msg_retry));
	retryButton->SetTarget(be_app);

	fErrorGroup = new BGroupView("error group", B_VERTICAL);
	BLayoutBuilder::Group<>(fErrorGroup)
		.SetInsets(B_USE_SMALL_SPACING)
		.Add(fErrorView)
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(mediaButton)
			.Add(retryButton)
			.AddGlue()
			.End();
	fErrorGroup->SetExplicitMinSize(BSize(VIDEO_SIZE_X, VIDEO_SIZE_Y));
	fErrorGroup->SetExplicitMaxSize(BSize(VIDEO_SIZE_X, VIDEO_SIZE_Y));

	// Capture controls
	BGridLayout* controlsLayout = new BGridLayout(B_USE_DEFAULT_SPACING,
		B_USE_SMALL_SPACING);
	controlsLayout->SetInsets(B_USE_SMALL_SPACING);

	BView* controlView = new BView("Controls", B_SUPPORTS_LAYOUT, NULL);
	controlView->SetLayout(controlsLayout);

	fCaptureSetupBox = new BBox("Capture Controls", B_WILL_DRAW);
	fCaptureSetupBox->SetLabel(B_TRANSLATE("Capture controls"));
	fCaptureSetupBox->AddChild(controlView);

	// file name
	fFileName = new BTextControl("File Name", B_TRANSLATE("File name:"),
		fFilenameSetting->Value(), new BMessage(msg_filename));
	fFileName->SetTarget(BMessenger(NULL, this));

	// format menu
	fImageFormatMenu = new BPopUpMenu(B_TRANSLATE("Image Format Menu"));
	// the items send msg_translate, or they would send B_TRANSLATION_MENU
	BMessage formatMessage(msg_translate);
	BTranslationUtils::AddTranslationItems(fImageFormatMenu,
		B_TRANSLATOR_BITMAP, &formatMessage);
	fImageFormatMenu->SetTargetForItems(this);

	if (fImageFormatSettings->Value()
		&& fImageFormatMenu->FindItem(fImageFormatSettings->Value()) != NULL) {
		fImageFormatMenu->FindItem(
			fImageFormatSettings->Value())->SetMarked(true);
	} else if (fImageFormatMenu->FindItem("JPEG image") != NULL)
		fImageFormatMenu->FindItem("JPEG image")->SetMarked(true);
	else
		fImageFormatMenu->ItemAt(0)->SetMarked(true);

	fImageFormatSelector = new BMenuField("Format", B_TRANSLATE("Format:"),
		fImageFormatMenu);

	// capture rate
	fCaptureRateMenu = new BPopUpMenu(B_TRANSLATE("Capture Rate Menu"));
	for (int32 i = 0; i < kCaptureRatesCount; i++) {
		BMessage* itemMessage = new BMessage(msg_rate_changed);
		itemMessage->AddInt32("seconds", kCaptureRates[i].seconds);
		fCaptureRateMenu->AddItem(new BMenuItem(kCaptureRates[i].name,
			itemMessage));
	}
	fCaptureRateMenu->SetTargetForItems(this);
	fCaptureRateMenu->FindItem(fCaptureRateSetting->Value())->SetMarked(true);
	fCaptureRateSelector = new BMenuField("Rate", B_TRANSLATE("Rate:"),
		fCaptureRateMenu);

	// the size of the pictures, which the camera's one is scaled down to
	fPhotoSizeMenu = new BPopUpMenu(B_TRANSLATE("Picture Size Menu"));
	for (int32 i = 0; i < kPhotoSizesCount; i++) {
		BMessage* itemMessage = new BMessage(msg_photo_size);
		itemMessage->AddInt32("width", kPhotoSizes[i].width);
		fPhotoSizeMenu->AddItem(new BMenuItem(kPhotoSizes[i].name,
			itemMessage));
	}
	fPhotoSizeMenu->SetTargetForItems(this);
	BMenuItem* photoSize = fPhotoSizeMenu->FindItem(fPhotoSizeSetting->Value());
	if (photoSize == NULL)
		photoSize = fPhotoSizeMenu->ItemAt(0);
	photoSize->SetMarked(true);
	fPhotoSizeSelector = new BMenuField("Size", B_TRANSLATE("Size:"),
		fPhotoSizeMenu);

	fCaptureNowButton = new BButton("Capture now",
		B_TRANSLATE("Take picture now"), new BMessage(msg_capture_now));
	fCaptureNowButton->SetTarget(this);

	BLayoutBuilder::Grid<>(controlsLayout)
		.AddTextControl(fFileName, 0, 0)
		.AddMenuField(fImageFormatSelector, 0, 1)
		.AddMenuField(fPhotoSizeSelector, 0, 2)
		.AddMenuField(fCaptureRateSelector, 0, 3)
		.Add(BSpaceLayoutItem::CreateGlue(), 0, 4, 2, 1)
		.Add(fCaptureNowButton, 1, 5);

	// FTP setup box
	BGridLayout* ftpLayout = new BGridLayout(B_USE_DEFAULT_SPACING,
		B_USE_SMALL_SPACING);
	ftpLayout->SetInsets(B_USE_SMALL_SPACING);

	BView* outputView = new BView("Output", B_SUPPORTS_LAYOUT, NULL);
	outputView->SetLayout(ftpLayout);

	fFtpSetupBox = new BBox("FTP Setup", B_WILL_DRAW);
	fFtpSetupBox->SetLabel(B_TRANSLATE("Output"));
	fFtpSetupBox->AddChild(outputView);
	float minWidth = be_plain_font->StringWidth(
		"The server label plus ftp.reasonably.com");
	fFtpSetupBox->SetExplicitMinSize(BSize(minWidth, B_SIZE_UNSET));
	fFtpSetupBox->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	fUploadClientMenu = new BPopUpMenu(B_TRANSLATE("Send to" B_UTF8_ELLIPSIS));
	for (int i = 0; i < kUploadClientsCount; i++) {
		BMessage* m = new BMessage(msg_upl_client);
		m->AddInt32("client", i);
		fUploadClientMenu->AddItem(new BMenuItem(kUploadClients[i], m));
	}

	fUploadClientMenu->SetTargetForItems(this);
	fUploadClientMenu->FindItem(fUploadClientSetting->Value())->SetMarked(true);

	fUploadClientSelector = new BMenuField("UploadClient", NULL,
		fUploadClientMenu);

	fUploadClientSelector->SetLabel(B_TRANSLATE("Type:"));

	fServerName = new BTextControl("Server", B_TRANSLATE("Server:"),
		fServerSetting->Value(), new BMessage(msg_server));
	fServerName->SetTarget(this);

	fLoginId = new BTextControl("Login", B_TRANSLATE("Login:"),
		fLoginSetting->Value(), new BMessage(msg_login));
	fLoginId->SetTarget(this);

	fPassword = new BTextControl("Password", B_TRANSLATE("Password:"),
		fPasswordSetting->Value(), new BMessage(msg_password));
	fPassword->SetTarget(this);
	fPassword->TextView()->HideTyping(true);
	// BeOS HideTyping() seems broken, it empties the text
	fPassword->SetText(fPasswordSetting->Value());

	// _UploadClientChanged() sets the field up for the chosen client
	fDirectoryIsLocal = false;
	fDirectoryIsPort = false;
	fDirectory = new BTextControl("Directory", B_TRANSLATE("Directory:"),
		fDirectorySetting->Value(), new BMessage(msg_directory));
	fDirectory->SetTarget(this);

	fPassiveFtp = new BCheckBox("Passive FTP", B_TRANSLATE("Passive FTP"),
		new BMessage(msg_passiveftp));
	fPassiveFtp->SetTarget(this);
	fPassiveFtp->SetValue(fPassiveFtpSetting->Value());
	fPassiveFtp->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	// next to the port, shown for the web stream only
	fWebSecure = new BCheckBox("HTTPS", B_TRANSLATE("HTTPS"),
		new BMessage(msg_web_secure));
	fWebSecure->SetTarget(this);
	fWebSecure->SetValue(fWebSecureSetting->Value());
	fWebSecure->Hide();

	BLayoutBuilder::Grid<>(ftpLayout)
		.AddMenuField(fUploadClientSelector, 0, 0, B_ALIGN_HORIZONTAL_UNSET,
			1, 2)
		.AddTextControl(fServerName, 0, 1, B_ALIGN_HORIZONTAL_UNSET, 1, 2)
		.AddTextControl(fLoginId, 0, 2, B_ALIGN_HORIZONTAL_UNSET, 1, 2)
		.AddTextControl(fPassword, 0, 3, B_ALIGN_HORIZONTAL_UNSET, 1, 2)
		.AddTextControl(fDirectory, 0, 4)
		.Add(fWebSecure, 2, 4)
		.Add(fPassiveFtp, 0, 5, 3, 1);

	fStatusLine = new BStringView("Status Line",
		B_TRANSLATE("Waiting" B_UTF8_ELLIPSIS));
	fStatusLine->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
}


void
VideoWindow::ApplyControls()
{
	if (!Lock())
		return;

	// apply controls
	fFileName->Invoke();
	PostMessage(fImageFormatMenu->FindMarked()->Message());
	PostMessage(fCaptureRateMenu->FindMarked()->Message());
	PostMessage(fPhotoSizeMenu->FindMarked()->Message());
	PostMessage(fUploadClientMenu->FindMarked()->Message());
	fServerName->Invoke();
	fLoginId->Invoke();
	fPassword->Invoke();
	fDirectory->Invoke();
	fPassiveFtp->Invoke();

	Unlock();
}


void
VideoWindow::ErrorAlert(const char* message, status_t err)
{
	Lock();
	fErrorView->SetText(message);
	fErrorView->MakeEditable(false);
	fErrorView->MakeSelectable(false);
	fErrorView->SetWordWrap(true);
	fErrorView->SetAlignment(B_ALIGN_CENTER);
	if (fErrorGroup->IsHidden(fErrorGroup))
		fErrorGroup->Show();
	if (!fVideoView->IsHidden(fVideoView))
		fVideoView->Hide();
	Unlock();

	printf("%s\n%s [%" B_PRIx32 "]", message, strerror(err), err);
}


void
VideoWindow::ShowVideo()
{
	Lock();
	if (!fErrorGroup->IsHidden(fErrorGroup))
		fErrorGroup->Hide();
	if (fVideoView->IsHidden(fVideoView))
		fVideoView->Show();
	Unlock();
}


void
VideoWindow::_SetUpSettings(const char* filename, const char* dirname)
{
	fSettings = new Settings(filename, dirname);

	fServerSetting = new StringValueSetting("Server", "ftp.my.server",
		B_TRANSLATE("server address expected"));

	fLoginSetting = new StringValueSetting("Login", "loginID",
		B_TRANSLATE("login ID expected"));

	fPasswordSetting = new StringValueSetting("Password",
		B_TRANSLATE("password"), B_TRANSLATE("password expected"));

	fDirectorySetting = new StringValueSetting("Directory", "web/images",
		B_TRANSLATE("destination directory expected"));

	BPath home;
	if (find_directory(B_USER_DIRECTORY, &home) != B_OK)
		home.SetTo("/boot/home");
	fLocalDirectoryDefault.SetToFormat("%s/Pictures/CodyCam", home.Path());
	fLocalDirectorySetting = new StringValueSetting("LocalDirectory",
		fLocalDirectoryDefault.String(),
		B_TRANSLATE("picture folder expected"));

	fPassiveFtpSetting = new BooleanValueSetting("PassiveFtp", 1);

	fWebPortSetting = new ScalarValueSetting("WebStreamPort", 8080,
		B_TRANSLATE("web stream port expected"),
		B_TRANSLATE("web stream port out of range"), 1, 65535);
	fWebSecureSetting = new BooleanValueSetting("WebStreamHTTPS", 0);

	fFilenameSetting = new StringValueSetting("StillImageFilename",
		"codycam.jpg", B_TRANSLATE("still image filename expected"));

	fImageFormatSettings = new StringValueSetting("ImageFileFormat",
		B_TRANSLATE("JPEG image"), B_TRANSLATE("image file format expected"));

	// empty for the video input of the Media preferences
	fCameraSetting = new StringValueSetting("Camera", "",
		B_TRANSLATE("camera name expected"));

	fCaptureRateSetting = new EnumeratedStringValueSetting("CaptureRate",
		kCaptureRates[3].name, &CaptureRateAt,
		B_TRANSLATE("capture rate expected"),
		"unrecognized capture rate specified");

	fPhotoSizeSetting = new EnumeratedStringValueSetting("PictureSize",
		kPhotoSizes[0].name, &PhotoSizeAt,
		B_TRANSLATE("picture size expected"),
		"unrecognized picture size specified");

	fUploadClientSetting = new EnumeratedStringValueSetting("UploadClient",
		B_TRANSLATE("Local"), &UploadClientAt,
		B_TRANSLATE("upload client name expected"),
		B_TRANSLATE("unrecognized upload client specified"));

	fSettings->Add(fServerSetting);
	fSettings->Add(fLoginSetting);
	fSettings->Add(fPasswordSetting);
	fSettings->Add(fDirectorySetting);
	fSettings->Add(fLocalDirectorySetting);
	fSettings->Add(fPassiveFtpSetting);
	fSettings->Add(fWebPortSetting);
	fSettings->Add(fWebSecureSetting);
	fSettings->Add(fFilenameSetting);
	fSettings->Add(fImageFormatSettings);
	fSettings->Add(fCameraSetting);
	fSettings->Add(fCaptureRateSetting);
	fSettings->Add(fPhotoSizeSetting);
	fSettings->Add(fUploadClientSetting);

	fSettings->TryReadingSettings();
}


/*!	An IPv4 address of this computer in its network, for the address of the
	web stream, or an empty string.
*/
static BString
local_address()
{
	BNetworkRoster& roster = BNetworkRoster::Default();
	BNetworkInterface interface;
	uint32 cookie = 0;
	while (roster.GetNextInterface(&cookie, interface) == B_OK) {
		if ((interface.Flags() & IFF_LOOPBACK) != 0
			|| (interface.Flags() & IFF_UP) == 0) {
			continue;
		}
		for (int32 i = 0; i < interface.CountAddresses(); i++) {
			BNetworkInterfaceAddress address;
			if (interface.GetAddressAt(i, address) == B_OK
				&& address.Address().Family() == AF_INET
				&& !address.Address().IsEmpty()) {
				return address.Address().ToString();
			}
		}
	}
	return BString();
}


/*!	Starts or stops the web stream as the chosen client says, and shows
	where it can be seen.
*/
void
VideoWindow::_UpdateWebStream()
{
	if (fFtpInfo.uploadClient != kWebStreamClient) {
		delete fWebStatusRunner;
		fWebStatusRunner = NULL;
		if (fStreamServer->IsRunning()) {
			fStreamServer->Stop();
			fStatusLine->SetText(B_TRANSLATE("Waiting" B_UTF8_ELLIPSIS));
		}
		return;
	}

	int32 port = fWebPortSetting->Value();
	bool secure = fWebSecure->Value() == B_CONTROL_ON
		&& WebStreamServer::SupportsSecure();
	BString address = local_address();
	if (!fStreamServer->IsRunning() || fStreamServer->Port() != port
		|| fStreamServer->IsSecure() != secure) {
		// the key and the certificate of HTTPS, made once and kept
		BPath certificate;
		status_t status = B_OK;
		if (secure) {
			status = find_directory(B_USER_SETTINGS_DIRECTORY, &certificate);
			if (status == B_OK)
				status = certificate.Append("CodyCam web stream.pem");
		}
		if (status == B_OK) {
			status = fStreamServer->Start(port,
				secure ? certificate.Path() : NULL,
				address.IsEmpty() ? NULL : address.String());
		}
		if (status != B_OK) {
			fStreamServer->Stop();
			delete fWebStatusRunner;
			fWebStatusRunner = NULL;
			BString text;
			text.SetToFormat(B_TRANSLATE("Cannot start the web stream on "
				"port %" B_PRId32 ": %s"), port, strerror(status));
			fStatusLine->SetText(text.String());
			return;
		}
	}

	if (address.IsEmpty())
		address = "localhost";
	fWebAddress.SetToFormat("%s://%s:%" B_PRId32 "/",
		fStreamServer->IsSecure() ? "https" : "http", address.String(), port);
	_ShowWebStatus();

	// the number of viewers changes without telling
	if (fWebStatusRunner == NULL) {
		BMessage status(msg_web_status);
		fWebStatusRunner = new BMessageRunner(BMessenger(this), &status,
			1000000);
	}
}


/*!	Shows the address of the web stream and how many watch it. */
void
VideoWindow::_ShowWebStatus()
{
	if (!fStreamServer->IsRunning())
		return;

	static BStringFormat format(B_TRANSLATE("Web stream at %address%, "
		"{0, plural, one{# viewer} other{# viewers}}"));
	BString text;
	format.Format(text, fStreamServer->CountClients());
	text.ReplaceFirst("%address%", fWebAddress.String());
	if (text != fStatusLine->Text())
		fStatusLine->SetText(text.String());
}


void
VideoWindow::_UploadClientChanged()
{
	int32 client = fFtpInfo.uploadClient;
	bool enableServerControls = client < kLocalClient;
	fServerName->SetEnabled(enableServerControls);
	fLoginId->SetEnabled(enableServerControls);
	fPassword->SetEnabled(enableServerControls);
	fPassiveFtp->SetEnabled(enableServerControls);

	// The web stream keeps no pictures: it sends them as they come, in JPEG
	bool web = client == kWebStreamClient;
	fFileName->SetEnabled(!web);
	fImageFormatSelector->SetEnabled(!web);
	fCaptureRateSelector->SetEnabled(!web);
	// the menu item is enabled while there is video
	BMenuItem* captureItem = fMenu->FindItem(msg_capture_now);
	fCaptureNowButton->SetEnabled(!web && captureItem != NULL
		&& captureItem->IsEnabled());

	// The same field holds the port for the web stream, the folder of the
	// pictures for "Local", and the directory on the server otherwise.
	bool local = client == kLocalClient;
	if (local != fDirectoryIsLocal || web != fDirectoryIsPort) {
		fDirectoryIsLocal = local;
		fDirectoryIsPort = web;
		if (WebStreamServer::SupportsSecure()) {
			if (web)
				fWebSecure->Show();
			else if (!fWebSecure->IsHidden(fWebSecure))
				fWebSecure->Hide();
		}
		if (web) {
			BString port;
			port << fWebPortSetting->Value();
			fDirectory->SetLabel(B_TRANSLATE("Port:"));
			fDirectory->SetText(port.String());
		} else {
			fDirectory->SetLabel(local
				? B_TRANSLATE("Folder:") : B_TRANSLATE("Directory:"));
			fDirectory->SetText(local
				? fFtpInfo.localDirectoryText : fFtpInfo.directoryText);
		}
	}

	_UpdateWebStream();
}


void
VideoWindow::_QuitSettings()
{
	fServerSetting->ValueChanged(fServerName->Text());
	fLoginSetting->ValueChanged(fLoginId->Text());
	fPasswordSetting->ValueChanged(fFtpInfo.passwordText);
	// the port of the web stream is kept when it is entered
	if (fDirectoryIsLocal)
		fLocalDirectorySetting->ValueChanged(fDirectory->Text());
	else if (!fDirectoryIsPort)
		fDirectorySetting->ValueChanged(fDirectory->Text());
	fPassiveFtpSetting->ValueChanged(fPassiveFtp->Value());
	fFilenameSetting->ValueChanged(fFileName->Text());
	fImageFormatSettings->ValueChanged(fImageFormatMenu->FindMarked()->Label());
	fCaptureRateSetting->ValueChanged(fCaptureRateMenu->FindMarked()->Label());
	fPhotoSizeSetting->ValueChanged(fPhotoSizeMenu->FindMarked()->Label());
	fUploadClientSetting->ValueChanged(
		fUploadClientMenu->FindMarked()->Label());

	fSettings->SaveSettings();
	delete fSettings;
}


void
VideoWindow::SetCameras(const BMessage& names, const char* current)
{
	Lock();
	// keep the resolution submenu, which SetResolutions() fills
	fCameraMenu->RemoveItem(fResolutionMenu);
	fCameraMenu->RemoveItems(0, fCameraMenu->CountItems(), true);

	const char* name;
	for (int32 i = 0; names.FindString("name", i, &name) == B_OK; i++) {
		BMessage* message = new BMessage(msg_camera);
		message->AddString("name", name);
		BMenuItem* item = new BMenuItem(name, message);
		item->SetTarget(this);
		item->SetMarked(strcmp(name, current) == 0);
		fCameraMenu->AddItem(item);
	}
	if (fCameraMenu->CountItems() == 0) {
		BMenuItem* item = new BMenuItem(B_TRANSLATE("No camera found"), NULL);
		item->SetEnabled(false);
		fCameraMenu->AddItem(item);
	}

	fCameraMenu->AddSeparatorItem();
	fCameraMenu->AddItem(fResolutionMenu);
	Unlock();
}


/*!	Lists the sizes the camera offers, when its driver tells them. */
void
VideoWindow::SetResolutions(const BMessage& sizes, int32 current)
{
	Lock();
	fResolutionMenu->RemoveItems(0, fResolutionMenu->CountItems(), true);

	const char* name;
	int32 value;
	for (int32 i = 0; sizes.FindString("name", i, &name) == B_OK
			&& sizes.FindInt32("value", i, &value) == B_OK; i++) {
		BMessage* message = new BMessage(msg_resolution);
		message->AddInt32("value", value);
		BMenuItem* item = new BMenuItem(name, message);
		item->SetTarget(be_app);
		item->SetMarked(value == current);
		fResolutionMenu->AddItem(item);
	}
	fResolutionMenu->SetEnabled(fResolutionMenu->CountItems() > 0);
	Unlock();
}


const char*
VideoWindow::CameraName() const
{
	return fCameraSetting->Value();
}


void
VideoWindow::SetVideoEnabled(bool enabled)
{
	Lock();
	static const uint32 kVideoCommands[]
		= { msg_video, msg_start, msg_stop, msg_capture_now };
	for (size_t i = 0; i < B_COUNT_OF(kVideoCommands); i++) {
		BMenuItem* item = fMenu->FindItem(kVideoCommands[i]);
		if (item != NULL)
			item->SetEnabled(enabled);
	}
	fCaptureNowButton->SetEnabled(enabled
		&& fFtpInfo.uploadClient != kWebStreamClient);
	Unlock();
}


//	#pragma mark -


ControlWindow::ControlWindow(BView* controls,
	media_node node)
	:
	BWindow(BRect(100, 100, 500, 400), B_TRANSLATE("Video settings"),
		B_TITLED_WINDOW, B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS)
{
	fView = controls;
	fNode = node;

	SetLayout(new BGroupLayout(B_VERTICAL));
	AddChild(fView);
	_FitToControls();
}


void
ControlWindow::MessageReceived(BMessage* message)
{
	BParameterWeb* web = NULL;
	status_t err;

	switch (message->what) {
		case B_MEDIA_WEB_CHANGED:
		{
			// If this is a tab view, find out which tab
			// is selected
			BTabView* tabView = dynamic_cast<BTabView*>(fView);
			int32 tabNum = -1;
			if (tabView)
				tabNum = tabView->Selection();

			if (fView != NULL) {
				RemoveChild(fView);
				delete fView;
				fView = NULL;
			}

			err = BMediaRoster::Roster()->GetParameterWebFor(fNode, &web);

			if (err >= B_OK && web != NULL) {
				fView = BMediaTheme::ViewFor(web);
				if (fView != NULL)
					AddChild(fView);

				// Another tab view?  Restore previous selection
				if (tabNum > 0) {
					BTabView* newTabView = dynamic_cast<BTabView*>(fView);
					if (newTabView)
						newTabView->Select(tabNum);
				}
			}
			break;
		}

		default:
			BWindow::MessageReceived(message);
			break;
	}
}


bool
ControlWindow::QuitRequested()
{
	be_app->PostMessage(msg_control_win);
	return true;
}


/*!	The media theme makes the controls 600 x 400 pixels, for windows without
	a layout, and scrolls the rest. Show all of them instead, as far as the
	screen allows; what does not fit can still be scrolled to.
*/
void
ControlWindow::_FitToControls()
{
	BSize size = GetLayout()->PreferredSize();
	BRect screen = BScreen(this).Frame();
	ResizeTo(std::min(size.width, screen.Width() * 0.9f),
		std::min(size.height, screen.Height() * 0.9f));
	MoveOnScreen(B_MOVE_IF_PARTIALLY_OFFSCREEN);
}


//	#pragma mark -


int main()
{
	CodyCam app;
	app.Run();
	return 0;
}
