#ifndef TEGRA234_H264_ANNEXB_H
#define TEGRA234_H264_ANNEXB_H

#include <stddef.h>
#include <stdint.h>
#include "NvdecClc7b0.h"

#ifdef __cplusplus
extern "C" {
#endif

#define H264_MAX_NALUS_PER_AU 64u

struct H264Nalu {
    const uint8_t *data;  /* Points right after start code */
    size_t         size;
    uint32_t       offset_from_base;
    uint8_t        nal_ref_idc;
    uint8_t        nal_unit_type;
};

struct H264Sps {
    int      valid;
    uint8_t  profile_idc;
    uint8_t  level_idc;
    uint32_t sps_id;
    uint32_t chroma_format_idc;
    uint32_t log2_max_frame_num_minus4;
    uint32_t pic_order_cnt_type;
    uint32_t log2_max_pic_order_cnt_lsb_minus4;
    uint32_t delta_pic_order_always_zero_flag;
    uint32_t max_num_ref_frames;
    uint32_t pic_width_in_mbs;
    uint32_t pic_height_in_map_units;
    uint32_t frame_mbs_only_flag;
    uint32_t direct_8x8_inference_flag;
    uint32_t width;
    uint32_t height;
};

struct H264Pps {
    int      valid;
    uint32_t pps_id;
    uint32_t sps_id;
    uint32_t entropy_coding_mode_flag;
    uint32_t bottom_field_pic_order_in_frame_present_flag;
    uint32_t num_ref_idx_l0_default_active_minus1;
    uint32_t num_ref_idx_l1_default_active_minus1;
    uint32_t weighted_pred_flag;
    uint32_t weighted_bipred_idc;
    int32_t  pic_init_qp_minus26;
    int32_t  chroma_qp_index_offset;
    uint32_t deblocking_filter_control_present_flag;
    uint32_t constrained_intra_pred_flag;
    uint32_t transform_8x8_mode_flag;
    int32_t  second_chroma_qp_index_offset;
};

struct H264SliceInfo {
    uint32_t slice_type;
    uint32_t pps_id;
    uint32_t frame_num;
    uint32_t pic_order_cnt_lsb;
    uint32_t nal_ref_idc;
    uint32_t is_idr;
    uint32_t stream_offset;
};

struct H264ParserState {
    struct H264Sps sps;
    struct H264Pps pps;
    struct H264SliceInfo last_slice;
    uint32_t slice_offsets[H264_MAX_NALUS_PER_AU];
    uint32_t slice_count;
};

size_t h264_split_annexb(const uint8_t *buf,
                         size_t len,
                         struct H264Nalu *out_nalus,
                         size_t max_nalus);

int h264_parse_sps(const uint8_t *nalu, size_t len, struct H264Sps *out);
int h264_parse_pps(const uint8_t *nalu, size_t len, struct H264Pps *out);
int h264_parse_access_unit(struct H264ParserState *st,
                           const uint8_t *buf,
                           size_t len,
                           struct NvdecH264PicParams *out_params);

#ifdef __cplusplus
}
#endif

#endif /* TEGRA234_H264_ANNEXB_H */
