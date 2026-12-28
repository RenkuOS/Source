/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "HwVideoDecoderLoader.h"

#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <new>

#ifdef __HAIKU__
#include <image.h>
#include <PathFinder.h>
#include <StringList.h>
typedef image_id hw_plugin_image_t;
#define HW_OPEN_IMG(p, img) ((*(img) = load_add_on(p)) >= 0)
#define HW_CLOSE_IMG(img) unload_add_on(img)
#define HW_LOAD_SYM(lib, n, dst) do { void* _s = NULL; \
	if (get_image_symbol((lib), (n), B_SYMBOL_TYPE_TEXT, &_s) == B_OK \
		&& _s != NULL) memcpy(&(dst), &_s, sizeof(dst)); } while (0)
#else
#include <dlfcn.h>
typedef void* hw_plugin_image_t;
#define HW_OPEN_IMG(p, img) ((*(img) = dlopen((p), RTLD_NOW | RTLD_LOCAL)) \
	!= NULL)
#define HW_CLOSE_IMG(img) dlclose(img)
#define HW_LOAD_SYM(lib, n, dst) do { void* _s = dlsym((lib), (n)); \
	if (_s != NULL) memcpy(&(dst), &_s, sizeof(dst)); } while (0)
#endif

static const size_t kMaxHwBackends = 16;

static int
compare_names(const void* a, const void* b)
{
	return strcmp(static_cast<const char*>(a), static_cast<const char*>(b));
}

struct HwBackendRegistry {
	pthread_mutex_t					lock;
	bool							loaded;
	HwVideoDecoderBridge::VTable	backends[kMaxHwBackends];
	hw_plugin_image_t				images[kMaxHwBackends];
	size_t							count;

	HwBackendRegistry() : loaded(false), count(0)
	{
		pthread_mutex_init(&lock, NULL);
	}

	~HwBackendRegistry()
	{
		for (size_t i = 0; i < count; i++)
			HW_CLOSE_IMG(images[i]);
		pthread_mutex_destroy(&lock);
	}

	void TryLoadPlugin(const char* path)
	{
		hw_plugin_image_t lib;
		if (!HW_OPEN_IMG(path, &lib))
			return;
		HwVideoDecoderBridge::VTable vt;
		memset(&vt, 0, sizeof(vt));
		__typeof__(&renku_hw_video_abi_version) abi = NULL;
		HW_LOAD_SYM(lib, "renku_hw_video_abi_version", abi);
		HW_LOAD_SYM(lib, "renku_hw_video_create", vt.create);
		HW_LOAD_SYM(lib, "renku_hw_video_destroy", vt.destroy);
		HW_LOAD_SYM(lib, "renku_hw_video_decode", vt.decode);
		HW_LOAD_SYM(lib, "renku_hw_video_flush", vt.flush);
		HW_LOAD_SYM(lib, "renku_hw_video_reset", vt.reset);
		HW_LOAD_SYM(lib, "renku_hw_video_release_scanout", vt.release_scanout);
		HW_LOAD_SYM(lib, "renku_hw_video_driver_name", vt.driver_name);
		uint32 expect = RENKU_HW_VIDEO_ABI_VERSION(LIBAVUTIL_VERSION_MAJOR,
			sizeof(AVFrame));
		if (abi != NULL && abi() == expect && vt.create != NULL
			&& vt.destroy != NULL && vt.decode != NULL && vt.flush != NULL
			&& vt.reset != NULL) {
			backends[count] = vt;
			images[count++] = lib;
			return;
		}
		HW_CLOSE_IMG(lib);
	}

	void ScanDirectory(const char* dirPath)
	{
		DIR* dir = opendir(dirPath);
		if (dir == NULL)
			return;
		char names[kMaxHwBackends][NAME_MAX + 1];
		size_t nameCount = 0;
		for (struct dirent* ent;
				(ent = readdir(dir)) != NULL && nameCount < kMaxHwBackends;) {
			size_t nlen = strlen(ent->d_name);
			if (nlen > 3 && nlen <= NAME_MAX
				&& strcmp(ent->d_name + nlen - 3, ".so") == 0)
				memcpy(names[nameCount++], ent->d_name, nlen + 1);
		}
		closedir(dir);
		qsort(names, nameCount, sizeof(names[0]), compare_names);
		for (size_t i = 0; i < nameCount && count < kMaxHwBackends; i++) {
			char path[PATH_MAX];
			int plen = snprintf(path, sizeof(path), "%s/%s", dirPath, names[i]);
			struct stat st;
			if (plen > 0 && (size_t)plen < sizeof(path) && stat(path, &st) == 0
				&& S_ISREG(st.st_mode))
				TryLoadPlugin(path);
		}
	}
};

static HwBackendRegistry sHwRegistry;


/* static */ HwVideoDecoderBridge*
HwVideoDecoderBridge::Create(AVCodecID codecId, int width, int height,
	const uint8_t* extradata, int extradataSize)
{
	size_t count = 0;
	const VTable* backends = _LoadBackends(&count);
	for (size_t i = 0; i < count; i++) {
		void* handle = backends[i].create((int)codecId, width, height,
			extradata, extradataSize);
		if (handle == NULL)
			continue;
		HwVideoDecoderBridge* bridge
			= new(std::nothrow) HwVideoDecoderBridge(&backends[i], handle);
		if (bridge != NULL)
			return bridge;
		backends[i].destroy(handle);
		return NULL;
	}
	return NULL;
}


status_t
HwVideoDecoderBridge::DecodePacket(const uint8_t* data, size_t size,
	int64_t pts, bool wantBgra32, bool exportScanout, bool skipCpuCopy,
	AVFrame* outFrame, bool* outFrameReady, uint32* outScanoutToken,
	bool* outSkippedCpuCopy)
{
	if (data == NULL) {
		return fVTable->flush(fHandle, wantBgra32, exportScanout, skipCpuCopy,
			outFrame, outFrameReady, outScanoutToken, outSkippedCpuCopy);
	}
	return fVTable->decode(fHandle, data, size, pts, wantBgra32, exportScanout,
		skipCpuCopy, outFrame, outFrameReady, outScanoutToken,
		outSkippedCpuCopy);
}


/* static */ const HwVideoDecoderBridge::VTable*
HwVideoDecoderBridge::_LoadBackends(size_t* outCount)
{
	pthread_mutex_lock(&sHwRegistry.lock);
	if (!sHwRegistry.loaded) {
		sHwRegistry.loaded = true;
#ifdef __HAIKU__
		BStringList paths;
		if (BPathFinder::FindPaths(B_FIND_PATH_ADD_ONS_DIRECTORY,
				"media/hw_decoders", B_FIND_PATH_EXISTING_ONLY,
				paths) == B_OK) {
			for (int32 i = 0; i < paths.CountStrings()
					&& sHwRegistry.count < kMaxHwBackends; i++)
				sHwRegistry.ScanDirectory(paths.StringAt(i).String());
		}
#elif defined(HW_VIDEO_DECODER_ADDONS_DIR)
		sHwRegistry.ScanDirectory(HW_VIDEO_DECODER_ADDONS_DIR);
#endif
	}
	*outCount = sHwRegistry.count;
	pthread_mutex_unlock(&sHwRegistry.lock);
	return sHwRegistry.count > 0 ? sHwRegistry.backends : NULL;
}
