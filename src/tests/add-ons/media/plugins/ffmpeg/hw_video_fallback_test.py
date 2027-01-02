#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host ASan/UBSan test for HwVideoDecoderLoader and AVCodecDecoder HW paths."""
import os, pathlib, subprocess, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[6]
INC, MEDIA_INC = ROOT / 'src/add-ons/media/plugins/ffmpeg', ROOT / 'headers/private/media'
CPP = (INC / 'AVCodecDecoder.cpp').read_text()
s1 = CPP.index('void\nAVCodecDecoder::_ResetHwState(')
hw_src = CPP[s1:CPP.index('\n/*!\t\\brief Applies all essential video', s1)]
s2 = CPP.index('status_t\nAVCodecDecoder::_DecodeVideo(')
dv_src = CPP[s2:CPP.index('\n/*!\t\\brief Decodes next audio frame.', s2)]
s3 = CPP.index('status_t\nAVCodecDecoder::_FlushOneVideoFrameFromDecoderBuffer()')
fl_src = CPP[s3:CPP.index('\n/*! \\brief Updates relevant fields', s3)]

STUB_C = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "HwVideoDecoderPlugin.h"
struct AVFrame { int format, width, height, flags; int64_t pts, best_effort_timestamp; uint8_t* data[4]; int linesize[4]; };
static int g_calls, g_rel_cnt, g_qlen; static uint32 g_last_rel; static int64_t g_q[8]; static char g_stat[64];
__attribute__((destructor)) static void on_unload(void) { const char* p = getenv("STUB_UNLOAD_FILE"); FILE* f = p ? fopen(p, "w") : NULL; if (f) { fputs("unloaded", f); fclose(f); } }
uint32 renku_hw_video_abi_version(void) { return getenv("STUB_BAD_ABI") ? 0xdeadU : RENKU_HW_VIDEO_ABI_VERSION(59U, sizeof(struct AVFrame)); }
void* renku_hw_video_create(int i, int w, int h, const uint8_t* e, int es) { (void)i;(void)w;(void)h;(void)e;(void)es; g_calls = g_qlen = 0; return calloc(1, 8); }
void renku_hw_video_destroy(void* h) { free(h); }
void renku_hw_video_release_scanout(void* h, uint32 t) { (void)h; g_rel_cnt++; g_last_rel = t; }
void renku_hw_video_reset(void* h) { (void)h; g_calls = g_qlen = 0; }
const char* renku_hw_video_driver_name(const void* h) { (void)h; snprintf(g_stat, sizeof(g_stat), "rel=%d,last=%u", g_rel_cnt, (unsigned)g_last_rel); return g_stat; }
status_t renku_hw_video_decode(void* h, const uint8_t* d, size_t sz, int64_t pts, bool bgra, bool exp, bool skip,
    struct AVFrame* f, bool* ready, uint32* tok, bool* skipped) {
    (void)h;(void)d;(void)sz; const char* m = getenv("STUB_MODE"); static uint8_t buf[64];
    if (f->pts != (int64_t)INT64_MIN || f->best_effort_timestamp != (int64_t)INT64_MIN) return -4;
    f->width = f->height = 64; f->flags = 0; *tok = 0; *skipped = false;
    if (m && (!strcmp(m, "delay2_fail") || !strcmp(m, "delay2_flush"))) {
        if (!strcmp(m, "delay2_fail") && ++g_calls == 8) return -1;
        g_q[g_qlen++] = pts; if (g_qlen <= 2) { *ready = false; return 0; }
        f->pts = g_q[0]; memmove(g_q, g_q + 1, (size_t)(--g_qlen) * sizeof(g_q[0])); f->format = 28; f->data[0] = buf; f->linesize[0] = 256; *ready = true; return 0;
    }
    f->pts = pts;
    if (m && !strcmp(m, "interlaced")) { f->flags = 1; f->format = bgra ? 28 : 23; f->data[0] = (bgra && skip) ? NULL : buf; f->linesize[0] = bgra ? 256 : 64; *ready = true; *tok = exp ? 5U : 0U; *skipped = (bgra && skip); return 0; }
    if (m && !strcmp(m, "fail3") && ++g_calls >= 3) return -1;
    f->format = (m && !strcmp(m, "fmtchg") && ++g_calls >= 2) ? 0 : 28; *ready = true; *tok = exp ? 7U : 0U; *skipped = skip; return 0;
}
status_t renku_hw_video_flush(void* h, bool b, bool e, bool s, struct AVFrame* f, bool* r, uint32* t, bool* sk) { (void)h;(void)b;(void)e;(void)s;(void)f;(void)t;(void)sk; const char* m = getenv("STUB_MODE"); *r = false; return (m && !strcmp(m, "delay2_flush")) ? -1 : -5; }
'''

HOST_CPP = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "SupportDefs.h"
#define LIBAVUTIL_VERSION_MAJOR 59
#define B_PRId64 "lld"
#define TRACE(...)
#define DO_PROFILING 0
#define AV_FRAME_FLAG_INTERLACED 1
#define AV_PKT_FLAG_KEY 1
#define AV_NOPTS_VALUE ((int64_t)INT64_MIN)
#define AVERROR(e) (-(e))
#define AVERROR_EOF (-541478725)
#define EAGAIN 11
#define AV_TS_MAX_STRING_SIZE 32
enum color_space { B_NO_COLOR_SPACE = 0, B_RGB32 = 1 }; enum AVCodecID { AV_CODEC_ID_H264 = 27 };
enum AVPixelFormat { AV_PIX_FMT_NONE = -1, AV_PIX_FMT_YUV420P = 0, AV_PIX_FMT_NV12 = 23, AV_PIX_FMT_BGRA = 28 };
enum AVFieldOrder { AV_FIELD_UNKNOWN = 0, AV_FIELD_PROGRESSIVE = 1 };
struct AVRational { int num, den; }; struct media_header { int64_t start_time; size_t size_used; };
struct AVCodecContext { enum AVPixelFormat pix_fmt; enum AVFieldOrder field_order; AVRational time_base; int width, height; };
struct AVPacket { uint8_t* data; int size; int64_t pts, dts, duration, pos; int stream_index, flags; };
struct AVFrame { int format, width, height, flags; int64_t pts, best_effort_timestamp; uint8_t* data[4]; int linesize[4]; };
struct media_decode_info { void* codec_data; size_t codec_data_size; };
static int sSwQ, sSwDelay, sSwEagain, sSwFlushing, sIdx, sKeyMod = 99, sHandled, sFmt = -1, sEof = 99, sEagainHits; static int64_t sSwPts[32], sOutPts[32];
static void av_ts_make_time_string(char* b, int64_t, AVRational*) { b[0] = 0; }
static AVPacket* av_packet_clone(const AVPacket* s) { AVPacket* p = (AVPacket*)calloc(1, sizeof(*p)); *p = *s; p->data = (uint8_t*)malloc(s->size); memcpy(p->data, s->data, s->size); return p; }
static void av_packet_free(AVPacket** p) { if (p && *p) { free((*p)->data); free(*p); *p = NULL; } }
static void av_frame_unref(AVFrame* f) { memset(f, 0, sizeof(*f)); f->pts = f->best_effort_timestamp = AV_NOPTS_VALUE; }
static void avcodec_flush_buffers(AVCodecContext*) { sSwQ = sSwFlushing = 0; }
static int avcodec_send_packet(AVCodecContext*, const AVPacket* pkt) { if (!pkt) { sSwFlushing = 1; return 0; } if (sSwEagain && !sSwQ) { sSwEagain = 0; sEagainHits++; sSwPts[sSwQ++] = 100; return AVERROR(EAGAIN); } sSwPts[sSwQ++] = pkt->pts; return 0; }
static int avcodec_receive_frame(AVCodecContext*, AVFrame* f) { if (!sSwQ || (!sSwFlushing && sSwQ <= sSwDelay)) return (!sSwQ && sSwFlushing) ? AVERROR_EOF : AVERROR(EAGAIN); f->width = f->height = 64; f->format = AV_PIX_FMT_YUV420P; f->flags = 0; f->pts = f->best_effort_timestamp = sSwPts[0]; memmove(sSwPts, sSwPts + 1, (size_t)(--sSwQ) * sizeof(sSwPts[0])); return 0; }
#include "VideoOverlayIO.h"
#include "HwVideoDecoderLoader.h"
class AVCodecDecoder {
public:
    media_header fHeader; int64 fFrame; AVCodecContext* fCodecContext; uint8_t* fDecodedData; size_t fDecodedDataSizeInBytes;
    uint8_t* fConvertTarget; bool fConvertedToTarget; AVFrame* fRawDecodedPicture; AVPixelFormat fDecodedPixelFormat;
    color_space fOutputColorSpace; int32 fOutputWidth, fOutputHeight; size_t fChunkBufferSize; AVPacket* fTempPacket;
    HwVideoDecoderBridge* fHwVideo; renku_video_overlay_io* fHwOverlayIo; uint32 fHwScanoutToken;
    bool fHwSkippedCpuCopy, fHwInterlacedSeen, fHwFormatChangePending, fTempPacketRecorded;
    AVPacket** fHwGopPackets; size_t fHwGopCount, fHwGopBytes, fHwCurrGopStart, fHwReplayIndex;
    int64 fHwGopDecodedCount, fHwLastPts, fHwSoftwareSkipPts, fHwSoftwareSkipCount; bool fHwGopOverflow; uint8_t fDummy[4];
    AVCodecDecoder() { memset(this, 0, sizeof(*this)); fRawDecodedPicture = new AVFrame(); fTempPacket = new AVPacket(); fCodecContext = new AVCodecContext(); fOutputColorSpace = B_RGB32; fDecodedPixelFormat = AV_PIX_FMT_NONE; fHwLastPts = fHwSoftwareSkipPts = AV_NOPTS_VALUE; }
    ~AVCodecDecoder() { _PruneHwGop(fHwGopCount); free(fHwGopPackets); delete fHwVideo; delete fRawDecodedPicture; delete fTempPacket; delete fCodecContext; }
    void _ResetTempPacket() { fTempPacket->size = 0; fTempPacket->data = NULL; fTempPacketRecorded = false; }
    status_t _LoadNextChunkIfNeededAndAssignStartTime() {
        if (fTempPacket->size > 0) return B_OK;
        if (sIdx >= sEof) return B_LAST_BUFFER_ERROR;
        fDummy[0] = (uint8_t)sIdx; fTempPacket->data = fDummy; fTempPacket->size = 4; fTempPacket->flags = (sIdx % sKeyMod == 0) ? AV_PKT_FLAG_KEY : 0; fTempPacket->pts = fTempPacket->dts = (sIdx + 1) * 100; sIdx++; return B_OK;
    }
    status_t _HandleNewVideoFrameAndUpdateSystemState() {
        if (!fOutputWidth) { fOutputWidth = fRawDecodedPicture->width; fOutputHeight = fRawDecodedPicture->height; fDecodedPixelFormat = (AVPixelFormat)fRawDecodedPicture->format; }
        else if (fRawDecodedPicture->format != fDecodedPixelFormat) { if (!fHwFormatChangePending) return B_LAST_BUFFER_ERROR; fHwFormatChangePending = false; fDecodedPixelFormat = (AVPixelFormat)fRawDecodedPicture->format; }
        else fHwFormatChangePending = false;
        assert(fRawDecodedPicture->best_effort_timestamp == fRawDecodedPicture->pts);
        sOutPts[sHandled++] = fRawDecodedPicture->best_effort_timestamp; sFmt = fRawDecodedPicture->format; fHeader.size_used = 64 * 64 * 4; fDecodedData = fDummy; fConvertedToTarget = true; fFrame++; return B_OK;
    }
    void _ResetHwState(bool); void _PruneHwGop(size_t); void _RecordHwGopPacket(const AVPacket*); bool _ShouldSkipHwReplayFrame(); bool _DrainHwSwReplay(bool*); bool _ReplayHwGop(bool, bool*);
    status_t _FinishHwFrame(bool, bool, uint32, bool, bool*); status_t _DecodeHwVideoFrame(bool, bool*); status_t _DecodeNextVideoFrame(); status_t _FlushOneVideoFrameFromDecoderBuffer(); status_t _DecodeVideo(void*, int64*, media_header*, media_decode_info*);
};
'''

MAIN_CPP = r'''
static void run_seq(const char* mode, int n, int keyMod, int swDelay, int swEagain, bool expHwNull) {
    setenv("STUB_MODE", mode, 1); sIdx = sSwQ = sSwFlushing = sHandled = sEagainHits = 0; sEof = n; sKeyMod = keyMod; sSwDelay = swDelay; sSwEagain = swEagain;
    uint8_t out[64 * 64 * 4] = {}; int64 cnt = 0; media_header hdr = {};
    AVCodecDecoder d; d.fHwVideo = HwVideoDecoderBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0); assert(d.fHwVideo);
    for (int f = 0; f < n; f++) assert(d._DecodeVideo(out, &cnt, &hdr, NULL) == B_OK && cnt == 1);
    assert((d.fHwVideo == NULL) == expHwNull && sHandled == n && d._DecodeVideo(out, &cnt, &hdr, NULL) == B_LAST_BUFFER_ERROR);
    for (int f = 0; f < n; f++) assert(sOutPts[f] == (f + 1) * 100);
    if (swEagain) assert(sEagainHits == 1);
}
int main(int argc, char** argv) {
    if (argc > 1 && argv[1][0] == 'b') { assert(HwVideoDecoderBridge::Create(AV_CODEC_ID_H264, 1920, 1080, NULL, 0) == NULL); return 0; }
    uint8_t out[64 * 64 * 4] = {}; int64 cnt = 0; media_header hdr = {}; const uint32 kReq = RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT | RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY;
    run_seq("fail3", 4, 99, 0, 0, true); run_seq("delay2_fail", 8, 4, 0, 1, true); run_seq("delay2_flush", 6, 4, 2, 0, true);
    setenv("STUB_MODE", "interlaced", 1); sIdx = sHandled = 0; sEof = 3; sKeyMod = 99;
    { AVCodecDecoder d; d.fHwVideo = HwVideoDecoderBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0); renku_video_overlay_io io = {RENKU_VIDEO_OVERLAY_MAGIC, kReq, 0,0,0,0, 1, {42,0,0,0}}; media_decode_info inf = {&io, sizeof(io)};
      assert(d._DecodeVideo(out, &cnt, &hdr, &inf) == B_OK && io.in_release_count == 0 && d.fHwInterlacedSeen && !d.fHwSkippedCpuCopy && !d.fHwScanoutToken && sFmt == AV_PIX_FMT_NV12);
      assert(d._DecodeVideo(out, &cnt, &hdr, &inf) == B_OK && sFmt == AV_PIX_FMT_NV12); }
    setenv("STUB_MODE", "ok", 1); sIdx = sHandled = 0; sEof = 1;
    { AVCodecDecoder d; d.fHwVideo = HwVideoDecoderBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0);
      assert(d._DecodeVideo(out, &cnt, &hdr, NULL) == B_OK && d._DecodeVideo(out, &cnt, &hdr, NULL) == B_LAST_BUFFER_ERROR && d.fHwVideo);
      sIdx = 0; d.fHwVideo->Reset(); assert(d._DecodeVideo(out, &cnt, &hdr, NULL) == B_OK && sHandled == 2); }
    setenv("STUB_MODE", "fmtchg", 1); sIdx = sHandled = 0; sEof = 3;
    { AVCodecDecoder d; d.fHwVideo = HwVideoDecoderBridge::Create(AV_CODEC_ID_H264, 64, 64, NULL, 0); renku_video_overlay_io io = {RENKU_VIDEO_OVERLAY_MAGIC, kReq, 0,0,0,0, 0, {}}; media_decode_info inf = {&io, sizeof(io)};
      assert(d._DecodeVideo(out, &cnt, &hdr, &inf) == B_OK && io.out_scanout_token == 7U); int rb = 0, ra = 0; unsigned lr = 0; sscanf(d.fHwVideo->DriverName(), "rel=%d", &rb);
      assert(d._DecodeVideo(out, &cnt, &hdr, &inf) == B_LAST_BUFFER_ERROR && !d.fHwScanoutToken && !d.fHwSkippedCpuCopy && !io.out_scanout_token);
      sscanf(d.fHwVideo->DriverName(), "rel=%d,last=%u", &ra, &lr); assert(ra == rb + 1 && lr == 7U); }
    puts("hw_video_fallback_test: PASS"); return 0;
}
'''

SDEFS = '#pragma once\ntypedef int32_t status_t; typedef int64_t int64; typedef int32_t int32; typedef uint32_t uint32;\nenum { B_OK = 0, B_ERROR = -1, B_NO_INIT = -2, B_NO_MEMORY = -3, B_BAD_DATA = -4, B_LAST_BUFFER_ERROR = -5 };\n'
AVSTUB = '#define LIBAVUTIL_VERSION_MAJOR 59\n#include <stdint.h>\nenum AVCodecID { AV_CODEC_ID_H264 = 27 };\nstruct AVFrame { int format, width, height, flags; int64_t pts, best_effort_timestamp; uint8_t* data[4]; int linesize[4]; };\n'
with tempfile.TemporaryDirectory() as d:
    for fn, txt in [('avcodec.h', '/* host stub */\n'), ('SupportDefs.h', SDEFS), ('stub.c', STUB_C), ('host.cpp', '\n'.join([HOST_CPP, hw_src, dv_src, fl_src, MAIN_CPP])), ('loader.cpp', AVSTUB + '#include "HwVideoDecoderLoader.cpp"\n')]:
        (pathlib.Path(d) / fn).write_text(txt)
    pdir = pathlib.Path(d) / 'plugins'; pdir.mkdir()
    so, exe, ufile = str(pdir / '10_hw_video_stub.so'), f'{d}/host', pathlib.Path(d) / 'unloaded'
    subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror', '-I', d, '-I', str(MEDIA_INC), f'{d}/stub.c', '-o', so], check=True)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter', '-fsanitize=address,undefined', f'-DHW_VIDEO_DECODER_ADDONS_DIR="{pdir}"', '-I', d, '-I', str(INC), '-I', str(MEDIA_INC), f'{d}/host.cpp', f'{d}/loader.cpp', '-ldl', '-lpthread', '-o', exe], check=True)
    subprocess.run([exe, 'bad'], env=dict(os.environ, STUB_BAD_ABI='1'), check=True)
    subprocess.run([exe], env=dict(os.environ, STUB_UNLOAD_FILE=str(ufile)), check=True)
    assert ufile.read_text() == 'unloaded', 'plugin destructor did not run on registry teardown'
