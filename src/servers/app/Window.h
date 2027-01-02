/*
 * Copyright 2001-2020, Haiku, Inc.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		DarkWyrm, bpmagic@columbus.rr.com
 *		Adi Oanca, adioanca@gmail.com
 *		Stephan Aßmus, superstippi@gmx.de
 *		Axel Dörfler, axeld@pinc-software.de
 *		Brecht Machiels, brecht@mos6581.org
 *		Clemens Zeidler, haiku@clemens-zeidler.de
 *		Tri-Edge AI
 *		Jacob Secunda, secundja@gmail.com
 */
#ifndef WINDOW_H
#define WINDOW_H


#include "RegionPool.h"
#include "ServerWindow.h"
#include "View.h"
#include "WindowList.h"
#include "WindowShape.h"

#include <AutoDeleter.h>
#include <Locker.h>
#include <ObjectList.h>
#include <Referenceable.h>
#include <Region.h>
#include <String.h>


class Window;
class WindowBufferHWInterface;


typedef	BObjectList<Window>	StackWindows;


class WindowStack : public BReferenceable {
public:
								WindowStack(::Decorator* decorator);
								~WindowStack();

			void				SetDecorator(::Decorator* decorator);
			::Decorator*		Decorator();

	const	StackWindows&		WindowList() const { return fWindowList; }
	const	StackWindows&		LayerOrder() const { return fWindowLayerOrder; }

			Window*				TopLayerWindow() const;

			int32				CountWindows();
			Window*				WindowAt(int32 index);
			bool				AddWindow(Window* window,
									int32 position = -1);
			bool				RemoveWindow(Window* window);

			bool				MoveToTopLayer(Window* window);
			bool				Move(int32 from, int32 to);
private:
			ObjectDeleter< ::Decorator>
								fDecorator;

			StackWindows		fWindowList;
			StackWindows		fWindowLayerOrder;
};


namespace BPrivate {
	class PortLink;
};

class ClickTarget;
class ClientLooper;
class Decorator;
class Desktop;
class DrawingEngine;
class EventDispatcher;
class Screen;
class WindowBehaviour;
class WorkspacesView;

// TODO: move this into a proper place
#define AS_REDRAW 'rdrw'


class Window {
public:
								Window(const BRect& frame, const char *name,
									window_look look, window_feel feel,
									uint32 flags, uint32 workspaces,
									::ServerWindow* window,
									DrawingEngine* drawingEngine);
	virtual						~Window();

			status_t			InitCheck() const;

			BRect				Frame() const { return fFrame; }
			const char*			Title() const { return fTitle.String(); }

			window_anchor&		Anchor(int32 index);
			Window*				NextWindow(int32 index) const;
			Window*				PreviousWindow(int32 index) const;

			::Desktop*			Desktop() const { return fDesktop; }
			::Decorator*		Decorator() const;
			::ServerWindow*		ServerWindow() const { return fWindow; }
			::EventTarget&		EventTarget() const
									{ return fWindow->EventTarget(); }

			bool				ReloadDecor();
			// gDecorManager's generation when its decorator was made
			uint32				DecoratorGeneration() const
									{ return fDecoratorGeneration; }

			void				SetScreen(const ::Screen* screen);
			const ::Screen*		Screen() const;

			// setting and getting the "hard" clipping, you need to have
			// WriteLock()ed the clipping!
			void				SetClipping(BRegion* stillAvailableOnScreen);
			// you need to have ReadLock()ed the clipping!
			// When compositing, this is all the window can draw to, whether
			// other windows are in front of it or not.
	inline	BRegion&			VisibleRegion() { return fVisibleRegion; }
			BRegion&			VisibleContentRegion();

			// When compositing, the window's own buffer. It takes ownership.
			void				SetBufferInterface(
									WindowBufferHWInterface* interface);
			WindowBufferHWInterface* BufferInterface() const
									{ return fBufferInterface.Get(); }
			// Nothing of the window can be shown until it has first been drawn.
			bool				IsBufferReady() const { return fBufferReady; }
			// What the compositor shows of this window, on or off screen.
			const BRegion&		CompositeRegion() const
									{ return fCompositeRegion; }
			// The content region as of the last SetClipping(), which runs
			// with the window lock held for writing; the compositor reads
			// it holding the lock only for reading, so it must not use
			// GetContentRegion(), which may rebuild its cached region.
			const BRegion&		CompositeContentRegion() const
									{ return fCompositeContentRegion; }

			// Optional hardware composition layer overlay (external buffer)
			void				SetHardwareOverlay3D(uint32 imageId,
									uint32 srcWidth, uint32 srcHeight,
									uint32 flags = 0,
									const BRect& viewFrame = BRect());
			void				ClearHardwareOverlay3D();
			void				GetHardwareOverlay3D(uint32& imageId,
									uint32& srcWidth, uint32& srcHeight,
									uint32& flags, BRect& viewFrame) const;
			void				SetHardwareOverlay3DActive(bool active);
			void				DemoteHardwareOverlay3D(uint32 failedImageId);
			bool				IsHardwareOverlay3DActive() const;
			uint32				HardwareOverlay3DImageId() const
									{ return fHardwareOverlay3DImageId; }
			uint32				HardwareOverlay3DWidth() const
									{ return fHardwareOverlay3DWidth; }
			uint32				HardwareOverlay3DHeight() const
									{ return fHardwareOverlay3DHeight; }
			const WindowShape&	Shape() const { return fShape; }
			// What the client is drawing again in an update right now. Until
			// it is done, the compositor keeps what the screen showed there,
			// rather than the background the update started with. Empty when
			// there is no update, or it has taken too long, or, with maxHeld,
			// the window was held that long in updates one after the other,
			// in frames one after the other up to frame.
			void				GetUpdatingRegion(BRegion* region,
									bigtime_t maxHeld = 0, uint32 frame = 0);
			// Called by the compositor after each frame.
			void				FramePresented(uint32 frame);
			// When compositing, clicks go through what is cut off at a corner,
			// and through the clear pixels of a transparent window.
			bool				ShapeContains(const BPoint& where) const;
			// Whether the window's contents are mixed with what is behind it
			// by their own alpha: only on a composited desktop, and when the
			// window asked for it with B_TRANSPARENT_WINDOW.
			bool				IsTransparent() const
									{ return fBufferInterface.IsSet()
										&& (fFlags & B_TRANSPARENT_WINDOW)
											!= 0; }
			// The parts of the window that can be turned to glass by the glass
			// setting: its border and tab, and its content area. Both are
			// empty for windows that are never glass, such as the desktop.
			const BRegion&		GlassBorderRegion() const
									{ return fGlassBorderRegion; }
			const BRegion&		GlassContentRegion() const
									{ return fGlassContentRegion; }
			// The part of the window that is transparent, its content area.
			const BRegion&		TransparentRegion() const
									{ return fTransparentRegion; }
			// When the window can't be seen for a while, its buffer can go. It
			// comes back on its own when the window is shown and drawn again.
			// With \a keepContents, the buffer and its last picture stay, for
			// window previews, but nothing draws to it until it is shown.
			void				ReleaseBuffer(bool keepContents = false);
			bool				IsBufferKept() const { return fBufferKept; }
			// Where the buffer starts, relative to the window's frame, when its
			// clipping was last set.
			BPoint				BufferOffset() const { return fBufferOffset; }
			// When compositing, how much of what is behind the window shows
			// through it: 255 is opaque. Used while the window is dragged.
			void				SetCompositeAlpha(uint8 alpha);
			uint8				CompositeAlpha() const
									{ return fCompositeAlpha; }

			// TODO: not protected by a lock, but no one should need this anyways
			// make private? when used inside Window, it has the ReadLock()
			void				GetFullRegion(BRegion* region);
			void				GetBorderRegion(BRegion* region);
			void				GetContentRegion(BRegion* region);

			void				MoveBy(int32 x, int32 y, bool moveStack = true);
			void				ResizeBy(int32 x, int32 y,
									BRegion* dirtyRegion,
									bool resizeStack = true);
			void				SetOutlinesDelta(BPoint delta,
									BRegion* dirtyRegion);

			void				ScrollViewBy(View* view, int32 dx, int32 dy);

			void				SetTopView(View* topView);
			View*				TopView() const { return fTopView.Get(); }
			View*				ViewAt(const BPoint& where);

	virtual	bool				IsOffscreenWindow() const { return false; }

			void				GetEffectiveDrawingRegion(View* view,
									BRegion& region);
			bool				DrawingRegionChanged(View* view) const;

			// generic version, used by the Desktop
			void				ProcessDirtyRegion(const BRegion& dirtyRegion,
									const BRegion& exposeRegion);
			void				ProcessDirtyRegion(const BRegion& exposeRegion)
									{ ProcessDirtyRegion(exposeRegion, exposeRegion); }
			void				RedrawDirtyRegion();

			// can be used from inside classes that don't
			// need to know about Desktop (first version uses Desktop)
			void				MarkDirty(BRegion& regionOnScreen);
			// these versions do not use the Desktop
			void				MarkContentDirty(BRegion& dirtyRegion,
									BRegion& exposeRegion);
			void				MarkContentDirtyAsync(BRegion& dirtyRegion);
			// shortcut for invalidating just one view
			void				InvalidateView(View* view, BRegion& viewRegion);

			void				DisableUpdateRequests();
			void				EnableUpdateRequests();

			void				BeginUpdate(BPrivate::PortLink& link);
			void				EndUpdate();
			bool				InUpdate() const
									{ return fInUpdate; }

			bool				NeedsUpdate() const
									{ return fUpdateRequested; }

			DrawingEngine*		GetDrawingEngine() const
									{ return fDrawingEngine.Get(); }

			// managing a region pool
			::RegionPool*		RegionPool()
									{ return &fRegionPool; }
	inline	BRegion*			GetRegion()
									{ return fRegionPool.GetRegion(); }
	inline	BRegion*			GetRegion(const BRegion& copy)
									{ return fRegionPool.GetRegion(copy); }
	inline	void				RecycleRegion(BRegion* region)
									{ fRegionPool.Recycle(region); }

			void				CopyContents(BRegion* region,
									int32 xOffset, int32 yOffset);

			bool				BeginDrag(BPoint where);

			void				MouseDown(BMessage* message, BPoint where,
									const ClickTarget& lastClickTarget,
									int32& clickCount,
									ClickTarget& _clickTarget);
			void				MouseUp(BMessage* message, BPoint where,
									int32* _viewToken);
			void				MouseMoved(BMessage* message, BPoint where,
									int32* _viewToken, bool isLatestMouseMoved,
									bool isFake);

			void				ModifiersChanged(int32 modifiers);

			// some hooks to inform the client window
			// TODO: move this to ServerWindow maybe?
			void				WorkspaceActivated(int32 index, bool active);
			void				WorkspacesChanged(uint32 oldWorkspaces,
									uint32 newWorkspaces);
			void				Activated(bool active);

			// changing some properties
			void				SetTitle(const char* name, BRegion& dirty);

			void				SetFocus(bool focus);
			bool				IsFocus() const { return fIsFocus; }

			void				SetHidden(bool hidden);
	inline	bool				IsHidden() const { return fHidden; }

			void				SetShowLevel(int32 showLevel);
	inline	int32				ShowLevel() const { return fShowLevel; }

			void				SetMinimized(bool minimized);
	inline	bool				IsMinimized() const { return fMinimized; }

			void				SetCurrentWorkspace(int32 index)
									{ fCurrentWorkspace = index; fPriorWorkspace = index; }
			int32				CurrentWorkspace() const
									{ return fCurrentWorkspace; }
			bool				IsVisible() const;

			void				SetPriorWorkspace(int32 index)
									{ fPriorWorkspace = index; }
			int32				PriorWorkspace() const
									{ return fPriorWorkspace; }

			bool				IsDragging() const;
			bool				IsResizing() const;

			void				SetSizeLimits(int32 minWidth, int32 maxWidth,
									int32 minHeight, int32 maxHeight);

			void				GetSizeLimits(int32* minWidth, int32* maxWidth,
									int32* minHeight, int32* maxHeight) const;

								// 0.0 -> left .... 1.0 -> right
			bool				SetTabLocation(float location, bool isShifting,
									BRegion& dirty);
			float				TabLocation() const;

			bool				SetDecoratorSettings(const BMessage& settings,
													 BRegion& dirty);
			bool				GetDecoratorSettings(BMessage* settings);

			void				HighlightDecorator(bool active);

			void				FontsChanged(BRegion* updateRegion);
			void				ColorsChanged(BRegion* updateRegion);

			void				SetLook(window_look look,
									BRegion* updateRegion);
			void				SetFeel(window_feel feel);
			void				SetFlags(uint32 flags, BRegion* updateRegion);

			window_look			Look() const { return fLook; }
			window_feel			Feel() const { return fFeel; }
			uint32				Flags() const { return fFlags; }

			// window manager stuff
			uint32				Workspaces() const { return fWorkspaces; }
			void				SetWorkspaces(uint32 workspaces)
									{ fWorkspaces = workspaces; }
			bool				InWorkspace(int32 index) const;

			bool				SupportsFront();

			bool				IsModal() const;
			bool				IsFloating() const;
			bool				IsNormal() const;

			bool				HasModal() const;

			Window*				Frontmost(Window* first = NULL,
									int32 workspace = -1);
			Window*				Backmost(Window* first = NULL,
									int32 workspace = -1);

			bool				AddToSubset(Window* window);
			void				RemoveFromSubset(Window* window);
			bool				HasInSubset(const Window* window) const;
			bool				SameSubset(Window* window);
			uint32				SubsetWorkspaces() const;
			bool				InSubsetWorkspace(int32 index) const;

			bool				HasWorkspacesViews() const
									{ return fWorkspacesViewCount != 0; }
			void				AddWorkspacesView()
									{ fWorkspacesViewCount++; }
			void				RemoveWorkspacesView()
									{ fWorkspacesViewCount--; }
			void				FindWorkspacesViews(
									BObjectList<WorkspacesView>& list) const;

	static	bool				IsValidLook(window_look look);
	static	bool				IsValidFeel(window_feel feel);
	static	bool				IsModalFeel(window_feel feel);
	static	bool				IsFloatingFeel(window_feel feel);

	static	uint32				ValidWindowFlags();
	static	uint32				ValidWindowFlags(window_feel feel);

			// Window stack methods.
			WindowStack*		GetWindowStack();

			bool				DetachFromWindowStack(
									bool ownStackNeeded = true);
			bool				AddWindowToStack(Window* window);
			Window*				StackedWindowAt(const BPoint& where);
			Window*				TopLayerStackWindow();

			int32				PositionInStack() const;
			bool				MoveToTopStackLayer();
			bool				MoveToStackPosition(int32 index,
									bool isMoving);
protected:
			void				_ShiftPartOfRegion(BRegion* region,
									BRegion* regionToShift, int32 xOffset,
									int32 yOffset);

			// different types of drawing
			void				_TriggerContentRedraw(BRegion& dirty,
									const BRegion& expose = BRegion());
			void				_DrawBorder();

			// handling update sessions
			void				_TransferToUpdateSession(
									BRegion* contentDirtyRegion);
			void				_SendUpdateMessage();

			void				_UpdateContentRegion();

			void				_ObeySizeLimits();
			void				_PropagatePosition();

			BString				fTitle;
			// TODO: no fp rects anywhere
			BRect				fFrame;
			const ::Screen*		fScreen;

			window_anchor		fAnchor[kListCount];

			// the visible region is only recalculated from the
			// Desktop thread, when using it, Desktop::ReadLockClipping()
			// has to be called

			BRegion				fVisibleRegion;
			BRegion				fVisibleContentRegion;

			// Our part of the "global" dirty region (what needs to be redrawn).
			// It is calculated from the desktop thread, but we can write to it when we read locked
			// the clipping, since it is local and the desktop thread is blocked.
			BRegion				fDirtyRegion;

			// Subset of the dirty region that is newly exposed. While the dirty region is merely
			// showing out of date data on screen, this subset of it is showing remains of other
			// windows. To avoid glitches, it must be set to a reasonable state as fast as possible,
			// without waiting for a roundtrip to the window's Draw() methods. So it will be filled
			// using background color and view bitmap, which can all be done without leaving
			// app_server.
			BRegion				fExposeRegion;

			// caching local regions
			BRegion				fContentRegion;
			BRegion				fEffectiveDrawingRegion;

			bool				fVisibleContentRegionValid : 1;
			bool				fContentRegionValid : 1;
			bool				fEffectiveDrawingRegionValid : 1;

			::RegionPool		fRegionPool;

			BObjectList<Window> fSubsets;

			ObjectDeleter<WindowBehaviour>
								fWindowBehaviour;
			ObjectDeleter<View>	fTopView;
			::ServerWindow*		fWindow;
			ObjectDeleter<DrawingEngine>
								fDrawingEngine;
			::Desktop*			fDesktop;

			// The synchronization, which client drawing commands
			// belong to the redraw of which dirty region is handled
			// through an UpdateSession. When the client has
			// been informed that it should redraw stuff, then
			// this is the current update session. All new
			// redraw requests from the Desktop will go
			// into the pending update session.
	class UpdateSession {
	public:
									UpdateSession();

				void				Include(BRegion* additionalDirty);
				void				Exclude(BRegion* dirtyInNextSession);

		inline	BRegion&			DirtyRegion()
										{ return fDirtyRegion; }

				void				MoveBy(int32 x, int32 y);

				void				SetUsed(bool used);
		inline	bool				IsUsed() const
										{ return fInUse; }

	private:
				BRegion				fDirtyRegion;
				bool				fInUse;
	};

			UpdateSession		fUpdateSessions[2];
			UpdateSession*		fCurrentUpdateSession;
			UpdateSession*		fPendingUpdateSession;
			// these two flags are supposed to ensure a sane
			// and consistent update session
			bool				fUpdateRequested : 1;
			bool				fInUpdate : 1;
			bool				fUpdatesEnabled : 1;

			bool				fHidden : 1;
			int32				fShowLevel;
			bool				fMinimized : 1;
			bool				fIsFocus : 1;

			window_look			fLook;
			window_feel			fFeel;
			uint32				fOriginalFlags;
			uint32				fFlags;
			uint32				fWorkspaces;
			int32				fCurrentWorkspace;
			int32				fPriorWorkspace;

			int32				fMinWidth;
			int32				fMaxWidth;
			int32				fMinHeight;
			int32				fMaxHeight;

			int32				fWorkspacesViewCount;

		friend class DecorManager;

private:
			WindowStack*		_InitWindowStack();

			BReference<WindowStack>		fCurrentStack;

			// Only used when compositing. Last, to keep the place of the others
			// for decorator add-ons built against older headers.
			ObjectDeleter<WindowBufferHWInterface>
								fBufferInterface;
			BRegion				fCompositeRegion;
			WindowShape			fShape;
			BPoint				fBufferOffset;
			bool				fBufferReady;
			bool				fBufferLost;
			bool				fBufferKept;
			bool				fHasRoundedCorners;
			uint8				fCompositeAlpha;
			BRegion				fTransparentRegion;

			// After those, for the same reason.
			uint32				fDecoratorGeneration;
			BRegion				fGlassBorderRegion;
			BRegion				fGlassContentRegion;

			// What the client is redrawing right now, and since when, for
			// GetUpdatingRegion(); the compositor reads it with the window
			// lock held only for reading.
			BLocker				fUpdatingLock;
			BRegion				fUpdatingRegion;
			bigtime_t			fUpdatingSince;
			// since when it is held in one update after the other, or 0, and
			// the frame it was last held in
			bigtime_t			fHeldSince;
			uint32				fHeldFrame;
			// The background drawn to newly exposed parts, which has to
			// reach the screen at once.
			BRegion				fExposedRegion;
			// The next update waits until the compositor has shown the last
			// one: kUpdateWaiting until frame fUpdateFrame, then kUpdateDue.
			int32				fDeferredUpdate;
			uint32				fUpdateFrame;
			// See CompositeContentRegion().
			BRegion				fCompositeContentRegion;

			// Optional hardware composition layer metadata (kept last for ABI).
			mutable BLocker		fOverlay3DLock;
			uint32				fHardwareOverlay3DImageId;
			uint32				fHardwareOverlay3DWidth;
			uint32				fHardwareOverlay3DHeight;
			uint32				fHardwareOverlay3DFlags;
			BRect				fHardwareOverlay3DFrame;
			int32				fHardwareOverlay3DActive;
};


#endif // WINDOW_H
