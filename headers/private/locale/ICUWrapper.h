/*
 * Copyright 2009, Adrien Destugues, pulkomandy@gmail.com.
 * Distributed under the terms of the MIT License.
 */
/* This file holds various wrapper functions to interface easily between ICU
 * and the Be API.
 */
#ifndef __ICU_WRAPPER_H__
#define __ICU_WRAPPER_H__


#include <string.h>

#include <String.h>

#include <unicode/bytestream.h>
#include <String.h>


/* Convert UnicodeString to BString needs an ICU ByteSink to do the work */
class BStringByteSink : public U_NAMESPACE_QUALIFIER ByteSink {
public:
	BStringByteSink(BString* dest)
		: fDest(dest)
		{}
	virtual void Append(const char* data, int32_t n)
		{ fDest->Append(data, n); }

	void SetTo(BString* dest)
		{ fDest = dest; }

private:
	BString* fDest;

	BStringByteSink();
	BStringByteSink(const BStringByteSink&);
	BStringByteSink& operator=(const BStringByteSink&);
};


/* Copy a formatted string into a buffer of maxSize bytes. The buffer is
 * always NUL-terminated (unless maxSize is 0), and a string that does not
 * fit is cut at a UTF-8 character boundary. Returns the length of the
 * string, or B_BAD_VALUE if it did not fit.
 */
static inline ssize_t
CopyToBuffer(const BString& source, char* buffer, size_t maxSize)
{
	size_t length = source.Length();
	if (length < maxSize)
		return strlcpy(buffer, source.String(), maxSize);

	if (maxSize > 0) {
		length = maxSize - 1;
		while (length > 0 && (source.String()[length] & 0xc0) == 0x80)
			length--;
		memcpy(buffer, source.String(), length);
		buffer[length] = '\0';
	}
	return B_BAD_VALUE;
}


#endif
