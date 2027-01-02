/*
 * Copyright 2006, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */
#ifndef _BITMAP_PRIVATE_H
#define _BITMAP_PRIVATE_H


#include <Bitmap.h>
#include <OS.h>


// This structure is placed in the client/server shared memory area.

struct overlay_client_data {
	sem_id	lock;
	uint8*	buffer;
		// the app_server address of the buffer

	area_id	area;
	size_t	offset;
		// the cloneable area of the buffer, and the buffer's offset in it;
		// the area is -1 when the accelerant does not give one

	area_id	client_area;
	area_id	client_source;
	uint8*	client_base;
		// only the client uses these: its clone of the area
};


void reconnect_bitmaps_to_app_server();


class BBitmap::Private {
public:
								Private(BBitmap* bitmap);
			void				ReconnectToAppServer();
			int32				ServerToken() const;
	static	int32				ServerTokenFor(const BWindow* window);
private:
			BBitmap*			fBitmap;
};

#endif // _BITMAP_PRIVATE_H
