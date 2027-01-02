/*
 * Copyright 2001-2006, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Frans van Nispen (xlr8@tref.nl)
 *		Gabe Yoder (gyoder@stny.rr.com)
 *		Axel Dörfler, axeld@pinc-software.de
 */

/**	BCursor describes a view-wide or application-wide cursor. */


#include <AppDefs.h>
#include <Bitmap.h>
#include <Cursor.h>

#include <new>
#include <stdlib.h>
#include <string.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


static const size_t kCursorDataSize = 68;


namespace BPrivate {


/*!	A cursor in app_server that is not a system cursor. All copies of a BCursor
	share it. It keeps what is needed to create the cursor again when app_server
	was restarted.

	The AppServerLink must be locked to use the token or the list, and to
	release a reference.
*/
struct SharedCursor {
	SharedCursor(const void* data, size_t dataSize)
		:
		next(NULL),
		references(1),
		token(-1),
		isBitmap(false),
		size(dataSize),
		bits(malloc(dataSize))
	{
		if (bits != NULL)
			memcpy(bits, data, dataSize);
	}

	~SharedCursor()
	{
		free(bits);
	}

	status_t CreateInServer();

	SharedCursor*	next;
	int32			references;
	int32			token;

	bool			isBitmap;
		// The following four are only used for bitmaps
	BRect			bounds;
	BPoint			hotspot;
	color_space		colorSpace;
	int32			bytesPerRow;

	int32			size;
	void*			bits;
};


/*!	\return What app_server answered, or \c B_BAD_PORT_ID, which it never does,
	if it is gone. The token is -1 on errors, and app_server ignores that.
*/
status_t
SharedCursor::CreateInServer()
{
	AppServerLink link;
	if (isBitmap) {
		link.StartMessage(AS_CREATE_CURSOR_BITMAP);
		link.Attach<BRect>(bounds);
		link.Attach<BPoint>(hotspot);
		link.Attach<color_space>(colorSpace);
		link.Attach<int32>(bytesPerRow);
		link.Attach<int32>(size);
	} else
		link.StartMessage(AS_CREATE_CURSOR);
	link.Attach(bits, size);

	token = -1;
	status_t status;
	if (link.FlushWithReply(status) == B_OK && status == B_OK)
		status = link.Read<int32>(&token);
	return status;
}


}	// namespace BPrivate


using BPrivate::SharedCursor;


static SharedCursor* sSharedCursors;


const BCursor *B_CURSOR_SYSTEM_DEFAULT;
const BCursor *B_CURSOR_I_BEAM;
	// these are initialized in BApplication::InitData()

BCursor::BCursor(const void *cursorData)
	:
	fServerToken(-1),
	fShared(NULL)
{
	const uint8 *data = (const uint8 *)cursorData;

	if (data == B_HAND_CURSOR || data == B_I_BEAM_CURSOR) {
		// just use the default cursors from the app_server
		fServerToken = data == B_HAND_CURSOR ?
			B_CURSOR_ID_SYSTEM_DEFAULT : B_CURSOR_ID_I_BEAM;
		return;
	}

	if (data == NULL
		|| data[0] != 16	// size
		|| data[1] != 1		// depth
		|| data[2] >= 16 || data[3] >= 16)	// hot-spot
		return;

	// app_server has only one cursor per application for the same data, and
	// deletes it no matter how often it was created. So we must share it, too.
	BPrivate::AppServerLink lockLink;
	for (SharedCursor* shared = sSharedCursors; shared != NULL;
			shared = shared->next) {
		if (!shared->isBitmap
			&& memcmp(shared->bits, cursorData, kCursorDataSize) == 0) {
			atomic_add(&shared->references, 1);
			fShared = shared;
			fServerToken = 0;
			return;
		}
	}

	_CreateShared(new(std::nothrow) SharedCursor(cursorData, kCursorDataSize));
}


BCursor::BCursor(BCursorID id)
	:
	fServerToken(id),
	fShared(NULL)
{
}


BCursor::BCursor(const BCursor& other)
	:
	fServerToken(-1),
	fShared(NULL)
{
	*this = other;
}


BCursor::BCursor(BMessage *data)
{
	// undefined on BeOS
	fServerToken = -1;
	fShared = NULL;
}


BCursor::BCursor(const BBitmap* bitmap, const BPoint& hotspot)
	:
	fServerToken(-1),
	fShared(NULL)
{
	if (bitmap == NULL)
		return;

	void* bits = bitmap->Bits();
	int32 size = bitmap->BitsLength();
	if (bits == NULL || size <= 0)
		return;

	SharedCursor* shared = new(std::nothrow) SharedCursor(bits, size);
	if (shared != NULL) {
		shared->isBitmap = true;
		shared->bounds = bitmap->Bounds();
		shared->hotspot = hotspot;
		shared->colorSpace = bitmap->ColorSpace();
		shared->bytesPerRow = bitmap->BytesPerRow();
	}
	_CreateShared(shared);
}


BCursor::~BCursor()
{
	_FreeCursorData();
}


status_t
BCursor::InitCheck() const
{
	return fServerToken >= 0 ? B_OK : fServerToken;
}


status_t
BCursor::Archive(BMessage *into, bool deep) const
{
	// not implemented on BeOS
	return B_OK;
}


BArchivable	*
BCursor::Instantiate(BMessage *data)
{
	// not implemented on BeOS
	return NULL;
}


BCursor&
BCursor::operator=(const BCursor& other)
{
	if (&other != this && other != *this) {
		// other has a reference, so this needs no lock
		if (other.fShared != NULL)
			atomic_add(&other.fShared->references, 1);

		_FreeCursorData();

		fServerToken = other.fServerToken;
		fShared = other.fShared;
	}
	return *this;
}


bool
BCursor::operator==(const BCursor& other) const
{
	return fServerToken == other.fServerToken && fShared == other.fShared;
}


bool
BCursor::operator!=(const BCursor& other) const
{
	return !(*this == other);
}


status_t
BCursor::Perform(perform_code d, void *arg)
{
	return B_OK;
}


void BCursor::_ReservedCursor1() {}
void BCursor::_ReservedCursor2() {}
void BCursor::_ReservedCursor3() {}
void BCursor::_ReservedCursor4() {}


void
BCursor::_FreeCursorData()
{
	if (fShared == NULL)
		return;

	BPrivate::AppServerLink link;
	if (atomic_add(&fShared->references, -1) == 1) {
		SharedCursor** shared = &sSharedCursors;
		while (*shared != fShared)
			shared = &(*shared)->next;
		*shared = fShared->next;

		// Notify server to deallocate server-side objects for this cursor
		link.StartMessage(AS_DELETE_CURSOR);
		link.Attach<int32>(fShared->token);
		link.Flush();

		delete fShared;
	}
	fShared = NULL;
}


/*!	Creates the cursor in app_server and takes over the only reference to
	\a shared, which may be \c NULL if there was no memory for it.
*/
void
BCursor::_CreateShared(SharedCursor* shared)
{
	// The cursor must be in the list before app_server can be reconnected.
	BPrivate::AppServerLink lockLink;

	status_t status = B_NO_MEMORY;
	if (shared != NULL && shared->bits != NULL)
		status = shared->CreateInServer();
	// Without app_server, the cursor is created as soon as it is back. Until then
	// it is valid, as programs check that only once.
	if (status != B_OK && status != B_BAD_PORT_ID) {
		delete shared;
		fServerToken = status;
		return;
	}

	shared->next = sSharedCursors;
	sSharedCursors = shared;
	fShared = shared;
	fServerToken = 0;
}


/*!	Returns the token to send to app_server. The AppServerLink must be locked
	until it is sent, as a restart of app_server changes the token.
*/
int32
BCursor::_ServerToken() const
{
	return fShared != NULL ? fShared->token : fServerToken;
}


/*!	Creates all cursors again in a new app_server, which doesn't know the old
	tokens, or uses them for other cursors.
*/
void
BCursor::_ReconnectToAppServer()
{
	BPrivate::AppServerLink lockLink;
	for (SharedCursor* shared = sSharedCursors; shared != NULL;
			shared = shared->next) {
		shared->CreateInServer();
	}
}
