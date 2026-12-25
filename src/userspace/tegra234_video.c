#include "tegra234_video.h"
#include "NvdecClc7b0.h"
#include "NvdecH264Core.h"
#include "NvdecHevcCore.h"

#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif

struct Tegra234DmaBufSlot {
    uint64_t handle;
    uint64_t iova;
    uint64_t size;
    uint64_t user_addr;
};

struct Tegra234DmaPool {
    struct Tegra234DmaBufSlot pic_setup;
    struct Tegra234DmaBufSlot bitstream;
    struct Tegra234DmaBufSlot slice_offsets;
    struct Tegra234DmaBufSlot coloc;
    struct Tegra234DmaBufSlot history;
    struct Tegra234DmaBufSlot status;
    struct Tegra234DmaBufSlot mbhist;
    struct Tegra234DmaBufSlot hevc_scaling;
    struct Tegra234DmaBufSlot hevc_tiles;
    struct Tegra234DmaBufSlot hevc_filter;
    struct Tegra234DmaBufSlot cmdbuf;
    struct Tegra234DmaBufSlot dpb_surfaces[NVDEC_MAX_DPB_SURFACES];

    uint32_t dpb_luma_bytes;
    uint32_t dpb_chroma_bytes;
    uint32_t alloc_calls;
    uint32_t reuse_hits;
    uint64_t next_mock_handle;
    uint64_t next_mock_iova;
};

struct Tegra234DecoderCtx {
    struct Tegra234DecodeConfig  cfg;
    struct OrinVideoCaps         caps;
    struct NvdecH264Core         h264;
    struct NvdecHevcCore         hevc;
    struct NvdecH264DecodeOutput h264_out;
    struct NvdecHevcDecodeOutput hevc_out;
    struct Tegra234DmaPool       pool;

    /* Persistent userspace scratch buffers (eliminates per-frame malloc/free) */
    uint8_t                     *packed_bs;
    size_t                       packed_bs_cap;
    uint8_t                     *untile_scratch;
    size_t                       untile_scratch_cap;

    uint32_t                     mock_fence;
    uint32_t                     hw_seq;
#if defined(__APPLE__)
    io_connect_t                 conn;
#endif
};

static void fill_mock_caps(struct OrinVideoCaps *caps) {
    memset(caps, 0, sizeof(*caps));
    caps->abi_version   = ORIN_VIDEO_ABI_VERSION;
    caps->engine_class  = ORIN_CLASS_NVC7B0_NVDEC;
    caps->host1x_class  = TEGRA234_HOST1X_CLASS_NVDEC;
    caps->codecs_mask   = ORIN_VIDEO_CODEC_H264 | ORIN_VIDEO_CODEC_HEVC |
                          ORIN_VIDEO_CODEC_VP9  | ORIN_VIDEO_CODEC_AV1;
    caps->max_width     = 8192u;
    caps->max_height    = 8192u;
    caps->max_bit_depth = 10u;
    caps->clock_khz     = 998400u;
    caps->stream_id     = TEGRA234_SID_NVDEC;
    caps->engine_ready  = 1u;
}

int tegra234_video_query_caps(uint32_t backend, struct OrinVideoCaps *out_caps) {
    if (!out_caps) {
        return -1;
    }
#if defined(__APPLE__)
    if (backend != T234_BACKEND_MOCK) {
        io_service_t svc = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(ORIN_VIDEO_SERVICE_NVDEC));
        if (svc != MACH_PORT_NULL) {
            io_connect_t conn = MACH_PORT_NULL;
            kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
            IOObjectRelease(svc);
            if (kr == KERN_SUCCESS && conn != MACH_PORT_NULL) {
                size_t sz = sizeof(*out_caps);
                kr = IOConnectCallStructMethod(conn, ORIN_VIDEO_SEL_GET_CAPS,
                                               NULL, 0, out_caps, &sz);
                IOServiceClose(conn);
                if (kr == KERN_SUCCESS && sz == sizeof(*out_caps)) {
                    return 0;
                }
            }
        }
        if (backend == T234_BACKEND_HW) {
            return -2;
        }
    }
#else
    if (backend == T234_BACKEND_HW) {
        return -2;
    }
#endif
    fill_mock_caps(out_caps);
    return 0;
}

int tegra234_video_query_status(uint32_t backend, struct OrinVideoStatusResp *out_status) {
    if (!out_status) {
        return -1;
    }
    memset(out_status, 0, sizeof(*out_status));
#if defined(__APPLE__)
    if (backend != T234_BACKEND_MOCK) {
        io_service_t svc = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(ORIN_VIDEO_SERVICE_NVDEC));
        if (svc != MACH_PORT_NULL) {
            io_connect_t conn = MACH_PORT_NULL;
            kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
            IOObjectRelease(svc);
            if (kr == KERN_SUCCESS && conn != MACH_PORT_NULL) {
                size_t sz = sizeof(*out_status);
                kr = IOConnectCallStructMethod(conn, ORIN_VIDEO_SEL_GET_STATUS,
                                               NULL, 0, out_status, &sz);
                IOServiceClose(conn);
                if (kr == KERN_SUCCESS && sz == sizeof(*out_status)) {
                    return 0;
                }
            }
        }
        if (backend == T234_BACKEND_HW) {
            return -2;
        }
    }
#else
    if (backend == T234_BACKEND_HW) {
        return -2;
    }
#endif
    out_status->booted = 1u;
    out_status->active = 1u;
    return 0;
}

#if defined(__APPLE__)
static int hw_alloc_buf(io_connect_t conn, uint64_t size, uint32_t flags,
                        struct OrinVideoAllocResp *out) {
    struct OrinVideoAllocReq req = { size, 256u, flags };
    size_t sz = sizeof(*out);
    memset(out, 0, sizeof(*out));
    kern_return_t kr = IOConnectCallStructMethod(conn, ORIN_VIDEO_SEL_ALLOC_BUFFER,
                                                 &req, sizeof(req), out, &sz);
    return (kr == KERN_SUCCESS && sz == sizeof(*out) && out->iova != 0ULL && out->user_addr != 0ULL) ? 0 : -1;
}

static void hw_free_buf(io_connect_t conn, uint64_t handle) {
    if (handle != 0ULL) {
        (void)IOConnectCallScalarMethod(conn, ORIN_VIDEO_SEL_FREE_BUFFER, &handle, 1, NULL, NULL);
    }
}
#endif

static void pool_release_slot(Tegra234DecoderCtx *ctx, struct Tegra234DmaBufSlot *slot) {
    if (!slot || slot->iova == 0ULL) {
        return;
    }
#if defined(__APPLE__)
    if (ctx->conn != MACH_PORT_NULL && slot->handle != 0ULL) {
        hw_free_buf(ctx->conn, slot->handle);
    }
#else
    (void)ctx;
#endif
    memset(slot, 0, sizeof(*slot));
}

static void pool_release_dpb_surfaces(Tegra234DecoderCtx *ctx) {
    for (uint32_t i = 0u; i < NVDEC_MAX_DPB_SURFACES; i++) {
        pool_release_slot(ctx, &ctx->pool.dpb_surfaces[i]);
    }
    ctx->pool.dpb_luma_bytes = 0u;
    ctx->pool.dpb_chroma_bytes = 0u;
}

static void pool_release_all(Tegra234DecoderCtx *ctx) {
    pool_release_dpb_surfaces(ctx);
    pool_release_slot(ctx, &ctx->pool.cmdbuf);
    pool_release_slot(ctx, &ctx->pool.hevc_filter);
    pool_release_slot(ctx, &ctx->pool.hevc_tiles);
    pool_release_slot(ctx, &ctx->pool.hevc_scaling);
    pool_release_slot(ctx, &ctx->pool.mbhist);
    pool_release_slot(ctx, &ctx->pool.status);
    pool_release_slot(ctx, &ctx->pool.history);
    pool_release_slot(ctx, &ctx->pool.coloc);
    pool_release_slot(ctx, &ctx->pool.slice_offsets);
    pool_release_slot(ctx, &ctx->pool.bitstream);
    pool_release_slot(ctx, &ctx->pool.pic_setup);
}

static int pool_ensure_slot(Tegra234DecoderCtx *ctx,
                            struct Tegra234DmaBufSlot *slot,
                            uint64_t min_size,
                            uint32_t flags) {
    if (min_size == 0ULL) {
        min_size = 4096ULL;
    }
    if (slot->iova != 0ULL && slot->size >= min_size) {
        ctx->pool.reuse_hits++;
        return 0;
    }
    pool_release_slot(ctx, slot);

    const uint64_t alloc_sz = (min_size + 4095ULL) & ~4095ULL;
#if defined(__APPLE__)
    if (ctx->conn != MACH_PORT_NULL) {
        struct OrinVideoAllocResp resp;
        if (hw_alloc_buf(ctx->conn, alloc_sz, flags | ORIN_BUF_FLAG_COHERENT, &resp) != 0) {
            return -1;
        }
        slot->handle = resp.handle;
        slot->iova = resp.iova;
        slot->size = resp.size ? resp.size : alloc_sz;
        slot->user_addr = resp.user_addr;
        memset((void *)(uintptr_t)slot->user_addr, 0, (size_t)slot->size);
        ctx->pool.alloc_calls++;
        return 0;
    }
#else
    (void)flags;
#endif
    /* Mock DMA allocator with deterministic 64 KiB-aligned 40-bit IOVAs */
    const uint64_t iova_span = (alloc_sz + 0xffffULL) & ~0xffffULL;
    slot->handle = ++ctx->pool.next_mock_handle;
    slot->iova = ctx->pool.next_mock_iova;
    slot->size = alloc_sz;
    slot->user_addr = 0ULL;
    ctx->pool.next_mock_iova += iova_span;
    ctx->pool.alloc_calls++;
    return 0;
}

static int ensure_host_scratch(uint8_t **buf, size_t *cap, size_t needed) {
    if (*buf && *cap >= needed) {
        return 0;
    }
    size_t new_cap = (*cap > 0u) ? *cap : 65536u;
    while (new_cap < needed) {
        new_cap *= 2u;
    }
    uint8_t *nb = (uint8_t *)realloc(*buf, new_cap);
    if (!nb) {
        return -1;
    }
    *buf = nb;
    *cap = new_cap;
    return 0;
}

Tegra234DecoderCtx *tegra234_decoder_create(const struct Tegra234DecodeConfig *cfg) {
    if (!cfg || (cfg->codec != ORIN_VIDEO_CODEC_H264 && cfg->codec != ORIN_VIDEO_CODEC_HEVC)) {
        return NULL;
    }
    struct Tegra234DecoderCtx *ctx = (struct Tegra234DecoderCtx *)calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->cfg = *cfg;
    nvdec_h264_core_init(&ctx->h264);
    nvdec_hevc_core_init(&ctx->hevc);
    ctx->pool.next_mock_iova = 0x100000000ULL;

    if (tegra234_video_query_caps(cfg->backend, &ctx->caps) != 0) {
        free(ctx);
        return NULL;
    }
#if defined(__APPLE__)
    if (cfg->backend != T234_BACKEND_MOCK) {
        io_service_t svc = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(ORIN_VIDEO_SERVICE_NVDEC));
        if (svc != MACH_PORT_NULL) {
            (void)IOServiceOpen(svc, mach_task_self(), 0, &ctx->conn);
            IOObjectRelease(svc);
        }
        if (cfg->backend == T234_BACKEND_HW && ctx->conn == MACH_PORT_NULL) {
            free(ctx);
            return NULL;
        }
    }
#endif
    return ctx;
}

void tegra234_decoder_destroy(Tegra234DecoderCtx *ctx) {
    if (!ctx) {
        return;
    }
    pool_release_all(ctx);
    free(ctx->packed_bs);
    free(ctx->untile_scratch);
#if defined(__APPLE__)
    if (ctx->conn != MACH_PORT_NULL) {
        IOServiceClose(ctx->conn);
    }
#endif
    free(ctx);
}

int tegra234_decoder_set_extradata(Tegra234DecoderCtx *ctx,
                                   const uint8_t *extradata,
                                   size_t extradata_len) {
    if (!ctx || !extradata || extradata_len == 0u) {
        return -1;
    }
    if (ctx->cfg.codec == ORIN_VIDEO_CODEC_H264) {
        return nvdec_h264_core_parse_avcc(&ctx->h264, extradata, extradata_len);
    }
    if (ctx->cfg.codec == ORIN_VIDEO_CODEC_HEVC) {
        return nvdec_hevc_core_parse_hvcc(&ctx->hevc, extradata, extradata_len);
    }
    return -2;
}

int tegra234_decoder_flush(Tegra234DecoderCtx *ctx,
                           int32_t *out_pocs,
                           uint32_t max_frames,
                           uint32_t *out_count) {
    if (!ctx || !out_count || (max_frames > 0u && !out_pocs)) {
        return -1;
    }
    *out_count = 0u;
    if (ctx->cfg.codec == ORIN_VIDEO_CODEC_H264) {
        struct NvdecH264DisplayFrame frames[NVDEC_H264_DPB_SLOTS];
        uint32_t cap = (max_frames < NVDEC_H264_DPB_SLOTS) ? max_frames : NVDEC_H264_DPB_SLOTS;
        uint32_t cnt = 0u;
        int rc = nvdec_h264_core_flush(&ctx->h264, frames, cap, &cnt);
        if (rc != 0) return rc;
        for (uint32_t i = 0u; i < cnt; i++) {
            out_pocs[i] = frames[i].poc;
        }
        *out_count = cnt;
        return 0;
    }
    if (ctx->cfg.codec == ORIN_VIDEO_CODEC_HEVC) {
        struct NvdecHevcDisplayFrame frames[NVDEC_HEVC_DPB_SLOTS];
        uint32_t cap = (max_frames < NVDEC_HEVC_DPB_SLOTS) ? max_frames : NVDEC_HEVC_DPB_SLOTS;
        uint32_t cnt = 0u;
        int rc = nvdec_hevc_core_flush(&ctx->hevc, frames, cap, &cnt);
        if (rc != 0) return rc;
        for (uint32_t i = 0u; i < cnt; i++) {
            out_pocs[i] = frames[i].poc;
        }
        *out_count = cnt;
        return 0;
    }
    return -2;
}

int tegra234_decoder_submit_packet(Tegra234DecoderCtx *ctx,
                                   const uint8_t *bitstream,
                                   size_t bitstream_len,
                                   uint32_t nal_length_size,
                                   uint32_t target_iosurface_id,
                                   struct Tegra234DecodedFrame *out_frame) {
    if (!ctx || !bitstream || bitstream_len == 0u || !out_frame) {
        return -1;
    }
    memset(out_frame, 0, sizeof(*out_frame));

    if (ensure_host_scratch(&ctx->packed_bs, &ctx->packed_bs_cap, bitstream_len + 256u) != 0) {
        out_frame->status = -11;
        return -11;
    }

    uint32_t slice_offsets[65];
    uint8_t pic_blob[1024];
    size_t pic_bytes = 0u;
    size_t packed_len = 0u;
    uint32_t slice_cnt = 0u;
    (void)slice_offsets;
    (void)packed_len;
    (void)slice_cnt;

    uint32_t c7b0_codec = 0u;
    uint32_t width = 0u, height = 0u, bit_depth = 8u;
    uint32_t pitch_y = 0u, pitch_uv = 0u, gob_log2 = 0u;
    uint32_t curr_slot = 0u, active_refs = 0u;
    int32_t curr_poc = 0, disp_poc = 0;
    uint32_t disp_cnt = 0u;
    uint8_t active_slot_mask[NVDEC_MAX_DPB_SURFACES];
    memset(active_slot_mask, 0, sizeof(active_slot_mask));

    uint64_t coloc_sz = 65536ULL;
    uint64_t hist_sz = 262144ULL;
    uint64_t mbh_sz = 65536ULL;
    uint64_t hevc_filter_sz = 0ULL;
    uint32_t hevc_sao_off = 0u;

    if (ctx->cfg.codec == ORIN_VIDEO_CODEC_H264) {
        int rc = nvdec_h264_core_decode_au(&ctx->h264, bitstream, bitstream_len, nal_length_size,
                                           ctx->packed_bs, ctx->packed_bs_cap,
                                           slice_offsets, 65u, &ctx->h264_out);
        if (rc != 0) {
            out_frame->status = rc;
            return rc;
        }
        const struct NvdecH264PicParams *pp = &ctx->h264_out.pic_params;
        pic_bytes = nvdec_h264_pack_picparams(pp, pic_blob, sizeof(pic_blob));
        if (pic_bytes == 0u) {
            out_frame->status = -11;
            return -11;
        }

        c7b0_codec = NVC7B0_CTRL_CODEC_H264;
        packed_len = ctx->h264_out.packed_bitstream_len;
        slice_cnt = ctx->h264_out.slice_count;
        width = pp->width;
        height = pp->height;
        bit_depth = 8u;
        pitch_y = pp->pitch_luma;
        pitch_uv = pp->pitch_chroma;
        gob_log2 = pp->gob_height_log2;
        curr_slot = ctx->h264_out.curr_pic_idx;
        active_refs = ctx->h264_out.active_ref_count;
        curr_poc = ctx->h264_out.curr_poc;
        disp_cnt = ctx->h264_out.display_count;
        disp_poc = disp_cnt ? ctx->h264_out.display_frames[0].poc : curr_poc;

        active_slot_mask[curr_slot] = 1u;
        for (uint32_t i = 0u; i < 16u; i++) {
            if (!pp->dpb[i].not_existing && pp->dpb[i].state != 0u &&
                pp->dpb[i].index < NVDEC_MAX_DPB_SURFACES) {
                active_slot_mask[pp->dpb[i].index] = 1u;
            }
        }

        uint64_t per_pic_coloc = NVDEC_ALIGN_256(((width + 15u) / 16u) * ((height + 15u) / 16u) * 64u);
        coloc_sz = per_pic_coloc * NVDEC_MAX_DPB_SURFACES + 4096ULL;
        if (coloc_sz < 65536ULL) coloc_sz = 65536ULL;
        hist_sz = pp->hist_buffer_size ? (uint64_t)pp->hist_buffer_size : 262144ULL;
        mbh_sz = NVDEC_ALIGN_256(pp->mbhist_buffer_size + 4096u);
        if (mbh_sz < 65536ULL) mbh_sz = 65536ULL;
    } else if (ctx->cfg.codec == ORIN_VIDEO_CODEC_HEVC) {
        int rc = nvdec_hevc_core_decode_au(&ctx->hevc, bitstream, bitstream_len, nal_length_size,
                                           ctx->packed_bs, ctx->packed_bs_cap,
                                           slice_offsets, 65u, &ctx->hevc_out);
        if (rc != 0) {
            out_frame->status = rc;
            return rc;
        }
        const struct NvdecHevcPicParams *pp = &ctx->hevc_out.pic_params;
        pic_bytes = nvdec_hevc_pack_picparams(pp, pic_blob, sizeof(pic_blob));
        if (pic_bytes == 0u) {
            out_frame->status = -11;
            return -11;
        }

        c7b0_codec = NVC7B0_CTRL_CODEC_HEVC;
        packed_len = ctx->hevc_out.packed_bitstream_len;
        slice_cnt = ctx->hevc_out.slice_count;
        width = ctx->hevc_out.display_width;
        height = ctx->hevc_out.display_height;
        bit_depth = ctx->hevc_out.bit_depth;
        pitch_y = pp->pitch_luma;
        pitch_uv = pp->pitch_chroma;
        gob_log2 = pp->gob_height_log2;
        curr_slot = ctx->hevc_out.curr_pic_idx;
        active_refs = ctx->hevc_out.active_ref_count;
        curr_poc = ctx->hevc_out.curr_poc;
        disp_cnt = ctx->hevc_out.display_count;
        disp_poc = disp_cnt ? ctx->hevc_out.display_frames[0].poc : curr_poc;

        active_slot_mask[curr_slot] = 1u;
        for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
            if (ctx->hevc.dpb[i].used_for_reference) {
                active_slot_mask[i] = 1u;
            }
        }

        coloc_sz = (uint64_t)pp->colmv_buf_size_bytes * NVDEC_HEVC_MAX_DPB_SURFACES + 4096ULL;
        if (coloc_sz < 65536ULL) coloc_sz = 65536ULL;
        hevc_filter_sz = pp->filter_buf_total_bytes;
        hevc_sao_off = pp->sao_buf_offset_bytes;
    } else {
        out_frame->status = -10;
        return -10;
    }

    const uint32_t coded_h = (ctx->cfg.codec == ORIN_VIDEO_CODEC_HEVC)
        ? (uint32_t)ctx->hevc_out.pic_params.pic_height_in_luma_samples
        : height;
    const uint32_t luma_bytes = nvdec_bl_surface_size(pitch_y, coded_h, gob_log2);
    const uint32_t chroma_bytes = nvdec_bl_surface_size(pitch_uv, (coded_h + 1u) / 2u, gob_log2);
    const uint64_t surf_sz = (uint64_t)NVDEC_ALIGN_256(luma_bytes) + (uint64_t)NVDEC_ALIGN_256(chroma_bytes);

    if ((ctx->pool.dpb_luma_bytes != 0u && ctx->pool.dpb_luma_bytes != luma_bytes) ||
        (ctx->pool.dpb_chroma_bytes != 0u && ctx->pool.dpb_chroma_bytes != chroma_bytes)) {
        pool_release_dpb_surfaces(ctx);
    }
    ctx->pool.dpb_luma_bytes = luma_bytes;
    ctx->pool.dpb_chroma_bytes = chroma_bytes;

    uint64_t bs_min = (packed_len + 4096u > 262144u) ? (uint64_t)(packed_len + 4096u) : 262144ULL;
    int pool_err =
        pool_ensure_slot(ctx, &ctx->pool.pic_setup,     4096ULL, ORIN_BUF_FLAG_PIC_SETUP) ||
        pool_ensure_slot(ctx, &ctx->pool.bitstream,     bs_min,  ORIN_BUF_FLAG_BITSTREAM) ||
        pool_ensure_slot(ctx, &ctx->pool.slice_offsets, 4096ULL, ORIN_BUF_FLAG_SCRATCH)   ||
        pool_ensure_slot(ctx, &ctx->pool.coloc,         coloc_sz, ORIN_BUF_FLAG_COLOC)    ||
        pool_ensure_slot(ctx, &ctx->pool.history,       hist_sz, ORIN_BUF_FLAG_SCRATCH)   ||
        pool_ensure_slot(ctx, &ctx->pool.status,        4096ULL, ORIN_BUF_FLAG_SCRATCH)   ||
        pool_ensure_slot(ctx, &ctx->pool.cmdbuf,        4096ULL, ORIN_BUF_FLAG_CMDBUF);

    if (!pool_err && c7b0_codec == NVC7B0_CTRL_CODEC_H264) {
        pool_err = pool_ensure_slot(ctx, &ctx->pool.mbhist, mbh_sz, ORIN_BUF_FLAG_SCRATCH);
    } else if (!pool_err && c7b0_codec == NVC7B0_CTRL_CODEC_HEVC) {
        pool_err =
            pool_ensure_slot(ctx, &ctx->pool.hevc_scaling, NVDEC_HEVC_SCALING_LIST_SIZE, ORIN_BUF_FLAG_SCRATCH) ||
            pool_ensure_slot(ctx, &ctx->pool.hevc_tiles,   NVDEC_HEVC_TILE_SIZES_SIZE,   ORIN_BUF_FLAG_SCRATCH) ||
            pool_ensure_slot(ctx, &ctx->pool.hevc_filter,  hevc_filter_sz,               ORIN_BUF_FLAG_SCRATCH);
    }

    for (uint32_t s = 0u; !pool_err && s < NVDEC_MAX_DPB_SURFACES; s++) {
        if (active_slot_mask[s]) {
            pool_err = pool_ensure_slot(ctx, &ctx->pool.dpb_surfaces[s], surf_sz, ORIN_BUF_FLAG_SURFACE_LUMA);
        }
    }
    if (pool_err) {
        out_frame->status = -20;
        return -20;
    }

    struct NvdecC7b0Job job;
    memset(&job, 0, sizeof(job));
    job.codec = c7b0_codec;
    job.picture_index = curr_slot;
    job.stream_id = TEGRA234_SID_NVDEC;
    job.syncpt_id = ctx->caps.syncpt_id;
    job.err_conceal = 1u;
    job.bufs.pic_setup_iova     = ctx->pool.pic_setup.iova;
    job.bufs.bitstream_iova     = ctx->pool.bitstream.iova;
    job.bufs.slice_offsets_iova = ctx->pool.slice_offsets.iova;
    job.bufs.coloc_iova         = ctx->pool.coloc.iova;
    job.bufs.history_iova       = ctx->pool.history.iova;
    job.bufs.status_iova        = ctx->pool.status.iova;
    job.bufs.semaphore_iova     = ctx->pool.status.iova + 256ULL;

    if (c7b0_codec == NVC7B0_CTRL_CODEC_H264) {
        job.bufs.mbhist_iova = ctx->pool.mbhist.iova;
    } else {
        job.bufs.hevc_scaling_iova    = ctx->pool.hevc_scaling.iova;
        job.bufs.hevc_tile_sizes_iova = ctx->pool.hevc_tiles.iova;
        job.bufs.hevc_filter_iova     = ctx->pool.hevc_filter.iova;
        job.bufs.hevc_sao_iova        = ctx->pool.hevc_filter.iova + (uint64_t)hevc_sao_off;
    }

    for (uint32_t s = 0u; s < NVDEC_MAX_DPB_SURFACES; s++) {
        if (ctx->pool.dpb_surfaces[s].iova != 0ULL) {
            job.bufs.dpb_luma_iova[s]   = ctx->pool.dpb_surfaces[s].iova;
            job.bufs.dpb_chroma_iova[s] = ctx->pool.dpb_surfaces[s].iova + NVDEC_ALIGN_256(luma_bytes);
        }
    }

    uint32_t gather[256];
    uint32_t gather_words = 0u;
    uint32_t fence = 0u;

#if defined(__APPLE__)
    if (ctx->conn != MACH_PORT_NULL) {
        int hw_rc = 0;
        job.bufs.semaphore_payload = 0x5a5a0000u | ((++ctx->hw_seq) & 0xffffu);
        if (nvdec_c7b0_build_gather(&job, gather, 256u, &gather_words) != 0) {
            out_frame->status = -21;
            return -21;
        }

        memset((void *)(uintptr_t)ctx->pool.pic_setup.user_addr, 0, 4096u);
        memcpy((void *)(uintptr_t)ctx->pool.pic_setup.user_addr, pic_blob, pic_bytes);

        memcpy((void *)(uintptr_t)ctx->pool.bitstream.user_addr, ctx->packed_bs, packed_len);

        uint32_t *so = (uint32_t *)(uintptr_t)ctx->pool.slice_offsets.user_addr;
        memset(so, 0, 4096u);
        for (uint32_t i = 0u; i <= slice_cnt && i < 65u; i++) {
            so[i] = slice_offsets[i];
        }

        memset((void *)(uintptr_t)ctx->pool.status.user_addr, 0, 512u);

        if (c7b0_codec == NVC7B0_CTRL_CODEC_HEVC) {
            memcpy((void *)(uintptr_t)ctx->pool.hevc_scaling.user_addr,
                   ctx->hevc_out.scaling_list_blob, NVDEC_HEVC_SCALING_LIST_SIZE);
            memcpy((void *)(uintptr_t)ctx->pool.hevc_tiles.user_addr,
                   ctx->hevc_out.tile_sizes_blob, NVDEC_HEVC_TILE_SIZES_SIZE);
        }

        memcpy((void *)(uintptr_t)ctx->pool.cmdbuf.user_addr, gather, (size_t)gather_words * 4u);
        struct OrinVideoSubmitReq sreq = { ctx->pool.cmdbuf.handle, 0u, gather_words, 1u, 0u };
        struct OrinVideoSubmitResp sresp = {};
        size_t sz = sizeof(sresp);
        kern_return_t kr = IOConnectCallStructMethod(ctx->conn, ORIN_VIDEO_SEL_SUBMIT_GATHER,
                                                     &sreq, sizeof(sreq), &sresp, &sz);
        if (kr != KERN_SUCCESS) {
            hw_rc = -22;
        } else {
            fence = sresp.syncpt_fence;
            struct OrinVideoWaitReq wreq = { sresp.syncpt_id, fence, 1000u, 0u };
            kr = IOConnectCallStructMethod(ctx->conn, ORIN_VIDEO_SEL_WAIT_SYNCPT,
                                           &wreq, sizeof(wreq), NULL, NULL);
            if (kr != KERN_SUCCESS) {
                hw_rc = -23;
            }
            const uint32_t *st = (const uint32_t *)(uintptr_t)ctx->pool.status.user_addr;
            out_frame->mbs_ok       = st[0];
            out_frame->mbs_err      = st[1];
            out_frame->cycle_count  = st[2];
            out_frame->error_status = st[3];

            if (ctx->cfg.output_linear && ctx->pool.dpb_surfaces[curr_slot].user_addr != 0ULL) {
                const uint8_t *surf_base =
                    (const uint8_t *)(uintptr_t)ctx->pool.dpb_surfaces[curr_slot].user_addr;
                const uint8_t *surf_uv = surf_base + NVDEC_ALIGN_256(luma_bytes);
                if (bit_depth > 8u) {
                    size_t y_bytes = (size_t)width * height * 2u;
                    size_t uv_bytes = (size_t)((width + 1u) / 2u) * 2u * ((height + 1u) / 2u) * 2u;
                    if (ensure_host_scratch(&ctx->untile_scratch, &ctx->untile_scratch_cap, y_bytes + uv_bytes) == 0) {
                        uint16_t *lin_y = (uint16_t *)ctx->untile_scratch;
                        uint16_t *lin_uv = (uint16_t *)(ctx->untile_scratch + y_bytes);
                        if (nvdec_bl_untile_p010(surf_base, surf_uv, lin_y, lin_uv,
                                                 width, height, pitch_y, pitch_uv,
                                                 width * 2u, ((width + 1u) / 2u) * 4u,
                                                 gob_log2, 0u) == 0) {
                            size_t n_px = (size_t)width * height;
                            uint32_t nz = 0u, mn = 1023u, mx = 0u;
                            uint64_t sum = 0ULL;
                            for (size_t i = 0u; i < n_px; i++) {
                                uint32_t p = (uint32_t)(lin_y[i] >> 6);
                                if (p != 0u) nz++;
                                if (p < mn) mn = p;
                                if (p > mx) mx = p;
                                sum += p;
                            }
                            out_frame->y_nonzero = nz;
                            out_frame->y_min = mn;
                            out_frame->y_max = mx;
                            out_frame->y_avg = (uint32_t)(n_px ? (sum / n_px) : 0ULL);
                        }
                    }
                } else {
                    size_t y_bytes = (size_t)width * height;
                    size_t uv_bytes = (size_t)((width + 1u) / 2u) * 2u * ((height + 1u) / 2u);
                    if (ensure_host_scratch(&ctx->untile_scratch, &ctx->untile_scratch_cap, y_bytes + uv_bytes) == 0) {
                        uint8_t *lin_y = ctx->untile_scratch;
                        uint8_t *lin_uv = ctx->untile_scratch + y_bytes;
                        if (nvdec_bl_untile_nv12(surf_base, surf_uv, lin_y, lin_uv,
                                                 width, height, pitch_y, pitch_uv,
                                                 width, ((width + 1u) / 2u) * 2u,
                                                 gob_log2) == 0) {
                            uint32_t nz = 0u, mn = 255u, mx = 0u;
                            uint64_t sum = 0ULL;
                            for (size_t i = 0u; i < y_bytes; i++) {
                                uint8_t p = lin_y[i];
                                if (p != 0u) nz++;
                                if (p < mn) mn = p;
                                if (p > mx) mx = p;
                                sum += p;
                            }
                            out_frame->y_nonzero = nz;
                            out_frame->y_min = mn;
                            out_frame->y_max = mx;
                            out_frame->y_avg = (uint32_t)(y_bytes ? (sum / y_bytes) : 0ULL);
                        }
                    }
                }
            }
        }

        out_frame->width = width;
        out_frame->height = height;
        out_frame->y_pitch = pitch_y;
        out_frame->uv_pitch = pitch_uv;
        out_frame->iosurface_id = target_iosurface_id;
        out_frame->syncpt_fence = fence;
        out_frame->gather_words = gather_words;
        out_frame->pic_setup_bytes = pic_bytes;
        out_frame->bit_depth = bit_depth;
        out_frame->curr_pic_idx = curr_slot;
        out_frame->active_refs = active_refs;
        out_frame->poc = curr_poc;
        out_frame->display_ready_count = disp_cnt;
        out_frame->display_poc = disp_poc;
        out_frame->pool_alloc_calls = ctx->pool.alloc_calls;
        out_frame->pool_reuse_hits = ctx->pool.reuse_hits;
        out_frame->status = hw_rc;
        return hw_rc;
    }
#endif

    /* Mock / dry-run path for host verification */
    job.bufs.semaphore_payload = 0x5a5a0000u | ((ctx->mock_fence + 1u) & 0xffffu);
    if (nvdec_c7b0_build_gather(&job, gather, 256u, &gather_words) != 0) {
        out_frame->status = -12;
        return -12;
    }

    fence = ++ctx->mock_fence;
    out_frame->width = width;
    out_frame->height = height;
    out_frame->y_pitch = pitch_y;
    out_frame->uv_pitch = pitch_uv;
    out_frame->iosurface_id = target_iosurface_id;
    out_frame->syncpt_fence = fence;
    out_frame->gather_words = gather_words;
    out_frame->pic_setup_bytes = pic_bytes;
    out_frame->bit_depth = bit_depth;
    out_frame->curr_pic_idx = curr_slot;
    out_frame->active_refs = active_refs;
    out_frame->poc = curr_poc;
    out_frame->display_ready_count = disp_cnt;
    out_frame->display_poc = disp_poc;
    out_frame->pool_alloc_calls = ctx->pool.alloc_calls;
    out_frame->pool_reuse_hits = ctx->pool.reuse_hits;
    out_frame->status = 0;
    return 0;
}

int tegra234_decoder_submit_annexb(Tegra234DecoderCtx *ctx,
                                   const uint8_t *bitstream,
                                   size_t bitstream_len,
                                   uint32_t target_iosurface_id,
                                   struct Tegra234DecodedFrame *out_frame) {
    return tegra234_decoder_submit_packet(ctx, bitstream, bitstream_len,
                                          0u, target_iosurface_id, out_frame);
}
