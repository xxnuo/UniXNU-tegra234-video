#include "NvdecClc7b0.h"
#include "TegraHost1xHw.h"

#include <string.h>

/*
 * Exact wire layout matching NVIDIA open-gpu-doc/classes/video/nvdec_drv.h
 * for nvdec_h264_pic_s (checked with static_asserts below).
 */
struct HwNvdecPass2Otf {
    uint32_t wrapped_session_key[4];
    uint32_t wrapped_content_key[4];
    uint32_t initialization_vector[4];
    uint32_t enable_encryption : 1;
    uint32_t key_increment     : 6;
    uint32_t encryption_mode   : 4;
    uint32_t key_slot_index    : 4;
    uint32_t ssm_en            : 1;
    uint32_t reserved1         : 16;
};

struct HwNvdecDisplayParam {
    uint32_t enableTFOutput    : 1;
    uint32_t VC1MapYFlag       : 1;
    uint32_t MapYValue         : 3;
    uint32_t VC1MapUVFlag      : 1;
    uint32_t MapUVValue        : 3;
    uint32_t OutStride         : 8;
    uint32_t TilingFormat      : 3;
    uint32_t OutputStructure   : 1;
    uint32_t reserved0         : 11;
    int32_t  OutputTop[2];
    int32_t  OutputBottom[2];
    uint32_t enableHistogram   : 1;
    uint32_t HistogramStartX   : 12;
    uint32_t HistogramStartY   : 12;
    uint32_t reserved1         : 7;
    uint32_t HistogramEndX     : 12;
    uint32_t HistogramEndY     : 12;
    uint32_t reserved2         : 8;
};

struct HwNvdecPass2OtfExt {
    uint32_t ssm_entry_num  : 16;
    uint32_t ssm_iv_num     : 16;
    uint32_t real_stream_length;
    uint32_t non_slice_data : 16;
    uint32_t drm_mode       : 7;
    uint32_t reserved       : 9;
};

struct HwNvdecH264Pic {
    struct HwNvdecPass2Otf encryption_params;
    uint8_t  eos[16];
    uint8_t  explicitEOSPresentFlag;
    uint8_t  hint_dump_en;
    uint8_t  reserved0[2];
    uint32_t stream_len;
    uint32_t slice_count;
    uint32_t mbhist_buffer_size;
    uint32_t gptimer_timeout_value;

    int32_t  log2_max_pic_order_cnt_lsb_minus4;
    int32_t  delta_pic_order_always_zero_flag;
    int32_t  frame_mbs_only_flag;
    int32_t  PicWidthInMbs;
    int32_t  FrameHeightInMbs;

    uint32_t tileFormat               : 2;
    uint32_t gob_height               : 3;
    uint32_t reserved_surface_format  : 27;

    int32_t  entropy_coding_mode_flag;
    int32_t  pic_order_present_flag;
    int32_t  num_ref_idx_l0_active_minus1;
    int32_t  num_ref_idx_l1_active_minus1;
    int32_t  deblocking_filter_control_present_flag;
    int32_t  redundant_pic_cnt_present_flag;
    int32_t  transform_8x8_mode_flag;

    uint32_t pitch_luma;
    uint32_t pitch_chroma;
    uint32_t luma_top_offset;
    uint32_t luma_bot_offset;
    uint32_t luma_frame_offset;
    uint32_t chroma_top_offset;
    uint32_t chroma_bot_offset;
    uint32_t chroma_frame_offset;
    uint32_t HistBufferSize;

    uint32_t MbaffFrameFlag              : 1;
    uint32_t direct_8x8_inference_flag   : 1;
    uint32_t weighted_pred_flag          : 1;
    uint32_t constrained_intra_pred_flag : 1;
    uint32_t ref_pic_flag                : 1;
    uint32_t field_pic_flag              : 1;
    uint32_t bottom_field_flag           : 1;
    uint32_t second_field                : 1;
    uint32_t log2_max_frame_num_minus4   : 4;
    uint32_t chroma_format_idc           : 2;
    uint32_t pic_order_cnt_type          : 2;
    int32_t  pic_init_qp_minus26         : 6;
    int32_t  chroma_qp_index_offset      : 5;
    int32_t  second_chroma_qp_index_offset : 5;

    uint32_t weighted_bipred_idc         : 2;
    uint32_t CurrPicIdx                  : 7;
    uint32_t CurrColIdx                  : 5;
    uint32_t frame_num                   : 16;
    uint32_t frame_surfaces              : 1;
    uint32_t output_memory_layout        : 1;

    int32_t  CurrFieldOrderCnt[2];
    struct NvdecDpbEntry dpb[16];
    uint8_t  WeightScale[6][4][4];
    uint8_t  WeightScale8x8[2][8][8];

    uint8_t  num_inter_view_refs_lX[2];
    int8_t   reserved1[14];
    int8_t   inter_view_refidx_lX[2][16];

    uint32_t lossless_ipred8x8_filter_enable      : 1;
    uint32_t qpprime_y_zero_transform_bypass_flag : 1;
    uint32_t reserved2                            : 30;

    struct HwNvdecDisplayParam displayPara;
    struct HwNvdecPass2OtfExt  ssm;
};

static_assert(sizeof(struct NvdecDpbEntry) == 16, "nvdec_dpb_entry_s must be 16 bytes");
static_assert(sizeof(struct HwNvdecPass2Otf) == 52, "nvdec_pass2_otf_s must be 52 bytes");
static_assert(sizeof(struct HwNvdecDisplayParam) == 28, "nvdec_display_param_s must be 28 bytes");
static_assert(sizeof(struct HwNvdecPass2OtfExt) == 12, "nvdec_pass2_otf_ext_s must be 12 bytes");

size_t nvdec_h264_pack_picparams(const struct NvdecH264PicParams *in,
                                 uint8_t *out_buf,
                                 size_t out_cap) {
    if (!in || !out_buf) {
        return 0u;
    }
    const size_t aligned_size = NVDEC_ALIGN_256((uint32_t)sizeof(struct HwNvdecH264Pic));
    if (out_cap < aligned_size) {
        return 0u;
    }
    memset(out_buf, 0, aligned_size);
    struct HwNvdecH264Pic *hw = (struct HwNvdecH264Pic *)out_buf;

    /* Standard H.264 Annex-B EOS sequence expected by NVDEC VLD */
    hw->eos[0] = 0x00u; hw->eos[1] = 0x00u; hw->eos[2] = 0x01u; hw->eos[3] = 0x0bu;
    hw->explicitEOSPresentFlag = in->explicit_eos ? 1u : 0u;
    hw->stream_len = in->stream_len;
    hw->slice_count = in->slice_count;
    hw->mbhist_buffer_size = in->mbhist_buffer_size;

    hw->log2_max_pic_order_cnt_lsb_minus4 = (int32_t)in->log2_max_pic_order_cnt_lsb_minus4;
    hw->delta_pic_order_always_zero_flag = (int32_t)in->delta_pic_order_always_zero_flag;
    hw->frame_mbs_only_flag = (int32_t)in->frame_mbs_only_flag;
    hw->PicWidthInMbs = (int32_t)((in->width + 15u) / 16u);
    hw->FrameHeightInMbs = (int32_t)((in->height + 15u) / 16u);

    /* Ampere/Tegra234 block-linear (0 = TBL); gob_height 0..4 => GOB_2..GOB_32 */
    hw->tileFormat = 0u;
    hw->gob_height = in->gob_height_log2 & 0x7u;

    hw->entropy_coding_mode_flag = (int32_t)in->entropy_coding_mode_flag;
    hw->pic_order_present_flag = (int32_t)in->pic_order_present_flag;
    hw->num_ref_idx_l0_active_minus1 = (int32_t)in->num_ref_idx_l0_active_minus1;
    hw->num_ref_idx_l1_active_minus1 = (int32_t)in->num_ref_idx_l1_active_minus1;
    hw->deblocking_filter_control_present_flag = (int32_t)in->deblocking_filter_control_present_flag;
    hw->transform_8x8_mode_flag = (int32_t)in->transform_8x8_mode_flag;

    uint32_t pitch_y = in->pitch_luma ? in->pitch_luma : NVDEC_ALIGN_256(in->width);
    uint32_t pitch_uv = in->pitch_chroma ? in->pitch_chroma : pitch_y;
    hw->pitch_luma = pitch_y;
    hw->pitch_chroma = pitch_uv;
    hw->luma_top_offset = in->luma_frame_offset >> 8;
    hw->luma_bot_offset = in->luma_frame_offset >> 8;
    hw->luma_frame_offset = in->luma_frame_offset >> 8;
    hw->chroma_top_offset = in->chroma_frame_offset >> 8;
    hw->chroma_bot_offset = in->chroma_frame_offset >> 8;
    hw->chroma_frame_offset = in->chroma_frame_offset >> 8;
    hw->HistBufferSize = (in->hist_buffer_size ? in->hist_buffer_size : in->mbhist_buffer_size) >> 8;

    hw->direct_8x8_inference_flag = in->direct_8x8_inference_flag & 1u;
    hw->weighted_pred_flag = in->weighted_pred_flag & 1u;
    hw->constrained_intra_pred_flag = in->constrained_intra_pred_flag & 1u;
    hw->ref_pic_flag = in->ref_pic_flag & 1u;
    hw->log2_max_frame_num_minus4 = in->log2_max_frame_num_minus4 & 0xfu;
    hw->chroma_format_idc = (in->chroma_format_idc ? in->chroma_format_idc : 1u) & 0x3u;
    hw->pic_order_cnt_type = in->pic_order_cnt_type & 0x3u;
    hw->pic_init_qp_minus26 = in->pic_init_qp_minus26;
    hw->chroma_qp_index_offset = in->chroma_qp_index_offset;
    hw->second_chroma_qp_index_offset = in->second_chroma_qp_index_offset;

    hw->weighted_bipred_idc = in->weighted_bipred_idc & 0x3u;
    hw->CurrPicIdx = in->curr_pic_idx & 0x7fu;
    hw->CurrColIdx = in->curr_col_idx & 0x1fu;
    hw->frame_num = in->frame_num & 0xffffu;
    hw->frame_surfaces = 1u;
    hw->output_memory_layout = 0u; /* NV12 */

    hw->CurrFieldOrderCnt[0] = in->curr_poc[0];
    hw->CurrFieldOrderCnt[1] = in->curr_poc[1];
    memcpy(hw->dpb, in->dpb, sizeof(hw->dpb));
    memcpy(hw->WeightScale, in->weight_scale_4x4, sizeof(hw->WeightScale));
    memcpy(hw->WeightScale8x8, in->weight_scale_8x8, sizeof(hw->WeightScale8x8));

    return aligned_size;
}

static inline int emit_c7b0(uint32_t *out, uint32_t max_words, uint32_t *pos,
                            uint32_t method_byte_offset, uint32_t value) {
    if (*pos + 4u > max_words) {
        return -1;
    }
    out[(*pos)++] = host1x_op_nonincr(TEGRA_THI_METHOD_OFFSET, 1u);
    out[(*pos)++] = method_byte_offset >> 2;
    out[(*pos)++] = host1x_op_nonincr(TEGRA_THI_METHOD_DATA, 1u);
    out[(*pos)++] = value;
    return 0;
}

int nvdec_c7b0_build_gather(const struct NvdecC7b0Job *job,
                            uint32_t *out_words,
                            uint32_t max_words,
                            uint32_t *out_num_words) {
    if (!job || !out_words || !out_num_words) {
        return -1;
    }
    uint32_t app_id = 0u;
    switch (job->codec) {
        case NVC7B0_CTRL_CODEC_H264: app_id = NVC7B0_APP_ID_H264; break;
        case NVC7B0_CTRL_CODEC_HEVC: app_id = NVC7B0_APP_ID_HEVC; break;
        case NVC7B0_CTRL_CODEC_VP9:  app_id = NVC7B0_APP_ID_VP9;  break;
        case NVC7B0_CTRL_CODEC_AV1:  app_id = NVC7B0_APP_ID_AV1;  break;
        default: return -2;
    }

    uint32_t pos = 0u;
    uint32_t ctrl = (job->codec & 0xfu) | NVC7B0_CTRL_GPTIMER_ON | NVC7B0_CTRL_RET_ERROR;
    if (job->err_conceal) {
        ctrl |= NVC7B0_CTRL_ERR_CONCEAL_ON;
    }

    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_APPLICATION_ID, app_id) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_WATCHDOG_TIMER, job->watchdog_cycles) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_CONTROL_PARAMS, ctrl) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_PICTURE_INDEX, job->picture_index) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_DRV_PIC_SETUP_OFFSET,
                  (uint32_t)(job->bufs.pic_setup_iova >> 8)) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_IN_BUF_BASE_OFFSET,
                  (uint32_t)(job->bufs.bitstream_iova >> 8)) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_SLICE_OFFSETS_BUF_OFFSET,
                  (uint32_t)(job->bufs.slice_offsets_iova >> 8)) != 0) return -1;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_COLOC_DATA_OFFSET,
                  (uint32_t)(job->bufs.coloc_iova >> 8)) != 0) return -1;
    if (job->bufs.history_iova != 0ULL) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_HISTORY_OFFSET,
                      (uint32_t)(job->bufs.history_iova >> 8)) != 0) return -1;
    }
    if (job->bufs.status_iova != 0ULL) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_NVDEC_STATUS_OFFSET,
                      (uint32_t)(job->bufs.status_iova >> 8)) != 0) return -1;
    }

    if (job->codec == NVC7B0_CTRL_CODEC_H264 && job->bufs.mbhist_iova != 0ULL) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_H264_SET_MBHIST_BUF_OFFSET,
                      (uint32_t)(job->bufs.mbhist_iova >> 8)) != 0) return -1;
    } else if (job->codec == NVC7B0_CTRL_CODEC_HEVC) {
        if (job->bufs.hevc_scaling_iova != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_HEVC_SET_SCALING_LIST_OFFSET,
                          (uint32_t)(job->bufs.hevc_scaling_iova >> 8)) != 0) return -1;
        }
        if (job->bufs.hevc_tile_sizes_iova != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_HEVC_SET_TILE_SIZES_OFFSET,
                          (uint32_t)(job->bufs.hevc_tile_sizes_iova >> 8)) != 0) return -1;
        }
        if (job->bufs.hevc_filter_iova != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_HEVC_SET_FILTER_BUF_OFFSET,
                          (uint32_t)(job->bufs.hevc_filter_iova >> 8)) != 0) return -1;
        }
        if (job->bufs.hevc_sao_iova != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_HEVC_SET_SAO_BUF_OFFSET,
                          (uint32_t)(job->bufs.hevc_sao_iova >> 8)) != 0) return -1;
        }
    }

    for (uint32_t i = 0u; i < NVDEC_MAX_DPB_SURFACES; i++) {
        if (job->bufs.dpb_luma_iova[i] != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_PICTURE_LUMA_OFFSET(i),
                          (uint32_t)(job->bufs.dpb_luma_iova[i] >> 8)) != 0) return -1;
        }
        if (job->bufs.dpb_chroma_iova[i] != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_PICTURE_CHROMA_OFFSET(i),
                          (uint32_t)(job->bufs.dpb_chroma_iova[i] >> 8)) != 0) return -1;
        }
    }

    if (job->bufs.disp_luma_iova != 0ULL) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_DISPLAY_BUF_SIZE,
                      job->bufs.disp_buf_size) != 0) return -1;
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_DISPLAY_BUF_LUMA_OFFSET,
                      (uint32_t)(job->bufs.disp_luma_iova >> 8)) != 0) return -1;
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_DISPLAY_BUF_CHROMA_OFFSET,
                      (uint32_t)(job->bufs.disp_chroma_iova >> 8)) != 0) return -1;
    }

    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_EXECUTE,
                  NVC7B0_EXECUTE_NOTIFY_ENABLE | NVC7B0_EXECUTE_AWAKEN_ENABLE) != 0) return -1;

    if (pos + 2u > max_words) {
        return -1;
    }
    /* Exact host1x08 form from linux-nv-oot/host1x/hw/channel_hw.c:281 */
    out_words[pos++] = host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u);
    out_words[pos++] = host1x_op_incr_syncpt_val(1u, job->syncpt_id);
    *out_num_words = pos;
    return 0;
}

uint32_t nvdec_bl_surface_size(uint32_t pitch_bytes,
                               uint32_t height_rows,
                               uint32_t gob_height_log2) {
    /* nvdec_drv.h: 0=GOB_2 (2 GOBs/16 rows), 1=GOB_4 (4 GOBs/32 rows), 2=GOB_8, ... */
    uint32_t gobs_per_block_y = 2u << (gob_height_log2 & 0x7u);
    uint32_t block_h_rows = gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS;
    uint32_t aligned_pitch = (pitch_bytes + NVDEC_GOB_WIDTH_BYTES - 1u) & ~(NVDEC_GOB_WIDTH_BYTES - 1u);
    uint32_t aligned_h = (height_rows + block_h_rows - 1u) & ~(block_h_rows - 1u);
    return aligned_pitch * aligned_h;
}

/*
 * NVIDIA Fermi/Tegra/Ampere 16Bx32 (64B x 8 rows = 512B) GOB byte address:
 * x in [0, 63], y in [0, 7]:
 *   offset = ((x & 0x20) << 3) | ((y & 0x06) << 5) | ((x & 0x10) << 1) |
 *            ((y & 0x01) << 4) | (x & 0x0f)
 * Bits covered: x[5]->8, y[2:1]->7:6, x[4]->5, y[0]->4, x[3:0]->3:0 (exact 0..511 bijection).
 */
static inline uint32_t gob_byte_offset(uint32_t x, uint32_t y) {
    return ((x & 0x20u) << 3) |
           ((y & 0x06u) << 5) |
           ((x & 0x10u) << 1) |
           ((y & 0x01u) << 4) |
           (x & 0x0fu);
}

int nvdec_bl_untile_plane(const uint8_t *src_bl,
                          uint8_t *dst_linear,
                          uint32_t width_bytes,
                          uint32_t height_rows,
                          uint32_t src_pitch_bytes,
                          uint32_t dst_pitch_bytes,
                          uint32_t gob_height_log2) {
    if (!src_bl || !dst_linear || width_bytes == 0u || height_rows == 0u) {
        return -1;
    }
    if (dst_pitch_bytes < width_bytes || src_pitch_bytes < width_bytes) {
        return -2;
    }
    /* nvdec_drv.h: 0=GOB_2 (2 GOBs/16 rows), 1=GOB_4 (4 GOBs/32 rows), 2=GOB_8, ... */
    const uint32_t gobs_per_block_y = 2u << (gob_height_log2 & 0x7u);
    const uint32_t gob_size = NVDEC_GOB_WIDTH_BYTES * NVDEC_GOB_HEIGHT_ROWS; /* 512 */
    const uint32_t block_w_gobs = (src_pitch_bytes + NVDEC_GOB_WIDTH_BYTES - 1u) / NVDEC_GOB_WIDTH_BYTES;
    const uint32_t block_size = gobs_per_block_y * gob_size;

    for (uint32_t y = 0u; y < height_rows; y++) {
        uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u);
        uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint8_t *dst_row = dst_linear + (size_t)y * dst_pitch_bytes;

        for (uint32_t x = 0u; x < width_bytes; x += 16u) {
            uint32_t gob_x = x / NVDEC_GOB_WIDTH_BYTES;
            uint32_t x_in_gob = x & (NVDEC_GOB_WIDTH_BYTES - 1u);
            uint32_t src_off = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            uint32_t copy_n = (width_bytes - x < 16u) ? (width_bytes - x) : 16u;
            memcpy(dst_row + x, src_bl + src_off, copy_n);
        }
    }
    return 0;
}
