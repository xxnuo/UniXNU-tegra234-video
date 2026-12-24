#include "tegra234_video.h"
#include "h264_annexb.h"
#include "NvdecClc7b0.h"

#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif

struct Tegra234DecoderCtx {
    struct Tegra234DecodeConfig cfg;
    struct H264ParserState      h264;
    struct OrinVideoCaps        caps;
    uint32_t                    mock_fence;
#if defined(__APPLE__)
    io_connect_t                conn;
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

Tegra234DecoderCtx *tegra234_decoder_create(const struct Tegra234DecodeConfig *cfg) {
    if (!cfg) {
        return NULL;
    }
    struct Tegra234DecoderCtx *ctx = (struct Tegra234DecoderCtx *)calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->cfg = *cfg;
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
#if defined(__APPLE__)
    if (ctx->conn != MACH_PORT_NULL) {
        IOServiceClose(ctx->conn);
    }
#endif
    free(ctx);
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

int tegra234_decoder_submit_annexb(Tegra234DecoderCtx *ctx,
                                   const uint8_t *bitstream,
                                   size_t bitstream_len,
                                   uint32_t target_iosurface_id,
                                   struct Tegra234DecodedFrame *out_frame) {
    if (!ctx || !bitstream || bitstream_len == 0u || !out_frame) {
        return -1;
    }
    memset(out_frame, 0, sizeof(*out_frame));

    struct NvdecH264PicParams pic;
    if (ctx->cfg.codec == ORIN_VIDEO_CODEC_H264) {
        int rc = h264_parse_access_unit(&ctx->h264, bitstream, bitstream_len, &pic);
        if (rc != 0) {
            out_frame->status = rc;
            return rc;
        }
    } else {
        out_frame->status = -10;
        return -10;
    }

    const uint32_t luma_bytes = nvdec_bl_surface_size(pic.pitch_luma, pic.height, pic.gob_height_log2);
    const uint32_t chroma_bytes = nvdec_bl_surface_size(pic.pitch_chroma, (pic.height + 1u) / 2u, pic.gob_height_log2);
    /* SET_PICTURE_LUMA_OFFSET / CHROMA_OFFSET already point to each plane base */
    pic.luma_frame_offset = 0u;
    pic.chroma_frame_offset = 0u;

    /* Pack only H.264 slice NALUs with 3-byte start codes (00 00 01) + trailing EOS (00 00 01 0b) */
    uint8_t *packed_bs = (uint8_t *)malloc(bitstream_len + 64u);
    if (!packed_bs) {
        out_frame->status = -11;
        return -11;
    }
    size_t packed_len = 0u;
    uint32_t packed_slice_offs[H264_MAX_NALUS_PER_AU + 1u];
    uint32_t packed_slice_cnt = 0u;
    struct H264Nalu nalus[H264_MAX_NALUS_PER_AU];
    size_t n_nalus = h264_split_annexb(bitstream, bitstream_len, nalus, H264_MAX_NALUS_PER_AU);
    for (size_t i = 0u; i < n_nalus; i++) {
        uint8_t nt = nalus[i].nal_unit_type;
        if ((nt == 1u || nt == 5u) && packed_slice_cnt < H264_MAX_NALUS_PER_AU) {
            packed_slice_offs[packed_slice_cnt++] = (uint32_t)packed_len;
            packed_bs[packed_len++] = 0x00u;
            packed_bs[packed_len++] = 0x00u;
            packed_bs[packed_len++] = 0x01u;
            memcpy(packed_bs + packed_len, nalus[i].data, nalus[i].size);
            packed_len += nalus[i].size;
        }
    }
    /* Append 16-byte H.264 EOS sequence (00 00 01 0b x2 + zero pad to 16B) and
     * include it inside both stream_len and slice_offsets[slice_count] so VLD
     * never runs off the end of the final MB while prefetching. */
    static const uint8_t kH264Eos16[16] = {
        0x00u, 0x00u, 0x01u, 0x0bu, 0x00u, 0x00u, 0x01u, 0x0bu,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    memcpy(packed_bs + packed_len, kH264Eos16, sizeof(kH264Eos16));
    packed_len += sizeof(kH264Eos16);
    while ((packed_len & 15u) != 0u) {
        packed_bs[packed_len++] = 0x00u;
    }
    packed_slice_offs[packed_slice_cnt] = (uint32_t)packed_len;
    (void)packed_slice_offs;
    if (packed_slice_cnt > 0u) {
        pic.stream_len = (uint32_t)packed_len;
        pic.slice_count = packed_slice_cnt;
        pic.explicit_eos = 1u;
    }

    uint8_t pic_blob[1024];
    size_t pic_bytes = nvdec_h264_pack_picparams(&pic, pic_blob, sizeof(pic_blob));
    if (pic_bytes == 0u) {
        free(packed_bs);
        out_frame->status = -11;
        return -11;
    }

    uint32_t gather[256];
    uint32_t gather_words = 0u;
    uint32_t fence = 0u;

#if defined(__APPLE__)
    if (ctx->conn != MACH_PORT_NULL) {
        /* Real hardware path: allocate real 40-bit DMA buffers with zero mock IOVAs */
        struct OrinVideoAllocResp b_pic = {}, b_bs = {}, b_slice = {}, b_coloc = {};
        struct OrinVideoAllocResp b_hist = {}, b_stat = {}, b_mbh = {}, b_surf = {}, b_cmd = {};
        uint64_t bs_sz = NVDEC_ALIGN_256((uint32_t)packed_len + 256u);
        uint64_t slice_sz = 4096ULL;
        uint64_t coloc_sz = NVDEC_ALIGN_256(((pic.width + 15u) / 16u) * ((pic.height + 15u) / 16u) * 64u + 4096u);
        if (coloc_sz < 65536ULL) coloc_sz = 65536ULL;
        uint64_t hist_sz = pic.hist_buffer_size ? (uint64_t)pic.hist_buffer_size : 262144ULL;
        uint64_t stat_sz = 4096ULL;
        uint64_t mbh_sz = NVDEC_ALIGN_256(pic.mbhist_buffer_size + 4096u);
        if (mbh_sz < 65536ULL) mbh_sz = 65536ULL;
        uint64_t surf_sz = NVDEC_ALIGN_256(luma_bytes) + NVDEC_ALIGN_256(chroma_bytes);
        uint64_t cmd_sz = 4096ULL;

        int alloc_err =
            hw_alloc_buf(ctx->conn, 4096ULL, ORIN_BUF_FLAG_PIC_SETUP | ORIN_BUF_FLAG_COHERENT, &b_pic) ||
            hw_alloc_buf(ctx->conn, bs_sz,   ORIN_BUF_FLAG_BITSTREAM | ORIN_BUF_FLAG_COHERENT, &b_bs) ||
            hw_alloc_buf(ctx->conn, slice_sz, ORIN_BUF_FLAG_SCRATCH  | ORIN_BUF_FLAG_COHERENT, &b_slice) ||
            hw_alloc_buf(ctx->conn, coloc_sz, ORIN_BUF_FLAG_COLOC    | ORIN_BUF_FLAG_COHERENT, &b_coloc) ||
            hw_alloc_buf(ctx->conn, hist_sz,  ORIN_BUF_FLAG_SCRATCH  | ORIN_BUF_FLAG_COHERENT, &b_hist) ||
            hw_alloc_buf(ctx->conn, stat_sz,  ORIN_BUF_FLAG_SCRATCH  | ORIN_BUF_FLAG_COHERENT, &b_stat) ||
            hw_alloc_buf(ctx->conn, mbh_sz,   ORIN_BUF_FLAG_SCRATCH  | ORIN_BUF_FLAG_COHERENT, &b_mbh) ||
            hw_alloc_buf(ctx->conn, surf_sz,  ORIN_BUF_FLAG_SURFACE_LUMA | ORIN_BUF_FLAG_COHERENT, &b_surf) ||
            hw_alloc_buf(ctx->conn, cmd_sz,   ORIN_BUF_FLAG_CMDBUF   | ORIN_BUF_FLAG_COHERENT, &b_cmd);

        int hw_rc = alloc_err ? -20 : 0;
        if (!alloc_err) {
            memset((void *)(uintptr_t)b_pic.user_addr, 0, 4096u);
            memcpy((void *)(uintptr_t)b_pic.user_addr, pic_blob, pic_bytes);

            memset((void *)(uintptr_t)b_bs.user_addr, 0, (size_t)bs_sz);
            if (packed_slice_cnt > 0u) {
                memcpy((void *)(uintptr_t)b_bs.user_addr, packed_bs, packed_len);
            } else {
                memcpy((void *)(uintptr_t)b_bs.user_addr, bitstream, bitstream_len);
            }

            uint32_t *so = (uint32_t *)(uintptr_t)b_slice.user_addr;
            memset(so, 0, (size_t)slice_sz);
            if (packed_slice_cnt > 0u) {
                for (uint32_t i = 0u; i <= packed_slice_cnt; i++) {
                    so[i] = packed_slice_offs[i];
                }
            } else {
                for (uint32_t i = 0u; i < ctx->h264.slice_count; i++) {
                    so[i] = ctx->h264.slice_offsets[i];
                }
                so[ctx->h264.slice_count] = (uint32_t)bitstream_len;
            }

            memset((void *)(uintptr_t)b_coloc.user_addr, 0, (size_t)coloc_sz);
            memset((void *)(uintptr_t)b_hist.user_addr, 0, (size_t)hist_sz);
            memset((void *)(uintptr_t)b_stat.user_addr, 0, (size_t)stat_sz);
            memset((void *)(uintptr_t)b_mbh.user_addr, 0, (size_t)mbh_sz);
            memset((void *)(uintptr_t)b_surf.user_addr, 0, (size_t)surf_sz);

            struct NvdecC7b0Job job;
            memset(&job, 0, sizeof(job));
            job.codec = NVC7B0_CTRL_CODEC_H264;
            job.picture_index = 0u;
            job.stream_id = TEGRA234_SID_NVDEC;
            job.syncpt_id = ctx->caps.syncpt_id;
            job.err_conceal = 1u;
            job.bufs.pic_setup_iova     = b_pic.iova;
            job.bufs.bitstream_iova     = b_bs.iova;
            job.bufs.slice_offsets_iova = b_slice.iova;
            job.bufs.coloc_iova         = b_coloc.iova;
            job.bufs.history_iova       = b_hist.iova;
            job.bufs.status_iova        = b_stat.iova;
            job.bufs.mbhist_iova        = b_mbh.iova;
            job.bufs.dpb_luma_iova[0]   = b_surf.iova;
            job.bufs.dpb_chroma_iova[0] = b_surf.iova + NVDEC_ALIGN_256(luma_bytes);
            /* Omit SET_DISPLAY_BUF_* when enableTFOutput=0 */

            if (nvdec_c7b0_build_gather(&job, gather, 256u, &gather_words) != 0) {
                hw_rc = -21;
            } else {
                memcpy((void *)(uintptr_t)b_cmd.user_addr, gather, (size_t)gather_words * 4u);
                struct OrinVideoSubmitReq sreq = { b_cmd.handle, 0u, gather_words, 1u, 0u };
                struct OrinVideoSubmitResp sresp = {};
                size_t sz = sizeof(sresp);
                kern_return_t kr = IOConnectCallStructMethod(
                    ctx->conn, ORIN_VIDEO_SEL_SUBMIT_GATHER,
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
                    const uint32_t *st = (const uint32_t *)(uintptr_t)b_stat.user_addr;
                    out_frame->mbs_ok       = st[0];
                    out_frame->mbs_err      = st[1];
                    out_frame->cycle_count  = st[2];
                    out_frame->error_status = st[3];

                    /* Untile Y plane and compute pixel sanity stats */
                    size_t lin_sz = (size_t)pic.width * pic.height;
                    uint8_t *lin_y = (uint8_t *)malloc(lin_sz);
                    if (lin_y) {
                        if (nvdec_bl_untile_plane((const uint8_t *)(uintptr_t)b_surf.user_addr,
                                                  lin_y, pic.width, pic.height,
                                                  pic.pitch_luma, pic.width,
                                                  pic.gob_height_log2) == 0) {
                            uint32_t nz = 0u, mn = 255u, mx = 0u;
                            uint64_t sum = 0ULL;
                            for (size_t i = 0u; i < lin_sz; i++) {
                                uint8_t p = lin_y[i];
                                if (p != 0u) nz++;
                                if (p < mn) mn = p;
                                if (p > mx) mx = p;
                                sum += p;
                            }
                            out_frame->y_nonzero = nz;
                            out_frame->y_min = mn;
                            out_frame->y_max = mx;
                            out_frame->y_avg = (uint32_t)(lin_sz ? (sum / lin_sz) : 0ULL);
                        }
                        free(lin_y);
                    }
                }
            }
        }

        hw_free_buf(ctx->conn, b_cmd.handle);
        hw_free_buf(ctx->conn, b_surf.handle);
        hw_free_buf(ctx->conn, b_mbh.handle);
        hw_free_buf(ctx->conn, b_stat.handle);
        hw_free_buf(ctx->conn, b_hist.handle);
        hw_free_buf(ctx->conn, b_coloc.handle);
        hw_free_buf(ctx->conn, b_slice.handle);
        hw_free_buf(ctx->conn, b_bs.handle);
        hw_free_buf(ctx->conn, b_pic.handle);

        free(packed_bs);
        out_frame->width = pic.width;
        out_frame->height = pic.height;
        out_frame->y_pitch = pic.pitch_luma;
        out_frame->uv_pitch = pic.pitch_chroma;
        out_frame->iosurface_id = target_iosurface_id;
        out_frame->syncpt_fence = fence;
        out_frame->gather_words = gather_words;
        out_frame->pic_setup_bytes = pic_bytes;
        out_frame->status = hw_rc;
        return hw_rc;
    }
#endif

    /* Mock / dry-run path for host verification */
    struct NvdecC7b0Job job;
    memset(&job, 0, sizeof(job));
    job.codec = NVC7B0_CTRL_CODEC_H264;
    job.picture_index = 0u;
    job.stream_id = TEGRA234_SID_NVDEC;
    job.syncpt_id = ctx->caps.syncpt_id;
    job.err_conceal = 1u;
    job.bufs.pic_setup_iova     = 0x100000000ULL;
    job.bufs.bitstream_iova     = 0x100010000ULL;
    job.bufs.slice_offsets_iova = 0x100020000ULL;
    job.bufs.coloc_iova         = 0x100030000ULL;
    job.bufs.history_iova       = 0x100040000ULL;
    job.bufs.status_iova        = 0x100050000ULL;
    job.bufs.mbhist_iova        = 0x100060000ULL;
    job.bufs.dpb_luma_iova[0]   = 0x101000000ULL;
    job.bufs.dpb_chroma_iova[0] = 0x101200000ULL;
    job.bufs.disp_luma_iova     = 0x102000000ULL;
    job.bufs.disp_chroma_iova   = 0x102200000ULL;
    job.bufs.disp_buf_size      = luma_bytes + chroma_bytes;

    if (nvdec_c7b0_build_gather(&job, gather, 256u, &gather_words) != 0) {
        free(packed_bs);
        out_frame->status = -12;
        return -12;
    }

    free(packed_bs);
    fence = ++ctx->mock_fence;
    out_frame->width = pic.width;
    out_frame->height = pic.height;
    out_frame->y_pitch = pic.pitch_luma;
    out_frame->uv_pitch = pic.pitch_chroma;
    out_frame->iosurface_id = target_iosurface_id;
    out_frame->syncpt_fence = fence;
    out_frame->gather_words = gather_words;
    out_frame->pic_setup_bytes = pic_bytes;
    out_frame->status = 0;
    return 0;
}
