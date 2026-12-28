/*
 * Copyright 2006-2010 Stephan Aßmus <superstippi@gmx.de>
 * All rights reserved. Distributed under the terms of the MIT license.
 */
#ifndef VIDEO_VIEW_H
#define VIDEO_VIEW_H


#include <Locker.h>
#include <View.h>

#include "ListenerAdapter.h"
#include "VideoTarget.h"
#include "NodeManager.h"


enum {
	M_HIDE_FULL_SCREEN_CONTROLS = 'hfsc'
};


class SubtitleBitmap;


class VideoView : public BView, public VideoTarget {
public:
								VideoView(BRect frame, const char* name,
									uint32 resizeMask);
	virtual						~VideoView();

	// BView interface
	virtual	void				AttachedToWindow();
	virtual	void				DetachedFromWindow();
	virtual	void				Hide();
	virtual	void				Draw(BRect updateRect);
	virtual	void				MessageReceived(BMessage* message);
	virtual	void				Pulse();
	virtual	void				MouseMoved(BPoint where, uint32 transit,
									const BMessage* dragMessage = NULL);

	// VideoTarget interface
	virtual	void				SetBitmap(const BBitmap* bitmap);
	virtual	void				SetBitmap(const BBitmap* bitmap,
									const renku_video_overlay_io* overlayInfo);
	virtual	bool				IsModeBZeroCopyActive() const;
	virtual	void				SetNodeManager(NodeManager* manager);

	// VideoView
			void				GetOverlayScaleLimits(float* minScale,
									float* maxScale) const;

			void				OverlayScreenshotPrepare();
			void				OverlayScreenshotCleanup();

			bool				UseOverlays() const;
			bool				IsOverlayActive();
			void				DisableOverlay();

			void				SetPlaying(bool playing);
			void				SetFullscreen(bool fullScreen);
			void				SetFullscreenControlsVisible(bool visible);
			void				SetVideoFrame(const BRect& frame);

			void				SetSubTitle(const char* text);
			void				SetSubTitleMaxBottom(float bottom);

private:
			void				_DrawBitmap(const BBitmap* bitmap);
			void				_DrawSubtitle();
			void				_AdoptGlobalSettings();
			void				_SetOverlayMode(bool overlayMode);
			void				_LayoutSubtitle();
			void				_ClearModeBOverlay(
									bool requestRedrawIfPaused = false,
									bool looperLocked = false);
			void				_RetireModeBToken(uint32 token);
			bool				_ApplyModeBOverlayLocked(BWindow* window,
									uint32 token, uint32 srcWidth,
									uint32 srcHeight, bool* outActive);

private:
			BRect				fVideoFrame;
			bool				fOverlayMode;
			overlay_restrictions fOverlayRestrictions;
			rgb_color			fOverlayKeyColor;
			bool				fIsPlaying;
			bool				fIsFullscreen;
			bool				fFullscreenControlsVisible;
			bool				fFirstPulseAfterFullscreen;
			uint8				fSendHideCounter;
			bigtime_t			fLastMouseMove;

			SubtitleBitmap*		fSubtitleBitmap;
			BRect				fSubtitleFrame;
			float				fSubtitleMaxButtom;
			bool				fHasSubtitle;
			bool				fSubtitleChanged;

			// Settings values:
			ListenerAdapter		fGlobalSettingsListener;
			bool				fUseOverlays;
			bool				fUseBilinearScaling;
			uint32				fSubtitlePlacement;

			// Mode-B zero-readback hardware video overlay state
			BLocker				fModeBLock;
			int32				fCachedWindowToken;
			int32				fModeBOverlaySet;
			int32				fModeBOverlayActive;
			int32				fModeBZeroCopyActive;
			int32				fLastFrameSkippedCpuCopy;
			uint32				fLastModeBToken;
			uint32				fLastModeBSrcWidth;
			uint32				fLastModeBSrcHeight;
			NodeManager*		fNodeManager;
};

#endif // VIDEO_VIEW_H
