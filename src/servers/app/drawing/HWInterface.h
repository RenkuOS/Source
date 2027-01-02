/*
 * Copyright 2005-2012, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 */
#ifndef HW_INTERFACE_H
#define HW_INTERFACE_H


#include <AutoDeleter.h>
#include <Accelerant.h>
#include <GraphicsCard.h>
#include <List.h>
#include <Locker.h>
#include <OS.h>
#include <Region.h>

#include <video_overlay.h>

#include <new>

#include "IntRect.h"
#include "MultiLocker.h"
#include "ServerCursor.h"


class BString;
class DrawingEngine;
class EventStream;
class Overlay;
class RenderingBuffer;
class ServerBitmap;


// RenkuOS: collects the parts of the screen that changed, for a client that
// copies the screen, such as a remote desktop server. HWInterface adds to it
// from Invalidate(). It is only touched with HWInterface's observer lock
// held.
class ScreenObserver {
public:
								ScreenObserver() : fAll(true) {}

			void				Include(const BRect& frame)
									{
										if (fAll)
											return;
										fDirty.Include(frame);
										// A reader that falls behind gets
										// one larger rectangle instead of
										// an ever longer list.
										if (fDirty.CountRects() > 256)
											fDirty.Set(fDirty.Frame());
									}
			void				IncludeAll()
									{ fAll = true; fDirty.MakeEmpty(); }

private:
	friend class HWInterface;

			BRegion				fDirty;
			bool				fAll;
};


class HWInterfaceListener {
public:
								HWInterfaceListener();
	virtual						~HWInterfaceListener();

	virtual	void				FrameBufferChanged() {};
		// Informs a downstream DrawingEngine of a changed framebuffer.

	virtual	void				ScreenChanged(HWInterface* interface) {};
		// Informs an upstream client of a changed screen configuration.

	virtual	void				DisplaysChanged(HWInterface* interface) {};
		// Informs an upstream client that a display was connected or
		// disconnected; the mode list is new.
};


class HWInterface : protected MultiLocker {
public:
								HWInterface();
	virtual						~HWInterface();

	// locking
			bool				LockParallelAccess() { return ReadLock(); }
#if DEBUG
			bool				IsParallelAccessLocked() const
									{ return IsReadLocked(); }
#endif
			void				UnlockParallelAccess() { ReadUnlock(); }

			bool				LockExclusiveAccess() { return WriteLock(); }
			bool				IsExclusiveAccessLocked()
									{ return IsWriteLocked(); }
			void				UnlockExclusiveAccess() { WriteUnlock(); }

	// You need to WriteLock
	virtual	status_t			Initialize();
	virtual	status_t			Shutdown() = 0;

	// allocating a DrawingEngine attached to this HWInterface
	virtual	DrawingEngine*		CreateDrawingEngine();

	// creating an event stream specific for this HWInterface
	// returns NULL when there is no specific event stream necessary
	virtual	EventStream*		CreateEventStream();

	// screen mode stuff
	virtual	status_t			SetMode(const display_mode& mode) = 0;
	virtual	void				GetMode(display_mode* mode) = 0;

	virtual status_t			GetDeviceInfo(accelerant_device_info* info) = 0;
	virtual status_t			GetModeList(display_mode** _modeList,
									uint32* _count) = 0;
	virtual status_t			GetPixelClockLimits(display_mode* mode,
									uint32* _low, uint32* _high) = 0;
	virtual status_t			GetTimingConstraints(display_timing_constraints*
									constraints) = 0;
	virtual status_t			ProposeMode(display_mode* candidate,
									const display_mode* low,
									const display_mode* high) = 0;
	virtual	status_t			GetPreferredMode(display_mode* mode);
	virtual status_t			GetMonitorInfo(monitor_info* info);

	virtual sem_id				RetraceSemaphore() = 0;
	virtual status_t			WaitForRetrace(
									bigtime_t timeout = B_INFINITE_TIMEOUT) = 0;
	virtual status_t			GetPresentFeedback(
									accelerant_present_feedback* feedback)
									{ return B_NOT_SUPPORTED; }

	virtual status_t			SetDPMSMode(uint32 state) = 0;
	virtual uint32				DPMSMode() = 0;
	virtual uint32				DPMSCapabilities() = 0;

	virtual status_t			Suspend() { return B_NOT_SUPPORTED; }
	virtual status_t			Resume() { return B_NOT_SUPPORTED; }
	virtual status_t			SetInternalPanelPower(bool enabled)
									{ return B_NOT_SUPPORTED; }

	virtual status_t			SetBrightness(float) = 0;
	virtual status_t			GetBrightness(float*) = 0;

	virtual status_t			GetAccelerantPath(BString& path);
	virtual status_t			GetDriverPath(BString& path);

	// screen rotation, in degrees clockwise: the drawing buffer is turned by
	// it on the way to the screen, and is as wide as the screen is high when
	// it is 90 or 270
	virtual	status_t			SetRotation(int32 degrees);
	virtual	bool				InternalPanelOn() const { return true; }
	virtual	bool				ModeSetPending() const { return false; }
									// the displays changed: even the same mode
									// has to be set again
								// whether a built-in panel (and its touch
								// screen) shows the picture
			int32				Rotation() const { return fRotation; }
	static	bool				IsValidRotation(int32 degrees);
	static	void				RotateMode(display_mode& mode, int32 degrees);

	// cursor handling (these do their own Read/Write locking)
			ServerCursorReference Cursor() const;
			ServerCursorReference CursorAndDragBitmap() const;
	virtual	void				SetCursor(ServerCursor* cursor);
	virtual	void				SetCursorVisible(bool visible);
			bool				IsCursorVisible();
	virtual	void				ObscureCursor();
	virtual	void				MoveCursorTo(float x, float y);
			BPoint				CursorPosition();

	virtual	void				SetDragBitmap(const ServerBitmap* bitmap,
									const BPoint& offsetFromCursor);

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

	// composition layers (atomic external buffer planes)
	virtual status_t			GetLayerCapabilities(
									accelerant_layer_capabilities* caps)
									{ return B_NOT_SUPPORTED; }
	virtual status_t			ValidateLayerBuffer(
									accelerant_buffer_handle buffer,
									team_id ownerTeam)
									{ return B_NOT_SUPPORTED; }
	virtual status_t			CommitLayers(const accelerant_layer* layers,
									const team_id* ownerTeams, uint32 count,
									uint64* _sequence = NULL)
									{ return B_NOT_SUPPORTED; }
	virtual bool				SupportsCompositionLayers() const
									{ return false; }
	virtual bool				SupportsUnderlayLayers() const
									{ return false; }
	virtual bool				SupportsDeferredLayerPresent() const
									{ return false; }
	virtual bool				SupportsLayerCapture() const
									{ return false; }
	virtual bool				HasActiveCompositionLayers() const
									{ return false; }
	virtual status_t			CaptureFrame(void* buffer, uint32 bytesPerRow,
									const fill_rect_params& source,
									uint32 width, uint32 height,
									color_space space)
									{ return B_NOT_SUPPORTED; }
	virtual status_t			CaptureLayerBuffer(
									accelerant_buffer_handle buffer,
									team_id ownerTeam, uint32 flags,
									void* dst, uint32 bytesPerRow,
									uint32 width, uint32 height,
									color_space space)
									{ return B_NOT_SUPPORTED; }

	// frame buffer access (you need to ReadLock!)
			RenderingBuffer*	DrawingBuffer() const;
	virtual	RenderingBuffer*	FrontBuffer() const = 0;
	virtual	RenderingBuffer*	BackBuffer() const = 0;
	virtual	bool				IsDoubleBuffered() const = 0;

	// Invalidate is used for scheduling an area for updating
	virtual	status_t			InvalidateRegion(const BRegion& region);
	virtual	status_t			Invalidate(const BRect& frame);
	// while CopyBackToFront() actually performs the operation
	virtual	status_t			CopyBackToFront(const BRect& frame);

	// A finished frame: where the screen can flip between two pages, it is
	// copied to the hidden one, which is shown from the next retrace on.
	virtual	status_t			PresentRegion(const BRegion& region);
	// The drawing buffer has a frame that isn't on the screen yet. The
	// cursor is drawn from the drawing buffer: until the frame is presented,
	// it is only moved, and the frame then draws it where it is.
			void				SetFramePending();
	// The frame isn't presented after all.
			void				CancelPendingFrame();
	virtual	void				SetPageFlipping(bool enable) {}
	// Whether every change to the front buffer is reported through
	// _FrontBufferChanged() and nothing else writes it. Thread safe.
	virtual	void				SetDamageReporting(bool complete) {}
	// Batch multiple _FrontBufferChanged() calls into a single accelerant
	// flush_region wake so multi-rect copies and composition layers flip
	// atomically in one VSync.
	virtual	void				BeginFrontBufferBatch() {}
	virtual	bool				EndFrontBufferBatch() { return false; }

protected:
	virtual	void				_CopyBackToFront(/*const*/ BRegion& region);
	// Adds where the cursor was and is now, while a frame was pending, to
	// \a update. The floating overlays lock must be held.
			void				_TakeCursorDamage(BRegion& update);

public:
	// TODO: Just a quick and primitive way to get single buffered mode working.
	// Later, the implementation should be smarter, right now, it will
	// draw the cursor for almost every drawing operation.
	// It seems to me BeOS hides the cursor (in laymans words) before
	// BView::Draw() is called (if the cursor is within that views clipping region),
	// then, after all drawing commands that triggered have been carried out,
	// it shows the cursor again. This approach would have the advantage of
	// the code not cluttering/slowing down DrawingEngine.
	// For now, we hide the cursor for any drawing operation that has
	// a bounding box containing the cursor (in DrawingEngine) so
	// the cursor hiding is completely transparent from code using DrawingEngine.
	// ---
	// NOTE: Investigate locking for these! The client code should already hold a
	// ReadLock, but maybe these functions should acquire a WriteLock!
			bool				HideFloatingOverlays(const BRect& area);
			bool				HideFloatingOverlays();
			void				ShowFloatingOverlays();

	// The software cursor is drawn from the drawing buffer. While a
	// compositor builds a frame there, it keeps the cursor from showing the
	// frame half built.
			bool				LockFloatingOverlays()
									{ return fFloatingOverlaysLock.Lock(); }
			void				UnlockFloatingOverlays()
									{ fFloatingOverlaysLock.Unlock(); }

	// Listener support
			bool				AddListener(HWInterfaceListener* listener);
			void				RemoveListener(HWInterfaceListener* listener);
			void				SetDisplaysListener(
									HWInterfaceListener* listener);

	// RenkuOS: screen observers. TakeScreenChanges() moves what changed
	// since the last call into region, or sets all when the whole screen
	// has to be read again.
			bool				AddScreenObserver(ScreenObserver* observer);
			void				RemoveScreenObserver(ScreenObserver* observer);
			void				TakeScreenChanges(ScreenObserver* observer,
									BRegion& region, bool& all);
			void				IncludeAllScreenChanges(
									ScreenObserver* observer);
			// Changes whenever the cursor shape changes.
			int32				CursorGeneration() const
									{ return atomic_get(
										(int32*)&fCursorGeneration); }

protected:
	// implement this in derived classes
	virtual	void				_DrawCursor(IntRect area) const;

	// does the actual transfer and handles color space conversion
			void				_CopyToFront(uint8* src, uint32 srcBPR, int32 x,
									int32 y, int32 right, int32 bottom) const;
	// the front buffer changed in the given rectangle (inclusive)
	virtual	void				_FrontBufferChanged(int32 left, int32 top,
									int32 right, int32 bottom) const {}
			void				_CopyToFrontRotated(const uint8* src,
									uint32 srcBPR, int32 x, int32 y,
									int32 right, int32 bottom) const;

			IntRect				_CursorFrame() const;
			void				_RestoreCursorArea() const;
			void				_AdoptDragBitmap();

			void				_NotifyFrameBufferChanged();
			void				_NotifyScreenChanged();
			void				_NotifyDisplaysChanged();

	static	bool				_IsValidMode(const display_mode& mode);

			// If we draw the cursor somewhere in the drawing buffer,
			// we need to backup its contents before drawing, so that
			// we can restore that area when the cursor needs to be
			// drawn somewhere else.
			struct buffer_clip {
				buffer_clip(int32 width, int32 height)
				{
					bpr = width * 4;
					if (bpr > 0 && height > 0)
						buffer = new(std::nothrow) uint8[bpr * height];
					else
						buffer = NULL;
					left = 0;
					top = 0;
					right = -1;
					bottom = -1;
					cursor_hidden = true;
				}

				~buffer_clip()
				{
					delete[] buffer;
				}

				uint8*			buffer;
				int32			left;
				int32			top;
				int32			right;
				int32			bottom;
				int32			bpr;
				bool			cursor_hidden;
			};

			ObjectDeleter<buffer_clip>
								fCursorAreaBackup;
	mutable	BLocker				fFloatingOverlaysLock;
			bool				fFramePending;
			BRegion				fPendingCursorDamage;

			ServerCursorReference
								fCursor;
			BReference<ServerBitmap>
								fDragBitmap;
			BPoint				fDragBitmapOffset;
			ServerCursorReference
								fCursorAndDragBitmap;
			bool				fCursorVisible;
			bool				fCursorObscured;
			bool				fHardwareCursorEnabled;
			BPoint				fCursorLocation;

			BRect				fTrackingRect;

			int					fVGADevice;
			int32				fRotation;

private:
			void				_ScreenChanged(const BRect& frame);
			void				_WholeScreenChanged();

			BList				fListeners;
			BLocker				fListenerLock;
				// ServerWindows add and remove listeners from their own
				// threads
			HWInterfaceListener* fDisplaysListener;
				// the screen's listener; lives as long as this interface

			BLocker				fScreenObserverLock;
			BList				fScreenObservers;
			int32				fScreenObserverCount;
			int32				fCursorGeneration;
};

#endif // HW_INTERFACE_H
