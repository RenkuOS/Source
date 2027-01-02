/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */
#ifndef HW_VIDEO_DECODER_LOADER_H
#define HW_VIDEO_DECODER_LOADER_H

#include <HwVideoDecoderPlugin.h>

extern "C" {
	#include "avcodec.h"
}


class HwVideoDecoderBridge {
public:
	static	HwVideoDecoderBridge*	Create(AVCodecID codecId, int width,
										int height, const uint8_t* extradata,
										int extradataSize);
									~HwVideoDecoderBridge()
										{ fVTable->destroy(fHandle); }

			status_t				DecodePacket(const uint8_t* data,
										size_t size, int64_t pts,
										bool wantBgra32, bool exportScanout,
										bool skipCpuCopy, AVFrame* outFrame,
										bool* outFrameReady,
										uint32* outScanoutToken,
										bool* outSkippedCpuCopy);
			void					Reset() { fVTable->reset(fHandle); }
			void					ReleaseScanout(uint32 token)
										{ if (fVTable->release_scanout != NULL
											&& token != 0)
											fVTable->release_scanout(fHandle,
												token); }
			const char*				DriverName() const
										{ return fVTable->driver_name != NULL
											? fVTable->driver_name(fHandle)
											: "hw-video"; }

private:
	friend struct HwBackendRegistry;

	struct VTable {
		__typeof__(&renku_hw_video_create)			create;
		__typeof__(&renku_hw_video_destroy)			destroy;
		__typeof__(&renku_hw_video_decode)			decode;
		__typeof__(&renku_hw_video_flush)			flush;
		__typeof__(&renku_hw_video_reset)			reset;
		__typeof__(&renku_hw_video_release_scanout)	release_scanout;
		__typeof__(&renku_hw_video_driver_name)		driver_name;
	};

									HwVideoDecoderBridge(const VTable* vtable,
										void* handle)
										: fVTable(vtable), fHandle(handle) {}
	static	const VTable*			_LoadBackends(size_t* outCount);

			const VTable*			fVTable;
			void*					fHandle;
};

#endif // HW_VIDEO_DECODER_LOADER_H
