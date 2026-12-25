/*
 * Copyright 2016, Haiku, inc.
 * Distributed under terms of the MIT license.
 */


#ifndef TEXTENCODING_H
#define TEXTENCODING_H


#include <String.h>

#include <stddef.h>


struct UConverter;


namespace BPrivate {


class BTextEncoding {
public:
								BTextEncoding(BString name);
								BTextEncoding(const char* data, size_t length);

								~BTextEncoding();

			status_t			InitCheck();
			BString				GetName();

			status_t			Encode(const char* input, size_t& inputLength,
									char* output, size_t& outputLength);
			status_t			Decode(const char* input, size_t& inputLength,
									char* output, size_t& outputLength);
			status_t			Flush(char* output, size_t& outputLength);

private:
			status_t			_Decode(const char*& source,
									const char* sourceLimit, char*& target,
									const char* targetLimit, bool flush);

private:
			BString				fName;

			UConverter*			fUtf8Converter;
			UConverter*			fConverter;

			// UTF-16 pivot between fConverter and fUtf8Converter, kept
			// across Decode() calls so that a stream can be decoded in
			// chunks
			uint16				fPivot[256];
			int32				fPivotSource;
			int32				fPivotTarget;
};


};


#endif /* TEXTENCODING_H */
