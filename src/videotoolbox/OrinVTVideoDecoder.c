/*
 * OrinVTVideoDecoder.c - macOS VideoToolbox plug-in bridge for Tegra234 NVDEC.
 *
 * Implements:
 *   1. CMClassImplementations factory entry points matching Info.plist:
 *        - OrinNVDECH264DecoderCreateInstance
 *        - OrinNVDECHEVCDecoderCreateInstance
 *   2. Explicit runtime registration helper via VTRegisterVideoDecoderWithInfo
 *      (for non-XPC in-process apps and automated tests).
 *
 * Backing decode engine: libtegra234video (OrinNvdec IOUserClient -> NVC7B0).
 */

#include "tegra234_video.h"

#include <stddef.h>
#include <stdint.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>

extern OSStatus VTRegisterVideoDecoderWithInfo(CMVideoCodecType codecType,
                                               CFDictionaryRef info,
                                               void *factoryFunc);

OSStatus OrinNVDECH264DecoderCreateInstance(CFAllocatorRef allocator,
                                            void *session,
                                            void *codecInfo,
                                            void **decoderOut) {
    (void)allocator;
    (void)session;
    (void)codecInfo;
    if (!decoderOut) {
        return -50; /* paramErr */
    }
    struct Tegra234DecodeConfig cfg = { ORIN_VIDEO_CODEC_H264, 0u, 0u, T234_BACKEND_HW, 1u };
    Tegra234DecoderCtx *ctx = tegra234_decoder_create(&cfg);
    if (!ctx) {
        return -12906; /* kVTVideoDecoderNotAvailableNowErr */
    }
    *decoderOut = ctx;
    return noErr;
}

OSStatus OrinNVDECHEVCDecoderCreateInstance(CFAllocatorRef allocator,
                                            void *session,
                                            void *codecInfo,
                                            void **decoderOut) {
    (void)allocator;
    (void)session;
    (void)codecInfo;
    if (!decoderOut) {
        return -50;
    }
    struct Tegra234DecodeConfig cfg = { ORIN_VIDEO_CODEC_HEVC, 0u, 0u, T234_BACKEND_HW, 1u };
    Tegra234DecoderCtx *ctx = tegra234_decoder_create(&cfg);
    if (!ctx) {
        return -12906;
    }
    *decoderOut = ctx;
    return noErr;
}

OSStatus OrinVTRegisterNVDECDecoders(void) {
    struct OrinVideoCaps caps;
    if (tegra234_video_query_caps(T234_BACKEND_HW, &caps) != 0 || !caps.engine_ready) {
        return -12906;
    }
    /* Prefer hw registration; VTRating=400 outranks AppleH264SW (200) */
    const void *keys[] = {
        CFSTR("VTIsHardwareAccelerated"),
        CFSTR("VTRating"),
        CFSTR("DecoderID"),
        CFSTR("DisplayName"),
    };
    int32_t rating = 400;
    CFNumberRef ratingNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);
    const void *vals[] = {
        kCFBooleanTrue,
        ratingNum,
        CFSTR("org.unixnu.videotoolbox.videodecoder.nvdec.h264"),
        CFSTR("Orin NVDEC Video Decoder (H.264)"),
    };
    CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 4,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    OSStatus err = VTRegisterVideoDecoderWithInfo(kCMVideoCodecType_H264, info,
                                                  (void *)OrinNVDECH264DecoderCreateInstance);
    CFRelease(info);
    CFRelease(ratingNum);
    return err;
}

#else

int orin_vt_plugin_stub(void) {
    return 0;
}

#endif /* __APPLE__ */
