/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Compositor.h"

#include <math.h>
#include <new>
#include <string.h>

#include <Autolock.h>
#include <ByteOrder.h>
#include <WindowPrivate.h>
#include <WindowTransformSolver.h>

#include "CompositionLayers.h"
#include "Desktop.h"
#include "HWInterface.h"
#include "PresentPacing.h"
#include "RenderingBuffer.h"
#include "ServerWindow.h"
#include "Window.h"
#include "WindowBuffer.h"
#include "WindowLamp.h"
#include "WindowShape.h"
#include "WindowWobble.h"


// The pixel code reads B_RGBA32 as blue, green, red and alpha bytes in memory,
// as on every architecture RenkuOS builds for. A big-endian one would need it
// changed.
#if B_HOST_IS_BENDIAN
#	error "the compositor expects B_RGBA32 pixels in little-endian order"
#endif


// 60 Hz, for screens where the driver can't tell
static const bigtime_t kFrameInterval = 16667;

// A frame is built this long before the retrace, on top of what the slowest
// recent build took.
static const bigtime_t kBuildMargin = 2000;

// A window drawing again is left as the screen showed it for at most this
// many frames in a row; see _Composite().
static const int32 kMaxHeldFrames = 3;

// Drawing is shared out between at most this many threads, in about twice as
// many bands, so that one that takes longer doesn't hold the others up. Waking
// them up costs more than drawing less than kMinBandedPixels.
static const int32 kMaxDrawThreads = 8;
static const int32 kBandsPerThread = 2;
static const int32 kMinBandHeight = 16;
static const int64 kMinBandedPixels = 256 * 256;

// How long to wait for an application to zoom its window
static const bigtime_t kZoomTimeout = 500000;

// How long a restored window may take to draw itself before it pours out of
// the point it was restored from
static const bigtime_t kRestoreTimeout = 500000;

// A wobbling window is drawn as a mesh of cells about this many pixels wide.
static const int32 kWobbleCell = 24;
static const int32 kMaxWobbleCells = 48;


/*!	A window that wobbles. Its pixels are drawn along the springs as they are
	at rest, from the left top of its shape's bounds: so is the shadow.
*/
struct Compositor::Wobble {
	Window*				window;
	WindowWobble		model;
	bool				ready;
	bool				grabPending;
	bool				released;
	bool				hasInitialOrigin;
	BPoint				grab;
	BPoint				initialOrigin;
	uint8				wobbliness;

	// Pouring into a point as it is minimized, or out of it as it is
	// restored, instead of wobbling. A minimized window is hidden, and its
	// buffer gone: it is drawn from a copy of it.
	bool				isLamp;
	WindowLamp			lamp;
	BPoint				lampPoint;
	bigtime_t			lampDeadline;
	std::vector<uint8>	snapshot;
	uint32				snapshotBytesPerRow;

	// Waiting for the application to zoom the window, which was here
	bool				zooming;
	BRect				zoomFrom;
	bigtime_t			zoomDeadline;

	// What was drawn last, and its frame. While the window is as good as at
	// rest, it is drawn as it is.
	BRegion				area;
	BRect				bounds;
	bool				flat;

	int32				width;
	int32				height;
	// How much of each pixel the window covers, and how much of what is
	// behind it its shadow takes away
	std::vector<uint8>	coverage;
	std::vector<uint8>	shade;
	// The pixels of each row from which on, and up to which, the window
	// covers everything, and isn't transparent
	std::vector<int32>	solidLeft;
	std::vector<int32>	solidRight;
	bool				isGlow;
	rgb_color			glowColor;

	// Where the buffer is, and its size
	int32				bufferLeft;
	int32				bufferTop;
	int32				bufferWidth;
	int32				bufferHeight;
	// The contents of a transparent window, or an invalid rect
	clipping_rect		transparent;
};


struct Compositor::Transform {
	Window*		window;
	team_id		ownerTeam;
	BRect		startFrame, currentFrame, targetFrame;
	uint8		startAlpha, currentAlpha, targetAlpha;
	int32		zOrder;
	bigtime_t	startTime, durationUs;
	bool		clearing;
	BRegion		area;
};


static inline BRegion
_TransformBoundsRegion(const BRect& frame)
{
	return BRegion(BRect(floorf(frame.left), floorf(frame.top),
		ceilf(frame.right), ceilf(frame.bottom)));
}


// Glass takes in what is behind it up to this many pixels away.
static const int32 kBlurReach = GlassBlur::kReach;


Compositor::Compositor(Desktop* desktop)
	:
	fDesktop(desktop),
	fLock("compositor"),
	fPresentLock("compositor present"),
	fDamageLock("compositor damage"),
	fFrame(0),
	fWakePending(false),
	fOverlaysOnlyDirty(false),
	fWakeSem(create_sem(0, "compositor wake")),
	fThread(-1),
	fQuit(false),
	fNextFrame(0),
	fUsesRetrace(false),
	fLastRetrace(0),
	fMeasuredInterval(0),
	fBuildTime(0),
	fMaxHeld(0),
	fReportedPacing(false),
	fHelpSem(create_sem(0, "compositor help")),
	fHelpDoneSem(create_sem(0, "compositor help done")),
	fBandTarget(NULL),
	fBandBackground(NULL),
	fBandLayerCount(0),
	fBandCount(0),
	fNextBand(0),
	fWobbleLock("compositor wobble"),
	fGlass(0),
	fGlassOpacity(100),
	fBandHasGlass(false),
	fUnderlayAlpha(false),
	fPrevUnderlayAlpha(false),
	fSceneBits(NULL),
	fSceneWidth(0),
	fSceneHeight(0)
{
	// The helpers can't build this at the same time.
	WindowShape::ShadowProfile();

	system_info info;
	if (fHelpSem >= 0 && fHelpDoneSem >= 0 && get_system_info(&info) == B_OK) {
		int32 count = min_c((int32)info.cpu_count, kMaxDrawThreads) - 1;
		for (int32 i = 0; i < count; i++) {
			thread_id helper = spawn_thread(&_HelperEntry, "compositor helper",
				B_DISPLAY_PRIORITY, this);
			if (helper < 0)
				break;
			fHelpers.push_back(helper);
			resume_thread(helper);
		}
	}

	fThread = spawn_thread(&_ThreadEntry, "compositor", B_DISPLAY_PRIORITY, this);
	if (fThread >= 0)
		resume_thread(fThread);
}


Compositor::~Compositor()
{
	fQuit = true;
	delete_sem(fWakeSem);
	if (fThread >= 0) {
		status_t result;
		wait_for_thread(fThread, &result);
	}

	// Without their semaphore, the helpers quit.
	delete_sem(fHelpSem);
	delete_sem(fHelpDoneSem);
	for (size_t i = 0; i < fHelpers.size(); i++) {
		status_t result;
		wait_for_thread(fHelpers[i], &result);
	}

	for (size_t i = 0; i < fLayers.size(); i++)
		delete fLayers[i];
	for (size_t i = 0; i < fWobbles.size(); i++)
		delete fWobbles[i];
	for (size_t i = 0; i < fTransforms.size(); i++)
		delete fTransforms[i];
}


status_t
Compositor::InitCheck() const
{
	if (fWakeSem < 0)
		return fWakeSem;
	return fThread >= 0 ? B_OK : fThread;
}


void
Compositor::Composite(const BRegion& damage)
{
	if (damage.CountRects() == 0)
		return;

	BAutolock _(fDamageLock);
	fDamage.Include(&damage);
	if (!fWakePending) {
		fWakePending = true;
		release_sem(fWakeSem);
	}
}


void
Compositor::SyncOverlaysOnly()
{
	BAutolock _(fDamageLock);
	fOverlaysOnlyDirty = true;
	if (!fWakePending) {
		fWakePending = true;
		release_sem(fWakeSem);
	}
}


uint32
Compositor::NextFrame()
{
	BAutolock _(fDamageLock);
	return fFrame + 1;
}


void
Compositor::Flush()
{
	if (fDesktop->LockSingleWindow()) {
		_CompositeDamage();
		fDesktop->UnlockSingleWindow();
	}
}


void
Compositor::ScreenTaken()
{
	{
		// _Composite() and _Present() look at the owner of the screen with
		// these held. Lock order: fLock then fPresentLock.
		BAutolock _(fLock);
		BAutolock wobbleLocker(fWobbleLock);
		for (size_t i = 0; i < fTransforms.size(); i++)
			delete fTransforms[i];
		fTransforms.clear();
		BAutolock presentLocker(fPresentLock);
	}

	// The application draws to the first page; clear any active hardware
	// composition layers.
	_CommitPendingLayers(fDesktop->HWInterface(), NULL, NULL, 0);
	fDesktop->HWInterface()->SetPageFlipping(false);
}


void
Compositor::ScreenReleased()
{
	fDesktop->HWInterface()->SetPageFlipping(true);

	// The application drew over the windows.
	BRegion all((BRect)fDesktop->HWInterface()->DrawingBuffer()->Bounds());
	{
		BAutolock _(fDamageLock);
		fMoved.Include(&all);
	}
	Composite(all);
}


/*static*/ status_t
Compositor::_ThreadEntry(void* data)
{
	((Compositor*)data)->_Run();
	return B_OK;
}


void
Compositor::_Run()
{
	while (!fQuit) {
		status_t status = acquire_sem(fWakeSem);
		if (status == B_INTERRUPTED)
			continue;
		if (status != B_OK)
			break;

		if (!fUsesRetrace) {
			_WaitForFrame(present_retrace_timeout(0, kFrameInterval));

			bool wobbling = false;
			if (fDesktop->LockSingleWindow()) {
				wobbling = _StepWobbles();
				if (_StepTransforms())
					wobbling = true;
				_CompositeDamage();
				fDesktop->UnlockSingleWindow();
			}

			// The springs move on in the next frame.
			if (wobbling)
				_ScheduleFrame();
			continue;
		}

		// With a retrace, the frame is built first and only copied to the
		// screen in the vertical blank. Building it takes longer than the
		// blank lasts, so building it after the retrace left the top of the
		// screen to tear; the copy alone runs ahead of the scanout.
		// It is built as late as the slowest recent build allows. Built as
		// soon as anything changed, damage coming in a moment later waited
		// for the next frame, and a window that draws right after the
		// retrace was always in the middle of it, and never shown. A frame
		// that isn't done in time waits for the retrace after, as before.
		bigtime_t interval = _RefreshInterval();
		fMaxHeld = kMaxHeldFrames * interval;
		bigtime_t now = system_time();
		bigtime_t buildAt = present_build_deadline(now, fLastRetrace,
			interval, fBuildTime, kBuildMargin);
		if (buildAt > now)
			snooze_until(buildAt, B_SYSTEM_TIMEBASE);

		BRegion present;
		PendingOverlays pendingOverlays;
		bool wobbling = false;
		if (fDesktop->LockSingleWindow()) {
			wobbling = _StepWobbles();
			if (_StepTransforms())
				wobbling = true;
			_CompositeDamage(&present, &pendingOverlays);
			fDesktop->UnlockSingleWindow();
		}
		if (present_should_wait_for_retrace(present.CountRects() > 0,
				pendingOverlays.dirty)) {
			// Taken from when the build was due, not from when it started: a
			// late wake from the snooze counts, and the next build starts that
			// much earlier.
			fBuildTime = present_build_estimate(fBuildTime,
				system_time() - buildAt, interval);

			if (_WaitForFrame(present_retrace_timeout(interval,
					kFrameInterval))) {
				now = system_time();
				if (fLastRetrace > 0) {
					fMeasuredInterval = present_measure_interval(
						fMeasuredInterval, now - fLastRetrace, interval);
				}
				fLastRetrace = now;
			} else
				fLastRetrace = 0;
			_Present(present, &pendingOverlays);
		} else if (wobbling) {
			// Nothing was built, so there is nothing to learn from this frame:
			// the estimate and the last retrace seen stay as they are. The
			// springs are looked at again after the next retrace is expected;
			// a whole frame from here would end past the next build's time.
			snooze_until(present_next_deadline(system_time(), fLastRetrace,
				interval), B_SYSTEM_TIMEBASE);
		}

		if (wobbling)
			_ScheduleFrame();
	}
}


static bool
get_present_feedback(::HWInterface* interface,
	accelerant_present_feedback& feedback)
{
	memset(&feedback, 0, sizeof(feedback));
	feedback.size = sizeof(feedback);
	return interface->GetPresentFeedback(&feedback) == B_OK;
}


/*!	Paces the updates of the screen. When the driver knows about the vertical
	retrace, the screen is updated right after it, which keeps a window from
	tearing while the update is done. Otherwise this just limits the rate, and
	what comes after an idle moment goes straight to the screen.
	\return Whether a retrace was seen, rather than the wait timing out.
*/
bool
Compositor::_WaitForFrame(bigtime_t timeout)
{
	status_t status = fDesktop->HWInterface()->WaitForRetrace(timeout);
	fUsesRetrace = status == B_OK || status == B_TIMED_OUT;

	if (!fReportedPacing) {
		debug_printf("app_server: compositor paced by %s\n",
			fUsesRetrace ? "the vertical retrace" : "a timer");
		fReportedPacing = true;
	}

	if (!fUsesRetrace) {
		accelerant_present_feedback feedback;
		bool hasFeedback = get_present_feedback(fDesktop->HWInterface(),
			feedback);

		bigtime_t now = system_time();
		if (now < fNextFrame) {
			snooze_until(fNextFrame, B_SYSTEM_TIMEBASE);
			now = system_time();
		}

		if (hasFeedback) {
			bigtime_t interval = present_sanitize_interval(
				feedback.refresh_interval, kFrameInterval);
			fNextFrame = present_next_deadline(now, feedback.flip_time,
				interval);
		} else {
			fNextFrame = now + kFrameInterval;
		}
	}
	return status == B_OK;
}


/*!	How long a frame lasts: as the driver says, as measured between the
	retraces, or as the display mode says. A measurement that doesn't fit
	the mode is of another mode: it is dropped, with the retrace it was
	taken from, and measured again.
*/
bigtime_t
Compositor::_RefreshInterval()
{
	accelerant_present_feedback feedback;
	if (get_present_feedback(fDesktop->HWInterface(), feedback)) {
		bigtime_t interval = present_sanitize_interval(
			feedback.refresh_interval, 0);
		if (interval > 0)
			return interval;
	}

	// GetMode() leaves the mode as it is when it can't lock: zeroed, its
	// timing is unknown, and the measurement is kept.
	display_mode mode;
	memset(&mode, 0, sizeof(mode));
	fDesktop->HWInterface()->GetMode(&mode);
	bigtime_t modeInterval = present_mode_interval(mode.timing.h_total,
		mode.timing.v_total, mode.timing.pixel_clock);

	bigtime_t measured = present_interval_for_mode(fMeasuredInterval,
		modeInterval);
	if (measured != fMeasuredInterval) {
		fMeasuredInterval = 0;
		fLastRetrace = 0;
	}
	if (measured > 0)
		return measured;
	return modeInterval > 0 ? modeInterval : kFrameInterval;
}


void
Compositor::_CompositeDamage(BRegion* present,
	PendingOverlays* pendingOverlays)
{
	BRegion damage;
	BRegion moved;
	bool overlaysOnly = false;
	uint32 frame;
	{
		BAutolock _(fDamageLock);
		damage = fDamage;
		fDamage.MakeEmpty();
		moved = fMoved;
		fMoved.MakeEmpty();
		overlaysOnly = fOverlaysOnlyDirty;
		fOverlaysOnlyDirty = false;
		fWakePending = false;
		frame = ++fFrame;
	}

	// A window with direct access draws to its buffer on its own, and doesn't
	// say when: while it may, its contents are put on the screen every frame.
	BRegion direct;
	WindowList& windows = fDesktop->CurrentWindows();
	int32 workspace = fDesktop->CurrentWorkspace();
	for (Window* window = windows.FirstWindow(); window != NULL;
			window = window->NextWindow(workspace)) {
		if (!window->IsHidden()
			&& window->ServerWindow()->IsDirectlyAccessing()) {
			// We only hold the window lock for reading: use the region
			// SetClipping() stored, not the lazily rebuilt one.
			direct.Include(&window->CompositeContentRegion());
		}
	}
	damage.Include(&direct);

	if (damage.CountRects() == 0 && overlaysOnly)
		_CollectOverlaysOnly(pendingOverlays);
	else
		_Composite(damage, moved, present, pendingOverlays);

	WindowList& all = fDesktop->AllWindows();
	for (Window* window = all.FirstWindow(); window != NULL;
			window = window->NextWindow(kAllWindowList)) {
		window->FramePresented(frame);
	}

	// and again in the next one
	Composite(direct);
}


/*!	Copies \a region, as built by _Composite(), from the back buffer to the
	screen.
*/
void
Compositor::_Present(const BRegion& region,
	const PendingOverlays* pendingOverlays)
{
	bool hasOverlays = pendingOverlays != NULL && pendingOverlays->dirty;
	if (region.CountRects() == 0 && !hasOverlays)
		return;

	::HWInterface* interface = fDesktop->HWInterface();
	status_t commitStatus = B_OK;
	bool directLocked = false;
	{
		BAutolock _(fPresentLock);

		if (!interface->LockParallelAccess())
			return;

		directLocked = fDesktop->IsDirectScreenLocked();
		bool hasDesktopDamage = !directLocked && region.CountRects() > 0;
		uint32 capsFlags = interface->SupportsDeferredLayerPresent()
			? RENKU_LAYER_CAP_DEFER_PRESENT : 0U;
		bool deferLayerPresent = composition_should_defer_layer_present(
			hasDesktopDamage, hasOverlays,
			hasOverlays ? pendingOverlays->count : 0U, capsFlags);

		if (hasDesktopDamage)
			interface->BeginFrontBufferBatch();

		if (directLocked) {
			if (region.CountRects() > 0)
				interface->CancelPendingFrame();
		} else if (region.CountRects() > 0) {
			interface->PresentRegion(region);
		}

		interface->UnlockParallelAccess();

		if (!directLocked && hasOverlays) {
			commitStatus = _CommitPendingLayers(interface,
				pendingOverlays->layers, pendingOverlays->teams,
				pendingOverlays->count, deferLayerPresent);
		}

		if (hasDesktopDamage) {
			bool flushed = interface->EndFrontBufferBatch();
			if (!flushed && deferLayerPresent && commitStatus == B_OK) {
				// Region produced no front-buffer damage; ensure staged layers
				// are presented immediately rather than staying deferred.
				commitStatus = _CommitPendingLayers(interface,
					pendingOverlays->layers, pendingOverlays->teams,
					pendingOverlays->count, false);
			}
		}
	}

	if (!directLocked && hasOverlays && commitStatus != B_OK
		&& pendingOverlays->count > 0) {
		_RecoverFailedLayerCommit(interface, pendingOverlays->layers,
			pendingOverlays->teams, pendingOverlays->count, true);
	}
}


/*!	The window lock must be held at least for reading. With \a present, what
	changed on screen is added to it, to be copied there by _Present();
	otherwise it is copied at once.
*/
void
Compositor::_Composite(const BRegion& damage, const BRegion& moved,
	BRegion* present, PendingOverlays* pendingOverlays,
	bool allowOverlayRecovery)
{
	if (damage.CountRects() == 0)
		return;

	::HWInterface* interface = fDesktop->HWInterface();
	accelerant_layer collectedLayers[PendingOverlays::kMax];
	team_id collectedTeams[PendingOverlays::kMax];
	uint32 pendingOverlayCount = 0;
	BRegion held;

	// Flush() can get here at the same time.
	BAutolock locker(fLock);

	if (fDesktop->IsDirectScreenLocked())
		return;

	if (!interface->LockParallelAccess())
		return;

	RenderingBuffer* target = interface->DrawingBuffer();
	// All the drawing below writes 32 bit pixels: without the back buffer
	// (it can fail to be allocated on a mode change), the front buffer may
	// have another color space.
	if (target == NULL || target->Bits() == NULL
		|| (target->ColorSpace() != B_RGB32
			&& target->ColorSpace() != B_RGBA32)) {
		interface->UnlockParallelAccess();
		return;
	}

	BAutolock wobbleLocker(fWobbleLock);

	BRegion underlayRegion;
	if (interface->SupportsCompositionLayers()) {
		pendingOverlayCount = _CollectHardware3DOverlays(interface, target,
			collectedLayers, collectedTeams, PendingOverlays::kMax,
			underlayRegion);
	}
	fUnderlayAlpha = interface->SupportsUnderlayLayers()
		&& pendingOverlayCount > 0;

	// Remap live window updates inside untransformed window bounds into their
	// transformed screen regions so zoomed windows stay live at 60 FPS.
	int32 workspace = fDesktop->CurrentWorkspace();
	BRegion effectiveDamage(damage);
	if (!fTransforms.empty()) {
		for (size_t i = 0; i < fTransforms.size(); i++) {
			Transform* tf = fTransforms[i];
			if (tf->window != NULL && !tf->window->IsHidden()
				&& tf->window->InWorkspace(workspace)
				&& damage.Intersects(tf->window->Shape().Bounds()))
				effectiveDamage.Include(&tf->area);
		}
	}
	if (fUnderlayAlpha && !fPrevUnderlayAlpha) {
		// Entering underlay alpha-punch mode: ensure every pixel in target
		// gets a valid alpha byte (0xFF outside punched underlay holes).
		effectiveDamage.Include((BRect)target->Bounds());
	}
	fPrevUnderlayAlpha = fUnderlayAlpha;

	// Glass needs more of what is behind it to be drawn again than what
	// changes. What doesn't change is put back afterwards.
	BRegion changed;
	BRegion remaining;
	BRegion glassReach;
	_GetGlassDamage(effectiveDamage, changed, remaining, glassReach);
	BRegion bounds((BRect)target->Bounds());
	changed.IntersectWith(&bounds);
	remaining.IntersectWith(&bounds);

	BRegion keep(remaining);
	keep.Exclude(&changed);
	if (keep.CountRects() > 0)
		_SavePixels(target, keep, fSavedPixels);

	BRegion screenDamage(remaining);

	// What windows are drawing again right now is left as it is on the screen
	BRegion updating;

	// Going from the front to the back, find out which part of which window
	// can be seen.
	WindowList& windows = fDesktop->CurrentWindows();
	size_t layerCount = 0;
	size_t glassIndex = 0;

	// Windows that pour into a point as they are minimized are hidden
	// already, and go over everything else.
	for (size_t i = 0; i < fWobbles.size(); i++) {
		Wobble* wobble = fWobbles[i];
		if (!wobble->isLamp || !wobble->ready || wobble->snapshot.empty()
			|| !remaining.Intersects(wobble->bounds)) {
			continue;
		}

		if (layerCount == fLayers.size()) {
			Layer* layer = new(std::nothrow) Layer;
			if (layer == NULL)
				break;
			fLayers.push_back(layer);
		}

		Layer* layer = fLayers[layerCount];
		layer->region = remaining;
		layer->region.IntersectWith(&wobble->area);
		layer->shadow.MakeEmpty();
		if (layer->region.CountRects() == 0)
			continue;

		layer->window = wobble->window;
		layer->alpha = 255;
		layer->wobble = wobble;
		layer->transform = NULL;
		layerCount++;
	}

	// When transforms are active, traverse front-to-back as: floating/overlay
	// windows, transformed windows sorted by zOrder descending, then rest.
	std::vector<Window*> orderedWindows;
	if (!fTransforms.empty()) {
		std::vector<Transform*> tfList;
		std::vector<Window*> below;
		for (Window* w = windows.LastWindow(); w != NULL;
				w = w->PreviousWindow(workspace)) {
			if (w->IsHidden() || !w->IsBufferReady()
				|| w->TopLayerStackWindow() != w)
				continue;
			if (Transform* tf = _TransformFor(w)) {
				size_t p = tfList.size();
				tfList.push_back(tf);
				for (; p > 0 && tfList[p - 1]->zOrder < tf->zOrder; p--)
					tfList[p] = tfList[p - 1];
				tfList[p] = tf;
			} else if (w->Feel() != B_NORMAL_WINDOW_FEEL
				&& w->Feel() != kDesktopWindowFeel)
				orderedWindows.push_back(w);
			else
				below.push_back(w);
		}
		for (size_t i = 0; i < tfList.size(); i++)
			orderedWindows.push_back(tfList[i]->window);
		orderedWindows.insert(orderedWindows.end(), below.begin(), below.end());
	}

	size_t orderedIndex = 0;
	for (Window* window = fTransforms.empty() ? windows.LastWindow()
			: (orderedWindows.empty() ? NULL : orderedWindows[0]);
			window != NULL && remaining.CountRects() > 0;
			window = fTransforms.empty() ? window->PreviousWindow(workspace)
				: (++orderedIndex < orderedWindows.size()
					? orderedWindows[orderedIndex] : NULL)) {
		if (window->IsHidden() || !window->IsBufferReady())
			continue;

		// The others in a stack are behind it, with the same outline. They
		// would only make its shadow and corners darker.
		if (window->TopLayerStackWindow() != window)
			continue;

		const WindowShape& shape = window->Shape();
		Transform* transform = _TransformFor(window);
		Wobble* wobble = transform == NULL ? _WobbleFor(window) : NULL;
		// A restored window is drawn once it pours out of the point.
		if (wobble != NULL && wobble->isLamp && !wobble->ready)
			continue;
		if (wobble != NULL && (!wobble->ready || wobble->flat))
			wobble = NULL;
		if (fUnderlayAlpha && window->IsHardwareOverlay3DActive()
			&& wobble != NULL && !wobble->isLamp) {
			// Move underlay windows smoothly without CPU wobble mesh warp.
			wobble = NULL;
		}

		BRect bounds = transform != NULL
			? transform->area.Frame() : shape.Bounds();
		if (wobble != NULL)
			bounds = bounds | wobble->bounds;
		if (!remaining.Intersects(bounds))
			continue;

		// Where this window can be seen, and nothing in front of it is mixed
		// with it, the screen keeps what it showed until the window has
		// finished drawing. That includes the shadows of the windows in
		// front. Where something has just moved, appeared or gone away, the
		// screen didn't show this window, and nothing is kept. A wobbling
		// window isn't where its shape is, so what the screen shows there
		// isn't kept either.
		if (wobble == NULL && transform == NULL
			&& window->CompositeAlpha() == 255
			&& !window->IsTransparent()) {
			// Built for the retrace, a window drawing in step with it would
			// be held in every frame; it is shown after a few.
			window->GetUpdatingRegion(&updating,
				present != NULL ? fMaxHeld : 0, fFrame);
			if (updating.CountRects() > 0) {
				updating.Exclude(&moved);
				updating.IntersectWith(&remaining);
				updating.IntersectWith(&window->CompositeRegion());
				for (size_t i = 0; i < layerCount; i++)
					updating.Exclude(&fLayers[i]->region);
				for (size_t i = 0; i < layerCount; i++)
					fLayers[i]->shadow.Exclude(&updating);
				remaining.Exclude(&updating);
				screenDamage.Exclude(&updating);
				held.Include(&updating);
			}
		}

		if (layerCount == fLayers.size()) {
			Layer* layer = new(std::nothrow) Layer;
			if (layer == NULL)
				break;
			fLayers.push_back(layer);
		}

		Layer* layer = fLayers[layerCount];
		layer->region = remaining;
		layer->shadow.MakeEmpty();
		layer->transform = transform;

		if (transform != NULL) {
			layer->region.IntersectWith(&transform->area);
		} else if (wobble != NULL) {
			// It is drawn along the springs, with its shadow.
			layer->region.IntersectWith(&wobble->area);
		} else
			layer->region.IntersectWith(&window->CompositeRegion());

		if (wobble == NULL && transform == NULL && shape.HasShadow()
			&& remaining.Intersects(shape.ShadowFrame())) {
			layer->shadow = remaining;
			BRegion shadowFrame(shape.ShadowFrame());
			layer->shadow.IntersectWith(&shadowFrame);
			layer->shadow.Exclude(&shape.OpaqueRegion());
		}

		if (layer->region.CountRects() == 0
			&& layer->shadow.CountRects() == 0) {
			continue;
		}

		layer->window = window;
		layer->alpha = transform != NULL
			? transform->currentAlpha : window->CompositeAlpha();
		layer->wobble = wobble;
		layer->tintAlpha = (uint32)fGlassOpacity * 255 / 100
			* layer->alpha / 255;
		layer->glass.MakeEmpty();
		layer->tinted.MakeEmpty();
		if (transform == NULL && wobble == NULL) {
			// A wobbling or transformed window isn't where its outline is.
			size_t unorderedGlass = 0;
			const GlassWindow* glass = _GlassFor(window,
				fTransforms.empty() ? glassIndex : unorderedGlass);
			if (glass != NULL) {
				layer->glass = glass->glass;
				layer->tinted = glass->tinted;
			}
		}
		layerCount++;

		// Only what hides everything behind it ends the search here. Within
		// the reach of glass, what is behind is drawn all the same: the glass
		// is blurred from it before the window covers it again.
		if (layer->alpha == 255 && wobble == NULL && transform == NULL) {
			BRegion opaque(shape.OpaqueRegion());
			if (window->IsTransparent())
				opaque.Exclude(&window->TransparentRegion());
			opaque.Exclude(&layer->tinted);
			opaque.Exclude(&glassReach);
			remaining.Exclude(&opaque);
		}
	}

	// What each window that isn't wobbling is drawn with
	fBandHasGlass = false;
	for (size_t i = 0; i < layerCount; i++) {
		Layer* layer = fLayers[i];
		layer->opaque = layer->region;
		layer->underlayPunch.MakeEmpty();
		layer->clear.MakeEmpty();
		layer->edge.MakeEmpty();
		if (layer->wobble != NULL)
			continue;
		if (layer->transform != NULL) {
			const WindowShape& shape = layer->window->Shape();
			layer->opaque = shape.OpaqueRegion();
			if (layer->window->IsTransparent()) {
				layer->clear = shape.OpaqueRegion();
				layer->clear.IntersectWith(&layer->window->TransparentRegion());
				layer->opaque.Exclude(&layer->clear);
			}
			layer->edge = shape.EdgeRegion();
			const std::vector<WindowShape::Corner>& corners = shape.Corners();
			for (size_t c = 0; c < corners.size(); c++)
				WindowShape::CoverageFor(corners[c].radius);
			BRegion full(shape.OpaqueRegion());
			full.Include(&layer->edge);
			layer->transformSrcBounds = full.Frame();
			continue;
		}

		layer->glass.IntersectWith(&layer->region);
		layer->tinted.IntersectWith(&layer->region);
		if (fUnderlayAlpha && layer->glass.CountRects() > 0) {
			// Over an underlay hole, render frosted glass as clean translucent
			// tint so we never blur punched alpha=0 pixels or trigger readback.
			layer->glass.Exclude(&underlayRegion);
		}
		if (layer->glass.CountRects() > 0)
			fBandHasGlass = true;

		Window* window = layer->window;
		const WindowShape& shape = window->Shape();
		if (window->IsTransparent()) {
			layer->clear = layer->region;
			layer->clear.IntersectWith(&window->TransparentRegion());
			layer->opaque.Exclude(&layer->clear);
		}
		if (shape.EdgeRegion().CountRects() > 0) {
			layer->opaque.Exclude(&shape.EdgeRegion());
			layer->edge = layer->region;
			layer->edge.IntersectWith(&shape.EdgeRegion());

			// The helpers can't build these at the same time.
			const std::vector<WindowShape::Corner>& corners = shape.Corners();
			for (size_t c = 0; c < corners.size(); c++)
				WindowShape::CoverageFor(corners[c].radius);
		}

		// The corners are drawn by their coverage, over what is behind them:
		// blurred where they cover it, as it is where they don't, or the blur
		// would show where they are cut off. The clear parts are drawn as they
		// are, over the blur where they are glass.
		layer->clear.Exclude(&layer->edge);
		layer->tinted.Exclude(&layer->clear);
		layer->tinted.Exclude(&layer->edge);
		layer->opaque.Exclude(&layer->tinted);

		if (fUnderlayAlpha && window->IsHardwareOverlay3DActive()) {
			uint32 imageId = 0, srcW = 0, srcH = 0, ovFlags = 0;
			BRect viewFrame;
			window->GetHardwareOverlay3D(imageId, srcW, srcH, ovFlags,
				viewFrame);
			BRect punch = window->CompositeContentRegion().Frame();
			if (viewFrame.IsValid()) {
				BRect sub = viewFrame;
				sub.OffsetBy(window->Frame().LeftTop());
				punch = punch & sub;
			}
			if (punch.IsValid()) {
				BRegion punchRegion(punch);
				layer->underlayPunch = layer->opaque;
				layer->underlayPunch.IntersectWith(&punchRegion);
				layer->opaque.Exclude(&layer->underlayPunch);
			}
		}
	}

	// Then draw them from the back to the front.
	fBandTarget = target;
	fBandBackground = &remaining;
	fBandColor = fDesktop->CurrentBackgroundColor();
	fBandLayerCount = layerCount;

	// Under a wobbling or see-through window, a pixel is written more than
	// once on its way to the frame: the cursor, drawn from here, would show
	// what is in between, like the desktop or a shadow.
	bool cursorLocked = interface->LockFloatingOverlays();
	_DrawBands(screenDamage);

	if (keep.CountRects() > 0)
		_RestorePixels(target, keep, fSavedPixels);

	bool commitNow = false;
	bool batchedFront = false;
	bool deferLayerPresent = false;
	if (present != NULL) {
		present->Include(&changed);
		if (changed.CountRects() > 0)
			interface->SetFramePending();
		if (pendingOverlays != NULL && interface->SupportsCompositionLayers()) {
			if (pendingOverlayCount > 0) {
				memcpy(pendingOverlays->layers, collectedLayers,
					pendingOverlayCount * sizeof(collectedLayers[0]));
				memcpy(pendingOverlays->teams, collectedTeams,
					pendingOverlayCount * sizeof(collectedTeams[0]));
			}
			pendingOverlays->count = pendingOverlayCount;
			pendingOverlays->dirty = true;
		}
	} else {
		commitNow = interface->SupportsCompositionLayers();
		bool hasDesktopDamage = changed.CountRects() > 0;
		uint32 capsFlags = interface->SupportsDeferredLayerPresent()
			? RENKU_LAYER_CAP_DEFER_PRESENT : 0U;
		deferLayerPresent = composition_should_defer_layer_present(
			hasDesktopDamage, commitNow, pendingOverlayCount, capsFlags);
		if (hasDesktopDamage) {
			interface->BeginFrontBufferBatch();
			batchedFront = true;
		}
		interface->InvalidateRegion(changed);
	}
	if (cursorLocked)
		interface->UnlockFloatingOverlays();

	interface->UnlockParallelAccess();
	wobbleLocker.Unlock();
	locker.Unlock();

	status_t commitStatus = B_OK;
	if (commitNow) {
		commitStatus = _CommitPendingLayers(interface, collectedLayers,
			collectedTeams, pendingOverlayCount, deferLayerPresent);
	}
	if (batchedFront) {
		bool flushed = interface->EndFrontBufferBatch();
		if (!flushed && deferLayerPresent && commitStatus == B_OK) {
			commitStatus = _CommitPendingLayers(interface, collectedLayers,
				collectedTeams, pendingOverlayCount, false);
		}
	}
	if (allowOverlayRecovery && commitStatus != B_OK
		&& pendingOverlayCount > 0) {
		_RecoverFailedLayerCommit(interface, collectedLayers, collectedTeams,
			pendingOverlayCount, false);
	}

	// It is looked at again in the next frame. The window's own damage brings
	// it back when it is done, and so does running out of time.
	Composite(held);
}


status_t
Compositor::_CommitPendingLayers(::HWInterface* interface,
	const accelerant_layer* layers, const team_id* teams, uint32 count,
	bool deferPresent)
{
	if (!interface->SupportsCompositionLayers())
		return B_OK;
	if (count == 0) {
		if (interface->HasActiveCompositionLayers())
			return interface->CommitLayers(NULL, NULL, 0, NULL);
		return B_OK;
	}
	if (deferPresent && layers != NULL && count <= PendingOverlays::kMax) {
		accelerant_layer staged[PendingOverlays::kMax];
		memcpy(staged, layers, count * sizeof(accelerant_layer));
		for (uint32 i = 0; i < count; i++)
			staged[i].flags |= B_ACCELERANT_LAYER_FLAG_DEFER_PRESENT;
		return interface->CommitLayers(staged, teams, count, NULL);
	}
	return interface->CommitLayers(layers, teams, count, NULL);
}


void
Compositor::_RecoverFailedLayerCommit(::HWInterface* interface,
	const accelerant_layer* layers, const team_id* teams, uint32 count,
	bool acquireWindowLock)
{
	if (count == 0)
		return;
	if (acquireWindowLock && !fDesktop->LockSingleWindow())
		return;

	BRegion failedRegion;
	WindowList& windows = fDesktop->CurrentWindows();
	int32 workspace = fDesktop->CurrentWorkspace();
	for (Window* window = windows.FirstWindow(); window != NULL;
			window = window->NextWindow(workspace)) {
		team_id ownerTeam = window->ServerWindow() != NULL
			? window->ServerWindow()->ClientTeam() : -1;
		uint32 imageId = 0, srcW = 0, srcH = 0, ovFlags = 0;
		BRect viewFrame;
		window->GetHardwareOverlay3D(imageId, srcW, srcH, ovFlags, viewFrame);

		bool matched = false;
		if (layers != NULL && teams != NULL) {
			for (uint32 i = 0; i < count; i++) {
				if (teams[i] == ownerTeam && layers[i].buffer == imageId) {
					matched = true;
					break;
				}
			}
		}
		if (matched || window->IsHardwareOverlay3DActive()) {
			window->DemoteHardwareOverlay3D(matched ? imageId : 0);
			failedRegion.Include(&window->CompositeContentRegion());
		}
	}

	_CommitPendingLayers(interface, NULL, NULL, 0);

	if (failedRegion.CountRects() > 0)
		_Composite(failedRegion, BRegion(), NULL, NULL, false);

	if (acquireWindowLock)
		fDesktop->UnlockSingleWindow();
}


void
Compositor::_CollectOverlaysOnly(PendingOverlays* pendingOverlays)
{
	::HWInterface* interface = fDesktop->HWInterface();
	accelerant_layer collectedLayers[PendingOverlays::kMax];
	team_id collectedTeams[PendingOverlays::kMax];
	uint32 count = 0;
	{
		BAutolock _(fLock);
		if (fDesktop->IsDirectScreenLocked())
			return;

		if (!interface->SupportsCompositionLayers())
			return;
		if (!interface->LockParallelAccess())
			return;

		RenderingBuffer* target = interface->DrawingBuffer();
		if (target == NULL || target->Bits() == NULL) {
			interface->UnlockParallelAccess();
			return;
		}

		{
			BAutolock wobbleLocker(fWobbleLock);
			BRegion underlayRegion;
			count = _CollectHardware3DOverlays(interface, target,
				collectedLayers, collectedTeams, PendingOverlays::kMax,
				underlayRegion);
		}

		if (pendingOverlays != NULL) {
			if (count > 0) {
				memcpy(pendingOverlays->layers, collectedLayers,
					count * sizeof(collectedLayers[0]));
				memcpy(pendingOverlays->teams, collectedTeams,
					count * sizeof(collectedTeams[0]));
			}
			pendingOverlays->count = count;
			pendingOverlays->dirty = true;
			interface->UnlockParallelAccess();
			return;
		}

		interface->UnlockParallelAccess();
	}

	status_t commitStatus = _CommitPendingLayers(interface, collectedLayers,
		collectedTeams, count);
	if (commitStatus != B_OK && count > 0) {
		_RecoverFailedLayerCommit(interface, collectedLayers, collectedTeams,
			count, false);
	}
}


/*!	Walks visible windows front-to-back and selects external-buffer windows
	eligible for hardware composition layers. When the active accelerant
	supports underlay alpha-punch (B_ACCELERANT_LAYER_CAP_UNDERLAY), occluded,
	shadowed, and dragged windows stay promoted; otherwise only unobstructed
	opaque non-wobbling windows are promoted as overlays.
*/
uint32
Compositor::_CollectHardware3DOverlays(::HWInterface* interface,
	RenderingBuffer* target, accelerant_layer* outLayers, team_id* outTeams,
	uint32 maxOut, BRegion& underlayRegion)
{
	static const uint32 kMaxHardwareOverlays = 32;
	static const uint32 kMaxOverlaysPerTeam = 8;
	accelerant_layer_capabilities caps;
	memset(&caps, 0, sizeof(caps));
	caps.size = sizeof(caps);
	uint32 driverMaxLayers = interface->GetLayerCapabilities(&caps) == B_OK
		? caps.max_layers : 0;
	const uint32 limit = composition_effective_layer_limit(maxOut,
		kMaxHardwareOverlays, driverMaxLayers);
	const bool underlayMode = interface->SupportsUnderlayLayers();
	accelerant_layer frontToBack[kMaxHardwareOverlays];
	team_id frontToBackTeams[kMaxHardwareOverlays];
	uint32 count = 0;
	team_id teamIds[kMaxHardwareOverlays];
	uint32 teamCounts[kMaxHardwareOverlays];
	uint32 teamEntryCount = 0;

	const BRect screenBounds((BRect)target->Bounds());
	BRegion occluded;

	// Minimizing genie-lamp snapshots float above every normal window.
	for (size_t i = 0; i < fWobbles.size(); i++) {
		Wobble* wobble = fWobbles[i];
		if (wobble->isLamp && wobble->ready && !wobble->snapshot.empty())
			occluded.Include(&wobble->area);
	}

	WindowList& windows = fDesktop->CurrentWindows();
	int32 workspace = fDesktop->CurrentWorkspace();
	for (Window* window = windows.LastWindow(); window != NULL;
			window = window->PreviousWindow(workspace)) {
		if (window->IsHidden() || !window->IsBufferReady()) {
			window->SetHardwareOverlay3DActive(false);
			continue;
		}
		if (window->TopLayerStackWindow() != window) {
			window->SetHardwareOverlay3DActive(false);
			continue;
		}

		Wobble* wobble = _WobbleFor(window);
		bool isWobbling = (wobble != NULL && wobble->ready && !wobble->flat);
		if (wobble != NULL && wobble->isLamp && !wobble->ready) {
			window->SetHardwareOverlay3DActive(false);
			continue;
		}

		uint32 imageId = 0;
		uint32 srcW = 0;
		uint32 srcH = 0;
		uint32 ovFlags = 0;
		BRect viewFrame;
		window->GetHardwareOverlay3D(imageId, srcW, srcH, ovFlags, viewFrame);

		team_id ownerTeam = window->ServerWindow() != NULL
			? window->ServerWindow()->ClientTeam() : -1;
		uint32 teamSlot = teamEntryCount;
		uint32 teamUsed = 0;
		if (ownerTeam > 0) {
			for (uint32 t = 0; t < teamEntryCount; t++) {
				if (teamIds[t] == ownerTeam) {
					teamSlot = t;
					teamUsed = teamCounts[t];
					break;
				}
			}
		}

		bool allowWobble = underlayMode && (wobble == NULL || !wobble->isLamp);
		bool promoted = false;
		if (imageId != 0 && ownerTeam > 0 && count < limit
			&& teamUsed < kMaxOverlaysPerTeam
			&& (allowWobble || !isWobbling)
			&& window->CompositeAlpha() == 255
			&& !window->IsTransparent()
			&& (underlayMode || fGlass < 2)) {
			const BRegion& content = window->CompositeContentRegion();
			if (content.CountRects() == 1) {
				bool fit = true;
				BRect dst = content.Frame();
				if (viewFrame.IsValid()) {
					BRect sub = viewFrame;
					sub.OffsetBy(window->Frame().LeftTop());
					// Skip partial-content clipping: source covers the full
					// buffer, so clipping dst alone would squeeze the image.
					if (!dst.Contains(sub))
						fit = false;
					else
						dst = sub;
				}
				if (fit && dst.IsValid() && screenBounds.Contains(dst)
					&& dst.left >= 0 && dst.top >= 0
					&& srcW > 0 && srcH > 0
					&& srcW <= 0x10000U
					&& srcH <= 0x10000U
					&& (int32)dst.right <= 0xFFFF
					&& (int32)dst.bottom <= 0xFFFF
					&& (underlayMode || !occluded.Intersects(dst))) {
					accelerant_layer& layer = frontToBack[count];
					memset(&layer, 0, sizeof(layer));
					layer.size = sizeof(accelerant_layer);
					layer.buffer = imageId;
					layer.source.left = 0;
					layer.source.top = 0;
					layer.source.right = (uint16)(srcW - 1);
					layer.source.bottom = (uint16)(srcH - 1);
					layer.destination.left = (uint16)dst.left;
					layer.destination.top = (uint16)dst.top;
					layer.destination.right = (uint16)dst.right;
					layer.destination.bottom = (uint16)dst.bottom;
					layer.z_order = 0;
					layer.alpha = 255;
					layer.flags = ovFlags
						| (underlayMode ? B_ACCELERANT_LAYER_FLAG_UNDERLAY : 0U);
					frontToBackTeams[count] = ownerTeam;
					count++;
					if (underlayMode)
						underlayRegion.Include(dst);
					if (teamSlot == teamEntryCount) {
						teamIds[teamEntryCount] = ownerTeam;
						teamCounts[teamEntryCount] = 1;
						teamEntryCount++;
					} else {
						teamCounts[teamSlot]++;
					}
					promoted = true;
				}
			}
		}
		window->SetHardwareOverlay3DActive(promoted);

		// Record this window (and its shadow) as occluding anything behind it.
		if (isWobbling) {
			occluded.Include(&wobble->area);
		} else {
			occluded.Include(&window->CompositeRegion());
			const WindowShape& shape = window->Shape();
			if (shape.HasShadow())
				occluded.Include(shape.ShadowFrame());
		}
	}

	// Present layers in back-to-front painter's order.
	for (uint32 i = 0; i < count; i++) {
		outLayers[i] = frontToBack[count - 1 - i];
		outLayers[i].z_order = i;
		outTeams[i] = frontToBackTeams[count - 1 - i];
	}
	return count;
}


/*static*/ status_t
Compositor::_HelperEntry(void* data)
{
	((Compositor*)data)->_Help();
	return B_OK;
}


void
Compositor::_Help()
{
	std::vector<uint8> shadowColumns;

	while (true) {
		status_t status = acquire_sem(fHelpSem);
		if (status == B_INTERRUPTED)
			continue;
		if (status != B_OK)
			break;

		_DrawNextBands(shadowColumns);
		release_sem(fHelpDoneSem);
	}
}


/*!	Draws the layers found by _Composite() where they are damaged: in bands,
	together with the helpers, where it is worth it.
*/
void
Compositor::_DrawBands(const BRegion& damage)
{
	BRect bounds = damage.Frame();
	int32 height = bounds.IntegerHeight() + 1;

	int64 pixels = 0;
	int32 count = damage.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = damage.RectAtInt(i);
		pixels += (int64)(rect.right - rect.left + 1)
			* (rect.bottom - rect.top + 1);
	}

	// Glass reads what is drawn around it, which may be in the band of
	// another thread.
	int32 bandCount = min_c((int32)(fHelpers.size() + 1) * kBandsPerThread,
		height / kMinBandHeight);
	if (bandCount < 2 || pixels < kMinBandedPixels || fBandHasGlass) {
		_DrawBand(bounds, fShadowColumns);
		return;
	}

	fBandBounds = bounds;
	fBandCount = bandCount;
	fNextBand = 0;

	int32 helperCount = (int32)fHelpers.size();
	release_sem_etc(fHelpSem, helperCount, 0);
	_DrawNextBands(fShadowColumns);
	acquire_sem_etc(fHelpDoneSem, helperCount, 0, 0);
}


void
Compositor::_DrawNextBands(std::vector<uint8>& shadowColumns)
{
	const int32 top = (int32)fBandBounds.top;
	const int32 height = fBandBounds.IntegerHeight() + 1;

	while (true) {
		int32 band = atomic_add(&fNextBand, 1);
		if (band >= fBandCount)
			return;

		BRect rect(fBandBounds.left, top + height * band / fBandCount,
			fBandBounds.right, top + height * (band + 1) / fBandCount - 1);
		_DrawBand(rect, shadowColumns);
	}
}


/*!	Draws the layers from the back to the front, within \a band. Each thread
	only writes to the pixels of its own band.
*/
void
Compositor::_DrawBand(const BRect& band, std::vector<uint8>& shadowColumns)
{
	RenderingBuffer* target = fBandTarget;
	const BRegion clip(band);

	BRegion part(clip);
	part.IntersectWith(fBandBackground);
	_Fill(target, part, fBandColor);

	for (size_t i = fBandLayerCount; i-- > 0;) {
		const Layer* layer = fLayers[i];
		Window* window = layer->window;

		part = clip;
		if (layer->transform != NULL) {
			part.IntersectWith(&layer->region);
			if (part.CountRects() > 0)
				_DrawTransformed(target, layer, part);
			continue;
		}
		if (layer->wobble != NULL) {
			part.IntersectWith(&layer->region);
			if (part.CountRects() > 0) {
				_DrawWobble(target, window, layer->wobble, part,
					layer->alpha);
			}
			continue;
		}

		part.IntersectWith(&layer->glass);
		if (part.CountRects() > 0) {
			// Only drawn without bands, see _DrawBands(). Before its own
			// shadow, which the window's glass would take in otherwise.
			BRegion edge(part);
			edge.IntersectWith(&layer->edge);
			if (edge.CountRects() > 0)
				_SavePixels(target, edge, fEdgePixels);
			_Blur(target, part);
			if (edge.CountRects() > 0)
				_MixEdges(target, window, edge, fEdgePixels);
		}

		part = clip;
		part.IntersectWith(&layer->shadow);
		if (part.CountRects() > 0)
			_DrawShadow(target, window, part, shadowColumns);

		part = clip;
		part.IntersectWith(&layer->clear);
		if (part.CountRects() > 0)
			_BlendPixels(target, window, part, layer->alpha);

		part = clip;
		part.IntersectWith(&layer->edge);
		if (part.CountRects() > 0) {
			_BlendEdges(target, window, part,
				layer->tinted.CountRects() > 0
					? layer->tintAlpha : layer->alpha);
		}

		part = clip;
		part.IntersectWith(&layer->tinted);
		if (part.CountRects() > 0) {
			if (layer->tintAlpha == 255)
				_Copy(target, window, part);
			else
				_Blend(target, window, part, layer->tintAlpha);
		}

		part = clip;
		part.IntersectWith(&layer->underlayPunch);
		if (part.CountRects() > 0)
			_PunchUnderlay(target, part);

		part = clip;
		part.IntersectWith(&layer->opaque);
		if (part.CountRects() == 0)
			continue;
		if (layer->alpha == 255)
			_Copy(target, window, part);
		else
			_Blend(target, window, part, layer->alpha);
	}
}


void
Compositor::SceneChanged()
{
	std::vector<SceneEntry> scene;

	WindowList& windows = fDesktop->CurrentWindows();
	int32 workspace = fDesktop->CurrentWorkspace();
	for (Window* window = windows.LastWindow(); window != NULL;
			window = window->PreviousWindow(workspace)) {
		if (window->IsHidden())
			continue;

		SceneEntry entry = { window, window->Shape().Bounds(),
			window->Frame().LeftTop() };
		scene.push_back(entry);
	}

	BRegion damage;
	// What the screen showed there is not what is there now
	BRegion moved;

	// The screen mode has changed, nothing can be kept.
	RenderingBuffer* target = fDesktop->HWInterface()->DrawingBuffer();
	if (target->Bits() != fSceneBits || target->Width() != fSceneWidth
		|| target->Height() != fSceneHeight) {
		fSceneBits = target->Bits();
		fSceneWidth = target->Width();
		fSceneHeight = target->Height();
		damage.Include((BRect)target->Bounds());
		moved.Include((BRect)target->Bounds());
	}

	// Find the windows that have appeared, have moved or changed size, or
	// have gone away. The index of each window in the previous scene is kept
	// to compare the order of the windows.
	std::vector<int32> previousIndex(scene.size(), -1);
	std::vector<bool> stillThere(fScene.size(), false);

	for (size_t i = 0; i < scene.size(); i++) {
		for (size_t k = 0; k < fScene.size(); k++) {
			if (fScene[k].window == scene[i].window) {
				previousIndex[i] = k;
				stillThere[k] = true;
				break;
			}
		}

		if (previousIndex[i] < 0) {
			damage.Include(scene[i].frame);
			moved.Include(scene[i].frame);
		} else if (fScene[previousIndex[i]].frame != scene[i].frame) {
			BRegion changed(fScene[previousIndex[i]].frame);
			changed.Include(scene[i].frame);
			damage.Include(&changed);

			// A window that only changed size still shows the same content
			// where it was before. What it covers that is new to it is
			// exposed, and isn't kept anyway.
			if (fScene[previousIndex[i]].origin == scene[i].origin)
				changed.Exclude(&scene[i].window->CompositeRegion());
			moved.Include(&changed);
		}
	}

	for (size_t k = 0; k < fScene.size(); k++) {
		if (!stillThere[k]) {
			damage.Include(fScene[k].frame);
			moved.Include(fScene[k].frame);
		}
	}

	// Two windows have changed places: only what they have in common can look
	// different.
	for (size_t i = 0; i < scene.size(); i++) {
		if (previousIndex[i] < 0)
			continue;

		for (size_t k = i + 1; k < scene.size(); k++) {
			if (previousIndex[k] >= 0 && previousIndex[i] > previousIndex[k]
				&& scene[i].frame.Intersects(scene[k].frame)) {
				damage.Include(scene[i].frame & scene[k].frame);
				moved.Include(scene[i].frame & scene[k].frame);
			}
		}
	}

	{
		BAutolock _(fWobbleLock);
		for (size_t i = 0; i < fTransforms.size(); i++) {
			Window* w = fTransforms[i]->window;
			bool dirty = w != NULL
				&& (w->IsHidden() || !w->InWorkspace(workspace));
			for (size_t k = 0; w != NULL && !dirty && k < fScene.size(); k++)
				dirty = fScene[k].window == w && !stillThere[k];
			for (size_t k = 0; w != NULL && !dirty && k < scene.size(); k++) {
				dirty = scene[k].window == w && (previousIndex[k] < 0
					|| fScene[previousIndex[k]].frame != scene[k].frame);
			}
			if (dirty) {
				damage.Include(&fTransforms[i]->area);
				moved.Include(&fTransforms[i]->area);
			}
		}
	}

	fScene.swap(scene);

	{
		BAutolock _(fDamageLock);
		fMoved.Include(&moved);
	}
	Composite(damage);
}


void
Compositor::SetGlass(uint8 glass, uint8 opacity)
{
	BAutolock _(fLock);
	fGlass = glass;
	fGlassOpacity = min_c(opacity, 100);
}


/*!	Finds out which parts of \a window are glass, and which of them are
	turned to glass by the setting rather than by the window's own alpha.
*/
void
Compositor::_GetGlass(Window* window, BRegion& glass, BRegion& tinted) const
{
	glass.MakeEmpty();
	tinted.MakeEmpty();
	if (fGlass == 0)
		return;

	// What the setting turns to glass is laid over the blur, which it would
	// hide when fully opaque.
	if (fGlassOpacity < 100) {
		tinted = window->GlassBorderRegion();
		if (fGlass == 2 && !window->IsTransparent())
			tinted.Include(&window->GlassContentRegion());
	}
	glass = tinted;

	// A window that draws with alpha decides itself what is opaque.
	if (fGlass == 2 && window->IsTransparent())
		glass.Include(&window->GlassContentRegion());
}


static void
extend_region(BRegion& region, int32 by)
{
	BRegion extended;
	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		BRect rect = region.RectAt(i);
		rect.InsetBy(-by, -by);
		extended.Include(rect);
	}
	region = extended;
}


static BRect
extend_frame(const BRect& frame, int32 by)
{
	BRect extended(frame);
	extended.InsetBy(-by, -by);
	return extended;
}


/*!	Finds out what has to be drawn again for \a damage when there is glass.

	A pixel of glass changes when anything behind it changes within the reach
	of the blur: \a changed is the damage and those pixels. Going from the
	back to the front, the glass of one window can change that of another one
	in front of it, but not its own.

	To draw a pixel of glass, everything within that reach has to be drawn as
	well, up to the window it belongs to, and with it the glass behind that
	is there: \a glassReach is what is around the glass to be drawn, and
	\a drawn is \a changed and that. What is only in \a drawn doesn't change,
	and is put back as it was after it has been drawn.

	Glass that is hidden doesn't count, unless glass in front of it blurs it.
	Only the windows that are close enough to the damage for that to matter
	are looked at closely.
*/
void
Compositor::_GetGlassDamage(const BRegion& damage, BRegion& changed,
	BRegion& drawn, BRegion& glassReach)
{
	changed = damage;
	drawn = damage;
	glassReach.MakeEmpty();
	fGlassWindows.clear();
	if (fGlass == 0 || damage.CountRects() == 0)
		return;

	// The windows that can have glass, from the front to the back
	WindowList& windows = fDesktop->CurrentWindows();
	int32 workspace = fDesktop->CurrentWorkspace();
	for (Window* window = windows.LastWindow(); window != NULL;
			window = window->PreviousWindow(workspace)) {
		if (window->IsHidden() || !window->IsBufferReady()
			|| window->TopLayerStackWindow() != window) {
			continue;
		}

		// A wobbling window has no glass, and hides nothing where its
		// outline is. A restored window isn't drawn until it pours out of
		// the point.
		if (_TransformFor(window) != NULL)
			continue;
		const Wobble* wobble = _WobbleFor(window);
		if (wobble != NULL && ((wobble->ready && !wobble->flat)
				|| (wobble->isLamp && !wobble->ready))) {
			continue;
		}

		fGlassWindows.push_back(GlassWindow());
		GlassWindow& entry = fGlassWindows.back();
		entry.window = window;
		entry.bounds = window->Shape().Bounds();
		entry.nearby = false;
	}

	// Which of them are nearby, by their frames: from the back to the front,
	// what changes can reach as far as the windows in front of it, and from
	// the front to the back, what is drawn for that as far as those behind.
	BRect reach = extend_frame(damage.Frame(), kBlurReach);
	for (size_t i = fGlassWindows.size(); i-- > 0;) {
		const BRect& bounds = fGlassWindows[i].bounds;
		if (bounds.Intersects(reach))
			reach = reach | extend_frame(bounds & reach, kBlurReach);
	}
	for (size_t i = 0; i < fGlassWindows.size(); i++) {
		GlassWindow& entry = fGlassWindows[i];
		if (!entry.bounds.Intersects(reach))
			continue;

		entry.nearby = true;
		reach = reach | extend_frame(entry.bounds & reach, kBlurReach);
	}

	// From the front to the back, the glass that matters: hidden glass only
	// where glass in between blurs it.
	BRegion hidden;
	bool hasGlass = false;
	for (size_t i = 0; i < fGlassWindows.size(); i++) {
		GlassWindow& entry = fGlassWindows[i];
		if (!entry.nearby)
			continue;

		Window* window = entry.window;
		_GetGlass(window, entry.glass, entry.tinted);
		entry.glass.IntersectWith(&window->CompositeRegion());
		entry.visible = entry.glass;
		entry.visible.Exclude(&hidden);

		if (window->CompositeAlpha() == 255) {
			BRegion opaque(window->Shape().OpaqueRegion());
			if (window->IsTransparent())
				opaque.Exclude(&window->TransparentRegion());
			opaque.Exclude(&entry.tinted);
			hidden.Include(&opaque);
		}
		if (entry.visible.CountRects() > 0) {
			BRegion around(entry.visible);
			extend_region(around, kBlurReach);
			hidden.Exclude(&around);
			hasGlass = true;
		}
	}
	if (!hasGlass)
		return;

	for (size_t i = fGlassWindows.size(); i-- > 0;) {
		const GlassWindow& entry = fGlassWindows[i];
		if (entry.visible.CountRects() == 0)
			continue;

		BRegion part(changed);
		extend_region(part, kBlurReach);
		part.IntersectWith(&entry.visible);
		changed.Include(&part);
	}

	// From the front to the back, so that what is drawn of the glass of one
	// window to be blurred by another one is drawn right as well.
	drawn = changed;
	for (size_t i = 0; i < fGlassWindows.size(); i++) {
		BRegion around(drawn);
		around.IntersectWith(&fGlassWindows[i].visible);
		if (around.CountRects() == 0)
			continue;
		extend_region(around, kBlurReach);
		drawn.Include(&around);
		glassReach.Include(&around);
	}
}


/*!	The glass of \a window, as found by _GetGlassDamage(), if it is close
	enough to the damage to matter. The windows are looked up from the front
	to the back, from \a index on.
*/
const Compositor::GlassWindow*
Compositor::_GlassFor(const Window* window, size_t& index) const
{
	for (size_t i = index; i < fGlassWindows.size(); i++) {
		if (fGlassWindows[i].window != window)
			continue;

		index = i + 1;
		return fGlassWindows[i].nearby ? &fGlassWindows[i] : NULL;
	}
	return NULL;
}


void
Compositor::_SavePixels(RenderingBuffer* target, const BRegion& region,
	std::vector<uint32>& pixels)
{
	size_t total = 0;
	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		total += (size_t)(rect.right - rect.left + 1)
			* (rect.bottom - rect.top + 1);
	}
	pixels.resize(total);

	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();
	uint32* saved = total > 0 ? &pixels[0] : NULL;
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		int32 width = rect.right - rect.left + 1;
		for (int32 y = rect.top; y <= rect.bottom; y++) {
			memcpy(saved, bits + y * bytesPerRow + rect.left * 4,
				(size_t)width * 4);
			saved += width;
		}
	}
}


//!	Puts back what _SavePixels() kept of the same \a region.
void
Compositor::_RestorePixels(RenderingBuffer* target, const BRegion& region,
	const std::vector<uint32>& pixels)
{
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();
	const uint32* saved = pixels.empty() ? NULL : &pixels[0];
	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		int32 width = rect.right - rect.left + 1;
		for (int32 y = rect.top; y <= rect.bottom; y++) {
			memcpy(bits + y * bytesPerRow + rect.left * 4, saved,
				(size_t)width * 4);
			saved += width;
		}
	}
}


/*!	Blurs what has been drawn in \a region. What is drawn around it, within
	the reach of the blur, is taken in as well, but left as it is.
*/
void
Compositor::_Blur(RenderingBuffer* target, const BRegion& region)
{
	int32 count = region.CountRects();
	fBlurRects.resize(count);
	for (int32 i = 0; i < count; i++)
		fBlurRects[i] = region.RectAtInt(i);
	if (count == 0)
		return;

	fGlassBlur.Blur((uint8*)target->Bits(), target->BytesPerRow(),
		target->Width(), target->Height(), &fBlurRects[0], count);
}


//!	How much of the pixel at \a x, \a y the corners of \a shape cover.
static uint8
edge_coverage(const WindowShape& shape, int32 x, int32 y)
{
	const std::vector<WindowShape::Corner>& corners = shape.Corners();
	for (size_t c = 0; c < corners.size(); c++) {
		const WindowShape::Corner& corner = corners[c];
		if (x < corner.frame.left || x > corner.frame.right
			|| y < corner.frame.top || y > corner.frame.bottom) {
			continue;
		}

		const uint8* coverage = WindowShape::CoverageFor(corner.radius);
		if (coverage == NULL)
			return 255;

		int32 row = y - (int32)corner.frame.top;
		if (corner.kind == WindowShape::LEFT_BOTTOM
			|| corner.kind == WindowShape::RIGHT_BOTTOM) {
			row = corner.radius - 1 - row;
		}
		int32 column = x - (int32)corner.frame.left;
		if (corner.kind == WindowShape::RIGHT_TOP
			|| corner.kind == WindowShape::RIGHT_BOTTOM) {
			column = corner.radius - 1 - column;
		}
		return coverage[row * corner.radius + column];
	}
	return 255;
}


/*!	Goes from what is behind a window's corners as it is, \a sharp, as kept
	by _SavePixels() for the same \a region, to its blur, by how much of each
	pixel the corners cover.
*/
void
Compositor::_MixEdges(RenderingBuffer* target, Window* window,
	const BRegion& region, const std::vector<uint32>& sharp)
{
	const WindowShape& shape = window->Shape();
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();
	const uint8* saved = (const uint8*)&sharp[0];

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		for (int32 y = rect.top; y <= rect.bottom; y++) {
			uint8* dst = bits + y * bytesPerRow + rect.left * 4;
			for (int32 x = rect.left; x <= rect.right; x++) {
				uint32 cover = edge_coverage(shape, x, y);
				uint32 inverse = 255 - cover;
				dst[0] = (dst[0] * cover + saved[0] * inverse + 127) / 255;
				dst[1] = (dst[1] * cover + saved[1] * inverse + 127) / 255;
				dst[2] = (dst[2] * cover + saved[2] * inverse + 127) / 255;
				saved += 4;
				dst += 4;
			}
		}
	}
}


void
Compositor::_Fill(RenderingBuffer* target, const BRegion& region,
	const rgb_color& color)
{
	uint32 pixel = (uint32)color.blue | ((uint32)color.green << 8)
		| ((uint32)color.red << 16) | (255UL << 24);

	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		for (int32 y = rect.top; y <= rect.bottom; y++) {
			uint32* dst = (uint32*)(bits + y * bytesPerRow) + rect.left;
			for (int32 x = rect.left; x <= rect.right; x++)
				*dst++ = pixel;
		}
	}
}


void
Compositor::_PunchUnderlay(RenderingBuffer* target, const BRegion& region)
{
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		size_t pixelCount = (size_t)(rect.right - rect.left + 1);
		for (int32 y = rect.top; y <= rect.bottom; y++) {
			uint32_t* dst = (uint32_t*)(bits + y * bytesPerRow) + rect.left;
			composition_punch_underlay_span(dst, pixelCount);
		}
	}
}


void
Compositor::_Copy(RenderingBuffer* target, Window* window,
	const BRegion& region)
{
	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return;

	BRect bufferFrame = buffer.Frame();

	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		rect.left = max_c(rect.left, (int32)bufferFrame.left);
		rect.top = max_c(rect.top, (int32)bufferFrame.top);
		rect.right = min_c(rect.right, (int32)bufferFrame.right);
		rect.bottom = min_c(rect.bottom, (int32)bufferFrame.bottom);
		if (rect.left > rect.right || rect.top > rect.bottom)
			continue;

		size_t pixelCount = (size_t)(rect.right - rect.left + 1);
		size_t bytes = pixelCount * 4;
		const uint8* src = buffer.PixelAt(rect.left, rect.top);
		uint8* dst = bits + rect.top * bytesPerRow + rect.left * 4;
		if (fUnderlayAlpha) {
			for (int32 y = rect.top; y <= rect.bottom; y++) {
				composition_copy_opaque_span((uint32_t*)dst,
					(const uint32_t*)src, pixelCount);
				src += buffer.BytesPerRow();
				dst += bytesPerRow;
			}
		} else {
			for (int32 y = rect.top; y <= rect.bottom; y++) {
				memcpy(dst, src, bytes);
				src += buffer.BytesPerRow();
				dst += bytesPerRow;
			}
		}
	}
}


/*!	Mixes a window that can be seen through with what has been drawn behind
	it.
*/
void
Compositor::_Blend(RenderingBuffer* target, Window* window,
	const BRegion& region, uint8 alpha)
{
	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return;

	BRect bufferFrame = buffer.Frame();
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();
	const uint32 inverse = 255 - alpha;

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		rect.left = max_c(rect.left, (int32)bufferFrame.left);
		rect.top = max_c(rect.top, (int32)bufferFrame.top);
		rect.right = min_c(rect.right, (int32)bufferFrame.right);
		rect.bottom = min_c(rect.bottom, (int32)bufferFrame.bottom);

		for (int32 y = rect.top; y <= rect.bottom; y++) {
			const uint8* src = buffer.PixelAt(rect.left, y);
			uint8* dst = bits + y * bytesPerRow + rect.left * 4;
			if (fUnderlayAlpha) {
				for (int32 x = rect.left; x <= rect.right; x++) {
					composition_blend_over_premul(dst, src[0], src[1], src[2],
						alpha);
					src += 4;
					dst += 4;
				}
			} else {
				for (int32 x = rect.left; x <= rect.right; x++) {
					dst[0] = (src[0] * alpha + dst[0] * inverse + 127) / 255;
					dst[1] = (src[1] * alpha + dst[1] * inverse + 127) / 255;
					dst[2] = (src[2] * alpha + dst[2] * inverse + 127) / 255;
					src += 4;
					dst += 4;
				}
			}
		}
	}
}


/*!	Mixes a transparent window's contents with what has been drawn behind it,
	by the alpha of each pixel, and the window's own \a alpha on top.
*/
void
Compositor::_BlendPixels(RenderingBuffer* target, Window* window,
	const BRegion& region, uint8 alpha)
{
	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return;

	BRect bufferFrame = buffer.Frame();
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		rect.left = max_c(rect.left, (int32)bufferFrame.left);
		rect.top = max_c(rect.top, (int32)bufferFrame.top);
		rect.right = min_c(rect.right, (int32)bufferFrame.right);
		rect.bottom = min_c(rect.bottom, (int32)bufferFrame.bottom);

		for (int32 y = rect.top; y <= rect.bottom; y++) {
			const uint8* src = buffer.PixelAt(rect.left, y);
			uint8* dst = bits + y * bytesPerRow + rect.left * 4;
			for (int32 x = rect.left; x <= rect.right; x++) {
				uint32 cover = alpha == 255 ? src[3] : src[3] * alpha / 255;
				if (cover == 255) {
					dst[0] = src[0];
					dst[1] = src[1];
					dst[2] = src[2];
					if (fUnderlayAlpha)
						dst[3] = 255;
				} else if (cover != 0) {
					if (fUnderlayAlpha) {
						composition_blend_over_premul(dst, src[0], src[1],
							src[2], (uint8)cover);
					} else {
						uint32 inverse = 255 - cover;
						dst[0] = (src[0] * cover + dst[0] * inverse + 127) / 255;
						dst[1] = (src[1] * cover + dst[1] * inverse + 127) / 255;
						dst[2] = (src[2] * cover + dst[2] * inverse + 127) / 255;
					}
				}
				src += 4;
				dst += 4;
			}
		}
	}
}


/*!	Mixes a window's corner pixels with what has been drawn behind them. The
	window's own \a alpha is applied on top of the coverage of the corners.
*/
void
Compositor::_BlendEdges(RenderingBuffer* target, Window* window,
	const BRegion& region, uint8 alpha)
{
	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return;

	BRect bufferFrame = buffer.Frame();
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();

	const std::vector<WindowShape::Corner>& corners = window->Shape().Corners();
	for (size_t c = 0; c < corners.size(); c++) {
		const WindowShape::Corner& corner = corners[c];
		const uint8* coverage = WindowShape::CoverageFor(corner.radius);
		if (coverage == NULL)
			continue;

		BRegion clip(corner.frame & bufferFrame);
		clip.IntersectWith(&region);

		int32 count = clip.CountRects();
		for (int32 i = 0; i < count; i++) {
			clipping_rect rect = clip.RectAtInt(i);
			for (int32 y = rect.top; y <= rect.bottom; y++) {
				int32 row = y - (int32)corner.frame.top;
				if (corner.kind == WindowShape::LEFT_BOTTOM
					|| corner.kind == WindowShape::RIGHT_BOTTOM) {
					row = corner.radius - 1 - row;
				}
				row = max_c(0, min_c(row, corner.radius - 1));

				const uint8* src = buffer.PixelAt(rect.left, y);
				uint8* dst = bits + y * bytesPerRow + rect.left * 4;
				for (int32 x = rect.left; x <= rect.right; x++) {
					int32 column = x - (int32)corner.frame.left;
					if (corner.kind == WindowShape::RIGHT_TOP
						|| corner.kind == WindowShape::RIGHT_BOTTOM) {
						column = corner.radius - 1 - column;
					}
					column = max_c(0, min_c(column, corner.radius - 1));

					uint32 cover = coverage[row * corner.radius + column]
						* alpha / 255;
					if (fUnderlayAlpha) {
						composition_blend_over_premul(dst, src[0], src[1],
							src[2], (uint8)cover);
					} else {
						uint32 inverse = 255 - cover;
						dst[0] = (src[0] * cover + dst[0] * inverse + 127) / 255;
						dst[1] = (src[1] * cover + dst[1] * inverse + 127) / 255;
						dst[2] = (src[2] * cover + dst[2] * inverse + 127) / 255;
					}
					src += 4;
					dst += 4;
				}
			}
		}
	}
}


/*!	Darkens what has been drawn behind a window. Each rectangle of the window's
	shape casts a shadow, and each pixel gets the darkest one of them.
*/
void
Compositor::_DrawShadow(RenderingBuffer* target, Window* window,
	const BRegion& region, std::vector<uint8>& columns)
{
	const WindowShape& shape = window->Shape();
	const std::vector<BRect>& rects = shape.ShadowRects();
	const uint8* profile = WindowShape::ShadowProfile();
	const int32 margin = WindowShape::ShadowMargin();
	const bool isGlow = shape.IsGlow();
	const rgb_color glow = shape.GlowColor();
	const uint32 strength = isGlow
		? WindowShape::GlowAlpha() : WindowShape::ShadowAlpha();

	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();

	// The blurred edge at a distance from a rectangle's side
	#define EDGE(distance) ((distance) < -margin ? 0 : (distance) > margin \
		? 255 : profile[(distance) + margin])

	// Where a corner is cut off, the shadow follows its curve. The shadow of
	// a rectangle is the product of the edges along both of its sides. In the
	// quarter beyond the centre of a rounded corner, the edge along one side
	// is taken at the distance from the curve instead, and the other at the
	// radius, which is what the edge along that side is where the quarter
	// begins: the shadow rounds off without a seam.
	struct ShadowCorner {
		size_t	rect;
		int32	radius;
		int32	centerX;
		int32	centerY;
		bool	left;
		bool	top;
		uint32	edgeAtRadius;
	};
	const int32 kMaxShadowCorners = 16;
	ShadowCorner shadowCorners[kMaxShadowCorners];
	int32 shadowCornerCount = 0;

	const std::vector<WindowShape::Corner>& corners = shape.Corners();
	const int32 offset = isGlow ? 0 : WindowShape::ShadowOffset();
	for (size_t c = 0; c < corners.size()
			&& shadowCornerCount < kMaxShadowCorners; c++) {
		const WindowShape::Corner& corner = corners[c];
		// A corner covered by another part of the shape isn't round.
		if (!shape.EdgeRegion().Intersects(corner.frame))
			continue;

		ShadowCorner& shadowCorner = shadowCorners[shadowCornerCount];
		shadowCorner.left = corner.kind == WindowShape::LEFT_TOP
			|| corner.kind == WindowShape::LEFT_BOTTOM;
		shadowCorner.top = corner.kind == WindowShape::LEFT_TOP
			|| corner.kind == WindowShape::RIGHT_TOP;
		shadowCorner.radius = corner.radius;
		shadowCorner.edgeAtRadius = EDGE(corner.radius);

		// The shadow of the rectangle the corner belongs to
		BRect frame = corner.frame.OffsetByCopy(0, offset);
		for (size_t k = 0; k < rects.size(); k++) {
			const BRect& rect = rects[k];
			if (!rect.Contains(frame)
				|| (shadowCorner.left ? rect.left != frame.left
					: rect.right != frame.right)
				|| (shadowCorner.top ? rect.top != frame.top
					: rect.bottom != frame.bottom)) {
				continue;
			}

			shadowCorner.rect = k;
			shadowCorner.centerX = shadowCorner.left
				? (int32)rect.left + corner.radius
				: (int32)rect.right - corner.radius;
			shadowCorner.centerY = shadowCorner.top
				? (int32)rect.top + corner.radius
				: (int32)rect.bottom - corner.radius;
			shadowCornerCount++;
			break;
		}
	}

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = region.RectAtInt(i);
		int32 width = rect.right - rect.left + 1;

		// Columns only need to be worked out once for the whole rectangle
		columns.resize((size_t)width * rects.size());
		for (size_t k = 0; k < rects.size(); k++) {
			int32 left = (int32)rects[k].left;
			int32 right = (int32)rects[k].right;
			uint8* column = &columns[k * width];
			for (int32 x = 0; x < width; x++) {
				int32 position = rect.left + x;
				column[x] = EDGE(position - left) * EDGE(right - position) / 255;
			}
		}

		for (int32 y = rect.top; y <= rect.bottom; y++) {
			// The corners whose quarter this row goes through
			int32 rowCorners[kMaxShadowCorners];
			int32 rowCornerCount = 0;
			for (int32 c = 0; c < shadowCornerCount; c++) {
				const ShadowCorner& corner = shadowCorners[c];
				if (corner.top ? y <= corner.centerY : y >= corner.centerY)
					rowCorners[rowCornerCount++] = c;
			}

			uint8* dst = bits + y * bytesPerRow + rect.left * 4;
			for (int32 x = 0; x < width; x++) {
				const int32 px = rect.left + x;
				uint32 alpha = 0;
				for (size_t k = 0; k < rects.size(); k++) {
					int32 top = (int32)rects[k].top;
					int32 bottom = (int32)rects[k].bottom;
					uint32 rowValue = EDGE(y - top) * EDGE(bottom - y) / 255;
					uint32 value = columns[k * width + x] * rowValue;

					bool rounded = false;
					for (int32 c = 0; c < rowCornerCount; c++) {
						const ShadowCorner& corner
							= shadowCorners[rowCorners[c]];
						int32 dx = corner.left
							? corner.centerX - px : px - corner.centerX;
						if (corner.rect != k || dx < 0)
							continue;

						int32 dy = corner.top
							? corner.centerY - y : y - corner.centerY;
						// Between two steps of the profile, or the curve
						// would come out in steps.
						float distance = corner.radius
							- sqrtf((float)(dx * dx + dy * dy));
						int32 below = (int32)floorf(distance);
						uint32 fraction = (uint32)((distance - below) * 256);
						uint32 edge = (EDGE(below) * (256 - fraction)
							+ EDGE(below + 1) * fraction) >> 8;
						int32 alongX = corner.left
							? (int32)rects[k].right - px
							: px - (int32)rects[k].left;
						int32 alongY = corner.top
							? bottom - y : y - top;
						uint32 cornerValue
							= corner.edgeAtRadius * EDGE(alongX) / 255
							* (edge * EDGE(alongY) / 255);
						if (!rounded || cornerValue < value)
							value = cornerValue;
						rounded = true;
					}

					if (value > alpha)
						alpha = value;
				}

				uint32 keep = 255 - (alpha / 255) * strength / 255;
				const uint32 give = 255 - keep;
				if (fUnderlayAlpha) {
					if (isGlow) {
						composition_blend_over_premul(dst, glow.blue,
							glow.green, glow.red, (uint8)give);
					} else {
						composition_blend_over_premul(dst, 0, 0, 0,
							(uint8)give);
					}
				} else if (isGlow) {
					// Rounded, or the faint end of it comes out darker than
					// what is behind it.
					dst[0] = (dst[0] * keep + glow.blue * give + 127) / 255;
					dst[1] = (dst[1] * keep + glow.green * give + 127) / 255;
					dst[2] = (dst[2] * keep + glow.red * give + 127) / 255;
				} else {
					dst[0] = dst[0] * keep / 255;
					dst[1] = dst[1] * keep / 255;
					dst[2] = dst[2] * keep / 255;
				}
				dst += 4;
			}
		}
	}

	#undef EDGE
}


// #pragma mark - wobbling windows


/*!	Huge windows don't wobble: their masks need two bytes per pixel, and
	are built again on every step their size changes.
*/
static bool
can_wobble(Window* window)
{
	const BRect frame = window->Shape().Bounds();
	return frame.IsValid()
		&& (uint64)(frame.IntegerWidth() + 1) * (frame.IntegerHeight() + 1)
			<= 4096 * 4096;
}


/*!	Adds a wobble for \a window, not yet started. The wobble lock must be
	held.
*/
Compositor::Wobble*
Compositor::_NewWobble(Window* window)
{
	Wobble* wobble = new(std::nothrow) Wobble;
	if (wobble == NULL)
		return NULL;

	wobble->window = window;
	wobble->ready = false;
	wobble->isLamp = false;
	wobble->zooming = false;
	wobble->grabPending = false;
	wobble->released = false;
	wobble->hasInitialOrigin = false;
	wobble->initialOrigin = B_ORIGIN;
	wobble->flat = false;
	fWobbles.push_back(wobble);
	return wobble;
}


void
Compositor::StartWobble(Window* window, BPoint grab, uint8 wobbliness,
	const BPoint* initialOrigin)
{
	if (!can_wobble(window))
		return;

	{
		BAutolock _(fWobbleLock);

		Wobble* wobble = _WobbleFor(window);
		if (wobble != NULL && wobble->isLamp)
			return;
		if (wobble == NULL)
			wobble = _NewWobble(window);
		if (wobble == NULL)
			return;

		wobble->grab = grab;
		if (!wobble->ready && initialOrigin != NULL) {
			wobble->hasInitialOrigin = true;
			wobble->initialOrigin = *initialOrigin;
		}
		wobble->wobbliness = wobbliness;
		wobble->grabPending = true;
		wobble->released = false;
	}

	_ScheduleFrame();
}


void
Compositor::StartZoomWobble(Window* window, uint8 wobbliness)
{
	if (!can_wobble(window))
		return;

	{
		BAutolock _(fWobbleLock);

		// One that still wobbles goes on into the new frame by itself.
		if (_WobbleFor(window) != NULL)
			return;

		Wobble* wobble = _NewWobble(window);
		if (wobble == NULL)
			return;

		wobble->released = true;
		wobble->wobbliness = wobbliness;
		wobble->zooming = true;
		wobble->zoomFrom = window->Shape().Bounds();
		wobble->zoomDeadline = system_time() + kZoomTimeout;
	}

	_ScheduleFrame();
}


void
Compositor::ReleaseWobble(Window* window)
{
	BAutolock _(fWobbleLock);

	Wobble* wobble = _WobbleFor(window);
	if (wobble != NULL)
		wobble->released = true;
}


/*!	The window is about to be hidden as it is minimized: it pours into the
	point instead of vanishing. Its buffer is copied now, as it goes away when
	it is hidden. All windows must be locked.
*/
void
Compositor::StartMinimizeLamp(Window* window, BPoint point)
{
	if (window->IsHidden() || !window->IsBufferReady())
		return;

	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return;

	{
		BAutolock _(fWobbleLock);

		// What it was doing before is over: what it last drew has to go.
		Wobble* wobble = _WobbleFor(window);
		if (wobble != NULL && wobble->ready)
			Composite(wobble->area);
		if (wobble == NULL)
			wobble = _NewWobble(window);
		if (wobble == NULL)
			return;

		wobble->isLamp = true;
		wobble->zooming = false;
		wobble->grabPending = false;
		wobble->released = false;
		_InitWobbleMasks(wobble);

		const BRect bufferFrame = buffer.Frame();
		const uint32 rowBytes = (uint32)wobble->bufferWidth * 4;
		wobble->snapshotBytesPerRow = rowBytes;
		wobble->snapshot.resize((size_t)rowBytes * wobble->bufferHeight);
		const uint8* source = buffer.PixelAt((int32)bufferFrame.left,
			(int32)bufferFrame.top);
		for (int32 y = 0; y < wobble->bufferHeight; y++) {
			memcpy(&wobble->snapshot[(size_t)y * rowBytes],
				source + (size_t)y * buffer.BytesPerRow(), rowBytes);
		}

		wobble->lamp.SetTo(window->Shape().Bounds(), point, true,
			system_time());
		wobble->flat = false;
		_UpdateWobbleArea(wobble);
		wobble->ready = true;
	}

	_ScheduleFrame();
}


/*!	The window has been shown again after it was minimized: once it has
	drawn itself, it pours out of the point.
*/
void
Compositor::StartRestoreLamp(Window* window, BPoint point)
{
	{
		BAutolock _(fWobbleLock);

		// What it was doing before is over: what it last drew has to go.
		Wobble* wobble = _WobbleFor(window);
		if (wobble != NULL && wobble->ready)
			Composite(wobble->area);
		if (wobble == NULL)
			wobble = _NewWobble(window);
		if (wobble == NULL)
			return;

		wobble->ready = false;
		wobble->isLamp = true;
		wobble->zooming = false;
		wobble->grabPending = false;
		wobble->released = false;
		wobble->snapshot.clear();
		wobble->lampPoint = point;
		wobble->lampDeadline = system_time() + kRestoreTimeout;
	}

	_ScheduleFrame();
}


void
Compositor::ForgetWobble(Window* window)
{
	BAutolock _(fWobbleLock);

	for (size_t i = 0; i < fWobbles.size(); i++) {
		if (fWobbles[i]->window == window) {
			delete fWobbles[i];
			fWobbles.erase(fWobbles.begin() + i);
			return;
		}
	}
}


void
Compositor::_ScheduleFrame()
{
	BAutolock _(fDamageLock);
	if (!fWakePending) {
		fWakePending = true;
		release_sem(fWakeSem);
	}
}


/*!	Moves the springs of the wobbling windows on, and notes what has to be
	drawn again. Returns whether any window still wobbles. The window lock must
	be held at least for reading.
*/
bool
Compositor::_StepWobbles()
{
	BAutolock _(fWobbleLock);
	if (fWobbles.empty())
		return false;

	bigtime_t now = system_time();
	BRegion damage;

	WindowList& windows = fDesktop->CurrentWindows();
	int32 workspace = fDesktop->CurrentWorkspace();

	for (size_t i = 0; i < fWobbles.size();) {
		Wobble* wobble = fWobbles[i];

		if (wobble->isLamp) {
			if (_StepLamp(wobble, now, damage))
				i++;
			else {
				delete wobble;
				fWobbles.erase(fWobbles.begin() + i);
			}
			continue;
		}

		Window* window = windows.FirstWindow();
		while (window != NULL && window != wobble->window)
			window = window->NextWindow(workspace);

		bool alive = window != NULL && !window->IsHidden()
			&& window->IsBufferReady();
		if (alive && !wobble->ready && wobble->zooming
			&& window->Shape().Bounds() == wobble->zoomFrom) {
			// The application hasn't zoomed the window yet.
			if (now < wobble->zoomDeadline) {
				i++;
				continue;
			}
			alive = false;
		}

		// it may have grown too big to wobble meanwhile
		if (alive && !can_wobble(window))
			alive = false;

		if (alive) {
			if (!wobble->ready)
				_InitWobble(wobble, now);
			else {
				if (wobble->grabPending) {
					wobble->model.Grab(window->Frame().LeftTop() + wobble->grab,
						wobble->wobbliness);
				}

				const BRect frame = window->Shape().Bounds();
				if (!wobble->model.SetFrame(frame)) {
					_InitWobbleMasks(wobble);
					wobble->model.Resize(frame);
				} else if (_WobbleBufferMoved(wobble, window)) {
					// A window with direct access only has the part of it
					// on the screen in its buffer, which changes as it moves
					// over the screen's edge.
					_InitWobbleMasks(wobble);
				}
			}
			wobble->grabPending = false;
		}

		if (alive && wobble->released) {
			wobble->model.Release();
			wobble->released = false;
		}

		if (alive)
			alive = wobble->model.Step(now);

		if (!alive) {
			// From now on, the window is drawn as it is.
			if (wobble->ready) {
				damage.Include(&wobble->area);
				damage.Include(wobble->model.Frame());
			}
			delete wobble;
			fWobbles.erase(fWobbles.begin() + i);
			continue;
		}

		// Nothing changes on the screen while it stays as good as at rest.
		bool wasFlat = wobble->flat;
		wobble->flat = wobble->model.IsFlat();
		if (!wasFlat || !wobble->flat) {
			damage.Include(&wobble->area);
			_UpdateWobbleArea(wobble);
			damage.Include(&wobble->area);
		}
		i++;
	}

	{
		BAutolock _(fDamageLock);
		fMoved.Include(&damage);
	}
	Composite(damage);
	return !fWobbles.empty();
}


/*!	Moves a window that pours into or out of a point on, and notes what has
	to be drawn again. Returns false once it is over. The wobble lock must be
	held.
*/
bool
Compositor::_StepLamp(Wobble* wobble, bigtime_t now, BRegion& damage)
{
	Window* window = wobble->window;
	const bool minimizing = !wobble->snapshot.empty();

	if (!wobble->ready) {
		// A restored window pours out once it has been shown, and has drawn
		// itself.
		if (now >= wobble->lampDeadline)
			return false;
		if (window->IsHidden() || !window->IsBufferReady())
			return true;
		_InitWobble(wobble, now);
		damage.Include(&wobble->area);
		return true;
	}

	// Shown again while it poured into the point, or hidden again while it
	// poured out of it
	if (window->IsHidden() != minimizing) {
		damage.Include(&wobble->area);
		damage.Include(wobble->lamp.Frame());
		return false;
	}

	damage.Include(&wobble->area);
	if (!wobble->lamp.Step(now)) {
		// From now on, a restored window is drawn as it is.
		if (!minimizing)
			damage.Include(wobble->lamp.Frame());
		return false;
	}

	_UpdateWobbleArea(wobble);
	damage.Include(&wobble->area);
	return true;
}


Compositor::Wobble*
Compositor::_WobbleFor(const Window* window) const
{
	for (size_t i = 0; i < fWobbles.size(); i++) {
		if (fWobbles[i]->window == window)
			return fWobbles[i];
	}
	return NULL;
}


/*!	Starts the springs of a window that has just been grabbed or zoomed.
*/
void
Compositor::_InitWobble(Wobble* wobble, bigtime_t now)
{
	Window* window = wobble->window;
	const BRect frame = window->Shape().Bounds();
	_InitWobbleMasks(wobble);

	if (wobble->isLamp) {
		// It pours out of the point it was restored from.
		wobble->lamp.SetTo(frame, wobble->lampPoint, false, now);
	} else if (wobble->zooming) {
		// It starts out where it was before, and is pulled into its new
		// frame.
		wobble->model.SetTo(wobble->zoomFrom, wobble->zoomFrom.LeftTop(),
			wobble->wobbliness, now);
		wobble->model.Release();
		wobble->model.Zoomed();
		wobble->model.Resize(frame);
	} else {
		BPoint moved = wobble->hasInitialOrigin
			? (window->Frame().LeftTop() - wobble->initialOrigin) : B_ORIGIN;
		BRect startFrame = frame;
		if (moved != B_ORIGIN)
			startFrame.OffsetBy(-moved.x, -moved.y);
		wobble->model.SetTo(startFrame,
			window->Frame().LeftTop() - moved + wobble->grab,
			wobble->wobbliness, now);
		if (moved != B_ORIGIN)
			wobble->model.SetFrame(frame);
		wobble->hasInitialOrigin = false;
	}
	wobble->flat = false;
	_UpdateWobbleArea(wobble);
	wobble->ready = true;
}


/*!	The corners of the cells a wobbling window is drawn with, on the screen.
*/
template<typename Model>
static void
wobble_mesh(const Model& model, int32 width, int32 height,
	BPoint* points, int32& columns, int32& rows)
{
	columns = max_c(4, min_c(kMaxWobbleCells, width / kWobbleCell));
	rows = max_c(4, min_c(kMaxWobbleCells, height / kWobbleCell));

	for (int32 row = 0; row <= rows; row++) {
		for (int32 column = 0; column <= columns; column++) {
			points[row * (columns + 1) + column] = model.PointAt(
				(float)column / columns, (float)row / rows);
		}
	}
}


/*!	The corners of the cells \a wobble is drawn with now, along its springs
	or its funnel.
*/
void
Compositor::_WobbleMesh(const Wobble* wobble, BPoint* points, int32& columns,
	int32& rows) const
{
	if (wobble->isLamp) {
		wobble_mesh(wobble->lamp, wobble->width, wobble->height, points,
			columns, rows);
	} else {
		wobble_mesh(wobble->model, wobble->width, wobble->height, points,
			columns, rows);
	}
}


/*!	Finds out which part of the screen a wobbling window covers: the frames
	of blocks of its cells, so that a window that is bent doesn't take the
	whole rectangle round it.
*/
void
Compositor::_UpdateWobbleArea(Wobble* wobble)
{
	wobble->area.MakeEmpty();

	if (wobble->flat) {
		wobble->bounds = wobble->model.Frame();
		wobble->area.Include(wobble->bounds);
		return;
	}

	BPoint points[(kMaxWobbleCells + 1) * (kMaxWobbleCells + 1)];
	int32 columns, rows;
	_WobbleMesh(wobble, points, columns, rows);

	const int32 blockColumns = (columns + 7) / 8;
	const int32 blockRows = (rows + 7) / 8;
	for (int32 top = 0; top < rows; top += blockRows) {
		int32 bottom = min_c(top + blockRows, rows);
		for (int32 left = 0; left < columns; left += blockColumns) {
			int32 right = min_c(left + blockColumns, columns);

			BPoint first = points[top * (columns + 1) + left];
			BRect block(first, first);
			for (int32 row = top; row <= bottom; row++) {
				for (int32 column = left; column <= right; column++) {
					const BPoint& point = points[row * (columns + 1) + column];
					block.left = min_c(block.left, point.x);
					block.top = min_c(block.top, point.y);
					block.right = max_c(block.right, point.x);
					block.bottom = max_c(block.bottom, point.y);
				}
			}
			wobble->area.Include(BRect(floorf(block.left), floorf(block.top),
				ceilf(block.right), ceilf(block.bottom)));
		}
	}

	wobble->bounds = wobble->area.Frame();
}


/*!	Notes how much of each pixel of the window, as it is now, its outline
	and its shadow cover.
*/
void
Compositor::_InitWobbleMasks(Wobble* wobble)
{
	Window* window = wobble->window;
	const WindowShape& shape = window->Shape();
	const BRect frame = shape.Bounds();
	const int32 left = (int32)frame.left;
	const int32 top = (int32)frame.top;
	const int32 width = frame.IntegerWidth() + 1;
	const int32 height = frame.IntegerHeight() + 1;

	wobble->width = width;
	wobble->height = height;
	wobble->coverage.assign((size_t)width * height, 0);
	wobble->shade.assign((size_t)width * height, 0);

	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	BRect bufferFrame = buffer.Frame();
	wobble->bufferLeft = (int32)bufferFrame.left - left;
	wobble->bufferTop = (int32)bufferFrame.top - top;
	wobble->bufferWidth = bufferFrame.IntegerWidth() + 1;
	wobble->bufferHeight = bufferFrame.IntegerHeight() + 1;

	// Only what is in the buffer can be drawn.
	BRegion opaque(shape.OpaqueRegion());
	BRegion inBuffer(bufferFrame);
	opaque.IntersectWith(&inBuffer);
	int32 count = opaque.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = opaque.RectAtInt(i);
		for (int32 y = rect.top; y <= rect.bottom; y++) {
			memset(&wobble->coverage[(size_t)(y - top) * width + rect.left
				- left], 255, rect.right - rect.left + 1);
		}
	}

	const std::vector<WindowShape::Corner>& corners = shape.Corners();
	for (size_t c = 0; c < corners.size(); c++) {
		const WindowShape::Corner& corner = corners[c];
		const uint8* coverage = WindowShape::CoverageFor(corner.radius);
		if (coverage == NULL)
			continue;

		BRegion edge(corner.frame & bufferFrame);
		edge.IntersectWith(&shape.EdgeRegion());
		count = edge.CountRects();
		for (int32 i = 0; i < count; i++) {
			clipping_rect rect = edge.RectAtInt(i);
			for (int32 y = rect.top; y <= rect.bottom; y++) {
				int32 row = y - (int32)corner.frame.top;
				if (corner.kind == WindowShape::LEFT_BOTTOM
					|| corner.kind == WindowShape::RIGHT_BOTTOM) {
					row = corner.radius - 1 - row;
				}
				row = max_c(0, min_c(row, corner.radius - 1));
				for (int32 x = rect.left; x <= rect.right; x++) {
					int32 column = x - (int32)corner.frame.left;
					if (corner.kind == WindowShape::RIGHT_TOP
						|| corner.kind == WindowShape::RIGHT_BOTTOM) {
						column = corner.radius - 1 - column;
					}
					column = max_c(0, min_c(column, corner.radius - 1));
					wobble->coverage[(size_t)(y - top) * width + x - left]
						= coverage[row * corner.radius + column];
				}
			}
		}
	}

	// The shadow, worked out as in _DrawShadow(), where the window doesn't
	// hide it
	wobble->isGlow = shape.IsGlow();
	wobble->glowColor = shape.GlowColor();
	if (shape.HasShadow()) {
		const std::vector<BRect>& rects = shape.ShadowRects();
		const uint8* profile = WindowShape::ShadowProfile();
		const int32 margin = WindowShape::ShadowMargin();
		const uint32 strength = shape.IsGlow()
			? WindowShape::GlowAlpha() : WindowShape::ShadowAlpha();

		#define EDGE(distance) ((distance) < -margin ? 0 \
			: (distance) > margin ? 255 : profile[(distance) + margin])

		BRect shadowFrame = shape.ShadowFrame() & frame;
		for (int32 y = (int32)shadowFrame.top; y <= (int32)shadowFrame.bottom;
				y++) {
			for (int32 x = (int32)shadowFrame.left;
					x <= (int32)shadowFrame.right; x++) {
				size_t index = (size_t)(y - top) * width + x - left;
				if (wobble->coverage[index] == 255)
					continue;

				uint32 alpha = 0;
				for (size_t k = 0; k < rects.size(); k++) {
					uint32 value = EDGE(x - (int32)rects[k].left)
						* EDGE((int32)rects[k].right - x) / 255
						* (EDGE(y - (int32)rects[k].top)
							* EDGE((int32)rects[k].bottom - y) / 255);
					if (value > alpha)
						alpha = value;
				}
				wobble->shade[index] = (alpha / 255) * strength / 255;
			}
		}

		#undef EDGE
	}

	wobble->transparent.left = 0;
	wobble->transparent.top = 0;
	wobble->transparent.right = -1;
	wobble->transparent.bottom = -1;
	if (window->IsTransparent()) {
		BRect contents = window->TransparentRegion().Frame();
		if (contents.IsValid()) {
			wobble->transparent.left = (int32)contents.left - left;
			wobble->transparent.top = (int32)contents.top - top;
			wobble->transparent.right = (int32)contents.right - left;
			wobble->transparent.bottom = (int32)contents.bottom - top;
		}
	}

	// Inside these, a pixel is mixed from the window alone.
	wobble->solidLeft.assign(height, 1);
	wobble->solidRight.assign(height, 0);
	for (int32 y = 0; y < height; y++) {
		const uint8* row = &wobble->coverage[(size_t)y * width];
		bool inTransparent = y >= wobble->transparent.top
			&& y <= wobble->transparent.bottom;
		int32 x = 0;
		while (x < width && row[x] != 255)
			x++;
		int32 left = x;
		while (x < width && row[x] == 255
			&& (!inTransparent || x < wobble->transparent.left
				|| x > wobble->transparent.right)) {
			x++;
		}
		if (x > left) {
			wobble->solidLeft[y] = left;
			wobble->solidRight[y] = x - 1;
		}
	}
}


/*!	Whether the part of the window that its buffer has is no longer the one
	the wobble's masks were made for.
*/
bool
Compositor::_WobbleBufferMoved(const Wobble* wobble, Window* window) const
{
	const BRect frame = window->Shape().Bounds();
	const BRect bufferFrame = window->BufferInterface()->Buffer().Frame();
	return (int32)bufferFrame.left - (int32)frame.left != wobble->bufferLeft
		|| (int32)bufferFrame.top - (int32)frame.top != wobble->bufferTop
		|| bufferFrame.IntegerWidth() + 1 != wobble->bufferWidth
		|| bufferFrame.IntegerHeight() + 1 != wobble->bufferHeight;
}


/*!	Draws a wobbling window along its springs, as a mesh of triangles that
	each show a part of the window.
*/
void
Compositor::_DrawWobble(RenderingBuffer* target, Window* window,
	const Wobble* wobble, const BRegion& region, uint8 alpha)
{
	const uint8* pixels = NULL;
	uint32 bytesPerRow = 0;
	if (!wobble->snapshot.empty()) {
		// A minimized window, which has no buffer anymore
		pixels = &wobble->snapshot[0];
		bytesPerRow = wobble->snapshotBytesPerRow;
	} else {
		const WindowBuffer& buffer = window->BufferInterface()->Buffer();
		if (buffer.InitCheck() != B_OK)
			return;

		// The window has changed size, and the springs stop in the next
		// frame.
		BRect bufferFrame = buffer.Frame();
		if (bufferFrame.IntegerWidth() + 1 != wobble->bufferWidth
			|| bufferFrame.IntegerHeight() + 1 != wobble->bufferHeight) {
			return;
		}

		pixels = buffer.PixelAt((int32)bufferFrame.left,
			(int32)bufferFrame.top);
		bytesPerRow = buffer.BytesPerRow();
	}

	BPoint points[(kMaxWobbleCells + 1) * (kMaxWobbleCells + 1)];
	int32 columns, rows;
	_WobbleMesh(wobble, points, columns, rows);

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect clip = region.RectAtInt(i);

		for (int32 row = 0; row < rows; row++) {
			for (int32 column = 0; column < columns; column++) {
				const BPoint* corner = &points[row * (columns + 1) + column];
				const BPoint& leftTop = corner[0];
				const BPoint& rightTop = corner[1];
				const BPoint& leftBottom = corner[columns + 1];
				const BPoint& rightBottom = corner[columns + 2];

				float left = min_c(min_c(leftTop.x, rightTop.x),
					min_c(leftBottom.x, rightBottom.x));
				float right = max_c(max_c(leftTop.x, rightTop.x),
					max_c(leftBottom.x, rightBottom.x));
				float top = min_c(min_c(leftTop.y, rightTop.y),
					min_c(leftBottom.y, rightBottom.y));
				float bottom = max_c(max_c(leftTop.y, rightTop.y),
					max_c(leftBottom.y, rightBottom.y));
				if (right < clip.left || left > clip.right + 1
					|| bottom < clip.top || top > clip.bottom + 1) {
					continue;
				}

				float sourceLeft = (float)wobble->width * column / columns;
				float sourceRight = (float)wobble->width * (column + 1)
					/ columns;
				float sourceTop = (float)wobble->height * row / rows;
				float sourceBottom = (float)wobble->height * (row + 1) / rows;

				BPoint triangle[3] = { leftTop, rightTop, rightBottom };
				BPoint sources[3] = { BPoint(sourceLeft, sourceTop),
					BPoint(sourceRight, sourceTop),
					BPoint(sourceRight, sourceBottom) };
				_FillTriangle(target, wobble, pixels, bytesPerRow, clip,
					triangle, sources, alpha);

				triangle[1] = rightBottom;
				triangle[2] = leftBottom;
				sources[1] = BPoint(sourceRight, sourceBottom);
				sources[2] = BPoint(sourceLeft, sourceBottom);
				_FillTriangle(target, wobble, pixels, bytesPerRow, clip,
					triangle, sources, alpha);
			}
		}
	}
}


/*!	Where an edge from \a a to \a b, with \a a above it, crosses the row at
	\a y. Neighbouring triangles get the same result for the edge they share,
	so that no pixel is drawn twice, or left out.
*/
static inline float
edge_x(const BPoint& a, const BPoint& b, float y)
{
	if (b.y == a.y)
		return a.x;
	return a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y);
}


/*!	Draws one triangle of a wobbling window: the pixels whose centres are in
	it, each mixed from the four pixels of the window closest to where it
	comes from, with their coverage, and the shadow behind them.
*/
void
Compositor::_FillTriangle(RenderingBuffer* target, const Wobble* wobble,
	const uint8* pixels, uint32 bytesPerRow, const clipping_rect& clip,
	const BPoint* points, const BPoint* sources, uint8 alpha)
{
	const float x0 = points[0].x;
	const float y0 = points[0].y;
	const float determinant = (points[1].x - x0) * (points[2].y - y0)
		- (points[2].x - x0) * (points[1].y - y0);
	if (fabsf(determinant) < 0.001f)
		return;

	// How the source changes along the screen
	const float u1 = sources[1].x - sources[0].x;
	const float u2 = sources[2].x - sources[0].x;
	const float v1 = sources[1].y - sources[0].y;
	const float v2 = sources[2].y - sources[0].y;
	const float uPerX = (u1 * (points[2].y - y0) - u2 * (points[1].y - y0))
		/ determinant;
	const float uPerY = (u2 * (points[1].x - x0) - u1 * (points[2].x - x0))
		/ determinant;
	const float vPerX = (v1 * (points[2].y - y0) - v2 * (points[1].y - y0))
		/ determinant;
	const float vPerY = (v2 * (points[1].x - x0) - v1 * (points[2].x - x0))
		/ determinant;

	// From the top to the bottom
	int32 a = 0, b = 1, c = 2;
	if (points[b].y < points[a].y) {
		int32 swap = a; a = b; b = swap;
	}
	if (points[c].y < points[b].y) {
		int32 swap = b; b = c; c = swap;
	}
	if (points[b].y < points[a].y) {
		int32 swap = a; a = b; b = swap;
	}
	const BPoint& top = points[a];
	const BPoint& middle = points[b];
	const BPoint& bottom = points[c];

	int32 firstRow = max_c((int32)ceilf(top.y - 0.5f), clip.top);
	int32 lastRow = min_c((int32)ceilf(bottom.y - 0.5f) - 1, clip.bottom);

	uint8* bits = (uint8*)target->Bits();
	const uint32 targetBytesPerRow = target->BytesPerRow();
	const int32 width = wobble->width;
	const int32 height = wobble->height;
	const uint8* coverage = &wobble->coverage[0];
	const uint8* shade = &wobble->shade[0];
	const clipping_rect& transparent = wobble->transparent;
	const rgb_color glow = wobble->glowColor;
	const int32* solidLeft = &wobble->solidLeft[0];
	const int32* solidRight = &wobble->solidRight[0];

	for (int32 y = firstRow; y <= lastRow; y++) {
		float centerY = y + 0.5f;
		float longX = edge_x(top, bottom, centerY);
		float shortX = centerY < middle.y
			? edge_x(top, middle, centerY) : edge_x(middle, bottom, centerY);
		float leftX = min_c(longX, shortX);
		float rightX = max_c(longX, shortX);

		int32 first = max_c((int32)ceilf(leftX - 0.5f), clip.left);
		int32 last = min_c((int32)ceilf(rightX - 0.5f) - 1, clip.right);
		if (first > last)
			continue;

		// The source of the first pixel, less half a pixel to find the four
		// around it, in 1/65536 of a pixel
		float u = sources[0].x + (first + 0.5f - x0) * uPerX
			+ (centerY - y0) * uPerY - 0.5f;
		float v = sources[0].y + (first + 0.5f - x0) * vPerX
			+ (centerY - y0) * vPerY - 0.5f;
		int32 fixedU = (int32)(u * 65536);
		int32 fixedV = (int32)(v * 65536);
		const int32 stepU = (int32)(uPerX * 65536);
		const int32 stepV = (int32)(vPerX * 65536);

		uint8* dst = bits + y * targetBytesPerRow + first * 4;
		for (int32 x = first; x <= last; x++, dst += 4, fixedU += stepU,
				fixedV += stepV) {
			// The pixel closest to the source carries the shadow.
			int32 nearestX = (fixedU + 32768) >> 16;
			int32 nearestY = (fixedV + 32768) >> 16;
			if (nearestX < -1 || nearestX > width || nearestY < -1
				|| nearestY > height) {
				continue;
			}

			uint32 give = 0;
			if (nearestX >= 0 && nearestX < width && nearestY >= 0
				&& nearestY < height) {
				give = shade[nearestY * width + nearestX];
			}

			const int32 sourceX = fixedU >> 16;
			const int32 sourceY = fixedV >> 16;
			const uint32 fractionX = (fixedU >> 10) & 63;
			const uint32 fractionY = (fixedV >> 10) & 63;
			const uint32 weights[4] = {
				(64 - fractionX) * (64 - fractionY),
				fractionX * (64 - fractionY),
				(64 - fractionX) * fractionY,
				fractionX * fractionY
			};

			// Most of the window: four pixels it covers fully, and no shadow
			if (sourceY >= 0 && sourceY + 1 < height
				&& sourceX >= solidLeft[sourceY]
				&& sourceX >= solidLeft[sourceY + 1]
				&& sourceX + 1 <= solidRight[sourceY]
				&& sourceX + 1 <= solidRight[sourceY + 1]) {
				const uint8* src = pixels
					+ (intptr_t)(sourceY - wobble->bufferTop) * bytesPerRow
					+ (intptr_t)(sourceX - wobble->bufferLeft) * 4;
				const uint8* below = src + bytesPerRow;
				uint32 values[3];
				for (int32 c = 0; c < 3; c++) {
					values[c] = (src[c] * weights[0] + src[c + 4] * weights[1]
						+ below[c] * weights[2] + below[c + 4] * weights[3]
						+ 2048) >> 12;
				}
				if (alpha == 255) {
					dst[0] = values[0];
					dst[1] = values[1];
					dst[2] = values[2];
					if (fUnderlayAlpha)
						dst[3] = 255;
				} else if (fUnderlayAlpha) {
					composition_blend_over_premul(dst, (uint8)values[0],
						(uint8)values[1], (uint8)values[2], alpha);
				} else {
					const uint32 inverse = 255 - alpha;
					for (int32 c = 0; c < 3; c++) {
						dst[c] = (values[c] * alpha + dst[c] * inverse + 127)
							/ 255;
					}
				}
				continue;
			}

			uint32 total = 0;
			uint32 blue = 0, green = 0, red = 0;
			for (int32 k = 0; k < 4; k++) {
				int32 tapX = sourceX + (k & 1);
				int32 tapY = sourceY + (k >> 1);
				if (weights[k] == 0 || tapX < 0 || tapX >= width || tapY < 0
					|| tapY >= height) {
					continue;
				}

				uint32 cover = coverage[tapY * width + tapX];
				if (cover == 0)
					continue;

				const uint8* src = pixels
					+ (intptr_t)(tapY - wobble->bufferTop) * bytesPerRow
					+ (intptr_t)(tapX - wobble->bufferLeft) * 4;
				if (tapX >= transparent.left && tapX <= transparent.right
					&& tapY >= transparent.top && tapY <= transparent.bottom) {
					cover = cover * src[3] / 255;
					if (cover == 0)
						continue;
				}

				uint32 weight = weights[k] * cover;
				total += weight;
				blue += weight * src[0];
				green += weight * src[1];
				red += weight * src[2];
			}

			if (give != 0) {
				if (fUnderlayAlpha) {
					if (wobble->isGlow) {
						composition_blend_over_premul(dst, glow.blue,
							glow.green, glow.red, (uint8)give);
					} else {
						composition_blend_over_premul(dst, 0, 0, 0,
							(uint8)give);
					}
				} else {
					const uint32 keep = 255 - give;
					if (wobble->isGlow) {
						dst[0] = (dst[0] * keep + glow.blue * give + 127)
							/ 255;
						dst[1] = (dst[1] * keep + glow.green * give + 127)
							/ 255;
						dst[2] = (dst[2] * keep + glow.red * give + 127)
							/ 255;
					} else {
						dst[0] = dst[0] * keep / 255;
						dst[1] = dst[1] * keep / 255;
						dst[2] = dst[2] * keep / 255;
					}
				}
			}

			if (total == 0)
				continue;

			uint32 cover = (total + 2048) >> 12;
			if (alpha != 255)
				cover = cover * alpha / 255;
			const uint32 half = total / 2;
			const uint32 srcBlue = (blue + half) / total;
			const uint32 srcGreen = (green + half) / total;
			const uint32 srcRed = (red + half) / total;
			if (cover >= 255) {
				dst[0] = srcBlue;
				dst[1] = srcGreen;
				dst[2] = srcRed;
				if (fUnderlayAlpha)
					dst[3] = 255;
			} else if (cover != 0) {
				if (fUnderlayAlpha) {
					composition_blend_over_premul(dst, (uint8)srcBlue,
						(uint8)srcGreen, (uint8)srcRed, (uint8)cover);
				} else {
					const uint32 inverse = 255 - cover;
					dst[0] = (srcBlue * cover + dst[0] * inverse + 127) / 255;
					dst[1] = (srcGreen * cover + dst[1] * inverse + 127) / 255;
					dst[2] = (srcRed * cover + dst[2] * inverse + 127) / 255;
				}
			}
		}
	}
}


static BRect
native_transform_frame(Window* window)
{
	BRect frame = window->Shape().Bounds();
	return frame.IsValid() ? frame : window->Frame();
}


void
Compositor::_EraseTransform(size_t index, BRegion& damage, bool includeNative)
{
	Transform* tf = fTransforms[index];
	damage.Include(&tf->area);
	if (includeNative && tf->window != NULL)
		damage.Include(native_transform_frame(tf->window));
	delete tf;
	fTransforms.erase(fTransforms.begin() + index);
}


void
Compositor::_RetargetTransform(Transform* tf, const BRect& targetFrame,
	uint8 targetAlpha, bigtime_t now, bigtime_t durationUs, bool clearing,
	BRegion& damage)
{
	damage.Include(&tf->area);
	tf->startFrame = tf->currentFrame;
	tf->targetFrame = targetFrame;
	tf->startAlpha = tf->currentAlpha;
	tf->targetAlpha = targetAlpha;
	tf->startTime = now;
	tf->durationUs = durationUs;
	tf->clearing = clearing;
	if (durationUs <= 0) {
		tf->currentFrame = targetFrame;
		tf->currentAlpha = targetAlpha;
		tf->area = _TransformBoundsRegion(targetFrame);
		damage.Include(&tf->area);
	}
}


void
Compositor::_DamageMoved(const BRegion& damage)
{
	if (damage.CountRects() == 0)
		return;
	{
		BAutolock _(fDamageLock);
		fMoved.Include(&damage);
	}
	Composite(damage);
}


void
Compositor::SetWindowTransforms(team_id ownerTeam,
	const TransformInput* inputs, int32 count, uint32 durationMs)
{
	const bigtime_t now = system_time();
	const bigtime_t durationUs = (bigtime_t)durationMs * 1000LL;
	BRegion damage;

	{
		BAutolock _(fWobbleLock);

		// Single active session owner: a non-empty update from a new team
		// releases stale transforms from any previous team (anti-squatting).
		for (size_t i = 0; i < fTransforms.size();) {
			Transform* tf = fTransforms[i];
			if (tf->ownerTeam != ownerTeam) {
				if (count > 0)
					_EraseTransform(i, damage, true);
				else
					i++;
				continue;
			}

			const TransformInput* match = NULL;
			for (int32 j = 0; j < count && match == NULL; j++) {
				if (inputs[j].window == tf->window)
					match = &inputs[j];
			}

			if (match != NULL) {
				tf->zOrder = match->zOrder;
				_RetargetTransform(tf, match->targetFrame, match->alpha, now,
					durationUs, false, damage);
				i++;
			} else if (durationUs > 0 && tf->window != NULL
				&& BPrivate::ValidateWindowTransformTarget(
					native_transform_frame(tf->window))) {
				_RetargetTransform(tf, native_transform_frame(tf->window),
					tf->window->CompositeAlpha(), now, durationUs, true,
					damage);
				i++;
			} else
				_EraseTransform(i, damage, true);
		}

		for (int32 j = 0; j < count; j++) {
			Window* window = inputs[j].window;
			if (window == NULL || _TransformFor(window) != NULL)
				continue;
			if (fTransforms.size() >= (size_t)BPrivate::kMaxWindowTransforms) {
				for (size_t k = 0; k < fTransforms.size(); k++) {
					if (fTransforms[k]->clearing) {
						_EraseTransform(k, damage, true);
						break;
					}
				}
				if (fTransforms.size()
					>= (size_t)BPrivate::kMaxWindowTransforms)
					break;
			}
			Transform* tf = new(std::nothrow) Transform;
			if (tf == NULL)
				break;
			BRect nativeFrame = native_transform_frame(window);
			bool valid = BPrivate::ValidateWindowTransformTarget(nativeFrame);
			tf->window = window;
			tf->ownerTeam = ownerTeam;
			tf->zOrder = inputs[j].zOrder;
			tf->currentFrame = valid ? nativeFrame : inputs[j].targetFrame;
			tf->currentAlpha = window->CompositeAlpha();
			tf->area = _TransformBoundsRegion(tf->currentFrame);
			_RetargetTransform(tf, inputs[j].targetFrame, inputs[j].alpha, now,
				valid ? durationUs : 0, false, damage);
			if (valid)
				damage.Include(nativeFrame);
			fTransforms.push_back(tf);
		}
	}

	_DamageMoved(damage);
	if (durationUs > 0)
		_ScheduleFrame();
}


void
Compositor::ForgetWindowTransform(Window* window)
{
	BRegion damage;
	{
		BAutolock _(fWobbleLock);
		for (size_t i = 0; i < fTransforms.size(); i++) {
			if (fTransforms[i]->window == window) {
				_EraseTransform(i, damage, true);
				break;
			}
		}
	}
	_DamageMoved(damage);
}


Compositor::Transform*
Compositor::_TransformFor(const Window* window) const
{
	for (size_t i = 0; i < fTransforms.size(); i++) {
		if (fTransforms[i]->window == window)
			return fTransforms[i];
	}
	return NULL;
}


bool
Compositor::_StepTransforms()
{
	const bigtime_t now = system_time();
	BRegion damage;
	bool anyAnimating = false;

	{
		BAutolock _(fWobbleLock);
		if (fTransforms.empty())
			return false;

		for (size_t i = 0; i < fTransforms.size();) {
			Transform* tf = fTransforms[i];
			float t = BPrivate::EaseOutCubicProgress(now, tf->startTime,
				tf->durationUs);
			BRect nextFrame = BPrivate::InterpolateTransformRect(tf->startFrame,
				tf->targetFrame, t);
			uint8 nextAlpha = BPrivate::InterpolateTransformAlpha(
				tf->startAlpha, tf->targetAlpha, t);
			if (nextFrame != tf->currentFrame
				|| nextAlpha != tf->currentAlpha) {
				damage.Include(&tf->area);
				tf->currentFrame = nextFrame;
				tf->currentAlpha = nextAlpha;
				tf->area = _TransformBoundsRegion(tf->currentFrame);
				damage.Include(&tf->area);
			}
			if (t >= 1.0f && tf->clearing) {
				_EraseTransform(i, damage, true);
				continue;
			}
			anyAnimating |= (t < 1.0f);
			i++;
		}
	}

	_DamageMoved(damage);
	return anyAnimating;
}


void
Compositor::_DrawTransformed(RenderingBuffer* target, const Layer* layer,
	const BRegion& region) const
{
	Window* window = layer->window;
	const Transform* tf = layer->transform;
	if (window == NULL || tf == NULL || window->BufferInterface() == NULL)
		return;

	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return;

	const BRect srcFull = layer->transformSrcBounds & buffer.Frame();
	const BRect dstFrame = tf->currentFrame;
	if (!BPrivate::ValidateWindowTransformTarget(srcFull)
		|| !BPrivate::ValidateWindowTransformTarget(dstFrame)) {
		return;
	}

	const int32 srcX0 = (int32)srcFull.left;
	const int32 srcY0 = (int32)srcFull.top;
	const int32 srcW = srcFull.IntegerWidth() + 1;
	const int32 srcH = srcFull.IntegerHeight() + 1;
	const int32 dstX0 = (int32)floorf(dstFrame.left + 0.5f);
	const int32 dstY0 = (int32)floorf(dstFrame.top + 0.5f);
	const int32 dstX1 = (int32)floorf(dstFrame.right + 0.5f);
	const int32 dstY1 = (int32)floorf(dstFrame.bottom + 0.5f);
	const int32 dstW = dstX1 - dstX0 + 1;
	const int32 dstH = dstY1 - dstY0 + 1;
	if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0)
		return;

	uint8* dstBits = (uint8*)target->Bits();
	const size_t dstBpr = target->BytesPerRow();
	const bool isTrans = window->IsTransparent();
	const std::vector<WindowShape::Corner>& corners = window->Shape().Corners();
	for (int32 c = 0; c < region.CountRects(); c++) {
		clipping_rect clip = region.RectAtInt(c);
		clip.left = max_c(clip.left, dstX0);
		clip.top = max_c(clip.top, dstY0);
		clip.right = min_c(clip.right, dstX1);
		clip.bottom = min_c(clip.bottom, dstY1);
		if (clip.left > clip.right || clip.top > clip.bottom)
			continue;

		for (int32 y = clip.top; y <= clip.bottom; y++) {
			int32 y0 = 0;
			int32 y1 = 0;
			uint32 fy = 0;
			BPrivate::ComputeScaledSourceRow(y, dstY0, dstH, srcH, y0, y1, fy);
			const int32 srcAbsY = srcY0 + y0;
			const int32 srcAbsY1 = srcY0 + y1;
			const uint32* row0 = (const uint32*)buffer.PixelAt(srcX0, srcAbsY);
			const uint32* row1 = (const uint32*)buffer.PixelAt(srcX0, srcAbsY1);
			uint32* dstLine = (uint32*)(dstBits + (size_t)y * dstBpr);

			for (int32 pass = 0; pass < 3; pass++) {
				const BRegion& reg = pass == 0 ? layer->opaque
					: (pass == 1 ? layer->clear : layer->edge);
				for (int32 r = 0; r < reg.CountRects(); r++) {
					clipping_rect sr = reg.RectAtInt(r);
					if (srcAbsY < sr.top || srcAbsY > sr.bottom)
						continue;
					int32 srL = max_c(sr.left, srcX0);
					int32 srR = min_c(sr.right, srcX0 + srcW - 1);
					int32 spL = max_c(clip.left, dstX0
						+ (int32)(((int64)(srL - srcX0) * dstW) / srcW));
					int32 spR = min_c(clip.right, dstX0 - 1
						+ (int32)(((int64)(srR - srcX0 + 1) * dstW) / srcW));
					if (srL > srR || spL > spR)
						continue;
					if (pass < 2) {
						bool y1Ok = srcAbsY1 <= sr.bottom;
						BPrivate::ScaleWindowRowBgra32(dstLine + spL, spL, spR,
							dstX0, dstW, row0, y1Ok ? row1 : row0, srcW,
							y1Ok ? fy : 0, layer->alpha, pass == 1, srL - srcX0,
							srR - srcX0);
						continue;
					}
					for (size_t k = 0; k < corners.size(); k++) {
						const WindowShape::Corner& cn = corners[k];
						if (!cn.frame.Contains(BPoint(srL, srcAbsY)))
							continue;
						const uint8* cm = WindowShape::CoverageFor(cn.radius);
						if (cm == NULL)
							break;
						int32 row = srcAbsY - (int32)cn.frame.top;
						if (cn.kind == WindowShape::LEFT_BOTTOM
							|| cn.kind == WindowShape::RIGHT_BOTTOM)
							row = cn.radius - 1 - row;
						row = max_c(0, min_c(row, cn.radius - 1));
						for (int32 x = spL; x <= spR; x++) {
							int32 sx = max_c(srL, min_c(srcX0
								+ (int32)((((int64)(x - dstX0) * 2 + 1) * srcW)
									/ (2 * (int64)dstW)), srR));
							int32 col = sx - (int32)cn.frame.left;
							if (cn.kind == WindowShape::RIGHT_TOP
								|| cn.kind == WindowShape::RIGHT_BOTTOM)
								col = cn.radius - 1 - col;
							col = max_c(0, min_c(col, cn.radius - 1));
							uint32 cov = cm[row * cn.radius + col]
								* (uint32)layer->alpha / 255u;
							uint32 s = row0[sx - srcX0];
							if (isTrans && window->TransparentRegion()
									.Contains(BPoint(sx, srcAbsY)))
								cov = cov * ((s >> 24) & 0xFFu) / 255u;
							if (cov != 0) {
								dstLine[x] = (cov >= 255 ? s
									: BPrivate::_LerpBgra32(dstLine[x], s,
										cov + (cov >> 7))) | 0xFF000000u;
							}
						}
						break;
					}
				}
			}
		}
	}
}
