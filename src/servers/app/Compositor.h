/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef COMPOSITOR_H
#define COMPOSITOR_H


#include <vector>

#include <Accelerant.h>
#include <GraphicsDefs.h>
#include <Locker.h>
#include <OS.h>
#include <Rect.h>
#include <Region.h>

#include "GlassBlur.h"


class Desktop;
class HWInterface;
class RenderingBuffer;
class Window;
class WindowWobble;


/*!	Builds the screen from the windows' off-screen buffers.

	Windows draw into a WindowBuffer. Whatever they have drawn, and whatever
	changes on the desktop, is passed here as damage: the compositor draws these
	parts of the screen again from the buffers, and no application is involved.

	It does so on a thread of its own, at most once for every refresh of the
	screen, and after the vertical retrace where the driver can wait for it. So
	what is drawn many times per frame only reaches the screen once. Where
	much of the screen changes, it is cut into bands, which are drawn by one
	thread for each processor.

	Parts of windows can be glass: what is behind them is blurred before they
	are laid over it. The glass setting turns window borders, or whole
	windows, to glass.
*/
class Compositor {
public:
								Compositor(Desktop* desktop);
								~Compositor();

			status_t			InitCheck() const;

			// Notes what has to be drawn again. This can be called from
			// anywhere, and doesn't wait for anything.
			void				Composite(const BRegion& damage);

			// Schedules a hardware layer-only update (swapchain flip or
			// same-token poke) without re-compositing unchanged 2D pixels.
			void				SyncOverlaysOnly();

			// The frame that will show what is passed to Composite() from now
			// on. Windows hear about each frame through FramePresented().
			uint32				NextFrame();

			// Held while a frame is drawn: what is changed with it held is
			// seen by the next frame as a whole.
			bool				Lock() { return fLock.Lock(); }
			void				Unlock() { fLock.Unlock(); }

			// Draws what is due right now, for reading back what is on the
			// screen. No window lock may be held.
			void				Flush();

			// An application has taken over the screen, and this returns when
			// nothing will touch it anymore. What happens from now on is drawn
			// when it gives the screen back with ScreenReleased().
			void				ScreenTaken();
			void				ScreenReleased();

			// To be called with the window lock held for writing, when the
			// clipping of the windows has been rebuilt: finds out what has
			// changed since the last time, and composites these parts.
			void				SceneChanged();

			// A window is being dragged, grabbed at the given point of its
			// frame: it wobbles until it has been let go and has come to rest.
			// The wobbliness goes from 0 to 100.
			void				StartWobble(Window* window, BPoint grab,
									uint8 wobbliness,
									const BPoint* initialOrigin = NULL);
			void				ReleaseWobble(Window* window);
			// The window's zoom button has been clicked: once the application
			// has zoomed it, it wobbles into its new frame.
			void				StartZoomWobble(Window* window,
									uint8 wobbliness);
			// The window is being minimized: it pours into the given point.
			// To be called with all windows locked, before it is hidden.
			void				StartMinimizeLamp(Window* window,
									BPoint point);
			// The window is being shown again, by a click at the given point:
			// once it has drawn itself, it pours out of the point.
			void				StartRestoreLamp(Window* window,
									BPoint point);
			// The window is going away.
			void				ForgetWobble(Window* window);

			// Compositor-native per-window live zoom/reposition transforms.
			struct TransformInput {
				Window*			window;
				BRect			targetFrame;
				uint8			alpha;
				int32			zOrder;
			};
			void				SetWindowTransforms(team_id ownerTeam,
									const TransformInput* inputs, int32 count,
									uint32 durationMs);
			void				ForgetWindowTransform(Window* window);

			// What the glass setting says: 0 for no glass, 1 for window
			// borders, 2 for whole windows; and how opaque, in percent, what
			// is turned to glass is laid over the blur.
			void				SetGlass(uint8 glass, uint8 opacity);

private:
			struct Wobble;
			struct Transform;
			struct SceneEntry {
				const Window*	window;
				BRect			frame;
				BPoint			origin;
			};
			struct Layer {
				Window*			window;
				BRegion			region;
				BRegion			shadow;
				uint8			alpha;
				Wobble*			wobble;
				Transform*		transform;
				BRect			transformSrcBounds;
				// The parts drawn by themselves, for a window that isn't
				// wobbling
				BRegion			opaque;
				BRegion			underlayPunch;
				BRegion			clear;
				BRegion			edge;
				// Where what is behind is blurred first, and the part that is
				// turned to glass by the setting, laid over it at tintAlpha
				BRegion			glass;
				BRegion			tinted;
				uint8			tintAlpha;
			};

			struct PendingOverlays {
				static const uint32 kMax = 32;
				accelerant_layer layers[kMax];
				team_id			teams[kMax];
				uint32			count;
				bool			dirty;
				PendingOverlays() : count(0), dirty(false) {}
			};

	static	status_t			_ThreadEntry(void* data);
			void				_Run();
			bool				_WaitForFrame(bigtime_t timeout);
			bigtime_t			_RefreshInterval();
			void				_CompositeDamage(BRegion* present = NULL,
									PendingOverlays* pendingOverlays = NULL);
			void				_Composite(const BRegion& damage,
									const BRegion& moved,
									BRegion* present = NULL,
									PendingOverlays* pendingOverlays = NULL,
									bool allowOverlayRecovery = true);
			void				_Present(const BRegion& region,
									const PendingOverlays* pendingOverlays);
			void				_CollectOverlaysOnly(
									PendingOverlays* pendingOverlays);
			uint32				_CollectHardware3DOverlays(
									HWInterface* interface,
									RenderingBuffer* target,
									accelerant_layer* outLayers,
									team_id* outTeams, uint32 maxOut,
									BRegion& underlayRegion);
			status_t			_CommitPendingLayers(HWInterface* interface,
									const accelerant_layer* layers,
									const team_id* teams, uint32 count,
									bool deferPresent = false);
			void				_RecoverFailedLayerCommit(
									HWInterface* interface,
									const accelerant_layer* layers,
									const team_id* teams, uint32 count,
									bool acquireWindowLock);
			void				_PunchUnderlay(RenderingBuffer* target,
									const BRegion& region);

	static	status_t			_HelperEntry(void* data);
			void				_Help();
			void				_DrawBands(const BRegion& damage);
			void				_DrawNextBands(
									std::vector<uint8>& shadowColumns);
			void				_DrawBand(const BRect& band,
									std::vector<uint8>& shadowColumns);

			void				_Fill(RenderingBuffer* target,
									const BRegion& region, const rgb_color& color);
			void				_Copy(RenderingBuffer* target, Window* window,
									const BRegion& region);
			void				_Blend(RenderingBuffer* target, Window* window,
									const BRegion& region, uint8 alpha);
			void				_BlendPixels(RenderingBuffer* target,
									Window* window, const BRegion& region,
									uint8 alpha);
			void				_BlendEdges(RenderingBuffer* target,
									Window* window, const BRegion& region,
									uint8 alpha);
			void				_DrawShadow(RenderingBuffer* target,
									Window* window, const BRegion& region,
									std::vector<uint8>& columns);

			void				_ScheduleFrame();
			void				_DamageMoved(const BRegion& damage);
			void				_EraseTransform(size_t index, BRegion& damage,
									bool includeNative);
			void				_RetargetTransform(Transform* tf,
									const BRect& targetFrame, uint8 targetAlpha,
									bigtime_t now, bigtime_t durationUs,
									bool clearing, BRegion& damage);
			bool				_StepWobbles();
			bool				_StepTransforms();
			bool				_StepLamp(Wobble* wobble, bigtime_t now,
									BRegion& damage);
			Wobble*				_WobbleFor(const Window* window) const;
			Transform*			_TransformFor(const Window* window) const;
			void				_DrawTransformed(RenderingBuffer* target,
									const Layer* layer,
									const BRegion& region) const;
			Wobble*				_NewWobble(Window* window);
			void				_WobbleMesh(const Wobble* wobble,
									BPoint* points, int32& columns,
									int32& rows) const;
			void				_InitWobble(Wobble* wobble, bigtime_t now);
			void				_InitWobbleMasks(Wobble* wobble);
			bool				_WobbleBufferMoved(const Wobble* wobble,
									Window* window) const;
			void				_UpdateWobbleArea(Wobble* wobble);
			void				_DrawWobble(RenderingBuffer* target,
									Window* window, const Wobble* wobble,
									const BRegion& region, uint8 alpha);
			void				_FillTriangle(RenderingBuffer* target,
									const Wobble* wobble, const uint8* pixels,
									uint32 bytesPerRow,
									const clipping_rect& clip,
									const BPoint* points,
									const BPoint* sources, uint8 alpha);

			struct GlassWindow {
				Window*			window;
				BRect			bounds;
				// Whether it is close enough to the damage for its glass to
				// matter. Only then are the regions found out.
				bool			nearby;
				BRegion			glass;
				BRegion			tinted;
				// The part of the glass that can be seen, or that glass in
				// front of it blurs
				BRegion			visible;
			};

			void				_GetGlass(Window* window, BRegion& glass,
									BRegion& tinted) const;
			void				_GetGlassDamage(const BRegion& damage,
									BRegion& changed, BRegion& drawn,
									BRegion& glassReach);
			const GlassWindow*	_GlassFor(const Window* window,
									size_t& index) const;
			void				_SavePixels(RenderingBuffer* target,
									const BRegion& region,
									std::vector<uint32>& pixels);
			void				_RestorePixels(RenderingBuffer* target,
									const BRegion& region,
									const std::vector<uint32>& pixels);
			void				_Blur(RenderingBuffer* target,
									const BRegion& region);
			void				_MixEdges(RenderingBuffer* target,
									Window* window, const BRegion& region,
									const std::vector<uint32>& sharp);

private:
			Desktop*			fDesktop;
			BLocker				fLock;
			BLocker				fPresentLock;

			BLocker				fDamageLock;
			BRegion				fDamage;
			// What changed because windows moved, appeared or went away
			BRegion				fMoved;
			uint32				fFrame;
			bool				fWakePending;
			bool				fOverlaysOnlyDirty;
			sem_id				fWakeSem;
			thread_id			fThread;
			volatile bool		fQuit;
			bigtime_t			fNextFrame;
			bool				fUsesRetrace;
			// With the retrace: when the last one was seen, the time between
			// two as measured, what a build takes, and how long a window may
			// be left as it was while it draws again
			bigtime_t			fLastRetrace;
			bigtime_t			fMeasuredInterval;
			bigtime_t			fBuildTime;
			bigtime_t			fMaxHeld;
			bool				fReportedPacing;

			std::vector<Layer*>	fLayers;
			std::vector<SceneEntry>
								fScene;
			std::vector<uint8>	fShadowColumns;

			// Threads that draw bands of the screen together with the
			// compositor's own, and what they draw
			std::vector<thread_id>
								fHelpers;
			sem_id				fHelpSem;
			sem_id				fHelpDoneSem;
			RenderingBuffer*	fBandTarget;
			const BRegion*		fBandBackground;
			rgb_color			fBandColor;
			size_t				fBandLayerCount;
			BRect				fBandBounds;
			int32				fBandCount;
			int32				fNextBand;

			BLocker				fWobbleLock;
			std::vector<Wobble*>
								fWobbles;
			std::vector<Transform*>
								fTransforms;

			uint8				fGlass;
			uint8				fGlassOpacity;
			bool				fBandHasGlass;
			bool				fUnderlayAlpha;
			bool				fPrevUnderlayAlpha;
			// The windows that may have glass, from the front to the back,
			// as found by _GetGlassDamage()
			std::vector<GlassWindow>
								fGlassWindows;
			// Glass is only drawn without bands.
			GlassBlur			fGlassBlur;
			std::vector<clipping_rect>
								fBlurRects;
			std::vector<uint32>	fSavedPixels;
			std::vector<uint32>	fEdgePixels;

			const void*			fSceneBits;
			uint32				fSceneWidth;
			uint32				fSceneHeight;
};


#endif	// COMPOSITOR_H
