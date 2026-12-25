#ifndef TEGRA234_VIDEO_H
#define TEGRA234_VIDEO_H

#include <stddef.h>
#include <stdint.h>
#include "OrinVideoABI.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Direct C API for Jetson AGX Orin Tegra234 NVDEC/NVENC acceleration.
 * Usable directly by FFmpeg/mpv/custom apps AND by OrinVideoToolbox.bundle.
 */

enum Tegra234VideoBackend {
    T234_BACKEND_AUTO = 0,  /* Try OrinNvdec IOUserClient, fallback to DRYRUN if unavailable */
    T234_BACKEND_HW   = 1,  /* Require real OrinNvdec/OrinNvenc IOUserClient */
    T234_BACKEND_MOCK = 2   /* Host unit test / dry-run cmdbuf verification */
};

typedef struct Tegra234DecoderCtx Tegra234DecoderCtx;

struct Tegra234DecodeConfig {
    uint32_t codec;          /* ORIN_VIDEO_CODEC_H264 or ORIN_VIDEO_CODEC_HEVC */
    uint32_t width;
    uint32_t height;
    uint32_t backend;        /* enum Tegra234VideoBackend */
    uint32_t output_linear;  /* 1 = untile NV12/P010 to linear pitch */
};

struct Tegra234DecodedFrame {
    uint32_t width;
    uint32_t height;
    uint32_t y_pitch;
    uint32_t uv_pitch;
    uint32_t iosurface_id;   /* Non-zero when backed by zero-copy IOSurface */
    uint32_t syncpt_fence;
    uint32_t gather_words;
    uint64_t pic_setup_bytes;
    uint32_t mbs_ok;         /* Read from hardware nvdec_status_s when HW backend */
    uint32_t mbs_err;
    uint32_t cycle_count;
    uint32_t error_status;
    uint32_t y_nonzero;      /* Untiled linear Y-plane stats when HW backend */
    uint32_t y_min;
    uint32_t y_max;
    uint32_t y_avg;
    int32_t  status;

    /* Phase 3 Step 2 stateless DPB / POC reorder / pool telemetry */
    uint32_t bit_depth;
    uint32_t curr_pic_idx;
    uint32_t active_refs;
    int32_t  poc;
    uint32_t display_ready_count;
    int32_t  display_poc;
    uint32_t pool_alloc_calls;
    uint32_t pool_reuse_hits;
};

int tegra234_video_query_caps(uint32_t backend, struct OrinVideoCaps *out_caps);
int tegra234_video_query_status(uint32_t backend, struct OrinVideoStatusResp *out_status);

Tegra234DecoderCtx *tegra234_decoder_create(const struct Tegra234DecodeConfig *cfg);
void tegra234_decoder_destroy(Tegra234DecoderCtx *ctx);

/* Configure avcC (H.264) or hvcC (HEVC) extradata for length-prefixed VideoToolbox/MP4 packets */
int tegra234_decoder_set_extradata(Tegra234DecoderCtx *ctx,
                                   const uint8_t *extradata,
                                   size_t extradata_len);

/* Submit an Access Unit in either Annex-B (nal_length_size == 0) or avcC/hvcC (1/2/3/4) */
int tegra234_decoder_submit_packet(Tegra234DecoderCtx *ctx,
                                   const uint8_t *bitstream,
                                   size_t bitstream_len,
                                   uint32_t nal_length_size,
                                   uint32_t target_iosurface_id,
                                   struct Tegra234DecodedFrame *out_frame);

/* Submit an Annex-B Access Unit (H.264 or HEVC) */
int tegra234_decoder_submit_annexb(Tegra234DecoderCtx *ctx,
                                   const uint8_t *bitstream,
                                   size_t bitstream_len,
                                   uint32_t target_iosurface_id,
                                   struct Tegra234DecodedFrame *out_frame);

/* Drain remaining DPB frames in ascending POC display order */
int tegra234_decoder_flush(Tegra234DecoderCtx *ctx,
                           int32_t *out_pocs,
                           uint32_t max_frames,
                           uint32_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* TEGRA234_VIDEO_H */
