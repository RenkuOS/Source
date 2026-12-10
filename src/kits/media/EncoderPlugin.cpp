/*
 * Copyright 2009, Stephan Aßmus <superstippi@gmx.de>. All rights reserved.
 * Copyright 2004, Marcus Overhagen. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#include "EncoderPlugin.h"

#include <stdio.h>
#include <string.h>

#include <MediaFormats.h>

#include <binary_compatibility/Global.h>


Encoder::Encoder()
	:
	fChunkWriter(NULL),
	fMediaPlugin(NULL)
{
}


Encoder::~Encoder()
{
	delete fChunkWriter;
}


// #pragma mark - Convenience stubs


status_t
Encoder::AddTrackInfo(uint32 code, const void* data, size_t size, uint32 flags)
{
	return B_NOT_SUPPORTED;
}


BView*
Encoder::ParameterView()
{
	return NULL;
}


BParameterWeb*
Encoder::ParameterWeb()
{
	return NULL;
}


status_t
Encoder::GetParameterValue(int32 id, void* value, size_t* size) const
{
	return B_NOT_SUPPORTED;
}


status_t
Encoder::SetParameterValue(int32 id, const void* value, size_t size)
{
	return B_NOT_SUPPORTED;
}


status_t
Encoder::GetEncodeParameters(encode_parameters* parameters) const
{
	return B_NOT_SUPPORTED;
}


status_t
Encoder::SetEncodeParameters(encode_parameters* parameters)
{
	return B_NOT_SUPPORTED;
}


// #pragma mark -


status_t
Encoder::WriteChunk(const void* chunkBuffer, size_t chunkSize,
	media_encode_info* encodeInfo)
{
	return fChunkWriter->WriteChunk(chunkBuffer, chunkSize, encodeInfo);
}


status_t
Encoder::WriteTrackInfo(uint32 code, const void* data, size_t size,
	uint32 flags)
{
	if (fChunkWriter == NULL)
		return B_NO_INIT;

	return fChunkWriter->AddTrackInfo(code, data, size, flags);
}


void
Encoder::SetChunkWriter(ChunkWriter* writer)
{
	delete fChunkWriter;
	fChunkWriter = writer;
}


// #pragma mark - FBC padding


status_t
Encoder::Perform(perform_code code, void* data)
{
	return B_OK;
}


status_t
Encoder::Flush()
{
	return B_OK;
}


// Flush() took the virtual slot of _ReservedEncoder1(). Encoder add-ons
// built before refer to the old symbol in their vtables and would not load
// without it. Called in place of Flush(), it does what Flush() does.
extern "C" status_t
B_IF_GCC_2(_ReservedEncoder1__Q38BPrivate5media7Encoder,
	_ZN8BPrivate5media7Encoder17_ReservedEncoder1Ev)(Encoder* encoder)
{
	return B_OK;
}


void Encoder::_ReservedEncoder2() {}
void Encoder::_ReservedEncoder3() {}
void Encoder::_ReservedEncoder4() {}
void Encoder::_ReservedEncoder5() {}
void Encoder::_ReservedEncoder6() {}
void Encoder::_ReservedEncoder7() {}
void Encoder::_ReservedEncoder8() {}
void Encoder::_ReservedEncoder9() {}
void Encoder::_ReservedEncoder10() {}
void Encoder::_ReservedEncoder11() {}
void Encoder::_ReservedEncoder12() {}
void Encoder::_ReservedEncoder13() {}
void Encoder::_ReservedEncoder14() {}
void Encoder::_ReservedEncoder15() {}
void Encoder::_ReservedEncoder16() {}
void Encoder::_ReservedEncoder17() {}
void Encoder::_ReservedEncoder18() {}
void Encoder::_ReservedEncoder19() {}
void Encoder::_ReservedEncoder20() {}


//	#pragma mark - EncoderPlugin


EncoderPlugin::EncoderPlugin()
{
}
