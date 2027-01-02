/*
 * Copyright 2021, Jérôme Duval, jerome.duval@gmail.com.
 * Modifications Copyright 2026 Akakor.
 * Distributed under the terms of the MIT License.
 */


#include "LibRAW.h"

#include <Message.h>
#include <TranslationErrors.h>

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libraw/libraw.h>

#include "StreamBuffer.h"


//#define TRACE(x...) printf(x)
#define TRACE(x...)
#define CALLED() TRACE("CALLED %s\n", __PRETTY_FUNCTION__)
#define RETURN(x, y) { TRACE("RETURN %s %s\n", __PRETTY_FUNCTION__, x); \
	return y; }

static const uint32 kImageBufferCount = 10;
static const uint32 kDecodeBufferCount = 2048;

// Large enough for medium format cameras (151 megapixels). LibRaw needs eight
// bytes per pixel, the bitmap four more.
static const uint64 kMaxPixels = 160 * 1024 * 1024;


#define P1 fRaw->imgdata.idata
#define S fRaw->imgdata.sizes
#define C fRaw->imgdata.color
#define T fRaw->imgdata.thumbnail
#define P2 fRaw->imgdata.other
#define OUT fRaw->imgdata.params


//	#pragma mark -


class LibRaw_haiku_datastream : public LibRaw_abstract_datastream
{
public:
	BPositionIO* fStream;
	virtual ~LibRaw_haiku_datastream();
			LibRaw_haiku_datastream(BPositionIO* stream);
	virtual int valid();
	virtual int read(void *ptr, size_t size, size_t nmemb);
	virtual int eof();
	virtual int seek(INT64 o, int whence);
	virtual INT64 tell();
	virtual INT64 size();
	virtual int get_char();
	virtual char *gets(char *str, int sz);
	virtual int scanf_one(const char *fmt, void *val);
	virtual void *make_jas_stream();

private:
	StreamBuffer *buffer;
	off_t	fSize;
	status_t iseof;
};


LibRaw_haiku_datastream::LibRaw_haiku_datastream(BPositionIO* stream)
{
	CALLED();
	iseof = 0;
	buffer = new StreamBuffer(stream, 2048);
	fStream = stream;
	if (fStream->GetSize(&fSize) != B_OK || fSize < 0)
		fSize = 0;
}

LibRaw_haiku_datastream::~LibRaw_haiku_datastream()
{
	delete buffer;
}


int
LibRaw_haiku_datastream::read(void *ptr, size_t sz, size_t nmemb)
{
	CALLED();
	TRACE("read %ld %ld\n", sz, nmemb);
	if (sz == 0 || nmemb == 0 || nmemb > (size_t)INT_MAX / sz)
		return 0;

	// the number of items, with one that is only partly read, as LibRaw's own
	// streams count them; none after an error
	ssize_t bytesRead = buffer->Read(ptr, sz * nmemb);
	if (bytesRead < 0)
		RETURN("ERROR2", 0);
	return int((bytesRead + sz - 1) / sz);
}


int
LibRaw_haiku_datastream::seek(INT64 o, int whence)
{
	CALLED();
	TRACE("seek %lld %d\n", o, whence);

	// The offsets come from the file, which may be damaged or no RAW file at
	// all: keep the position within the stream, as LibRaw's own data streams
	// do.
	off_t current = buffer->Position();
	off_t target;
	switch (whence) {
		case SEEK_SET:
			target = o;
			break;
		case SEEK_CUR:
			if (o > 0 && current > fSize - o)
				target = fSize;
			else
				target = current + o;
			break;
		case SEEK_END:
			target = o > 0 ? fSize : fSize + o;
			break;
		default:
			return -1;
	}

	if (target < 0)
		target = 0;
	else if (target > fSize)
		target = fSize;

	iseof = 0;
	// relative, so that a seek within the buffered data stays cheap
	return buffer->Seek(target - current, SEEK_CUR) < 0 ? -1 : 0;
}


INT64
LibRaw_haiku_datastream::tell()
{
	CALLED();
	off_t position = buffer->Position();
	TRACE("RETURN LibRaw_haiku_datastream::tell %ld\n", position);
	return position;
}


INT64
LibRaw_haiku_datastream::size()
{
	CALLED();
	TRACE("RETURN size %ld\n", fSize);
	return fSize;
}


int
LibRaw_haiku_datastream::get_char()
{
	CALLED();
	unsigned char value;
	ssize_t error;
	iseof = 0;
	error = buffer->Read((void*)&value, sizeof(unsigned char));
	if (error == 1)
		return value;
	iseof = EOF;
	return EOF;
}


char*
LibRaw_haiku_datastream::gets(char* s, int sz)
{
	CALLED();
	if (sz<1)
		return NULL;
	int pos = 0;
	bool found = false ;
	while (!found && pos < (sz - 1)) {
		char buffer;
		if (this->buffer->Read(&buffer, 1) < 1)
			break;
		s[pos++] = buffer ;
		if (buffer == '\n') {
			found = true;
			break;
		}
	}
	if (found) {
		s[pos] = 0;
	} else
		s[sz - 1] = 0 ;
	return s;
}


int
LibRaw_haiku_datastream::scanf_one(const char *fmt, void *val)
{
	CALLED();
  int scanf_res = 0;
/*  if (streampos > streamsize)
    return 0;
  scanf_res = sscanf_s((char *)(buf + streampos), fmt, val);
  if (scanf_res > 0)
  {
    int xcnt = 0;
    while (streampos < streamsize)
    {
      streampos++;
      xcnt++;
      if (buf[streampos] == 0 || buf[streampos] == ' ' ||
          buf[streampos] == '\t' || buf[streampos] == '\n' || xcnt > 24)
        break;
    }
  }*/
  return scanf_res;
}


int
LibRaw_haiku_datastream::eof()
{
	CALLED();
	return iseof;
}


int
LibRaw_haiku_datastream::valid()
{
	CALLED();
	return buffer != NULL ? 1 : 0;
}


void *
LibRaw_haiku_datastream::make_jas_stream()
{
	return NULL;
}


//	#pragma mark -


LibRAW::LibRAW(BPositionIO& stream)
	:
	fProgressMonitor(NULL),
	fDatastream(new LibRaw_haiku_datastream(&stream)),
	fRaw(new LibRaw())
{
	CALLED();
}


LibRAW::~LibRAW()
{
}


//	#pragma mark -


status_t
LibRAW::Identify()
{
	CALLED();
	fDatastream->fStream->Seek(0, SEEK_SET);

	status_t status = B_NO_TRANSLATOR;
	int ret = fRaw->open_datastream(fDatastream.Get());
	if (ret != LIBRAW_SUCCESS) {
		TRACE("LibRAW::Identify() open_datastream returned %s\n",
			libraw_strerror(ret));
		return status;
	}

	// no images: LibRaw knows the camera, but can't decode this file
	if (P1.raw_count == 0
		|| (uint64)S.raw_width * S.raw_height > kMaxPixels
		|| (uint64)S.width * S.height > kMaxPixels) {
		return status;
	}

	return B_OK;
}


status_t
LibRAW::ReadImageAt(uint32 index, uint8*& outputBuffer, size_t& bufferSize)
{
	CALLED();
	if (index >= P1.raw_count)
		return B_BAD_VALUE;
	OUT.shot_select = index;
	OUT.output_bps = 8;
	OUT.output_tiff = 1;
	OUT.no_auto_bright = 1;
	OUT.use_auto_wb = 1;
	OUT.user_qual = 3;

	// LibRaw is content when it can't make sense of the data, as with formats
	// that are newer than it is, and delivers noise.
	bool damaged = false;
	// the offset's type depends on the version of LibRaw
	fRaw->set_dataerror_handler([](void* data, const char*, auto) {
		*(bool*)data = true;
	}, &damaged);
	int result = fRaw->unpack();
	fRaw->set_dataerror_handler(NULL, NULL);
	if (result != LIBRAW_SUCCESS || damaged)
		return B_BAD_DATA;
	if (fRaw->dcraw_process() != LIBRAW_SUCCESS)
		return B_BAD_DATA;

	int width;
	int height;
	int colors;
	int bitsPerSample;
	fRaw->get_mem_image_format(&width, &height, &colors, &bitsPerSample);
	if (width <= 0 || height <= 0 || (uint64)width * height > kMaxPixels
		|| (colors != 1 && colors != 3)) {
		return B_BAD_DATA;
	}

	size_t bytesPerRow = (size_t)width * 4;
	bufferSize = bytesPerRow * height;
	outputBuffer = (uint8*)malloc(bufferSize);
	if (outputBuffer == NULL)
		throw (status_t)B_NO_MEMORY;

	if (fRaw->copy_mem_image(outputBuffer, bytesPerRow, 1) != LIBRAW_SUCCESS)
		return B_BAD_DATA;

	// The rows now start with packed gray or BGR pixels: spread them out to
	// B_RGB32, from the end so that none is overwritten before it is read.
	for (int y = 0; y < height; y++) {
		uint8* row = outputBuffer + y * bytesPerRow;
		for (int x = width - 1; x >= 0; x--) {
			const uint8* from = row + x * colors;
			uint8 blue = from[0];
			uint8 green = from[colors / 2];
			uint8 red = from[colors - 1];
			uint8* to = row + x * 4;
			to[0] = blue;
			to[1] = green;
			to[2] = red;
			to[3] = 255;
		}
	}

	return B_OK;
}


void
LibRAW::GetMetaInfo(image_meta_info& metaInfo) const
{
	strlcpy(metaInfo.manufacturer, fRaw->imgdata.idata.make,
		sizeof(metaInfo.manufacturer));
	strlcpy(metaInfo.model, fRaw->imgdata.idata.model, sizeof(metaInfo.model));
}


uint32
LibRAW::CountImages() const
{
	return fRaw->imgdata.idata.raw_count;
}


status_t
LibRAW::ImageAt(uint32 index, image_data_info& info) const
{
	if (index >= fRaw->imgdata.idata.raw_count)
		return B_BAD_VALUE;

	// what ReadImageAt() delivers, rotated if needed; also known before it
	int width;
	int height;
	if ((fRaw->imgdata.progress_flags & LIBRAW_PROGRESS_LOAD_RAW) != 0) {
		int colors;
		int bitsPerSample;
		fRaw->get_mem_image_format(&width, &height, &colors, &bitsPerSample);
	} else {
		// This one knows about the half size before the image is decoded. It
		// changes the state of LibRaw: call it only once, and don't decode
		// after it.
		fRaw->adjust_sizes_info_only();
		width = S.iwidth;
		height = S.iheight;
	}

	info.width = S.width;
	info.height = S.height;
	info.output_width = width;
	info.output_height = height;
	info.flip = S.flip;
	info.bytes = S.raw_pitch;
	info.is_raw = 1;
	return B_OK;
}


status_t
LibRAW::GetEXIFTag(off_t& offset, size_t& length, bool& bigEndian) const
{
	return B_ENTRY_NOT_FOUND;
}


void
LibRAW::SetProgressMonitor(monitor_hook hook, void* data)
{
	fProgressMonitor = hook;
	fProgressData = data;
	fRaw->set_progress_handler(hook != NULL ? ProgressCallback : NULL, this);
}


void
LibRAW::SetHalfSize(bool half)
{
	OUT.half_size = half;
}


int
LibRAW::ProgressCallback(void *data, enum LibRaw_progress p, int iteration,
	int expected)
{
	return ((LibRAW*)data)->_ProgressCallback(p, iteration, expected);
}


int
LibRAW::_ProgressCallback(enum LibRaw_progress p,int iteration, int expected)
{
	fProgressMonitor(libraw_strprogress(p), iteration * 100 / expected,
		fProgressData);
	return 0;
}
