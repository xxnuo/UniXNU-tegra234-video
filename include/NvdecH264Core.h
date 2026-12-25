#ifndef NVDEC_H264_CORE_H
#define NVDEC_H264_CORE_H

#include <stddef.h>
#include <stdint.h>
#include "NvdecClc7b0.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure C/C++ stateless H.264 (AVC) core engine for Tegra234 NVC7B0.
 * Shared between userspace and XNU kernel (-DKERNEL=1 -fno-exceptions -fno-rtti):
 *   - Zero heap allocation, zero STL, zero FP/SIMD
 *   - Supports avcC extradata + 1/2/3/4-byte length-prefixed NALUs + Annex-B
 *   - SPS[32], PPS[256], zig-zag -> raster scaling lists + ITU-T H.264 fallback rules A & B
 *   - Full slice header: I/P/B/SI/SP, POC types 0/1/2, ref_pic_list_modification,
 *     pred_weight_table, dec_ref_pic_marking (sliding-window + MMCO 1..6 + long-term)
 *   - 17-slot DPB + POC display-order output queue + flush
 */

#define NVDEC_H264_MAX_SPS          32u
#define NVDEC_H264_MAX_PPS          256u
#define NVDEC_H264_MAX_NALUS_PER_AU 64u
#define NVDEC_H264_DPB_SLOTS        17u
#define NVDEC_H264_MAX_MMCO_OPS     32u
#define NVDEC_H264_MAX_RPLM_OPS     33u

/* Slice types (raw_slice_type % 5) */
#define NVDEC_H264_SLICE_P          0u
#define NVDEC_H264_SLICE_B          1u
#define NVDEC_H264_SLICE_I          2u
#define NVDEC_H264_SLICE_SP         3u
#define NVDEC_H264_SLICE_SI         4u

struct NvdecH264Nalu {
    const uint8_t *data;
    size_t         size;
    uint32_t       offset_from_base;
    uint8_t        nal_ref_idc;
    uint8_t        nal_unit_type;
};

struct NvdecH264Sps {
    uint8_t  valid;
    uint8_t  profile_idc;
    uint8_t  constraint_flags;
    uint8_t  level_idc;
    uint8_t  sps_id;
    uint8_t  chroma_format_idc;
    uint8_t  separate_colour_plane_flag;
    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;
    uint8_t  qpprime_y_zero_transform_bypass_flag;
    uint8_t  seq_scaling_matrix_present_flag;
    uint16_t seq_scaling_list_present_mask;
    uint16_t seq_use_default_scaling_mask;
    uint8_t  scaling_list_4x4[6][16]; /* Stored in zig-zag order before PPS combination */
    uint8_t  scaling_list_8x8[6][64]; /* Stored in zig-zag order before PPS combination */

    uint8_t  log2_max_frame_num_minus4;
    uint8_t  pic_order_cnt_type;
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;
    uint8_t  delta_pic_order_always_zero_flag;
    int32_t  offset_for_non_ref_pic;
    int32_t  offset_for_top_to_bottom_field;
    uint32_t num_ref_frames_in_pic_order_cnt_cycle;
    int32_t  offset_for_ref_frame[256];

    uint32_t max_num_ref_frames;
    uint8_t  gaps_in_frame_num_value_allowed_flag;
    uint32_t pic_width_in_mbs;
    uint32_t pic_height_in_map_units;
    uint8_t  frame_mbs_only_flag;
    uint8_t  mb_adaptive_frame_field_flag;
    uint8_t  direct_8x8_inference_flag;
    uint32_t width;
    uint32_t height;

    uint8_t  vui_restriction_present;
    uint32_t max_num_reorder_frames;
    uint32_t max_dec_frame_buffering;
};

struct NvdecH264Pps {
    uint8_t  valid;
    uint8_t  pps_id;
    uint8_t  sps_id;
    uint8_t  entropy_coding_mode_flag;
    uint8_t  bottom_field_pic_order_in_frame_present_flag;
    uint8_t  num_ref_idx_l0_default_active_minus1;
    uint8_t  num_ref_idx_l1_default_active_minus1;
    uint8_t  weighted_pred_flag;
    uint8_t  weighted_bipred_idc;
    int8_t   pic_init_qp_minus26;
    int8_t   chroma_qp_index_offset;
    int8_t   second_chroma_qp_index_offset;
    uint8_t  deblocking_filter_control_present_flag;
    uint8_t  constrained_intra_pred_flag;
    uint8_t  redundant_pic_cnt_present_flag;
    uint8_t  transform_8x8_mode_flag;
    uint8_t  pic_scaling_matrix_present_flag;
    uint16_t pic_scaling_list_present_mask;
    uint16_t pic_use_default_scaling_mask;
    uint8_t  scaling_list_4x4[6][16]; /* Zig-zag order */
    uint8_t  scaling_list_8x8[6][64]; /* Zig-zag order */
};

struct NvdecH264RplmOp {
    uint8_t  idc;   /* 0: sub, 1: add, 2: long-term, 3: end */
    uint32_t param; /* abs_diff_pic_num_minus1 or long_term_pic_num */
};

struct NvdecH264MmcoOp {
    uint8_t  op;    /* 1..6 */
    uint32_t arg0;  /* difference_of_pic_nums_minus1 / long_term_pic_num / max_lt_plus1 / lt_idx */
    uint32_t arg1;  /* long_term_frame_idx for op == 3 */
};

struct NvdecH264SliceHeader {
    uint32_t first_mb_in_slice;
    uint32_t slice_type;       /* 0=P, 1=B, 2=I, 3=SP, 4=SI */
    uint32_t raw_slice_type;
    uint32_t pps_id;
    uint32_t frame_num;
    uint8_t  field_pic_flag;
    uint8_t  bottom_field_flag;
    uint8_t  is_idr;
    uint8_t  nal_ref_idc;
    uint32_t idr_pic_id;
    uint32_t pic_order_cnt_lsb;
    int32_t  delta_pic_order_cnt_bottom;
    int32_t  delta_pic_order_cnt[2];
    uint32_t redundant_pic_cnt;
    uint8_t  direct_spatial_mv_pred_flag;
    uint8_t  num_ref_idx_active_override_flag;
    uint32_t num_ref_idx_l0_active_minus1;
    uint32_t num_ref_idx_l1_active_minus1;

    uint8_t  ref_pic_list_modification_flag_l0;
    uint8_t  rplm_l0_count;
    struct NvdecH264RplmOp rplm_l0[NVDEC_H264_MAX_RPLM_OPS];

    uint8_t  ref_pic_list_modification_flag_l1;
    uint8_t  rplm_l1_count;
    struct NvdecH264RplmOp rplm_l1[NVDEC_H264_MAX_RPLM_OPS];

    uint8_t  no_output_of_prior_pics_flag;
    uint8_t  long_term_reference_flag;
    uint8_t  adaptive_ref_pic_marking_mode_flag;
    uint8_t  mmco_count;
    uint8_t  has_mmco5;
    struct NvdecH264MmcoOp mmco[NVDEC_H264_MAX_MMCO_OPS];
};

struct NvdecH264DpbSlot {
    uint8_t  used_for_reference; /* 0 = unused, 3 = frame reference */
    uint8_t  is_long_term;
    uint8_t  not_existing;
    uint8_t  needed_for_output;
    uint8_t  is_idr;
    uint32_t frame_num;
    int32_t  long_term_frame_idx;
    int32_t  top_poc;
    int32_t  bottom_poc;
    int32_t  poc;
    uint32_t width;
    uint32_t height;
    uint64_t decode_seq;
};

struct NvdecH264DisplayFrame {
    uint32_t dpb_slot;
    int32_t  poc;
    uint32_t frame_num;
    uint32_t width;
    uint32_t height;
    uint8_t  is_idr;
    uint8_t  is_ref;
};

struct NvdecH264DecodeOutput {
    struct NvdecH264PicParams    pic_params;
    struct NvdecH264SliceHeader  slice;
    uint32_t                     packed_bitstream_len;
    uint32_t                     slice_count;
    uint32_t                     curr_pic_idx;
    uint32_t                     coloc_ref_idx; /* Physical DPB slot of L1[0] (B) / L0[0] (P), or 0xff */
    uint32_t                     active_ref_count;
    uint8_t                      ref_list_l0[32];
    uint8_t                      ref_list_l1[32];
    uint8_t                      ref_list_l0_count;
    uint8_t                      ref_list_l1_count;
    int32_t                      curr_poc;
    uint32_t                     display_count;
    struct NvdecH264DisplayFrame display_frames[NVDEC_H264_DPB_SLOTS];
};

struct NvdecH264Core {
    struct NvdecH264Sps     sps[NVDEC_H264_MAX_SPS];
    struct NvdecH264Pps     pps[NVDEC_H264_MAX_PPS];
    struct NvdecH264DpbSlot dpb[NVDEC_H264_DPB_SLOTS];

    uint32_t nal_length_size; /* 0 = Annex-B, 1/2/3/4 = avcC length-prefixed */
    int32_t  active_sps_id;
    int32_t  active_pps_id;
    int32_t  max_long_term_frame_idx;

    /* POC state across pictures */
    int32_t  prev_poc_msb;
    int32_t  prev_poc_lsb;
    uint32_t prev_frame_num;
    uint32_t prev_frame_num_offset;
    uint8_t  prev_ref_has_mmco5;
    uint8_t  have_prev_frame;
    uint64_t decode_seq_counter;
};

void nvdec_h264_core_init(struct NvdecH264Core *core);
void nvdec_h264_core_reset_dpb(struct NvdecH264Core *core);

/* Parse avcC (AVCDecoderConfigurationRecord) extradata: loads SPS/PPS and sets nal_length_size */
int nvdec_h264_core_parse_avcc(struct NvdecH264Core *core,
                               const uint8_t *extradata,
                               size_t extradata_len);

/* Split an Access Unit buffer in either Annex-B (nal_length_size == 0) or avcC (1/2/3/4) */
int nvdec_h264_split_nalus(const uint8_t *buf,
                           size_t len,
                           uint32_t nal_length_size,
                           struct NvdecH264Nalu *out_nalus,
                           size_t max_nalus,
                           size_t *out_count);

int nvdec_h264_core_parse_sps(struct NvdecH264Core *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size);
int nvdec_h264_core_parse_pps(struct NvdecH264Core *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size);

/*
 * Decode one H.264 Access Unit (Annex-B when nal_length_size == 0, avcC when 1/2/3/4):
 *   - Updates SPS/PPS if in-band parameter sets are present
 *   - Computes POC, builds L0/L1 lists & NvdecH264PicParams, updates 17-slot DPB & MMCO
 *   - Packs slice NALUs with 00 00 01 start codes + 16-byte EOS into out_bitstream
 *   - Writes slice byte offsets [0..slice_count] into out_slice_offsets (cap >= slice_count + 1)
 *   - Emits any ready display-order frames in out->display_frames[] (ascending POC)
 */
int nvdec_h264_core_decode_au(struct NvdecH264Core *core,
                              const uint8_t *au_data,
                              size_t au_len,
                              uint32_t nal_length_size,
                              uint8_t *out_bitstream,
                              size_t out_bitstream_cap,
                              uint32_t *out_slice_offsets,
                              uint32_t max_slice_offsets,
                              struct NvdecH264DecodeOutput *out);

/* Drain all remaining unoutputted DPB pictures in strictly ascending POC order */
int nvdec_h264_core_flush(struct NvdecH264Core *core,
                          struct NvdecH264DisplayFrame *out_frames,
                          uint32_t max_frames,
                          uint32_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* NVDEC_H264_CORE_H */
