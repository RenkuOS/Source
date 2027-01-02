/*
 * Copyright 2016, Haiku, inc.
 * Distributed under terms of the MIT license.
 */


#include "TextEncoding.h"

#include <unicode/ucnv.h>
#include <unicode/ucsdet.h>

#include <algorithm>
#include <new>


namespace BPrivate {


// Decoding a stream in chunks needs the UTF-16 pivot buffer between the two
// converters to survive from one Decode() call to the next. The class has no
// room for it, so fConverter points to this struct, which holds the
// converter for fName together with the pivot buffer.
struct TextEncodingState {
	UConverter*	converter;
	UChar		pivot[256];
	UChar*		pivotSource;
	UChar*		pivotTarget;
};


static inline TextEncodingState*
decode_state(UConverter* converter)
{
	return reinterpret_cast<TextEncodingState*>(converter);
}


static status_t
open_converters(const BString& name, UConverter*& utf8Converter,
	UConverter*& converter)
{
	UErrorCode error = U_ZERO_ERROR;

	if (utf8Converter == NULL) {
		utf8Converter = ucnv_open("UTF-8", &error);
		if (!U_SUCCESS(error))
			return B_ERROR;
	}

	if (converter == NULL) {
		TextEncodingState* state = new(std::nothrow) TextEncodingState;
		if (state == NULL)
			return B_NO_MEMORY;

		state->converter = ucnv_open(name.String(), &error);
		if (!U_SUCCESS(error)) {
			delete state;
			return B_ERROR;
		}

		state->pivotSource = state->pivot;
		state->pivotTarget = state->pivot;
		converter = reinterpret_cast<UConverter*>(state);
	}

	return B_OK;
}


static status_t
decode(UConverter* utf8Converter, TextEncodingState* state, const char*& source,
	const char* sourceLimit, char*& target, const char* targetLimit,
	bool flush)
{
	UErrorCode error = U_ZERO_ERROR;

	ucnv_convertEx(utf8Converter, state->converter, &target, targetLimit,
		&source, sourceLimit, state->pivot, &state->pivotSource,
		&state->pivotTarget, state->pivot + B_COUNT_OF(state->pivot), FALSE,
		flush, &error);

	// On a buffer overflow, what did not fit stays in the pivot buffer and
	// comes out with the next call.
	if (!U_SUCCESS(error) && error != U_BUFFER_OVERFLOW_ERROR)
		return B_ERROR;

	return B_OK;
}


BTextEncoding::BTextEncoding(BString name)
	:
	fName(name),
	fUtf8Converter(NULL),
	fConverter(NULL)
{
}


BTextEncoding::BTextEncoding(const char* data, size_t length)
	:
	fUtf8Converter(NULL),
	fConverter(NULL)
{
	UErrorCode error = U_ZERO_ERROR;

	UCharsetDetector* detector = ucsdet_open(&error);
	ucsdet_setText(detector, data, length, &error);
	const UCharsetMatch* encoding = ucsdet_detect(detector, &error);

	fName = ucsdet_getName(encoding, &error);
	ucsdet_close(detector);
}


BTextEncoding::~BTextEncoding()
{
	if (fUtf8Converter != NULL)
		ucnv_close(fUtf8Converter);

	if (fConverter != NULL) {
		TextEncodingState* state = decode_state(fConverter);
		ucnv_close(state->converter);
		delete state;
	}
}


status_t
BTextEncoding::InitCheck()
{
	if (fName.IsEmpty())
		return B_NO_INIT;
	else
		return B_OK;
}


status_t
BTextEncoding::Decode(const char* input, size_t& inputLength, char* output,
	size_t& outputLength)
{
	const char* base = input;
	char* target = output;

	// Optimize the easy case.
	// Note: we don't check the input to be valid UTF-8 when doing that.
	if (fName == "UTF-8") {
		outputLength = std::min(inputLength, outputLength);
		inputLength = outputLength;
		memcpy(output, input, inputLength);
		return B_OK;
	}

	status_t status = open_converters(fName, fUtf8Converter, fConverter);
	if (status != B_OK) {
		inputLength = outputLength = 0;
		return status;
	}

	// The input may end in the middle of a character, or in a shift state:
	// the converter keeps that state for the next call, and Flush() ends
	// the stream.
	status = decode(fUtf8Converter, decode_state(fConverter), base,
		input + inputLength, target, output + outputLength, false);

	inputLength = base - input;
	outputLength = target - output;

	return status;
}


status_t
BTextEncoding::Encode(const char* input, size_t& inputLength, char* output,
	size_t& outputLength)
{
	const char* base = input;
	char* target = output;

	// Optimize the easy case.
	// Note: we don't check the input to be valid UTF-8 when doing that.
	if (fName == "UTF-8") {
		outputLength = std::min(inputLength, outputLength);
		inputLength = outputLength;
		memcpy(output, input, inputLength);
		return B_OK;
	}

	status_t status = open_converters(fName, fUtf8Converter, fConverter);
	if (status != B_OK) {
		inputLength = outputLength = 0;
		return status;
	}

	UErrorCode error = U_ZERO_ERROR;
	ucnv_convertEx(decode_state(fConverter)->converter, fUtf8Converter,
		&target, output + outputLength, &base, input + inputLength, NULL,
		NULL, NULL, NULL, FALSE, TRUE, &error);

	// inputLength is set to the number of bytes consumed. We may not use all of
	// the input data (for example if it is cut in the middle of an utf-8 char).
	inputLength = base - input;
	outputLength = target - output;

	if (!U_SUCCESS(error))
		return B_ERROR;

	return B_OK;
}


status_t
BTextEncoding::Flush(char* output, size_t& outputLength)
{
	char* target = output;

	if (fName == "UTF-8" || fUtf8Converter == NULL || fConverter == NULL) {
		// nothing was decoded, so nothing is pending
		outputLength = 0;
		return B_OK;
	}

	const char* source = "";
	status_t status = decode(fUtf8Converter, decode_state(fConverter), source,
		source, target, output + outputLength, true);

	outputLength = target - output;

	return status;
}


BString
BTextEncoding::GetName()
{
	return fName;
}


};
