#include "NvdecClc7b0.h"
#include "TegraHost1xHw.h"

#include <string.h>

#if defined(__ARM_NEON) && !defined(KERNEL)
#include <arm_neon.h>
#elif defined(__SSE2__) && !defined(KERNEL)
#include <emmintrin.h>
#endif

/*
 * Exact wire layouts matching NVIDIA open-gpu-doc/classes/video/nvdec_drv.h
 * for nvdec_h264_pic_s and nvdec_hevc_pic_s (verified with static_asserts below).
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

struct HwNvdecEcdmaConfig {
    uint32_t ecdma_enable;
    uint16_t ecdma_blk_x_src;
    uint16_t ecdma_blk_y_src;
    uint16_t ecdma_blk_x_dst;
    uint16_t ecdma_blk_y_dst;
    uint16_t ref_pic_idx;
    uint16_t boundary0_top;
    uint16_t boundary0_bottom;
    uint16_t boundary1_left;
    uint16_t boundary1_right;
    uint8_t  blk_copy_flag;
    uint8_t  ctb_size;
};

struct HwNvdecHevcMain10Ext {
    uint32_t transformSkipRotationEnableFlag    : 1;
    uint32_t transformSkipContextEnableFlag     : 1;
    uint32_t intraBlockCopyEnableFlag           : 1;
    uint32_t implicitRdpcmEnableFlag            : 1;
    uint32_t explicitRdpcmEnableFlag            : 1;
    uint32_t extendedPrecisionProcessingFlag    : 1;
    uint32_t intraSmoothingDisabledFlag         : 1;
    uint32_t highPrecisionOffsetsEnableFlag     : 1;
    uint32_t fastRiceAdaptationEnableFlag       : 1;
    uint32_t cabacBypassAlignmentEnableFlag     : 1;
    uint32_t sps_444_extension_reserved         : 22;

    uint32_t log2MaxTransformSkipSize           : 4;
    uint32_t crossComponentPredictionEnableFlag : 1;
    uint32_t chromaQpAdjustmentEnableFlag       : 1;
    uint32_t diffCuChromaQpAdjustmentDepth      : 2;
    uint32_t chromaQpAdjustmentTableSize        : 3;
    uint32_t log2SaoOffsetScaleLuma             : 3;
    uint32_t log2SaoOffsetScaleChroma           : 3;
    uint32_t pps_444_extension_reserved         : 15;

    int8_t   cb_qp_adjustment[6];
    int8_t   cr_qp_adjustment[6];
    uint32_t HevcFltAboveOffset; /* 256-byte units relative to filter buffer */
    uint32_t HevcSaoAboveOffset; /* 256-byte units relative to filter buffer */
};

struct HwNvdecHevcPicV1 {
    struct HwNvdecHevcMain10Ext hevc_main10_444_ext;
    uint32_t sw_skip_start_length     : 14;
    uint32_t external_ref_mem_dis     : 1;
    uint32_t error_recovery_start_pos : 2;
    uint32_t error_external_mv_en     : 1;
    uint32_t reserved0                : 14;
};

struct HwNvdecHevcPicV2 {
    uint32_t mv_hevc_enable                 : 1;
    uint32_t nuh_layer_id                   : 6;
    uint32_t default_ref_layers_active_flag : 1;
    uint32_t NumDirectRefLayers             : 6;
    uint32_t max_one_active_ref_layer_flag  : 1;
    uint32_t NumActiveRefLayerPics          : 6;
    uint32_t poc_lsb_not_present_flag       : 1;
    uint32_t reserved0                      : 10;
};

struct HwNvdecHevcPicV3 {
    uint32_t slice_decoding_enable : 1;
    uint32_t slice_ec_enable       : 1;
    uint32_t slice_ec_mv_type      : 2;
    uint32_t err_detected_sw       : 1;
    uint32_t slice_ec_slice_type   : 2;
    uint32_t slice_strm_recfg_en   : 1;
    uint32_t reserved              : 24;
    uint32_t HevcSliceEdgeOffset;
};

struct HwNvdecHevcPic {
    uint32_t wrapped_session_key[4];
    uint32_t wrapped_content_key[4];
    uint32_t initialization_vector[4];
    uint32_t stream_len;
    uint32_t enable_encryption;
    uint32_t key_increment             : 6;
    uint32_t encryption_mode           : 4;
    uint32_t key_slot_index            : 4;
    uint32_t ssm_en                    : 1;
    uint32_t enable_histogram          : 1;
    uint32_t enable_substream_decoding : 1;
    uint32_t reserved0                 : 15;
    uint32_t gptimer_timeout_value;

    /* General surface & workspace layout */
    uint8_t  tileformat               : 2;
    uint8_t  gob_height               : 3;
    uint8_t  reserverd_surface_format : 3;
    uint8_t  sw_start_code_e;
    uint8_t  disp_output_mode;
    uint8_t  reserved1;
    uint32_t framestride[2];
    uint32_t colMvBuffersize;     /* 256-byte units */
    uint32_t HevcSaoBufferOffset; /* 256-byte units relative to filter buffer */
    uint32_t HevcBsdCtrlOffset;   /* 256-byte units relative to filter buffer */

    /* SPS */
    uint16_t pic_width_in_luma_samples;
    uint16_t pic_height_in_luma_samples;
    uint32_t chroma_format_idc               : 4;
    uint32_t bit_depth_luma                  : 4;
    uint32_t bit_depth_chroma                : 4;
    uint32_t log2_min_luma_coding_block_size : 4;
    uint32_t log2_max_luma_coding_block_size : 4;
    uint32_t log2_min_transform_block_size   : 4;
    uint32_t log2_max_transform_block_size   : 4;
    uint32_t reserved2                       : 4;

    uint32_t max_transform_hierarchy_depth_inter : 3;
    uint32_t max_transform_hierarchy_depth_intra : 3;
    uint32_t scalingListEnable                   : 1;
    uint32_t amp_enable_flag                     : 1;
    uint32_t sample_adaptive_offset_enabled_flag : 1;
    uint32_t pcm_enabled_flag                    : 1;
    uint32_t pcm_sample_bit_depth_luma           : 4;
    uint32_t pcm_sample_bit_depth_chroma         : 4;
    uint32_t log2_min_pcm_luma_coding_block_size : 4;
    uint32_t log2_max_pcm_luma_coding_block_size : 4;
    uint32_t pcm_loop_filter_disabled_flag       : 1;
    uint32_t sps_temporal_mvp_enabled_flag       : 1;
    uint32_t strong_intra_smoothing_enabled_flag : 1;
    uint32_t reserved3                           : 3;

    /* PPS */
    uint32_t dependent_slice_segments_enabled_flag : 1;
    uint32_t output_flag_present_flag              : 1;
    uint32_t num_extra_slice_header_bits           : 3;
    uint32_t sign_data_hiding_enabled_flag         : 1;
    uint32_t cabac_init_present_flag               : 1;
    uint32_t num_ref_idx_l0_default_active         : 4;
    uint32_t num_ref_idx_l1_default_active         : 4;
    uint32_t init_qp                               : 7;
    uint32_t constrained_intra_pred_flag           : 1;
    uint32_t transform_skip_enabled_flag           : 1;
    uint32_t cu_qp_delta_enabled_flag              : 1;
    uint32_t diff_cu_qp_delta_depth                : 2;
    uint32_t reserved4                             : 5;

    int8_t   pps_cb_qp_offset;
    int8_t   pps_cr_qp_offset;
    int8_t   pps_beta_offset;
    int8_t   pps_tc_offset;
    uint32_t pps_slice_chroma_qp_offsets_present_flag    : 1;
    uint32_t weighted_pred_flag                          : 1;
    uint32_t weighted_bipred_flag                        : 1;
    uint32_t transquant_bypass_enabled_flag              : 1;
    uint32_t tiles_enabled_flag                          : 1;
    uint32_t entropy_coding_sync_enabled_flag            : 1;
    uint32_t num_tile_columns                            : 5;
    uint32_t num_tile_rows                               : 5;
    uint32_t loop_filter_across_tiles_enabled_flag       : 1;
    uint32_t loop_filter_across_slices_enabled_flag      : 1;
    uint32_t deblocking_filter_control_present_flag      : 1;
    uint32_t deblocking_filter_override_enabled_flag     : 1;
    uint32_t pps_deblocking_filter_disabled_flag         : 1;
    uint32_t lists_modification_present_flag             : 1;
    uint32_t log2_parallel_merge_level                   : 3;
    uint32_t slice_segment_header_extension_present_flag : 1;
    uint32_t reserved5                                   : 6;

    /* Reference picture lists & POC diffs */
    uint8_t  num_ref_frames;
    uint8_t  reserved6;
    uint16_t longtermflag;
    uint8_t  initreflistidxl0[16];
    uint8_t  initreflistidxl1[16];
    int16_t  RefDiffPicOrderCnts[16];

    /* Picture / slice misc */
    uint8_t  IDR_picture_flag;
    uint8_t  RAP_picture_flag;
    uint8_t  curr_pic_idx;
    uint8_t  pattern_id;
    uint16_t sw_hdr_skip_length;
    uint16_t reserved7;

    struct HwNvdecEcdmaConfig ecdma_cfg;

    /* DXVA / slice RPS fields */
    uint32_t separate_colour_plane_flag            : 1;
    uint32_t log2_max_pic_order_cnt_lsb_minus4     : 4;
    uint32_t num_short_term_ref_pic_sets           : 7;
    uint32_t num_long_term_ref_pics_sps            : 6;
    uint32_t bBitParsingDisable                    : 1;
    uint32_t num_delta_pocs_of_rps_idx             : 8;
    uint32_t long_term_ref_pics_present_flag       : 1;
    uint32_t reserved_dxva                         : 4;
    uint32_t num_bits_short_term_ref_pics_in_slice;

    struct HwNvdecHevcPicV1   v1;
    struct HwNvdecHevcPicV2   v2;
    struct HwNvdecHevcPicV3   v3;
    struct HwNvdecPass2OtfExt ssm;
};

static_assert(sizeof(struct NvdecDpbEntry) == 16, "nvdec_dpb_entry_s must be 16 bytes");
static_assert(sizeof(struct HwNvdecPass2Otf) == 52, "nvdec_pass2_otf_s must be 52 bytes");
static_assert(sizeof(struct HwNvdecDisplayParam) == 28, "nvdec_display_param_s must be 28 bytes");
static_assert(sizeof(struct HwNvdecPass2OtfExt) == 12, "nvdec_pass2_otf_ext_s must be 12 bytes");
static_assert(sizeof(struct HwNvdecH264Pic) == 764, "nvdec_h264_pic_s must be 764 bytes");
static_assert(sizeof(struct HwNvdecEcdmaConfig) == 24, "nvdec_ecdma_config_s must be 24 bytes");
static_assert(sizeof(struct HwNvdecHevcMain10Ext) == 28, "nvdec_hevc_main10_444_ext_s must be 28 bytes");
static_assert(sizeof(struct HwNvdecHevcPicV1) == 32, "nvdec_hevc_pic_v1_s must be 32 bytes");
static_assert(sizeof(struct HwNvdecHevcPicV2) == 4, "nvdec_hevc_pic_v2_s must be 4 bytes");
static_assert(sizeof(struct HwNvdecHevcPicV3) == 8, "nvdec_hevc_pic_v3_s must be 8 bytes");
static_assert(sizeof(struct HwNvdecHevcPic) == 276, "nvdec_hevc_pic_s must be 276 bytes");
static_assert(offsetof(struct HwNvdecHevcPic, framestride) == 68, "framestride offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, pic_width_in_luma_samples) == 88, "pic_width offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, pps_cb_qp_offset) == 104, "pps_cb_qp_offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, longtermflag) == 114, "longtermflag offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, initreflistidxl0) == 116, "initreflistidxl0 offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, RefDiffPicOrderCnts) == 148, "RefDiffPicOrderCnts offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, sw_hdr_skip_length) == 184, "sw_hdr_skip_length offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, v1) == 220, "v1 offset mismatch");
static_assert(offsetof(struct HwNvdecHevcPic, ssm) == 264, "ssm offset mismatch");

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
    hw->redundant_pic_cnt_present_flag = (int32_t)in->redundant_pic_cnt_present_flag;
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
    hw->qpprime_y_zero_transform_bypass_flag = in->qpprime_y_zero_transform_bypass_flag & 1u;

    hw->CurrFieldOrderCnt[0] = in->curr_poc[0];
    hw->CurrFieldOrderCnt[1] = in->curr_poc[1];
    memcpy(hw->dpb, in->dpb, sizeof(hw->dpb));
    memcpy(hw->WeightScale, in->weight_scale_4x4, sizeof(hw->WeightScale));
    memcpy(hw->WeightScale8x8, in->weight_scale_8x8, sizeof(hw->WeightScale8x8));

    return aligned_size;
}

void nvdec_hevc_compute_filter_offsets(uint32_t width,
                                       uint32_t height,
                                       uint32_t *out_sao_off_bytes,
                                       uint32_t *out_bsd_off_bytes,
                                       uint32_t *out_flt_above_off_bytes,
                                       uint32_t *out_sao_above_off_bytes,
                                       uint32_t *out_total_bytes) {
    const uint32_t aligned_w = NVDEC_ALIGN_64(width ? width : 64u);
    const uint32_t aligned_h = NVDEC_ALIGN_64(height ? height : 64u);
    const uint32_t a = ((uint64_t)aligned_w * (uint64_t)aligned_h > 0x220000ULL)
        ? (aligned_w >> 5)
        : (aligned_w >> 4);
    const uint32_t b = ((uint64_t)aligned_w * (uint64_t)aligned_h > 0x220000ULL)
        ? (aligned_h >> 5)
        : (aligned_h >> 4);

    /* Exact Tegra NVDEC HEVC workspace layout (averne/FFmpeg envideo_hevc.c):
     *   flt_left   = ALIGN_256(aligned_h * 0x260)
     *   sao_left   = ALIGN_256(aligned_h * 0x1300)
     *   bsd_ctrl   = ALIGN_256(aligned_h * 0x4c)
     *   flt_above  = ALIGN_256((b + a * b) * 0xb00)
     *   sao_above  = ALIGN_256((a * b) * 0x300)
     *   slice_edge = 256 B
     */
    const uint32_t flt_left   = NVDEC_ALIGN_256(0x260u * aligned_h);
    const uint32_t sao_left   = NVDEC_ALIGN_256(0x1300u * aligned_h);
    const uint32_t bsd_ctrl   = NVDEC_ALIGN_256(0x4cu * aligned_h);
    const uint32_t flt_above  = NVDEC_ALIGN_256((b + a * b) * 0xb00u);
    const uint32_t sao_above  = NVDEC_ALIGN_256((a * b) * 0x300u);
    const uint32_t slice_edge = 256u;

    const uint32_t sao_off       = flt_left;
    const uint32_t bsd_off       = sao_off + sao_left;
    const uint32_t flt_above_off = bsd_off + bsd_ctrl;
    const uint32_t sao_above_off = flt_above_off + flt_above;
    const uint32_t total_bytes   = sao_above_off + sao_above + slice_edge;

    if (out_sao_off_bytes)       *out_sao_off_bytes       = sao_off;
    if (out_bsd_off_bytes)       *out_bsd_off_bytes       = bsd_off;
    if (out_flt_above_off_bytes) *out_flt_above_off_bytes = flt_above_off;
    if (out_sao_above_off_bytes) *out_sao_above_off_bytes = sao_above_off;
    if (out_total_bytes)         *out_total_bytes         = total_bytes;
}

uint32_t nvdec_hevc_colmv_pic_size(uint32_t width, uint32_t height) {
    const uint32_t aligned_w = NVDEC_ALIGN_64(width ? width : 64u);
    const uint32_t aligned_h = NVDEC_ALIGN_64(height ? height : 64u);
    return NVDEC_ALIGN_256((aligned_w * aligned_h) >> 4);
}

size_t nvdec_hevc_raw_pic_struct_size(void) {
    return sizeof(struct HwNvdecHevcPic);
}

size_t nvdec_hevc_pack_picparams(const struct NvdecHevcPicParams *in,
                                 uint8_t *out_buf,
                                 size_t out_cap) {
    if (!in || !out_buf) {
        return 0u;
    }
    const size_t aligned_size = NVDEC_ALIGN_256((uint32_t)sizeof(struct HwNvdecHevcPic));
    if (out_cap < aligned_size) {
        return 0u;
    }
    memset(out_buf, 0, aligned_size);
    struct HwNvdecHevcPic *hw = (struct HwNvdecHevcPic *)out_buf;

    const uint32_t bpp = (in->bit_depth_luma_minus8 > 0u || in->bit_depth_chroma_minus8 > 0u) ? 2u : 1u;
    const uint32_t def_pitch = NVDEC_ALIGN_256((uint32_t)in->pic_width_in_luma_samples * bpp);
    uint32_t sao_off = in->sao_buf_offset_bytes;
    uint32_t bsd_off = in->bsd_ctrl_offset_bytes;
    uint32_t flt_abv = in->flt_above_offset_bytes;
    uint32_t sao_abv = in->sao_above_offset_bytes;
    uint32_t total_flt = in->filter_buf_total_bytes;
    if (sao_off == 0u && bsd_off == 0u) {
        nvdec_hevc_compute_filter_offsets(in->pic_width_in_luma_samples,
                                          in->pic_height_in_luma_samples,
                                          &sao_off, &bsd_off, &flt_abv, &sao_abv, &total_flt);
    }
    const uint32_t slice_edge_off = (total_flt >= 256u) ? (total_flt - 256u) : sao_abv;
    const uint32_t colmv_bytes = in->colmv_buf_size_bytes
        ? in->colmv_buf_size_bytes
        : nvdec_hevc_colmv_pic_size(in->pic_width_in_luma_samples, in->pic_height_in_luma_samples);

    hw->stream_len = in->stream_len;
    hw->tileformat = 0u; /* TBL block-linear (Tegra) */
    hw->gob_height = in->gob_height_log2 & 0x7u;
    hw->sw_start_code_e = in->sw_start_code_e;
    hw->disp_output_mode = in->disp_output_mode;
    /* NVDEC HEVC framestride is in samples (bytes / 2 for 10-bit 2bpp output) */
    const uint32_t pitch_y_bytes  = in->pitch_luma ? in->pitch_luma : def_pitch;
    const uint32_t pitch_uv_bytes = in->pitch_chroma ? in->pitch_chroma : pitch_y_bytes;
    hw->framestride[0] = (bpp == 2u) ? (pitch_y_bytes / 2u) : pitch_y_bytes;
    hw->framestride[1] = (bpp == 2u) ? (pitch_uv_bytes / 2u) : pitch_uv_bytes;
    hw->colMvBuffersize = colmv_bytes >> 8;
    hw->HevcSaoBufferOffset = sao_off >> 8;
    hw->HevcBsdCtrlOffset = bsd_off >> 8;

    /* SPS */
    hw->pic_width_in_luma_samples = in->pic_width_in_luma_samples;
    hw->pic_height_in_luma_samples = in->pic_height_in_luma_samples;
    hw->chroma_format_idc = (in->chroma_format_idc ? in->chroma_format_idc : 1u) & 0xfu;
    hw->bit_depth_luma = (in->bit_depth_luma_minus8 + 8u) & 0xfu;
    hw->bit_depth_chroma = (in->bit_depth_chroma_minus8 + 8u) & 0xfu;

    const uint32_t min_cb = (uint32_t)in->log2_min_luma_coding_block_size_minus3 + 3u;
    const uint32_t max_cb = min_cb + (uint32_t)in->log2_diff_max_min_luma_coding_block_size;
    const uint32_t min_tb = (uint32_t)in->log2_min_luma_transform_block_size_minus2 + 2u;
    const uint32_t max_tb = min_tb + (uint32_t)in->log2_diff_max_min_luma_transform_block_size;
    hw->log2_min_luma_coding_block_size = min_cb & 0xfu;
    hw->log2_max_luma_coding_block_size = max_cb & 0xfu;
    hw->log2_min_transform_block_size = min_tb & 0xfu;
    hw->log2_max_transform_block_size = max_tb & 0xfu;

    hw->max_transform_hierarchy_depth_inter = in->max_transform_hierarchy_depth_inter & 0x7u;
    hw->max_transform_hierarchy_depth_intra = in->max_transform_hierarchy_depth_intra & 0x7u;
    hw->scalingListEnable = in->scaling_list_enabled_flag & 1u;
    hw->amp_enable_flag = in->amp_enabled_flag & 1u;
    hw->sample_adaptive_offset_enabled_flag = in->sample_adaptive_offset_enabled_flag & 1u;
    hw->pcm_enabled_flag = in->pcm_enabled_flag & 1u;
    if (in->pcm_enabled_flag) {
        const uint32_t min_pcm = (uint32_t)in->log2_min_pcm_luma_coding_block_size_minus3 + 3u;
        const uint32_t max_pcm = min_pcm + (uint32_t)in->log2_diff_max_min_pcm_luma_coding_block_size;
        hw->pcm_sample_bit_depth_luma = (in->pcm_sample_bit_depth_luma_minus1 + 1u) & 0xfu;
        hw->pcm_sample_bit_depth_chroma = (in->pcm_sample_bit_depth_chroma_minus1 + 1u) & 0xfu;
        hw->log2_min_pcm_luma_coding_block_size = min_pcm & 0xfu;
        hw->log2_max_pcm_luma_coding_block_size = max_pcm & 0xfu;
        hw->pcm_loop_filter_disabled_flag = in->pcm_loop_filter_disabled_flag & 1u;
    }
    hw->sps_temporal_mvp_enabled_flag = (in->sps_temporal_mvp_enabled_flag && !in->idr_picture_flag) ? 1u : 0u;
    hw->strong_intra_smoothing_enabled_flag = in->strong_intra_smoothing_enabled_flag & 1u;

    /* PPS */
    hw->dependent_slice_segments_enabled_flag = in->dependent_slice_segments_enabled_flag & 1u;
    hw->output_flag_present_flag = in->output_flag_present_flag & 1u;
    hw->num_extra_slice_header_bits = in->num_extra_slice_header_bits & 0x7u;
    hw->sign_data_hiding_enabled_flag = in->sign_data_hiding_enabled_flag & 1u;
    hw->cabac_init_present_flag = in->cabac_init_present_flag & 1u;
    hw->num_ref_idx_l0_default_active = (in->num_ref_idx_l0_default_active_minus1 + 1u) & 0xfu;
    hw->num_ref_idx_l1_default_active = (in->num_ref_idx_l1_default_active_minus1 + 1u) & 0xfu;
    hw->init_qp = (uint32_t)(in->init_qp_minus26 + 26 + (int)in->bit_depth_luma_minus8 * 6) & 0x7fu;
    hw->constrained_intra_pred_flag = in->constrained_intra_pred_flag & 1u;
    hw->transform_skip_enabled_flag = in->transform_skip_enabled_flag & 1u;
    hw->cu_qp_delta_enabled_flag = in->cu_qp_delta_enabled_flag & 1u;
    hw->diff_cu_qp_delta_depth = (in->cu_qp_delta_enabled_flag ? in->diff_cu_qp_delta_depth : 0u) & 0x3u;

    hw->pps_cb_qp_offset = in->pps_cb_qp_offset;
    hw->pps_cr_qp_offset = in->pps_cr_qp_offset;
    hw->pps_beta_offset = in->pps_beta_offset;
    hw->pps_tc_offset = in->pps_tc_offset;
    hw->pps_slice_chroma_qp_offsets_present_flag = in->pps_slice_chroma_qp_offsets_present_flag & 1u;
    hw->weighted_pred_flag = in->weighted_pred_flag & 1u;
    hw->weighted_bipred_flag = in->weighted_bipred_flag & 1u;
    hw->transquant_bypass_enabled_flag = in->transquant_bypass_enabled_flag & 1u;
    hw->tiles_enabled_flag = in->tiles_enabled_flag & 1u;
    hw->entropy_coding_sync_enabled_flag = in->entropy_coding_sync_enabled_flag & 1u;
    hw->num_tile_columns = (in->tiles_enabled_flag ? (in->num_tile_columns_minus1 + 1u) : 0u) & 0x1fu;
    hw->num_tile_rows = (in->tiles_enabled_flag ? (in->num_tile_rows_minus1 + 1u) : 0u) & 0x1fu;
    hw->loop_filter_across_tiles_enabled_flag = (in->tiles_enabled_flag ? in->loop_filter_across_tiles_enabled_flag : 0u) & 1u;
    hw->loop_filter_across_slices_enabled_flag = in->pps_loop_filter_across_slices_enabled_flag & 1u;
    hw->deblocking_filter_control_present_flag = in->deblocking_filter_control_present_flag & 1u;
    hw->deblocking_filter_override_enabled_flag = in->deblocking_filter_override_enabled_flag & 1u;
    hw->pps_deblocking_filter_disabled_flag = in->pps_deblocking_filter_disabled_flag & 1u;
    hw->lists_modification_present_flag = in->lists_modification_present_flag & 1u;
    hw->log2_parallel_merge_level = (in->log2_parallel_merge_level_minus2 + 2u) & 0x7u;
    hw->slice_segment_header_extension_present_flag = in->slice_segment_header_extension_present_flag & 1u;

    /* Reference picture lists & POC diffs */
    hw->num_ref_frames = in->num_ref_frames;
    hw->longtermflag = in->longtermflag;
    for (uint32_t i = 0u; i < 16u; i++) {
        hw->initreflistidxl0[i] = in->initreflistidxl0[i] & 0x1fu;
        hw->initreflistidxl1[i] = in->initreflistidxl1[i] & 0x1fu;
        hw->RefDiffPicOrderCnts[i] = in->ref_diff_pic_order_cnts[i];
    }

    hw->IDR_picture_flag = in->idr_picture_flag ? 1u : 0u;
    hw->RAP_picture_flag = in->rap_picture_flag ? 1u : 0u;
    hw->curr_pic_idx = in->curr_pic_idx & 0xfu;
    hw->pattern_id = (in->disp_output_mode <= 1u) ? 2u : in->pattern_id;
    hw->sw_hdr_skip_length = in->sw_hdr_skip_length;

    hw->separate_colour_plane_flag = in->separate_colour_plane_flag & 1u;
    hw->log2_max_pic_order_cnt_lsb_minus4 = in->log2_max_pic_order_cnt_lsb_minus4 & 0xfu;
    hw->num_short_term_ref_pic_sets = in->num_short_term_ref_pic_sets & 0x7fu;
    hw->num_long_term_ref_pics_sps = in->num_long_term_ref_pics_sps & 0x3fu;
    hw->num_delta_pocs_of_rps_idx = in->num_delta_pocs_of_rps_idx;
    hw->long_term_ref_pics_present_flag = in->long_term_ref_pics_present_flag & 1u;
    hw->num_bits_short_term_ref_pics_in_slice = in->num_bits_short_term_ref_pics_in_slice;

    hw->v1.error_recovery_start_pos = 1u;
    hw->v1.hevc_main10_444_ext.log2MaxTransformSkipSize = 2u;
    hw->v1.hevc_main10_444_ext.HevcFltAboveOffset = flt_abv >> 8;
    hw->v1.hevc_main10_444_ext.HevcSaoAboveOffset = sao_abv >> 8;
    hw->v3.HevcSliceEdgeOffset = slice_edge_off >> 8;

    return aligned_size;
}

size_t nvdec_hevc_pack_scaling_list(const uint8_t sl_4x4[6][16],
                                    const uint8_t sl_8x8[6][64],
                                    const uint8_t sl_16x16[6][64],
                                    const uint8_t sl_32x32[2][64],
                                    const uint8_t dc_16x16[6],
                                    const uint8_t dc_32x32[2],
                                    uint8_t *out_buf,
                                    size_t out_cap) {
    if (!sl_4x4 || !sl_8x8 || !sl_16x16 || !sl_32x32 || !dc_16x16 || !dc_32x32 ||
        !out_buf || out_cap < NVDEC_HEVC_SCALING_LIST_SIZE) {
        return 0u;
    }
    /*
     * Exact GIP_ASIC_SCALING_LIST_SIZE (1024 B) layout from nvdec_drv.h & hantro_g2_hevc_dec.c:
     *   [0..5]   : 6 x 16x16 DC coefficients
     *   [6..7]   : 2 x 32x32 DC coefficients
     *   [8..15]  : 8 zero bytes padding to 128-bit boundary
     *   [16..111]: 6 x 4x4 scaling lists stored column-by-column
     *   [112..495]: 6 x 8x8 scaling lists stored column-by-column
     *   [496..879]: 6 x 16x16 (8x8 subsampled) scaling lists stored column-by-column
     *   [880..1007]: 2 x 32x32 (8x8 subsampled) scaling lists stored column-by-column
     */
    memset(out_buf, 0, NVDEC_HEVC_SCALING_LIST_SIZE);
    uint8_t *p = out_buf;
    for (uint32_t i = 0u; i < 6u; i++) *p++ = dc_16x16[i];
    for (uint32_t i = 0u; i < 2u; i++) *p++ = dc_32x32[i];
    p += 8u; /* 128-bit boundary */

    for (uint32_t i = 0u; i < 6u; i++) {
        for (uint32_t col = 0u; col < 4u; col++) {
            for (uint32_t row = 0u; row < 4u; row++) {
                *p++ = sl_4x4[i][row * 4u + col];
            }
        }
    }
    for (uint32_t i = 0u; i < 6u; i++) {
        for (uint32_t col = 0u; col < 8u; col++) {
            for (uint32_t row = 0u; row < 8u; row++) {
                *p++ = sl_8x8[i][row * 8u + col];
            }
        }
    }
    for (uint32_t i = 0u; i < 6u; i++) {
        for (uint32_t col = 0u; col < 8u; col++) {
            for (uint32_t row = 0u; row < 8u; row++) {
                *p++ = sl_16x16[i][row * 8u + col];
            }
        }
    }
    for (uint32_t i = 0u; i < 2u; i++) {
        for (uint32_t col = 0u; col < 8u; col++) {
            for (uint32_t row = 0u; row < 8u; row++) {
                *p++ = sl_32x32[i][row * 8u + col];
            }
        }
    }
    return NVDEC_HEVC_SCALING_LIST_SIZE;
}

size_t nvdec_hevc_pack_tile_sizes(uint16_t pic_width_in_ctbs,
                                  uint16_t pic_height_in_ctbs,
                                  uint8_t tiles_enabled,
                                  uint8_t uniform_spacing,
                                  uint8_t num_tile_cols,
                                  uint8_t num_tile_rows,
                                  const uint16_t *col_width_minus1,
                                  const uint16_t *row_height_minus1,
                                  uint8_t *out_buf,
                                  size_t out_cap) {
    if (!out_buf || out_cap < NVDEC_HEVC_TILE_SIZES_SIZE ||
        pic_width_in_ctbs == 0u || pic_height_in_ctbs == 0u) {
        return 0u;
    }
    memset(out_buf, 0, NVDEC_HEVC_TILE_SIZES_SIZE);
    uint16_t *p = (uint16_t *)out_buf;

    if (!tiles_enabled || (num_tile_cols <= 1u && num_tile_rows <= 1u)) {
        p[0] = pic_width_in_ctbs;
        p[1] = pic_height_in_ctbs;
        return NVDEC_HEVC_TILE_SIZES_SIZE;
    }
    if (num_tile_cols == 0u || num_tile_cols > NVDEC_HEVC_MAX_TILE_COLS ||
        num_tile_rows == 0u || num_tile_rows > NVDEC_HEVC_MAX_TILE_ROWS) {
        return 0u;
    }

    if (uniform_spacing || !col_width_minus1 || !row_height_minus1) {
        uint32_t prev_h = 0u;
        for (uint32_t r = 0u; r < num_tile_rows; r++) {
            uint32_t next_h = ((r + 1u) * (uint32_t)pic_height_in_ctbs) / num_tile_rows;
            uint16_t th = (uint16_t)(next_h - prev_h);
            prev_h = next_h;
            uint32_t prev_w = 0u;
            for (uint32_t c = 0u; c < num_tile_cols; c++) {
                uint32_t next_w = ((c + 1u) * (uint32_t)pic_width_in_ctbs) / num_tile_cols;
                uint16_t tw = (uint16_t)(next_w - prev_w);
                prev_w = next_w;
                *p++ = tw;
                *p++ = th;
            }
        }
    } else {
        uint32_t sum_h = 0u;
        for (uint32_t r = 0u; r < num_tile_rows; r++) {
            uint16_t th = 0u;
            if (r + 1u == num_tile_rows) {
                th = (pic_height_in_ctbs > sum_h) ? (uint16_t)(pic_height_in_ctbs - sum_h) : 1u;
            } else {
                th = (uint16_t)(row_height_minus1[r] + 1u);
            }
            sum_h += th;
            uint32_t sum_w = 0u;
            for (uint32_t c = 0u; c < num_tile_cols; c++) {
                uint16_t tw = 0u;
                if (c + 1u == num_tile_cols) {
                    tw = (pic_width_in_ctbs > sum_w) ? (uint16_t)(pic_width_in_ctbs - sum_w) : 1u;
                } else {
                    tw = (uint16_t)(col_width_minus1[c] + 1u);
                }
                sum_w += tw;
                *p++ = tw;
                *p++ = th;
            }
        }
    }
    return NVDEC_HEVC_TILE_SIZES_SIZE;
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
    if (job->bufs.slice_offsets_iova != 0ULL || job->codec == NVC7B0_CTRL_CODEC_H264) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_SLICE_OFFSETS_BUF_OFFSET,
                      (uint32_t)(job->bufs.slice_offsets_iova >> 8)) != 0) return -1;
    }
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
        if (job->bufs.hevc_intra_top_iova != 0ULL) {
            if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SET_INTRA_TOP_BUF_OFFSET,
                          (uint32_t)(job->bufs.hevc_intra_top_iova >> 8)) != 0) return -1;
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

    const uint64_t sem_iova = job->bufs.semaphore_iova
        ? job->bufs.semaphore_iova
        : (job->bufs.status_iova ? (job->bufs.status_iova + 256ULL) : 0ULL);
    const uint32_t sem_payload = job->bufs.semaphore_payload
        ? job->bufs.semaphore_payload
        : (0x5a5a0000u | ((job->picture_index + 1u) & 0xffffu));

    /* Program SEMAPHORE_A/B/C strictly BEFORE NVC7B0_EXECUTE (0x300) and omit
     * AWAKEN_ENABLE so NVRISCV releases the semaphore + OP_DONE syncpt cleanly
     * on every frame (1..N) without asserting unhandled THI_INT_STATUS=0x1. */
    if (sem_iova != 0ULL) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SEMAPHORE_A,
                      (uint32_t)((sem_iova >> 32) & 0xffu)) != 0) return -1;
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SEMAPHORE_B,
                      (uint32_t)(sem_iova & 0xffffffffULL)) != 0) return -1;
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SEMAPHORE_C,
                      sem_payload) != 0) return -1;
    }

    const uint32_t exec_flags = (sem_iova != 0ULL)
        ? NVC7B0_EXECUTE_NOTIFY_ENABLE
        : NVC7B0_EXECUTE_NOTIFY_DISABLE;
    if (emit_c7b0(out_words, max_words, &pos, NVC7B0_EXECUTE, exec_flags) != 0) return -1;

    if (sem_iova != 0ULL) {
        if (emit_c7b0(out_words, max_words, &pos, NVC7B0_SEMAPHORE_D,
                      NVC7B0_SEMAPHORE_D_RELEASE_32BIT) != 0) return -1;
    }

    if (pos + 2u > max_words) {
        return -1;
    }
    /* Exact host1x08 OP_DONE (COND = 1) syncpt increment for gather completion */
    out_words[pos++] = host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u);
    out_words[pos++] = host1x_op_incr_syncpt_val(HOST1X_SYNCPT_COND_OP_DONE, job->syncpt_id);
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
 * NVIDIA Fermi/Turing/Ampere/Tegra 16Bx32 (64B x 8 rows = 512B) GOB byte address:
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
    const uint32_t gobs_per_block_y = 2u << (gob_height_log2 & 0x7u);
    const uint32_t gob_size = NVDEC_GOB_WIDTH_BYTES * NVDEC_GOB_HEIGHT_ROWS; /* 512 */
    const uint32_t block_w_gobs = (src_pitch_bytes + NVDEC_GOB_WIDTH_BYTES - 1u) / NVDEC_GOB_WIDTH_BYTES;
    const uint32_t block_size = gobs_per_block_y * gob_size;
    const uint32_t full_gobs_x = width_bytes / NVDEC_GOB_WIDTH_BYTES;
    const uint32_t full_x_bytes = full_gobs_x * NVDEC_GOB_WIDTH_BYTES;

    uint32_t y = 0u;
#if (defined(__ARM_NEON) || defined(__SSE2__)) && !defined(KERNEL)
    /* Vectorized 2-row x 64B GOB cacheline pair untiler */
    for (; y + 1u < height_rows; y += 2u) {
        const uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        const uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        const uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u); /* even: 0, 2, 4, 6 */
        const uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint8_t *dst_row0 = dst_linear + (size_t)y * dst_pitch_bytes;
        uint8_t *dst_row1 = dst_row0 + dst_pitch_bytes;

        for (uint32_t gx = 0u; gx < full_gobs_x; gx++) {
            const uint8_t *c0 = src_bl + row_base_off + gx * block_size + (y_in_gob << 5);
            const uint8_t *c1 = c0 + 256u;
            uint8_t *d0 = dst_row0 + gx * 64u;
            uint8_t *d1 = dst_row1 + gx * 64u;
#if defined(__ARM_NEON)
            uint8x16_t r0_0 = vld1q_u8(c0 +  0u);
            uint8x16_t r1_0 = vld1q_u8(c0 + 16u);
            uint8x16_t r0_1 = vld1q_u8(c0 + 32u);
            uint8x16_t r1_1 = vld1q_u8(c0 + 48u);
            uint8x16_t r0_2 = vld1q_u8(c1 +  0u);
            uint8x16_t r1_2 = vld1q_u8(c1 + 16u);
            uint8x16_t r0_3 = vld1q_u8(c1 + 32u);
            uint8x16_t r1_3 = vld1q_u8(c1 + 48u);
            vst1q_u8(d0 +  0u, r0_0);
            vst1q_u8(d0 + 16u, r0_1);
            vst1q_u8(d0 + 32u, r0_2);
            vst1q_u8(d0 + 48u, r0_3);
            vst1q_u8(d1 +  0u, r1_0);
            vst1q_u8(d1 + 16u, r1_1);
            vst1q_u8(d1 + 32u, r1_2);
            vst1q_u8(d1 + 48u, r1_3);
#else
            __m128i r0_0 = _mm_loadu_si128((const __m128i *)(c0 +  0u));
            __m128i r1_0 = _mm_loadu_si128((const __m128i *)(c0 + 16u));
            __m128i r0_1 = _mm_loadu_si128((const __m128i *)(c0 + 32u));
            __m128i r1_1 = _mm_loadu_si128((const __m128i *)(c0 + 48u));
            __m128i r0_2 = _mm_loadu_si128((const __m128i *)(c1 +  0u));
            __m128i r1_2 = _mm_loadu_si128((const __m128i *)(c1 + 16u));
            __m128i r0_3 = _mm_loadu_si128((const __m128i *)(c1 + 32u));
            __m128i r1_3 = _mm_loadu_si128((const __m128i *)(c1 + 48u));
            _mm_storeu_si128((__m128i *)(d0 +  0u), r0_0);
            _mm_storeu_si128((__m128i *)(d0 + 16u), r0_1);
            _mm_storeu_si128((__m128i *)(d0 + 32u), r0_2);
            _mm_storeu_si128((__m128i *)(d0 + 48u), r0_3);
            _mm_storeu_si128((__m128i *)(d1 +  0u), r1_0);
            _mm_storeu_si128((__m128i *)(d1 + 16u), r1_1);
            _mm_storeu_si128((__m128i *)(d1 + 32u), r1_2);
            _mm_storeu_si128((__m128i *)(d1 + 48u), r1_3);
#endif
        }

        for (uint32_t x = full_x_bytes; x < width_bytes; x += 16u) {
            const uint32_t gob_x = x / NVDEC_GOB_WIDTH_BYTES;
            const uint32_t x_in_gob = x & (NVDEC_GOB_WIDTH_BYTES - 1u);
            const uint32_t copy_n = (width_bytes - x < 16u) ? (width_bytes - x) : 16u;
            const uint32_t off0 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            const uint32_t off1 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob + 1u);
            memcpy(dst_row0 + x, src_bl + off0, copy_n);
            memcpy(dst_row1 + x, src_bl + off1, copy_n);
        }
    }
#else
    /* Fast 64-bit integer 2-row x 64B GOB untiler (safe for KERNEL builds, zero NEON) */
    for (; y + 1u < height_rows; y += 2u) {
        const uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        const uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        const uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u);
        const uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint8_t *dst_row0 = dst_linear + (size_t)y * dst_pitch_bytes;
        uint8_t *dst_row1 = dst_row0 + dst_pitch_bytes;

        for (uint32_t gx = 0u; gx < full_gobs_x; gx++) {
            const uint8_t *c0 = src_bl + row_base_off + gx * block_size + (y_in_gob << 5);
            const uint8_t *c1 = c0 + 256u;
            uint8_t *d0 = dst_row0 + gx * 64u;
            uint8_t *d1 = dst_row1 + gx * 64u;
            memcpy(d0 +  0u, c0 +  0u, 16u);
            memcpy(d1 +  0u, c0 + 16u, 16u);
            memcpy(d0 + 16u, c0 + 32u, 16u);
            memcpy(d1 + 16u, c0 + 48u, 16u);
            memcpy(d0 + 32u, c1 +  0u, 16u);
            memcpy(d1 + 32u, c1 + 16u, 16u);
            memcpy(d0 + 48u, c1 + 32u, 16u);
            memcpy(d1 + 48u, c1 + 48u, 16u);
        }

        for (uint32_t x = full_x_bytes; x < width_bytes; x += 16u) {
            const uint32_t gob_x = x / NVDEC_GOB_WIDTH_BYTES;
            const uint32_t x_in_gob = x & (NVDEC_GOB_WIDTH_BYTES - 1u);
            const uint32_t copy_n = (width_bytes - x < 16u) ? (width_bytes - x) : 16u;
            const uint32_t off0 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            const uint32_t off1 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob + 1u);
            memcpy(dst_row0 + x, src_bl + off0, copy_n);
            memcpy(dst_row1 + x, src_bl + off1, copy_n);
        }
    }
#endif

    /* Portable scalar path (handles all rows in KERNEL/non-SIMD builds and odd tail row) */
    for (; y < height_rows; y++) {
        const uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        const uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        const uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u);
        const uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint8_t *dst_row = dst_linear + (size_t)y * dst_pitch_bytes;

        for (uint32_t x = 0u; x < width_bytes; x += 16u) {
            const uint32_t gob_x = x / NVDEC_GOB_WIDTH_BYTES;
            const uint32_t x_in_gob = x & (NVDEC_GOB_WIDTH_BYTES - 1u);
            const uint32_t src_off = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            const uint32_t copy_n = (width_bytes - x < 16u) ? (width_bytes - x) : 16u;
            memcpy(dst_row + x, src_bl + src_off, copy_n);
        }
    }
    return 0;
}

int nvdec_bl_untile_nv12(const uint8_t *src_y_bl,
                         const uint8_t *src_uv_bl,
                         uint8_t *dst_y,
                         uint8_t *dst_uv,
                         uint32_t width,
                         uint32_t height,
                         uint32_t src_y_pitch,
                         uint32_t src_uv_pitch,
                         uint32_t dst_y_pitch,
                         uint32_t dst_uv_pitch,
                         uint32_t gob_height_log2) {
    if (!src_y_bl || !src_uv_bl || !dst_y || !dst_uv || width == 0u || height == 0u) {
        return -1;
    }
    const uint32_t uv_width_bytes = ((width + 1u) / 2u) * 2u;
    const uint32_t uv_height_rows = (height + 1u) / 2u;
    int rc = nvdec_bl_untile_plane(src_y_bl, dst_y, width, height,
                                   src_y_pitch, dst_y_pitch, gob_height_log2);
    if (rc != 0) {
        return rc;
    }
    return nvdec_bl_untile_plane(src_uv_bl, dst_uv, uv_width_bytes, uv_height_rows,
                                 src_uv_pitch, dst_uv_pitch, gob_height_log2);
}

static inline uint16_t load_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int untile_p010_plane(const uint8_t *src_bl,
                             uint16_t *dst_linear,
                             uint32_t width_samples,
                             uint32_t height_rows,
                             uint32_t src_pitch_bytes,
                             uint32_t dst_pitch_bytes,
                             uint32_t gob_height_log2,
                             uint32_t shift_left) {
    if (!src_bl || !dst_linear || width_samples == 0u || height_rows == 0u || shift_left > 6u) {
        return -1;
    }
    const uint32_t width_bytes = width_samples * 2u;
    if (src_pitch_bytes < width_bytes || dst_pitch_bytes < width_bytes || (dst_pitch_bytes & 1u) != 0u) {
        return -2;
    }

    const uint32_t gobs_per_block_y = 2u << (gob_height_log2 & 0x7u);
    const uint32_t gob_size = NVDEC_GOB_WIDTH_BYTES * NVDEC_GOB_HEIGHT_ROWS; /* 512 */
    const uint32_t block_w_gobs = (src_pitch_bytes + NVDEC_GOB_WIDTH_BYTES - 1u) / NVDEC_GOB_WIDTH_BYTES;
    const uint32_t block_size = gobs_per_block_y * gob_size;
    const uint32_t full_gobs_x = width_bytes / NVDEC_GOB_WIDTH_BYTES;
    const uint32_t full_x_samples = full_gobs_x * 32u;
    const size_t dst_stride_u16 = dst_pitch_bytes / 2u;

    uint32_t y = 0u;
#if (defined(__ARM_NEON) || defined(__SSE2__)) && !defined(KERNEL)
    for (; y + 1u < height_rows; y += 2u) {
        const uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        const uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        const uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u);
        const uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint16_t *dst_row0 = dst_linear + (size_t)y * dst_stride_u16;
        uint16_t *dst_row1 = dst_row0 + dst_stride_u16;

#if defined(__ARM_NEON)
        const uint16x8_t mask = vdupq_n_u16(0xffc0u);
        const int16x8_t vshift = vdupq_n_s16((int16_t)shift_left);
#else
        const __m128i mask = _mm_set1_epi16((short)0xffc0u);
#endif
        for (uint32_t gx = 0u; gx < full_gobs_x; gx++) {
            const uint8_t *c0 = src_bl + row_base_off + gx * block_size + (y_in_gob << 5);
            const uint8_t *c1 = c0 + 256u;
            uint16_t *d0 = dst_row0 + gx * 32u;
            uint16_t *d1 = dst_row1 + gx * 32u;
#if defined(__ARM_NEON)
            uint16x8_t r0_0 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c0 +  0u)), vshift), mask);
            uint16x8_t r1_0 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c0 + 16u)), vshift), mask);
            uint16x8_t r0_1 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c0 + 32u)), vshift), mask);
            uint16x8_t r1_1 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c0 + 48u)), vshift), mask);
            uint16x8_t r0_2 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c1 +  0u)), vshift), mask);
            uint16x8_t r1_2 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c1 + 16u)), vshift), mask);
            uint16x8_t r0_3 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c1 + 32u)), vshift), mask);
            uint16x8_t r1_3 = vandq_u16(vshlq_u16(vld1q_u16((const uint16_t *)(c1 + 48u)), vshift), mask);
            vst1q_u16(d0 +  0u, r0_0);
            vst1q_u16(d0 +  8u, r0_1);
            vst1q_u16(d0 + 16u, r0_2);
            vst1q_u16(d0 + 24u, r0_3);
            vst1q_u16(d1 +  0u, r1_0);
            vst1q_u16(d1 +  8u, r1_1);
            vst1q_u16(d1 + 16u, r1_2);
            vst1q_u16(d1 + 24u, r1_3);
#else
            __m128i r0_0 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c0 +  0u)), (int)shift_left), mask);
            __m128i r1_0 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c0 + 16u)), (int)shift_left), mask);
            __m128i r0_1 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c0 + 32u)), (int)shift_left), mask);
            __m128i r1_1 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c0 + 48u)), (int)shift_left), mask);
            __m128i r0_2 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c1 +  0u)), (int)shift_left), mask);
            __m128i r1_2 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c1 + 16u)), (int)shift_left), mask);
            __m128i r0_3 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c1 + 32u)), (int)shift_left), mask);
            __m128i r1_3 = _mm_and_si128(_mm_slli_epi16(_mm_loadu_si128((const __m128i *)(c1 + 48u)), (int)shift_left), mask);
            _mm_storeu_si128((__m128i *)(d0 +  0u), r0_0);
            _mm_storeu_si128((__m128i *)(d0 +  8u), r0_1);
            _mm_storeu_si128((__m128i *)(d0 + 16u), r0_2);
            _mm_storeu_si128((__m128i *)(d0 + 24u), r0_3);
            _mm_storeu_si128((__m128i *)(d1 +  0u), r1_0);
            _mm_storeu_si128((__m128i *)(d1 +  8u), r1_1);
            _mm_storeu_si128((__m128i *)(d1 + 16u), r1_2);
            _mm_storeu_si128((__m128i *)(d1 + 24u), r1_3);
#endif
        }

        for (uint32_t sx = full_x_samples; sx < width_samples; sx++) {
            const uint32_t xb = sx * 2u;
            const uint32_t gob_x = xb / NVDEC_GOB_WIDTH_BYTES;
            const uint32_t x_in_gob = xb & (NVDEC_GOB_WIDTH_BYTES - 1u);
            const uint32_t off0 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            const uint32_t off1 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob + 1u);
            dst_row0[sx] = (uint16_t)((load_le16(src_bl + off0) << shift_left) & 0xffc0u);
            dst_row1[sx] = (uint16_t)((load_le16(src_bl + off1) << shift_left) & 0xffc0u);
        }
    }
#else
    /* Fast 64-bit integer 2-row x 64B GOB P010 untiler (safe for KERNEL builds, zero NEON) */
    for (; y + 1u < height_rows; y += 2u) {
        const uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        const uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        const uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u);
        const uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint16_t *dst_row0 = dst_linear + (size_t)y * dst_stride_u16;
        uint16_t *dst_row1 = dst_row0 + dst_stride_u16;

        if (shift_left == 0u) {
            constexpr uint64_t mask64 = 0xffc0ffc0ffc0ffc0ULL;
            auto copy16Mask = [](uint16_t *dst, const uint8_t *src) {
                uint64_t a, b;
                memcpy(&a, src, 8u);
                memcpy(&b, src + 8u, 8u);
                a &= mask64;
                b &= mask64;
                memcpy(dst, &a, 8u);
                memcpy(dst + 4u, &b, 8u);
            };
            for (uint32_t gx = 0u; gx < full_gobs_x; gx++) {
                const uint8_t *c0 = src_bl + row_base_off + gx * block_size + (y_in_gob << 5);
                const uint8_t *c1 = c0 + 256u;
                uint16_t *d0 = dst_row0 + gx * 32u;
                uint16_t *d1 = dst_row1 + gx * 32u;
                copy16Mask(d0 +  0u, c0 +  0u);
                copy16Mask(d1 +  0u, c0 + 16u);
                copy16Mask(d0 +  8u, c0 + 32u);
                copy16Mask(d1 +  8u, c0 + 48u);
                copy16Mask(d0 + 16u, c1 +  0u);
                copy16Mask(d1 + 16u, c1 + 16u);
                copy16Mask(d0 + 24u, c1 + 32u);
                copy16Mask(d1 + 24u, c1 + 48u);
            }
        } else {
            for (uint32_t gx = 0u; gx < full_gobs_x; gx++) {
                const uint8_t *c0 = src_bl + row_base_off + gx * block_size + (y_in_gob << 5);
                const uint8_t *c1 = c0 + 256u;
                uint16_t *d0 = dst_row0 + gx * 32u;
                uint16_t *d1 = dst_row1 + gx * 32u;
                for (uint32_t k = 0u; k < 8u; k++) {
                    d0[ 0u + k] = (uint16_t)((((uint32_t)load_le16(c0 +  0u + k * 2u)) << shift_left) & 0xffc0u);
                    d1[ 0u + k] = (uint16_t)((((uint32_t)load_le16(c0 + 16u + k * 2u)) << shift_left) & 0xffc0u);
                    d0[ 8u + k] = (uint16_t)((((uint32_t)load_le16(c0 + 32u + k * 2u)) << shift_left) & 0xffc0u);
                    d1[ 8u + k] = (uint16_t)((((uint32_t)load_le16(c0 + 48u + k * 2u)) << shift_left) & 0xffc0u);
                    d0[16u + k] = (uint16_t)((((uint32_t)load_le16(c1 +  0u + k * 2u)) << shift_left) & 0xffc0u);
                    d1[16u + k] = (uint16_t)((((uint32_t)load_le16(c1 + 16u + k * 2u)) << shift_left) & 0xffc0u);
                    d0[24u + k] = (uint16_t)((((uint32_t)load_le16(c1 + 32u + k * 2u)) << shift_left) & 0xffc0u);
                    d1[24u + k] = (uint16_t)((((uint32_t)load_le16(c1 + 48u + k * 2u)) << shift_left) & 0xffc0u);
                }
            }
        }

        for (uint32_t sx = full_x_samples; sx < width_samples; sx++) {
            const uint32_t xb = sx * 2u;
            const uint32_t gob_x = xb / NVDEC_GOB_WIDTH_BYTES;
            const uint32_t x_in_gob = xb & (NVDEC_GOB_WIDTH_BYTES - 1u);
            const uint32_t off0 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            const uint32_t off1 = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob + 1u);
            dst_row0[sx] = (uint16_t)((((uint32_t)load_le16(src_bl + off0)) << shift_left) & 0xffc0u);
            dst_row1[sx] = (uint16_t)((((uint32_t)load_le16(src_bl + off1)) << shift_left) & 0xffc0u);
        }
    }
#endif

    for (; y < height_rows; y++) {
        const uint32_t block_y = y / (gobs_per_block_y * NVDEC_GOB_HEIGHT_ROWS);
        const uint32_t gob_y_in_block = (y / NVDEC_GOB_HEIGHT_ROWS) % gobs_per_block_y;
        const uint32_t y_in_gob = y & (NVDEC_GOB_HEIGHT_ROWS - 1u);
        const uint32_t row_base_off = (block_y * block_w_gobs) * block_size + gob_y_in_block * gob_size;
        uint16_t *dst_row = dst_linear + (size_t)y * dst_stride_u16;

        for (uint32_t sx = 0u; sx < width_samples; sx++) {
            const uint32_t xb = sx * 2u;
            const uint32_t gob_x = xb / NVDEC_GOB_WIDTH_BYTES;
            const uint32_t x_in_gob = xb & (NVDEC_GOB_WIDTH_BYTES - 1u);
            const uint32_t src_off = row_base_off + gob_x * block_size + gob_byte_offset(x_in_gob, y_in_gob);
            dst_row[sx] = (uint16_t)((((uint32_t)load_le16(src_bl + src_off)) << shift_left) & 0xffc0u);
        }
    }
    return 0;
}

int nvdec_bl_untile_p010(const uint8_t *src_y_bl,
                         const uint8_t *src_uv_bl,
                         uint16_t *dst_y,
                         uint16_t *dst_uv,
                         uint32_t width,
                         uint32_t height,
                         uint32_t src_y_pitch_bytes,
                         uint32_t src_uv_pitch_bytes,
                         uint32_t dst_y_pitch_bytes,
                         uint32_t dst_uv_pitch_bytes,
                         uint32_t gob_height_log2,
                         uint32_t src_shift_left) {
    if (!src_y_bl || !src_uv_bl || !dst_y || !dst_uv || width == 0u || height == 0u) {
        return -1;
    }
    const uint32_t uv_width_samples = ((width + 1u) / 2u) * 2u;
    const uint32_t uv_height_rows = (height + 1u) / 2u;
    int rc = untile_p010_plane(src_y_bl, dst_y, width, height,
                               src_y_pitch_bytes, dst_y_pitch_bytes,
                               gob_height_log2, src_shift_left);
    if (rc != 0) {
        return rc;
    }
    return untile_p010_plane(src_uv_bl, dst_uv, uv_width_samples, uv_height_rows,
                             src_uv_pitch_bytes, dst_uv_pitch_bytes,
                             gob_height_log2, src_shift_left);
}
