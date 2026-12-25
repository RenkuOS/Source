/*
 * Copyright 2005-2012, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 */


#include "HWInterface.h"

#include <algorithm>
#include <new>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Autolock.h>

#include <vesa/vesa_info.h>

#if defined(__aarch64__)
	// GCC's arm_neon.h trips -Werror=narrowing in C++
#	pragma GCC diagnostic push
#	pragma GCC diagnostic ignored "-Wnarrowing"
#	include <arm_neon.h>
#	pragma GCC diagnostic pop
#endif

#include "drawing_support.h"

#include "DrawingEngine.h"
#include "ParallelRows.h"
#include "RenderingBuffer.h"
#include "ScreenRotation.h"
#include "SystemPalette.h"


using std::nothrow;


namespace {

#if defined(__aarch64__)

/*!	Copies fewer than 64 bytes, a multiple of 4, with at most one store of
	each size, smallest first, so that a copy ending at a 64-byte boundary
	only uses aligned stores.
*/
static inline void
copy_short(uint8* dst, const uint8* src, uint32 bytes)
{
	if ((bytes & 4) != 0) {
		vst1_lane_u32((uint32*)dst, vld1_dup_u32((const uint32*)src), 0);
		dst += 4;
		src += 4;
	}
	if ((bytes & 8) != 0) {
		vst1_u8(dst, vld1_u8(src));
		dst += 8;
		src += 8;
	}
	if ((bytes & 16) != 0) {
		vst1q_u8(dst, vld1q_u8(src));
		dst += 16;
		src += 16;
	}
	if ((bytes & 32) != 0)
		vst1q_u8_x2(dst, vld1q_u8_x2(src));
}


/*!	Copies one row of 32-bit pixels to the front buffer; \a dst must be
	4-byte aligned and \a bytes a multiple of 4.

	The frame buffer is mapped write-combining (Normal non-cacheable). On a
	Cortex-A72, memcpy() writes it at about 0.5 GB/s for half of the
	destination alignments, while this loop, which fills each 64-byte line
	with one aligned 64-byte store, reaches about 2 GB/s on one core at every
	alignment, more than memcpy() on four cores.
*/
static void
copy_row_to_front(uint8* dst, const uint8* src, int32 bytes)
{
	uint32 head = (0 - (addr_t)dst) & 63;
	if (head > (uint32)bytes)
		head = bytes;
	copy_short(dst, src, head);
	dst += head;
	src += head;
	bytes -= head;

	for (; bytes >= 64; bytes -= 64) {
		vst1q_u8_x4(dst, vld1q_u8_x4(src));
		dst += 64;
		src += 64;
	}
	copy_short(dst, src, bytes);
}

#else	// !__aarch64__

struct RowCopy {
	uint8*			dst;
	const uint8*	src;
	uint32			dstBPR;
	uint32			srcBPR;
	int32			bytes;
};


static void
copy_rows(void* cookie, int32 first, int32 count)
{
	const RowCopy& copy = *(const RowCopy*)cookie;
	uint8* dst = copy.dst + (size_t)first * copy.dstBPR;
	const uint8* src = copy.src + (size_t)first * copy.srcBPR;
	for (int32 i = 0; i < count; i++) {
		memcpy(dst, src, copy.bytes);
		dst += copy.dstBPR;
		src += copy.srcBPR;
	}
}

#endif	// !__aarch64__

}	// namespace


HWInterfaceListener::HWInterfaceListener()
{
}


HWInterfaceListener::~HWInterfaceListener()
{
}


// #pragma mark - HWInterface


HWInterface::HWInterface()
	:
	MultiLocker("hw interface lock"),
	fFloatingOverlaysLock("floating overlays lock"),
	fFramePending(false),
	fCursor(NULL),
	fDragBitmap(NULL),
	fDragBitmapOffset(0, 0),
	fCursorAndDragBitmap(NULL),
	fCursorVisible(false),
	fCursorObscured(false),
	fHardwareCursorEnabled(false),
	fCursorLocation(0, 0),
	fVGADevice(-1),
	fRotation(0),
	fListeners(20),
	fListenerLock("hw interface listener lock"),
	fDisplaysListener(NULL),
	fScreenObserverLock("screen observer lock"),
	fScreenObserverCount(0),
	fCursorGeneration(0)
{
}


HWInterface::~HWInterface()
{
}


status_t
HWInterface::Initialize()
{
	return MultiLocker::InitCheck();
}


DrawingEngine*
HWInterface::CreateDrawingEngine()
{
	return new(std::nothrow) DrawingEngine(this);
}


EventStream*
HWInterface::CreateEventStream()
{
	return NULL;
}


status_t
HWInterface::GetAccelerantPath(BString &path)
{
	return B_ERROR;
}


status_t
HWInterface::GetDriverPath(BString &path)
{
	return B_ERROR;
}


status_t
HWInterface::GetPreferredMode(display_mode* mode)
{
	return B_NOT_SUPPORTED;
}


status_t
HWInterface::GetMonitorInfo(monitor_info* info)
{
	return B_NOT_SUPPORTED;
}


// #pragma mark -


void
HWInterface::SetCursor(ServerCursor* cursor)
{
	if (!LockParallelAccess())
		return;
	if (!fFloatingOverlaysLock.Lock()) {
		UnlockParallelAccess();
		return;
	}

	if (fCursor.Get() != cursor) {
		BRect oldFrame = _CursorFrame();

		fCursor.SetTo(cursor);

		Invalidate(oldFrame);

		_AdoptDragBitmap();
		Invalidate(_CursorFrame());
	}

	fFloatingOverlaysLock.Unlock();
	UnlockParallelAccess();
}


ServerCursorReference
HWInterface::Cursor() const
{
	if (!fFloatingOverlaysLock.Lock())
		return ServerCursorReference(NULL);

	fFloatingOverlaysLock.Unlock();
	return fCursor;
}


ServerCursorReference
HWInterface::CursorAndDragBitmap() const
{
	if (!fFloatingOverlaysLock.Lock())
		return ServerCursorReference(NULL);

	fFloatingOverlaysLock.Unlock();
	return fCursorAndDragBitmap;
}


void
HWInterface::SetCursorVisible(bool visible)
{
	if (!LockParallelAccess())
		return;
	if (!fFloatingOverlaysLock.Lock()) {
		UnlockParallelAccess();
		return;
	}

	if (fCursorVisible != visible) {
		// NOTE: _CursorFrame() will
		// return an invalid rect if
		// fCursorVisible == false!
		if (visible) {
			fCursorVisible = visible;
			fCursorObscured = false;
			IntRect r = _CursorFrame();

			_DrawCursor(r);
			Invalidate(r);
		} else {
			IntRect r = _CursorFrame();
			fCursorVisible = visible;

			_RestoreCursorArea();
			Invalidate(r);
		}
	}

	fFloatingOverlaysLock.Unlock();
	UnlockParallelAccess();
}


bool
HWInterface::IsCursorVisible()
{
	bool visible = true;
	if (fFloatingOverlaysLock.Lock()) {
		visible = fCursorVisible;
		fFloatingOverlaysLock.Unlock();
	}
	return visible;
}


void
HWInterface::ObscureCursor()
{
	if (!LockExclusiveAccess())
		return;
	if (!fFloatingOverlaysLock.Lock()) {
		UnlockExclusiveAccess();
		return;
	}

	if (!fCursorObscured) {
		SetCursorVisible(false);
		fCursorObscured = true;
	}

	fFloatingOverlaysLock.Unlock();
	UnlockExclusiveAccess();
}


void
HWInterface::MoveCursorTo(float x, float y)
{
	if (!LockParallelAccess())
		return;
	if (!fFloatingOverlaysLock.Lock()) {
		UnlockParallelAccess();
		return;
	}

	BPoint p(x, y);
	if (p != fCursorLocation) {
		// unhide cursor if it is obscured only
		if (fCursorObscured) {
			fFloatingOverlaysLock.Unlock();
			UnlockParallelAccess();

			SetCursorVisible(true);

			if (!LockParallelAccess())
				return;
			fFloatingOverlaysLock.Lock();
		}

		IntRect oldFrame = _CursorFrame();
		fCursorLocation = p;
		if (fCursorVisible && fFramePending) {
			// The drawing buffer is a frame ahead of the screen: what is
			// under the cursor would come from it.
			fPendingCursorDamage.Include((clipping_rect)oldFrame);
			fPendingCursorDamage.Include((clipping_rect)_CursorFrame());
		} else if (fCursorVisible) {
			// Invalidate and _DrawCursor would not draw
			// anything if the cursor is hidden
			// (invalid cursor frame), but explicitly
			// testing for it here saves us some cycles
			if (fCursorAreaBackup.IsSet()) {
				// means we have a software cursor which we need to draw
				_RestoreCursorArea();
				_DrawCursor(_CursorFrame());
			}
			IntRect newFrame = _CursorFrame();
			if (newFrame.Intersects(oldFrame))
				Invalidate(oldFrame | newFrame);
			else {
				Invalidate(oldFrame);
				Invalidate(newFrame);
			}
		}
	}

	fFloatingOverlaysLock.Unlock();
	UnlockParallelAccess();
}


BPoint
HWInterface::CursorPosition()
{
	BPoint location;
	if (fFloatingOverlaysLock.Lock()) {
		location = fCursorLocation;
		fFloatingOverlaysLock.Unlock();
	}
	return location;
}


void
HWInterface::SetDragBitmap(const ServerBitmap* bitmap,
	const BPoint& offsetFromCursor)
{
	if (fFloatingOverlaysLock.Lock()) {
		fDragBitmap.SetTo((ServerBitmap*)bitmap, false);
		fDragBitmapOffset = offsetFromCursor;
		_AdoptDragBitmap();
		fFloatingOverlaysLock.Unlock();
	}
}


status_t
HWInterface::SetRotation(int32 degrees)
{
	return degrees == 0 ? B_OK : B_NOT_SUPPORTED;
}


/*static*/ bool
HWInterface::IsValidRotation(int32 degrees)
{
	return degrees == 0 || degrees == 90 || degrees == 180 || degrees == 270;
}


/*static*/ void
HWInterface::RotateMode(display_mode& mode, int32 degrees)
{
	rotate_display_mode(mode, degrees);
}


// #pragma mark -


RenderingBuffer*
HWInterface::DrawingBuffer() const
{
	if (IsDoubleBuffered())
		return BackBuffer();
	return FrontBuffer();
}


/*! The object needs to be already locked!
*/
status_t
HWInterface::InvalidateRegion(const BRegion& region)
{
	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		status_t result = Invalidate(region.RectAt(i));
		if (result != B_OK)
			return result;
	}

	return B_OK;
}


/*! The object needs to be already locked!
*/
status_t
HWInterface::PresentRegion(const BRegion& region)
{
	BAutolock _(fFloatingOverlaysLock);
	BRegion update(region);
	_TakeCursorDamage(update);
	return InvalidateRegion(update);
}


void
HWInterface::SetFramePending()
{
	BAutolock _(fFloatingOverlaysLock);
	fFramePending = true;
}


/*!	Only while an application has the screen, which draws over the cursor
	anyway: it is drawn again as the screen is given back.
*/
void
HWInterface::CancelPendingFrame()
{
	BAutolock _(fFloatingOverlaysLock);
	fFramePending = false;
	fPendingCursorDamage.MakeEmpty();
}


void
HWInterface::_TakeCursorDamage(BRegion& update)
{
	// The cursor reaches past the edges of the screen. A rectangle wholly
	// outside of it would end InvalidateRegion() before the rest of the frame
	// has been copied.
	RenderingBuffer* buffer = DrawingBuffer();
	if (buffer != NULL) {
		BRegion screen((BRect)buffer->Bounds());
		fPendingCursorDamage.IntersectWith(&screen);
	}

	update.Include(&fPendingCursorDamage);
	fPendingCursorDamage.MakeEmpty();
	fFramePending = false;
}


/*! The object needs to be already locked!
*/
status_t
HWInterface::Invalidate(const BRect& frame)
{
	if (atomic_get(&fScreenObserverCount) > 0)
		_ScreenChanged(frame);

	if (IsDoubleBuffered())
		return CopyBackToFront(frame);

	return B_OK;
}


/*! The object must already be locked!
*/
status_t
HWInterface::CopyBackToFront(const BRect& frame)
{
	RenderingBuffer* frontBuffer = FrontBuffer();
	RenderingBuffer* backBuffer = BackBuffer();

	if (!backBuffer || !frontBuffer)
		return B_NO_INIT;

	// we need to mess with the area, but it is const
	IntRect area(frame);
	IntRect bufferClip(backBuffer->Bounds());

	if (area.IsValid() && area.Intersects(bufferClip)) {

		// make sure we don't copy out of bounds
		area = bufferClip & area;

		bool cursorLocked = fFloatingOverlaysLock.Lock();

		BRegion region((BRect)area);
		if (IsDoubleBuffered())
			region.Exclude((clipping_rect)_CursorFrame());

		_CopyBackToFront(region);

		_DrawCursor(area);

		if (cursorLocked)
			fFloatingOverlaysLock.Unlock();

		return B_OK;
	}
	return B_BAD_VALUE;
}


/*!	Puts \a area of \a bits, which are B_RGBA32 and as large as the drawing
	buffer, on the screen, turned with it. The object must be locked.
*/
void
HWInterface::CopyToScreen(const uint8* bits, uint32 bytesPerRow,
	const IntRect& area)
{
	RenderingBuffer* drawingBuffer = DrawingBuffer();
	if (drawingBuffer == NULL || FrontBuffer() == NULL)
		return;

	IntRect clipped = area & drawingBuffer->Bounds();
	if (!clipped.IsValid())
		return;

	_CopyToFront((uint8*)bits + clipped.top * bytesPerRow + clipped.left * 4,
		bytesPerRow, clipped.left, clipped.top, clipped.right, clipped.bottom);
}


void
HWInterface::_CopyBackToFront(/*const*/ BRegion& region)
{
	RenderingBuffer* backBuffer = BackBuffer();

	uint32 srcBPR = backBuffer->BytesPerRow();
	uint8* src = (uint8*)backBuffer->Bits();

	int32 count = region.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect r = region.RectAtInt(i);
		// offset to left top pixel in source buffer (always B_RGBA32)
		uint8* srcOffset = src + r.top * srcBPR + r.left * 4;
		_CopyToFront(srcOffset, srcBPR, r.left, r.top, r.right, r.bottom);
	}
}


// #pragma mark -


overlay_token
HWInterface::AcquireOverlayChannel()
{
	return NULL;
}


void
HWInterface::ReleaseOverlayChannel(overlay_token token)
{
}


status_t
HWInterface::GetOverlayRestrictions(const Overlay* overlay,
	overlay_restrictions* restrictions)
{
	return B_NOT_SUPPORTED;
}


bool
HWInterface::CheckOverlayRestrictions(int32 width, int32 height,
	color_space colorSpace)
{
	return false;
}


const overlay_buffer*
HWInterface::AllocateOverlayBuffer(int32 width, int32 height, color_space space)
{
	return NULL;
}


void
HWInterface::FreeOverlayBuffer(const overlay_buffer* buffer)
{
}


void
HWInterface::ConfigureOverlay(Overlay* overlay)
{
}


void
HWInterface::HideOverlay(Overlay* overlay)
{
}


// #pragma mark -


bool
HWInterface::HideFloatingOverlays(const BRect& area)
{
	if (IsDoubleBuffered())
		return false;
	if (!fFloatingOverlaysLock.Lock())
		return false;
	if (fCursorAreaBackup.IsSet() && !fCursorAreaBackup->cursor_hidden) {
		BRect backupArea(fCursorAreaBackup->left, fCursorAreaBackup->top,
			fCursorAreaBackup->right, fCursorAreaBackup->bottom);
		if (area.Intersects(backupArea)) {
			_RestoreCursorArea();
			// do not unlock the cursor lock
			return true;
		}
	}
	fFloatingOverlaysLock.Unlock();
	return false;
}


bool
HWInterface::HideFloatingOverlays()
{
	if (IsDoubleBuffered())
		return false;
	if (!fFloatingOverlaysLock.Lock())
		return false;

	_RestoreCursorArea();
	return true;
}


void
HWInterface::ShowFloatingOverlays()
{
	if (fCursorAreaBackup.IsSet() && fCursorAreaBackup->cursor_hidden)
		_DrawCursor(_CursorFrame());

	fFloatingOverlaysLock.Unlock();
}


// #pragma mark -


bool
HWInterface::AddListener(HWInterfaceListener* listener)
{
	BAutolock _(fListenerLock);
	if (listener && !fListeners.HasItem(listener))
		return fListeners.AddItem(listener);
	return false;
}


void
HWInterface::RemoveListener(HWInterfaceListener* listener)
{
	BAutolock _(fListenerLock);
	fListeners.RemoveItem(listener);
}


/*!	Sets the one listener that hears about displays that are connected or
	disconnected. It has to live as long as this interface.
*/
void
HWInterface::SetDisplaysListener(HWInterfaceListener* listener)
{
	BAutolock _(fListenerLock);
	fDisplaysListener = listener;
}


// #pragma mark -


/*!	Default implementation, can be used as fallback or for software cursor.
	\param area is where we potentially draw the cursor, the cursor
		might be somewhere else, in which case this function does nothing
*/
void
HWInterface::_DrawCursor(IntRect area) const
{
	RenderingBuffer* backBuffer = DrawingBuffer();
	if (!backBuffer || !area.IsValid())
		return;

	IntRect cf = _CursorFrame();

	// make sure we don't copy out of bounds
	area = backBuffer->Bounds() & area;

	if (cf.IsValid() && area.Intersects(cf)) {

		// clip to common area
		area = area & cf;

		int32 width = area.right - area.left + 1;
		int32 height = area.bottom - area.top + 1;

		// make a bitmap from the backbuffer
		// that has the cursor blended on top of it

		// blending buffer
		uint8* buffer = new(std::nothrow) uint8[width * height * 4];
			// TODO: cache this buffer
		if (buffer == NULL)
			return;

		// offset into back buffer
		uint8* src = (uint8*)backBuffer->Bits();
		uint32 srcBPR = backBuffer->BytesPerRow();
		src += area.top * srcBPR + area.left * 4;

		// offset into cursor bitmap
		uint8* crs = (uint8*)fCursorAndDragBitmap->Bits();
		uint32 crsBPR = fCursorAndDragBitmap->BytesPerRow();
		// since area is clipped to cf,
		// the diff between area.top and cf.top is always positive,
		// same for diff between area.left and cf.left
		crs += (area.top - (int32)floorf(cf.top)) * crsBPR
				+ (area.left - (int32)floorf(cf.left)) * 4;

		uint8* dst = buffer;

		if (fCursorAreaBackup.IsSet() && fCursorAreaBackup->buffer
			&& fFloatingOverlaysLock.Lock()) {
			fCursorAreaBackup->cursor_hidden = false;
			// remember which area the backup contains
			fCursorAreaBackup->left = area.left;
			fCursorAreaBackup->top = area.top;
			fCursorAreaBackup->right = area.right;
			fCursorAreaBackup->bottom = area.bottom;
			uint8* bup = fCursorAreaBackup->buffer;
			uint32 bupBPR = fCursorAreaBackup->bpr;

			// blending and backup of drawing buffer
			for (int32 y = area.top; y <= area.bottom; y++) {
				uint8* s = src;
				uint8* c = crs;
				uint8* d = dst;
				uint8* b = bup;

				for (int32 x = area.left; x <= area.right; x++) {
					*(uint32*)b = *(uint32*)s;
					// assumes backbuffer alpha = 255
					// assuming pre-multiplied cursor bitmap
					int a = 255 - c[3];
					d[0] = ((int)(b[0] * a + 255) >> 8) + c[0];
					d[1] = ((int)(b[1] * a + 255) >> 8) + c[1];
					d[2] = ((int)(b[2] * a + 255) >> 8) + c[2];

					s += 4;
					c += 4;
					d += 4;
					b += 4;
				}
				crs += crsBPR;
				src += srcBPR;
				dst += width * 4;
				bup += bupBPR;
			}
			fFloatingOverlaysLock.Unlock();
		} else {
			// blending
			for (int32 y = area.top; y <= area.bottom; y++) {
				uint8* s = src;
				uint8* c = crs;
				uint8* d = dst;
				for (int32 x = area.left; x <= area.right; x++) {
					// assumes backbuffer alpha = 255
					// assuming pre-multiplied cursor bitmap
					uint8 a = 255 - c[3];
					d[0] = ((s[0] * a + 255) >> 8) + c[0];
					d[1] = ((s[1] * a + 255) >> 8) + c[1];
					d[2] = ((s[2] * a + 255) >> 8) + c[2];

					s += 4;
					c += 4;
					d += 4;
				}
				crs += crsBPR;
				src += srcBPR;
				dst += width * 4;
			}
		}
		// copy result to front buffer
		_CopyToFront(buffer, width * 4, area.left, area.top, area.right,
			area.bottom);

		delete[] buffer;
	}
}


/*!	- source is assumed to be already at the right offset
	- source is assumed to be in B_RGBA32 format
	- location in front buffer is calculated
	- conversion from B_RGBA32 to format of front buffer is taken care of
*/
void
HWInterface::_CopyToFront(uint8* src, uint32 srcBPR, int32 x, int32 y,
	int32 right, int32 bottom) const
{
	if (fRotation != 0) {
		// the rotation moves the rectangle on the way to the front buffer
		_CopyToFrontRotated(src, srcBPR, x, y, right, bottom);
		RenderingBuffer* front = FrontBuffer();
		_FrontBufferChanged(0, 0, front->Width() - 1, front->Height() - 1);
		return;
	}

	int32 origLeft = x;
	int32 origTop = y;

	RenderingBuffer* frontBuffer = FrontBuffer();

	uint8* dst = (uint8*)frontBuffer->Bits();
	uint32 dstBPR = frontBuffer->BytesPerRow();

	// transfer, handle colorspace conversion
	switch (frontBuffer->ColorSpace()) {
		case B_RGB32:
		case B_RGBA32:
		{
			int32 bytes = (right - x + 1) * 4;

			if (bytes > 0) {
				// offset to left top pixel in dest buffer
				dst += y * dstBPR + x * 4;
#if defined(__aarch64__)
				// one core, see copy_row_to_front()
				for (; y <= bottom; y++) {
					copy_row_to_front(dst, src, bytes);
					dst += dstBPR;
					src += srcBPR;
				}
#else
				// large areas on several cores: frame buffers written
				// without the CPU cache are slow to write from one
				RowCopy copy = { dst, src, dstBPR, srcBPR, bytes };
				int32 rows = bottom - y + 1;
				if (parallel_rows(rows, (size_t)bytes * rows, copy_rows,
						&copy)) {
					break;
				}
				// copy
				for (; y <= bottom; y++) {
					// bytes is guaranteed to be multiple of 4
					memcpy(dst, src, bytes);
					dst += dstBPR;
					src += srcBPR;
				}
#endif
			}
			break;
		}

		case B_RGB30:
		{
			dst += y * dstBPR + x * 4;
			for (; y <= bottom; y++) {
				uint32* srcHandle = (uint32*)dst;
				uint32* dstHandle = (uint32*)src;
				for (int32 left = x; left <= right; left++, srcHandle++, dstHandle++) {
					uint32 r = (*dstHandle) & 0xff;
					uint32 g = (*dstHandle >> 8) & 0xff;
					uint32 b = (*dstHandle >> 16) & 0xff;
					*srcHandle = ((r * 1023) / 255)
						| (((g * 1023) / 255) << 10)
						| (((b * 1023) / 255) << 20);
				}

				src += srcBPR;
				dst += dstBPR;
			}
			break;
		}

		case B_RGB24:
		{
			// offset to left top pixel in dest buffer
			dst += y * dstBPR + x * 3;
			int32 left = x;
			// copy
			for (; y <= bottom; y++) {
				uint8* srcHandle = src;
				uint8* dstHandle = dst;
				for (x = left; x <= right; x++) {
					dstHandle[0] = srcHandle[0];
					dstHandle[1] = srcHandle[1];
					dstHandle[2] = srcHandle[2];
					dstHandle += 3;
					srcHandle += 4;
				}
				dst += dstBPR;
				src += srcBPR;
			}
			break;
		}

		case B_RGB16:
		{
			// offset to left top pixel in dest buffer
			dst += y * dstBPR + x * 2;
			int32 left = x;
			// copy
			// TODO: assumes BGR order, does this work on big endian as well?
			for (; y <= bottom; y++) {
				uint8* srcHandle = src;
				uint16* dstHandle = (uint16*)dst;
				for (x = left; x <= right; x++) {
					*dstHandle = (uint16)(((srcHandle[2] & 0xf8) << 8)
						| ((srcHandle[1] & 0xfc) << 3) | (srcHandle[0] >> 3));
					dstHandle ++;
					srcHandle += 4;
				}
				dst += dstBPR;
				src += srcBPR;
			}
			break;
		}

		case B_RGB15:
		case B_RGBA15:
		{
			// offset to left top pixel in dest buffer
			dst += y * dstBPR + x * 2;
			int32 left = x;
			// copy
			// TODO: assumes BGR order, does this work on big endian as well?
			for (; y <= bottom; y++) {
				uint8* srcHandle = src;
				uint16* dstHandle = (uint16*)dst;
				for (x = left; x <= right; x++) {
					*dstHandle = (uint16)(((srcHandle[2] & 0xf8) << 7)
						| ((srcHandle[1] & 0xf8) << 2) | (srcHandle[0] >> 3));
					dstHandle ++;
					srcHandle += 4;
				}
				dst += dstBPR;
				src += srcBPR;
			}
			break;
		}

		case B_CMAP8:
		{
			const color_map *colorMap = SystemColorMap();
			// offset to left top pixel in dest buffer
			dst += y * dstBPR + x;
			int32 left = x;
			uint16 index;
			// copy
			// TODO: assumes BGR order again
			for (; y <= bottom; y++) {
				uint8* srcHandle = src;
				uint8* dstHandle = dst;
				for (x = left; x <= right; x++) {
					index = ((srcHandle[2] & 0xf8) << 7)
						| ((srcHandle[1] & 0xf8) << 2) | (srcHandle[0] >> 3);
					*dstHandle = colorMap->index_map[index];
					dstHandle ++;
					srcHandle += 4;
				}
				dst += dstBPR;
				src += srcBPR;
			}

			break;
		}

		case B_GRAY8:
			if (frontBuffer->Width() > dstBPR) {
				// VGA 16 color grayscale planar mode
				if (fVGADevice >= 0) {
					vga_planar_blit_args args;
					args.source = src;
					args.source_bytes_per_row = srcBPR;
					args.left = x;
					args.top = y;
					args.right = right;
					args.bottom = bottom;
					if (ioctl(fVGADevice, VGA_PLANAR_BLIT, &args, sizeof(args))
							== 0)
						break;
				}

				// Since we cannot set the plane, we do monochrome output
				dst += y * dstBPR + x / 8;
				int32 left = x;

				// TODO: this is awfully slow...
				// TODO: assumes BGR order
				for (; y <= bottom; y++) {
					uint8* srcHandle = src;
					uint8* dstHandle = dst;
					uint8 current8 = dstHandle[0];
						// we store 8 pixels before writing them back

					for (x = left; x <= right; x++) {
						uint8 pixel = (308 * srcHandle[2] + 600 * srcHandle[1]
							+ 116 * srcHandle[0]) / 1024;
						srcHandle += 4;

						if (pixel > 128)
							current8 |= 0x80 >> (x & 7);
						else
							current8 &= ~(0x80 >> (x & 7));

						if ((x & 7) == 7) {
							// last pixel in 8 pixel group
							dstHandle[0] = current8;
							dstHandle++;
							current8 = dstHandle[0];
						}
					}

					if (x & 7) {
						// last pixel has not been written yet
						dstHandle[0] = current8;
					}
					dst += dstBPR;
					src += srcBPR;
				}
			} else {
				// offset to left top pixel in dest buffer
				dst += y * dstBPR + x;
				int32 left = x;
				// copy
				// TODO: assumes BGR order, does this work on big endian as well?
				for (; y <= bottom; y++) {
					uint8* srcHandle = src;
					uint8* dstHandle = dst;
					for (x = left; x <= right; x++) {
						*dstHandle = (308 * srcHandle[2] + 600 * srcHandle[1]
							+ 116 * srcHandle[0]) / 1024;
						dstHandle ++;
						srcHandle += 4;
					}
					dst += dstBPR;
					src += srcBPR;
				}
			}
			break;

		default:
			fprintf(stderr, "HWInterface::CopyBackToFront() - unsupported "
				"front buffer format! (0x%x)\n", frontBuffer->ColorSpace());
			return;
	}

	// report after writing so a reader sees finished pixels
	_FrontBufferChanged(origLeft, origTop, right, bottom);
}


/*!	Like _CopyToFront(), for a rotated screen: \a x, \a y, \a right and
	\a bottom are on the drawing buffer, which the rotation turns on the way to
	the front buffer. A rotation is only set on a 32 bit front buffer.

	Each row of the front buffer is written from left to right, as video memory
	is fast at, while the source is read across its rows. It is read in tiles,
	so that its cache lines are used for more than one pixel.
*/
void
HWInterface::_CopyToFrontRotated(const uint8* src, uint32 srcBPR, int32 x,
	int32 y, int32 right, int32 bottom) const
{
	RenderingBuffer* frontBuffer = FrontBuffer();
	uint8* dst = (uint8*)frontBuffer->Bits();
	uint32 dstBPR = frontBuffer->BytesPerRow();
	int32 width = frontBuffer->Width();
	int32 height = frontBuffer->Height();

	if (fRotation != 90 && fRotation != 180 && fRotation != 270)
		return;

	// where the rectangle ends up on the front buffer
	int32 left = x;
	int32 top = y;
	int32 dstRight = right;
	int32 dstBottom = bottom;
	rotate_rect(fRotation, width, height, left, top, dstRight, dstBottom);

	// Each tile is turned into ordinary memory first and then written to the
	// front buffer a row at a time: write-combined video memory is slow at
	// the short, scattered writes turning it in place would make.
	const int32 kTileRows = 16;
	const int32 kTileColumns = 256;
	uint32 tile[kTileRows * kTileColumns];

	for (int32 tileTop = top; tileTop <= dstBottom; tileTop += kTileRows) {
		int32 tileBottom = min_c(tileTop + kTileRows - 1, dstBottom);
		for (int32 tileLeft = left; tileLeft <= dstRight;
				tileLeft += kTileColumns) {
			int32 count = min_c(tileLeft + kTileColumns - 1, dstRight)
				- tileLeft + 1;

			for (int32 row = tileTop; row <= tileBottom; row++) {
				// the source of the row's first pixel, and the way to the
				// next one
				int32 sourceX = tileLeft;
				int32 sourceY = row;
				unrotate_point(fRotation, width, height, sourceX, sourceY);
				ssize_t step;
				switch (fRotation) {
					case 90:
						step = -(ssize_t)srcBPR;
						break;
					case 180:
						step = -4;
						break;
					default:
						step = srcBPR;
						break;
				}

				const uint8* source = src + (sourceY - y) * (ssize_t)srcBPR
					+ (sourceX - x) * 4;
				uint32* target = tile + (row - tileTop) * kTileColumns;
				for (int32 i = 0; i < count; i++) {
					*target++ = *(const uint32*)source;
					source += step;
				}
			}

			for (int32 row = tileTop; row <= tileBottom; row++) {
				memcpy((uint32*)(dst + row * dstBPR) + tileLeft,
					tile + (row - tileTop) * kTileColumns, count * 4);
			}
		}
	}
}


/*!	The object must be locked
*/
IntRect
HWInterface::_CursorFrame() const
{
	IntRect frame(0, 0, -1, -1);
	if (fCursorAndDragBitmap && fCursorVisible && !fHardwareCursorEnabled) {
		frame = fCursorAndDragBitmap->Bounds();
		frame.OffsetTo(fCursorLocation - fCursorAndDragBitmap->GetHotSpot());
	}
	return frame;
}


void
HWInterface::_RestoreCursorArea() const
{
	if (fCursorAreaBackup.IsSet() && !fCursorAreaBackup->cursor_hidden) {
		_CopyToFront(fCursorAreaBackup->buffer, fCursorAreaBackup->bpr,
			fCursorAreaBackup->left, fCursorAreaBackup->top,
			fCursorAreaBackup->right, fCursorAreaBackup->bottom);

		fCursorAreaBackup->cursor_hidden = true;
	}
}


void
HWInterface::_AdoptDragBitmap()
{
	atomic_add(&fCursorGeneration, 1);

	// TODO: support other colorspaces/convert bitmap
	if (fDragBitmap && !(fDragBitmap->ColorSpace() == B_RGB32
		|| fDragBitmap->ColorSpace() == B_RGBA32)) {
		fprintf(stderr, "HWInterface::_AdoptDragBitmap() - bitmap has yet "
			"unsupported colorspace\n");
		return;
	}

	_RestoreCursorArea();
	BRect oldCursorFrame = _CursorFrame();

	if (fDragBitmap != NULL && fDragBitmap->Bounds().Width() > 0 && fDragBitmap->Bounds().Height() > 0) {
		BRect bitmapFrame = fDragBitmap->Bounds();
		if (fCursor) {
			// put bitmap frame and cursor frame into the same
			// coordinate space (the cursor location is the origin)
			bitmapFrame.OffsetTo(BPoint(-fDragBitmapOffset.x, -fDragBitmapOffset.y));

			BRect cursorFrame(fCursor->Bounds());
			BPoint hotspot(fCursor->GetHotSpot());
				// the hotspot is at the origin
			cursorFrame.OffsetTo(-hotspot.x, -hotspot.y);

			BRect combindedBounds = bitmapFrame | cursorFrame;

			BPoint shift;
			shift.x = -combindedBounds.left;
			shift.y = -combindedBounds.top;

			combindedBounds.OffsetBy(shift);
			cursorFrame.OffsetBy(shift);
			bitmapFrame.OffsetBy(shift);

			fCursorAndDragBitmap.SetTo(new(std::nothrow) ServerCursor(combindedBounds,
				fDragBitmap->ColorSpace(), 0, shift), true);

			uint8* dst = fCursorAndDragBitmap ? (uint8*)fCursorAndDragBitmap->Bits() : NULL;
			if (dst == NULL) {
				// Oops, we could not allocate memory for the drag bitmap.
				// Let's show the cursor only.
				fCursorAndDragBitmap = fCursor;
			} else {
				// clear the combined buffer
				uint32 dstBPR = fCursorAndDragBitmap->BytesPerRow();

				memset(dst, 0, fCursorAndDragBitmap->BitsLength());

				// put drag bitmap into combined buffer
				uint8* src = (uint8*)fDragBitmap->Bits();
				uint32 srcBPR = fDragBitmap->BytesPerRow();

				dst += (int32)bitmapFrame.top * dstBPR
					+ (int32)bitmapFrame.left * 4;

				uint32 width = bitmapFrame.IntegerWidth() + 1;
				uint32 height = bitmapFrame.IntegerHeight() + 1;

				for (uint32 y = 0; y < height; y++) {
					memcpy(dst, src, srcBPR);
					dst += dstBPR;
					src += srcBPR;
				}

				// compose cursor into combined buffer
				dst = (uint8*)fCursorAndDragBitmap->Bits();
				dst += (int32)cursorFrame.top * dstBPR
					+ (int32)cursorFrame.left * 4;

				src = (uint8*)fCursor->Bits();
				srcBPR = fCursor->BytesPerRow();

				width = cursorFrame.IntegerWidth() + 1;
				height = cursorFrame.IntegerHeight() + 1;

				for (uint32 y = 0; y < height; y++) {
					uint8* d = dst;
					uint8* s = src;
					for (uint32 x = 0; x < width; x++) {
						// takes two semi-transparent pixels
						// with unassociated alpha (not pre-multiplied)
						// and stays within non-premultiplied color space
						if (s[3] > 0) {
							if (s[3] == 255) {
								d[0] = s[0];
								d[1] = s[1];
								d[2] = s[2];
								d[3] = 255;
							} else {
								uint8 alphaRest = 255 - s[3];
								uint32 alphaTemp
									= (65025 - alphaRest * (255 - d[3]));
								uint32 alphaDest = d[3] * alphaRest;
								uint32 alphaSrc = 255 * s[3];
								d[0] = (d[0] * alphaDest + s[0] * alphaSrc)
									/ alphaTemp;
								d[1] = (d[1] * alphaDest + s[1] * alphaSrc)
									/ alphaTemp;
								d[2] = (d[2] * alphaDest + s[2] * alphaSrc)
									/ alphaTemp;
								d[3] = alphaTemp / 255;
							}
						}
						// TODO: make sure the alpha is always upside down,
						// then it doesn't need to be done when drawing the cursor
						// (see _DrawCursor())
						//					d[3] = 255 - d[3];
						d += 4;
						s += 4;
					}
					dst += dstBPR;
					src += srcBPR;
				}

				// handle pre-multiplication with alpha
				// for faster compositing during cursor drawing
				width = combindedBounds.IntegerWidth() + 1;
				height = combindedBounds.IntegerHeight() + 1;

				dst = (uint8*)fCursorAndDragBitmap->Bits();

				for (uint32 y = 0; y < height; y++) {
					uint8* d = dst;
					for (uint32 x = 0; x < width; x++) {
						d[0] = (d[0] * d[3]) >> 8;
						d[1] = (d[1] * d[3]) >> 8;
						d[2] = (d[2] * d[3]) >> 8;
						d += 4;
					}
					dst += dstBPR;
				}
			}
		} else {
			fCursorAndDragBitmap.SetTo(new ServerCursor(fDragBitmap->Bits(),
				bitmapFrame.IntegerWidth() + 1, bitmapFrame.IntegerHeight() + 1,
				fDragBitmap->ColorSpace()), true);
			fCursorAndDragBitmap->SetHotSpot(BPoint(-fDragBitmapOffset.x, -fDragBitmapOffset.y));
		}
	} else {
		fCursorAndDragBitmap = fCursor;
	}

	Invalidate(oldCursorFrame);

	fCursorAreaBackup.Unset();

	if (!fCursorAndDragBitmap)
		return;

	if (fCursorAndDragBitmap && !IsDoubleBuffered()) {
		BRect cursorBounds = fCursorAndDragBitmap->Bounds();
		fCursorAreaBackup.SetTo(new buffer_clip(cursorBounds.IntegerWidth() + 1,
			cursorBounds.IntegerHeight() + 1));
		if (fCursorAreaBackup->buffer == NULL)
			fCursorAreaBackup.Unset();
	}
 	_DrawCursor(_CursorFrame());
}


void
HWInterface::_NotifyFrameBufferChanged()
{
	_WholeScreenChanged();

	BList listeners;
	{
		BAutolock _(fListenerLock);
		listeners = fListeners;
	}
	int32 count = listeners.CountItems();
	for (int32 i = 0; i < count; i++) {
		HWInterfaceListener* listener
			= (HWInterfaceListener*)listeners.ItemAtFast(i);
		listener->FrameBufferChanged();
	}
}


void
HWInterface::_NotifyScreenChanged()
{
	BList listeners;
	{
		BAutolock _(fListenerLock);
		listeners = fListeners;
	}
	int32 count = listeners.CountItems();
	for (int32 i = 0; i < count; i++) {
		HWInterfaceListener* listener
			= (HWInterfaceListener*)listeners.ItemAtFast(i);
		listener->ScreenChanged(this);
	}
}


void
HWInterface::_NotifyDisplaysChanged()
{
	// Not the listener list: this runs on the display thread without the
	// interface lock, and window threads delete the drawing engines in that
	// list at any time.
	HWInterfaceListener* listener;
	{
		BAutolock _(fListenerLock);
		listener = fDisplaysListener;
	}
	if (listener != NULL)
		listener->DisplaysChanged(this);
}


/*static*/ bool
HWInterface::_IsValidMode(const display_mode& mode)
{
	// TODO: more of those!
	if (mode.virtual_width < 320
		|| mode.virtual_height < 200)
		return false;

	return true;
}


// #pragma mark - screen observers (RenkuOS)


bool
HWInterface::AddScreenObserver(ScreenObserver* observer)
{
	BAutolock _(fScreenObserverLock);
	observer->IncludeAll();
	if (!fScreenObservers.AddItem(observer))
		return false;
	atomic_add(&fScreenObserverCount, 1);
	return true;
}


void
HWInterface::RemoveScreenObserver(ScreenObserver* observer)
{
	BAutolock _(fScreenObserverLock);
	if (fScreenObservers.RemoveItem(observer))
		atomic_add(&fScreenObserverCount, -1);
}


void
HWInterface::TakeScreenChanges(ScreenObserver* observer, BRegion& region,
	bool& all)
{
	BAutolock _(fScreenObserverLock);
	all = observer->fAll;
	if (all)
		region.MakeEmpty();
	else
		region = observer->fDirty;
	observer->fAll = false;
	observer->fDirty.MakeEmpty();
}


void
HWInterface::IncludeAllScreenChanges(ScreenObserver* observer)
{
	BAutolock _(fScreenObserverLock);
	observer->IncludeAll();
}


/*!	Called from Invalidate(), which runs with the interface locked, often
	only for parallel access by several threads at once.
*/
void
HWInterface::_ScreenChanged(const BRect& frame)
{
	BAutolock _(fScreenObserverLock);
	int32 count = fScreenObservers.CountItems();
	for (int32 i = 0; i < count; i++)
		((ScreenObserver*)fScreenObservers.ItemAtFast(i))->Include(frame);
}


void
HWInterface::_WholeScreenChanged()
{
	BAutolock _(fScreenObserverLock);
	int32 count = fScreenObservers.CountItems();
	for (int32 i = 0; i < count; i++)
		((ScreenObserver*)fScreenObservers.ItemAtFast(i))->IncludeAll();
}
