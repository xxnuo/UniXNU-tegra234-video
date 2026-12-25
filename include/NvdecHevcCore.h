#ifndef NVDEC_HEVC_CORE_H
#define NVDEC_HEVC_CORE_H

#include <stddef.h>
#include <stdint.h>
#include "NvdecClc7b0.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure C/C++ stateless HEVC / H.265 (8-bit Main & 10-bit Main10) core engine
 * for Tegra234 NVC7B0.
 * Shared between userspace and XNU kernel (-DKERNEL=1 -fno-exceptions -fno-rtti):
 *   - Zero heap allocation, zero STL, zero FP/SIMD
 *   - Supports hvcC extradata + 1/2/3/4-byte length-prefixed NALUs + Annex-B
 *   - VPS[16], SPS[16], PPS[64], custom & ITU-T H.265 default scaling lists,
 *     tiles, PCM, AMP, SAO, strong_intra_smoothing, sps_temporal_mvp,
 *     short-term RPS (direct & predicted) + long-term RPS
 *   - Slice segment header, 32-bit POC, sw_hdr_skip_length,
 *     num_bits_short_term_ref_pics_in_slice, initial L0/L1 lists & POC diffs
 *   - 16-slot DPB + POC display-order output queue + flush
 */

#define NVDEC_HEVC_MAX_VPS          16u
#define NVDEC_HEVC_MAX_SPS          16u
#define NVDEC_HEVC_MAX_PPS          64u
#define NVDEC_HEVC_MAX_ST_RPS       64u
#define NVDEC_HEVC_MAX_LT_RPS       32u
#define NVDEC_HEVC_MAX_NALUS_PER_AU 64u
#define NVDEC_HEVC_DPB_SLOTS        16u

/* HEVC slice types (ITU-T H.265 Table 7-7) */
#define NVDEC_HEVC_SLICE_B          0u
#define NVDEC_HEVC_SLICE_P          1u
#define NVDEC_HEVC_SLICE_I          2u

/* HEVC NALU types */
#define NVDEC_HEVC_NAL_TRAIL_N      0u
#define NVDEC_HEVC_NAL_TRAIL_R      1u
#define NVDEC_HEVC_NAL_RASL_R       9u
#define NVDEC_HEVC_NAL_BLA_W_LP     16u
#define NVDEC_HEVC_NAL_BLA_N_LP     18u
#define NVDEC_HEVC_NAL_IDR_W_RADL   19u
#define NVDEC_HEVC_NAL_IDR_N_LP     20u
#define NVDEC_HEVC_NAL_CRA_NUT      21u
#define NVDEC_HEVC_NAL_VPS          32u
#define NVDEC_HEVC_NAL_SPS          33u
#define NVDEC_HEVC_NAL_PPS          34u
#define NVDEC_HEVC_NAL_AUD          35u
#define NVDEC_HEVC_NAL_EOS          36u
#define NVDEC_HEVC_NAL_EOB          37u
#define NVDEC_HEVC_NAL_FD           38u
#define NVDEC_HEVC_NAL_PREFIX_SEI   39u
#define NVDEC_HEVC_NAL_SUFFIX_SEI   40u

struct NvdecHevcNalu {
    const uint8_t *data;
    size_t         size;
    uint32_t       offset_from_base;
    uint8_t        nal_unit_type;
    uint8_t        nuh_layer_id;
    uint8_t        nuh_temporal_id_plus1;
};

struct NvdecHevcScalingData {
    uint8_t sl_4x4[6][16];   /* Raster order */
    uint8_t sl_8x8[6][64];   /* Raster order */
    uint8_t sl_16x16[6][64]; /* Raster order */
    uint8_t sl_32x32[2][64]; /* Raster order */
    uint8_t dc_16x16[6];
    uint8_t dc_32x32[2];
};

struct NvdecHevcStRps {
    uint8_t num_negative_pics;
    uint8_t num_positive_pics;
    int32_t delta_poc_s0[16]; /* Negative, sorted descending (-1, -2, ...) */
    uint8_t used_s0[16];
    int32_t delta_poc_s1[16]; /* Positive, sorted ascending (+1, +2, ...) */
    uint8_t used_s1[16];
};

struct NvdecHevcVps {
    uint8_t valid;
    uint8_t vps_id;
    uint8_t max_layers_minus1;
    uint8_t max_sub_layers_minus1;
    uint8_t temporal_id_nesting_flag;
    uint8_t profile_idc;
    uint8_t tier_flag;
    uint8_t level_idc;
    uint8_t max_dec_pic_buffering_minus1[7];
    uint8_t max_num_reorder_pics[7];
};

struct NvdecHevcSps {
    uint8_t  valid;
    uint8_t  sps_id;
    uint8_t  vps_id;
    uint8_t  max_sub_layers_minus1;
    uint8_t  temporal_id_nesting_flag;
    uint8_t  profile_idc;
    uint8_t  tier_flag;
    uint8_t  level_idc;

    uint8_t  chroma_format_idc;
    uint8_t  separate_colour_plane_flag;
    uint16_t pic_width_in_luma_samples;
    uint16_t pic_height_in_luma_samples;
    uint32_t display_width;
    uint32_t display_height;

    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;
    uint8_t  max_dec_pic_buffering_minus1[7];
    uint8_t  max_num_reorder_pics[7];

    uint8_t  log2_min_luma_coding_block_size_minus3;
    uint8_t  log2_diff_max_min_luma_coding_block_size;
    uint8_t  log2_min_luma_transform_block_size_minus2;
    uint8_t  log2_diff_max_min_luma_transform_block_size;
    uint8_t  max_transform_hierarchy_depth_inter;
    uint8_t  max_transform_hierarchy_depth_intra;

    uint8_t  scaling_list_enabled_flag;
    uint8_t  sps_scaling_list_data_present_flag;
    struct NvdecHevcScalingData scaling;

    uint8_t  amp_enabled_flag;
    uint8_t  sample_adaptive_offset_enabled_flag;
    uint8_t  pcm_enabled_flag;
    uint8_t  pcm_sample_bit_depth_luma_minus1;
    uint8_t  pcm_sample_bit_depth_chroma_minus1;
    uint8_t  log2_min_pcm_luma_coding_block_size_minus3;
    uint8_t  log2_diff_max_min_pcm_luma_coding_block_size;
    uint8_t  pcm_loop_filter_disabled_flag;

    uint8_t  num_short_term_ref_pic_sets;
    struct NvdecHevcStRps st_rps[NVDEC_HEVC_MAX_ST_RPS];

    uint8_t  long_term_ref_pics_present_flag;
    uint8_t  num_long_term_ref_pics_sps;
    uint16_t lt_ref_pic_poc_lsb_sps[NVDEC_HEVC_MAX_LT_RPS];
    uint8_t  used_by_curr_pic_lt_sps_flag[NVDEC_HEVC_MAX_LT_RPS];

    uint8_t  sps_temporal_mvp_enabled_flag;
    uint8_t  strong_intra_smoothing_enabled_flag;
};

struct NvdecHevcPps {
    uint8_t  valid;
    uint8_t  pps_id;
    uint8_t  sps_id;
    uint8_t  dependent_slice_segments_enabled_flag;
    uint8_t  output_flag_present_flag;
    uint8_t  num_extra_slice_header_bits;
    uint8_t  sign_data_hiding_enabled_flag;
    uint8_t  cabac_init_present_flag;
    uint8_t  num_ref_idx_l0_default_active_minus1;
    uint8_t  num_ref_idx_l1_default_active_minus1;
    int8_t   init_qp_minus26;
    uint8_t  constrained_intra_pred_flag;
    uint8_t  transform_skip_enabled_flag;
    uint8_t  cu_qp_delta_enabled_flag;
    uint8_t  diff_cu_qp_delta_depth;
    int8_t   pps_cb_qp_offset;
    int8_t   pps_cr_qp_offset;
    uint8_t  pps_slice_chroma_qp_offsets_present_flag;
    uint8_t  weighted_pred_flag;
    uint8_t  weighted_bipred_flag;
    uint8_t  transquant_bypass_enabled_flag;
    uint8_t  tiles_enabled_flag;
    uint8_t  entropy_coding_sync_enabled_flag;
    uint8_t  num_tile_columns_minus1;
    uint8_t  num_tile_rows_minus1;
    uint8_t  uniform_spacing_flag;
    uint16_t column_width_minus1[NVDEC_HEVC_MAX_TILE_COLS];
    uint16_t row_height_minus1[NVDEC_HEVC_MAX_TILE_ROWS];
    uint8_t  loop_filter_across_tiles_enabled_flag;
    uint8_t  pps_loop_filter_across_slices_enabled_flag;
    uint8_t  deblocking_filter_control_present_flag;
    uint8_t  deblocking_filter_override_enabled_flag;
    uint8_t  pps_deblocking_filter_disabled_flag;
    int8_t   pps_beta_offset_div2;
    int8_t   pps_tc_offset_div2;
    uint8_t  pps_scaling_list_data_present_flag;
    struct NvdecHevcScalingData scaling;
    uint8_t  lists_modification_present_flag;
    uint8_t  log2_parallel_merge_level_minus2;
    uint8_t  slice_segment_header_extension_present_flag;
};

struct NvdecHevcSliceHeader {
    uint8_t  nal_unit_type;
    uint8_t  temporal_id;
    uint8_t  is_idr;
    uint8_t  is_irap;
    uint8_t  is_bla;
    uint8_t  first_slice_segment_in_pic_flag;
    uint8_t  dependent_slice_segment_flag;
    uint8_t  no_output_of_prior_pics_flag;
    uint8_t  pps_id;
    uint32_t slice_segment_address;
    uint8_t  slice_type; /* 0=B, 1=P, 2=I */
    uint8_t  pic_output_flag;
    uint32_t slice_pic_order_cnt_lsb;
    uint8_t  short_term_ref_pic_set_sps_flag;
    uint8_t  short_term_ref_pic_set_idx;
    struct NvdecHevcStRps inline_st_rps;
    uint8_t  num_delta_pocs_of_rps_idx;
    uint32_t num_bits_short_term_ref_pics_in_slice;
    uint16_t sw_hdr_skip_length;

    uint8_t  num_lt_pics;
    uint16_t poc_lsb_lt[16];
    uint8_t  used_by_curr_pic_lt_flag[16];
    uint8_t  delta_poc_msb_present_flag[16];
    uint32_t delta_poc_msb_cycle_lt[16];

    uint8_t  slice_temporal_mvp_enabled_flag;
    uint8_t  num_ref_idx_active_override_flag;
    uint8_t  num_ref_idx_l0_active_minus1;
    uint8_t  num_ref_idx_l1_active_minus1;
    uint8_t  ref_pic_list_modification_flag_l0;
    uint8_t  list_entry_l0[16];
    uint8_t  ref_pic_list_modification_flag_l1;
    uint8_t  list_entry_l1[16];
};

struct NvdecHevcDpbSlot {
    uint8_t  used_for_reference;
    uint8_t  is_long_term;
    uint8_t  needed_for_output;
    uint8_t  is_irap;
    uint8_t  bit_depth;
    int32_t  poc;
    uint32_t width;
    uint32_t height;
    uint64_t decode_seq;
};

struct NvdecHevcDisplayFrame {
    uint32_t dpb_slot;
    int32_t  poc;
    uint32_t width;
    uint32_t height;
    uint8_t  bit_depth;
    uint8_t  is_irap;
    uint8_t  is_ref;
};

struct NvdecHevcDecodeOutput {
    struct NvdecHevcPicParams    pic_params;
    struct NvdecHevcSliceHeader  slice;
    uint8_t                      scaling_list_blob[NVDEC_HEVC_SCALING_LIST_SIZE];
    uint8_t                      tile_sizes_blob[NVDEC_HEVC_TILE_SIZES_SIZE];
    uint32_t                     packed_bitstream_len;
    uint32_t                     slice_count;
    uint32_t                     curr_pic_idx;
    uint32_t                     active_ref_count;
    uint32_t                     display_width;
    uint32_t                     display_height;
    uint32_t                     bit_depth;
    int32_t                      curr_poc;
    uint32_t                     display_count;
    struct NvdecHevcDisplayFrame display_frames[NVDEC_HEVC_DPB_SLOTS];
};

struct NvdecHevcCore {
    struct NvdecHevcVps     vps[NVDEC_HEVC_MAX_VPS];
    struct NvdecHevcSps     sps[NVDEC_HEVC_MAX_SPS];
    struct NvdecHevcPps     pps[NVDEC_HEVC_MAX_PPS];
    struct NvdecHevcDpbSlot dpb[NVDEC_HEVC_DPB_SLOTS];

    uint32_t nal_length_size; /* 0 = Annex-B, 1/2/3/4 = hvcC length-prefixed */
    int32_t  active_sps_id;
    int32_t  active_pps_id;
    int32_t  prev_tid0_poc_msb;
    int32_t  prev_tid0_poc_lsb;
    uint8_t  have_prev_tid0;
    uint64_t decode_seq_counter;
};

void nvdec_hevc_core_init(struct NvdecHevcCore *core);
void nvdec_hevc_core_reset_dpb(struct NvdecHevcCore *core);

/* Parse hvcC (HEVCDecoderConfigurationRecord) extradata: loads VPS/SPS/PPS + nal_length_size */
int nvdec_hevc_core_parse_hvcc(struct NvdecHevcCore *core,
                               const uint8_t *extradata,
                               size_t extradata_len);

/* Split an HEVC Access Unit in either Annex-B (nal_length_size == 0) or hvcC (1/2/3/4) */
int nvdec_hevc_split_nalus(const uint8_t *buf,
                           size_t len,
                           uint32_t nal_length_size,
                           struct NvdecHevcNalu *out_nalus,
                           size_t max_nalus,
                           size_t *out_count);

int nvdec_hevc_core_parse_vps(struct NvdecHevcCore *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size);
int nvdec_hevc_core_parse_sps(struct NvdecHevcCore *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size);
int nvdec_hevc_core_parse_pps(struct NvdecHevcCore *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size);

/*
 * Decode one HEVC Access Unit (8-bit Main or 10-bit Main10):
 *   - Updates in-band VPS/SPS/PPS if present
 *   - Resolves 32-bit POC, short-term/long-term RPS, 16-slot DPB, initial L0/L1 & POC diffs
 *   - Builds NvdecHevcPicParams + 1024 B scaling list blob + 2048 B tile sizes blob
 *   - Packs VCL slice NALUs with 00 00 01 start codes into out_bitstream
 *   - Emits any ready display-order frames in out->display_frames[] (ascending POC)
 */
int nvdec_hevc_core_decode_au(struct NvdecHevcCore *core,
                              const uint8_t *au_data,
                              size_t au_len,
                              uint32_t nal_length_size,
                              uint8_t *out_bitstream,
                              size_t out_bitstream_cap,
                              uint32_t *out_slice_offsets,
                              uint32_t max_slice_offsets,
                              struct NvdecHevcDecodeOutput *out);

/* Drain all remaining unoutputted HEVC DPB pictures in strictly ascending POC order */
int nvdec_hevc_core_flush(struct NvdecHevcCore *core,
                          struct NvdecHevcDisplayFrame *out_frames,
                          uint32_t max_frames,
                          uint32_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* NVDEC_HEVC_CORE_H */
