/*
 * Copyright 2008, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Pfeiffer 	<laplace@users.sourceforge.net>
 *		Fredrik Modéen		<fredrik@modeen.se>
 */
#include "FileReadWrite.h"

#include <string.h>

#include <UTF8.h>
#include <Path.h>


static const char kUTF8ByteOrderMark[] = "\xEF\xBB\xBF";


FileReadWrite::FileReadWrite(BFile* file, int32 sourceEncoding)
	: fFile(file),
	  fSourceEncoding(sourceEncoding),
	  fPositionInBuffer(0),
	  fAmtRead(0),
	  fAtStart(true)
{
}


void
FileReadWrite::SetEncoding(int32 sourceEncoding)
{
	fSourceEncoding = sourceEncoding;
}


uint32 
FileReadWrite::GetEncoding() const
{
	return fSourceEncoding;
}


status_t 
FileReadWrite::Write(const BString& contents) const
{
	ssize_t written = fFile->Write(contents.String(), contents.Length());
	if (written != contents.Length())
		return written < 0 ? (status_t)written : B_IO_ERROR;

	return B_OK;
}


bool
FileReadWrite::Next(BString& string)
{
	// TODO: If the source file is expected to have different encoding,
	// don't we need to check for the line endings in that encoding?!
	bool gotLine = false;
	while (true) {
		if (fPositionInBuffer >= fAmtRead) {
			fAmtRead = fFile->Read(fBuffer, sizeof(fBuffer));
			fPositionInBuffer = 0;
			if (fAmtRead <= 0)
				break;

			// Skip a UTF-8 byte order mark at the start of the file
			if (fAtStart && fSourceEncoding == -1
				&& fAmtRead >= (ssize_t)strlen(kUTF8ByteOrderMark)
				&& memcmp(fBuffer, kUTF8ByteOrderMark,
					strlen(kUTF8ByteOrderMark)) == 0) {
				fPositionInBuffer = strlen(kUTF8ByteOrderMark);
			}
			fAtStart = false;
			if (fPositionInBuffer >= fAmtRead)
				continue;
		}

		char* currentPosition = fBuffer + fPositionInBuffer;
		int32 remainingLength = fAmtRead - fPositionInBuffer;
		char* endLinePosition
			= (char*)memchr(currentPosition, '\n', remainingLength);
		gotLine = true;
		if (endLinePosition == NULL) {
			// The line continues in the next chunk, or ends without a
			// line ending at the end of the file
			string.Append(currentPosition, remainingLength);
			fPositionInBuffer = fAmtRead;
			continue;
		}

		int32 appendLength = endLinePosition - currentPosition;
		string.Append(currentPosition, appendLength);
		fPositionInBuffer += appendLength + 1;
		break;
	}

	if (!gotLine)
		return false;

	int32 length = string.Length();
	if (length > 0 && string[length - 1] == '\r')
		string.Truncate(length - 1);

	if (fSourceEncoding != -1)
		_ConvertToUTF8(string);

	return true;
}


void
FileReadWrite::_ConvertToUTF8(BString& string) const
{
	int32 sourceLength = string.Length();
	if (sourceLength == 0)
		return;

	// A character takes at most 3 bytes in UTF-8, and at least one byte in
	// any of the supported encodings
	int32 destinationLength = sourceLength * 3;
	BString converted;
	char* destination = converted.LockBuffer(destinationLength);
	if (destination == NULL)
		return;

	int32 state = 0;
	if (convert_to_utf8(fSourceEncoding, string.String(), &sourceLength,
			destination, &destinationLength, &state) != B_OK) {
		converted.UnlockBuffer(0);
		return;
	}
	converted.UnlockBuffer(destinationLength);
	string = converted;
}
