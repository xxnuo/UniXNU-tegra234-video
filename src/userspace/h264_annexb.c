#include "h264_annexb.h"

#include <string.h>

struct BitReader {
    const uint8_t *data;
    size_t         size;
    size_t         byte_pos;
    uint32_t       bit_pos;
};

static uint32_t br_read_bits(struct BitReader *br, uint32_t n) {
    uint32_t val = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        if (br->byte_pos >= br->size) {
            return val << (n - i);
        }
        uint32_t b = (br->data[br->byte_pos] >> (7u - br->bit_pos)) & 1u;
        val = (val << 1) | b;
        br->bit_pos++;
        if (br->bit_pos == 8u) {
            br->bit_pos = 0u;
            br->byte_pos++;
        }
    }
    return val;
}

static int br_more_rbsp_data(const struct BitReader *br) {
    size_t bit_off = br->byte_pos * 8u + br->bit_pos;
    size_t total_bits = br->size * 8u;
    if (bit_off >= total_bits) {
        return 0;
    }
    /* False iff remaining bits are exact RBSP trailing stop bit '1' followed by all '0's */
    uint32_t first = (br->data[br->byte_pos] >> (7u - br->bit_pos)) & 1u;
    if (first == 0u) {
        return 1;
    }
    for (size_t pos = bit_off + 1u; pos < total_bits; pos++) {
        if ((br->data[pos >> 3] >> (7u - (pos & 7u))) & 1u) {
            return 1;
        }
    }
    return 0;
}

static uint32_t br_read_ue(struct BitReader *br) {
    uint32_t zeros = 0u;
    while (br->byte_pos < br->size && br_read_bits(br, 1u) == 0u && zeros < 31u) {
        zeros++;
    }
    if (zeros == 0u) {
        return 0u;
    }
    return ((1u << zeros) - 1u) + br_read_bits(br, zeros);
}

static int32_t br_read_se(struct BitReader *br) {
    uint32_t code = br_read_ue(br);
    int32_t mag = (int32_t)((code + 1u) >> 1);
    return (code & 1u) ? mag : -mag;
}

/* Strip H.264 emulation prevention bytes (0x00 0x00 0x03 -> 0x00 0x00) */
static size_t rbsp_unescape(const uint8_t *src, size_t len, uint8_t *dst, size_t cap) {
    size_t out = 0u;
    uint32_t zeros = 0u;
    for (size_t i = 0u; i < len && out < cap; i++) {
        uint8_t c = src[i];
        if (zeros >= 2u && c == 0x03u) {
            zeros = 0u;
            continue;
        }
        dst[out++] = c;
        zeros = (c == 0x00u) ? (zeros + 1u) : 0u;
    }
    return out;
}

static size_t find_start_code(const uint8_t *buf, size_t len, size_t start, size_t *sc_len) {
    for (size_t i = start; i + 3u <= len; i++) {
        if (buf[i] == 0u && buf[i + 1u] == 0u) {
            if (buf[i + 2u] == 1u) {
                *sc_len = 3u;
                return i;
            }
            if (i + 4u <= len && buf[i + 2u] == 0u && buf[i + 3u] == 1u) {
                *sc_len = 4u;
                return i;
            }
        }
    }
    *sc_len = 0u;
    return len;
}

size_t h264_split_annexb(const uint8_t *buf,
                         size_t len,
                         struct H264Nalu *out_nalus,
                         size_t max_nalus) {
    if (!buf || !out_nalus || max_nalus == 0u) {
        return 0u;
    }
    size_t count = 0u;
    size_t sc_len = 0u;
    size_t pos = find_start_code(buf, len, 0u, &sc_len);

    while (pos < len && count < max_nalus) {
        size_t data_start = pos + sc_len;
        size_t next_sc_len = 0u;
        size_t next_pos = find_start_code(buf, len, data_start, &next_sc_len);
        if (data_start < next_pos) {
            uint8_t hdr = buf[data_start];
            out_nalus[count].data = buf + data_start;
            out_nalus[count].size = next_pos - data_start;
            out_nalus[count].offset_from_base = (uint32_t)pos;
            out_nalus[count].nal_ref_idc = (hdr >> 5) & 0x3u;
            out_nalus[count].nal_unit_type = hdr & 0x1fu;
            count++;
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }
    return count;
}

int h264_parse_sps(const uint8_t *nalu, size_t len, struct H264Sps *out) {
    if (!nalu || len < 4u || !out) {
        return -1;
    }
    uint8_t rbsp[256];
    size_t rbsp_len = rbsp_unescape(nalu + 1u, len - 1u, rbsp, sizeof(rbsp));
    if (rbsp_len < 3u) {
        return -2;
    }
    memset(out, 0, sizeof(*out));
    struct BitReader br = { rbsp, rbsp_len, 0u, 0u };
    out->profile_idc = (uint8_t)br_read_bits(&br, 8u);
    (void)br_read_bits(&br, 8u); /* constraint flags */
    out->level_idc = (uint8_t)br_read_bits(&br, 8u);
    out->sps_id = br_read_ue(&br);
    out->chroma_format_idc = 1u;

    if (out->profile_idc == 100u || out->profile_idc == 110u ||
        out->profile_idc == 122u || out->profile_idc == 244u ||
        out->profile_idc == 44u  || out->profile_idc == 83u  ||
        out->profile_idc == 86u  || out->profile_idc == 118u ||
        out->profile_idc == 128u) {
        out->chroma_format_idc = br_read_ue(&br);
        if (out->chroma_format_idc == 3u) {
            (void)br_read_bits(&br, 1u);
        }
        (void)br_read_ue(&br); /* bit_depth_luma_minus8 */
        (void)br_read_ue(&br); /* bit_depth_chroma_minus8 */
        (void)br_read_bits(&br, 1u); /* qpprime_y_zero_transform_bypass_flag */
        if (br_read_bits(&br, 1u)) {
            uint32_t lists = (out->chroma_format_idc != 3u) ? 8u : 12u;
            for (uint32_t i = 0u; i < lists; i++) {
                if (br_read_bits(&br, 1u)) {
                    uint32_t sz = (i < 6u) ? 16u : 64u;
                    int32_t last = 8, next = 8;
                    for (uint32_t j = 0u; j < sz; j++) {
                        if (next != 0) {
                            next = (last + br_read_se(&br) + 256) % 256;
                        }
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }

    out->log2_max_frame_num_minus4 = br_read_ue(&br);
    out->pic_order_cnt_type = br_read_ue(&br);
    if (out->pic_order_cnt_type == 0u) {
        out->log2_max_pic_order_cnt_lsb_minus4 = br_read_ue(&br);
    } else if (out->pic_order_cnt_type == 1u) {
        out->delta_pic_order_always_zero_flag = br_read_bits(&br, 1u);
        (void)br_read_se(&br);
        (void)br_read_se(&br);
        uint32_t cycle = br_read_ue(&br);
        for (uint32_t i = 0u; i < cycle && i < 256u; i++) {
            (void)br_read_se(&br);
        }
    }

    out->max_num_ref_frames = br_read_ue(&br);
    (void)br_read_bits(&br, 1u); /* gaps_in_frame_num_value_allowed_flag */
    out->pic_width_in_mbs = br_read_ue(&br) + 1u;
    out->pic_height_in_map_units = br_read_ue(&br) + 1u;
    out->frame_mbs_only_flag = br_read_bits(&br, 1u);
    if (!out->frame_mbs_only_flag) {
        (void)br_read_bits(&br, 1u); /* mb_adaptive_frame_field_flag */
    }
    out->direct_8x8_inference_flag = br_read_bits(&br, 1u);

    uint32_t crop_l = 0u, crop_r = 0u, crop_t = 0u, crop_b = 0u;
    if (br_read_bits(&br, 1u)) { /* frame_cropping_flag */
        crop_l = br_read_ue(&br);
        crop_r = br_read_ue(&br);
        crop_t = br_read_ue(&br);
        crop_b = br_read_ue(&br);
    }
    uint32_t sub_x = (out->chroma_format_idc == 1u || out->chroma_format_idc == 2u) ? 2u : 1u;
    uint32_t sub_y = (out->chroma_format_idc == 1u) ? 2u : 1u;
    uint32_t frame_h_mbs = (2u - out->frame_mbs_only_flag) * out->pic_height_in_map_units;
    uint32_t coded_w = out->pic_width_in_mbs * 16u;
    uint32_t coded_h = frame_h_mbs * 16u;
    uint32_t crop_x = (crop_l + crop_r) * sub_x;
    uint32_t crop_y = (crop_t + crop_b) * sub_y * (2u - out->frame_mbs_only_flag);
    out->width = (coded_w > crop_x) ? (coded_w - crop_x) : coded_w;
    out->height = (coded_h > crop_y) ? (coded_h - crop_y) : coded_h;
    out->valid = (out->pic_width_in_mbs > 0u && frame_h_mbs > 0u) ? 1 : 0;
    return out->valid ? 0 : -3;
}

int h264_parse_pps(const uint8_t *nalu, size_t len, struct H264Pps *out) {
    if (!nalu || len < 2u || !out) {
        return -1;
    }
    uint8_t rbsp[128];
    size_t rbsp_len = rbsp_unescape(nalu + 1u, len - 1u, rbsp, sizeof(rbsp));
    if (rbsp_len < 1u) {
        return -2;
    }
    memset(out, 0, sizeof(*out));
    struct BitReader br = { rbsp, rbsp_len, 0u, 0u };
    out->pps_id = br_read_ue(&br);
    out->sps_id = br_read_ue(&br);
    out->entropy_coding_mode_flag = br_read_bits(&br, 1u);
    out->bottom_field_pic_order_in_frame_present_flag = br_read_bits(&br, 1u);
    uint32_t num_slice_groups_minus1 = br_read_ue(&br);
    if (num_slice_groups_minus1 > 0u) {
        return -3; /* FMO not supported */
    }
    out->num_ref_idx_l0_default_active_minus1 = br_read_ue(&br);
    out->num_ref_idx_l1_default_active_minus1 = br_read_ue(&br);
    out->weighted_pred_flag = br_read_bits(&br, 1u);
    out->weighted_bipred_idc = br_read_bits(&br, 2u);
    out->pic_init_qp_minus26 = br_read_se(&br);
    (void)br_read_se(&br); /* pic_init_qs_minus26 */
    out->chroma_qp_index_offset = br_read_se(&br);
    out->deblocking_filter_control_present_flag = br_read_bits(&br, 1u);
    out->constrained_intra_pred_flag = br_read_bits(&br, 1u);
    (void)br_read_bits(&br, 1u); /* redundant_pic_cnt_present_flag */
    if (br_more_rbsp_data(&br)) {
        out->transform_8x8_mode_flag = br_read_bits(&br, 1u);
        if (br_read_bits(&br, 1u)) {
            uint32_t cnt = 6u + (out->transform_8x8_mode_flag ? 2u : 0u);
            for (uint32_t i = 0u; i < cnt; i++) {
                if (br_read_bits(&br, 1u)) {
                    uint32_t sz = (i < 6u) ? 16u : 64u;
                    int32_t last = 8, next = 8;
                    for (uint32_t j = 0u; j < sz; j++) {
                        if (next != 0) next = (last + br_read_se(&br) + 256) % 256;
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
        out->second_chroma_qp_index_offset = br_read_se(&br);
    } else {
        out->second_chroma_qp_index_offset = out->chroma_qp_index_offset;
    }
    out->valid = 1;
    return 0;
}

int h264_parse_access_unit(struct H264ParserState *st,
                           const uint8_t *buf,
                           size_t len,
                           struct NvdecH264PicParams *out_params) {
    if (!st || !buf || len == 0u || !out_params) {
        return -1;
    }
    struct H264Nalu nalus[H264_MAX_NALUS_PER_AU];
    size_t n = h264_split_annexb(buf, len, nalus, H264_MAX_NALUS_PER_AU);
    if (n == 0u) {
        return -2;
    }
    st->slice_count = 0u;
    int got_slice = 0;

    for (size_t i = 0u; i < n; i++) {
        uint8_t t = nalus[i].nal_unit_type;
        if (t == 7u) {
            (void)h264_parse_sps(nalus[i].data, nalus[i].size, &st->sps);
        } else if (t == 8u) {
            (void)h264_parse_pps(nalus[i].data, nalus[i].size, &st->pps);
        } else if ((t == 1u || t == 5u) && st->sps.valid && st->pps.valid) {
            uint8_t rbsp[32];
            size_t rbsp_len = rbsp_unescape(nalus[i].data + 1u,
                                            (nalus[i].size - 1u < 32u) ? (nalus[i].size - 1u) : 32u,
                                            rbsp, sizeof(rbsp));
            struct BitReader br = { rbsp, rbsp_len, 0u, 0u };
            (void)br_read_ue(&br); /* first_mb_in_slice */
            uint32_t stype = br_read_ue(&br);
            uint32_t pps_id = br_read_ue(&br);
            uint32_t fnum_bits = st->sps.log2_max_frame_num_minus4 + 4u;
            uint32_t fnum = br_read_bits(&br, fnum_bits);
            uint32_t poc_lsb = 0u;
            if (st->sps.pic_order_cnt_type == 0u) {
                if (t == 5u) {
                    (void)br_read_ue(&br); /* idr_pic_id */
                }
                poc_lsb = br_read_bits(&br, st->sps.log2_max_pic_order_cnt_lsb_minus4 + 4u);
            }
            if (!got_slice) {
                st->last_slice.slice_type = stype % 5u;
                st->last_slice.pps_id = pps_id;
                st->last_slice.frame_num = fnum;
                st->last_slice.pic_order_cnt_lsb = poc_lsb;
                st->last_slice.nal_ref_idc = nalus[i].nal_ref_idc;
                st->last_slice.is_idr = (t == 5u) ? 1u : 0u;
                st->last_slice.stream_offset = nalus[i].offset_from_base;
                got_slice = 1;
            }
            if (st->slice_count < H264_MAX_NALUS_PER_AU) {
                st->slice_offsets[st->slice_count++] = nalus[i].offset_from_base;
            }
        }
    }

    if (!st->sps.valid || !st->pps.valid || !got_slice) {
        return -3;
    }

    memset(out_params, 0, sizeof(*out_params));
    out_params->width = st->sps.width;
    out_params->height = st->sps.height;
    out_params->stream_len = (uint32_t)len;
    out_params->slice_count = st->slice_count;
    uint32_t mbhist_min = st->sps.pic_width_in_mbs * 1024u;
    if (mbhist_min < 65536u) mbhist_min = 65536u;
    out_params->mbhist_buffer_size = NVDEC_ALIGN_256(mbhist_min);
    out_params->hist_buffer_size = 262144u;
    out_params->explicit_eos = 0u;
    out_params->pitch_luma = NVDEC_ALIGN_256(st->sps.width);
    out_params->pitch_chroma = out_params->pitch_luma;
    out_params->log2_max_frame_num_minus4 = st->sps.log2_max_frame_num_minus4;
    out_params->log2_max_pic_order_cnt_lsb_minus4 = st->sps.log2_max_pic_order_cnt_lsb_minus4;
    out_params->pic_order_cnt_type = st->sps.pic_order_cnt_type;
    out_params->chroma_format_idc = st->sps.chroma_format_idc;
    out_params->pic_init_qp_minus26 = st->pps.pic_init_qp_minus26;
    out_params->chroma_qp_index_offset = st->pps.chroma_qp_index_offset;
    out_params->second_chroma_qp_index_offset = st->pps.second_chroma_qp_index_offset;
    out_params->frame_mbs_only_flag = st->sps.frame_mbs_only_flag;
    out_params->delta_pic_order_always_zero_flag = st->sps.delta_pic_order_always_zero_flag;
    out_params->entropy_coding_mode_flag = st->pps.entropy_coding_mode_flag;
    out_params->pic_order_present_flag = st->pps.bottom_field_pic_order_in_frame_present_flag;
    out_params->num_ref_idx_l0_active_minus1 = st->pps.num_ref_idx_l0_default_active_minus1;
    out_params->num_ref_idx_l1_active_minus1 = st->pps.num_ref_idx_l1_default_active_minus1;
    out_params->deblocking_filter_control_present_flag = st->pps.deblocking_filter_control_present_flag;
    out_params->transform_8x8_mode_flag = st->pps.transform_8x8_mode_flag;
    out_params->direct_8x8_inference_flag = st->sps.direct_8x8_inference_flag;
    out_params->weighted_pred_flag = st->pps.weighted_pred_flag;
    out_params->weighted_bipred_idc = st->pps.weighted_bipred_idc;
    out_params->constrained_intra_pred_flag = st->pps.constrained_intra_pred_flag;
    out_params->ref_pic_flag = (st->last_slice.nal_ref_idc != 0u) ? 1u : 0u;
    out_params->frame_num = st->last_slice.frame_num;
    out_params->curr_poc[0] = (int32_t)st->last_slice.pic_order_cnt_lsb;
    out_params->curr_poc[1] = (int32_t)st->last_slice.pic_order_cnt_lsb;
    out_params->gob_height_log2 = 0u; /* 0 = GOB_2 (2 GOBs = 16 rows) per nvdec_drv.h */
    memset(out_params->weight_scale_4x4, 16, sizeof(out_params->weight_scale_4x4));
    memset(out_params->weight_scale_8x8, 16, sizeof(out_params->weight_scale_8x8));
    return 0;
}
