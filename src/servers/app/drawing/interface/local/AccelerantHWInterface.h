/*
 * Copyright 2005-2016, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 *		Axel Dörfler, axeld@pinc-software.de
 *		Michael Lotz <mmlr@mlotz.ch>
 */
#ifndef ACCELERANT_HW_INTERFACE_H
#define ACCELERANT_HW_INTERFACE_H


#include "HWInterface.h"
#include "DisplayPowerState.h"

#include <AutoDeleter.h>
#include <image.h>
#include <video_overlay.h>


class AccelerantBuffer;
class RenderingBuffer;


class AccelerantHWInterface : public HWInterface {
public:
								AccelerantHWInterface();
	virtual						~AccelerantHWInterface();

	virtual	status_t			Initialize();
	virtual	status_t			Shutdown();

	virtual	status_t			SetMode(const display_mode& mode);
	virtual	void				GetMode(display_mode* mode);
	virtual	status_t			SetRotation(int32 degrees);
	virtual	bool				InternalPanelOn() const
									{ return fInternalPanelOn; }
	virtual	bool				ModeSetPending() const
									{ return fModeSetPending; }

	virtual status_t			GetDeviceInfo(accelerant_device_info* info);

	virtual status_t			GetModeList(display_mode** _modeList,
									uint32* _count);
	virtual status_t			GetPixelClockLimits(display_mode* mode,
									uint32* _low, uint32* _high);
	virtual status_t			GetTimingConstraints(display_timing_constraints*
									constraints);
	virtual status_t			ProposeMode(display_mode* candidate,
									const display_mode* low,
									const display_mode* high);
	virtual	status_t			GetPreferredMode(display_mode* mode);
	virtual status_t			GetMonitorInfo(monitor_info* info);

	virtual sem_id				RetraceSemaphore();
	virtual status_t			WaitForRetrace(
									bigtime_t timeout = B_INFINITE_TIMEOUT);
	virtual status_t			GetPresentFeedback(
									accelerant_present_feedback* feedback);

	virtual status_t			SetDPMSMode(uint32 state);
	virtual uint32				DPMSMode();
	virtual uint32				DPMSCapabilities();

	virtual status_t			Suspend();
	virtual status_t			Resume();
	virtual status_t			SetInternalPanelPower(bool enabled);

	virtual status_t			SetBrightness(float);
	virtual status_t			GetBrightness(float*);

	virtual status_t			GetAccelerantPath(BString& path);
	virtual status_t			GetDriverPath(BString& path);

	// overlay support
	virtual overlay_token		AcquireOverlayChannel();
	virtual void				ReleaseOverlayChannel(overlay_token token);

	virtual status_t			GetOverlayRestrictions(const Overlay* overlay,
									overlay_restrictions* restrictions);
	virtual bool				CheckOverlayRestrictions(int32 width,
									int32 height, color_space colorSpace);
	virtual const overlay_buffer* AllocateOverlayBuffer(int32 width,
									int32 height, color_space space);
	virtual void				FreeOverlayBuffer(const overlay_buffer* buffer);

	virtual void				ConfigureOverlay(Overlay* overlay);
	virtual void				HideOverlay(Overlay* overlay);

	// composition layers
	virtual status_t			GetLayerCapabilities(
									accelerant_layer_capabilities* caps);
	virtual status_t			ValidateLayerBuffer(
									accelerant_buffer_handle buffer,
									team_id ownerTeam);
	virtual status_t			CommitLayers(const accelerant_layer* layers,
									const team_id* ownerTeams, uint32 count,
									uint64* _sequence = NULL);
	virtual bool				SupportsCompositionLayers() const;
	virtual bool				SupportsUnderlayLayers() const;
	virtual bool				SupportsDeferredLayerPresent() const;
	virtual bool				SupportsLayerCapture() const;
	virtual bool				HasActiveCompositionLayers() const;
	virtual status_t			CaptureFrame(void* buffer, uint32 bytesPerRow,
									const fill_rect_params& source,
									uint32 width, uint32 height,
									color_space space);
	virtual status_t			CaptureLayerBuffer(
									accelerant_buffer_handle buffer,
									team_id ownerTeam, uint32 flags,
									void* dst, uint32 bytesPerRow,
									uint32 width, uint32 height,
									color_space space);

	// cursor handling
	virtual	void				SetCursor(ServerCursor* cursor);
	virtual	void				SetCursorVisible(bool visible);
	virtual	void				MoveCursorTo(float x, float y);

	// frame buffer access
	virtual	RenderingBuffer*	FrontBuffer() const;
	virtual	RenderingBuffer*	BackBuffer() const;
	virtual	bool				IsDoubleBuffered() const;

	virtual	status_t			CopyBackToFront(const BRect& frame);
	virtual	status_t			PresentRegion(const BRegion& region);
	virtual	void				SetPageFlipping(bool enable);
	virtual	void				SetDamageReporting(bool complete);
	virtual	void				BeginFrontBufferBatch();
	virtual	bool				EndFrontBufferBatch();

protected:
	virtual	void				_CopyBackToFront(/*const*/ BRegion& region);

	virtual	void				_DrawCursor(IntRect area) const;
	virtual	void				_FrontBufferChanged(int32 left, int32 top,
									int32 right, int32 bottom) const;

private:
			int					_OpenGraphicsDevice(int deviceNumber);
			bool				_RecursiveScan(const char* directory, int deviceNumber,
									int& count, char* _path);
			status_t			_OpenAccelerant(int device);
			status_t			_SetupDefaultHooks();
			void				_UpdateHooksAfterModeChange();
			status_t			_UpdateModeList();
			status_t			_UpdateFrameBufferConfig();
			status_t			_UpdateBackBuffer();
			void				_SetHasBackBuffer(bool hasBackBuffer);
			void				_ApplyDamageReportingLocked();
			BRect				_DrawingBounds() const;
			void				_RegionToRectParams(/*const*/ BRegion* region,
									uint32* count) const;
			uint32				_NativeColor(const rgb_color& color) const;
			status_t			_FindBestMode(const display_mode& compareMode,
									float compareAspectRatio,
									display_mode& modeFound,
									int32 *_diff = NULL) const;
			status_t			_SetFallbackMode(display_mode& mode) const;
			void				_SetSystemPalette();
			void				_SetGrayscalePalette();

	static	status_t			_DisplayThread(void* data);

private:
			int					fCardFD;
			image_id			fAccelerantImage;
			GetAccelerantHook	fAccelerantHook;
			engine_token*		fEngineToken;
			sync_token			fSyncToken;

			// required hooks - guaranteed to be valid
			accelerant_mode_count	fAccGetModeCount;
			get_mode_list			fAccGetModeList;
			get_frame_buffer_config	fAccGetFrameBufferConfig;
			set_display_mode		fAccSetDisplayMode;
			get_display_mode		fAccGetDisplayMode;
			get_pixel_clock_limits	fAccGetPixelClockLimits;

			// optional accelerant hooks
			get_timing_constraints	fAccGetTimingConstraints;
			propose_display_mode	fAccProposeDisplayMode;
			get_preferred_display_mode fAccGetPreferredDisplayMode;
			get_monitor_info		fAccGetMonitorInfo;
			get_edid_info			fAccGetEDIDInfo;
			set_cursor_shape		fAccSetCursorShape;
			set_cursor_bitmap		fAccSetCursorBitmap;
			move_cursor				fAccMoveCursor;
			show_cursor				fAccShowCursor;
			move_display_area		fAccMoveDisplay;

			// dpms hooks
			dpms_capabilities	fAccDPMSCapabilities;
			dpms_mode			fAccDPMSMode;
			set_dpms_mode		fAccSetDPMSMode;

			// power hooks
			accelerant_suspend	fAccSuspend;
			accelerant_resume	fAccResume;
			accelerant_set_internal_panel_power
								fAccSetInternalPanelPower;
			DisplayPowerState	fPowerState;

			// brightness hooks
			set_brightness		fAccSetBrightness;
			get_brightness		fAccGetBrightness;

			update_connected_displays fAccUpdateConnectedDisplays;

			// damage reporting hooks
			accelerant_flush_region	fAccFlushRegion;
			accelerant_set_damage_reporting fAccSetDamageReporting;
			BLocker				fDamageReportingLock;
			bool				fDamageReportingRequested;
			bool				fHasBackBuffer;
			accelerant_get_present_feedback fAccGetPresentFeedback;
			enum { kMaxFrontBatchRects = 64 };
	mutable	BLocker				fFrontBatchLock;
	mutable	int32				fFrontBatchDepth;
	mutable	uint32				fFrontBatchCount;
	mutable	fill_rect_params	fFrontBatchRects[kMaxFrontBatchRects];
			thread_id			fDisplayThread;
			sem_id				fDisplayQuitSem;
			bool				fInternalPanelOn;
			bool				fModeSetPending;

			// overlay hooks
			overlay_count				fAccOverlayCount;
			overlay_supported_spaces	fAccOverlaySupportedSpaces;
			overlay_supported_features	fAccOverlaySupportedFeatures;
			allocate_overlay_buffer		fAccAllocateOverlayBuffer;
			release_overlay_buffer		fAccReleaseOverlayBuffer;
			get_overlay_constraints		fAccGetOverlayConstraints;
			allocate_overlay			fAccAllocateOverlay;
			release_overlay				fAccReleaseOverlay;
			configure_overlay			fAccConfigureOverlay;

			// composition layer hooks
			accelerant_get_layer_capabilities fAccGetLayerCapabilities;
			accelerant_validate_layer_buffer fAccValidateLayerBuffer;
			accelerant_commit_layers	fAccCommitLayers;
			accelerant_capture_frame	fAccCaptureFrame;
			accelerant_layer_capabilities fLayerCaps;
	mutable	int32						fCommittedLayerCount;

			frame_buffer_config	fFrameBufferConfig;
			int					fModeCount;
			display_mode*		fModeList;

			ObjectDeleter<RenderingBuffer>
								fBackBuffer;
			ObjectDeleter<AccelerantBuffer>
								fFrontBuffer;

			display_mode		fDisplayMode;
			bool				fInitialModeSwitch;

			// Page flipping: the frame buffer has a second page below the
			// first, and frames are copied to the one not shown.
			BLocker				fFlipLock;
			bool				fPageFlippingWanted;
			bool				fHasSecondPage;
			bool				fFlipping;
			int32				fShownPage;
			int32				fWritePage;
			ObjectDeleter<AccelerantBuffer>
								fSecondPage;
			BRegion				fPageBehind;
				// what the hidden page misses of the shown one
			uint32				fKDLDepth;

			sem_id				fRetraceSemaphore;

	mutable	fill_rect_params*	fRectParams;
	mutable	uint32				fRectParamsCount;
	mutable	blit_params*		fBlitParams;
	mutable	uint32				fBlitParamsCount;
};

#endif // ACCELERANT_HW_INTERFACE_H
